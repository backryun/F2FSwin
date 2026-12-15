/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* An inode's parent/name hint cannot describe all hard links. Walk the
 * mounted namespace under Gate, with a bounded work budget and no recursion.
 * Do not turn a raw number supplied by a caller into an inode read. */
#define WALK_DEPTH 128u
#define WALK_ENTRIES 65536u
typedef struct {
    F2_NODE Dir;
    uint64_t Cursor;
    ULONG Length;
} FRAME;
typedef struct {
    FRAME Stack[WALK_DEPTH];
    WCHAR Path[F2_PATH_BYTES / sizeof(WCHAR)];
    WCHAR Name[F2_NAME_MAX + 1];
    F2_ENTRY Entry;
} WALK;
typedef struct {
    PUCHAR Buffer;
    ULONG Size, Used, Needed, Previous, Returned, Remaining;
    BOOLEAN Full;
} LINKS;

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

static NTSTATUS SavePath(F2_CCB *c, F2_NODE *node, const F2_NODE *found, const WALK *work, ULONG length)
{
    USHORT bytes = (USHORT)(length * sizeof(WCHAR));
    PWCHAR name = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes + sizeof(WCHAR), F2_TAG);
    if (!name) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(name, work->Path, bytes);
    c->Name.Buffer = name;
    c->Name.Length = bytes;
    c->Name.MaximumLength = bytes + sizeof(WCHAR);
    *node = *found;
    return STATUS_SUCCESS;
}

static NTSTATUS WalkNames(F2_VCB *v, WALK *work, ULONG ino, LINKS *links, F2_CCB *c, F2_NODE *node)
{
    ULONG depth = 0, visited = 0;
    BOOLEAN skipped = FALSE;
    UNICODE_STRING name = {0, sizeof(work->Name), work->Name};
    work->Path[0] = L'\\';
    work->Stack[0].Dir = v->Fs.root;
    work->Stack[0].Length = 1;
    if (ino == v->Fs.root.ino)
        return links ? STATUS_INVALID_PARAMETER : SavePath(c, node, &v->Fs.root, work, 1);

    for (;;) {
        FRAME *frame = &work->Stack[depth];
        int rc = f2_next(&v->Fs, &frame->Dir, &frame->Cursor, &work->Entry);
        if (rc == F2_END) {
            if (!depth) break;
            --depth;
            continue;
        }
        if (rc != F2_OK) return F2Status(v, rc);
        if (++visited > WALK_ENTRIES) return STATUS_NOT_SUPPORTED;
        NTSTATUS status = F2DecodeName(&work->Entry, &name);
        if (status == STATUS_OBJECT_NAME_INVALID) {
            skipped = TRUE;
            continue;
        }
        if (!NT_SUCCESS(status)) return status;
        ULONG start = frame->Length + (depth != 0);
        ULONG length = start + name.Length / sizeof(WCHAR);
        if (length > RTL_NUMBER_OF(work->Path)) {
            skipped = TRUE;
            continue;
        }
        if (links && work->Entry.ino == ino) {
            AppendLink(links, frame->Dir.ino, &name);
            if (!links->Remaining) return STATUS_SUCCESS;
            continue;
        }
        F2_NODE child;
        rc = f2_inode(&v->Fs, work->Entry.ino, &child);
        if (rc != F2_OK) return F2Status(v, rc);
        if (child.unsupported || (child.kind != F2_DIR && child.kind != F2_FILE)) {
            if (child.ino == ino) return STATUS_NOT_SUPPORTED;
            if (child.kind == F2_DIR) skipped = TRUE;
            continue;
        }
        if (child.kind != F2_DIR && child.ino != ino) continue;
        if (depth) work->Path[frame->Length] = L'\\';
        RtlCopyMemory(work->Path + start, name.Buffer, name.Length);
        if (!links && child.ino == ino)
            return SavePath(c, node, &child, work, length);
        for (ULONG i = 0; i <= depth; ++i)
            if (work->Stack[i].Dir.ino == child.ino) return STATUS_FILE_CORRUPT_ERROR;
        if (depth + 1 == WALK_DEPTH) {
            skipped = TRUE;
            continue;
        }
        FRAME *next = &work->Stack[++depth];
        next->Dir = child;
        next->Cursor = 0;
        next->Length = length;
    }
    if (skipped) return STATUS_NOT_SUPPORTED;
    return links ? STATUS_FILE_CORRUPT_ERROR : STATUS_OBJECT_NAME_NOT_FOUND;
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
    WALK *work = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(WALK), F2_TAG);
    if (!work) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = WalkNames(v, work, parts[0], NULL, c, node);
    ExFreePoolWithTag(work, F2_TAG);
    return status;
}

NTSTATUS F2QueryLinks(F2_VCB *v, const F2_NODE *node, BOOLEAN full, PVOID buffer, ULONG size, PULONG_PTR written)
{
    LINKS out = {0};
    if (size < (ULONG)FIELD_OFFSET(FILE_LINKS_INFORMATION, Entry)) return STATUS_INFO_LENGTH_MISMATCH;
    if (!node->links || node->unsupported) return STATUS_NOT_SUPPORTED;
    out.Buffer = buffer;
    out.Size = size;
    out.Used = out.Needed = FIELD_OFFSET(FILE_LINKS_INFORMATION, Entry);
    out.Full = full;
    out.Remaining = node->kind == F2_DIR ? 1 : node->links;
    WALK *work = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(WALK), F2_TAG);
    if (!work) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = WalkNames(v, work, node->ino, &out, NULL, NULL);
    ExFreePoolWithTag(work, F2_TAG);
    if (!NT_SUCCESS(status)) return status;
    PFILE_LINKS_INFORMATION header = buffer;
    header->BytesNeeded = out.Needed;
    header->EntriesReturned = out.Returned;
    *written = out.Used;
    return out.Used == out.Needed ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}
