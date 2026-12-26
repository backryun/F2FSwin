/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Changes to a volume, all with Gate held. They go straight to the write
 * engine, never through the Windows cache. Readers without Gate finish
 * before anything changes. The engine shows every change at once, but only a
 * checkpoint makes it durable. One is due a few seconds after a change. */
#define COMMIT_DELAY (-5ll * 10 * 1000 * 1000)
/* How much one request may move to make room. */
#define CLEAN_ROUNDS 8u
#define CLEAN_BYTES (4u * 1024 * 1024)
#define EPOCH_OFFSET 116444736000000000ll /* 1970 in Windows time. */

static UNICODE_STRING ServiceKey;
static LIST_ENTRY Mounts; /* Writable volumes. */
static ERESOURCE MountLock; /* Comes after Gate. */
static BOOLEAN Ready;

static F2_TIME UnixTime(LONGLONG windows)
{
    LONGLONG ticks = windows - EPOCH_OFFSET, seconds = ticks / 10000000;
    if (ticks % 10000000 < 0) --seconds;
    F2_TIME time = {seconds, (uint32_t)(ticks - seconds * 10000000) * 100u};
    return time;
}

static F2_TIME Now(VOID)
{
    LARGE_INTEGER now;
    KeQuerySystemTimePrecise(&now);
    return UnixTime(now.QuadPart);
}

/* A mapping that could change a file would bypass everything below. Windows
 * leaves the lock of the stream to a file system that wants to see these
 * requests, on every volume. It has entered a critical region already. */
static NTSTATUS AcquireSection(PFS_FILTER_CALLBACK_DATA data, PVOID *context)
{
    UNREFERENCED_PARAMETER(context);
    const F2_VCB *v = data->DeviceObject->DeviceExtension;
    F2_FCB *f = data->FileObject->FsContext;
    if (v->Writable && data->Parameters.AcquireForSectionSynchronization.SyncType == SyncTypeCreateSection &&
        FlagOn(data->Parameters.AcquireForSectionSynchronization.PageProtection,
               PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) return STATUS_NOT_SUPPORTED;
    ExAcquireResourceExclusiveLite(f->Header.Resource, TRUE);
    return STATUS_FSFILTER_OP_COMPLETED_SUCCESSFULLY;
}

static NTSTATUS ReleaseSection(PFS_FILTER_CALLBACK_DATA data, PVOID *context)
{
    UNREFERENCED_PARAMETER(context);
    F2_FCB *f = data->FileObject->FsContext;
    ExReleaseResourceLite(f->Header.Resource);
    return STATUS_FSFILTER_OP_COMPLETED_SUCCESSFULLY;
}

/* If anything here fails, all volumes stay read-only. */
VOID F2StartWrites(PDRIVER_OBJECT driver, PUNICODE_STRING servicePath)
{
    InitializeListHead(&Mounts);
    ServiceKey.Buffer = ExAllocatePool2(POOL_FLAG_PAGED, servicePath->Length + sizeof(WCHAR), F2_TAG);
    if (!ServiceKey.Buffer) return;
    ServiceKey.MaximumLength = (USHORT)(servicePath->Length + sizeof(WCHAR));
    RtlCopyUnicodeString(&ServiceKey, servicePath);
    FS_FILTER_CALLBACKS callbacks = {.SizeOfFsFilterCallbacks = sizeof(callbacks),
                                     .PreAcquireForSectionSynchronization = AcquireSection,
                                     .PreReleaseForSectionSynchronization = ReleaseSection};
    Ready = NT_SUCCESS(ExInitializeResourceLite(&MountLock)) &&
        NT_SUCCESS(FsRtlRegisterFileSystemFilterCallbacks(driver, &callbacks));
}

BOOLEAN F2SupportsWrites(VOID)
{
    return Ready;
}

/* An administrator allows writing for each volume, by its UUID. */
static BOOLEAN IsAllowed(const uint8_t *uuid)
{
    static const UNICODE_STRING sub = RTL_CONSTANT_STRING(L"Writable");
    static const WCHAR hex[] = L"0123456789abcdef";
    WCHAR text[36];
    ULONG n = 0;
    for (ULONG i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) text[n++] = L'-';
        text[n++] = hex[uuid[i] >> 4];
        text[n++] = hex[uuid[i] & 15];
    }
    UNICODE_STRING name = {sizeof(text), sizeof(text), text};
    OBJECT_ATTRIBUTES attributes;
    HANDLE service, list;
    InitializeObjectAttributes(&attributes, &ServiceKey, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&service, KEY_READ, &attributes))) return FALSE;
    InitializeObjectAttributes(&attributes, (PUNICODE_STRING)&sub, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, service, NULL);
    NTSTATUS status = ZwOpenKey(&list, KEY_READ, &attributes);
    ZwClose(service);
    if (!NT_SUCCESS(status)) return FALSE;
    union {
        KEY_VALUE_PARTIAL_INFORMATION Value;
        UCHAR Bytes[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONG)];
    } data;
    ULONG bytes;
    status = ZwQueryValueKey(list, &name, KeyValuePartialInformation, &data, sizeof(data), &bytes);
    ZwClose(list);
    return NT_SUCCESS(status) && data.Value.Type == REG_DWORD && data.Value.DataLength == sizeof(ULONG) &&
        *(PULONG)data.Value.Data == 1;
}

static int WriteBlocks(void *context, uint64_t block, uint32_t count, const uint8_t *data)
{
    F2_VCB *v = context;
    if (F2QueueWrites(v, block, count, data) != F2_OK) return F2_IO;
    for (uint32_t i = 0; i < count; ++i) F2UpdateBlock(v, block + i, data + i * F2_BLOCK);
    return F2_OK;
}

static int Flush(void *context)
{
    F2_VCB *v = context;
    return F2SendWrites(v) == F2_OK && NT_SUCCESS(F2FlushDevice(v)) ? F2_OK : F2_IO;
}

static void *Allocate(void *context, uint32_t bytes)
{
    UNREFERENCED_PARAMETER(context);
    return ExAllocatePool2(POOL_FLAG_PAGED | POOL_FLAG_UNINITIALIZED, bytes, F2_TAG);
}

static void Release(void *context, void *memory)
{
    UNREFERENCED_PARAMETER(context);
    ExFreePoolWithTag(memory, F2_TAG);
}

