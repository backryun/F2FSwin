/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* An inode's parent/name hint cannot describe all hard links. Walk the
 * mounted namespace under Gate, without recursion and with a bounded name
 * index. F2YieldGate lets other requests in between two entries.
 * Do not turn a raw number supplied by a caller into an inode read. */
#define WALK_DEPTH 128u
#define ID_BUCKETS 4096u
#define PAGE_BYTES 65536u
#define MAX_PAGES 512u /* 32 MiB, about 500,000 names of 20 characters */
#define SEEN_BUCKETS 64u
#define SEEN_BYTES 4080u
#define SEEN_INODES (SEEN_BYTES * 8u)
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
/* One bit per inode number, only for ranges that contain directories. */
typedef struct _SEEN {
    struct _SEEN *Next;
    ULONG Range;
    UCHAR Bits[SEEN_BYTES];
} SEEN;
/* The parser and its pages belong to the walk. Requests that run while it
 * has released Gate would otherwise evict them, and the other way round. */
typedef struct {
    F2_VOLUME Fs;
    UCHAR Pages[F2_CACHE_PAGES][F2_MAX_BLOCK];
    FRAME Stack[WALK_DEPTH];
    WCHAR Path[F2_PATH_BYTES / sizeof(WCHAR)];
    WCHAR Name[F2_NAME_MAX + 1];
    F2_ENTRY Entry;
    ULONG Depth;
    BOOLEAN Skipped, Done;
    SEEN *Seen[SEEN_BUCKETS];
} WALK;
/* Every name up to the current position of Walk has a row. Requests share
 * the index and extend it until the name pages run out. */
typedef struct _F2_LINK_INDEX {
    WALK Walk;
    ULONG Pages;
    NAME_PAGE *Page;
    struct { NAME_ROW *First, *Last; } Bucket[ID_BUCKETS];
} INDEX;
typedef struct {
    PUCHAR Buffer;
    ULONG Size, Used, Needed, Previous, Returned, Remaining;
    BOOLEAN Full;
} LINKS;

static VOID FreeSeen(WALK *work)
{
    for (ULONG i = 0; i < SEEN_BUCKETS; ++i) {
        while (work->Seen[i]) {
            SEEN *map = work->Seen[i];
            work->Seen[i] = map->Next;
            ExFreePoolWithTag(map, F2_TAG);
        }
    }
}

static VOID FreeIndex(F2_VCB *v)
{
    INDEX *index = v->LinkIndex;
    if (!index) return;
    v->LinkIndex = NULL;
    while (index->Page) {
        NAME_PAGE *page = index->Page;
        index->Page = page->Older;
        ExFreePoolWithTag(page, F2_TAG);
    }
    FreeSeen(&index->Walk);
    ExFreePoolWithTag(index, F2_TAG);
}

VOID F2DropLinkIndex(F2_VCB *v)
{
    ++v->LinkEpoch;
    FreeIndex(v);
}

/* A directory has one name. Do not list its contents again if a damaged
 * volume gives it another, or the walk could take exponential time. */
static NTSTATUS Enter(WALK *work, ULONG ino, BOOLEAN *again)
{
    ULONG range = ino / SEEN_INODES, bit = ino % SEEN_INODES;
    SEEN **first = &work->Seen[range % SEEN_BUCKETS], *map = *first;
    while (map && map->Range != range) map = map->Next;
    if (!map) {
        map = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*map), F2_TAG);
        if (!map) return STATUS_INSUFFICIENT_RESOURCES;
        map->Range = range;
        map->Next = *first;
        *first = map;
    }
    *again = (map->Bits[bit / 8] >> (bit % 8)) & 1;
    map->Bits[bit / 8] |= (UCHAR)(1u << (bit % 8));
    return STATUS_SUCCESS;
}

/* Continue past a full index without changing it. The copy refers to no
 * name row: the parents left in its stack are only passed to Remember. */
