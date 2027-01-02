/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"
#include "f2zstd.h"
#include <bcrypt.h>

/* MountVolume supplies the storage stack below the file system. Never issue
 * reads through the file system's own device or via a user-provided path. */
static NTSTATUS ReadStatus(const F2_BLOCK_IO *io, int code)
{
    switch (code) {
    case F2_OK: return STATUS_SUCCESS;
    case F2_END: return STATUS_NO_MORE_FILES;
    case F2_NOT_F2FS: return STATUS_UNRECOGNIZED_VOLUME;
    case F2_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    case F2_CANCELLED: return STATUS_CANCELLED;
    case F2_NO_MEMORY: return STATUS_INSUFFICIENT_RESOURCES;
    case F2_INTEGRITY: return STATUS_CRC_ERROR;
    case F2_HASH_ERROR: return STATUS_UNSUCCESSFUL;
    case F2_FULL: return STATUS_DISK_FULL;
    case F2_IO: return NT_SUCCESS(io->Status) ? STATUS_IO_DEVICE_ERROR : io->Status;
    default: return STATUS_FILE_CORRUPT_ERROR;
    }
}

NTSTATUS F2Status(F2_VCB *v, int code)
{
    return ReadStatus(&v->Io, code);
}

BOOLEAN F2AwaitMemory(ULONGLONG since, ULONGLONG limit)
{
    LARGE_INTEGER delay;
    if (KeQueryInterruptTime() - since >= limit) return FALSE;
    delay.QuadPart = -100000; /* 10 ms */
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
    return TRUE;
}

static IO_COMPLETION_ROUTINE BlockComplete;
_Use_decl_annotations_
static NTSTATUS BlockComplete(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(irp);
    NT_ASSERT(context != NULL);
    if (context) KeSetEvent((PKEVENT)context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Questions about the disk also work while it waits for verification. That can
 * happen in a thread of Windows that reads ahead or writes pages, where nothing
 * may depend on an APC. An IRP of the I/O manager would end with one, long
 * after its event and status block are gone. */
static NTSTATUS ControlDevice(PDEVICE_OBJECT target, ULONG code, PVOID in, ULONG inBytes, PVOID out, ULONG outBytes,
                              UCHAR flags, PULONG_PTR written)
{
    NTSTATUS status;
    ULONGLONG since = KeQueryInterruptTime();
    if (written) *written = 0;
    do {
        PIRP request = IoAllocateIrp(target->StackSize, FALSE);
        PVOID data = ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)inBytes + outBytes + 1, F2_TAG);
        status = STATUS_INSUFFICIENT_RESOURCES;
        if (request && data) {
            KEVENT event;
            PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(request);
            if (inBytes) RtlCopyMemory(data, in, inBytes);
            request->AssociatedIrp.SystemBuffer = data;
            request->RequestorMode = KernelMode;
            request->Tail.Overlay.Thread = PsGetCurrentThread();
            next->MajorFunction = IRP_MJ_DEVICE_CONTROL;
            next->Flags = flags;
            next->Parameters.DeviceIoControl.IoControlCode = code; /* METHOD_BUFFERED, all of them. */
            next->Parameters.DeviceIoControl.InputBufferLength = inBytes;
            next->Parameters.DeviceIoControl.OutputBufferLength = outBytes;
            KeInitializeEvent(&event, NotificationEvent, FALSE);
            IoSetCompletionRoutine(request, BlockComplete, &event, TRUE, TRUE, TRUE);
            (void)IoCallDriver(target, request);
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = request->IoStatus.Status;
            ULONG_PTR bytes = min(request->IoStatus.Information, outBytes);
            if (NT_SUCCESS(status) && bytes) RtlCopyMemory(out, data, bytes);
            if (NT_SUCCESS(status) && written) *written = bytes;
        }
        if (data) ExFreePoolWithTag(data, F2_TAG);
        if (request) IoFreeIrp(request);
    } while (status == STATUS_INSUFFICIENT_RESOURCES && F2AwaitMemory(since, F2_PATIENCE));
    return status;
}

static NTSTATUS LengthOfDevice(PDEVICE_OBJECT target, PULONGLONG capacity)
{
    GET_LENGTH_INFORMATION data = { 0 };
    ULONG_PTR written;
    NTSTATUS status = ControlDevice(target, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &data, sizeof(data),
                                    SL_OVERRIDE_VERIFY_VOLUME, &written);
    if (!NT_SUCCESS(status)) return status;
    if (written < sizeof(data) || data.Length.QuadPart < 2 * F2_BLOCK)
        return STATUS_UNRECOGNIZED_VOLUME;
    *capacity = (ULONGLONG)data.Length.QuadPart;
    return STATUS_SUCCESS;
}

/* To notice another disk. Zero if this one does not say. */
static NTSTATUS SectorOfDevice(PDEVICE_OBJECT target, PULONG bytes)
{
    DISK_GEOMETRY data = { 0 };
    NTSTATUS status = ControlDevice(target, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &data, sizeof(data),
                                    SL_OVERRIDE_VERIFY_VOLUME, NULL);
    *bytes = data.BytesPerSector;
    return status == STATUS_INVALID_DEVICE_REQUEST || status == STATUS_NOT_SUPPORTED ||
        status == STATUS_NOT_IMPLEMENTED ? STATUS_SUCCESS : status;
}

typedef struct {
    KEVENT Event;
    PIRP Request;
    PMDL Mdl;
    ULONG Bytes;
} F2_TRANSFER;

/* Target and Capacity are constant for the life of the mount. */
static NTSTATUS CheckRange(const F2_VCB *v, uint64_t block, uint32_t count)
{
    const ULONGLONG units = v->Capacity / F2_BLOCK;
    return !count || count > F2_MAX_READ_BLOCKS || block >= units || count > units - block ?
        STATUS_DISK_CORRUPT_ERROR : STATUS_SUCCESS;
}

/* The buffer is nonpaged, or the MDL has its pages. A driver without direct I/O
 * gets no MDL. A flush has no blocks. */
static VOID FillRequest(const F2_VCB *v, PIRP request, PMDL mdl, PUCHAR buffer, UCHAR major, BOOLEAN verifying,
                        uint64_t block, uint32_t count, PKEVENT event)
{
    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(request);
    request->RequestorMode = KernelMode;
    request->Tail.Overlay.Thread = PsGetCurrentThread();
    next->MajorFunction = major;
    if (count) {
        if (mdl) {
            request->MdlAddress = mdl;
        } else if (FlagOn(v->Target->Flags, DO_BUFFERED_IO)) {
            request->AssociatedIrp.SystemBuffer = buffer;
            request->Flags |= IRP_BUFFERED_IO;
        }
        request->UserBuffer = buffer;
        request->Flags |= (major == IRP_MJ_READ ? IRP_READ_OPERATION : IRP_WRITE_OPERATION) | IRP_NOCACHE;
        C_ASSERT(FIELD_OFFSET(IO_STACK_LOCATION, Parameters.Read.Length) ==
                 FIELD_OFFSET(IO_STACK_LOCATION, Parameters.Write.Length));
        C_ASSERT(FIELD_OFFSET(IO_STACK_LOCATION, Parameters.Read.ByteOffset) ==
                 FIELD_OFFSET(IO_STACK_LOCATION, Parameters.Write.ByteOffset));
        next->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)block * F2_BLOCK;
        next->Parameters.Read.Length = count * F2_BLOCK;
        if (verifying) next->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
    }
    KeInitializeEvent(event, NotificationEvent, FALSE);
    IoSetCompletionRoutine(request, BlockComplete, event, TRUE, TRUE, TRUE);
}