static IO_WORKITEM_ROUTINE CommitWorker;
_Use_decl_annotations_
static VOID CommitWorker(PDEVICE_OBJECT device, PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    F2_VCB *v = device->DeviceExtension;
    if (!ExAcquireRundownProtection(&v->Lifetime)) {
        InterlockedExchange(&v->CommitQueued, 0); /* Retirement waits for this. */
        return;
    }
    FsRtlEnterFileSystem();
    F2AcquireGate(v);
    InterlockedExchange(&v->CommitQueued, 0);
    if (!v->Dismounted && !v->Removing) (void)F2Commit(v);
    F2PurgeLate(v);
    ExReleaseResourceLite(&v->Gate);
    FsRtlExitFileSystem();
    ExReleaseRundownProtection(&v->Lifetime);
}

static KDEFERRED_ROUTINE CommitDpc;
_Use_decl_annotations_
static VOID CommitDpc(PKDPC dpc, PVOID context, PVOID arg1, PVOID arg2)
{
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(arg1);
    UNREFERENCED_PARAMETER(arg2);
    F2_VCB *v = context;
    if (v) IoQueueWorkItem(v->CommitWork, CommitWorker, DelayedWorkQueue, NULL);
}

/* A volume that needs repair, a write-protected disk or a layout that the
 * engine does not know stays read-only. */
VOID F2AttachWriter(PDEVICE_OBJECT device)
{
    F2_VCB *v = device->DeviceExtension;
    if (!Ready || !IsAllowed(v->Fs.uuid) || !v->Fs.read_blocks || !F2IsDiskWritable(v)) return;
    v->CommitWork = IoAllocateWorkItem(device);
    v->Out.Data = ExAllocatePool2(POOL_FLAG_NON_PAGED, F2_WRITE_RUNS * F2_WRITE_BLOCKS * F2_BLOCK, F2_TAG);
    if (!v->CommitWork || !v->Out.Data) return;
    KeInitializeTimer(&v->CommitTimer);
    KeInitializeDpc(&v->CommitDpc, CommitDpc, v);
    F2_WRITE_OPS ops = {WriteBlocks, Flush, Allocate, Release, v};
    if (f2_writer_open(&v->Fs, &ops, &v->Writer) != F2_OK) return;
    v->Writable = TRUE;
    ClearFlag(device->Characteristics, FILE_READ_ONLY_DEVICE);
    ExEnterCriticalRegionAndAcquireResourceExclusive(&MountLock);
    InsertTailList(&Mounts, &v->MountLink);
    ExReleaseResourceAndLeaveCriticalRegion(&MountLock);
}

/* Everything that was read before a change, except raw blocks. */
static VOID DropViews(F2_VCB *v)
{
    F2DropLinkIndex(v);
    F2DropNames(v);
    F2DropChildren(v);
    F2DropInodes(v);
    F2DropContents(v);
}

static VOID Refresh(F2_VCB *v, F2_FCB *f)
{
    F2_NODE node;
    if (!f || f->Gone || !f->Node.ino) return;
    if (f2_inode(&v->Fs, f->Node.ino, &node) == F2_OK) F2SetNode(v, f, &node);
    else F2ForgetStream(v, f);
}

/* After a failed write nobody knows what the memory of the engine means. Go
 * back to the last checkpoint and change nothing more. */
static VOID StopWriting(F2_VCB *v)
{
    F2_WRITER *writer = v->Writer;
    if (!writer) return;
    v->Writer = NULL;
    F2DropWrites(v);
    F2DropBlocks(v); /* May hold blocks that never reached the disk. */
    (void)f2_writer_close(writer);
    DropViews(v);
    /* The caller may have locked a stream, so the pages go later. Nobody
     * reads them from here on. */
    for (PLIST_ENTRY link = v->Files.Flink; link != &v->Files; link = link->Flink) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        WriteBooleanRelease(&f->CacheDisabled, TRUE);
        Refresh(v, f);
    }
    v->PurgeLate = TRUE;
}

VOID F2DetachWriter(F2_VCB *v)
{
    if (!v->Writable) return;
    if (KeCancelTimer(&v->CommitTimer)) InterlockedExchange(&v->CommitQueued, 0);
    F2_WRITER *writer = v->Writer;
    v->Writer = NULL;
    F2DropWrites(v);
    v->Out.Failed = TRUE;
    if (writer) (void)f2_writer_close(writer);
    ExEnterCriticalRegionAndAcquireResourceExclusive(&MountLock);
    if (v->MountLink.Flink) RemoveEntryList(&v->MountLink);
    v->MountLink.Flink = NULL;
    ExReleaseResourceAndLeaveCriticalRegion(&MountLock);
}

static NTSTATUS Begin(F2_VCB *v)
{
    if (!v->Writer) return STATUS_MEDIA_WRITE_PROTECTED;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_REQUEST;
    ExWaitForRundownProtectionRelease(&v->Reads);
    ExReInitializeRundownProtection(&v->Reads);
    ++v->ReadEpoch;
    return STATUS_SUCCESS;
}

static NTSTATUS End(F2_VCB *v, int code)
{
    if (v->Out.Failed) code = F2_IO;
    DropViews(v);
    switch (code) {
    case F2_OK: break;
    case F2_END: return STATUS_OBJECT_NAME_NOT_FOUND;
    case F2_FULL: return STATUS_DISK_FULL;
    case F2_EXISTS: return STATUS_OBJECT_NAME_COLLISION;
    case F2_NOT_EMPTY: return STATUS_DIRECTORY_NOT_EMPTY;
    case F2_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    default: {
        NTSTATUS status = F2Status(v, code);
        StopWriting(v);
        return NT_SUCCESS(status) ? STATUS_IO_DEVICE_ERROR : status;
    }
    }
    if (f2_is_changed(v->Writer, 0) && !InterlockedExchange(&v->CommitQueued, 1)) {
        LARGE_INTEGER delay;
        delay.QuadPart = COMMIT_DELAY;
        KeSetTimer(&v->CommitTimer, delay, &v->CommitDpc);
    }
    return STATUS_SUCCESS;
}

/* A checkpoint moves every inode that changed. */
NTSTATUS F2Commit(F2_VCB *v)
{
    if (!v->Writer || !f2_is_changed(v->Writer, 0)) return STATUS_SUCCESS;
    NTSTATUS status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    for (PLIST_ENTRY link = v->Files.Flink; link != &v->Files; link = link->Flink) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        f->Changed = f->Node.ino && !f->Gone && f2_is_changed(v->Writer, f->Node.ino);
    }
    status = End(v, f2_commit(v->Writer));
    for (PLIST_ENTRY link = v->Files.Flink; v->Writer && link != &v->Files; link = link->Flink) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        if (f->Changed) Refresh(v, f);
    }
    return status;
}

