/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Changes to a volume, all with Gate held. They go straight to the write
 * engine, not through the Windows cache, unless a program has mapped the file.
 * Readers without Gate finish before anything changes. The engine shows every
 * change at once, but only a checkpoint makes it durable. One is due a few
 * seconds after a change. New contents of blocks that the last checkpoint uses
 * can also go there, and then a flush is enough. */
#define COMMIT_DELAY (5ll * 10 * 1000 * 1000)
/* After somebody has saved a file, he may do so again. Until then, this much of
 * it changes in place. */
#define IN_PLACE_BYTES (256u * 1024)
/* How long a request that saves something waits for the next one to share
 * that, and for all of them. */
#define SAVE_QUIET (250ull * 10)
#define SAVE_MOST (5ull * 10 * 1000)
/* A worn volume gets cleaned after this time without requests, with pauses
 * in between that are longer than the work. */
#define QUIET_TIME (10ll * 10 * 1000 * 1000)
#define CLEAN_PAUSE (2ll * 100 * 10 * 1000)
#define CLEAN_REST 4
/* How much one request tells the disk to forget, and how often the disk
 * hears about all free segments of a volume. */
#define DISCARD_BYTES (4ull * 1024 * 1024 * 1024)
#define TRIM_INTERVAL (7ll * 24 * 60 * 60 * 10 * 1000 * 1000)
/* How much one request may move to make room. */
#define CLEAN_ROUNDS 8u
#define CLEAN_BYTES (4u * 1024 * 1024)
#define MAPPED_STEP (1024u * 1024) /* A power of two. */
#define EPOCH_OFFSET 116444736000000000ll /* 1970 in Windows time. */

static UNICODE_STRING ServiceKey;
static LIST_ENTRY Mounts; /* Writable volumes. */
static ERESOURCE MountLock; /* Comes after Gate. */
static BOOLEAN Ready;
static KEVENT Awake;
#define WAKE_STEP (250ll * 10 * 1000)
#define WAKE_STEPS 2400 /* Ten minutes. */
#define WAKE_ENDING 40 /* Ten seconds. */
static volatile LONG WakeSteps; /* How long the current sleep was waited for. */
static volatile LONG64 LastStep;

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

BOOLEAN F2SupportsWrites(VOID)
{
    return Ready;
}

/* The registry has two values for a volume, by its UUID: whether an
 * administrator allows writing, and when the disk last heard about all of its
 * free segments. Do not hold Gate, because Windows may be using a registry
 * file on that very volume.
 *
 * Volumes that nobody unmounted need the second kind of permission. They look
 * the same if Linux only sleeps with its memory on a disk. It would go on
 * with what it remembers, and damage a volume that has changed since. So this
 * permission counts once, and becomes the ordinary one. */
enum { ALLOW_NOTHING, ALLOW_WRITING, ALLOW_RECOVERY };
typedef struct {
    HANDLE Key;
    UNICODE_STRING Name;
    WCHAR Text[36 + 8];
} F2_SETTING;

static NTSTATUS OpenSetting(const uint8_t *uuid, BOOLEAN trim, ACCESS_MASK access, F2_SETTING *setting)
{
    static const UNICODE_STRING sub = RTL_CONSTANT_STRING(L"Writable");
    static const WCHAR hex[] = L"0123456789abcdef";
    PWCHAR text = setting->Text;
    ULONG n = 0;
    for (ULONG i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) text[n++] = L'-';
        text[n++] = hex[uuid[i] >> 4];
        text[n++] = hex[uuid[i] & 15];
    }
    if (trim) RtlCopyMemory(text + n, L".trimmed", 8 * sizeof(WCHAR));
    setting->Name.Buffer = text;
    setting->Name.Length = setting->Name.MaximumLength = (USHORT)((n + (trim ? 8 : 0)) * sizeof(WCHAR));
    OBJECT_ATTRIBUTES attributes;
    HANDLE service;
    InitializeObjectAttributes(&attributes, &ServiceKey, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    NTSTATUS status = ZwOpenKey(&service, KEY_READ, &attributes);
    if (!NT_SUCCESS(status)) return status;
    InitializeObjectAttributes(&attributes, (PUNICODE_STRING)&sub, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, service, NULL);
    status = ZwOpenKey(&setting->Key, access, &attributes);
    ZwClose(service);
    return status;
}

static NTSTATUS ReadSetting(const uint8_t *uuid, BOOLEAN trim, ULONG type, PVOID value, ULONG size)
{
    F2_SETTING setting;
    union {
        KEY_VALUE_PARTIAL_INFORMATION Value;
        UCHAR Bytes[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(LONGLONG)];
    } data;
    ULONG bytes;
    NTSTATUS status = OpenSetting(uuid, trim, KEY_READ, &setting);
    if (!NT_SUCCESS(status)) return status;
    status = ZwQueryValueKey(setting.Key, &setting.Name, KeyValuePartialInformation, &data, sizeof(data), &bytes);
    ZwClose(setting.Key);
    if (!NT_SUCCESS(status)) return status;
    if (data.Value.Type != type || data.Value.DataLength != size) return STATUS_OBJECT_TYPE_MISMATCH;
    RtlCopyMemory(value, data.Value.Data, size);
    return STATUS_SUCCESS;
}

static BOOLEAN ChangeSetting(const uint8_t *uuid, BOOLEAN trim, ULONG type, PVOID value, ULONG size)
{
    F2_SETTING setting;
    NTSTATUS status = OpenSetting(uuid, trim, KEY_WRITE, &setting);
    if (!NT_SUCCESS(status)) return FALSE;
    status = ZwSetValueKey(setting.Key, &setting.Name, 0, type, value, size);
    ZwClose(setting.Key);
    return NT_SUCCESS(status);
}

static NTSTATUS WhatIsAllowed(const uint8_t *uuid, PULONG allowed)
{
    ULONG value;
    NTSTATUS status = ReadSetting(uuid, FALSE, REG_DWORD, &value, sizeof(value));
    *allowed = NT_SUCCESS(status) && value <= ALLOW_RECOVERY ? value : ALLOW_NOTHING;
    /* Usually there is no such value. That is an answer, too. */
    return status == STATUS_INSUFFICIENT_RESOURCES || status == STATUS_NO_MEMORY ?
        STATUS_INSUFFICIENT_RESOURCES : STATUS_SUCCESS;
}

static BOOLEAN IsTrimDue(const uint8_t *uuid)
{
    LARGE_INTEGER now, last;
    KeQuerySystemTimePrecise(&now);
    /* Somebody can have set the clock back. */
    return !NT_SUCCESS(ReadSetting(uuid, TRUE, REG_QWORD, &last, sizeof(last))) || last.QuadPart > now.QuadPart ||
        now.QuadPart - last.QuadPart >= TRIM_INTERVAL;
}

static VOID SetTrimmed(const uint8_t *uuid)
{
    LARGE_INTEGER now;
    KeQuerySystemTimePrecise(&now);
    (void)ChangeSetting(uuid, TRUE, REG_QWORD, &now, sizeof(now));
}

static int WriteBlocks(void *context, uint64_t block, uint32_t count, const uint8_t *data)
{
    F2_VCB *v = context;
    if (F2QueueWrites(v, block, count, data) != F2_OK) return F2_IO;
    F2UpdateBlocks(v, block, count, data);
    return F2_OK;
}