/* The buffer is nonpaged, or belongs to the output that this MDL describes. */
static NTSTATUS AllocateTransfer(const F2_VCB *v, PUCHAR buffer, ULONG bytes, PMDL output, F2_TRANSFER *t)
{
    t->Bytes = bytes;
    t->Mdl = NULL;
    t->Request = IoAllocateIrp(v->Target->StackSize, FALSE);
    if (!t->Request) return STATUS_INSUFFICIENT_RESOURCES;
    if (FlagOn(v->Target->Flags, DO_DIRECT_IO)) {
        t->Mdl = IoAllocateMdl(buffer, t->Bytes, FALSE, FALSE, NULL);
        if (!t->Mdl) {
            IoFreeIrp(t->Request);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        if (output) IoBuildPartialMdl(output, t->Mdl, buffer, t->Bytes);
        else MmBuildMdlForNonPagedPool(t->Mdl);
    }
    return STATUS_SUCCESS;
}

/* For readers without Gate. Each outstanding IRP owns a different slice of
 * the reader's buffer, or pages of the output. Somebody with Gate can mark the
 * disk for verification meanwhile, which must not fail these requests. Whoever
 * gets their data calls F2CheckRequest first. */
static NTSTATUS PrepareTransfer(const F2_VCB *v, F2_BLOCK_IO *io, uint64_t block, uint32_t count, ULONG skip,
                                PMDL output, F2_TRANSFER *t)
{
    NTSTATUS status = CheckRange(v, block, count);
    if (!NT_SUCCESS(status)) return status;
    if (!output && (skip >= io->BounceBlocks || count > io->BounceBlocks - skip))
        return STATUS_DEVICE_NOT_READY;
    PUCHAR buffer = (output ? (PUCHAR)MmGetMdlVirtualAddress(output) : (PUCHAR)io->Bounce) + (SIZE_T)skip * F2_BLOCK;
    status = AllocateTransfer(v, buffer, count * F2_BLOCK, output, t);
    if (NT_SUCCESS(status)) FillRequest(v, t->Request, t->Mdl, buffer, IRP_MJ_READ, TRUE, block, count, &t->Event);
    return status;
}

static VOID ReleaseTransfer(F2_TRANSFER *t)
{
    if (t->Mdl) {
        t->Request->MdlAddress = NULL;
        IoFreeMdl(t->Mdl);
    }
    IoFreeIrp(t->Request);
}

static NTSTATUS FinishTransfer(F2_TRANSFER *t)
{
    KeWaitForSingleObject(&t->Event, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = t->Request->IoStatus.Status;
    if (NT_SUCCESS(status) && t->Request->IoStatus.Information != t->Bytes)
        status = STATUS_DEVICE_DATA_ERROR;
    ReleaseTransfer(t);
    return status;
}

static int FinishRead(F2_BLOCK_IO *io, NTSTATUS status, uint32_t count, uint8_t *out)
{
    io->Status = status;
    /* Only a local device error can be confined to a speculative page.
     * Preserve verification, media changes and cancellation for the caller. */
    if (count > 1 && (status == STATUS_DEVICE_DATA_ERROR || status == STATUS_CRC_ERROR ||
                      status == STATUS_IO_DEVICE_ERROR)) return F2_BATCH_IO;
    if (!NT_SUCCESS(status)) return F2_IO;
    if (out && out != io->Bounce) RtlCopyMemory(out, io->Bounce, count * F2_BLOCK);
    return F2_OK;
}

/* With Gate held. The same IRP does it all, one request after the other. If a
 * driver below has no memory, no change may be lost for that. */
static NTSTATUS AskDisk(F2_VCB *v, UCHAR major, BOOLEAN verifying, uint64_t block, uint32_t count, PUCHAR buffer)
{
    PIRP request = v->Request;
    PMDL mdl = count && FlagOn(v->Target->Flags, DO_DIRECT_IO) ? v->Mdl : NULL;
    NTSTATUS status = count ? CheckRange(v, block, count) : STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) return status;
    ULONGLONG since = KeQueryInterruptTime();
    v->GateReads = TRUE;
    do {
        KEVENT event;
        IoReuseIrp(request, STATUS_SUCCESS);
        if (mdl) {
            MmInitializeMdl(mdl, buffer, count * F2_BLOCK);
            MmBuildMdlForNonPagedPool(mdl);
        }
        FillRequest(v, request, mdl, buffer, major, verifying, block, count, &event);
        (void)IoCallDriver(v->Target, request);
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        request->MdlAddress = NULL;
        status = request->IoStatus.Status;
    } while (status == STATUS_INSUFFICIENT_RESOURCES &&
             F2AwaitMemory(since, v->Writer ? F2_PATIENCE_FOR_DATA : F2_PATIENCE));
    v->GateReads = FALSE;
    return NT_SUCCESS(status) && count && request->IoStatus.Information != count * F2_BLOCK ?
        STATUS_DEVICE_DATA_ERROR : status;
}

/* data is the nonpaged buffer of the volume for writes. */
NTSTATUS F2WriteDevice(F2_VCB *v, uint64_t block, uint32_t count, PVOID data)
{
    NTSTATUS status = AskDisk(v, IRP_MJ_WRITE, FALSE, block, count, data);
    if (!NT_SUCCESS(status)) v->Io.Status = status;
    return status;
}

/* Each run has its own request, as far as there is memory for them. */
NTSTATUS F2WriteRuns(F2_VCB *v, const F2_WRITE_RUN *runs, ULONG count)
{
    F2_TRANSFER transfer[16];
    NTSTATUS result = STATUS_SUCCESS;
    for (ULONG first = 0; first < count; first += RTL_NUMBER_OF(transfer)) {
        ULONG part = min(count - first, RTL_NUMBER_OF(transfer)), sent = 0;
        for (ULONG i = 0; part > 1 && i < part; ++i) {
            const F2_WRITE_RUN *run = &runs[first + i];
            PUCHAR data = v->Out.Data + (SIZE_T)run->Data * F2_BLOCK;
            if (!NT_SUCCESS(CheckRange(v, run->First, run->Count)) ||
                !NT_SUCCESS(AllocateTransfer(v, data, run->Count * F2_BLOCK, NULL, &transfer[i]))) continue;
            FillRequest(v, transfer[i].Request, transfer[i].Mdl, data, IRP_MJ_WRITE, FALSE, run->First, run->Count,
                        &transfer[i].Event);
            (void)IoCallDriver(v->Target, transfer[i].Request);
            sent |= 1u << i;
        }
        v->GateReads = TRUE;
        for (ULONG i = 0; i < part; ++i) {
            const F2_WRITE_RUN *run = &runs[first + i];
            NTSTATUS status = sent & 1u << i ? FinishTransfer(&transfer[i]) : STATUS_INSUFFICIENT_RESOURCES;
            if (status == STATUS_INSUFFICIENT_RESOURCES)
                status = F2WriteDevice(v, run->First, run->Count, v->Out.Data + (SIZE_T)run->Data * F2_BLOCK);
            if (!NT_SUCCESS(status) && NT_SUCCESS(result)) result = status;
        }
        v->GateReads = FALSE;
    }
    if (!NT_SUCCESS(result)) v->Io.Status = result;
    return result;
}

/* A disk without a cache of its own does not know this request. */
NTSTATUS F2FlushDevice(F2_VCB *v)
{
    NTSTATUS status = AskDisk(v, IRP_MJ_FLUSH_BUFFERS, FALSE, 0, 0, NULL);
    if (status == STATUS_INVALID_DEVICE_REQUEST || status == STATUS_NOT_SUPPORTED) status = STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) v->Io.Status = status;
    return status;
}

BOOLEAN F2IsDiskWritable(F2_VCB *v)
{
    return NT_SUCCESS(ControlDevice(v->Target, IOCTL_DISK_IS_WRITABLE, NULL, 0, NULL, 0,
                                    SL_OVERRIDE_VERIFY_VOLUME, NULL));
}

/* Whether the disk wants to know which blocks are free. */
BOOLEAN F2CanDiscard(F2_VCB *v)
{
    STORAGE_PROPERTY_QUERY query = { StorageDeviceTrimProperty, PropertyStandardQuery };
    DEVICE_TRIM_DESCRIPTOR data = { 0 };
    ULONG_PTR written;
    return NT_SUCCESS(ControlDevice(v->Target, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &data, sizeof(data),
                                    SL_OVERRIDE_VERIFY_VOLUME, &written)) &&
        written >= RTL_SIZEOF_THROUGH_FIELD(DEVICE_TRIM_DESCRIPTOR, TrimEnabled) && data.TrimEnabled;
}

/* Never while the disk waits for verification, because it may be another one. */
NTSTATUS F2DiscardBlocks(F2_VCB *v, F2_DISCARD *request, ULONG count)
{
    RtlZeroMemory(&request->Head, sizeof(request->Head));
    request->Head.Size = sizeof(request->Head);
    request->Head.Action = DeviceDsmAction_Trim;
    request->Head.Flags = DEVICE_DSM_FLAG_TRIM_NOT_FS_ALLOCATED;
    request->Head.DataSetRangesOffset = FIELD_OFFSET(F2_DISCARD, Range);
    request->Head.DataSetRangesLength = count * sizeof(request->Range[0]);
    v->GateReads = TRUE;
    NTSTATUS status = ControlDevice(v->Target, IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES, request,
        FIELD_OFFSET(F2_DISCARD, Range) + request->Head.DataSetRangesLength, NULL, 0, 0, NULL);
    v->GateReads = FALSE;
    return status;
}

int F2ReadDevice(F2_VCB *v, uint64_t block, uint32_t count, uint8_t *out)
{
    /* Verification must see the disk. It only reads what belongs to the last
     * checkpoint, and no contents of files. Nothing of that waits in memory. */
    if (!v->Verifying && F2PatchBlocks(v, &v->Out.Waiting, block, count, out)) return F2_OK;
    if (!count || count > v->Io.BounceBlocks) {
        v->Io.Status = STATUS_DEVICE_NOT_READY;
        return F2_IO;
    }
    ++v->Io.Requests;
    int rc = FinishRead(&v->Io, AskDisk(v, IRP_MJ_READ, v->Verifying, block, count, v->Io.Bounce), count, out);
    if (rc == F2_OK && !v->Verifying) (void)F2PatchBlocks(v, &v->Out.Waiting, block, count, out);
    return rc;
}

/* Goes up right before Windows goes to sleep and again when it is awake. With
 * fast startup, a shutdown does that, too. In between, another system could
 * have changed any disk, and nothing in memory would show it. */
volatile LONG F2Sleeps;

/* Whoever takes Gate next compares the volume with the disk before using it. */
VOID F2NoticeSleep(F2_VCB *v)
{
    LONG sleeps = ReadAcquire(&F2Sleeps);
    if (!F2MaySleep(v)) return;
    KIRQL saved;
    IoAcquireVpbSpinLock(&saved);
    if (!v->Dismounted && !v->Removing) SetFlag(v->Vpb->RealDevice->Flags, DO_VERIFY_VOLUME);
    IoReleaseVpbSpinLock(saved);
    WriteRelease(&v->Sleeps, sleeps);
}