static WALK *CopyWalk(const WALK *source)
{
    WALK *work = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*work), F2_TAG);
    if (!work) return NULL;
    RtlCopyMemory(work, source, sizeof(*work));
    work->Fs.scratch = work->Pages;
    RtlZeroMemory(work->Seen, sizeof(work->Seen));
    for (ULONG i = 0; i < SEEN_BUCKETS; ++i) {
        for (const SEEN *map = source->Seen[i]; map; map = map->Next) {
            SEEN *copy = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*copy), F2_TAG);
            if (!copy) {
                FreeSeen(work);
                ExFreePoolWithTag(work, F2_TAG);
                return NULL;
            }
            RtlCopyMemory(copy, map, sizeof(*copy));
            copy->Next = work->Seen[i];
            work->Seen[i] = copy;
        }
    }
    return work;
}

/* Reserve space for the longest name before reading an entry. An index
 * that cannot grow then ends between two entries and has no gaps. */
#define ROW_BYTES(n) ((FIELD_OFFSET(NAME_ROW, Name) + (n) + 7u) & ~7u)
static BOOLEAN MakeRoom(INDEX *index)
{
    NAME_PAGE *page = index->Page;
    if (page && PAGE_BYTES - page->Used >= ROW_BYTES(F2_NAME_MAX * sizeof(WCHAR))) return TRUE;
    if (index->Pages == MAX_PAGES) return FALSE;
    page = ExAllocatePool2(POOL_FLAG_PAGED, PAGE_BYTES, F2_TAG);
    if (!page) return FALSE;
    page->Older = index->Page;
    page->Used = sizeof(*page);
    index->Page = page;
    ++index->Pages;
    return TRUE;
}

/* Pointers into these pages stay stable for the lifetime of the index.
 * Keep encounter order within each bucket, including hash collisions. */
static NAME_ROW *Remember(INDEX *index, NAME_ROW *parent, ULONG ino, PCUNICODE_STRING name)
{
    if (!index) return NULL;
    NAME_PAGE *page = index->Page;
    NAME_ROW *row = (NAME_ROW *)((PUCHAR)page + page->Used);
    page->Used += ROW_BYTES(name->Length);
    row->Parent = parent;
    row->Ino = ino;
    row->Bytes = name->Length;
    RtlCopyMemory(row->Name, name->Buffer, name->Length);
    ULONG bucket = ino % ID_BUCKETS;
    if (index->Bucket[bucket].Last) index->Bucket[bucket].Last->Next = row;
    else index->Bucket[bucket].First = row;
    index->Bucket[bucket].Last = row;
    return row;
}

C_ASSERT(FIELD_OFFSET(FILE_LINKS_INFORMATION, Entry) == 8);
C_ASSERT(FIELD_OFFSET(FILE_LINKS_FULL_ID_INFORMATION, Entry) == 8);
C_ASSERT(FIELD_OFFSET(FILE_LINK_ENTRY_INFORMATION, NextEntryOffset) == 0);
C_ASSERT(FIELD_OFFSET(FILE_LINK_ENTRY_FULL_ID_INFORMATION, NextEntryOffset) == 0);

/* MS-FSCC counts UTF-16 code units here. Return only a prefix of complete
 * entries, even when a later, shorter name would fit the remaining space. */