/* Blocks that were freed since the last checkpoint come back with the next
 * one. When a request finds the volume full, write it and try again. If that
 * is not enough, move the blocks of fragmented segments together. */
static BOOLEAN Reclaim(F2_VCB *v, int code, ULONG *tries)
{
    if (code != F2_FULL || *tries > CLEAN_ROUNDS) return FALSE;
    int cleaned = F2_OK;
    if ((*tries)++ || !f2_is_changed(v->Writer, 0)) {
        cleaned = f2_clean(v->Writer, CLEAN_BYTES / v->Fs.block_size);
        (void)End(v, cleaned);
    }
    return NT_SUCCESS(F2Commit(v)) && cleaned == F2_OK && NT_SUCCESS(Begin(v));
}

/* Windows is about to stop. Nothing may stay in memory from here on. */
VOID F2CommitAll(VOID)
{
    if (!Ready) return;
    for (;;) {
        F2_VCB *v = NULL;
        ExEnterCriticalRegionAndAcquireResourceExclusive(&MountLock);
        for (PLIST_ENTRY link = Mounts.Flink; !v && link != &Mounts; link = link->Flink) {
            F2_VCB *next = CONTAINING_RECORD(link, F2_VCB, MountLink);
            if (!next->Stopping && ExAcquireRundownProtection(&next->Lifetime)) v = next;
            next->Stopping = TRUE;
        }
        ExReleaseResourceAndLeaveCriticalRegion(&MountLock);
        if (!v) return;
        F2AcquireGate(v);
        (void)F2Commit(v);
        ExReleaseResourceLite(&v->Gate);
        ExReleaseRundownProtection(&v->Lifetime);
    }
}

static NTSTATUS Finish(F2_VCB *v, const FILE_OBJECT *file, NTSTATUS status)
{
    return NT_SUCCESS(status) && (v->Stopping || (file && FlagOn(file->Flags, FO_WRITE_THROUGH))) ?
        F2Commit(v) : status;
}

static VOID Report(F2_VCB *v, PCUNICODE_STRING path, ULONG filter, ULONG action)
{
    ULONG start = path->Length / sizeof(WCHAR);
    while (start && path->Buffer[start - 1] != L'\\') --start;
    if (!start || start == path->Length / sizeof(WCHAR)) return;
    FsRtlNotifyFullReportChange(v->NotifySync, &v->Notify, (PSTRING)path, (USHORT)(start * sizeof(WCHAR)),
                                NULL, NULL, filter, action, NULL);
}

static UNICODE_STRING LastPart(PCUNICODE_STRING path)
{
    ULONG end = path->Length / sizeof(WCHAR), start = end;
    while (start && path->Buffer[start - 1] != L'\\') --start;
    UNICODE_STRING part = {(USHORT)((end - start) * sizeof(WCHAR)), 0, path->Buffer + start};
    part.MaximumLength = part.Length;
    return part;
}

BOOLEAN F2IsReadOnly(const F2_NODE *node)
{
    return node->kind != F2_DIR && node->kind != F2_SYMLINK &&
        (!(node->mode & 0222) || node->unsupported || node->verity || node->cluster_pages || node->compression);
}

/* Write and truncate requests keep new sections out until they are done.
 * Resource comes before Gate, so let go of Gate first. The file object of
 * the request keeps the stream alive. */
static NTSTATUS LockStream(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp)
{
    ExReleaseResourceLite(&v->Gate);
    ExAcquireResourceExclusiveLite(&c->Fcb->Resource, TRUE);
    F2AcquireGate(v);
    NTSTATUS status = F2CheckRequest(v, c, irp, sp, STATUS_SUCCESS);
    if (NT_SUCCESS(status) && c->Fcb->Gone) status = STATUS_FILE_DELETED;
    if (!NT_SUCCESS(status)) ExReleaseResourceLite(&c->Fcb->Resource);
    return status;
}

/* Drop the pages from the first changed byte on, or all after it without a
 * length. No mapping can change a file here. One that only reads would
 * still show the old contents, so a mapped file keeps them. */
