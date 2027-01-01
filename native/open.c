/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

static VOID FreeLocks(F2_FCB *f)
{
    PFILE_LOCK locks = f->Locks;
    f->Locks = NULL;
    if (locks) FsRtlFreeFileLock(locks);
}

/* No new requests are admitted after detach. Finish outstanding lock
 * requests even if the process holding a conflicting lock stays alive. */
VOID F2DropLocks(F2_VCB *v)
{
    for (PLIST_ENTRY link = v->Files.Flink; link != &v->Files; link = link->Flink) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        FreeLocks(f);
    }
}

/* All opens share one stream header per inode. CCBs contain only handle-local
 * state. The volume handle has its own synthetic inode 0 and no data path. */
static VOID DestroyFcb(_In_ __drv_freesMem(Mem) F2_FCB *f)
{
    FreeLocks(f);
    FsRtlTeardownPerStreamContexts(&f->Header);
    ExDeleteResourceLite(&f->Paging);
    ExDeleteResourceLite(&f->Resource);
    ExFreePoolWithTag(f, F2_TAG);
}

static VOID UnlinkNumber(F2_VCB *v, F2_FCB *f)
{
    F2_FCB **link = &v->Streams[f->Node.ino % F2_STREAM_BUCKETS];
    while (*link != f) link = &(*link)->Next;
    *link = f->Next;
}

static VOID UnlinkStream(F2_VCB *v, F2_FCB *f)
{
    if (!f->Gone) UnlinkNumber(v, f);
    RemoveEntryList(&f->Link);
}

F2_FCB *F2FindStream(F2_VCB *v, ULONG ino)
{
    F2_FCB *f = v->Streams[ino % F2_STREAM_BUCKETS];
    while (f && f->Node.ino != ino) f = f->Next;
    return f;
}

/* The inode is gone, and another file can get its number. Handles that are
 * still open keep the stream, but nobody finds it any more. */
VOID F2ForgetStream(F2_VCB *v, F2_FCB *f)
{
    if (f->Gone) return;
    UnlinkNumber(v, f);
    f->Gone = TRUE;
}

VOID F2SetNode(F2_VCB *v, F2_FCB *f, const F2_NODE *node)
{
    f->Node = *node;
    if (node->kind != F2_FILE) return;
    uint64_t mask = v->Fs.block_size - 1u;
    f->Header.AllocationSize.QuadPart = (LONGLONG)((node->size + mask) & ~mask);
    f->Header.FileSize.QuadPart = (LONGLONG)node->size;
    f->Header.ValidDataLength = f->Header.FileSize;
}

BOOLEAN F2ReserveName(F2_CCB *c, PCUNICODE_STRING path)
{
    if (path->Length + sizeof(WCHAR) <= c->Name.MaximumLength) return TRUE;
    PWCHAR buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, path->Length + sizeof(WCHAR), F2_TAG);
    if (!buffer) return FALSE;
    RtlCopyMemory(buffer, c->Name.Buffer, c->Name.Length);
    ExFreePoolWithTag(c->Name.Buffer, F2_TAG);
    c->Name.Buffer = buffer;
    c->Name.MaximumLength = path->Length + sizeof(WCHAR);
    return TRUE;
}

VOID F2SetName(F2_CCB *c, PCUNICODE_STRING path, ULONG parent)
{
    NT_ASSERT(path->Length + sizeof(WCHAR) <= c->Name.MaximumLength);
    c->ParentIno = parent;
    RtlCopyMemory(c->Name.Buffer, path->Buffer, path->Length);
    c->Name.Length = path->Length;
}

static VOID TakeKept(F2_VCB *v, F2_FCB *f)
{
    RemoveEntryList(&f->Kept);
    InitializeListHead(&f->Kept);
    --v->KeptCount;
}

/* Filters attach their own state to a stream. Building and freeing it takes
 * them longer than the rest of an open and makes threads wait for each other.
 * Keep the streams closed last for the next open. The caller frees the result. */
