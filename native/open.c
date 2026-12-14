/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* All opens share one stream header per inode. CCBs contain only handle-local
 * state. The volume handle has its own synthetic inode 0 and no data path. */
static VOID DestroyFcb(_In_ __drv_freesMem(Mem) F2_FCB *f)
{
    FsRtlTeardownPerStreamContexts(&f->Header);
    ExDeleteResourceLite(&f->Paging);
    ExDeleteResourceLite(&f->Resource);
    ExFreePoolWithTag(f, F2_TAG);
}

static NTSTATUS GetStream(F2_VCB *v, const F2_NODE *node, F2_FCB **result)
{
    for (PLIST_ENTRY link = v->Files.Flink; link != &v->Files; link = link->Flink) {
        F2_FCB *current = CONTAINING_RECORD(link, F2_FCB, Link);
        if (current->Node.ino == node->ino) {
            *result = current;
            return STATUS_SUCCESS;
        }
    }

    F2_FCB *f = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*f), F2_TAG);
    if (!f) return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS status = ExInitializeResourceLite(&f->Resource);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(f, F2_TAG);
        return status;
    }
    status = ExInitializeResourceLite(&f->Paging);
    if (!NT_SUCCESS(status)) {
        ExDeleteResourceLite(&f->Resource);
        ExFreePoolWithTag(f, F2_TAG);
        return status;
    }
    ExInitializeFastMutex(&f->Mutex);
    FsRtlSetupAdvancedHeader(&f->Header, &f->Mutex);
    f->Header.NodeTypeCode = (CSHORT)0x4632;
    f->Header.NodeByteSize = sizeof(*f);
    f->Header.IsFastIoPossible = FastIoIsNotPossible;
    f->Header.Resource = &f->Resource;
    f->Header.PagingIoResource = &f->Paging;
    if (node->kind == F2_FILE) {
        f->Header.FileSize.QuadPart = (LONGLONG)node->size;
        f->Header.ValidDataLength = f->Header.FileSize;
        f->Header.AllocationSize.QuadPart = (LONGLONG)((node->size + 4095) & ~UINT64_C(4095));
    }
    f->Node = *node;
    InsertTailList(&v->Files, &f->Link);
    *result = f;
    return STATUS_SUCCESS;
}

static VOID FreeOpen(_In_ __drv_freesMem(Mem) F2_CCB *c)
{
    if (c->Pattern.Buffer) ExFreePoolWithTag(c->Pattern.Buffer, F2_TAG);
    if (c->Name.Buffer) ExFreePoolWithTag(c->Name.Buffer, F2_TAG);
    ExFreePoolWithTag(c, F2_TAG);
}

PSECTION_OBJECT_POINTERS F2ReleaseFile(F2_VCB *v, PFILE_OBJECT file, BOOLEAN close)
{
    F2_CCB *c = file ? file->FsContext2 : NULL;
    if (!c) return NULL;
    F2_FCB *f = c->Fcb;
    if (!c->Cleaned) {
        if (v->LockOwner == file) F2Unlock(v);
        IoRemoveShareAccess(file, &f->Share);
        c->Cleaned = TRUE;
        NT_ASSERT(v->ActiveOpens != 0 && f->ActiveOpens != 0);
        --v->ActiveOpens;
        --f->ActiveOpens;
        F2Trace(v, L"cleanup", c, 0);
        SetFlag(file->Flags, FO_CLEANUP_COMPLETE);
        /* Only the pending CLEANUP can keep this open alive for an
         * out-of-gate MM call. Never pass a pointer out on final CLOSE. */
        if (!close && !c->Volume && f->Node.kind == F2_FILE && !f->ActiveOpens &&
            (f->Sections.DataSectionObject || f->Sections.ImageSectionObject))
            return &f->Sections;
    }
    if (!close) return NULL;
    file->FsContext2 = NULL;
    file->FsContext = NULL;
    file->SectionObjectPointer = NULL;
    NT_ASSERT(v->FileObjects > v->ActiveOpens);
    --v->FileObjects;
    F2Trace(v, L"close", c, 0);
    FreeOpen(c);
    if (--f->References == 0) {
        NT_ASSERT(!f->ActiveOpens);
        RemoveEntryList(&f->Link);
        DestroyFcb(f);
    }
    return NULL;
}

/* Exact matches take precedence. Do not pick a file arbitrarily if multiple
 * on-disk names have the same case-insensitive spelling. */