static int ReplaceBlocks(void *context, uint64_t block, uint32_t count, const uint8_t *data)
{
    F2_VCB *v = context;
    if (F2QueuePlaces(v, block, count, data) != F2_OK) return F2_IO;
    F2UpdateBlocks(v, block, count, data);
    return F2_OK;
}

static int Flush(void *context)
{
    F2_VCB *v = context;
    if (F2SendWrites(v) != F2_OK || !NT_SUCCESS(F2FlushDevice(v))) return F2_IO;
    v->Out.Unflushed = FALSE;
    return F2_OK;
}

static void *Allocate(void *context, uint32_t bytes)
{
    UNREFERENCED_PARAMETER(context);
    /* The engine cannot go on without it. */
    ULONGLONG since = KeQueryInterruptTime();
    void *memory;
    do memory = ExAllocatePool2(POOL_FLAG_PAGED | POOL_FLAG_UNINITIALIZED, bytes, F2_TAG);
    while (!memory && F2AwaitMemory(since, F2_PATIENCE_FOR_DATA));
    return memory;
}

static void Release(void *context, void *memory)
{
    UNREFERENCED_PARAMETER(context);
    ExFreePoolWithTag(memory, F2_TAG);
}

static BOOLEAN WorkQuietly(F2_VCB *v);
static VOID Schedule(F2_VCB *v, LONGLONG delay, BOOLEAN quiet);
static NTSTATUS CheckDisk(F2_VCB *v);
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
    v->CommitWaits = FALSE;
    /* Nothing here is urgent enough to wait for the end of a sleep. */
    BOOLEAN asleep = F2IsAsleep(v);
    BOOLEAN trimmed = !asleep && !v->Dismounted && !v->Removing && NT_SUCCESS(CheckDisk(v)) &&
        NT_SUCCESS(F2Commit(v)) && WorkQuietly(v);
    if (asleep && !v->Dismounted && !v->Removing && v->Writer) Schedule(v, COMMIT_DELAY, TRUE);
    /* If nobody could look at the disk, everything still waits in memory. */
    if (!v->Dismounted && !v->Removing && v->Writer && f2_is_changed(v->Writer, 0)) Schedule(v, COMMIT_DELAY, FALSE);
    F2PurgeLate(v);
    ExReleaseResourceLite(&v->Gate);
    FsRtlExitFileSystem();
    if (trimmed) SetTrimmed(v->Fs.uuid);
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
 * engine does not know stays read-only. Only a lack of memory is an error. */
NTSTATUS F2AttachWriter(PDEVICE_OBJECT device)
{
    F2_VCB *v = device->DeviceExtension;
    ULONG allowed = ALLOW_NOTHING;
    if (Ready && !NT_SUCCESS(WhatIsAllowed(v->Fs.uuid, &allowed))) return STATUS_INSUFFICIENT_RESOURCES;
    if (allowed == ALLOW_NOTHING || !F2IsDiskWritable(v)) return STATUS_SUCCESS;
    v->CommitWork = IoAllocateWorkItem(device);
    if (!v->CommitWork || !F2PrepareWrites(v)) return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeTimer(&v->CommitTimer);
    KeInitializeDpc(&v->CommitDpc, CommitDpc, v);
    F2_WRITE_OPS ops = {WriteBlocks, ReplaceBlocks, Flush, Allocate, Release, v};
    F2_TIME now = Now();
    BOOLEAN recover = allowed == ALLOW_RECOVERY;
    allowed = ALLOW_WRITING;
    if (recover) recover = ChangeSetting(v->Fs.uuid, FALSE, REG_DWORD, &allowed, sizeof(allowed));
    int code = f2_writer_open(&v->Fs, &ops, recover ? &now : NULL, &v->Writer);
    if (code != F2_OK) {
        F2DropWrites(v);
        F2DropBlocks(v);
        if (code != F2_NO_MEMORY) return STATUS_SUCCESS;
        allowed = ALLOW_RECOVERY; /* For the next attempt. */
        if (recover) (void)ChangeSetting(v->Fs.uuid, FALSE, REG_DWORD, &allowed, sizeof(allowed));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    F2FreeRecovery(&v->Fs);
    v->Writable = TRUE;
    v->Discards = F2CanDiscard(v);
    v->Prepared = ReadAcquire(&F2Sleeps);
    ClearFlag(device->Characteristics, FILE_READ_ONLY_DEVICE);
    ExEnterCriticalRegionAndAcquireResourceExclusive(&MountLock);
    InsertTailList(&Mounts, &v->MountLink);
    ExReleaseResourceAndLeaveCriticalRegion(&MountLock);
    v->Asleep = !KeReadStateEvent(&Awake); /* F2CommitAll may have missed it. */
    if (!v->Discards || !IsTrimDue(v->Fs.uuid)) return STATUS_SUCCESS;
    v->TrimDue = TRUE;
    v->LastUse = KeQueryInterruptTime();
    Schedule(v, QUIET_TIME, TRUE);
    return STATUS_SUCCESS;
}

/* Everything that was read before a change, except raw blocks and names.
 * Whoever changes a name says so with F2NameAdded or F2NameRemoved. */
static VOID DropViews(F2_VCB *v)
{
    F2DropLinkIndex(v);
    F2ForgetPaths(v);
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
    v->Lost = TRUE;
    F2DropWrites(v);
    F2DropBlocks(v); /* May hold blocks that never reached the disk. */
    (void)f2_writer_close(writer);
    F2DropNames(v);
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
    if (writer && f2_is_changed(writer, 0)) v->Lost = TRUE;
    v->Writer = NULL;
    F2DropWrites(v);
    v->Out.Failed = TRUE;
    if (writer) (void)f2_writer_close(writer);
    ExEnterCriticalRegionAndAcquireResourceExclusive(&MountLock);
    if (v->MountLink.Flink) RemoveEntryList(&v->MountLink);
    v->MountLink.Flink = NULL;
    ExReleaseResourceAndLeaveCriticalRegion(&MountLock);
}

/* Windows announced a sleep, everything was committed, and nothing may change
 * until it is over. */
BOOLEAN F2IsAsleep(F2_VCB *v)
{
    return ReadBooleanAcquire(&v->Asleep) && !KeReadStateEvent(&Awake);
}

/* How long this thread may wait for the end of a sleep. When Windows ends a
 * program, nobody will see what becomes of its last request. But closing its
 * files can mean to delete one or to save what it changed in a mapping. */
static LONG Patience(VOID)
{
    PIRP top = IoGetTopLevelIrp();
    /* Other file systems can keep something else there. */
    BOOLEAN request = (ULONG_PTR)top > FSRTL_MAX_TOP_LEVEL_IRP_FLAG && top->Type == IO_TYPE_IRP;
    /* A thread of the volume does not end with the program, but what it does
     * for it is cancelled. */
    if (!PsIsThreadTerminating(PsGetCurrentThread()) && !(request && top->Cancel)) return WAKE_STEPS;
    if (!request || FlagOn(top->Flags, IRP_PAGING_IO)) return WAKE_ENDING;
    UCHAR op = IoGetCurrentIrpStackLocation(top)->MajorFunction;
    return op == IRP_MJ_CLEANUP || op == IRP_MJ_CLOSE ? WAKE_ENDING : 0;
}

/* Called without Gate. FALSE if it took too long. Time also passes while
 * Windows saves its memory and nothing else runs, but that is only one step.
 * All threads count together, so a program with many files ends in time. */
BOOLEAN F2SleepIsOver(F2_VCB *v)
{
    LARGE_INTEGER step;
    step.QuadPart = -WAKE_STEP;
    while (F2IsAsleep(v)) {
        if (KeWaitForSingleObject(&Awake, Executive, KernelMode, FALSE, &step) == STATUS_SUCCESS) break;
        LONG64 now = (LONG64)KeQueryInterruptTime(), last = ReadAcquire64(&LastStep);
        if (now - last >= WAKE_STEP && InterlockedCompareExchange64(&LastStep, now, last) == last)
            InterlockedIncrement(&WakeSteps);
        if (ReadAcquire(&WakeSteps) >= Patience()) return FALSE;
    }
    return TRUE;
}

/* Called with Gate held, before a change. Windows announces a shutdown like a
 * sleep. It then opens every volume, and nothing wakes the threads here until
 * it is done with that. So wait without Gate. */
VOID F2AwaitChanges(F2_VCB *v)
{
    while (v->Asleep) {
        if (!F2IsAsleep(v)) {
            /* Forget it now. The next sleep may be announced at any time. */
            WriteBooleanRelease(&v->Asleep, FALSE);
            F2NoticeSleep(v);
            return;
        }
        ExReleaseResourceLite(&v->Gate);
        BOOLEAN over = F2SleepIsOver(v);
        F2AcquireGate(v);
        if (!over) return;
    }
}

/* After something that needed to let go of Gate in the middle of a change. */
static VOID Resume(F2_VCB *v)
{
    F2AcquireGate(v);
    F2AwaitChanges(v);
}

/* Whether this is still the volume on the disk. Another system may have used
 * it while Windows was asleep, and a write that is based on old memory would
 * damage it. */
static NTSTATUS CheckDisk(F2_VCB *v)
{
    if (v->Asleep) {
        if (F2IsAsleep(v)) return STATUS_DEVICE_NOT_READY;
        WriteBooleanRelease(&v->Asleep, FALSE);
        F2NoticeSleep(v);
    }
    return FlagOn(v->Vpb->RealDevice->Flags, DO_VERIFY_VOLUME) ? F2Verify(v, v->Vpb) : STATUS_SUCCESS;
}

static VOID AwaitReaders(F2_VCB *v)
{
    v->GateReads = TRUE;
    ExWaitForRundownProtectionRelease(&v->Reads);
    v->GateReads = FALSE;
    ExReInitializeRundownProtection(&v->Reads);
    ++v->ReadEpoch;
}

/* This can compare the volume with the disk again, which frees all streams
 * without a handle. Look them up afterwards. */
static NTSTATUS Begin(F2_VCB *v)
{
    if (!v->Writer) return STATUS_MEDIA_WRITE_PROTECTED;
    if (KeGetCurrentIrql() > APC_LEVEL) return STATUS_INVALID_DEVICE_REQUEST;
    NTSTATUS status = CheckDisk(v);
    if (NT_SUCCESS(status)) AwaitReaders(v);
    return status;
}

/* What the engine said about a change. */
static NTSTATUS Check(F2_VCB *v, int code)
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
    return STATUS_SUCCESS;
}