static NTSTATUS DropPages(F2_FCB *f, uint64_t offset, ULONG length)
{
    if (f->Sections.ImageSectionObject && !MmFlushImageSection(&f->Sections, MmFlushForWrite))
        return STATUS_USER_MAPPED_FILE;
    if (!f->Sections.DataSectionObject) return STATUS_SUCCESS;
    LARGE_INTEGER start;
    start.QuadPart = (LONGLONG)(offset & ~(uint64_t)(PAGE_SIZE - 1));
    uint64_t bytes = length ? ROUND_TO_PAGES(offset - (uint64_t)start.QuadPart + length) : 0;
    if (bytes > MAXULONG - PAGE_SIZE) bytes = 0;
    /* Both also fail for a moment while Windows takes down a section that
     * was closed. */
    for (ULONG i = 0; i < 20; ++i) {
        if (MmCanFileBeTruncated(&f->Sections, NULL) &&
            CcPurgeCacheSection(&f->Sections, &start, (ULONG)bytes, FALSE)) return STATUS_SUCCESS;
        LARGE_INTEGER delay;
        delay.QuadPart = -50000; /* 5 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    return STATUS_USER_MAPPED_FILE;
}

/* Called with the stream locked, before the change. Mm can close another
 * file object of this driver, which needs Gate. The locked stream stays as
 * it is meanwhile, and nobody can read the pages in again. */
static NTSTATUS PrepareStream(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, uint64_t offset, ULONG length)
{
    F2_FCB *f = c->Fcb;
    if (!f->Sections.ImageSectionObject && !f->Sections.DataSectionObject) return STATUS_SUCCESS;
    ExReleaseResourceLite(&v->Gate);
    NTSTATUS status = DropPages(f, offset, length);
    F2AcquireGate(v);
    return F2CheckRequest(v, c, irp, sp, status);
}

/* Called with the stream locked, after its size changed. */
static VOID ResizeCache(F2_VCB *v, F2_FCB *f, PFILE_OBJECT file)
{
    if (!f->Sections.SharedCacheMap && !f->Sections.DataSectionObject) return;
    CC_FILE_SIZES sizes = {f->Header.AllocationSize, f->Header.FileSize, f->Header.ValidDataLength};
    ExReleaseResourceLite(&v->Gate);
    NTSTATUS status = CcSetFileSizesEx(file, &sizes);
    F2AcquireGate(v);
    if (!NT_SUCCESS(status)) f->CacheDisabled = TRUE;
}

/* Buffered readers hold the lock of the stream. Windows and virus scanners do
 * not when they read pages in through a section of their own, so old contents
 * may have come back after PrepareStream. In that case drop them once more,
 * now that the file has changed. */
static VOID DropOldPages(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, ULONG reads, uint64_t offset, ULONG length)
{
    if (c->Fcb->PageReads == reads || PrepareStream(v, c, irp, sp, offset, length) != STATUS_USER_MAPPED_FILE) return;
    c->Fcb->CacheDisabled = TRUE; /* Somebody uses them. Read the disk instead. */
    v->PurgeLate = TRUE;
}

NTSTATUS F2WriteFile(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, PVOID data, ULONG length,
                     PULONG_PTR written)
{
    PFILE_OBJECT file = sp->FileObject;
    F2_FCB *f = c->Fcb;
    if (!v->Writable) return STATUS_MEDIA_WRITE_PROTECTED;
    if (FlagOn(irp->Flags, IRP_PAGING_IO)) {
        /* When a file shrinks, Cc clears the rest of its last page and wants
         * to write it. No program can change a page, see AcquireSection, so
         * it holds nothing that the volume does not know. */
        *written = length;
        return STATUS_SUCCESS;
    }
    if (c->Volume || f->Node.kind != F2_FILE) return STATUS_INVALID_DEVICE_REQUEST;
    if (!length) return STATUS_SUCCESS;
    NTSTATUS status = LockStream(v, c, irp, sp);
    if (!NT_SUCCESS(status)) return status;
    __try {
        LARGE_INTEGER at = sp->Parameters.Write.ByteOffset, count;
        if (at.LowPart == FILE_USE_FILE_POINTER_POSITION && at.HighPart == -1) at = file->CurrentByteOffset;
        if ((at.LowPart == FILE_WRITE_TO_END_OF_FILE && at.HighPart == -1) ||
            !FlagOn(c->Access, FILE_WRITE_DATA)) at.QuadPart = (LONGLONG)f->Node.size;
        count.QuadPart = length;
        if (at.QuadPart < 0 || at.QuadPart > MAXLONGLONG - length) {
            status = STATUS_INVALID_PARAMETER;
            __leave;
        }
        if (f->Locks && !FsRtlFastCheckLockForWrite(f->Locks, &at, &count, sp->Parameters.Write.Key, file,
                                                    IoGetRequestorProcess(irp))) {
            status = STATUS_FILE_LOCK_CONFLICT;
            __leave;
        }
        ULONG reads = f->PageReads;
        status = PrepareStream(v, c, irp, sp, (uint64_t)at.QuadPart, length);
        if (NT_SUCCESS(status)) status = Begin(v);
        if (!NT_SUCCESS(status)) __leave;
        uint64_t before = f->Node.size;
        uint32_t done = 0, part;
        ULONG tries = 0;
        int code;
        F2_TIME now = Now();
        do {
            code = f2_write(v->Writer, f->Node.ino, (uint64_t)at.QuadPart + done, (PUCHAR)data + done,
                            length - done, &now, &part);
            done += part;
        } while (Reclaim(v, code, &tries));
        status = End(v, code);
        if (v->Writer) Refresh(v, f);
        if (f->Node.size != before) ResizeCache(v, f, file);
        if (done) DropOldPages(v, c, irp, sp, reads, (uint64_t)at.QuadPart, done);
        if (done) Report(v, &c->Name, FILE_NOTIFY_CHANGE_LAST_WRITE |
                         (f->Node.size != before ? FILE_NOTIFY_CHANGE_SIZE : 0), FILE_ACTION_MODIFIED);
        status = Finish(v, file, status);
        if (!NT_SUCCESS(status)) __leave;
        if (FlagOn(file->Flags, FO_SYNCHRONOUS_IO)) file->CurrentByteOffset.QuadPart = at.QuadPart + done;
        SetFlag(file->Flags, FO_FILE_MODIFIED);
        *written = done;
    } __finally {
        ExReleaseResourceLite(&f->Resource);
    }
    return status;
}

static NTSTATUS Resize(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, LONGLONG size, BOOLEAN shrinkOnly)
{
    F2_FCB *f = c->Fcb;
    if (c->Volume || f->Node.kind != F2_FILE || size < 0) return STATUS_INVALID_PARAMETER;
    NTSTATUS status = LockStream(v, c, irp, sp);
    if (!NT_SUCCESS(status)) return status;
    __try {
        if ((uint64_t)size == f->Node.size || (shrinkOnly && (uint64_t)size > f->Node.size)) __leave;
        uint64_t before = f->Node.size;
        ULONG reads = f->PageReads;
        status = PrepareStream(v, c, irp, sp, min((uint64_t)size, before), 0);
        if (NT_SUCCESS(status)) status = Begin(v);
        if (!NT_SUCCESS(status)) __leave;
        F2_TIME now = Now();
        ULONG tries = 0;
        int code;
        do code = f2_resize(v->Writer, f->Node.ino, (uint64_t)size, &now);
        while (Reclaim(v, code, &tries));
        status = End(v, code);
        if (v->Writer) Refresh(v, f);
        if (f->Node.size != before) ResizeCache(v, f, sp->FileObject);
        if (f->Node.size < before) DropOldPages(v, c, irp, sp, reads, (uint64_t)size, 0);
        if (NT_SUCCESS(status))
            Report(v, &c->Name, FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_ACTION_MODIFIED);
        status = Finish(v, sp->FileObject, status);
    } __finally {
        ExReleaseResourceLite(&f->Resource);
    }
    return status;
}

/* Windows only knows whether anybody may write. Keep all other bits. */
static uint32_t Permissions(uint32_t mode, ULONG attributes)
{
    if (!attributes) return mode & 07777u;
    if (FlagOn(attributes, FILE_ATTRIBUTE_READONLY)) return mode & 07555u;
    return (mode & 0222u ? mode : mode | 0200u) & 07777u;
}

static NTSTATUS SetBasic(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp)
{
    F2_FCB *f = c->Fcb;
    PFILE_BASIC_INFORMATION info = irp->AssociatedIrp.SystemBuffer;
    if (sp->Parameters.SetFile.Length < sizeof(*info)) return STATUS_INFO_LENGTH_MISMATCH;
    if (c->Volume) return STATUS_INVALID_PARAMETER;
    if (FlagOn(info->FileAttributes, FILE_ATTRIBUTE_DIRECTORY) && f->Node.kind != F2_DIR) return STATUS_INVALID_PARAMETER;
    /* Zero leaves a time alone. -1 and -2 control automatic updates. */
    const LONGLONG given[4] = {info->LastAccessTime.QuadPart, info->LastWriteTime.QuadPart,
                               info->ChangeTime.QuadPart, info->CreationTime.QuadPart};
    F2_TIME times[4], now = Now();
    F2_STATUS set = {0};
    const F2_TIME **field[4] = {&set.accessed, &set.modified, &set.changed, &set.created};
    for (ULONG i = 0; i < 4; ++i) {
        if (given[i] < -2) return STATUS_INVALID_PARAMETER;
        if (given[i] <= 0) continue;
        times[i] = UnixTime(given[i]);
        *field[i] = &times[i];
    }
    if (!set.changed) set.changed = &now;
    uint32_t mode = Permissions(f->Node.mode, f->Node.kind == F2_FILE ? info->FileAttributes : 0);
    if (mode != (f->Node.mode & 07777u)) set.permissions = &mode;
    if (!set.accessed && !set.modified && !set.created && !set.permissions && given[2] <= 0) return STATUS_SUCCESS;
    NTSTATUS status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    ULONG tries = 0;
    int code;
    do code = f2_set_status(v->Writer, f->Node.ino, &set);
    while (Reclaim(v, code, &tries));
    status = End(v, code);
    if (v->Writer) Refresh(v, f);
    if (NT_SUCCESS(status))
        Report(v, &c->Name, FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_LAST_WRITE |
               FILE_NOTIFY_CHANGE_CREATION, FILE_ACTION_MODIFIED);
    return Finish(v, sp->FileObject, status);
}

static NTSTATUS IsEmpty(F2_VCB *v, const F2_NODE *node)
{
    uint64_t cursor = 0;
    F2_ENTRY entry;
    int code = f2_next(&v->Fs, node, &cursor, &entry);
    return code == F2_END ? STATUS_SUCCESS : code == F2_OK ? STATUS_DIRECTORY_NOT_EMPTY : F2Status(v, code);
}

/* The name goes with the last handle. It is the one that this handle used. */
static NTSTATUS MarkDeleted(F2_VCB *v, F2_CCB *c)
{
    F2_FCB *f = c->Fcb;
    if (c->Volume || !c->ParentIno || f->Node.ino == v->Fs.root.ino) return STATUS_CANNOT_DELETE;
    if (!v->Writer) return STATUS_MEDIA_WRITE_PROTECTED;
    if (f->Node.kind == F2_FILE && !(f->Node.mode & 0222)) return STATUS_CANNOT_DELETE;
    if (f->Node.kind == F2_DIR) {
        NTSTATUS status = IsEmpty(v, &f->Node);
        if (!NT_SUCCESS(status)) return status;
    }
    if (f->DeletePending) return STATUS_SUCCESS;
    UNICODE_STRING name = LastPart(&c->Name);
    f->DeleteBytes = F2EncodeName(&name, f->DeleteName);
    if (!f->DeleteBytes) return STATUS_CANNOT_DELETE;
    f->DeleteParent = c->ParentIno;
    f->DeletePending = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS SetDisposition(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp)
{
    PFILE_DISPOSITION_INFORMATION info = irp->AssociatedIrp.SystemBuffer;
    F2_FCB *f = c->Fcb;
    if (sp->Parameters.SetFile.Length < sizeof(*info)) return STATUS_INFO_LENGTH_MISMATCH;
    if (!info->DeleteFile) {
        f->DeletePending = FALSE;
        sp->FileObject->DeletePending = FALSE;
        return STATUS_SUCCESS;
    }
    if (f->Sections.ImageSectionObject || f->Sections.DataSectionObject) {
        ExReleaseResourceLite(&v->Gate);
        BOOLEAN unused = MmFlushImageSection(&f->Sections, MmFlushForDelete);
        F2AcquireGate(v);
        NTSTATUS status = F2CheckRequest(v, c, irp, sp, STATUS_SUCCESS);
        if (!NT_SUCCESS(status)) return status;
        if (!unused) return STATUS_CANNOT_DELETE;
    }
    NTSTATUS status = MarkDeleted(v, c);
    if (NT_SUCCESS(status)) sp->FileObject->DeletePending = TRUE;
    return status;
}

/* The last CLEANUP of a stream. Errors have nobody to go to. */
VOID F2FinishDelete(F2_VCB *v, F2_CCB *c)
{
    F2_FCB *f = c->Fcb;
    if (c->DeleteOnClose && !f->Gone && !v->Dismounted && !v->Removing) (void)MarkDeleted(v, c);
    if (!f->DeletePending || f->ActiveOpens || f->Gone || v->Dismounted || v->Removing) return;
    f->DeletePending = FALSE;
    if (!NT_SUCCESS(Begin(v))) return;
    F2_TIME now = Now();
    BOOLEAN directory = f->Node.kind == F2_DIR, last = directory || f->Node.links == 1;
    ULONG tries = 0;
    int code;
    do code = f2_remove(v->Writer, f->DeleteParent, f->DeleteName, f->DeleteBytes, &now);
    while (Reclaim(v, code, &tries));
    NTSTATUS status = End(v, code);
    if (!v->Writer) return;
    if (NT_SUCCESS(status) && last) F2ForgetStream(v, f);
    else Refresh(v, f);
    Refresh(v, F2FindStream(v, f->DeleteParent));
    if (NT_SUCCESS(status))
        Report(v, &c->Name, directory ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_REMOVED);
    (void)Finish(v, NULL, status);
}

/* A new file or folder at the end of a path whose other parts exist. */
NTSTATUS F2CreateFile(F2_VCB *v, PIO_STACK_LOCATION sp, F2_CCB *c, BOOLEAN directory, F2_NODE *node)
{
    if (!c->ParentIno || !v->Writable) return STATUS_OBJECT_NAME_NOT_FOUND;
    F2_FCB *above = F2FindStream(v, c->ParentIno);
    if (above && above->DeletePending) return STATUS_DELETE_PENDING;
    UCHAR raw[F2_NAME_MAX];
    UNICODE_STRING name = LastPart(&c->Name);
    ULONG bytes = F2EncodeName(&name, raw);
    if (!bytes) return STATUS_OBJECT_NAME_INVALID;
    F2_NODE parent;
    int code = f2_inode(&v->Fs, c->ParentIno, &parent);
    if (code != F2_OK) return F2Status(v, code);
    /* There are no Windows accounts on this volume. New files belong to
     * whoever owns the folder. */
    F2_OWNER owner = {parent.uid, parent.gid, directory ? 040755u : 0100644u};
    if (!directory && FlagOn(sp->Parameters.Create.FileAttributes, FILE_ATTRIBUTE_READONLY)) owner.mode &= ~0222u;
    NTSTATUS status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    F2_TIME now = Now();
    uint32_t ino;
    ULONG tries = 0;
    do code = f2_create(v->Writer, c->ParentIno, raw, bytes, &owner, &now, &ino);
    while (Reclaim(v, code, &tries));
    status = End(v, code);
    if (!v->Writer) return NT_SUCCESS(status) ? STATUS_IO_DEVICE_ERROR : status;
    Refresh(v, above);
    if (!NT_SUCCESS(status)) return status;
    code = f2_inode(&v->Fs, ino, node);
    if (code != F2_OK) return F2Status(v, code);
    Report(v, &c->Name, directory ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED);
    return Finish(v, sp->FileObject, STATUS_SUCCESS);
}

/* CREATE has set up the file object already. */
NTSTATUS F2Overwrite(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, F2_CCB *c)
{
    NTSTATUS status = Resize(v, c, irp, sp, 0, FALSE);
    if (!NT_SUCCESS(status)) return status;
    F2_FCB *f = c->Fcb;
    F2_TIME now = Now();
    F2_STATUS set = {NULL, &now, &now, NULL, NULL};
    uint32_t mode = Permissions(f->Node.mode, sp->Parameters.Create.FileAttributes);
    if (mode != (f->Node.mode & 07777u)) set.permissions = &mode;
    status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    status = End(v, f2_set_status(v->Writer, f->Node.ino, &set));
    if (v->Writer) Refresh(v, f);
    return Finish(v, sp->FileObject, status);
}

static BOOLEAN IsBelow(PCUNICODE_STRING path, PCUNICODE_STRING top)
{
    return path->Length > top->Length && RtlEqualMemory(path->Buffer, top->Buffer, top->Length) &&
        path->Buffer[top->Length / sizeof(WCHAR)] == L'\\';
}

typedef struct {
    UNICODE_STRING Folder, Name;
    ULONG Parent, Bytes;
    UCHAR Raw[F2_NAME_MAX]; /* The name in UTF-8. */
} DESTINATION;

/* A rename and a new link look the same. The I/O manager opened the folder
 * unless the new name is in the one of the old name. */
static NTSTATUS GetDestination(const F2_VCB *v, const F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, DESTINATION *to)
{
    PFILE_RENAME_INFORMATION info = irp->AssociatedIrp.SystemBuffer;
    PFILE_OBJECT target = sp->Parameters.SetFile.FileObject;
    ULONG header = FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName);
    C_ASSERT(FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName) == FIELD_OFFSET(FILE_LINK_INFORMATION, FileName));
    if (sp->Parameters.SetFile.Length < header || info->FileNameLength > sp->Parameters.SetFile.Length - header)
        return STATUS_INFO_LENGTH_MISMATCH;
    if (target) {
        F2_CCB *there = target->FsContext2;
        if (target->Vpb != v->Vpb || !there || there->Volume || there->Fcb->Node.kind != F2_DIR)
            return STATUS_NOT_SAME_DEVICE;
        if (there->Fcb->DeletePending || there->Fcb->Gone) return STATUS_DELETE_PENDING;
        to->Folder = there->Name;
        to->Name = target->FileName;
        to->Parent = there->Fcb->Node.ino;
    } else {
        if (!c->ParentIno) return STATUS_ACCESS_DENIED;
        to->Folder = c->Name;
        to->Folder.Length -= LastPart(&c->Name).Length + sizeof(WCHAR);
        to->Name.Length = to->Name.MaximumLength = (USHORT)info->FileNameLength;
        to->Name.Buffer = info->FileName;
        to->Parent = c->ParentIno;
    }
    if (to->Folder.Length == sizeof(WCHAR)) to->Folder.Length = 0; /* The root is just a slash. */
    if (!to->Name.Length || to->Name.Length > F2_NAME_MAX * sizeof(WCHAR) || to->Name.Length % sizeof(WCHAR))
        return STATUS_OBJECT_NAME_INVALID;
    for (ULONG i = 0; i < to->Name.Length / sizeof(WCHAR); ++i)
        if (F2Forbidden(to->Name.Buffer[i])) return STATUS_OBJECT_NAME_INVALID;
    to->Bytes = F2EncodeName(&to->Name, to->Raw);
    if (!to->Bytes) return STATUS_OBJECT_NAME_INVALID;
    return (ULONG)to->Folder.Length + to->Name.Length + sizeof(WCHAR) > F2_PATH_BYTES ?
        STATUS_NAME_TOO_LONG : STATUS_SUCCESS;
}

/* The full path, and room for the name as it is stored there. One buffer. */
static BOOLEAN JoinPath(const DESTINATION *to, PUNICODE_STRING path, PUNICODE_STRING found)
{
    ULONG bytes = to->Folder.Length + sizeof(WCHAR) + to->Name.Length, room = F2_NAME_MAX * sizeof(WCHAR);
    PWCHAR text = ExAllocatePool2(POOL_FLAG_PAGED, room + bytes, F2_TAG);
    if (!text) return FALSE;
    found->Buffer = text;
    found->Length = 0;
    found->MaximumLength = (USHORT)room;
    path->Buffer = text + F2_NAME_MAX;
    path->Length = path->MaximumLength = (USHORT)bytes;
    RtlCopyMemory(path->Buffer, to->Folder.Buffer, to->Folder.Length);
    path->Buffer[to->Folder.Length / sizeof(WCHAR)] = L'\\';
    RtlCopyMemory(path->Buffer + to->Folder.Length / sizeof(WCHAR) + 1, to->Name.Buffer, to->Name.Length);
    return TRUE;
}

/* One more name for a file. An existing file is never replaced. */
static NTSTATUS Link(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp)
{
    F2_FCB *f = c->Fcb;
    DESTINATION to;
    UNICODE_STRING path, found;
    F2_NODE there;
    if (c->Volume || f->DeletePending) return STATUS_ACCESS_DENIED;
    if (f->Node.kind == F2_DIR) return STATUS_FILE_IS_A_DIRECTORY;
    NTSTATUS status = GetDestination(v, c, irp, sp, &to);
    if (!NT_SUCCESS(status)) return status;
    if (!JoinPath(&to, &path, &found)) return STATUS_INSUFFICIENT_RESOURCES;
    status = F2Lookup(v, to.Parent, &to.Name, BooleanFlagOn(sp->FileObject->Flags, FO_OPENED_CASE_SENSITIVE),
                      &there, &found);
    if (NT_SUCCESS(status)) status = STATUS_OBJECT_NAME_COLLISION;
    else if (status == STATUS_OBJECT_NAME_NOT_FOUND) status = Begin(v);
    if (NT_SUCCESS(status)) {
        F2_TIME now = Now();
        ULONG tries = 0;
        int code;
        do code = f2_link(v->Writer, f->Node.ino, to.Parent, to.Raw, to.Bytes, &now);
        while (Reclaim(v, code, &tries));
        status = End(v, code);
        if (v->Writer) {
            Refresh(v, f);
            Refresh(v, F2FindStream(v, to.Parent));
        }
        if (NT_SUCCESS(status)) Report(v, &path, FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED);
        status = Finish(v, sp->FileObject, status);
    }
    ExFreePoolWithTag(found.Buffer, F2_TAG);
    return status;
}

static NTSTATUS Rename(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, BOOLEAN flushed)
{
    PFILE_RENAME_INFORMATION info = irp->AssociatedIrp.SystemBuffer;
    F2_FCB *f = c->Fcb;
    DESTINATION to;
    if (f->Gone) return STATUS_FILE_DELETED;
    if (c->Volume || !c->ParentIno || f->Node.ino == v->Fs.root.ino || f->DeletePending)
        return STATUS_ACCESS_DENIED;
    NTSTATUS status = GetDestination(v, c, irp, sp, &to);
    if (!NT_SUCCESS(status)) return status;
    UCHAR oldRaw[F2_NAME_MAX];
    UNICODE_STRING oldName = LastPart(&c->Name);
    ULONG oldBytes = F2EncodeName(&oldName, oldRaw), parent = to.Parent;
    if (!oldBytes) return STATUS_OBJECT_NAME_INVALID;

    /* Handles know their full path, so a folder with open files stays. */
    for (PLIST_ENTRY link = v->Handles.Flink; f->Node.kind == F2_DIR && link != &v->Handles; link = link->Flink) {
        F2_CCB *other = CONTAINING_RECORD(link, F2_CCB, Link);
        if (!other->Cleaned && IsBelow(&other->Name, &c->Name)) return STATUS_ACCESS_DENIED;
    }
    F2_NODE there;
    UNICODE_STRING path, found;
    F2_FCB *replaced = NULL;
    BOOLEAN sensitive = BooleanFlagOn(sp->FileObject->Flags, FO_OPENED_CASE_SENSITIVE);
    if (!JoinPath(&to, &path, &found)) return STATUS_INSUFFICIENT_RESOURCES;

    status = F2Lookup(v, parent, &to.Name, sensitive, &there, &found);
    BOOLEAN exists = NT_SUCCESS(status) && there.ino != f->Node.ino;
    /* Another name of this file. One of the two has to go. */
    BOOLEAN twin = NT_SUCCESS(status) && !exists &&
        (parent != c->ParentIno || !RtlEqualUnicodeString(&found, &oldName, FALSE));
    if (status == STATUS_OBJECT_NAME_NOT_FOUND) status = STATUS_SUCCESS;
    if (twin && !info->ReplaceIfExists) status = STATUS_OBJECT_NAME_COLLISION;
    if (NT_SUCCESS(status) && exists) {
        replaced = F2FindStream(v, there.ino);
        if (!info->ReplaceIfExists) status = STATUS_OBJECT_NAME_COLLISION;
        else if (there.kind == F2_DIR || f->Node.kind == F2_DIR || F2IsReadOnly(&there) ||
                 (replaced && replaced->ActiveOpens)) status = STATUS_ACCESS_DENIED;
        else if (replaced && !flushed && (replaced->Sections.ImageSectionObject || replaced->Sections.DataSectionObject)) {
            /* A program that has ended may still be in memory. Everything
             * can change meanwhile, so start over. */
            ExFreePoolWithTag(found.Buffer, F2_TAG);
            status = F2CheckRequest(v, c, irp, sp, F2FlushImage(v, replaced, TRUE));
            return NT_SUCCESS(status) ? Rename(v, c, irp, sp, TRUE) : status;
        }
    }
    if (NT_SUCCESS(status)) status = Begin(v);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(found.Buffer, F2_TAG);
        return status;
    }
    F2_TIME now = Now();
    int code = F2_OK;
    if (exists && !RtlEqualUnicodeString(&found, &to.Name, FALSE)) {
        /* The other spelling would stay as a second file. */
        UCHAR raw[F2_NAME_MAX];
        ULONG bytes = F2EncodeName(&found, raw);
        code = bytes ? f2_remove(v->Writer, parent, raw, bytes, &now) : F2_UNSUPPORTED;
    }
    ULONG tries = 0;
    if (code == F2_OK) do {
        code = twin ? f2_remove(v->Writer, c->ParentIno, oldRaw, oldBytes, &now) :
            f2_rename(v->Writer, c->ParentIno, oldRaw, oldBytes, parent, to.Raw, to.Bytes, exists, &now);
    } while (Reclaim(v, code, &tries));
    status = End(v, code);
    if (v->Writer) {
        if (exists && replaced) {
            if (there.links == 1) F2ForgetStream(v, replaced);
            else Refresh(v, replaced);
        }
        Refresh(v, f);
        Refresh(v, F2FindStream(v, c->ParentIno));
        if (parent != c->ParentIno) Refresh(v, F2FindStream(v, parent));
    }
    if (NT_SUCCESS(status)) {
        ULONG filter = f->Node.kind == F2_DIR ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME;
        BOOLEAN stays = parent == c->ParentIno;
        Report(v, &c->Name, filter, stays ? FILE_ACTION_RENAMED_OLD_NAME : FILE_ACTION_REMOVED);
        Report(v, &path, filter, stays ? FILE_ACTION_RENAMED_NEW_NAME : FILE_ACTION_ADDED);
        /* The same name in other handles. Without memory they keep the old
         * one, which only affects what they report. */
        UNICODE_STRING old = c->Name;
        for (PLIST_ENTRY link = v->Handles.Flink; link != &v->Handles; link = link->Flink) {
            F2_CCB *other = CONTAINING_RECORD(link, F2_CCB, Link);
            if (other == c || other->Fcb != f || !RtlEqualUnicodeString(&other->Name, &old, FALSE)) continue;
            F2SetName(other, &path, parent);
        }
        F2SetName(c, &path, parent);
        status = Finish(v, sp->FileObject, status);
    }
    ExFreePoolWithTag(found.Buffer, F2_TAG);
    return status;
}