/* Most requests hold Gate for a few microseconds, less than it takes to wake
 * a thread. Once one sleeps, every request after it has to queue as well.
 * Poll first, unless the owner waits for the disk. */
static BOOLEAN TryGate(F2_VCB *v, BOOLEAN shared)
{
    return shared ? ExAcquireResourceSharedLite(&v->Gate, FALSE) : ExAcquireResourceExclusiveLite(&v->Gate, FALSE);
}

static VOID TakeGate(F2_VCB *v, BOOLEAN shared)
{
    ULONG64 counter;
    if (TryGate(v, shared)) return;
    ULONGLONG since = KeQueryInterruptTimePrecise(&counter);
    while (!v->GateReads && KeQueryInterruptTimePrecise(&counter) - since < F2_GATE_POLL) {
        for (ULONG i = 0; i < 32; ++i) YieldProcessor();
        if (TryGate(v, shared)) return;
    }
    if (shared) ExAcquireResourceSharedLite(&v->Gate, TRUE);
    else ExAcquireResourceExclusiveLite(&v->Gate, TRUE);
}

VOID F2AcquireGate(F2_VCB *v)
{
    TakeGate(v, FALSE);
    F2NoticeSleep(v);
}

static int SharedBlocks(void *context, uint64_t block, uint32_t count, uint8_t *out)
{
    return F2ReadDevice(context, block, count, out);
}

/* The parser reads its metadata one filesystem block at a time. File data
 * would only push it out, since Windows caches that itself. Mounting and
 * verification must see the disk. */
static int ReadMetadata(F2_VCB *v, uint64_t block, uint32_t count, uint8_t *out)
{
    if (v->Verifying || v->Fs.reading_data || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return F2ReadDevice(v, block, count, out);
    return F2CachedRead(v, &v->Io, SharedBlocks, v, block, count, out);
}

static int ReadBlocks(void *context, uint64_t block, uint32_t count, uint8_t *out)
{
    F2_VCB *v = context;
    /* A single 16 KiB block arrives here as four units. Other runs carry
     * file data or a listing that has its own cache. */
    if (count > 1 && count == v->Fs.block_size / F2_BLOCK) return ReadMetadata(v, block, count, out);
    return F2ReadDevice(v, block, count, out);
}

static int ReadBlock(void *context, uint64_t block, uint8_t *out)
{
    return ReadMetadata(context, block, 1, out);
}

/* Only the first two slots can grow. This bounds additional nonpaged
 * transfer storage at 2 * (1024 - 128) KiB per volume. */
#define F2_LARGE_READERS 2u
/* The readers after these have smaller buffers and 256 KiB of memory each. It is
 * given back after a second in which these were enough. */
#define F2_KEPT_READERS 8u
#define F2_EXTRA_BLOCKS 16u
#define F2_CROWD_TIME (1ll * 10 * 1000 * 1000)

typedef struct _F2_READER {
    UCHAR Pages[F2_CACHE_PAGES][F2_MAX_BLOCK];
    F2_VOLUME Fs;
    F2_BLOCK_IO Io;
    F2_TRANSFER Transfers[F2_MAX_READ_RUNS];
    F2_NODE Node;
    F2_VCB *Volume;
    F2_WAITING Out; /* What the disk did not have when this read began. */
    ULONG Index;
    BOOLEAN CanGrow;
    ULONG Epoch;
    PMDL Output; /* If the disk can write to the pages of the request itself. */
    PUCHAR Data;
    /* For F2StartRead. The parser finds the only run that the disk has to
     * read, which then happens without it. */
    BOOLEAN Planning;
    struct { uint64_t Block; uint32_t Count; PUCHAR Data; } Later;
    PIRP Request;
    uint32_t Done;
} F2_READER;

static int PrivateDevice(void *context, uint64_t block, uint32_t count, uint8_t *out)
{
    F2_READER *reader = context;
    F2_TRANSFER transfer;
    if (F2PatchBlocks(reader->Volume, &reader->Out, block, count, out)) return F2_OK;
    /* Without a copy on the way. Output and Data begin on a page. */
    PMDL output = reader->Output;
    SIZE_T skip = output ? (SIZE_T)(out - reader->Data) : 0;
    if (output && (out < reader->Data || skip % F2_BLOCK || skip >= MmGetMdlByteCount(output) ||
                   (SIZE_T)count * F2_BLOCK > MmGetMdlByteCount(output) - skip)) output = NULL;
    if (reader->Planning) {
        if (!output || reader->Later.Count) return F2_CANCELLED;
        reader->Later.Block = block;
        reader->Later.Count = count;
        reader->Later.Data = out;
        return F2_OK;
    }
    reader->Io.Status = PrepareTransfer(reader->Volume, &reader->Io, block, count,
                                        output ? (ULONG)(skip / F2_BLOCK) : 0, output, &transfer);
    if (!NT_SUCCESS(reader->Io.Status)) return F2_IO;
    ++reader->Io.Requests;
    (void)IoCallDriver(reader->Volume->Target, transfer.Request);
    int rc = FinishRead(&reader->Io, FinishTransfer(&transfer), count, output ? NULL : out);
    if (rc == F2_OK) (void)F2PatchBlocks(reader->Volume, &reader->Out, block, count, out);
    return rc;
}

/* As ReadMetadata. The pin of this reader keeps the shared copies right. */
static int PrivateMetadata(F2_READER *reader, uint64_t block, uint32_t count, uint8_t *out)
{
    if (reader->Fs.reading_data || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return PrivateDevice(reader, block, count, out);
    return F2CachedRead(reader->Volume, &reader->Io, PrivateDevice, reader, block, count, out);
}

static int PrivateBlocks(void *context, uint64_t block, uint32_t count, uint8_t *out)
{
    F2_READER *reader = context;
    if (count > 1 && count == reader->Fs.block_size / F2_BLOCK) return PrivateMetadata(reader, block, count, out);
    return PrivateDevice(reader, block, count, out);
}

static int PrivateBlock(void *context, uint64_t block, uint8_t *out)
{
    return PrivateMetadata(context, block, 1, out);
}

/* All allocations precede the first submission. On a resource shortage
 * the parser can still use a single request. Neither errors nor cancellation
 * allow an outstanding transfer to outlive its reader's rundown pin. */
static int PrivateRuns(void *context, const F2_READ_RUN *runs, uint32_t count,
                       const volatile uint8_t *cancel)
{
    F2_READER *reader = context;
    F2_BLOCK_IO *io = &reader->Io;
    F2_TRANSFER *slots = reader->Transfers;
    if (count < 2 || count > F2_MAX_READ_RUNS) return F2_BAD;
    /* Convert only at the storage boundary. A 16 KiB block address
     * can exceed UINT32_MAX once expressed in 4 KiB transfer units. */
    const ULONG units = reader->Fs.block_size / F2_BLOCK;
    ULONG skip = 0;
    for (ULONG i = 0; i < count; ++i) {
        io->Status = PrepareTransfer(reader->Volume, io, (uint64_t)runs[i].first * units,
                                     runs[i].count * units, skip, NULL, &slots[i]);
        if (!NT_SUCCESS(io->Status)) {
            while (i) ReleaseTransfer(&slots[--i]);
            return io->Status == STATUS_INSUFFICIENT_RESOURCES ? F2_NO_MEMORY : F2_IO;
        }
        skip += runs[i].count * units;
    }
    ULONG sent = 0;
    while (sent < count && !(cancel && *cancel)) {
        ++io->Requests;
        (void)IoCallDriver(reader->Volume->Target, slots[sent].Request);
        ++sent;
    }
    for (ULONG i = sent; i < count; ++i) ReleaseTransfer(&slots[i]);
    skip = 0;
    for (ULONG i = 0; i < sent; ++i) {
        NTSTATUS status = FinishTransfer(&slots[i]);
        if (!NT_SUCCESS(status) && NT_SUCCESS(io->Status)) io->Status = status;
        (void)F2PatchBlocks(reader->Volume, &reader->Out, (uint64_t)runs[i].first * units, runs[i].count * units,
                            (PUCHAR)io->Bounce + skip * F2_BLOCK);
        skip += runs[i].count * units;
    }
    if (sent != count || (cancel && *cancel)) return F2_CANCELLED;
    return NT_SUCCESS(io->Status) ? F2_OK : F2_IO;
}

static VOID CopyVolume(const F2_VCB *v, F2_READER *reader)
{
    F2_VOLUME *fs = &reader->Fs;
    F2CopyParser(fs, &v->Fs, reader->Pages);
    fs->context = reader;
    fs->read_block = PrivateBlock;
    fs->read_blocks = PrivateBlocks;
    fs->read_runs = PrivateRuns;
    fs->read_buffer = reader->Io.Bounce;
    fs->read_limit = reader->Io.BounceBlocks;
    reader->Epoch = v->ReadEpoch;
}

/* Only the slot owner can change the buffer. Grow in powers of two and
 * retain the current buffer on failure. Each allocation is page aligned. */
static VOID GrowReadBuffer(F2_READER *reader, uint64_t bytes)
{
    ULONG blocks = reader->Io.BounceBlocks;
    while (blocks <= F2_MAX_READ_BLOCKS / 2 && 2 * blocks * F2_BLOCK <= bytes)
        blocks *= 2;
    if (blocks == reader->Io.BounceBlocks) return;
    PVOID buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, blocks * F2_BLOCK, F2_TAG);
    if (!buffer) return;
    ExFreePoolWithTag(reader->Io.Bounce, F2_TAG);
    reader->Io.Bounce = buffer;
    reader->Io.BounceBlocks = blocks;
    reader->Fs.read_limit = blocks;
    reader->Fs.read_buffer = buffer;
}

/* This needs neither Gate nor a pin. The reader behind the slot does. */
C_ASSERT(F2_MAX_READERS == 32);
static BOOLEAN TakeSlot(F2_VCB *v, ULONG slots, ULONG *slot)
{
    LONG busy = ReadAcquire(&v->ReadersBusy), seen;
    while (_BitScanForward(slot, ~(ULONG)busy & slots)) {
        seen = InterlockedCompareExchange(&v->ReadersBusy, busy | (LONG)(1u << *slot), busy);
        if (seen == busy) return TRUE;
        busy = seen;
    }
    return FALSE;
}

static VOID GiveSlot(F2_VCB *v, ULONG slot)
{
    InterlockedAnd(&v->ReadersBrief, ~(LONG)(1u << slot));
    InterlockedAnd(&v->ReadersBusy, ~(LONG)(1u << slot));
    if (ReadAcquire(&v->ReaderWanted)) KeSetEvent(&v->ReaderFree, IO_NO_INCREMENT, FALSE);
    if (ReadAcquire(&v->SlotWaiters)) KeSetEvent(&v->SlotFree, IO_NO_INCREMENT, FALSE);
}

/* Without Gate. Whoever has a slot sets the event again when it gives it back,
 * so it does not matter that one signal can stand for several slots. */
static ULONG WaitForSlot(F2_VCB *v)
{
    ULONG slot;
    if (TakeSlot(v, MAXULONG, &slot)) return slot;
    InterlockedIncrement(&v->SlotWaiters);
    while (!TakeSlot(v, MAXULONG, &slot))
        KeWaitForSingleObject(&v->SlotFree, Executive, KernelMode, FALSE, NULL);
    InterlockedDecrement(&v->SlotWaiters);
    return slot;
}

static VOID FreeReader(F2_VCB *v, ULONG slot)
{
    F2_READER *reader = v->Readers[slot];
    v->Readers[slot] = NULL;
    if (!reader) return;
    ExFreePoolWithTag(reader->Io.Bounce, F2_TAG);
    ExFreePoolWithTag(reader, F2_TAG);
}

/* Called with the slot and a pin. Gate, held in any way, keeps the volume as
 * it is for the copies. Without memory the slot goes back. */
static F2_READER *PrepareReader(F2_VCB *v, ULONG i, const F2_NODE *node, uint64_t length)
{
    F2_READER *reader = v->Readers[i];
    if (!reader) {
        const ULONG blocks = i < F2_KEPT_READERS ? F2_DEFAULT_READ_BLOCKS : F2_EXTRA_BLOCKS;
        reader = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*reader), F2_TAG);
        if (reader && (reader->Io.Bounce = ExAllocatePool2(POOL_FLAG_NON_PAGED, blocks * F2_BLOCK, F2_TAG)) == NULL) {
            ExFreePoolWithTag(reader, F2_TAG);
            reader = NULL;
        }
        if (!reader) {
            GiveSlot(v, i);
            return NULL;
        }
        reader->Volume = v;
        reader->Index = i;
        reader->CanGrow = i < F2_LARGE_READERS;
        reader->Io.BounceBlocks = blocks;
        CopyVolume(v, reader);
        v->Readers[i] = reader;
    } else if (reader->Epoch != v->ReadEpoch) {
        CopyVolume(v, reader);
    }
    reader->Out.Count = v->Out.Waiting.Count;
    RtlCopyMemory(reader->Out.Run, v->Out.Waiting.Run, reader->Out.Count * sizeof(reader->Out.Run[0]));
    reader->Node = *node;
    reader->Output = NULL;
    reader->Fs.straight_limit = 0;
    reader->Later.Count = 0;
    if (length <= F2_DEFAULT_READ_BLOCKS * F2_BLOCK) InterlockedOr(&v->ReadersBrief, (LONG)(1u << i));
    if (i >= F2_KEPT_READERS) WriteRelease64(&v->Crowded, (LONG64)KeQueryInterruptTime());
    return reader;
}