/* Called with Gate held. Either a commit is due, or in quiet times another
 * segment to clean. A commit does not wait for that. */
static VOID Schedule(F2_VCB *v, LONGLONG delay, BOOLEAN quiet)
{
    if (InterlockedExchange(&v->CommitQueued, 1) &&
        (quiet || !v->CommitWaits || !KeCancelTimer(&v->CommitTimer))) return;
    LARGE_INTEGER due;
    due.QuadPart = -delay;
    v->CommitWaits = quiet;
    KeSetTimer(&v->CommitTimer, due, &v->CommitDpc);
}

static NTSTATUS End(F2_VCB *v, int code)
{
    NTSTATUS status = Check(v, code);
    if (NT_SUCCESS(status) && f2_is_changed(v->Writer, 0)) Schedule(v, COMMIT_DELAY, FALSE);
    return status;
}

/* A checkpoint moves every inode that changed. */
NTSTATUS F2Commit(F2_VCB *v)
{
    if (!v->Writer) return STATUS_SUCCESS;
    if (!f2_is_changed(v->Writer, 0)) {
        v->Unsaved = F2NeedNothing;
        return STATUS_SUCCESS;
    }
    NTSTATUS status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    for (PLIST_ENTRY link = v->Files.Flink; link != &v->Files; link = link->Flink) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        f->Changed = f->Node.ino && !f->Gone && f2_is_changed(v->Writer, f->Node.ino);
    }
    status = End(v, f2_commit(v->Writer));
    if (NT_SUCCESS(status)) v->Unsaved = F2NeedNothing;
    for (PLIST_ENTRY link = v->Files.Flink; v->Writer && link != &v->Files; link = link->Flink) {
        F2_FCB *f = CONTAINING_RECORD(link, F2_FCB, Link);
        if (f->Changed) Refresh(v, f);
    }
    return status;
}

/* For contents that changed in place. The times of their files wait for the next
 * checkpoint. Readers do not notice, unless it fails. */
static NTSTATUS StorePlaces(F2_VCB *v)
{
    NTSTATUS status = v->Writer ? CheckDisk(v) : STATUS_SUCCESS;
    if (!NT_SUCCESS(status) || !v->Writer) return status;
    int code = F2SendPlaces(v);
    if (code == F2_OK && !NT_SUCCESS(F2FlushDevice(v))) code = F2_IO;
    if (code != F2_OK) {
        AwaitReaders(v);
        return Check(v, code);
    }
    v->Out.Unflushed = FALSE;
    v->Unsaved = F2NeedNothing;
    return STATUS_SUCCESS;
}

/* Longer than the work since then took, so that others get the disk, too. */
static VOID Rest(F2_VCB *v, ULONGLONG start)
{
    LONGLONG took = (LONGLONG)(KeQueryInterruptTime() - start);
    Schedule(v, max(CLEAN_PAUSE, CLEAN_REST * took), TRUE);
}

/* If not, come back when it may be. */
static BOOLEAN IsQuiet(F2_VCB *v, ULONGLONG now)
{
    ULONGLONG quiet = now - v->LastUse;
    if (quiet >= QUIET_TIME) return TRUE;
    Schedule(v, QUIET_TIME - (LONGLONG)quiet, TRUE);
    return FALSE;
}

/* Whole free segments keep large files in one piece. Get some back while
 * nobody needs the disk, but only after something was written, so that a
 * volume that is just read stays as it is. Every step ends with a commit. */
static VOID CleanQuietly(F2_VCB *v)
{
    ULONGLONG start = KeQueryInterruptTime();
    if (!f2_is_worn(v->Writer) || !IsQuiet(v, start) || !NT_SUCCESS(Begin(v))) return;
    NTSTATUS status = Check(v, f2_clean(v->Writer, 1));
    if (!NT_SUCCESS(F2Commit(v)) || !NT_SUCCESS(status)) return;
    Rest(v, start);
}

/* An SSD works better when it knows which blocks nobody needs any more. After
 * a commit, that is true for all segments that became free. FALSE if there
 * are none. */