/* The text of a link as Linux writes it, or zero if there is no such text. */
static ULONG EncodeTarget(PCWCH text, ULONG units, PUCHAR raw)
{
    ULONG used = 0;
    for (ULONG i = 0; i < units;) {
        UCHAR part[F2_NAME_MAX];
        ULONG start = i, bytes = 1;
        part[0] = '/';
        while (i < units && text[i] != L'\\' && text[i] != L'/')
            if (F2Forbidden(text[i++])) return 0;
        if (i == start) {
            ++i;
        } else {
            if (i - start > F2_NAME_MAX) return 0;
            UNICODE_STRING name = {(USHORT)((i - start) * sizeof(WCHAR)), 0, (PWCH)text + start};
            name.MaximumLength = name.Length;
            bytes = F2EncodeName(&name, part);
        }
        if (!bytes || used + bytes > F2_SYMLINK_MAX) return 0;
        RtlCopyMemory(raw + used, part, bytes);
        used += bytes;
    }
    return used > 1 && raw[0] == '/' && raw[1] == '/' ? 0 : used;
}

/* Turn a new file or folder into a symbolic link, which is how Windows makes
 * one. Linux knows no drive letters, so only relative targets work, and those
 * from the root of the volume. Like all other links, it cannot lead away from
 * the volume, so this does not need the privilege that NTFS asks for. */
