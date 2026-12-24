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

static VOID UnlinkStream(F2_VCB *v, F2_FCB *f)
{
    F2_FCB **link = &v->Streams[f->Node.ino % F2_STREAM_BUCKETS];
    while (*link != f) link = &(*link)->Next;
    *link = f->Next;
    RemoveEntryList(&f->Link);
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
    if (!v->Dismounted && !v->DismountPending && !v->Purging && !f->CacheDisabled) {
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

/* Cc may retain a cleaned file object even when no user has a view.
 * Gate protects the list and pins. Calling Cc or MM can synchronously
 * reenter CLOSE, so retain only this stream and resume at its live link.
 * The lock/remove caller still checks every file object after the walk. */
VOID F2PurgeIdleStreams(F2_VCB *v, ULONG allowedOpens)
{
    if (v->Purging || v->CacheCleanups || v->ActiveOpens != allowedOpens ||
        v->Dismounted || v->Removing || v->LockOwner || v->FileObjects == allowedOpens)
        return;
    v->Purging = TRUE;
    PLIST_ENTRY link = v->Files.Flink;
    while (link != &v->Files && !v->Dismounted && !v->Removing) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        if (!f->References || f->ActiveOpens || f->Node.kind != F2_FILE) {
            link = link->Flink;
            continue;
        }
        ++f->References;
        ExReleaseResourceLite(&v->Gate);
        __try {
            ExAcquireResourceExclusiveLite(&f->Resource, TRUE);
            __try {
                /* Query only. A live user mapping prevents the purge. */
                if (MmCanFileBeTruncated(&f->Sections, NULL)) {
                    (void)CcPurgeCacheSection(&f->Sections, NULL, 0, FALSE);
                    (void)MmForceSectionClosed(&f->Sections, TRUE);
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

static NTSTATUS GetStream(F2_VCB *v, const F2_NODE *node, F2_FCB **result)
{
    F2_FCB **bucket = &v->Streams[node->ino % F2_STREAM_BUCKETS];
    for (F2_FCB *current = *bucket; current; current = current->Next) {
        if (current->Node.ino == node->ino) {
            if (current->Node.block != node->block || current->Node.verity != node->verity ||
                current->Node.size != node->size) return STATUS_FILE_CORRUPT_ERROR;
            *result = current;
            return STATUS_SUCCESS;
        }
    }

    SIZE_T bytes = sizeof(F2_FCB) + (node->verity ? sizeof(F2_VERITY) : 0);
    F2_FCB *f = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, F2_TAG);
    if (!f) return STATUS_INSUFFICIENT_RESOURCES;
    if (node->verity) {
        f->Verity = (F2_VERITY *)(f + 1);
        int rc = f2_open_verity(&v->Fs, node, f->Verity);
        if (rc != F2_OK) {
            ExFreePoolWithTag(f, F2_TAG);
            return F2Status(v, rc);
        }
    }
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
    f->Header.NodeByteSize = (CSHORT)bytes;
    f->Header.IsFastIoPossible = FastIoIsNotPossible;
    f->Header.Resource = &f->Resource;
    f->Header.PagingIoResource = &f->Paging;
    if (node->kind == F2_FILE) {
        f->Header.FileSize.QuadPart = (LONGLONG)node->size;
        f->Header.ValidDataLength = f->Header.FileSize;
        uint64_t mask = v->Fs.block_size - 1u;
        f->Header.AllocationSize.QuadPart = (LONGLONG)((node->size + mask) & ~mask);
    }
    f->Node = *node;
    InitializeListHead(&f->Kept);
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
        /* Only the pending CLEANUP can keep this open alive for an
         * out-of-gate MM call. Never pass a pointer out on final CLOSE. */
        if (!closed && !c->Volume && f->Node.kind == F2_FILE && !f->ActiveOpens &&
            (f->Sections.DataSectionObject || f->Sections.ImageSectionObject))
            return &f->Sections;
    }
    if (!closed) return NULL;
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

NTSTATUS F2Open(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp)
{
    PFILE_OBJECT file = sp->FileObject;
    ULONG opt = sp->Parameters.Create.Options;
    ULONG disposition = opt >> 24;
    ACCESS_MASK access = sp->Parameters.Create.SecurityContext->DesiredAccess;
    const ACCESS_MASK mutations = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
        FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER |
        GENERIC_WRITE | GENERIC_ALL;

    if (v->LockOwner || v->Removing || v->Purging) return STATUS_ACCESS_DENIED;
    if (FlagOn(sp->Flags, SL_OPEN_TARGET_DIRECTORY | SL_OPEN_PAGING_FILE) ||
        FlagOn(opt, FILE_DELETE_ON_CLOSE) || (disposition != FILE_OPEN && disposition != FILE_OPEN_IF) ||
        FlagOn(access, mutations)) return STATUS_MEDIA_WRITE_PROTECTED;
    if (sp->Parameters.Create.EaLength != 0)
        return STATUS_NOT_SUPPORTED;
    if (FlagOn(access, MAXIMUM_ALLOWED))
        access = (access & ~MAXIMUM_ALLOWED) | FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;

    F2_CCB *c = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*c), F2_TAG);
    if (!c) return STATUS_INSUFFICIENT_RESOURCES;
    F2_NODE node;
    NTSTATUS status = F2Resolve(v, irp, sp, c, &node);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND && disposition == FILE_OPEN_IF)
        status = STATUS_MEDIA_WRITE_PROTECTED;
    if (NT_SUCCESS(status) && (node.kind == F2_DIR || c->LinkDirectory) && FlagOn(opt, FILE_NON_DIRECTORY_FILE))
        status = STATUS_FILE_IS_A_DIRECTORY;
    if (NT_SUCCESS(status) && node.kind != F2_DIR && !c->LinkDirectory && FlagOn(opt, FILE_DIRECTORY_FILE))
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
    return STATUS_SUCCESS;
}