static BOOLEAN Discard(F2_VCB *v)
{
    F2_DISCARD request;
    ULONG count = 0;
    if (!v->Discards || !v->Writer || v->LockOwner) return FALSE;
    for (uint32_t left = (uint32_t)(DISCARD_BYTES / F2_BLOCK), blocks; count < RTL_NUMBER_OF(request.Range); left -= blocks) {
        uint64_t first;
        blocks = f2_take_stale(v->Writer, left, &first);
        if (!blocks) break;
        request.Range[count].StartingOffset = (LONGLONG)first * F2_BLOCK;
        request.Range[count++].LengthInBytes = (ULONGLONG)blocks * F2_BLOCK;
    }
    if (!count) return FALSE;
    /* A disk that refuses is not asked again. No data depends on it. */
    NTSTATUS status = F2DiscardBlocks(v, &request, count);
    F2Trace(v, L"discard", NULL, (ULONG)status);
    v->Discards = NT_SUCCESS(status);
    return TRUE;
}

/* With Gate held, after everything was committed. TRUE once the disk has
 * heard about all segments that were free. */
static BOOLEAN WorkQuietly(F2_VCB *v)
{
    ULONGLONG start = KeQueryInterruptTime();
    if (!v->Writer || v->Dismounted || v->DismountPending || v->Removing || v->Stopping) return FALSE;
    if (v->LockOwner) {
        if (v->TrimDue || v->Trimming) Schedule(v, QUIET_TIME, TRUE);
        return FALSE;
    }
    if (v->Trimming && !IsQuiet(v, start)) return FALSE;
    if (Discard(v)) {
        Rest(v, start);
        return FALSE;
    }
    BOOLEAN trimmed = v->Trimming && v->Discards;
    v->Trimming = FALSE;
    if (v->TrimDue && v->Discards) {
        if (!IsQuiet(v, start)) return FALSE;
        v->TrimDue = FALSE;
        v->Trimming = TRUE;
        f2_mark_stale(v->Writer);
        Rest(v, start);
        return FALSE;
    }
    CleanQuietly(v);
    return trimmed;
}