static NTSTATUS AppendLink(LINKS *out, ULONG parent, PCUNICODE_STRING name)
{
    ULONG header = out->Full ? FIELD_OFFSET(FILE_LINK_ENTRY_FULL_ID_INFORMATION, FileName) :
                               FIELD_OFFSET(FILE_LINK_ENTRY_INFORMATION, FileName);
    ULONG bytes = (header + name->Length + 7u) & ~7u;
    if (bytes > MAXULONG - out->Needed) return STATUS_NOT_SUPPORTED;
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
    out->Needed += bytes;
    --out->Remaining;
    return STATUS_SUCCESS;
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

static NTSTATUS NotListed(const WALK *work, const LINKS *links)
{
    if (work->Skipped) return STATUS_NOT_SUPPORTED;
    return links ? STATUS_FILE_CORRUPT_ERROR : STATUS_OBJECT_NAME_NOT_FOUND;
}

/* STATUS_MORE_ENTRIES from this function and from Step means that the
 * request needs names beyond the current position. */
static NTSTATUS FindListed(F2_VCB *v, const INDEX *index, ULONG ino, LINKS *links, F2_CCB *c, F2_NODE *node)
{
    for (const NAME_ROW *p = index->Bucket[ino % ID_BUCKETS].First; p; p = p->Next) {
        if (p->Ino != ino) continue;
        if (!links) return OpenCached(v, c, node, p);
        UNICODE_STRING cached = {p->Bytes, p->Bytes, (PWCHAR)p->Name};
        NTSTATUS status = AppendLink(links, p->Parent ? p->Parent->Ino : v->Fs.root.ino, &cached);
        if (!NT_SUCCESS(status) || !links->Remaining) return status;
    }
    return index->Walk.Done ? NotListed(&index->Walk, links) : STATUS_MORE_ENTRIES;
}

/* Read one entry. Index is NULL when work is a private copy. */
static NTSTATUS Step(F2_VCB *v, WALK *work, INDEX *index, ULONG ino, LINKS *links, F2_CCB *c, F2_NODE *node)
{
    ULONG depth = work->Depth;
    FRAME *frame = &work->Stack[depth];
    int rc = f2_next(&work->Fs, &frame->Dir, &frame->Cursor, &work->Entry);
    if (rc == F2_END) {
        if (depth) {
            --work->Depth;
            return STATUS_MORE_ENTRIES;
        }
        work->Done = TRUE;
        return NotListed(work, links);
    }
    if (rc != F2_OK) return F2Status(v, rc);
    UNICODE_STRING name = {0, sizeof(work->Name), work->Name};
    NTSTATUS status = F2DecodeName(&work->Entry, &name);
    if (status == STATUS_OBJECT_NAME_INVALID) {
        work->Skipped = TRUE;
        return STATUS_MORE_ENTRIES;
    }
    if (!NT_SUCCESS(status)) return status;
    ULONG start = frame->Length + (depth != 0);
    ULONG length = start + name.Length / sizeof(WCHAR);
    if (length > RTL_NUMBER_OF(work->Path)) {
        work->Skipped = TRUE;
        return STATUS_MORE_ENTRIES;
    }
    ULONG childId = work->Entry.ino;
    NAME_ROW *row = Remember(index, frame->Parent, childId, &name);
    if (links && childId == ino) {
        status = AppendLink(links, frame->Dir.ino, &name);
        if (!NT_SUCCESS(status)) return status;
    }
    /* A regular file or symlink is a leaf. Unknown types and directories
     * require inode validation before descent. Never follow a symlink. */
    if ((work->Entry.type == F2_DENTRY_REGULAR || work->Entry.type == F2_DENTRY_SYMLINK) &&
        (links || childId != ino))
        return links && !links->Remaining ? STATUS_SUCCESS : STATUS_MORE_ENTRIES;
    F2_NODE child;
    rc = f2_inode(&work->Fs, childId, &child);
    if (rc != F2_OK) return F2Status(v, rc);
    if (child.unsupported || (child.kind != F2_DIR && child.kind != F2_FILE)) {
        if (child.ino == ino) return STATUS_NOT_SUPPORTED;
        if (child.kind == F2_DIR) work->Skipped = TRUE;
        return STATUS_MORE_ENTRIES;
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
            BOOLEAN again;
            status = Enter(work, childId, &again);
            if (!NT_SUCCESS(status)) return status;
            if (!again) {
                FRAME *next = &work->Stack[++work->Depth];
                next->Dir = child;
                next->Cursor = 0;
                next->Length = length;
                next->Parent = row;
            }
        }
    }
    if (links && !links->Remaining) return STATUS_SUCCESS;
    if (!links && childId == ino) return SavePath(c, node, &child, work->Path, length);
    return STATUS_MORE_ENTRIES;
}

