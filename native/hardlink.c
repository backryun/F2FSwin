/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* An inode's parent/name hint cannot describe all hard links. Walk the
 * mounted namespace under Gate, with a bounded work budget and no recursion.
 * Do not turn a raw number supplied by a caller into an inode read. */
#define WALK_DEPTH 128u
#define WALK_ENTRIES 262144u
#define ID_BUCKETS 4096u
#define PAGE_BYTES 65536u
#define MAX_PAGES 128u
typedef struct _NAME_ROW {
    struct _NAME_ROW *Parent, *Next;
    ULONG Ino;
    USHORT Bytes;
    WCHAR Name[1];
} NAME_ROW;
typedef struct _NAME_PAGE {
    struct _NAME_PAGE *Older;
    ULONG Used;
} NAME_PAGE;
typedef struct {
    F2_NODE Dir;
    uint64_t Cursor;
    ULONG Length;
    NAME_ROW *Parent;
} FRAME;
typedef struct _F2_WALK {
    FRAME Stack[WALK_DEPTH];
    WCHAR Path[F2_PATH_BYTES / sizeof(WCHAR)];
    WCHAR Name[F2_NAME_MAX + 1];
    F2_ENTRY Entry;
    ULONG Depth, Visited, Pages;
    BOOLEAN Skipped, Done, Uncached;
    NAME_PAGE *Page;
    struct { NAME_ROW *First, *Last; } Bucket[ID_BUCKETS];
} WALK;
typedef struct {
    PUCHAR Buffer;
    ULONG Size, Used, Needed, Previous, Returned, Remaining;
    BOOLEAN Full;
} LINKS;

VOID F2DropLinkIndex(F2_VCB *v)
{
    WALK *work = v->LinkIndex;
    if (!work) return;
    v->LinkIndex = NULL;
    while (work->Page) {
        NAME_PAGE *page = work->Page;
        work->Page = page->Older;
        ExFreePoolWithTag(page, F2_TAG);
    }
    ExFreePoolWithTag(work, F2_TAG);
}

/* Pointers into these pages stay stable for the lifetime of this walk.
 * Keep encounter order within each bucket, including hash collisions. */
static NAME_ROW *Remember(WALK *work, NAME_ROW *parent, ULONG ino, PCUNICODE_STRING name)
{
    if (work->Uncached) return NULL;
    ULONG bytes = (FIELD_OFFSET(NAME_ROW, Name) + name->Length + 7u) & ~7u;
    NAME_PAGE *page = work->Page;
    if (!page || bytes > PAGE_BYTES - page->Used) {
        page = work->Pages < MAX_PAGES ? ExAllocatePool2(POOL_FLAG_PAGED, PAGE_BYTES, F2_TAG) : NULL;
        if (!page) {
            /* Complete this request using the live stack. A partial index
             * with gaps must never be reused for another request. */
            work->Uncached = TRUE;
            return NULL;
        }
        page->Older = work->Page;
        page->Used = sizeof(*page);
        work->Page = page;
        ++work->Pages;
    }
    NAME_ROW *row = (NAME_ROW *)((PUCHAR)page + page->Used);
    page->Used += bytes;
    row->Parent = parent;
    row->Ino = ino;
    row->Bytes = name->Length;
    RtlCopyMemory(row->Name, name->Buffer, name->Length);
    ULONG bucket = ino % ID_BUCKETS;
    if (work->Bucket[bucket].Last) work->Bucket[bucket].Last->Next = row;
    else work->Bucket[bucket].First = row;
    work->Bucket[bucket].Last = row;
    return row;
}

C_ASSERT(FIELD_OFFSET(FILE_LINKS_INFORMATION, Entry) == 8);
C_ASSERT(FIELD_OFFSET(FILE_LINKS_FULL_ID_INFORMATION, Entry) == 8);
C_ASSERT(FIELD_OFFSET(FILE_LINK_ENTRY_INFORMATION, NextEntryOffset) == 0);
C_ASSERT(FIELD_OFFSET(FILE_LINK_ENTRY_FULL_ID_INFORMATION, NextEntryOffset) == 0);

/* MS-FSCC counts UTF-16 code units here. Return only a prefix of complete
 * entries, even when a later, shorter name would fit the remaining space. */
static void AppendLink(LINKS *out, ULONG parent, PCUNICODE_STRING name)
{
    ULONG header = out->Full ? FIELD_OFFSET(FILE_LINK_ENTRY_FULL_ID_INFORMATION, FileName) :
                               FIELD_OFFSET(FILE_LINK_ENTRY_INFORMATION, FileName);
    ULONG bytes = (header + name->Length + 7u) & ~7u;
    if (out->Needed == out->Used && bytes <= out->Size - out->Used) {
        PUCHAR row = out->Buffer + out->Used;
        RtlZeroMemory(row, bytes);
        if (out->Full) {
            PFILE_LINK_ENTRY_FULL_ID_INFORMATION info = (PFILE_LINK_ENTRY_FULL_ID_INFORMATION)row;
            RtlCopyMemory(&info->ParentFileId, &parent, sizeof(parent));
            info->FileNameLength = name->Length / sizeof(WCHAR);
        } else {
            PFILE_LINK_ENTRY_INFORMATION info = (PFILE_LINK_ENTRY_INFORMATION)row;
            info->ParentFileId = parent;
            info->FileNameLength = name->Length / sizeof(WCHAR);
        }
        RtlCopyMemory(row + header, name->Buffer, name->Length);
        if (out->Previous)
            *(PULONG)(out->Buffer + out->Previous) = out->Used - out->Previous;
        out->Previous = out->Used;
        out->Used += bytes;
        ++out->Returned;
    }
    out->Needed += bytes; /* at most WALK_ENTRIES names of F2_NAME_MAX characters */
    --out->Remaining;
}