#define KEPT_STREAMS 4096u /* Under 1 KiB of nonpaged pool each */
static F2_FCB *ReleaseStream(F2_VCB *v, F2_FCB *f)
{
    if (--f->References) return NULL;
    NT_ASSERT(!f->ActiveOpens);
    if (f->PagesLead) F2ForgetPages(v, f);
    if (!v->Dismounted && !v->DismountPending && !v->Purging && !f->CacheDisabled && !f->Gone) {
        InsertHeadList(&v->Kept, &f->Kept);
        if (++v->KeptCount <= KEPT_STREAMS) return NULL;
        f = CONTAINING_RECORD(v->Kept.Blink, F2_FCB, Kept);
        TakeKept(v, f);
    }
    UnlinkStream(v, f);
    return f;
}

VOID F2DropKeptStreams(F2_VCB *v)
{
    while (!IsListEmpty(&v->Kept)) {
        F2_FCB *f = CONTAINING_RECORD(v->Kept.Flink, F2_FCB, Kept);
        TakeKept(v, f);
        UnlinkStream(v, f);
        DestroyFcb(f);
    }
}

/* Send what programs changed through mappings to the engine. Windows does it
 * by itself as well, but takes up to five minutes. The caller keeps the
 * stream. It may have locked it, which Gate must not wait for. CcFlushCache
 * would miss pages that a process has changed in a view it still uses. */
NTSTATUS F2WritePages(F2_VCB *v, F2_FCB *f, LONGLONG offset, ULONG length)
{
    IO_STATUS_BLOCK result = {0};
    LARGE_INTEGER at;
    at.QuadPart = offset;
    ExReleaseResourceLite(&v->Gate);
    ExAcquireResourceExclusiveLite(&f->Resource, TRUE);
    __try {
        CcCoherencyFlushAndPurgeCache(&f->Sections, length ? &at : NULL, length, &result, CC_FLUSH_AND_PURGE_NO_PURGE |
            (MmDoesFileHaveUserWritableReferences(&f->Sections) ? 0 : CC_FLUSH_AND_PURGE_WRITEABLE_VIEWS_NOTSEEN));
    } __finally {
        ExReleaseResourceLite(&f->Resource);
        F2AcquireGate(v);
        F2AwaitChanges(v);
    }
    return result.Status;
}

NTSTATUS F2WriteAllPages(F2_VCB *v, F2_FCB *only)
{
    NTSTATUS result = STATUS_SUCCESS;
    PLIST_ENTRY link = v->Files.Flink;
    while (link != &v->Files) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        if ((only && f != only) || !f->PagesLead || f->Gone || !f->References || !f->Sections.DataSectionObject) {
            link = link->Flink;
            continue;
        }
        ++f->References;
        NTSTATUS status = F2WritePages(v, f, 0, 0);
        if (!NT_SUCCESS(status)) result = status;
        link = f->Link.Flink;
        f = ReleaseStream(v, f);
        if (f) DestroyFcb(f);
    }
    return result;
}

/* The pages of a closed file stay in memory, and with them its file object.
 * Gate protects the list and pins. Calling Cc or MM can synchronously
 * reenter CLOSE, so retain only this stream and resume at its live link. */