NTSTATUS F2CommitLast(F2_VCB *v)
{
    NTSTATUS status = v->Writer ? CheckDisk(v) : STATUS_SUCCESS;
    if (NT_SUCCESS(status)) status = F2Commit(v);
    if (NT_SUCCESS(status)) (void)Discard(v);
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

static VOID EndSleep(VOID)
{
    InterlockedIncrement(&F2Sleeps);
    KeSetEvent(&Awake, IO_NO_INCREMENT, FALSE);
}

/* Windows is about to stop or to sleep. Nothing may stay in memory from here
 * on, and in the second case nothing changes before it is awake. */
VOID F2CommitAll(BOOLEAN sleep)
{
    if (!Ready) return;
    /* Nothing else ends the sleep that was announced before a shutdown. */
    if (!sleep) EndSleep();
    for (;;) {
        F2_VCB *v = NULL;
        ExEnterCriticalRegionAndAcquireResourceExclusive(&MountLock);
        for (PLIST_ENTRY link = Mounts.Flink; !v && link != &Mounts; link = link->Flink) {
            F2_VCB *next = CONTAINING_RECORD(link, F2_VCB, MountLink);
            BOOLEAN done = sleep ? next->Prepared == F2Sleeps + 1 : next->Stopping;
            if (!done && ExAcquireRundownProtection(&next->Lifetime)) v = next;
            if (sleep) next->Prepared = F2Sleeps + 1;
            else next->Stopping = TRUE;
        }
        ExReleaseResourceAndLeaveCriticalRegion(&MountLock);
        if (!v) return;
        F2AcquireGate(v);
        WriteBooleanRelease(&v->Asleep, FALSE); /* An earlier sleep is over. */
        if (!v->Dismounted && !v->Removing) (void)F2WriteAllPages(v, NULL);
        if (!v->Dismounted && !v->Removing) (void)F2CommitLast(v);
        WriteBooleanRelease(&v->Asleep, sleep);
        ExReleaseResourceLite(&v->Gate);
        ExReleaseRundownProtection(&v->Lifetime);
    }
}

/* A flush takes milliseconds, and a checkpoint needs two. One is enough for all
 * changes before it. So programs that save small changes one by one share it, if
 * they do so from several threads or with several requests at once. */
F2_SAVE_ROLE F2JoinSave(F2_VCB *v, PIRP irp, F2_NEED need, F2_SAVE *wait)
{
    if (v->Writer && !(need == F2NeedFlush ? F2HasPlaces(v) : f2_is_changed(v->Writer, 0))) return F2SaveNothing;
    if (v->Unsaved < need) v->Unsaved = need;
    InterlockedIncrement(&v->SavesJoined);
    if (!wait) IoMarkIrpPending(irp);
    if (!v->SaveBegun) {
        v->SaveBegun = TRUE;
        return F2SaveAll;
    }
    if (wait) KeInitializeEvent(&wait->Done, NotificationEvent, FALSE);
    irp->Tail.Overlay.DriverContext[0] = wait;
    InsertTailList(&v->Savers, &irp->Tail.Overlay.ListEntry);
    return F2SaveWaits;
}

/* Whoever got an answer the last time often has the next request within
 * microseconds. If the first of them went ahead, the others would have to wait
 * twice as long. A program that saves one change after the other is alone each
 * time and never waits here. */
static VOID AwaitSavers(const F2_VCB *v)
{
    ULONG64 counter;
    const ULONGLONG most = min(v->SaveTime, SAVE_MOST), quiet = min(v->SaveTime / 16, SAVE_QUIET);
    const ULONGLONG start = KeQueryInterruptTimePrecise(&counter);
    ULONGLONG now = start, last = start;
    for (LONG joined = ReadAcquire(&v->SavesJoined); joined < v->SavesExpected && now - start < most && now - last < quiet;) {
        for (ULONG i = 0; i < 32; ++i) YieldProcessor();
        now = KeQueryInterruptTimePrecise(&counter);
        LONG count = ReadAcquire(&v->SavesJoined);
        if (count != joined || ReadAcquire(&v->SavesInside)) last = now;
        joined = count;
    }
}

NTSTATUS F2Save(F2_VCB *v)
{
    LIST_ENTRY others;
    ULONG64 counter;
    NTSTATUS status = STATUS_SUCCESS;
    AwaitSavers(v);
    F2AcquireGate(v);
    if (v->Unsaved) F2AwaitChanges(v);
    if (v->Unsaved) {
        const ULONGLONG start = KeQueryInterruptTimePrecise(&counter);
        status = v->Dismounted || v->Removing ? STATUS_VOLUME_DISMOUNTED :
            v->Unsaved == F2NeedFlush ? StorePlaces(v) : F2Commit(v);
        /* After a failed write, the changes are gone. */
        if (NT_SUCCESS(status) && v->Unsaved) status = STATUS_IO_DEVICE_ERROR;
        v->SaveTime = KeQueryInterruptTimePrecise(&counter) - start;
    }
    /* Whoever waits for Gate may want to save something, too, and perhaps make
     * many more requests. If they did not come this time, do not hope for them
     * right again. */
    LONG joined = v->SavesJoined, waiting = (LONG)ExGetExclusiveWaiterCount(&v->Gate);
    v->SavesExpected = waiting && joined >= v->SavesExpected ? 2 * joined + waiting : joined;
    v->SavesJoined = 0;
    InitializeListHead(&others);
    while (!IsListEmpty(&v->Savers)) InsertTailList(&others, RemoveHeadList(&v->Savers));
    v->SaveBegun = FALSE;
    v->Unsaved = F2NeedNothing;
    ExReleaseResourceLite(&v->Gate);
    while (!IsListEmpty(&others)) {
        PIRP irp = CONTAINING_RECORD(RemoveHeadList(&others), IRP, Tail.Overlay.ListEntry);
        F2_SAVE *wait = irp->Tail.Overlay.DriverContext[0];
        if (!wait) {
            F2EndSave(irp, status);
            continue;
        }
        wait->Status = status;
        KeSetEvent(&wait->Done, IO_DISK_INCREMENT, FALSE);
    }
    return status;
}

static NTSTATUS Finish(F2_VCB *v, const FILE_OBJECT *file, NTSTATUS status)
{
    return NT_SUCCESS(status) && (v->Stopping || (file && FlagOn(file->Flags, FO_WRITE_THROUGH))) ?
        F2Commit(v) : status;
}

static VOID SetPromise(F2_VCB *v, F2_FCB *f, ULONGLONG blocks)
{
    v->Promised += blocks - f->Promised;
    f->Promised = blocks;
    if (v->Writer) f2_promise(v->Writer, v->Promised);
}

/* No file object is left, and so no mapping. */
VOID F2ForgetPages(F2_VCB *v, F2_FCB *f)
{
    SetPromise(v, f, 0);
    f->PagesLead = FALSE;
}

/* When a page is written, nobody can refuse it any more. Make sure before
 * that this file gets its blocks, whatever other files take meanwhile. */
static NTSTATUS Reserve(F2_VCB *v, F2_FCB *f, uint64_t blocks)
{
    if (blocks > f->Promised && f2_free_blocks(v->Writer) < blocks - f->Promised) {
        /* Something deleted may only come back with the next checkpoint. */
        NTSTATUS status = F2Commit(v);
        if (!NT_SUCCESS(status)) return status;
        if (!v->Writer) return STATUS_MEDIA_WRITE_PROTECTED;
        if (f2_free_blocks(v->Writer) < blocks - f->Promised) return STATUS_DISK_FULL;
    }
    SetPromise(v, f, blocks);
    return STATUS_SUCCESS;
}

/* A writable mapping needs a file that the engine can change, and blocks for
 * all its holes. */
static NTSTATUS PrepareMapping(F2_VCB *v, F2_FCB *f, uint64_t size)
{
    uint64_t blocks;
    if (!v->Writer || f->Gone || f->CacheDisabled) return STATUS_MEDIA_WRITE_PROTECTED;
    int code = f2_missing_blocks(v->Writer, f->Node.ino, size, &blocks);
    if (code != F2_OK) return F2Status(v, code);
    NTSTATUS status = Reserve(v, f, blocks);
    if (NT_SUCCESS(status)) f->PagesLead = TRUE;
    return status;
}

/* Windows leaves the lock of the stream to a file system that wants to see
 * these requests, on every volume. It has entered a critical region already.
 * A writable mapping can start here. */
static NTSTATUS AcquireSection(PFS_FILTER_CALLBACK_DATA data, PVOID *context)
{
    UNREFERENCED_PARAMETER(context);
    F2_VCB *v = data->DeviceObject->DeviceExtension;
    F2_FCB *f = data->FileObject->FsContext;
    ExAcquireResourceExclusiveLite(f->Header.Resource, TRUE);
    if (v->Writable && data->Parameters.AcquireForSectionSynchronization.SyncType == SyncTypeCreateSection &&
        FlagOn(data->Parameters.AcquireForSectionSynchronization.PageProtection,
               PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) {
        Resume(v);
        NTSTATUS status = v->Dismounted || v->DismountPending || v->Removing ? STATUS_VOLUME_DISMOUNTED :
            f->Node.kind != F2_FILE ? STATUS_INVALID_FILE_FOR_SECTION : PrepareMapping(v, f, f->Node.size);
        ExReleaseResourceLite(&v->Gate);
        if (!NT_SUCCESS(status)) {
            ExReleaseResourceLite(f->Header.Resource);
            return status;
        }
    }
    return STATUS_FSFILTER_OP_COMPLETED_SUCCESSFULLY;
}

static NTSTATUS ReleaseSection(PFS_FILTER_CALLBACK_DATA data, PVOID *context)
{
    UNREFERENCED_PARAMETER(context);
    F2_FCB *f = data->FileObject->FsContext;
    ExReleaseResourceLite(f->Header.Resource);
    return STATUS_FSFILTER_OP_COMPLETED_SUCCESSFULLY;
}

/* Windows calls this before it sleeps, and waits. */
static CALLBACK_FUNCTION PowerChanged;
_Use_decl_annotations_
static VOID PowerChanged(PVOID context, PVOID what, PVOID awake)
{
    UNREFERENCED_PARAMETER(context);
    if (what != (PVOID)PO_CB_SYSTEM_STATE_LOCK) return;
    if (awake) {
        EndSleep();
        return;
    }
    WriteRelease(&WakeSteps, 0);
    KeClearEvent(&Awake);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        FsRtlEnterFileSystem();
        F2CommitAll(TRUE);
        FsRtlExitFileSystem();
    }
    InterlockedIncrement(&F2Sleeps);
}

static BOOLEAN WatchPower(VOID)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Callback\\PowerState");
    OBJECT_ATTRIBUTES attributes;
    PCALLBACK_OBJECT callback;
    KeInitializeEvent(&Awake, NotificationEvent, TRUE);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&callback, &attributes, FALSE, TRUE))) return FALSE;
    BOOLEAN watching = ExRegisterCallback(callback, PowerChanged, NULL) != NULL;
    ObDereferenceObject(callback);
    return watching;
}

/* If anything here fails, all volumes stay read-only until Windows restarts. */
VOID F2StartWrites(PDRIVER_OBJECT driver, PUNICODE_STRING servicePath)
{
    ULONGLONG since = KeQueryInterruptTime();
    InitializeListHead(&Mounts);
    do ServiceKey.Buffer = ExAllocatePool2(POOL_FLAG_PAGED, servicePath->Length + sizeof(WCHAR), F2_TAG);
    while (!ServiceKey.Buffer && F2AwaitMemory(since, F2_PATIENCE));
    if (!ServiceKey.Buffer) return;
    ServiceKey.MaximumLength = (USHORT)(servicePath->Length + sizeof(WCHAR));
    RtlCopyUnicodeString(&ServiceKey, servicePath);
    FS_FILTER_CALLBACKS callbacks = {.SizeOfFsFilterCallbacks = sizeof(callbacks),
                                     .PreAcquireForSectionSynchronization = AcquireSection,
                                     .PreReleaseForSectionSynchronization = ReleaseSection};
    Ready = NT_SUCCESS(ExInitializeResourceLite(&MountLock)) &&
        NT_SUCCESS(FsRtlRegisterFileSystemFilterCallbacks(driver, &callbacks)) && WatchPower();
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
        (!(node->mode & 0222) || node->unsupported || node->verity);
}

/* Write and truncate requests keep new sections out until they are done.
 * Resource comes before Gate, so let go of Gate first. The file object of
 * the request keeps the stream alive. */