/* For the owner of Gate. When all are busy with small reads, one of them is
 * free long before this request could read the disk itself, with everybody
 * waiting. They give their slots back without Gate. But a slot can also belong
 * to a request that still waits for Gate. Never wait for only those. */
static BOOLEAN ClaimSlot(F2_VCB *v, ULONG *slot)
{
    if (TakeSlot(v, MAXULONG, slot)) return TRUE;
    if (!ReadAcquire(&v->ReadersBrief)) return FALSE;
    InterlockedExchange(&v->ReaderWanted, 1);
    v->GateReads = TRUE;
    BOOLEAN taken;
    while ((taken = TakeSlot(v, MAXULONG, slot)) == FALSE && ReadAcquire(&v->ReadersBrief))
        KeWaitForSingleObject(&v->ReaderFree, Executive, KernelMode, FALSE, NULL);
    v->GateReads = FALSE;
    InterlockedExchange(&v->ReaderWanted, 0);
    return taken;
}

/* Gate prevents new claims. Do not release or replace the recovery arrays
 * while a reader can still reference them. Invalidate even on failed verify. */
VOID F2DrainReads(F2_VCB *v)
{
    ExWaitForRundownProtectionRelease(&v->Reads);
    for (ULONG i = 0; i < F2_MAX_READERS; ++i) FreeReader(v, i);
    ExReInitializeRundownProtection(&v->Reads);
}

/* Lets go of Gate, unless there is no reader. */
static F2_READER *BeginPrivateRead(F2_VCB *v, const F2_NODE *node, uint64_t length)
{
    /* Plain paging reads can enter at APC_LEVEL. The reader, parser
     * snapshot and transfer storage are nonpaged. Neither the shared
     * decoder nor a paged cache can be used there. */
    if (KeGetCurrentIrql() > APC_LEVEL || !v->Fs.read_blocks) return NULL;
    /* Changes wait for these readers to finish. */
    if (!ExAcquireRundownProtection(&v->Reads)) return NULL;
    ULONG slot;
    F2_READER *reader = ClaimSlot(v, &slot) ? PrepareReader(v, slot, node, length) : NULL;
    if (!reader) {
        ExReleaseRundownProtection(&v->Reads);
        return NULL;
    }
    ExReleaseResourceLite(&v->Gate);
    return reader;
}

static VOID ReleaseReader(F2_VCB *v, F2_READER *reader)
{
    const ULONG index = reader->Index;
    GiveSlot(v, index);
    LONG64 crowded = index ? 0 : ReadAcquire64(&v->Crowded);
    if (crowded && (LONG64)KeQueryInterruptTime() - crowded > F2_CROWD_TIME) {
        ULONG i;
        WriteRelease64(&v->Crowded, 0);
        for (ULONG rest = MAXULONG << F2_KEPT_READERS; TakeSlot(v, rest, &i); rest &= MAXULONG << 1 << i) {
            FreeReader(v, i);
            GiveSlot(v, i);
        }
    }
    ExReleaseRundownProtection(&v->Reads);
}

static VOID EndPrivateRead(F2_VCB *v, F2_READER *reader)
{
    ReleaseReader(v, reader);
    F2AcquireGate(v);
}

/* Long address walks can otherwise stall every open on this volume.
 * These operations need no decoder, hash provider or file payload.
 * The FSCTL input is captured and its output mapped before taking Gate. */
NTSTATUS F2ScanAllocation(F2_VCB *v, const F2_NODE *node, uint64_t offset, uint64_t length,
                          void *out, uint32_t capacity, uint32_t *count, uint64_t *storage,
                          uint64_t *vcn, PIRP irp)
{
    F2_READER *reader = NULL;
    if (offset < node->size && min(length, node->size - offset) >= 4u * 1024 * 1024 &&
        (storage || (!node->inline_data && !node->cluster_pages && !node->verity)))
        reader = BeginPrivateRead(v, node, length);
    NTSTATUS status;
    __try {
        F2_VOLUME *fs = reader ? &reader->Fs : &v->Fs;
        const F2_NODE *snapshot = reader ? &reader->Node : node;
        int rc;
        if (storage) rc = f2_storage_size(fs, snapshot, storage, &irp->Cancel);
        else if (vcn) rc = f2_extents(fs, snapshot, vcn, out, capacity, count, &irp->Cancel);
        else rc = f2_ranges(fs, snapshot, offset, length, out, capacity, count, &irp->Cancel);
        status = rc == F2_END ? STATUS_BUFFER_OVERFLOW : ReadStatus(reader ? &reader->Io : &v->Io, rc);
    } __finally {
        if (reader) EndPrivateRead(v, reader);
    }
    return status;
}