static VOID PurgeStreams(F2_VCB *v, BOOLEAN late)
{
    PLIST_ENTRY link = v->Files.Flink;
    while (link != &v->Files && (late || (!v->Dismounted && !v->Removing))) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        BOOLEAN open = f->ActiveOpens != 0;
        /* After a failed write, there is nowhere to save them. */
        BOOLEAN save = (BOOLEAN)(f->PagesLead && !late && v->Writer != NULL);
        if (!f->References || (open && (!late || v->Dismounted)) || f->Node.kind != F2_FILE) {
            link = link->Flink;
            continue;
        }
        ++f->References;
        ExReleaseResourceLite(&v->Gate);
        __try {
            ExAcquireResourceExclusiveLite(&f->Resource, TRUE);
            __try {
                /* Query only. A live user mapping prevents the purge. */
                IO_STATUS_BLOCK written = {0};
                BOOLEAN unused = MmCanFileBeTruncated(&f->Sections, NULL);
                if (unused && save) CcFlushCache(&f->Sections, NULL, 0, &written);
                if (unused && NT_SUCCESS(written.Status)) {
                    (void)CcPurgeCacheSection(&f->Sections, NULL, 0, FALSE);
                    if (!open) (void)MmForceSectionClosed(&f->Sections, TRUE);
                }
            } __finally {
                ExReleaseResourceLite(&f->Resource);
            }
        } __finally {
            ExAcquireResourceExclusiveLite(&v->Gate, TRUE);
            link = f->Link.Flink;
            f = ReleaseStream(v, f);
            if (f) DestroyFcb(f);
            if (AbnormalTermination()) v->Purging = FALSE;
        }
    }
}

/* The lock/remove caller still checks every file object after the walk. */
VOID F2PurgeIdleStreams(F2_VCB *v, ULONG allowedOpens)
{
    if (v->Purging || v->CacheCleanups || v->ActiveOpens != allowedOpens ||
        v->Dismounted || v->Removing || v->LockOwner || v->FileObjects == allowedOpens)
        return;
    v->Purging = TRUE;
    PurgeStreams(v, FALSE);
    /* Deferred closes can take Gate. Drop all resources before waiting
     * and leave the final object count check to the caller. */
    if (v->FileObjects != allowedOpens && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ExReleaseResourceLite(&v->Gate);
        __try {
            (void)CcWaitForCurrentLazyWriterActivity();
        } __finally {
            ExAcquireResourceExclusiveLite(&v->Gate, TRUE);
            if (AbnormalTermination()) v->Purging = FALSE;
        }
    }
    v->Purging = FALSE;
}

/* The disk is gone or belongs to somebody else now, and closed files would
 * keep the old volume alive until Windows needs their memory. Or a write
 * failed, and the pages show changes that no longer exist. */
VOID F2PurgeLate(F2_VCB *v)
{
    if (!v->PurgeLate || v->Purging || v->CacheCleanups) return;
    v->PurgeLate = FALSE;
    v->Purging = TRUE;
    PurgeStreams(v, TRUE);
    v->Purging = FALSE;
}

static F2_FCB *NewStream(BOOLEAN verity)
{
    SIZE_T bytes = sizeof(F2_FCB) + (verity ? sizeof(F2_VERITY) : 0);
    F2_FCB *f = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, F2_TAG);
    if (!f) return NULL;
    if (!NT_SUCCESS(ExInitializeResourceLite(&f->Resource))) {
        ExFreePoolWithTag(f, F2_TAG);
        return NULL;
    }
    if (!NT_SUCCESS(ExInitializeResourceLite(&f->Paging))) {
        ExDeleteResourceLite(&f->Resource);
        ExFreePoolWithTag(f, F2_TAG);
        return NULL;
    }
    ExInitializeFastMutex(&f->Mutex);
    FsRtlSetupAdvancedHeader(&f->Header, &f->Mutex);
    f->Header.NodeTypeCode = (CSHORT)0x4632;
    f->Header.NodeByteSize = (CSHORT)bytes;
    f->Header.IsFastIoPossible = FastIoIsNotPossible;
    f->Header.Resource = &f->Resource;
    f->Header.PagingIoResource = &f->Paging;
    InitializeListHead(&f->Kept);
    if (verity) f->Verity = (F2_VERITY *)(f + 1);
    return f;
}