static NTSTATUS LockStream(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp)
{
    ExReleaseResourceLite(&v->Gate);
    ExAcquireResourceExclusiveLite(&c->Fcb->Resource, TRUE);
    Resume(v);
    NTSTATUS status = F2CheckRequest(v, c, irp, sp, STATUS_SUCCESS);
    if (NT_SUCCESS(status) && c->Fcb->Gone) status = STATUS_FILE_DELETED;
    if (!NT_SUCCESS(status)) ExReleaseResourceLite(&c->Fcb->Resource);
    return status;
}

/* Drop the pages from the first changed byte on, or all after it without a
 * length. While a program has mapped the file, they have to stay. */
static NTSTATUS DropPages(F2_FCB *f, uint64_t offset, ULONG length, BOOLEAN wait)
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
    for (ULONG i = 0; i < (wait ? 20u : 1u); ++i) {
        if (MmCanFileBeTruncated(&f->Sections, NULL) &&
            CcPurgeCacheSection(&f->Sections, &start, (ULONG)bytes, FALSE)) return STATUS_SUCCESS;
        if (!wait) break;
        LARGE_INTEGER delay;
        delay.QuadPart = -50000; /* 5 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    return STATUS_USER_MAPPED_FILE;
}

/* Called with the stream locked, before the change. Mm can close another
 * file object of this driver, which needs Gate. The locked stream stays as
 * it is meanwhile, and nobody can read the pages in again. */
static NTSTATUS PrepareStream(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, uint64_t offset, ULONG length,
                              BOOLEAN wait)
{
    F2_FCB *f = c->Fcb;
    if (!f->Sections.ImageSectionObject && !f->Sections.DataSectionObject) return STATUS_SUCCESS;
    NTSTATUS status = STATUS_SUCCESS;
    ExReleaseResourceLite(&v->Gate);
    __try {
        status = DropPages(f, offset, length, wait);
    } __finally {
        Resume(v);
    }
    return F2CheckRequest(v, c, irp, sp, status);
}

/* Called with the stream locked, after its size changed. A section that
 * nobody reads through Cc grows when somebody asks for a larger one. Windows
 * may be creating it right now and would wait for itself here. */
static NTSTATUS ResizeCache(F2_VCB *v, F2_FCB *f, PFILE_OBJECT file, BOOLEAN grown)
{
    if (!f->Sections.SharedCacheMap && (grown || !f->Sections.DataSectionObject)) return STATUS_SUCCESS;
    CC_FILE_SIZES sizes = {f->Header.AllocationSize, f->Header.FileSize, f->Header.ValidDataLength};
    NTSTATUS status;
    ExReleaseResourceLite(&v->Gate);
    /* It has a result, but raises an exception when a section cannot grow. */
    __try {
        status = CcSetFileSizesEx(file, &sizes);
    } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        status = GetExceptionCode();
    }
    Resume(v);
    return status;
}

/* Every request that writes contents ends here. TRUE in *placed if a flush is
 * enough to save them. */
static NTSTATUS WriteBytes(F2_VCB *v, F2_FCB *f, uint64_t offset, const UCHAR *data, ULONG length, BOOLEAN saving,
                           PULONG done, PBOOLEAN placed)
{
    ULONG tries = 0;
    uint32_t part;
    int code = F2_UNSUPPORTED;
    F2_TIME now = Now();
    *placed = FALSE;
    if (saving || length <= f->InPlace) code = f2_replace(v->Writer, f->Node.ino, offset, data, length, &now);
    if (code != F2_UNSUPPORTED) {
        NTSTATUS placing = End(v, code);
        if (NT_SUCCESS(placing)) {
            *placed = TRUE;
            *done = length;
            if (!saving) f->InPlace -= length;
        }
        if (v->Writer) Refresh(v, f);
        return placing;
    }
    do {
        code = f2_write(v->Writer, f->Node.ino, offset + *done, data + *done, length - *done, &now, &part);
        *done += part;
    } while (Reclaim(v, code, &tries));
    NTSTATUS status = End(v, code);
    if (NT_SUCCESS(status) && f2_is_spent(v->Writer)) status = F2Commit(v);
    if (v->Writer) Refresh(v, f);
    return status;
}

static NTSTATUS SetSize(F2_VCB *v, F2_FCB *f, PFILE_OBJECT file, uint64_t size)
{
    uint64_t before = f->Node.size;
    F2_TIME now = Now();
    ULONG tries = 0;
    int code;
    do code = f2_resize(v->Writer, f->Node.ino, size, &now);
    while (Reclaim(v, code, &tries));
    NTSTATUS status = End(v, code);
    if (v->Writer) Refresh(v, f);
    if (f->Node.size == before) return status;
    NTSTATUS mapped = ResizeCache(v, f, file, f->Node.size > before);
    if (NT_SUCCESS(mapped)) return status;
    /* Windows needs memory for every page of a mapped file, even in a hole.
     * Without it, the file keeps its size. */
    if (NT_SUCCESS(status) && size > before && NT_SUCCESS(Begin(v))) {
        status = End(v, f2_resize(v->Writer, f->Node.ino, before, &now));
        if (v->Writer) Refresh(v, f);
        if (NT_SUCCESS(status) && f->Node.size == before) return mapped;
    }
    f->CacheDisabled = TRUE;
    return status;
}

/* Windows wants to write pages, on its own or for one of the calls in this
 * file. Whoever asks may hold the lock of the stream or not, so take none.
 * Without a writable mapping, the pages hold nothing new. Windows only tries
 * because it has cleared the rest of the last page of a file that shrank. */
static NTSTATUS WritePaging(F2_VCB *v, F2_FCB *f, uint64_t offset, const UCHAR *data, ULONG length,
                            PULONG_PTR written)
{
    *written = length;
    if (!f->PagesLead || f->Gone || (v->Writer && offset >= f->Node.size)) return STATUS_SUCCESS;
    NTSTATUS status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    /* The holes were promised to this file. */
    uint64_t before = f2_used_blocks(v->Writer);
    f2_promise(v->Writer, 0);
    ULONG done = 0;
    BOOLEAN placed;
    status = WriteBytes(v, f, offset, data, (ULONG)min(length, f->Node.size - offset), FALSE, &done, &placed);
    if (!v->Writer) return NT_SUCCESS(status) ? STATUS_IO_DEVICE_ERROR : status;
    uint64_t after = f2_used_blocks(v->Writer);
    SetPromise(v, f, f->Promised - min(f->Promised, after > before ? after - before : 0));
    return Finish(v, NULL, status);
}

/* A program has mapped this file. Put the new contents into the same pages
 * and send them to the engine at once, which can still refuse them. Called
 * with the stream locked. */