/* Read a small file from start to end into a private buffer. */
BOOLEAN F2ReadWhole(F2_VCB *v, const F2_NODE *node, const F2_VERITY *proof, PUCHAR out, PIRP irp)
{
    uint32_t done = 0, size = (uint32_t)node->size;
    int rc;
    F2_READER *reader = NULL;
    /* With Gate held, the parser can use the cached metadata. Let others in
     * only when they are waiting. */
    if (!proof && !node->compression && !node->cluster_pages && node->size > v->Fs.block_size &&
        ExGetExclusiveWaiterCount(&v->Gate)) reader = BeginPrivateRead(v, node, node->size);
    __try {
        if (F2TryInlineRead(v, node, 0, out, size, &done, 0, 0)) rc = F2_OK;
        else if (proof) rc = f2_read_verified(&v->Fs, node, proof, 0, out, size, &done, &irp->Cancel);
        else if (reader) rc = f2_read_cancellable(&reader->Fs, &reader->Node, 0, out, size, &done, &irp->Cancel);
        else rc = f2_read_cancellable(&v->Fs, node, 0, out, size, &done, &irp->Cancel);
    } __finally {
        if (reader) EndPrivateRead(v, reader);
    }
    return (BOOLEAN)(rc == F2_OK && done == size);
}

static BOOLEAN FitsPrivateRead(const F2_VCB *v, const F2_NODE *node, uint32_t length, PIRP irp)
{
    if (!v->Fs.read_blocks) return FALSE;
    ULONG minimum = F2_DEFAULT_READ_BLOCKS * F2_BLOCK;
    if (node->size >= minimum)
        minimum = v->Fs.recovery.count || v->Fs.recovery.orphan_count ? 64u * 1024u : 1;
    BOOLEAN paging = BooleanFlagOn(irp->Flags, IRP_PAGING_IO);
    if (node->inline_data || node->verity || node->compression || node->cluster_pages ||
        node->unsupported || length < minimum) return FALSE;
    if (paging) {
        if (!irp->MdlAddress || v->Fs.recovery.count || v->Fs.recovery.orphan_count) return FALSE;
    } else if (KeGetCurrentIrql() != PASSIVE_LEVEL) return FALSE;
    return TRUE;
}

static int ReadPrivately(F2_READER *reader, uint64_t offset, PUCHAR out, PMDL mdl, uint32_t length, uint32_t *done, PIRP irp)
{
    /* Requests of the cache and unbuffered ones have whole pages. In others, the
     * blocks can be anywhere in the output, where the disk cannot write them. */
    if (mdl && FlagOn(reader->Volume->Target->Flags, DO_DIRECT_IO) && !MmGetMdlByteOffset(mdl) && offset % F2_BLOCK == 0) {
        reader->Output = mdl;
        reader->Data = out;
        reader->Fs.straight_limit = F2_MAX_READ_BLOCKS;
    }
    if (!FlagOn(irp->Flags, IRP_PAGING_IO) && reader->CanGrow && offset < reader->Node.size && !irp->Cancel)
        GrowReadBuffer(reader, min(length, reader->Node.size - offset));
    return f2_read_cancellable(&reader->Fs, &reader->Node, offset, out, length, done, &irp->Cancel);
}

/* With Gate held shared, which this gives back. The slot goes back, too, if there is no reader. */
static F2_READER *BeginShared(F2_VCB *v, F2_FCB *f, ULONG slot, uint64_t offset, uint32_t length, PIRP irp)
{
    BOOLEAN paging = BooleanFlagOn(irp->Flags, IRP_PAGING_IO), pinned = FALSE;
    F2_READER *reader = NULL;
    if (F2IsUsable(v) && !f->Gone && offset < f->Node.size && (paging || (!f->RangeLocked && !f->PagesLead)) &&
        FitsPrivateRead(v, &f->Node, length, irp) && (pinned = ExAcquireRundownProtection(&v->Reads)) != FALSE) {
        if (paging) InterlockedIncrement(&f->PageReads);
        v->LastUse = KeQueryInterruptTime();
        reader = PrepareReader(v, slot, &f->Node, length);
    } else {
        GiveSlot(v, slot);
    }
    ExReleaseResourceLite(&v->Gate);
    if (!reader && pinned) ExReleaseRundownProtection(&v->Reads);
    return reader;
}

/* For a request that does not hold Gate. Any number of them can hold it at the
 * same time while they take over the state of the volume, and nobody needs it
 * again afterwards. With a turn at Gate at both ends, many threads spend their
 * time waking each other. FALSE sends the request down the normal path, also
 * when anything goes wrong. */
BOOLEAN F2ReadShared(F2_VCB *v, F2_FCB *f, uint64_t offset, PUCHAR out, PMDL mdl, uint32_t length, uint32_t *done, PIRP irp)
{
    /* A writer can change the node meanwhile. Only the second look counts. */
    if (!FitsPrivateRead(v, &f->Node, length, irp)) return FALSE;
    const ULONG slot = WaitForSlot(v);
    TakeGate(v, TRUE);
    F2_READER *reader = BeginShared(v, f, slot, offset, length, irp);
    if (!reader) return FALSE;
    int rc = F2_IO;
    __try {
        rc = ReadPrivately(reader, offset, out, mdl, length, done, irp);
    } __finally {
        ReleaseReader(v, reader);
    }
    return rc == F2_OK && !irp->Cancel && F2IsUsable(v);
}

/* The contents of a small file, if they are in memory. */
BOOLEAN F2ReadKept(F2_VCB *v, F2_FCB *f, uint64_t offset, PUCHAR out, uint32_t length, uint32_t *done)
{
    if (f->Node.size >= F2_CACHED_SIZE || !TryGate(v, TRUE)) return FALSE;
    BOOLEAN found = F2IsUsable(v) && !f->Gone && !f->RangeLocked && !f->PagesLead &&
        F2CopyContents(v, &f->Node, offset, out, length, done);
    ExReleaseResourceLite(&v->Gate);
    return found;
}