/* A new file brings its stream along in *fresh. */
static NTSTATUS GetStream(F2_VCB *v, const F2_NODE *node, F2_FCB **fresh, F2_FCB **result)
{
    F2_FCB **bucket = &v->Streams[node->ino % F2_STREAM_BUCKETS];
    for (F2_FCB *current = *bucket; current; current = current->Next) {
        if (current->Node.ino == node->ino) {
            if (current->DeletePending) return STATUS_DELETE_PENDING;
            if (current->Node.block != node->block || current->Node.verity != node->verity ||
                current->Node.size != node->size) return STATUS_FILE_CORRUPT_ERROR;
            *result = current;
            return STATUS_SUCCESS;
        }
    }

    F2_FCB *f = *fresh && !node->verity ? *fresh : NewStream(node->verity);
    if (!f) return STATUS_INSUFFICIENT_RESOURCES;
    int code = node->verity ? f2_open_verity(&v->Fs, node, f->Verity) : F2_OK;
    if (code != F2_OK) {
        DestroyFcb(f);
        return F2Status(v, code);
    }
    if (f == *fresh) *fresh = NULL;
    F2SetNode(v, f, node);
    InsertTailList(&v->Files, &f->Link);
    f->Next = *bucket;
    *bucket = f;
    *result = f;
    return STATUS_SUCCESS;
}

static VOID FreeOpen(_In_ __drv_freesMem(Mem) F2_CCB *c)
{
    if (c->Pattern.Buffer) ExFreePoolWithTag(c->Pattern.Buffer, F2_TAG);
    if (c->LinkTarget.Buffer) ExFreePoolWithTag(c->LinkTarget.Buffer, F2_TAG);
    if (c->Name.Buffer) ExFreePoolWithTag(c->Name.Buffer, F2_TAG);
    ExFreePoolWithTag(c, F2_TAG);
}

PSECTION_OBJECT_POINTERS F2ReleaseFile(F2_VCB *v, PFILE_OBJECT file, PEPROCESS process, F2_CLOSED *closed)
{
    F2_CCB *c = file ? file->FsContext2 : NULL;
    if (!c) return NULL;
    F2_FCB *f = c->Fcb;
    if (!c->Cleaned) {
        if (v->LockOwner == file) F2Unlock(v);
        IoRemoveShareAccess(file, &f->Share);
        c->Cleaned = TRUE;
        if (!c->Volume && f->Node.kind == F2_DIR) FsRtlNotifyCleanup(v->NotifySync, &v->Notify, c);
        if (f->Locks && process) {
            (void)FsRtlFastUnlockAll(f->Locks, file, process, NULL);
            F2UpdateRangeLocked(f);
        }
        NT_ASSERT(v->ActiveOpens != 0 && f->ActiveOpens != 0);
        --v->ActiveOpens;
        --f->ActiveOpens;
        F2Trace(v, L"cleanup", c, 0);
        SetFlag(file->Flags, FO_CLEANUP_COMPLETE);
        /* The next open finds the pages in memory. If there cannot be one,
         * the caller lets go of them. On a writable volume, a program must
         * not keep its file busy after it ended. Only the pending CLEANUP
         * can keep this open alive for an out-of-gate MM call. Never pass a
         * pointer out on final CLOSE. */
        BOOLEAN keep = !f->CacheDisabled && !v->Dismounted && !v->DismountPending && !v->Removing &&
            (!v->Writable || (!f->Sections.ImageSectionObject && !f->DeletePending && !c->DeleteOnClose &&
                              !f->Gone && !f->PagesLead));
        if (!closed && !keep && !c->Volume && f->Node.kind == F2_FILE && !f->ActiveOpens &&
            (f->Sections.DataSectionObject || f->Sections.ImageSectionObject))
            return &f->Sections;
    }
    if (!closed) return NULL;
    RemoveEntryList(&c->Link);
    file->FsContext2 = NULL;
    file->FsContext = NULL;
    file->SectionObjectPointer = NULL;
    NT_ASSERT(v->FileObjects > v->ActiveOpens);
    --v->FileObjects;
    F2Trace(v, L"close", c, 0);
    closed->Handle = c;
    closed->Stream = ReleaseStream(v, f);
    return NULL;
}