NTSTATUS F2SetReparse(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp)
{
    const REPARSE_DATA_BUFFER *data = irp->AssociatedIrp.SystemBuffer;
    ULONG size = sp->Parameters.FileSystemControl.InputBufferLength;
    const ULONG header = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);
    if (!v->Writable) return STATUS_MEDIA_WRITE_PROTECTED;
    if (!c || c->Volume) return STATUS_INVALID_PARAMETER;
    F2_FCB *f = c->Fcb;
    if (!FlagOn(c->Access, FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES)) return STATUS_ACCESS_DENIED;
    if (!data || size < REPARSE_DATA_BUFFER_HEADER_SIZE ||
        size != REPARSE_DATA_BUFFER_HEADER_SIZE + (ULONG)data->ReparseDataLength) return STATUS_IO_REPARSE_DATA_INVALID;
    if (data->ReparseTag != IO_REPARSE_TAG_SYMLINK) return STATUS_NOT_SUPPORTED;
    if (size < header) return STATUS_IO_REPARSE_DATA_INVALID;
    ULONG start = data->SymbolicLinkReparseBuffer.SubstituteNameOffset;
    ULONG bytes = data->SymbolicLinkReparseBuffer.SubstituteNameLength;
    if (start > size - header || bytes > size - header - start || !bytes || (start | bytes) % sizeof(WCHAR))
        return STATUS_IO_REPARSE_DATA_INVALID;
    if (!FlagOn(data->SymbolicLinkReparseBuffer.Flags, SYMLINK_FLAG_RELATIVE)) return STATUS_NOT_SUPPORTED;
    if (f->Gone) return STATUS_FILE_DELETED;
    if (f->DeletePending) return STATUS_DELETE_PENDING;
    if (!c->ParentIno || f->Node.ino == v->Fs.root.ino) return STATUS_ACCESS_DENIED;
    if (f->ActiveOpens > 1) return STATUS_SHARING_VIOLATION; /* It becomes something else for all of them. */

    UCHAR raw[F2_NAME_MAX];
    UNICODE_STRING name = LastPart(&c->Name);
    ULONG length = F2EncodeName(&name, raw);
    if (!length) return STATUS_OBJECT_NAME_INVALID;
    PUCHAR target = ExAllocatePool2(POOL_FLAG_PAGED, F2_SYMLINK_MAX, F2_TAG);
    if (!target) return STATUS_INSUFFICIENT_RESOURCES;
    ULONG used = EncodeTarget(data->SymbolicLinkReparseBuffer.PathBuffer + start / sizeof(WCHAR),
                              bytes / sizeof(WCHAR), target);
    NTSTATUS status = used ? Begin(v) : STATUS_OBJECT_NAME_INVALID;
    if (NT_SUCCESS(status)) {
        F2_TIME now = Now();
        ULONG tries = 0;
        int code;
        do code = f2_make_symlink(v->Writer, c->ParentIno, raw, length, target, used, &now);
        while (Reclaim(v, code, &tries));
        status = End(v, code);
        if (v->Writer) {
            Refresh(v, f);
            Refresh(v, F2FindStream(v, c->ParentIno));
        }
        if (NT_SUCCESS(status)) Report(v, &c->Name, FILE_NOTIFY_CHANGE_ATTRIBUTES, FILE_ACTION_MODIFIED);
        status = Finish(v, sp->FileObject, status);
    }
    ExFreePoolWithTag(target, F2_TAG);
    return status;
}