/* The disk is done. The file object of the request keeps the volume. */
static IO_COMPLETION_ROUTINE ReadDone;
_Use_decl_annotations_
static NTSTATUS ReadDone(PDEVICE_OBJECT device, PIRP request, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    F2_READER *reader = context;
    if (!reader) return STATUS_MORE_PROCESSING_REQUIRED;
    F2_VCB *v = reader->Volume;
    F2_TRANSFER *t = &reader->Transfers[0];
    PIRP irp = reader->Request;
    const uint32_t done = reader->Done;
    BOOLEAN good = NT_SUCCESS(request->IoStatus.Status) && request->IoStatus.Information == t->Bytes;
    if (good) (void)F2PatchBlocks(v, &reader->Out, reader->Later.Block, reader->Later.Count, reader->Later.Data);
    ReleaseTransfer(t);
    ReleaseReader(v, reader);
    F2EndRead(v, irp, good, done);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* What is most common: whole blocks in a row, whose place is known already. */
NTSTATUS F2StartRead(F2_VCB *v, F2_FCB *f, uint64_t offset, PUCHAR out, PMDL mdl, uint32_t length, uint32_t *done, PIRP irp)
{
    ULONG slot;
    /* Those who wait for a slot come first. */
    if (!mdl || MmGetMdlByteOffset(mdl) || !FlagOn(v->Target->Flags, DO_DIRECT_IO) || ReadAcquire(&v->SlotWaiters) ||
        !FitsPrivateRead(v, &f->Node, length, irp) || !TakeSlot(v, MAXULONG, &slot)) return STATUS_RETRY;
    if (!TryGate(v, TRUE)) {
        GiveSlot(v, slot);
        return STATUS_RETRY;
    }
    F2_READER *reader = BeginShared(v, f, slot, offset, length, irp);
    if (!reader) return STATUS_RETRY;
    F2_TRANSFER *t = &reader->Transfers[0];
    NTSTATUS status = STATUS_RETRY;
    reader->Planning = TRUE;
    BOOLEAN good = ReadPrivately(reader, offset, out, mdl, length, done, irp) == F2_OK && !irp->Cancel && F2IsUsable(v);
    reader->Planning = FALSE;
    if (good && !reader->Later.Count) status = STATUS_SUCCESS; /* Holes, or all of it still waits to be written. */
    if (!good || !reader->Later.Count ||
        !NT_SUCCESS(PrepareTransfer(v, &reader->Io, reader->Later.Block, reader->Later.Count,
                                    (ULONG)((reader->Later.Data - out) / F2_BLOCK), mdl, t))) {
        ReleaseReader(v, reader);
        return status;
    }
    /* This thread can end before the disk is done, but not before the request. */
    t->Request->Tail.Overlay.Thread = irp->Tail.Overlay.Thread;
    IoSetCompletionRoutine(t->Request, ReadDone, reader, TRUE, TRUE, TRUE);
    reader->Request = irp;
    reader->Done = *done;
    IoMarkIrpPending(irp);
    (void)IoCallDriver(v->Target, t->Request);
    return STATUS_PENDING;
}

BOOLEAN F2TryPrivateRead(F2_VCB *v, const F2_NODE *node, uint64_t offset, PUCHAR out,
                         PMDL mdl, uint32_t length, uint32_t *done, PIRP irp, NTSTATUS *status)
{
    if (!FitsPrivateRead(v, node, length, irp)) return FALSE;
    F2_READER *reader = BeginPrivateRead(v, node, length);
    if (!reader) return FALSE;
    __try {
        *status = ReadStatus(&reader->Io, ReadPrivately(reader, offset, out, mdl, length, done, irp));
    } __finally {
        EndPrivateRead(v, reader);
    }
    /* With Gate, the same read needs no memory. */
    return *status != STATUS_INSUFFICIENT_RESOURCES;
}

typedef struct {
    const uint8_t *Source;
    uint32_t Length;
    uint8_t *Output;
    uint32_t OutputSize;
    void *Workspace;
    uint32_t WorkspaceSize;
    int Result;
} F2_ZSTD_CALL;

static EXPAND_STACK_CALLOUT DecodeOnStack;

_Use_decl_annotations_
static VOID NTAPI DecodeOnStack(PVOID parameter)
{
    F2_ZSTD_CALL *call = parameter;
    if (call)
        call->Result = f2_zstd_decode(call->Source, call->Length, call->Output,
            call->OutputSize, call->Workspace, call->WorkspaceSize);
}

/* Limit the stack callout to the synchronous codec. Disk I/O and allocation
 * remain outside it. Low memory must not be reported as file corruption. */
static int DecodeZstd(const uint8_t *source, uint32_t length, uint8_t *out,
    uint32_t size, void *workspace, uint32_t workspace_size)
{
    F2_ZSTD_CALL call = {source, length, out, size, workspace, workspace_size, -1};
    NTSTATUS status = KeExpandKernelStackAndCalloutEx(DecodeOnStack, &call, 12u * 1024u, FALSE, NULL);
    return NT_SUCCESS(status) ? call.Result : -1;
}

static IO_WORKITEM_ROUTINE RetireWorker;
static KDEFERRED_ROUTINE RetireDpc;
static volatile LONG MountSequence;

/* Without memory the file is not damaged, and the next attempt can work. */
static int HashFailure(NTSTATUS status)
{
    return status == STATUS_INSUFFICIENT_RESOURCES || status == STATUS_NO_MEMORY ? F2_NO_MEMORY : F2_HASH_ERROR;
}

/* The first descriptor hash is computed during CREATE at PASSIVE_LEVEL.
 * Keep a reusable hash per algorithm on this volume. Paging reads can then
 * use the nonpaged provider without opening a provider or allocating a hash. */
static int HashBytes(void *context, uint32_t digestBytes, const uint8_t *data,
                     uint32_t length, uint8_t *digest)
{
    F2_VCB *v = context;
    if (digestBytes != 32 && digestBytes != 64) return F2_UNSUPPORTED;
    ULONG i = digestBytes == 32 ? 0 : 1;
    NTSTATUS status;
    if (!v->Sha[i].Hash) {
        if (!v->Sha[i].Provider) {
            if (KeGetCurrentIrql() != PASSIVE_LEVEL) return F2_HASH_ERROR;
            BCRYPT_ALG_HANDLE provider = NULL;
            status = BCryptOpenAlgorithmProvider(&provider,
                i ? BCRYPT_SHA512_ALGORITHM : BCRYPT_SHA256_ALGORITHM,
                MS_PRIMITIVE_PROVIDER, BCRYPT_PROV_DISPATCH);
            if (!NT_SUCCESS(status)) return HashFailure(status);
            v->Sha[i].Provider = provider;
        }
        BCRYPT_HASH_HANDLE hash = NULL;
        status = BCryptCreateHash(v->Sha[i].Provider, &hash, NULL, 0, NULL, 0, BCRYPT_HASH_REUSABLE_FLAG);
        if (!NT_SUCCESS(status)) return HashFailure(status);
        v->Sha[i].Hash = hash;
    }
    status = BCryptHashData(v->Sha[i].Hash, (PUCHAR)data, length, 0);
    if (NT_SUCCESS(status))
        status = BCryptFinishHash(v->Sha[i].Hash, digest, digestBytes, 0);
    if (NT_SUCCESS(status)) return F2_OK;
    BCryptDestroyHash(v->Sha[i].Hash);
    v->Sha[i].Hash = NULL;
    return HashFailure(status);
}

/* The volume gate serializes these buffers even for paging reads. Keep
 * ownership out of the parser snapshot, which is replaced by F2Verify. */
static VOID FreeSlot(F2_VCB *v, unsigned slot)
{
    if (v->Workspace[slot].Data) ExFreePoolWithTag(v->Workspace[slot].Data, F2_TAG);
    v->Workspace[slot].Data = NULL;
    v->Workspace[slot].Bytes = 0;
}

static VOID FreeWorkspace(F2_VCB *v)
{
    v->Fs.decoded = NULL;
    v->Fs.previous = NULL;
    for (unsigned i = 0; i < F2_WORK_COUNT; ++i)
        FreeSlot(v, i);
}

static uint8_t *ReserveWorkspace(void *context, unsigned slot, uint32_t bytes)
{
    F2_VCB *v = context;
    if (!bytes && slot == F2_WORK_PROOF) {
        v->Fs.previous = NULL;
        FreeSlot(v, slot);
        return NULL;
    }
    if (!bytes || slot >= F2_WORK_COUNT) return NULL;
    unsigned other = slot == F2_WORK_MAIN ? F2_WORK_PROOF : F2_WORK_MAIN;
    if (bytes > F2_WORKSPACE_LIMIT - v->Workspace[other].Bytes) return NULL;
    /* A candidate RO image may overwrite the mounted volume's cached
     * cluster during verification, even if the candidate is rejected. */
    v->Fs.decoded = NULL;
    if (v->Workspace[slot].Bytes < bytes) {
        /* A decoder may grow while the verifier still holds its tree. */
        FreeSlot(v, slot);
        v->Workspace[slot].Data = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, F2_TAG);
        if (v->Workspace[slot].Data) v->Workspace[slot].Bytes = bytes;
    }
    return v->Workspace[slot].Data;
}

static void *GrowRecovery(void *context, void *old, uint32_t used, uint32_t bytes)
{
    UNREFERENCED_PARAMETER(context);
    void *p = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, F2_TAG);
    if (p && old) {
        RtlCopyMemory(p, old, used);
        ExFreePoolWithTag(old, F2_TAG);
    }
    return p;
}

VOID F2FreeRecovery(F2_VOLUME *fs)
{
    if (fs->orphans) ExFreePoolWithTag(fs->orphans, F2_TAG);
    if (fs->log) ExFreePoolWithTag(fs->log, F2_TAG);
    if (fs->runs) ExFreePoolWithTag(fs->runs, F2_TAG);
    fs->runs = NULL;
    fs->by_block = NULL;
    fs->recovery.run_count = 0;
    fs->orphans = NULL;
    fs->log = NULL;
    fs->by_nid = fs->by_path = fs->by_name = NULL;
    fs->by_hash = fs->by_replaced = NULL;
    fs->recovery.replacements = 0;
    fs->recovery.count = fs->recovery.selected = fs->recovery.names = fs->recovery.orphan_count = 0;
}

/* Both read callbacks complete all lower I/O before returning. After detach the
 * gate excludes further block reads even if a file object outlives the disk. */
static VOID FreeReadBuffers(F2_VCB *v)
{
    F2DropLinkIndex(v);
    F2DropNames(v);
    F2DropChildren(v);
    F2DropInodes(v);
    F2DropBlocks(v);
    F2DropContents(v);
    FreeWorkspace(v);
    F2FreeRecovery(&v->Fs);
    if (v->Scratch) ExFreePoolWithTag(v->Scratch, F2_TAG);
    v->Scratch = NULL;
    v->Fs.scratch = NULL;
    if (v->Io.Bounce) ExFreePoolWithTag(v->Io.Bounce, F2_TAG);
    v->Io.Bounce = NULL;
    v->Io.BounceBlocks = 0;
    v->Fs.read_blocks = NULL;
    v->Fs.read_buffer = NULL;
}

static VOID FreeVolume(_In_ __drv_freesMem(Mem) PDEVICE_OBJECT device)
{
    F2_VCB *v = device->DeviceExtension;
    F2DetachWriter(v);
    FreeReadBuffers(v);
    if (v->CommitWork) IoFreeWorkItem(v->CommitWork);
    if (v->Out.Data) ExFreePoolWithTag(v->Out.Data, F2_TAG);
    for (ULONG i = 0; i < RTL_NUMBER_OF(v->Sha); ++i) {
        if (v->Sha[i].Hash) BCryptDestroyHash(v->Sha[i].Hash);
        if (v->Sha[i].Provider) BCryptCloseAlgorithmProvider(v->Sha[i].Provider, 0);
    }
    if (v->RetireWork) IoFreeWorkItem(v->RetireWork);
    if (v->Threads.Work) IoFreeWorkItem(v->Threads.Work);
    if (v->Request) IoFreeIrp(v->Request);
    if (v->Mdl) ExFreePoolWithTag(v->Mdl, F2_TAG);
    if (v->NotifySync) FsRtlNotifyUninitializeSync(&v->NotifySync);
    if (v->Spare) ExFreePoolWithTag(v->Spare, F2_TAG);
    ExDeleteResourceLite(&v->Gate);
    IoDeleteDevice(device);
}

/* The allocations are owned by the VCB from here until FreeVolume.
 * On dismount, ownership of Spare passes to the I/O manager. */