static NTSTATUS WriteMapped(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, uint64_t offset,
                            const UCHAR *data, ULONG length, PULONG done)
{
    PFILE_OBJECT file = sp->FileObject;
    F2_FCB *f = c->Fcb;
    ExReleaseResourceLite(&v->Gate);
    BOOLEAN running = f->Sections.ImageSectionObject && !MmFlushImageSection(&f->Sections, MmFlushForWrite);
    Resume(v);
    NTSTATUS status = F2CheckRequest(v, c, irp, sp, running || f->CacheDisabled ? STATUS_USER_MAPPED_FILE : STATUS_SUCCESS);
    if (NT_SUCCESS(status)) status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    /* Enough for this request, or less if the whole file needs less. */
    ULONGLONG promised = f->Promised;
    uint64_t missing, pages = length / v->Fs.block_size + 2;
    int code = f2_missing_blocks(v->Writer, f->Node.ino, max(f->Node.size, offset + length), &missing);
    if (code == F2_OK) status = Reserve(v, f, min(missing, promised + pages + pages / 512 + 4));
    else if (code != F2_UNSUPPORTED) status = F2Status(v, code); /* The engine says why, except for this. */
    if (NT_SUCCESS(status) && offset + length > f->Node.size) status = SetSize(v, f, file, offset + length);
    /* When the write of another file fails, all sizes go back to those of the
     * last checkpoint. That can already have happened, as SetSize lets go of
     * Gate, or while the pages are filled below. The cache has to be large
     * enough in any case. Windows crashes when somebody writes behind it. */
    CC_FILE_SIZES sizes = F2CacheSizes(f);
    if (NT_SUCCESS(status) && offset + length > (uint64_t)sizes.FileSize.QuadPart) status = STATUS_IO_DEVICE_ERROR;
    if (!NT_SUCCESS(status)) {
        SetPromise(v, f, min(f->Promised, promised));
        return status;
    }
    f->PagesLead = TRUE;
    ExReleaseResourceLite(&v->Gate);
    __try {
        __try {
            F2StartCache(f, file, &sizes);
            while (NT_SUCCESS(status) && *done < length) {
                LARGE_INTEGER at;
                IO_STATUS_BLOCK result = {0};
                at.QuadPart = (LONGLONG)(offset + *done);
                ULONG part = min(length - *done, MAPPED_STEP - (at.LowPart & (MAPPED_STEP - 1)));
                (void)CcCopyWrite(file, &at, part, TRUE, (PVOID)(data + *done));
                CcFlushCache(&f->Sections, &at, part, &result);
                status = result.Status;
                if (NT_SUCCESS(status)) *done += part;
            }
        } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                    EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            status = GetExceptionCode();
        }
    } __finally {
        Resume(v);
        /* Keep only what a writable mapping still needs. */
        if (!promised || !v->Writer ||
            f2_missing_blocks(v->Writer, f->Node.ino, f->Node.size, &missing) != F2_OK) missing = promised;
        SetPromise(v, f, min(f->Promised, missing));
    }
    return F2CheckRequest(v, c, irp, sp, status);
}

/* Windows promises that a flush saves everything before it, so other changes to
 * the volume count, too. */
NTSTATUS F2FlushFile(F2_VCB *v, F2_CCB *c, F2_NEED *save)
{
    *save = f2_needs_commit(v->Writer) ? F2NeedCheckpoint : F2NeedFlush;
    c->Fcb->InPlace = IN_PLACE_BYTES;
    return STATUS_SUCCESS;
}