static NTSTATUS Child(F2_VCB *v, F2_NODE *node, UNICODE_STRING *part, BOOLEAN sensitive)
{
    F2_ENTRY entry;
    WCHAR wide[F2_NAME_MAX + 1];
    WCHAR spelling[F2_NAME_MAX + 1];
    UNICODE_STRING candidate = { 0, sizeof(wide), wide };
    uint64_t cursor = 0;
    uint32_t found = 0;
    BOOLEAN ambiguous = FALSE;
    if (node->kind != F2_DIR) return STATUS_NOT_A_DIRECTORY;
    if (node->unsupported) return STATUS_NOT_SUPPORTED;

    for (;;) {
        int rc = f2_next(&v->Fs, node, &cursor, &entry);
        if (rc == F2_END) break;
        if (rc != F2_OK) return F2Status(v, rc);
        NTSTATUS status = F2DecodeName(&entry, &candidate);
        if (status == STATUS_OBJECT_NAME_INVALID) continue;
        if (!NT_SUCCESS(status)) return status;
        if (candidate.Length != part->Length) continue;
        if (RtlEqualUnicodeString(&candidate, part, FALSE)) {
            found = entry.ino;
            ambiguous = FALSE;
            RtlCopyMemory(spelling, candidate.Buffer, part->Length);
            break;
        }
        if (!sensitive && RtlEqualUnicodeString(&candidate, part, TRUE)) {
            if (found != 0) ambiguous = TRUE;
            found = entry.ino;
            RtlCopyMemory(spelling, candidate.Buffer, part->Length);
        }
    }
    if (ambiguous) return STATUS_OBJECT_NAME_COLLISION;
    if (!found) return STATUS_OBJECT_NAME_NOT_FOUND;
    RtlCopyMemory(part->Buffer, spelling, part->Length);
    return F2Status(v, f2_inode(&v->Fs, found, node));
}

static NTSTATUS Resolve(F2_VCB *v, PIO_STACK_LOCATION sp, F2_CCB *c, F2_NODE *node)
{
    PFILE_OBJECT file = sp->FileObject;
    PFILE_OBJECT relative = file->RelatedFileObject;
    UNICODE_STRING supplied = file->FileName;
    BOOLEAN sensitive = BooleanFlagOn(sp->Flags, SL_CASE_SENSITIVE);
    F2_CCB *parent = NULL;
    ULONG base = 0, slash = 0;
    if (supplied.Length % sizeof(WCHAR) || (supplied.Length && !supplied.Buffer))
        return STATUS_OBJECT_NAME_INVALID;
    if (relative) {
        if (relative->Vpb != v->Vpb || !relative->FsContext2)
            return STATUS_INVALID_PARAMETER;
        parent = relative->FsContext2;
        if (parent->Cleaned || parent->Fcb != relative->FsContext)
            return STATUS_FILE_CLOSED;
        if (supplied.Length && (supplied.Buffer[0] == L'\\' || parent->Volume ||
            parent->Fcb->Node.kind != F2_DIR)) return STATUS_OBJECT_PATH_INVALID;
        base = parent->Name.Length;
        if (supplied.Length && base > sizeof(WCHAR)) slash = sizeof(WCHAR);
    } else if (supplied.Length && supplied.Buffer[0] != L'\\') {
        return STATUS_OBJECT_PATH_SYNTAX_BAD;
    }

    if (!supplied.Length && (!parent || parent->Volume)) {
        RtlZeroMemory(node, sizeof(*node));
        node->size = v->Fs.bytes;
        node->kind = F2_FILE;
        c->Volume = TRUE;
        return STATUS_SUCCESS;
    }
    *node = parent ? parent->Fcb->Node : v->Fs.root;
    BOOLEAN trailing = (supplied.Length >= sizeof(WCHAR) &&
        (parent || supplied.Length > sizeof(WCHAR)) &&
        supplied.Buffer[supplied.Length / sizeof(WCHAR) - 1] == L'\\');
    if (trailing) supplied.Length -= sizeof(WCHAR);
    ULONG bytes = base + slash + supplied.Length;
    if (bytes > F2_PATH_BYTES) return STATUS_NAME_TOO_LONG;
    PWCHAR full = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes + sizeof(WCHAR), F2_TAG);
    if (!full) return STATUS_INSUFFICIENT_RESOURCES;
    c->Name.Buffer = full;
    c->Name.MaximumLength = (USHORT)(bytes + sizeof(WCHAR));
    if ((base && !NT_SUCCESS(RtlAppendUnicodeStringToString(&c->Name, &parent->Name))) ||
        (slash && !NT_SUCCESS(RtlAppendUnicodeToString(&c->Name, L"\\"))) ||
        (supplied.Length && !NT_SUCCESS(RtlAppendUnicodeStringToString(&c->Name, &supplied))) ||
        c->Name.Length != bytes)
        return STATUS_NAME_TOO_LONG;
    ULONG n = bytes / sizeof(WCHAR);
    ULONG pos = relative ? (base + slash) / sizeof(WCHAR) : 1;
    while (pos < n) {
        ULONG start = pos;
        while (pos < n && full[pos] != L'\\') ++pos;
        if (pos == start || pos - start > F2_NAME_MAX) return STATUS_OBJECT_NAME_INVALID;
        UNICODE_STRING part;
        part.Length = part.MaximumLength = (USHORT)((pos - start) * sizeof(WCHAR));
        part.Buffer = full + start;
        NTSTATUS status = Child(v, node, &part, sensitive);
        if (status == STATUS_OBJECT_NAME_NOT_FOUND && pos < n) return STATUS_OBJECT_PATH_NOT_FOUND;
        if (!NT_SUCCESS(status)) return status;
        ++pos;
    }
    if (trailing && node->kind != F2_DIR) return STATUS_NOT_A_DIRECTORY;
    if (node->unsupported || node->kind == F2_SPECIAL) return STATUS_NOT_SUPPORTED;
    return STATUS_SUCCESS;
}