static NTSTATUS LookupId(F2_VCB *v, PIRP irp, const F2_CCB *handle, ULONG ino, LINKS *links,
                         F2_CCB *c, F2_NODE *node)
{
    if (ino == v->Fs.root.ino)
        return links ? STATUS_INVALID_PARAMETER : SavePath(c, node, &v->Fs.root, L"\\", 1);
    LINKS empty = {0};
    if (links) empty = *links;
    ULONGLONG since = 0;
    WALK *tail = NULL;
    BOOLEAN again;
    NTSTATUS status;
    do {
        if (tail) {
            FreeSeen(tail);
            ExFreePoolWithTag(tail, F2_TAG);
            tail = NULL;
        }
        if (links) *links = empty;
        INDEX *index = v->LinkIndex;
        if (!index) {
            index = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(INDEX), F2_TAG);
            if (!index) return STATUS_INSUFFICIENT_RESOURCES;
            F2CopyParser(&index->Walk.Fs, &v->Fs, index->Walk.Pages);
            index->Walk.Path[0] = L'\\';
            index->Walk.Stack[0].Dir = v->Fs.root;
            index->Walk.Stack[0].Length = 1;
            v->LinkIndex = index;
        }
        ULONG epoch = v->LinkEpoch;
        again = FALSE;
        status = FindListed(v, index, ino, links, c, node);
        while (status == STATUS_MORE_ENTRIES) {
            BOOLEAN released;
            status = F2YieldGate(v, handle, irp, &since, &released);
            if (!NT_SUCCESS(status)) break; /* The index can be continued, or is gone. */
            /* Another request may have extended or dropped the index. A
             * private walk stays valid until the volume is verified. */
            again = released && (!tail || v->LinkEpoch != epoch);
            if (again) break;
            if (!tail && !MakeRoom(index)) {
                tail = CopyWalk(&index->Walk);
                if (!tail) {
                    status = STATUS_INSUFFICIENT_RESOURCES;
                    break;
                }
            }
            status = Step(v, tail ? tail : &index->Walk, tail ? NULL : index, ino, links, c, node);
            /* A failed step can leave an entry half processed. */
            if (!tail && !NT_SUCCESS(status) && !index->Walk.Done) FreeIndex(v);
        }
    } while (again);
    if (tail) {
        FreeSeen(tail);
        ExFreePoolWithTag(tail, F2_TAG);
    }
    return status;
}

NTSTATUS F2OpenId(F2_VCB *v, PIRP irp, PCUNICODE_STRING id, F2_CCB *c, F2_NODE *node)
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
    return LookupId(v, irp, c, parts[0], NULL, c, node);
}

NTSTATUS F2QueryLinks(F2_VCB *v, PIRP irp, const F2_CCB *ccb, BOOLEAN full, PVOID buffer, ULONG size,
                      PULONG_PTR written)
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
    NTSTATUS status;
    /* A single name proved by path resolution needs no volume-wide walk.
     * Do not trust i_pino or reconstruct the parent of a followed symlink. */
    if (ccb->ParentIno && node->links == 1 && node->kind != F2_DIR) {
        UNICODE_STRING name = ccb->Name;
        ULONG end = name.Length / sizeof(WCHAR), start = end;
        while (start && name.Buffer[start - 1] != L'\\') --start;
        if (!start || start == end) return STATUS_FILE_CORRUPT_ERROR;
        name.Buffer += start;
        name.Length = name.MaximumLength = (USHORT)((end - start) * sizeof(WCHAR));
        status = AppendLink(&out, ccb->ParentIno, &name);
    } else {
        status = LookupId(v, irp, ccb, node->ino, &out, NULL, NULL);
    }
    if (!NT_SUCCESS(status)) return status;
    PFILE_LINKS_INFORMATION header = buffer;
    header->BytesNeeded = out.Needed;
    header->EntriesReturned = out.Returned;
    *written = out.Used;
    return out.Used == out.Needed ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}