static NTSTATUS AllocateBuffers(_Inout_ F2_VCB *v, PDEVICE_OBJECT target)
{
    C_ASSERT(F2_WRITE_BLOCKS >= F2_MAX_READ_BLOCKS);
    v->Request = IoAllocateIrp(target->StackSize, FALSE);
    v->Mdl = ExAllocatePool2(POOL_FLAG_NON_PAGED, MmSizeOfMdl(NULL, (F2_WRITE_BLOCKS + 1) * F2_BLOCK), F2_TAG);
    v->Io.Bounce = ExAllocatePool2(POOL_FLAG_NON_PAGED, F2_BLOCK, F2_TAG);
    v->Scratch = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*v->Scratch), F2_TAG);
    v->Spare = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VPB), F2_TAG);
    if (v->Io.Bounce) v->Io.BounceBlocks = 1;
    return v->Request && v->Mdl && v->Io.Bounce && v->Scratch && v->Spare ?
        STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS EnableReadBatches(F2_VCB *v)
{
    PVOID bounce = ExAllocatePool2(POOL_FLAG_NON_PAGED, F2_DEFAULT_READ_BLOCKS * F2_BLOCK, F2_TAG);
    if (!bounce) return STATUS_INSUFFICIENT_RESOURCES;
    ExFreePoolWithTag(v->Io.Bounce, F2_TAG);
    v->Io.Bounce = bounce;
    v->Io.BounceBlocks = F2_DEFAULT_READ_BLOCKS;
    v->Fs.read_blocks = ReadBlocks;
    v->Fs.read_buffer = bounce;
    return STATUS_SUCCESS;
}