static NTSTATUS SavePath(F2_CCB *c, F2_NODE *node, const F2_NODE *found, const WCHAR *path, ULONG length)
{
    USHORT bytes = (USHORT)(length * sizeof(WCHAR));
    PWCHAR name = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes + sizeof(WCHAR), F2_TAG);
    if (!name) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(name, path, bytes);
    c->Name.Buffer = name;
    c->Name.Length = bytes;
    c->Name.MaximumLength = bytes + sizeof(WCHAR);
    *node = *found;
    return STATUS_SUCCESS;
}

static NTSTATUS OpenCached(F2_VCB *v, F2_CCB *c, F2_NODE *node, const NAME_ROW *row)
{
    F2_NODE found;
    int rc = f2_inode(&v->Fs, row->Ino, &found);
    if (rc != F2_OK) return F2Status(v, rc);
    if (found.unsupported || (found.kind != F2_DIR && found.kind != F2_FILE)) return STATUS_NOT_SUPPORTED;
    ULONG bytes = 0;
    for (const NAME_ROW *p = row; p; p = p->Parent) bytes += sizeof(WCHAR) + p->Bytes;
    if (bytes > F2_PATH_BYTES) return STATUS_NAME_TOO_LONG;
    PWCHAR name = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes + sizeof(WCHAR), F2_TAG);
    if (!name) return STATUS_INSUFFICIENT_RESOURCES;
    ULONG end = bytes / sizeof(WCHAR);
    for (const NAME_ROW *p = row; p; p = p->Parent) {
        end -= p->Bytes / sizeof(WCHAR);
        RtlCopyMemory(name + end, p->Name, p->Bytes);
        name[--end] = L'\\';
    }
    c->Name.Buffer = name;
    c->Name.Length = (USHORT)bytes;
    c->Name.MaximumLength = (USHORT)(bytes + sizeof(WCHAR));
    *node = found;
    return STATUS_SUCCESS;
}

static NTSTATUS WalkNames(F2_VCB *v, WALK *work, ULONG ino, LINKS *links, F2_CCB *c, F2_NODE *node)
{
    UNICODE_STRING name = {0, sizeof(work->Name), work->Name};
    for (NAME_ROW *p = work->Bucket[ino % ID_BUCKETS].First; p; p = p->Next) {
        if (p->Ino != ino) continue;
        if (!links) return OpenCached(v, c, node, p);
        UNICODE_STRING cached = {p->Bytes, p->Bytes, p->Name};
        AppendLink(links, p->Parent ? p->Parent->Ino : v->Fs.root.ino, &cached);
        if (!links->Remaining) return STATUS_SUCCESS;
    }
    while (!work->Done) {
        ULONG depth = work->Depth;
        FRAME *frame = &work->Stack[depth];
        int rc = f2_next(&v->Fs, &frame->Dir, &frame->Cursor, &work->Entry);
        if (rc == F2_END) {
            if (!depth) work->Done = TRUE;
            else --work->Depth;
            continue;
        }
        if (rc != F2_OK) return F2Status(v, rc);
        if (++work->Visited > WALK_ENTRIES) return STATUS_NOT_SUPPORTED;
        NTSTATUS status = F2DecodeName(&work->Entry, &name);
        if (status == STATUS_OBJECT_NAME_INVALID) {
            work->Skipped = TRUE;
            continue;
        }
        if (!NT_SUCCESS(status)) return status;
        ULONG start = frame->Length + (depth != 0);
        ULONG length = start + name.Length / sizeof(WCHAR);
        if (length > RTL_NUMBER_OF(work->Path)) {
            work->Skipped = TRUE;
            continue;
        }
        ULONG childId = work->Entry.ino;
        NAME_ROW *row = Remember(work, frame->Parent, childId, &name);
        if (links && childId == ino) {
            AppendLink(links, frame->Dir.ino, &name);
        }
        /* A regular file or symlink is a leaf. Unknown types and directories
         * require inode validation before descent. Never follow a symlink. */
        if ((work->Entry.type == F2_DENTRY_REGULAR || work->Entry.type == F2_DENTRY_SYMLINK) &&
            (links || childId != ino)) {
            if (links && !links->Remaining) return STATUS_SUCCESS;
            continue;
        }
        F2_NODE child;
        rc = f2_inode(&v->Fs, childId, &child);
        if (rc != F2_OK) return F2Status(v, rc);
        if (child.unsupported || (child.kind != F2_DIR && child.kind != F2_FILE)) {
            if (child.ino == ino) return STATUS_NOT_SUPPORTED;
            if (child.kind == F2_DIR) work->Skipped = TRUE;
            continue;
        }
        if (child.kind == F2_DIR || (!links && childId == ino)) {
            if (depth) work->Path[frame->Length] = L'\\';
            RtlCopyMemory(work->Path + start, name.Buffer, name.Length);
        }
        if (child.kind == F2_DIR) {
            for (ULONG i = 0; i <= depth; ++i)
                if (work->Stack[i].Dir.ino == childId) return STATUS_FILE_CORRUPT_ERROR;
            if (depth + 1 == WALK_DEPTH) {
                work->Skipped = TRUE;
            } else {
                FRAME *next = &work->Stack[++work->Depth];
                next->Dir = child;
                next->Cursor = 0;
                next->Length = length;
                next->Parent = row;
            }
        }
        if (links && !links->Remaining) return STATUS_SUCCESS;
        if (!links && childId == ino)
            return SavePath(c, node, &child, work->Path, length);
    }
    if (work->Skipped) return STATUS_NOT_SUPPORTED;
    return links ? STATUS_FILE_CORRUPT_ERROR : STATUS_OBJECT_NAME_NOT_FOUND;
}