/* Filters clean up their stream contexts here, so do not hold Gate. */
VOID F2FreeClosed(const F2_CLOSED *closed)
{
    if (closed->Handle) FreeOpen(closed->Handle);
    if (closed->Stream) DestroyFcb(closed->Stream);
}

/* Let go of a program that does not run any more. Before deleting, a mapped
 * view counts as well. Mm can close another file object of this driver, which
 * needs Gate. */
NTSTATUS F2FlushImage(F2_VCB *v, F2_FCB *f, BOOLEAN deleting)
{
    if (!f->Sections.ImageSectionObject && !(deleting && f->Sections.DataSectionObject)) return STATUS_SUCCESS;
    if (!IsListEmpty(&f->Kept)) TakeKept(v, f);
    ++f->References;
    BOOLEAN closed = deleting && !f->ActiveOpens && !f->CacheDisabled;
    ExReleaseResourceLite(&v->Gate);
    BOOLEAN unused = MmFlushImageSection(&f->Sections, deleting ? MmFlushForDelete : MmFlushForWrite);
    /* Nobody needs the pages of this file again. */
    if (unused && closed) (void)MmForceSectionClosed(&f->Sections, TRUE);
    F2AcquireGate(v);
    F2AwaitChanges(v);
    F2_FCB *rest = ReleaseStream(v, f);
    if (rest) {
        BOOLEAN same = rest == f;
        DestroyFcb(rest);
        if (same) return v->Purging ? STATUS_ACCESS_DENIED : STATUS_VOLUME_DISMOUNTED;
    }
    if (v->Dismounted || v->DismountPending || v->Removing) return STATUS_VOLUME_DISMOUNTED;
    if (v->LockOwner || v->Purging) return STATUS_ACCESS_DENIED;
    if (f->Gone || f->DeletePending) return STATUS_DELETE_PENDING;
    return unused ? STATUS_SUCCESS : deleting ? STATUS_CANNOT_DELETE : STATUS_SHARING_VIOLATION;
}

/* Windows moves a file by opening the folder that it goes to. The file name
 * keeps only the last part, which need not exist. */
static NTSTATUS OpenTarget(F2_VCB *v, PFILE_OBJECT file, F2_CCB *c, NTSTATUS status, F2_NODE *node, PULONG_PTR result)
{
    if (!NT_SUCCESS(status) && (status != STATUS_OBJECT_NAME_NOT_FOUND || !c->ParentIno)) return status;
    if (!c->ParentIno || c->Volume || !c->Name.Length) return STATUS_OBJECT_NAME_INVALID;
    ULONG end = c->Name.Length / sizeof(WCHAR), start = end;
    while (start && c->Name.Buffer[start - 1] != L'\\') --start;
    /* As the caller spelled it. The path may already have the stored name. */
    ULONG units = file->FileName.Length / sizeof(WCHAR), first = units;
    while (first && file->FileName.Buffer[first - 1] != L'\\') --first;
    if (!start || start == end || first == units) return STATUS_OBJECT_NAME_INVALID;
    int code = f2_inode(&v->Fs, c->ParentIno, node);
    if (code != F2_OK) return F2Status(v, code);
    RtlMoveMemory(file->FileName.Buffer, file->FileName.Buffer + first, (units - first) * sizeof(WCHAR));
    file->FileName.Length = (USHORT)((units - first) * sizeof(WCHAR));
    c->Name.Length = (USHORT)((start > 1 ? start - 1 : 1) * sizeof(WCHAR));
    c->ParentIno = 0;
    *result = NT_SUCCESS(status) ? FILE_EXISTS : FILE_DOES_NOT_EXIST;
    return STATUS_SUCCESS;
}