NTSTATUS F2Open(F2_VCB *v, PIO_STACK_LOCATION sp)
{
    PFILE_OBJECT file = sp->FileObject;
    ULONG opt = sp->Parameters.Create.Options;
    ULONG disposition = opt >> 24;
    ACCESS_MASK access = sp->Parameters.Create.SecurityContext->DesiredAccess;
    const ACCESS_MASK mutations = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
        FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER |
        GENERIC_WRITE | GENERIC_ALL;

    if (v->LockOwner || v->Removing) return STATUS_ACCESS_DENIED;
    if (FlagOn(sp->Flags, SL_OPEN_TARGET_DIRECTORY | SL_OPEN_PAGING_FILE) ||
        FlagOn(opt, FILE_DELETE_ON_CLOSE) || (disposition != FILE_OPEN && disposition != FILE_OPEN_IF) ||
        FlagOn(access, mutations)) return STATUS_MEDIA_WRITE_PROTECTED;
    if (FlagOn(opt, FILE_OPEN_BY_FILE_ID) || sp->Parameters.Create.EaLength != 0)
        return STATUS_NOT_SUPPORTED;
    if (FlagOn(access, MAXIMUM_ALLOWED))
        access = (access & ~MAXIMUM_ALLOWED) | FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;

    F2_CCB *c = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*c), F2_TAG);
    if (!c) return STATUS_INSUFFICIENT_RESOURCES;
    F2_NODE node;
    NTSTATUS status = Resolve(v, sp, c, &node);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND && disposition == FILE_OPEN_IF)
        status = STATUS_MEDIA_WRITE_PROTECTED;
    if (NT_SUCCESS(status) && node.kind == F2_DIR && FlagOn(opt, FILE_NON_DIRECTORY_FILE))
        status = STATUS_FILE_IS_A_DIRECTORY;
    if (NT_SUCCESS(status) && node.kind != F2_DIR && FlagOn(opt, FILE_DIRECTORY_FILE))
        status = STATUS_NOT_A_DIRECTORY;
    F2_FCB *f = NULL;
    if (NT_SUCCESS(status)) status = GetStream(v, &node, &f);
    if (!NT_SUCCESS(status)) {
        FreeOpen(c);
        return status;
    }
    if (f->Share.OpenCount) {
        status = IoCheckShareAccess(access, sp->Parameters.Create.ShareAccess, file, &f->Share, TRUE);
        if (!NT_SUCCESS(status)) {
            FreeOpen(c);
            return status;
        }
    } else {
        IoSetShareAccess(access, sp->Parameters.Create.ShareAccess, file, &f->Share);
    }
    ++f->References;
    ++f->ActiveOpens;
    ++v->FileObjects;
    ++v->ActiveOpens;
    c->OpenId = ++v->NextOpenId;
    c->Fcb = f;
    c->Access = access;
    c->FirstQuery = TRUE;
    file->FsContext = f;
    file->FsContext2 = c;
    file->Vpb = v->Vpb;
    file->SectionObjectPointer = &f->Sections;
    if (c->Volume) SetFlag(file->Flags, FO_VOLUME_OPEN);
    if (FlagOn(sp->Flags, SL_CASE_SENSITIVE)) SetFlag(file->Flags, FO_OPENED_CASE_SENSITIVE);
    return STATUS_SUCCESS;
}