static NTSTATUS LookupId(F2_VCB *v, ULONG ino, LINKS *links, F2_CCB *c, F2_NODE *node)
{
    if (ino == v->Fs.root.ino)
        return links ? STATUS_INVALID_PARAMETER : SavePath(c, node, &v->Fs.root, L"\\", 1);
    WALK *work = v->LinkIndex;
    if (!work) {
        work = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(WALK), F2_TAG);
        if (!work) return STATUS_INSUFFICIENT_RESOURCES;
        work->Path[0] = L'\\';
        work->Stack[0].Dir = v->Fs.root;
        work->Stack[0].Length = 1;
        v->LinkIndex = work;
    }
    NTSTATUS status = WalkNames(v, work, ino, links, c, node);
    if (work->Uncached || (!NT_SUCCESS(status) && !work->Done)) F2DropLinkIndex(v);
    return status;
}

NTSTATUS F2OpenId(F2_VCB *v, PCUNICODE_STRING id, F2_CCB *c, F2_NODE *node)
{
    USHORT bytes = id->Length;
    const WCHAR *p = id->Buffer;
    if ((bytes == 10 || bytes == 18) && p[0] == L'\\') {
        ++p;
        bytes -= sizeof(WCHAR);
    }
    if (bytes != 8 && bytes != 16) return STATUS_INVALID_PARAMETER;
    ULONG parts[4] = {0};
    RtlCopyMemory(parts, p, bytes);
    if (parts[0] < v->Fs.root.ino || parts[1] || parts[2] || parts[3])
        return STATUS_INVALID_PARAMETER;
    NTSTATUS status = F2OpenListedId(v, parts[0], c, node);
    if (status != STATUS_NOT_FOUND) return status;
    return LookupId(v, parts[0], NULL, c, node);
}

NTSTATUS F2QueryLinks(F2_VCB *v, const F2_CCB *ccb, BOOLEAN full, PVOID buffer, ULONG size, PULONG_PTR written)
{
    const F2_NODE *node = &ccb->Fcb->Node;
    LINKS out = {0};
    if (size < (ULONG)FIELD_OFFSET(FILE_LINKS_INFORMATION, Entry)) return STATUS_INFO_LENGTH_MISMATCH;
    if (!node->links || node->unsupported) return STATUS_NOT_SUPPORTED;
    out.Buffer = buffer;
    out.Size = size;
    out.Used = out.Needed = FIELD_OFFSET(FILE_LINKS_INFORMATION, Entry);
    out.Full = full;
    out.Remaining = node->kind == F2_DIR ? 1 : node->links;
    /* A single name proved by path resolution needs no volume-wide walk.
     * Do not trust i_pino or reconstruct the parent of a followed symlink. */
    if (ccb->ParentIno && node->links == 1 && node->kind != F2_DIR) {
        UNICODE_STRING name = ccb->Name;
        ULONG end = name.Length / sizeof(WCHAR), start = end;
        while (start && name.Buffer[start - 1] != L'\\') --start;
        if (!start || start == end) return STATUS_FILE_CORRUPT_ERROR;
        name.Buffer += start;
        name.Length = name.MaximumLength = (USHORT)((end - start) * sizeof(WCHAR));
        AppendLink(&out, ccb->ParentIno, &name);
    } else {
        NTSTATUS status = LookupId(v, node->ino, &out, NULL, NULL);
        if (!NT_SUCCESS(status)) return status;
    }
    PFILE_LINKS_INFORMATION header = buffer;
    header->BytesNeeded = out.Needed;
    header->EntriesReturned = out.Returned;
    *written = out.Used;
    return out.Used == out.Needed ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}