NTSTATUS F2WriteFile(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, PVOID data, ULONG length,
                     PULONG_PTR written, F2_NEED *save)
{
    PFILE_OBJECT file = sp->FileObject;
    F2_FCB *f = c->Fcb;
    if (!v->Writable) return STATUS_MEDIA_WRITE_PROTECTED;
    if (FlagOn(irp->Flags, IRP_PAGING_IO))
        return WritePaging(v, f, (uint64_t)sp->Parameters.Write.ByteOffset.QuadPart, data, length, written);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_REQUEST;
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
        uint64_t before = f->Node.size;
        ULONG done = 0;
        LONG reads = f->PageReads;
        BOOLEAN saving = BooleanFlagOn(file->Flags, FO_WRITE_THROUGH), placed = FALSE;
        if (saving) f->InPlace = IN_PLACE_BYTES; /* For WriteMapped. */
        status = f->PagesLead ? STATUS_USER_MAPPED_FILE :
            PrepareStream(v, c, irp, sp, (uint64_t)at.QuadPart, length, FALSE);
        if (status == STATUS_USER_MAPPED_FILE) {
            status = WriteMapped(v, c, irp, sp, (uint64_t)at.QuadPart, data, length, &done);
        } else {
            if (NT_SUCCESS(status)) status = Begin(v);
            if (!NT_SUCCESS(status)) __leave;
            status = WriteBytes(v, f, (uint64_t)at.QuadPart, data, length, saving, &done, &placed);
            if (f->Node.size != before && !NT_SUCCESS(ResizeCache(v, f, file, f->Node.size > before)))
                f->CacheDisabled = TRUE;
            /* Buffered readers hold the lock of the stream. Windows and virus
             * scanners do not when they read pages in through a section of
             * their own, so old contents may have come back. In that case
             * drop them once more, now that the file has changed. */
            ULONG same = 0;
            if (done && f->PageReads != reads &&
                PrepareStream(v, c, irp, sp, (uint64_t)at.QuadPart, done, TRUE) == STATUS_USER_MAPPED_FILE &&
                NT_SUCCESS(status)) status = WriteMapped(v, c, irp, sp, (uint64_t)at.QuadPart, data, done, &same);
        }
        if (done) Report(v, &c->Name, FILE_NOTIFY_CHANGE_LAST_WRITE |
                         (f->Node.size != before ? FILE_NOTIFY_CHANGE_SIZE : 0), FILE_ACTION_MODIFIED);
        if (v->Stopping) status = Finish(v, file, status);
        else if (saving) *save = placed || (v->Writer && !f2_needs_commit(v->Writer)) ? F2NeedFlush : F2NeedCheckpoint;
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
    /* Only while Windows creates a mapping that is larger than the file. */
    BOOLEAN mapping = ExIsResourceAcquiredExclusiveLite(&f->Resource);
    NTSTATUS status = LockStream(v, c, irp, sp);
    if (!NT_SUCCESS(status)) return status;
    __try {
        uint64_t before = f->Node.size;
        LONG reads = f->PageReads;
        if ((uint64_t)size == before || (shrinkOnly && (uint64_t)size > before)) __leave;
        /* The rest of the last page is zero, in memory as well, so a file can
         * grow with its pages. Before it shrinks, save what stays. */
        if ((uint64_t)size < before) {
            if (f->PagesLead && size % PAGE_SIZE)
                status = F2CheckRequest(v, c, irp, sp, F2WritePages(v, f, size & ~(LONGLONG)(PAGE_SIZE - 1), PAGE_SIZE));
            if (NT_SUCCESS(status)) status = PrepareStream(v, c, irp, sp, (uint64_t)size, 0, TRUE);
        } else if (mapping && f->PagesLead) {
            status = PrepareMapping(v, f, (uint64_t)size);
        }
        if (NT_SUCCESS(status)) status = Begin(v);
        if (!NT_SUCCESS(status)) __leave;
        status = SetSize(v, f, sp->FileObject, (uint64_t)size);
        /* As in F2WriteFile. If somebody uses these pages, save the others
         * and read the volume from now on. */
        if (f->Node.size < before && f->PageReads != reads &&
            PrepareStream(v, c, irp, sp, (uint64_t)size, 0, TRUE) == STATUS_USER_MAPPED_FILE) {
            if (f->PagesLead) (void)F2WritePages(v, f, 0, 0);
            f->CacheDisabled = TRUE;
        }
        uint64_t missing;
        if (f->Promised && v->Writer && f2_missing_blocks(v->Writer, f->Node.ino, f->Node.size, &missing) == F2_OK &&
            missing < f->Promised) SetPromise(v, f, missing);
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
    if (f->PagesLead) {
        /* Earlier changes must not set another time later. */
        (void)F2WritePages(v, f, 0, 0);
        NTSTATUS checked = F2CheckRequest(v, c, irp, sp, STATUS_SUCCESS);
        if (!NT_SUCCESS(checked)) return checked;
        if (f->Gone) return STATUS_FILE_DELETED;
    }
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
        Resume(v);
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
    if (code == F2_OK) F2NameRemoved(v, f->DeleteParent, f->DeleteName, f->DeleteBytes);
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
NTSTATUS F2CreateFile(F2_VCB *v, PIO_STACK_LOCATION sp, F2_CCB *c, BOOLEAN directory, const F2_NEW_EA *ea,
                      F2_NODE *node)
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
    do code = f2_create(v->Writer, c->ParentIno, raw, bytes, &owner, ea->Entries, ea->Bytes, &now, &ino);
    while (Reclaim(v, code, &tries));
    if (code == F2_OK) F2NameAdded(v, c->ParentIno, raw, bytes, ino);
    status = End(v, code);
    if (!v->Writer) return NT_SUCCESS(status) ? STATUS_IO_DEVICE_ERROR : status;
    Refresh(v, F2FindStream(v, c->ParentIno));
    /* It may work without them. See F2NewEa. */
    if (status == STATUS_NOT_SUPPORTED && ea->Bytes) return STATUS_EAS_NOT_SUPPORTED;
    if (!NT_SUCCESS(status)) return status;
    Report(v, &c->Name, directory ? FILE_NOTIFY_CHANGE_DIR_NAME : FILE_NOTIFY_CHANGE_FILE_NAME, FILE_ACTION_ADDED);
    status = Finish(v, sp->FileObject, STATUS_SUCCESS);
    if (!NT_SUCCESS(status)) return status;
    /* A commit moves the inode, and there is no stream yet that would follow. */
    code = f2_inode(&v->Fs, ino, node);
    return code == F2_OK ? STATUS_SUCCESS : F2Status(v, code);
}

/* CREATE has set up the file object already. */
NTSTATUS F2Overwrite(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, F2_CCB *c, const F2_NEW_EA *ea)
{
    NTSTATUS status = Resize(v, c, irp, sp, 0, FALSE);
    if (NT_SUCCESS(status) && ea->Entries) status = F2StoreEa(v, c, sp->FileObject, ea->Entries, ea->Bytes);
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
        if (code == F2_OK) F2NameAdded(v, to.Parent, to.Raw, to.Bytes, f->Node.ino);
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

static BOOLEAN IsSameName(const F2_CCB *a, const F2_CCB *b)
{
    return a->Fcb == b->Fcb && RtlEqualUnicodeString(&a->Name, &b->Name, FALSE);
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
    /* A handle that knew a wrong name would later change another file. */
    for (PLIST_ENTRY link = v->Handles.Flink; NT_SUCCESS(status) && link != &v->Handles; link = link->Flink) {
        F2_CCB *other = CONTAINING_RECORD(link, F2_CCB, Link);
        if (IsSameName(other, c) && !F2ReserveName(other, &path)) status = STATUS_INSUFFICIENT_RESOURCES;
    }
    if (NT_SUCCESS(status)) status = Begin(v);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(found.Buffer, F2_TAG);
        return status;
    }
    F2_TIME now = Now();
    int code = F2_OK;
    BOOLEAN replaces = exists; /* The new name takes over the entry of the other file. */
    if (exists && !RtlEqualUnicodeString(&found, &to.Name, FALSE)) {
        /* The other spelling would stay as a second file. */
        UCHAR raw[F2_NAME_MAX];
        ULONG bytes = F2EncodeName(&found, raw);
        code = bytes ? f2_remove(v->Writer, parent, raw, bytes, &now) : F2_UNSUPPORTED;
        if (code == F2_OK) F2NameRemoved(v, parent, raw, bytes);
        replaces = FALSE;
    }
    ULONG tries = 0;
    if (code == F2_OK) do {
        code = twin ? f2_remove(v->Writer, c->ParentIno, oldRaw, oldBytes, &now) :
            f2_rename(v->Writer, c->ParentIno, oldRaw, oldBytes, parent, to.Raw, to.Bytes, exists, &now);
    } while (Reclaim(v, code, &tries));
    if (code == F2_OK) {
        F2NameRemoved(v, c->ParentIno, oldRaw, oldBytes);
        if (replaces) F2NameRemoved(v, parent, to.Raw, to.Bytes);
        if (!twin) F2NameAdded(v, parent, to.Raw, to.Bytes, f->Node.ino);
    }
    status = End(v, code);
    if (v->Writer) {
        replaced = exists ? F2FindStream(v, there.ino) : NULL;
        if (replaced) {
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
        for (PLIST_ENTRY link = v->Handles.Flink; link != &v->Handles; link = link->Flink) {
            F2_CCB *other = CONTAINING_RECORD(link, F2_CCB, Link);
            if (other != c && IsSameName(other, c)) F2SetName(other, &path, parent);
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

/* All attributes of the file at once, as the parser returns them. */
NTSTATUS F2StoreEa(F2_VCB *v, F2_CCB *c, const FILE_OBJECT *file, const UCHAR *entries, ULONG bytes)
{
    NTSTATUS status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    F2_TIME now = Now();
    ULONG tries = 0;
    int code;
    do code = f2_set_xattrs(v->Writer, c->Fcb->Node.ino, entries, bytes, &now);
    while (Reclaim(v, code, &tries));
    status = End(v, code);
    if (v->Writer) Refresh(v, c->Fcb);
    if (NT_SUCCESS(status)) Report(v, &c->Name, FILE_NOTIFY_CHANGE_EA, FILE_ACTION_MODIFIED);
    return Finish(v, file, status);
}

/* The name of the volume. It does not wait for a commit. */
NTSTATUS F2SetLabel(F2_VCB *v, PIO_STACK_LOCATION sp, const FILE_FS_LABEL_INFORMATION *info)
{
    ULONG size = sp->Parameters.SetVolume.Length, head = FIELD_OFFSET(FILE_FS_LABEL_INFORMATION, VolumeLabel);
    if (!v->Writable) return STATUS_MEDIA_WRITE_PROTECTED;
    if (!info || size < head || info->VolumeLabelLength > size - head ||
        info->VolumeLabelLength % sizeof(WCHAR)) return STATUS_INVALID_PARAMETER;
    if (info->VolumeLabelLength > MAXIMUM_VOLUME_LABEL_LENGTH) return STATUS_INVALID_VOLUME_LABEL;
    NTSTATUS status = Begin(v);
    if (!NT_SUCCESS(status)) return status;
    status = End(v, f2_set_label(v->Writer, (const uint16_t *)info->VolumeLabel, info->VolumeLabelLength / sizeof(WCHAR)));
    if (status == STATUS_NOT_SUPPORTED) return STATUS_INVALID_VOLUME_LABEL;
    if (NT_SUCCESS(status)) {
        KIRQL saved;
        IoAcquireVpbSpinLock(&saved);
        F2CopyLabel(v, v->Vpb);
        IoReleaseVpbSpinLock(saved);
    }
    return status;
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