static NTSTATUS Open(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, F2_NEW_EA *ea, F2_FCB **fresh, PULONG_PTR result)
{
    PFILE_OBJECT file = sp->FileObject;
    ULONG opt = sp->Parameters.Create.Options;
    ULONG disposition = opt >> 24;
    ACCESS_MASK access = sp->Parameters.Create.SecurityContext->DesiredAccess;
    const ACCESS_MASK mutations = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
        FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER |
        GENERIC_WRITE | GENERIC_ALL;
    BOOLEAN target = BooleanFlagOn(sp->Flags, SL_OPEN_TARGET_DIRECTORY);
    BOOLEAN directory = BooleanFlagOn(opt, FILE_DIRECTORY_FILE);
    BOOLEAN overwrite = disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF || disposition == FILE_SUPERSEDE;

    *result = FILE_OPENED;
    if (v->LockOwner || v->Removing || v->Purging) return STATUS_ACCESS_DENIED;
    if (FlagOn(sp->Flags, SL_OPEN_PAGING_FILE)) return STATUS_MEDIA_WRITE_PROTECTED;
    if (!v->Writable && (target || FlagOn(opt, FILE_DELETE_ON_CLOSE) ||
        (disposition != FILE_OPEN && disposition != FILE_OPEN_IF) || FlagOn(access, mutations)))
        return STATUS_MEDIA_WRITE_PROTECTED;
    if (disposition > FILE_MAXIMUM_DISPOSITION || (overwrite && directory)) return STATUS_INVALID_PARAMETER;

    F2_CCB *c = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*c), F2_TAG);
    if (!c) return STATUS_INSUFFICIENT_RESOURCES;
    InitializeListHead(&c->Link);
    F2_NODE node = {0};
    NTSTATUS status = F2Resolve(v, irp, sp, c, &node);
    BOOLEAN existed = NT_SUCCESS(status);
    if (target) {
        status = OpenTarget(v, file, c, status, &node, result);
    } else if (existed && disposition == FILE_CREATE) {
        status = c->Volume ? STATUS_ACCESS_DENIED : STATUS_OBJECT_NAME_COLLISION;
    } else if (status == STATUS_OBJECT_NAME_NOT_FOUND && disposition != FILE_OPEN && disposition != FILE_OVERWRITE) {
        status = v->Writable ? F2NewEa(v, irp, sp, NULL, ea) : STATUS_MEDIA_WRITE_PROTECTED;
        /* Nothing may be missing once the file exists. */
        if (NT_SUCCESS(status) && (*fresh = NewStream(FALSE)) == NULL) status = STATUS_INSUFFICIENT_RESOURCES;
        if (NT_SUCCESS(status)) status = F2CreateFile(v, sp, c, directory, ea, &node);
        *result = FILE_CREATED;
    }
    if (NT_SUCCESS(status) && !target && (node.kind == F2_DIR || c->LinkDirectory) && FlagOn(opt, FILE_NON_DIRECTORY_FILE))
        status = STATUS_FILE_IS_A_DIRECTORY;
    /* Linux does not store whether a link is meant for a directory. Once the
     * target is gone, the link can be opened and removed as either. */
    const BOOLEAN broken = node.kind == F2_SYMLINK && !c->LinkTarget.Buffer;
    if (NT_SUCCESS(status) && !target && node.kind != F2_DIR && !c->LinkDirectory && !broken && directory)
        status = STATUS_NOT_A_DIRECTORY;
    const BOOLEAN change = v->Writable && !c->Volume && !target;
    if (NT_SUCCESS(status) && existed && change) {
        if (overwrite && node.kind != F2_FILE) status = STATUS_ACCESS_DENIED;
        if (F2IsReadOnly(&node)) {
            if (overwrite || FlagOn(access, FILE_WRITE_DATA | FILE_APPEND_DATA)) status = STATUS_ACCESS_DENIED;
            if (FlagOn(opt, FILE_DELETE_ON_CLOSE)) status = STATUS_CANNOT_DELETE;
        }
        if (NT_SUCCESS(status) && overwrite) status = F2NewEa(v, irp, sp, &node, ea);
    }
    if (FlagOn(access, MAXIMUM_ALLOWED)) {
        access = (access & ~MAXIMUM_ALLOWED) | FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
        if (change) access |= DELETE | FILE_DELETE_CHILD | (F2IsReadOnly(&node) ? FILE_WRITE_ATTRIBUTES : FILE_GENERIC_WRITE);
    }
    F2_FCB *f = NULL;
    if (NT_SUCCESS(status)) status = GetStream(v, &node, fresh, &f);
    if (NT_SUCCESS(status) && change &&
        (overwrite || FlagOn(access, FILE_WRITE_DATA) || FlagOn(opt, FILE_DELETE_ON_CLOSE)))
        status = F2FlushImage(v, f, BooleanFlagOn(opt, FILE_DELETE_ON_CLOSE));
    if (!NT_SUCCESS(status)) {
        FreeOpen(c);
        return status;
    }
    /* A view can still change the file although its handles are closed. */
    if (!FlagOn(sp->Parameters.Create.ShareAccess, FILE_SHARE_WRITE) && f->PagesLead &&
        FlagOn(access, FILE_READ_DATA | FILE_EXECUTE | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE) &&
        MmDoesFileHaveUserWritableReferences(&f->Sections)) {
        FreeOpen(c);
        return STATUS_SHARING_VIOLATION;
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
    if (!IsListEmpty(&f->Kept)) TakeKept(v, f);
    ++f->References;
    ++f->ActiveOpens;
    ++v->FileObjects;
    ++v->ActiveOpens;
    c->OpenId = ++v->NextOpenId;
    ExInitializeRundownProtection(&c->CachedReads);
    c->Fcb = f;
    c->Access = access;
    c->FirstQuery = TRUE;
    c->DeleteOnClose = change && FlagOn(opt, FILE_DELETE_ON_CLOSE);
    InsertTailList(&v->Handles, &c->Link);
    file->FsContext = f;
    file->FsContext2 = c;
    file->Vpb = v->Vpb;
    file->SectionObjectPointer = &f->Sections;
    /* Below these sizes, setting up the cache takes longer than it saves.
     * Verification makes direct reads more expensive. */
    uint64_t smallest = node.verity ? 64u * 1024u : 128u * 1024u;
    if (node.kind == F2_FILE && !node.inline_data && !node.unsupported && node.size >= smallest &&
        !v->Fs.recovery.count && !v->Fs.recovery.orphan_count &&
        !FlagOn(opt, FILE_NO_INTERMEDIATE_BUFFERING))
        SetFlag(file->Flags, FO_CACHE_SUPPORTED);
    if (c->Volume) SetFlag(file->Flags, FO_VOLUME_OPEN);
    if (FlagOn(sp->Flags, SL_CASE_SENSITIVE)) SetFlag(file->Flags, FO_OPENED_CASE_SENSITIVE);
    if (!overwrite || !existed) return STATUS_SUCCESS;
    *result = disposition == FILE_SUPERSEDE ? FILE_SUPERSEDED : FILE_OVERWRITTEN;
    status = F2Overwrite(v, irp, sp, c, ea);
    if (!NT_SUCCESS(status)) {
        F2_CLOSED closed = {0};
        (void)F2ReleaseFile(v, file, NULL, &closed);
        ExReleaseResourceLite(&v->Gate);
        F2FreeClosed(&closed);
        F2AcquireGate(v);
    }
    return status;
}

NTSTATUS F2Open(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, PULONG_PTR result)
{
    F2_NEW_EA ea = {0};
    F2_FCB *fresh = NULL;
    NTSTATUS status = Open(v, irp, sp, &ea, &fresh, result);
    if (fresh) DestroyFcb(fresh);
    if (ea.Entries) ExFreePoolWithTag(ea.Entries, F2_TAG);
    return status;
}