NTSTATUS F2SetInformation(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp)
{
    if (!v->Writable) return STATUS_MEDIA_WRITE_PROTECTED;
    if (!irp->AssociatedIrp.SystemBuffer) return STATUS_INFO_LENGTH_MISMATCH;
    if (c->Fcb->Gone) return STATUS_FILE_DELETED;
    switch (sp->Parameters.SetFile.FileInformationClass) {
    case FileBasicInformation:
        return SetBasic(v, c, irp, sp);
    case FileDispositionInformation:
        return SetDisposition(v, c, irp, sp);
    case FileRenameInformation:
        return Rename(v, c, irp, sp, FALSE);
    case FileLinkInformation:
        return Link(v, c, irp, sp);
    case FileEndOfFileInformation: {
        if (sp->Parameters.SetFile.Length < sizeof(FILE_END_OF_FILE_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
        if (sp->Parameters.SetFile.AdvanceOnly) return STATUS_SUCCESS;
        return Resize(v, c, irp, sp, ((PFILE_END_OF_FILE_INFORMATION)irp->AssociatedIrp.SystemBuffer)->EndOfFile.QuadPart, FALSE);
    }
    case FileAllocationInformation: {
        if (sp->Parameters.SetFile.Length < sizeof(FILE_ALLOCATION_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
        return Resize(v, c, irp, sp, ((PFILE_ALLOCATION_INFORMATION)irp->AssociatedIrp.SystemBuffer)->AllocationSize.QuadPart, TRUE);
    }
    default:
        /* Windows then tries the older forms of delete and rename. */
        return STATUS_INVALID_PARAMETER;
    }
}