static NTSTATUS MountVolume(PDRIVER_OBJECT driver, PIO_STACK_LOCATION stack)
{
    PDEVICE_OBJECT target = stack->Parameters.MountVolume.DeviceObject;
    PVPB vpb = stack->Parameters.MountVolume.Vpb;
    if (!target || !vpb || !vpb->RealDevice || target->StackSize <= 0 ||
        target->StackSize >= 126 || target->AlignmentRequirement >= F2_BLOCK)
        return STATUS_UNRECOGNIZED_VOLUME;

    ULONGLONG capacity = 0;
    ULONG sector = 0;
    NTSTATUS status = LengthOfDevice(target, &capacity);
    FILE_FS_SECTOR_SIZE_INFORMATION sectors = {0};
    if (NT_SUCCESS(status)) status = F2GetSectors(target, &sectors);
    if (NT_SUCCESS(status)) status = SectorOfDevice(target, &sector);
    if (!NT_SUCCESS(status))
        return status == STATUS_INSUFFICIENT_RESOURCES ? status : STATUS_UNRECOGNIZED_VOLUME;

    C_ASSERT(sizeof(F2_VCB) < MAXUSHORT - sizeof(DEVICE_OBJECT));
    PDEVICE_OBJECT device = NULL;
    status = IoCreateDevice(driver, sizeof(F2_VCB), NULL, FILE_DEVICE_DISK_FILE_SYSTEM,
        FILE_READ_ONLY_DEVICE | (target->Characteristics & FILE_REMOVABLE_MEDIA), FALSE, &device);
    if (!NT_SUCCESS(status)) return status;
    F2_VCB *v = device->DeviceExtension;
    status = ExInitializeResourceLite(&v->Gate);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(device);
        return status;
    }
    InitializeListHead(&v->Files);
    InitializeListHead(&v->Handles);
    InitializeListHead(&v->Kept);
    InitializeListHead(&v->Notify);
    InitializeListHead(&v->Savers);
    ExInitializePushLock(&v->ContentsLock);
    ExInitializePushLock(&v->BlocksLock);
    KeInitializeEvent(&v->ReaderFree, SynchronizationEvent, FALSE);
    KeInitializeEvent(&v->SlotFree, SynchronizationEvent, FALSE);
    ExInitializeRundownProtection(&v->Lifetime);
    ExInitializeRundownProtection(&v->Reads);
    __try {
        FsRtlNotifyInitializeSync(&v->NotifySync);
    } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        v->NotifySync = NULL;
    }
    if (!v->NotifySync) {
        FreeVolume(device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = F2InitializeThreads(&v->Threads, device);
    if (!NT_SUCCESS(status)) {
        FreeVolume(device);
        return status;
    }
    v->RetireWork = IoAllocateWorkItem(device);
    if (!v->RetireWork) {
        FreeVolume(device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    KeInitializeTimer(&v->RetireTimer);
    KeInitializeDpc(&v->RetireDpc, RetireDpc, v);
    /* Preallocate a replacement VPB so even surprise removal cannot fail
     * for lack of memory when file objects still reference the old VPB. */
    status = AllocateBuffers(v, target);
    if (!NT_SUCCESS(status)) {
        FreeVolume(device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    v->Target = target;
    v->Sectors = sectors;
    v->Sector = sector;
    v->MountId = (ULONG)InterlockedIncrement(&MountSequence);
    v->Vpb = vpb;
    v->Capacity = capacity;
    v->Sleeps = ReadAcquire(&F2Sleeps);
    v->Verifying = TRUE;
    int rc = f2_mount(&v->Fs, ReadBlock, v, capacity, ReserveWorkspace, v->Scratch, GrowRecovery);
    v->Verifying = FALSE;
    FreeWorkspace(v); /* The mount-time allocation map is no longer needed. */
    if (rc != F2_OK) {
        status = F2Status(v, rc);
        FreeVolume(device);
        return rc == F2_BAD ? STATUS_DISK_CORRUPT_ERROR : status;
    }

    v->Fs.decode_zstd = DecodeZstd;
    v->Fs.hash = HashBytes;
    status = EnableReadBatches(v);
    if (NT_SUCCESS(status)) status = F2AttachWriter(device);
    if (!NT_SUCCESS(status)) {
        FreeVolume(device);
        return status;
    }
    device->StackSize = (CCHAR)(target->StackSize + 1);
    device->AlignmentRequirement = max(device->AlignmentRequirement, target->AlignmentRequirement);
    device->SectorSize = (USHORT)sectors.LogicalBytesPerSector;
    SetFlag(device->Flags, DO_DIRECT_IO);
    KIRQL saved;
    IoAcquireVpbSpinLock(&saved);
    if (vpb->RealDevice->Vpb != vpb || FlagOn(vpb->Flags, VPB_MOUNTED | VPB_REMOVE_PENDING)) {
        IoReleaseVpbSpinLock(saved);
        FreeVolume(device);
        return STATUS_DEVICE_NOT_READY;
    }
    vpb->DeviceObject = device;
    vpb->SerialNumber = v->Fs.serial;
    F2CopyLabel(v, vpb);
    ++vpb->ReferenceCount; /* private mount reference, released at retirement */
    ClearFlag(vpb->RealDevice->Flags, DO_VERIFY_VOLUME);
    ClearFlag(device->Flags, DO_DEVICE_INITIALIZING);
    IoReleaseVpbSpinLock(saved);
    F2Trace(v, L"mount", NULL, 0);
    /* The I/O manager sets VPB_MOUNTED and transfers the target device
     * reference to this file system after a successful mount. */
    return STATUS_SUCCESS;
}

volatile LONG F2Paused, F2Volumes;

/* Count first. A pause then either stops this mount or sees it. */
/* With the VPB lock held. */
VOID F2CopyLabel(const F2_VCB *v, PVPB vpb)
{
    ULONG units = 0;
    C_ASSERT(sizeof(v->Fs.label) == sizeof(vpb->VolumeLabel));
    while (units < RTL_NUMBER_OF(v->Fs.label) && v->Fs.label[units]) ++units;
    vpb->VolumeLabelLength = (USHORT)(units * sizeof(WCHAR));
    RtlCopyMemory(vpb->VolumeLabel, v->Fs.label, vpb->VolumeLabelLength);
}

NTSTATUS F2Mount(PDRIVER_OBJECT driver, PIO_STACK_LOCATION stack)
{
    InterlockedIncrement(&F2Volumes);
    ULONGLONG since = KeQueryInterruptTime();
    NTSTATUS status;
    do status = ReadAcquire(&F2Paused) ? STATUS_UNRECOGNIZED_VOLUME : MountVolume(driver, stack);
    while (status == STATUS_INSUFFICIENT_RESOURCES && F2AwaitMemory(since, F2_PATIENCE_FOR_DATA));
    if (NT_SUCCESS(status)) F2UpdateVolumes();
    else InterlockedDecrement(&F2Volumes);
    return status;
}

static NTSTATUS CompareVolume(F2_VCB *v, PVPB vpb)
{
    if (v->Dismounted || v->Vpb != vpb) return STATUS_WRONG_VOLUME;
    F2DropKeptStreams(v);
    /* A view can outlive its handle. Never purge a live mapping or
     * serve future buffered reads from a pre-verify cache map. If this driver
     * changes the volume, the checkpoint shows whether anybody else did, and
     * until that is known nobody gets anything from memory. */
    for (PLIST_ENTRY entry = v->Files.Flink; !v->Writer && entry != &v->Files; entry = entry->Flink)
        CONTAINING_RECORD(entry, F2_FCB, Link)->CacheDisabled = TRUE;
    F2DrainReads(v);
    F2DropLinkIndex(v);
    F2DropNames(v);
    F2DropChildren(v);
    F2DropInodes(v);
    F2DropBlocks(v);
    F2DropContents(v);
    F2_VOLUME *check = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*check), F2_TAG);
    if (!check) return STATUS_INSUFFICIENT_RESOURCES;
    ULONGLONG capacity = 0;
    ULONG sector = 0;
    NTSTATUS status = LengthOfDevice(v->Target, &capacity);
    if (NT_SUCCESS(status)) status = SectorOfDevice(v->Target, &sector);
    if (NT_SUCCESS(status) && sector != v->Sector) status = STATUS_WRONG_VOLUME;
    if (NT_SUCCESS(status)) {
        v->Verifying = TRUE;
        /* Verify owns Gate. Invalidate the old cache before reusing its
         * backing pages, including when verification returns a retryable error. */
        v->Fs.scratch_valid = 0;
        v->Fs.mapped_nodes = 0;
        v->Fs.last_data = 0;
        v->Fs.summary_next = 0;
        int rc = f2_mount(check, ReadBlock, v, min(capacity, v->Capacity),
                          ReserveWorkspace, v->Scratch, GrowRecovery);
        v->Verifying = FALSE;
        if (!v->Fs.decoded) FreeWorkspace(v);
        /* A failed read says nothing about media identity. Keep verification
         * pending and let the caller retry instead of invalidating open files. */
        if (rc == F2_IO || rc == F2_NO_MEMORY) {
            status = F2Status(v, rc);
        } else if (rc != F2_OK || capacity != v->Capacity ||
            !RtlEqualMemory(check->uuid, v->Fs.uuid, sizeof(check->uuid)) ||
            check->bytes != v->Fs.bytes || check->block_size != v->Fs.block_size ||
            check->cp != v->Fs.cp || check->free_blocks != v->Fs.free_blocks ||
            check->cp_version != v->Fs.cp_version || check->cp_flags != v->Fs.cp_flags ||
            !f2_same_recovery(check, &v->Fs) ||
            check->root.block != v->Fs.root.block || check->features != v->Fs.features ||
            check->encoding_flags != v->Fs.encoding_flags || check->root.casefold != v->Fs.root.casefold) {
            status = STATUS_WRONG_VOLUME;
        } else {
            if (v->Writer) {
                /* The state in memory is newer than the checkpoint that was
                 * just compared, and refers to the same volume structure. */
                F2FreeRecovery(check);
                *check = v->Fs;
                check->scratch_valid = check->mapped_nodes = 0;
            }
            check->decode_zstd = DecodeZstd;
            check->hash = HashBytes;
            check->read_blocks = v->Fs.read_blocks;
            check->read_buffer = v->Fs.read_buffer;
            F2FreeRecovery(&v->Fs);
            RtlCopyMemory(&v->Fs, check, sizeof(*check));
            check->orphans = NULL; /* Ownership passed to the live volume. */
            check->log = NULL;
            check->runs = NULL;
            KIRQL saved;
            IoAcquireVpbSpinLock(&saved);
            if (vpb->RealDevice->Vpb == vpb && !FlagOn(vpb->Flags, VPB_REMOVE_PENDING))
                ClearFlag(vpb->RealDevice->Flags, DO_VERIFY_VOLUME);
            else
                status = STATUS_WRONG_VOLUME;
            IoReleaseVpbSpinLock(saved);
        }
    }
    F2FreeRecovery(check);
    ExFreePoolWithTag(check, F2_TAG);
    if (status == STATUS_WRONG_VOLUME) F2Detach(v);
    return status;
}

NTSTATUS F2Verify(F2_VCB *v, PVPB vpb)
{
    ULONGLONG since = KeQueryInterruptTime();
    NTSTATUS status;
    do status = CompareVolume(v, vpb);
    while (status == STATUS_INSUFFICIENT_RESOURCES && F2AwaitMemory(since, F2_PATIENCE));
    return status;
}

NTSTATUS F2YieldGate(F2_VCB *v, const F2_CCB *c, PIRP irp, ULONGLONG *since, BOOLEAN *released)
{
    *released = FALSE;
    /* Ending a process does not cancel an IRP that its thread is still
     * working on in this driver. */
    if (irp->Cancel || PsIsThreadTerminating(PsGetCurrentThread())) return STATUS_CANCELLED;
    ULONG64 counter;
    if (!*since) *since = KeQueryInterruptTimePrecise(&counter);
    if (!ExGetExclusiveWaiterCount(&v->Gate) ||
        KeQueryInterruptTimePrecise(&counter) - *since < F2_GATE_SLICE) return STATUS_SUCCESS;
    *released = TRUE;
    ExReleaseResourceLite(&v->Gate);
    ExAcquireResourceExclusiveLite(&v->Gate, TRUE);
    F2NoticeSleep(v);
    *since = KeQueryInterruptTimePrecise(&counter);
    if (v->Dismounted || v->DismountPending || v->Removing) return STATUS_VOLUME_DISMOUNTED;
    /* FileObjects does not count a pending CREATE. Never let one finish on
     * a volume that was locked, or is about to be, in the meantime. */
    if (v->LockOwner || v->Purging) return STATUS_ACCESS_DENIED;
    if (c->Cleaned) return STATUS_FILE_CLOSED;
    if (irp->Cancel) return STATUS_CANCELLED;
    return FlagOn(v->Vpb->RealDevice->Flags, DO_VERIFY_VOLUME) ? F2Verify(v, v->Vpb) : STATUS_SUCCESS;
}

VOID F2Unlock(F2_VCB *v)
{
    if (v->DismountPending) {
        /* Both explicit UNLOCK and owner CLEANUP arrive here with Gate held. */
        F2Detach(v);
        return;
    }
    KIRQL saved;
    IoAcquireVpbSpinLock(&saved);
    ClearFlag(v->Vpb->Flags, VPB_LOCKED);
    v->LockOwner = NULL;
    IoReleaseVpbSpinLock(saved);
}

VOID F2Detach(F2_VCB *v)
{
    if (v->Dismounted) return;
    v->DismountPending = FALSE;
    v->Dismounted = TRUE;
    v->PurgeLate = v->FileObjects != v->ActiveOpens;
    F2DrainReads(v);
    F2DetachWriter(v);
    F2DropKeptStreams(v);
    F2DropLocks(v);
    FsRtlNotifyCleanupAll(v->NotifySync, &v->Notify);
    FreeReadBuffers(v);
    v->LockOwner = NULL;
    KIRQL saved;
    IoAcquireVpbSpinLock(&saved);
    PVPB old = v->Vpb;
    ClearFlag(old->Flags, VPB_LOCKED);
    if (old->RealDevice->Vpb == old) {
        PVPB fresh = v->Spare;
        fresh->Type = IO_TYPE_VPB;
        fresh->Size = sizeof(VPB);
        fresh->RealDevice = old->RealDevice;
        fresh->Flags = old->Flags & VPB_REMOVE_PENDING;
        old->RealDevice->Vpb = fresh;
        v->Spare = NULL;
    }
    IoReleaseVpbSpinLock(saved);
    F2Trace(v, L"detach", NULL, 0);
    InterlockedDecrement(&F2Volumes);
    /* Do not open a device that is about to be removed. */
    if (!v->Removing) F2UpdateVolumes();
}

/* Gate serializes the one-way transition. Only this work item can delete
 * an already mounted volume, including when the final CLOSE runs at APC. */
VOID F2ScheduleRetirement(F2_VCB *v)
{
    NT_ASSERT(!v->ActiveOpens && !v->FileObjects && v->Dismounted);
    v->Retiring = TRUE;
    F2Trace(v, L"retire", NULL, 0);
    IoQueueWorkItem(v->RetireWork, RetireWorker, DelayedWorkQueue, NULL);
}

_Use_decl_annotations_
static VOID RetireDpc(PKDPC dpc, PVOID context, PVOID arg1, PVOID arg2)
{
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(arg1);
    UNREFERENCED_PARAMETER(arg2);
    NT_ASSERT(context != NULL);
    if (!context) return;
    F2_VCB *v = context;
    IoQueueWorkItem(v->RetireWork, RetireWorker, DelayedWorkQueue, NULL);
}

_Use_decl_annotations_
static VOID RetireWorker(PDEVICE_OBJECT device, PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    F2_VCB *v = device->DeviceExtension;
    PVPB old = v->Vpb;
    KIRQL saved;
    IoAcquireVpbSpinLock(&saved);
    BOOLEAN ready = (BOOLEAN)(old->ReferenceCount == 1 && old->RealDevice->Vpb != old && !v->CommitQueued);
    IoReleaseVpbSpinLock(saved);
    if (!ready) {
        /* A failed create can drop its VPB reference only after completion.
         * Recheck without sleeping in a system worker or waiting for new IRPs. */
        LARGE_INTEGER delay;
        delay.QuadPart = -2500000; /* 250 ms, relative */
        KeSetTimer(&v->RetireTimer, delay, &v->RetireDpc);
        return;
    }
    F2StopThreads(&v->Threads);
    ExWaitForRundownProtectionRelease(&v->Lifetime);
    F2Trace(v, L"release", NULL, 0);
    IoAcquireVpbSpinLock(&saved);
    --old->ReferenceCount;
    BOOLEAN freeOld = (old->ReferenceCount == 0 && old->RealDevice->Vpb != old &&
                       !FlagOn(old->Flags, VPB_PERSISTENT));
    IoReleaseVpbSpinLock(saved);
    if (freeOld) ExFreePool(old);
    ObDereferenceObject(v->Target);
    FreeVolume(device);
}
