/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"
#include <mountmgr.h>
#include <ntddvol.h>
#define NTSTRSAFE_LIB
#include <ntstrsafe.h>

DRIVER_INITIALIZE DriverEntry;
static DRIVER_DISPATCH Dispatch;
static PDEVICE_OBJECT Control;
static REGHANDLE LifetimeProvider;
static const GUID LifetimeId = {0x5e875281, 0xc3cc, 0x48eb,
    {0x9e, 0x98, 0xda, 0xe8, 0x3e, 0xda, 0xfa, 0x6d}};

/* Optional ETW, keyword 1. No paths, raw pointers or disk contents.
 * The caller owns Gate or has exclusive mount/retirement access. */
VOID F2Trace(F2_VCB *v, PCWSTR action, F2_CCB *c, ULONG detail)
{
    if (!LifetimeProvider || !EtwProviderEnabled(LifetimeProvider, 4, 1)) return;
    KIRQL saved;
    IoAcquireVpbSpinLock(&saved);
    ULONG refs = v->Vpb->ReferenceCount;
    IoReleaseVpbSpinLock(saved);
    WCHAR line[144];
    WCHAR kind = !c ? L'-' : c->Volume ? L'V' :
        c->Fcb->Node.kind == F2_DIR ? L'D' : L'F';
    ULONG sections = c ? (c->Fcb->Sections.DataSectionObject ? 1u : 0u) |
        (c->Fcb->Sections.ImageSectionObject ? 2u : 0u) : 0u;
    if (NT_SUCCESS(RtlStringCchPrintfW(line, RTL_NUMBER_OF(line),
        L"F2 %lu %ws %lu %wc %lu %lu %lu %lu %lu %lx %lu",
        v->MountId, action, c ? c->OpenId : 0ul, kind, v->ActiveOpens,
        v->FileObjects, refs, sections, detail, c ? c->Access : 0ul,
        v->LockOwner ? 1ul : 0ul)))
        (void)EtwWriteString(LifetimeProvider, 4, 1, NULL, line);
}

/* Keyword 2 traces inline files only. The volume gate stays held for
 * these operations, so private reader traffic cannot inflate the delta.
 * Log a mount-local open ID, never a name, an address or file data. */
static BOOLEAN TracesInline(VOID)
{
    return LifetimeProvider && EtwProviderEnabled(LifetimeProvider, 4, 2);
}

static VOID TraceInline(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp,
                        PCWSTR action, ULONG before, NTSTATUS status)
{
    if (!TracesInline()) return;
    WCHAR line[144];
    if (NT_SUCCESS(RtlStringCchPrintfW(line, RTL_NUMBER_OF(line),
        L"F2I %lu %lu %lu %ws %lx %lx %lu %lu %lx",
        v->MountId, c->OpenId, IoGetRequestorProcessId(irp), action,
        irp->Flags, sp->FileObject->Flags, (ULONG)KeGetCurrentIrql(),
        v->Io.Requests - before, (ULONG)status)))
        (void)EtwWriteString(LifetimeProvider, 4, 2, NULL, line);
}

/* Directory requests can arrive as neither I/O. Lock and map their buffers
 * before taking the volume resource: a fault can itself cause file I/O. */
typedef struct {
    PMDL Owned;
    PMDL Mdl; /* Of Data, if the request has one. */
    PVOID Data;
    ULONG Length;
    PFILE_GET_EA_INFORMATION EaList;
    FILE_ALLOCATED_RANGE_BUFFER Range;
    STARTING_VCN_INPUT_BUFFER Vcn;
    BOOLEAN Saving; /* The change of this request has to be on the disk when it ends. */
    F2_NEED Save; /* What that still takes. */
} OUTPUT;

C_ASSERT(sizeof(FILE_ALLOCATED_RANGE_BUFFER) == sizeof(F2_RANGE));
C_ASSERT(FIELD_OFFSET(FILE_ALLOCATED_RANGE_BUFFER, Length) == FIELD_OFFSET(F2_RANGE, length));
C_ASSERT(FIELD_OFFSET(RETRIEVAL_POINTERS_BUFFER, Extents) == 16);
C_ASSERT(sizeof(((PRETRIEVAL_POINTERS_BUFFER)0)->Extents[0]) == sizeof(F2_EXTENT));
C_ASSERT(FIELD_OFFSET(F2_EXTENT, lcn) == sizeof(LARGE_INTEGER));

/* Allocation FSCTLs use METHOD_NEITHER. Snapshot the input before mapping
 * output (the two can overlap), and before taking the volume resource. */
static NTSTATUS CaptureRange(PIRP irp, PIO_STACK_LOCATION sp, OUTPUT *out)
{
    PVOID source = sp->Parameters.FileSystemControl.Type3InputBuffer;
    ULONG code = sp->Parameters.FileSystemControl.FsControlCode;
    BOOLEAN extents = code == FSCTL_GET_RETRIEVAL_POINTERS || code == FSCTL_GET_RETRIEVAL_POINTER_COUNT;
    ULONG bytes = extents ? sizeof(out->Vcn) : sizeof(out->Range);
    if (sp->Parameters.FileSystemControl.InputBufferLength < bytes)
        return STATUS_INVALID_PARAMETER;
    if (!source || (irp->RequestorMode == UserMode && IoGetRequestorProcess(irp) != PsGetCurrentProcess()))
        return STATUS_INVALID_USER_BUFFER;
    __try {
        if (irp->RequestorMode == UserMode)
            ProbeForRead(source, bytes, 1);
        if (extents) RtlCopyMemory(&out->Vcn, source, sizeof(out->Vcn));
        else RtlCopyMemory(&out->Range, source, sizeof(out->Range));
    } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return STATUS_INVALID_USER_BUFFER;
    }
    out->Length = sp->Parameters.FileSystemControl.OutputBufferLength;
    if (extents) {
        ULONG minimum = code == FSCTL_GET_RETRIEVAL_POINTER_COUNT ?
                        sizeof(RETRIEVAL_POINTER_COUNT) : sizeof(RETRIEVAL_POINTERS_BUFFER);
        if (out->Length < minimum) return STATUS_BUFFER_TOO_SMALL;
        return out->Vcn.StartingVcn.QuadPart < 0 ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
    }
    LONGLONG start = out->Range.FileOffset.QuadPart, length = out->Range.Length.QuadPart;
    if (start < 0 || length < 0 || length > MAXLONGLONG - start) return STATUS_INVALID_PARAMETER;
    return out->Length < sizeof(F2_RANGE) ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
}

/* Snapshot the optional list before taking Gate. The I/O manager normally
 * supplies a captured buffer. A neither-I/O caller can also pass user memory. */
static NTSTATUS CaptureEaList(PIRP irp, PVOID source, ULONG length, OUTPUT *out)
{
    if (!length) return STATUS_SUCCESS;
    if (!source || length > 65536) return STATUS_EA_LIST_INCONSISTENT;
    out->EaList = ExAllocatePool2(POOL_FLAG_NON_PAGED, length, F2_TAG);
    if (!out->EaList) return STATUS_INSUFFICIENT_RESOURCES;
    __try {
        if ((ULONG_PTR)source <= (ULONG_PTR)MmHighestUserAddress) {
            if (IoGetRequestorProcess(irp) != PsGetCurrentProcess()) return STATUS_INVALID_USER_BUFFER;
            ProbeForRead(source, length, 1);
        }
        RtlCopyMemory(out->EaList, source, length);
    } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return STATUS_INVALID_USER_BUFFER;
    }
    return STATUS_SUCCESS;
}

/* Keep the buffer of a neither-I/O request in memory. The caller frees it. */
static NTSTATUS LockBuffer(PIRP irp, ULONG length, LOCK_OPERATION access, PMDL *locked)
{
    *locked = NULL;
    if (!irp->UserBuffer || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        (irp->RequestorMode == UserMode && IoGetRequestorProcess(irp) != PsGetCurrentProcess()) ||
        length > 64u * 1024 * 1024) return STATUS_INVALID_USER_BUFFER;
    PMDL mdl = IoAllocateMdl(irp->UserBuffer, length, FALSE, FALSE, NULL);
    if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;
    __try {
        MmProbeAndLockPages(mdl, irp->RequestorMode, access);
    } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        NTSTATUS status = GetExceptionCode();
        IoFreeMdl(mdl);
        return status == STATUS_INSUFFICIENT_RESOURCES || status == STATUS_WORKING_SET_QUOTA ?
            status : STATUS_INVALID_USER_BUFFER;
    }
    *locked = mdl;
    return STATUS_SUCCESS;
}

static VOID FreeBuffer(PMDL locked)
{
    if (!locked) return;
    MmUnlockPages(locked);
    IoFreeMdl(locked);
}

static NTSTATUS MapOutput(PIRP irp, PIO_STACK_LOCATION sp, OUTPUT *out)
{
    switch (sp->MajorFunction) {
    case IRP_MJ_FILE_SYSTEM_CONTROL: {
        if ((sp->MinorFunction != IRP_MN_USER_FS_REQUEST && sp->MinorFunction != IRP_MN_KERNEL_CALL) ||
            (sp->Parameters.FileSystemControl.FsControlCode != FSCTL_QUERY_ALLOCATED_RANGES &&
             sp->Parameters.FileSystemControl.FsControlCode != FSCTL_GET_RETRIEVAL_POINTERS &&
             sp->Parameters.FileSystemControl.FsControlCode != FSCTL_GET_RETRIEVAL_POINTER_COUNT))
            return STATUS_SUCCESS;
        NTSTATUS status = CaptureRange(irp, sp, out);
        if (!NT_SUCCESS(status)) return status;
        break;
    }
    case IRP_MJ_READ:
    case IRP_MJ_WRITE:
        if (sp->MinorFunction != IRP_MN_NORMAL) return STATUS_NOT_SUPPORTED;
        out->Length = sp->MajorFunction == IRP_MJ_READ ? sp->Parameters.Read.Length : sp->Parameters.Write.Length;
        break;
    case IRP_MJ_DIRECTORY_CONTROL:
        if (sp->MinorFunction == IRP_MN_NOTIFY_CHANGE_DIRECTORY) return STATUS_SUCCESS; /* FsRtl owns its buffer. */
        if (sp->MinorFunction != IRP_MN_QUERY_DIRECTORY) return STATUS_NOT_SUPPORTED;
        out->Length = sp->Parameters.QueryDirectory.Length;
        break;
    case IRP_MJ_QUERY_EA: {
        NTSTATUS status = CaptureEaList(irp, sp->Parameters.QueryEa.EaList, sp->Parameters.QueryEa.EaListLength, out);
        if (!NT_SUCCESS(status)) return status;
        out->Length = sp->Parameters.QueryEa.Length;
        if (!out->Length) return STATUS_BUFFER_TOO_SMALL;
        break;
    }
    case IRP_MJ_SET_EA: {
        PVOID source = irp->AssociatedIrp.SystemBuffer;
        if (!source) source = irp->MdlAddress ?
            MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute) : irp->UserBuffer;
        if (!source && irp->MdlAddress) return STATUS_INSUFFICIENT_RESOURCES;
        return CaptureEaList(irp, source, sp->Parameters.SetEa.Length, out);
    }
    case IRP_MJ_QUERY_INFORMATION:
        out->Length = sp->Parameters.QueryFile.Length;
        out->Data = irp->AssociatedIrp.SystemBuffer;
        return out->Data ? STATUS_SUCCESS : STATUS_INFO_LENGTH_MISMATCH;
    case IRP_MJ_QUERY_VOLUME_INFORMATION:
        out->Length = sp->Parameters.QueryVolume.Length;
        out->Data = irp->AssociatedIrp.SystemBuffer;
        return out->Data ? STATUS_SUCCESS : STATUS_INFO_LENGTH_MISMATCH;
    default:
        return STATUS_SUCCESS;
    }
    if (!out->Length)
        return sp->MajorFunction == IRP_MJ_READ || sp->MajorFunction == IRP_MJ_WRITE ?
            STATUS_SUCCESS : STATUS_INFO_LENGTH_MISMATCH;
    if (FlagOn(irp->Flags, IRP_BUFFERED_IO)) {
        out->Data = irp->AssociatedIrp.SystemBuffer;
        return out->Data ? STATUS_SUCCESS : STATUS_INVALID_USER_BUFFER;
    }
    PMDL mdl = irp->MdlAddress ? irp->MdlAddress : out->Owned;
    if (!mdl) {
        NTSTATUS status = LockBuffer(irp, out->Length, sp->MajorFunction == IRP_MJ_WRITE ? IoReadAccess : IoWriteAccess, &mdl);
        if (!NT_SUCCESS(status)) return status;
        out->Owned = mdl;
    }
    out->Mdl = mdl;
    if (MmGetMdlByteCount(mdl) < out->Length) return STATUS_INVALID_USER_BUFFER;
    out->Data = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    return out->Data ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* A private reader may have released Gate. Check the live handle, media
 * and cancellation before publishing any data or an overflow prefix. */
NTSTATUS F2CheckRequest(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, NTSTATUS status)
{
    if (v->Dismounted || v->DismountPending || v->Removing) return STATUS_VOLUME_DISMOUNTED;
    /* A view can fault after the last user handle received CLEANUP.
     * The section still holds a reference until CLOSE. */
    if (sp->FileObject->FsContext2 != c ||
        (c->Cleaned && !FlagOn(irp->Flags, IRP_PAGING_IO))) return STATUS_FILE_CLOSED;
    if (irp->Cancel) return STATUS_CANCELLED;
    if ((NT_SUCCESS(status) || status == STATUS_BUFFER_OVERFLOW) &&
        FlagOn(v->Vpb->RealDevice->Flags, DO_VERIFY_VOLUME)) {
        NTSTATUS same = F2Verify(v, v->Vpb);
        if (!NT_SUCCESS(same)) return same;
    }
    return status;
}

/* Cc acquires the stream around read-ahead on its worker threads, so a
 * purge waits for it. Cc can also do so while retiring a shared cache map.
 * Refusing the acquisition can defer CLOSE. */
static BOOLEAN AcquireCacheWork(PVOID context, BOOLEAN wait)
{
    F2_FCB *f = context;
    FsRtlEnterFileSystem();
    if (IoGetTopLevelIrp() || !ExAcquireResourceSharedLite(&f->Resource, wait)) {
        FsRtlExitFileSystem();
        return FALSE;
    }
    IoSetTopLevelIrp((PIRP)FSRTL_CACHE_TOP_LEVEL_IRP);
    return TRUE;
}

static VOID ReleaseCacheWork(PVOID context)
{
    F2_FCB *f = context;
    IoSetTopLevelIrp(NULL);
    ExReleaseResourceLite(&f->Resource);
    FsRtlExitFileSystem();
}

static BOOLEAN CanRead(const volatile F2_VCB *v, const volatile F2_CCB *c)
{
    return !c->Fcb->RangeLocked && !c->Cleaned && F2IsUsable(v);
}

static BOOLEAN CanReadFast(const volatile F2_VCB *v, const volatile F2_CCB *c)
{
    const volatile F2_FCB *f = c->Fcb;
    return !f->CacheDisabled && !f->CacheStarting && CanRead(v, c);
}

/* A failed write first disables the cache and then puts back the old sizes,
 * without the lock of the stream. Read them before looking at CacheDisabled,
 * so that nobody copies past the end of the cache map. */
CC_FILE_SIZES F2CacheSizes(const F2_FCB *f)
{
    CC_FILE_SIZES sizes;
    sizes.AllocationSize.QuadPart = ReadAcquire64(&f->Header.AllocationSize.QuadPart);
    sizes.FileSize.QuadPart = ReadAcquire64(&f->Header.FileSize.QuadPart);
    sizes.ValidDataLength = sizes.FileSize;
    return sizes;
}

/* CcCopyRead in steps, so that somebody can cancel a large request. */
static BOOLEAN CopyPages(PFILE_OBJECT file, LONGLONG offset, ULONG length, BOOLEAN wait, PUCHAR out,
                         const volatile BOOLEAN *cancel, PIO_STATUS_BLOCK result)
{
    ULONG done = 0;
    do {
        LARGE_INTEGER at;
        ULONG part = min(length - done, 1024u * 1024u);
        at.QuadPart = offset + done;
        if (!CcCopyRead(file, &at, part, wait, out + done, result)) return FALSE;
        if (!NT_SUCCESS(result->Status) || result->Information != part) return TRUE;
        done += part;
        result->Information = done;
    } while (done < length && !(cancel && *cancel));
    return TRUE;
}

/* Copy from the pages of the cache without Gate. Zero if that did not work, for
 * whatever reason. CLEANUP waits for CachedReads before it releases the cache
 * map. */
static ULONG CopyCached(const F2_VCB *v, PFILE_OBJECT file, LONGLONG offset, ULONG length, BOOLEAN wait,
                        PVOID buffer, const volatile BOOLEAN *cancel, PIO_STATUS_BLOCK iosb)
{
    F2_CCB *c = file->FsContext2;
    F2_FCB *f = c->Fcb;
    ULONG bytes = 0;
    BOOLEAN copied = FALSE;
    if (v->Writable && !ExAcquireResourceSharedLite(&f->Resource, wait)) return 0;
    if (ExAcquireRundownProtection(&c->CachedReads)) {
        LONGLONG size = F2CacheSizes(f).FileSize.QuadPart;
        if (offset < size) bytes = (ULONG)min(length, size - offset);
        if (bytes && file->PrivateCacheMap && CanReadFast(v, c)) {
            __try {
                copied = CopyPages(file, offset, bytes, wait, buffer, cancel, iosb);
            } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                        EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
                copied = FALSE;
            }
            copied = copied && NT_SUCCESS(iosb->Status) && iosb->Information == bytes && CanReadFast(v, c);
        }
        ExReleaseRundownProtection(&c->CachedReads);
    }
    if (v->Writable) ExReleaseResourceLite(&f->Resource);
    return copied ? bytes : 0;
}

/* Copy data that is already resident. Everything else takes the IRP path,
 * which can be cancelled while it waits and reports errors and end of file. */
static _Success_(return) FAST_IO_READ FastRead;
_Use_decl_annotations_
static BOOLEAN FastRead(PFILE_OBJECT file, PLARGE_INTEGER offset, ULONG length, BOOLEAN wait,
                        ULONG key, PVOID buffer, PIO_STATUS_BLOCK iosb, PDEVICE_OBJECT device)
{
    UNREFERENCED_PARAMETER(wait);
    UNREFERENCED_PARAMETER(key);
    F2_CCB *c = file->FsContext2;
    if (device == Control || !c || !file->PrivateCacheMap || !FlagOn(file->Flags, FO_CACHE_SUPPORTED) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || IoGetTopLevelIrp() ||
        !length || offset->QuadPart < 0) return FALSE;
    FsRtlEnterFileSystem();
    IoSetTopLevelIrp((PIRP)FSRTL_FAST_IO_TOP_LEVEL_IRP);
    ULONG bytes = CopyCached(device->DeviceExtension, file, offset->QuadPart, length, FALSE, buffer, NULL, iosb);
    IoSetTopLevelIrp(NULL);
    FsRtlExitFileSystem();
    if (bytes && FlagOn(file->Flags, FO_SYNCHRONOUS_IO))
        file->CurrentByteOffset.QuadPart = offset->QuadPart + bytes;
    return bytes != 0;
}

static FAST_IO_DISPATCH FastIo = {
    .SizeOfFastIoDispatch = sizeof(FastIo),
    .FastIoRead = FastRead
};

static CACHE_MANAGER_CALLBACKS CacheCallbacks = {
    AcquireCacheWork, ReleaseCacheWork, AcquireCacheWork, ReleaseCacheWork
};

/* Cc detects sequential reads itself and skips read-ahead on opens for
 * random access. Nothing is left for it to write later, see WriteMapped, but
 * do not turn that off with CcSetAdditionalCacheAttributes. Cc would treat
 * the cache map as one that was created that way, and Windows crashes when
 * a file of more than 2 MiB grows. */
VOID F2StartCache(F2_FCB *f, PFILE_OBJECT file, PCC_FILE_SIZES sizes)
{
    if (file->PrivateCacheMap) return;
    CcInitializeCacheMap(file, sizes, FALSE, &CacheCallbacks, f);
    CcSetReadAheadGranularity(file, F2_READ_AHEAD);
}

/* Cc can issue a paging IRP on this very stream. Never enter it with
 * Gate held or use the lower-read pin, which verification drains under
 * Gate. CLEANUP waits for the handle pin only after dropping Gate.
 *
 * Usually the cache holds nothing that the disk still has to get. A write
 * drops the pages that it changes, and the lock of the stream keeps others
 * from reading them in again before it is done. Once a program can change
 * the file through a mapping, all buffered requests have to use the same
 * pages instead, however small the file is. */
static BOOLEAN TryCachedRead(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp,
                             LONGLONG offset, OUTPUT *out, uint32_t *done, NTSTATUS *status)
{
    PFILE_OBJECT file = sp->FileObject;
    F2_FCB *f = c->Fcb;
    BOOLEAN lead = f->PagesLead;
    if (FlagOn(irp->Flags, IRP_PAGING_IO | IRP_NOCACHE) ||
        FlagOn(file->Flags, FO_NO_INTERMEDIATE_BUFFERING) ||
        (!lead && (!FlagOn(file->Flags, FO_CACHE_SUPPORTED) || f->CacheStarting)) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || f->CacheDisabled || !ExAcquireRundownProtection(&c->CachedReads))
        return FALSE;

    BOOLEAN initialize = !lead && file->PrivateCacheMap == NULL;
    if (initialize) f->CacheStarting = TRUE;
    ULONG length = 0;
    IO_STATUS_BLOCK result = {0};
    BOOLEAN copied = FALSE;
    ExReleaseResourceLite(&v->Gate);
    BOOLEAN start = lead && !file->PrivateCacheMap;
    if (start) ExAcquireResourceExclusiveLite(&f->Resource, TRUE);
    else if (v->Writable) ExAcquireResourceSharedLite(&f->Resource, TRUE);
    __try {
        __try {
            /* The size may have changed since Gate was released. A failed
             * write can change it again, so only look at it once. */
            CC_FILE_SIZES sizes = F2CacheSizes(f);
            if (start) {
                F2StartCache(f, file, &sizes);
                ExConvertExclusiveToSharedLite(&f->Resource);
            }
            if (offset >= sizes.FileSize.QuadPart) ExRaiseStatus(STATUS_END_OF_FILE);
            length = (ULONG)min(out->Length, sizes.FileSize.QuadPart - offset);
            if (ReadBooleanAcquire(&f->CacheDisabled)) __leave;
            if (initialize) F2StartCache(f, file, &sizes);
            copied = CopyPages(file, offset, length, TRUE, out->Data, &irp->Cancel, &result);
        } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                    EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            result.Status = GetExceptionCode();
        }
    } __finally {
        if (v->Writable) ExReleaseResourceLite(&f->Resource);
        F2AcquireGate(v);
        if (initialize) f->CacheStarting = FALSE;
        ExReleaseRundownProtection(&c->CachedReads);
    }
    /* Resource pressure may still allow a direct read. Paging reads also
     * decode and verify data next to the request. Read a damaged compressed
     * or fs-verity file directly, so that only errors in the requested range
     * count. Recheck the handle, media and cancellation before that. */
    if ((result.Status == STATUS_INSUFFICIENT_RESOURCES && !lead) ||
        (!NT_SUCCESS(result.Status) && (f->Node.verity || f->Node.cluster_pages))) {
        *status = F2CheckRequest(v, c, irp, sp, STATUS_SUCCESS);
        return !NT_SUCCESS(*status);
    }
    *status = F2CheckRequest(v, c, irp, sp, result.Status);
    if (!NT_SUCCESS(*status)) return TRUE;
    if (!copied || f->CacheDisabled) return FALSE;
    if (result.Information != length) *status = STATUS_DEVICE_DATA_ERROR;
    else *done = length;
    return TRUE;
}

/* Files that are too small for the Windows cache. */
static BOOLEAN TrySmallRead(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp,
                            LONGLONG offset, OUTPUT *out, uint32_t *done, NTSTATUS *status)
{
    const F2_NODE *node = &c->Fcb->Node;
    if (FlagOn(irp->Flags, IRP_PAGING_IO | IRP_NOCACHE) || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        FlagOn(sp->FileObject->Flags, FO_NO_INTERMEDIATE_BUFFERING | FO_CACHE_SUPPORTED) ||
        (node->inline_data && TracesInline()) || node->unsupported) return FALSE;
    BOOLEAN copied = F2TrySmallRead(v, node, c->Fcb->Verity, (uint64_t)offset, out->Data, out->Length, done, irp);
    /* Gate may have been released, even if the caller has to read again. */
    *status = F2CheckRequest(v, c, irp, sp, STATUS_SUCCESS);
    return copied || !NT_SUCCESS(*status);
}

/* Sign-extend the WDK's 32-bit sentinel. 0x00000000fffffffe is a real offset. */
static LONGLONG ReadOffset(PIO_STACK_LOCATION sp)
{
    LONGLONG offset = sp->Parameters.Read.ByteOffset.QuadPart;
    return offset == (LONG)FILE_USE_FILE_POINTER_POSITION && FlagOn(sp->FileObject->Flags, FO_SYNCHRONOUS_IO) ?
        sp->FileObject->CurrentByteOffset.QuadPart : offset;
}

/* Answer from memory without Gate. On a read-only volume, the name of a
 * handle and the snapshot of its inode never change. FALSE sends the request
 * down the normal path. */
static BOOLEAN AnswerFast(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, const OUTPUT *out,
                          PULONG_PTR written, NTSTATUS *status)
{
    PFILE_OBJECT file = sp->FileObject;
    F2_CCB *c = file ? file->FsContext2 : NULL;
    if (!c || c->Volume || v->Writable || irp->Cancel || KeGetCurrentIrql() != PASSIVE_LEVEL || TracesInline() || !F2IsUsable(v))
        return FALSE;
    if (sp->MajorFunction == IRP_MJ_QUERY_INFORMATION) {
        switch (sp->Parameters.QueryFile.FileInformationClass) {
        case FileBasicInformation:
        case FileStandardInformation:
        case FileStandardLinkInformation:
        case FileInternalInformation:
        case FilePositionInformation:
        case FileAttributeTagInformation:
        case FileNameInformation:
        case FileNormalizedNameInformation:
        case FileNetworkOpenInformation:
        case FileStatInformation:
            *status = F2QueryFile(v, irp, c, file, sp->Parameters.QueryFile.FileInformationClass,
                                  out->Data, out->Length, written);
            return TRUE;
        default:
            return FALSE; /* May need the parser. */
        }
    }
    const F2_NODE *node = &c->Fcb->Node;
    if (sp->MajorFunction != IRP_MJ_READ || node->kind != F2_FILE || !out->Length ||
        FlagOn(irp->Flags, IRP_PAGING_IO | IRP_NOCACHE) || !CanRead(v, c)) return FALSE;
    LONGLONG offset = ReadOffset(sp);
    if (offset < 0) return FALSE;
    if ((ULONGLONG)offset >= node->size) {
        *status = STATUS_END_OF_FILE;
        return TRUE;
    }
    uint32_t received;
    if (FlagOn(file->Flags, FO_NO_INTERMEDIATE_BUFFERING | FO_CACHE_SUPPORTED) ||
        !F2CopyContents(v, node, (uint64_t)offset, out->Data, out->Length, &received) ||
        irp->Cancel || !CanRead(v, c)) return FALSE;
    if (FlagOn(file->Flags, FO_SYNCHRONOUS_IO)) file->CurrentByteOffset.QuadPart = offset + received;
    *written = received;
    *status = STATUS_SUCCESS;
    return TRUE;
}

/* Read plain contents next to other requests, from the cache without Gate and
 * from the disk with a short look at the volume. FALSE sends the request down
 * the normal path. */
static BOOLEAN ReadBeside(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, const OUTPUT *out, PULONG_PTR written)
{
    PFILE_OBJECT file = sp->FileObject;
    F2_CCB *c = file ? file->FsContext2 : NULL;
    BOOLEAN paging = BooleanFlagOn(irp->Flags, IRP_PAGING_IO);
    if (sp->MajorFunction != IRP_MJ_READ || !c || c->Volume || c->Fcb->Node.kind != F2_FILE || !out->Length ||
        irp->Cancel || !(paging ? F2IsUsable(v) : CanRead(v, c))) return FALSE;
    LONGLONG offset = ReadOffset(sp);
    if (offset < 0) return FALSE;
    uint32_t received = 0;
    if (paging || FlagOn(irp->Flags, IRP_NOCACHE) || FlagOn(file->Flags, FO_NO_INTERMEDIATE_BUFFERING)) {
        /* Unbuffered requests and those of the cache itself. */
        if (!F2ReadShared(v, c->Fcb, (uint64_t)offset, out->Data, out->Mdl, out->Length, &received, irp)) return FALSE;
    } else {
        IO_STATUS_BLOCK result;
        if (!file->PrivateCacheMap || KeGetCurrentIrql() != PASSIVE_LEVEL) return FALSE;
        v->LastUse = KeQueryInterruptTime();
        received = CopyCached(v, file, offset, out->Length, TRUE, out->Data, &irp->Cancel, &result);
        if (!received) return FALSE;
    }
    if (irp->Cancel || (!paging && !CanRead(v, c))) return FALSE;
    if (paging && received < out->Length)
        RtlZeroMemory((PUCHAR)out->Data + received, out->Length - received);
    if (!paging && FlagOn(file->Flags, FO_SYNCHRONOUS_IO)) file->CurrentByteOffset.QuadPart = offset + received;
    *written = received;
    return TRUE;
}

static NTSTATUS ReadFileData(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp,
                             OUTPUT *out, PULONG_PTR written)
{
    BOOLEAN paging = BooleanFlagOn(irp->Flags, IRP_PAGING_IO);
    if (c->Volume) return STATUS_ACCESS_DENIED; /* never expose raw sectors */
    if (c->Fcb->Node.kind == F2_SYMLINK) return STATUS_INVALID_DEVICE_REQUEST;
    if (c->Fcb->Node.kind != F2_FILE) return STATUS_FILE_IS_A_DIRECTORY;
    if (out->Length == 0) return STATUS_SUCCESS;
    LONGLONG offset = ReadOffset(sp);
    if (offset < 0) return STATUS_INVALID_PARAMETER;
    if (paging) InterlockedIncrement(&c->Fcb->PageReads);
    if (c->Fcb->Gone) return STATUS_FILE_DELETED;
    if ((ULONGLONG)offset >= c->Fcb->Node.size) return STATUS_END_OF_FILE;
    if (!paging && c->Fcb->Locks) {
        LARGE_INTEGER start, length;
        start.QuadPart = offset;
        length.QuadPart = out->Length;
        if (!FsRtlFastCheckLockForRead(c->Fcb->Locks, &start, &length, sp->Parameters.Read.Key,
                                       sp->FileObject, IoGetRequestorProcess(irp)))
            return STATUS_FILE_LOCK_CONFLICT;
    }
    /* Unbuffered requests read the volume, so everything that programs changed
     * in memory has to be there first. */
    if (!paging && c->Fcb->PagesLead && (FlagOn(irp->Flags, IRP_NOCACHE) ||
        FlagOn(sp->FileObject->Flags, FO_NO_INTERMEDIATE_BUFFERING)) && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        NTSTATUS flushed = F2CheckRequest(v, c, irp, sp, F2WritePages(v, c->Fcb, offset, out->Length));
        if (!NT_SUCCESS(flushed)) return flushed;
        if ((ULONGLONG)offset >= c->Fcb->Node.size) return STATUS_END_OF_FILE;
    }
    uint32_t received = 0;
    /* Leave an outstanding lower-device read alone until its completion
     * routine releases our bounce buffer. Poll between logical blocks. */
    NTSTATUS status;
    if (TryCachedRead(v, c, irp, sp, offset, out, &received, &status)) {
        if (!NT_SUCCESS(status)) return status;
    } else if (TrySmallRead(v, c, irp, sp, offset, out, &received, &status)) {
        if (!NT_SUCCESS(status)) return status;
    } else if (F2TryPrivateRead(v, &c->Fcb->Node, (uint64_t)offset, out->Data, out->Mdl, out->Length,
                                &received, irp, &status)) {
        status = F2CheckRequest(v, c, irp, sp, status);
        if (!NT_SUCCESS(status)) return status;
    } else {
        int rc;
        ULONG before = v->Io.Requests;
        BOOLEAN hit = FALSE;
        if (c->Fcb->Node.verity)
            rc = f2_read_verified(&v->Fs, &c->Fcb->Node, c->Fcb->Verity, (uint64_t)offset,
                                  out->Data, out->Length, &received, &irp->Cancel);
        else if (!irp->Cancel && KeGetCurrentIrql() == PASSIVE_LEVEL &&
                 F2TryInlineRead(v, &c->Fcb->Node, (uint64_t)offset, out->Data, out->Length,
                                 &received, irp->Flags, sp->FileObject->Flags)) {
            hit = TRUE;
            rc = F2_OK;
        } else {
            const F2_DIRECT *direct = KeGetCurrentIrql() == PASSIVE_LEVEL ?
                F2ListedBlocks(v, &c->Fcb->Node, irp->Flags, sp->FileObject->Flags) : NULL;
            rc = f2_read_listed(&v->Fs, &c->Fcb->Node, (uint64_t)offset, out->Data,
                                out->Length, &received, &irp->Cancel, direct);
        }
        status = rc == F2_OK ? STATUS_SUCCESS : F2Status(v, rc);
        if (c->Fcb->Node.inline_data)
            TraceInline(v, c, irp, sp, hit ? L"hit" : L"parser", before, status);
        if (rc != F2_OK) return status;
    }
    if (irp->Cancel) return STATUS_CANCELLED;
    if (paging && received < out->Length)
        RtlZeroMemory((PUCHAR)out->Data + received, out->Length - received);
    if (!paging && FlagOn(sp->FileObject->Flags, FO_SYNCHRONOUS_IO))
        sp->FileObject->CurrentByteOffset.QuadPart = offset + received;
    *written = received;
    return STATUS_SUCCESS;
}

static NTSTATUS SetInformation(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp)
{
    if (sp->Parameters.SetFile.FileInformationClass != FilePositionInformation)
        return F2SetInformation(v, c, irp, sp);
    PFILE_POSITION_INFORMATION position = irp->AssociatedIrp.SystemBuffer;
    if (!position || sp->Parameters.SetFile.Length < sizeof(*position))
        return STATUS_INFO_LENGTH_MISMATCH;
    if (position->CurrentByteOffset.QuadPart < 0) return STATUS_INVALID_PARAMETER;
    sp->FileObject->CurrentByteOffset = position->CurrentByteOffset;
    return STATUS_SUCCESS;
}

static BOOLEAN CanLockVolume(PIRP irp)
{
    if (irp->RequestorMode == UserMode &&
        (irp->Tail.Overlay.Thread != PsGetCurrentThread() ||
         IoGetRequestorProcess(irp) != PsGetCurrentProcess()))
        return FALSE;
    return SeSinglePrivilegeCheck(SeExports->SeManageVolumePrivilege, irp->RequestorMode);
}

/* Called with Gate held. Only an authorized live volume handle can ask
 * other components to release references. Revalidate after notification. */
static ULONG VolumeEvent(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp)
{
    PFILE_OBJECT file = sp->FileObject;
    if (!file || v->Removing || v->Dismounted || v->Retiring) return 0;
    if (sp->MajorFunction == IRP_MJ_CLEANUP && file == v->LockOwner)
        return FSRTL_VOLUME_UNLOCK;
    if (sp->MajorFunction != IRP_MJ_FILE_SYSTEM_CONTROL || irp->Cancel ||
        (sp->MinorFunction != IRP_MN_USER_FS_REQUEST && sp->MinorFunction != IRP_MN_KERNEL_CALL))
        return 0;
    F2_CCB *c = file->FsContext2;
    if (!c || c->Cleaned || !c->Volume) return 0;
    switch (sp->Parameters.FileSystemControl.FsControlCode) {
    case FSCTL_LOCK_VOLUME:
        return !v->LockOwner && CanLockVolume(irp) ? FSRTL_VOLUME_LOCK : 0;
    case FSCTL_DISMOUNT_VOLUME:
        return !v->DismountPending && v->LockOwner == file ? FSRTL_VOLUME_DISMOUNT : 0;
    case FSCTL_UNLOCK_VOLUME:
        return v->LockOwner == file ? FSRTL_VOLUME_UNLOCK : 0;
    default: return 0;
    }
}

static NTSTATUS FileSystemControl(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp,
                                  OUTPUT *out, PULONG_PTR written)
{
    if (sp->MinorFunction != IRP_MN_USER_FS_REQUEST && sp->MinorFunction != IRP_MN_KERNEL_CALL)
        return STATUS_INVALID_DEVICE_REQUEST;
    ULONG code = sp->Parameters.FileSystemControl.FsControlCode;
    ULONG size = sp->Parameters.FileSystemControl.OutputBufferLength;
    if (code == FSCTL_QUERY_ALLOCATED_RANGES) {
        if (!c || c->Volume || c->Fcb->Node.kind != F2_FILE) return STATUS_INVALID_PARAMETER;
        uint32_t count = 0;
        NTSTATUS status = F2ScanAllocation(v, &c->Fcb->Node, (uint64_t)out->Range.FileOffset.QuadPart,
            (uint64_t)out->Range.Length.QuadPart, out->Data, out->Length / sizeof(F2_RANGE), &count, NULL, NULL, irp);
        status = F2CheckRequest(v, c, irp, sp, status);
        if (NT_SUCCESS(status) || status == STATUS_BUFFER_OVERFLOW) *written = count * sizeof(F2_RANGE);
        return status;
    }
    if (code == FSCTL_GET_RETRIEVAL_POINTERS || code == FSCTL_GET_RETRIEVAL_POINTER_COUNT) {
        if (!c || c->Volume || c->Fcb->Node.kind != F2_FILE) return STATUS_INVALID_PARAMETER;
        BOOLEAN onlyCount = code == FSCTL_GET_RETRIEVAL_POINTER_COUNT;
        const ULONG header = FIELD_OFFSET(RETRIEVAL_POINTERS_BUFFER, Extents);
        uint64_t start = (uint64_t)out->Vcn.StartingVcn.QuadPart;
        uint32_t count = 0;
        NTSTATUS status = F2ScanAllocation(v, &c->Fcb->Node, 0, c->Fcb->Node.size,
            onlyCount ? NULL : (PUCHAR)out->Data + header,
            onlyCount ? 0 : (out->Length - header) / sizeof(F2_EXTENT),
            &count, NULL, &start, irp);
        status = F2CheckRequest(v, c, irp, sp, status);
        if (NT_SUCCESS(status) || status == STATUS_BUFFER_OVERFLOW) {
            if (!count) return STATUS_END_OF_FILE;
            if (onlyCount) {
                C_ASSERT(sizeof(RETRIEVAL_POINTER_COUNT) == sizeof(count));
                RtlCopyMemory(out->Data, &count, sizeof(count));
                *written = sizeof(count);
                return STATUS_SUCCESS;
            }
            /* Include zeroed alignment padding. The output can be unaligned. */
            RETRIEVAL_POINTERS_BUFFER result;
            RtlZeroMemory(&result, sizeof(result));
            result.ExtentCount = count;
            result.StartingVcn.QuadPart = (LONGLONG)start;
            RtlCopyMemory(out->Data, &result, header);
            *written = header + count * sizeof(F2_EXTENT);
        }
        return status;
    }
    if (code == FSCTL_GET_RETRIEVAL_POINTER_BASE) {
        if (!c || !c->Volume) return STATUS_INVALID_PARAMETER;
        if (!CanLockVolume(irp)) return STATUS_ACCESS_DENIED;
        if (!irp->AssociatedIrp.SystemBuffer || size < sizeof(RETRIEVAL_POINTER_BASE))
            return STATUS_BUFFER_TOO_SMALL;
        /* F2FS data addresses are already relative to volume block zero. */
        RtlZeroMemory(irp->AssociatedIrp.SystemBuffer, sizeof(RETRIEVAL_POINTER_BASE));
        *written = sizeof(RETRIEVAL_POINTER_BASE);
        return STATUS_SUCCESS;
    }
    if (code == FSCTL_GET_REPARSE_POINT)
        return F2GetReparse(c, irp->AssociatedIrp.SystemBuffer, size, written);
    if (code == FSCTL_SET_REPARSE_POINT) return F2SetReparse(v, c, irp, sp);
    if (code == FSCTL_SET_SPARSE && c && !c->Volume && c->Fcb->Node.kind == F2_FILE)
        return v->Writable ? STATUS_SUCCESS : STATUS_MEDIA_WRITE_PROTECTED; /* Every file can have holes. */
    if (code == FSCTL_GET_COMPRESSION) {
        if (size < sizeof(USHORT) || !irp->AssociatedIrp.SystemBuffer) return STATUS_BUFFER_TOO_SMALL;
        *(PUSHORT)irp->AssociatedIrp.SystemBuffer = COMPRESSION_FORMAT_NONE;
        *written = sizeof(USHORT);
        return STATUS_SUCCESS;
    }
    if (code == FSCTL_IS_VOLUME_DIRTY) {
        if (!c || !c->Volume || !irp->AssociatedIrp.SystemBuffer) return STATUS_INVALID_PARAMETER;
        if (size < sizeof(ULONG)) return STATUS_INVALID_USER_BUFFER;
        *(PULONG)irp->AssociatedIrp.SystemBuffer = f2_volume_dirty(&v->Fs) ? VOLUME_IS_DIRTY : 0;
        *written = sizeof(ULONG);
        return STATUS_SUCCESS;
    }
    if (!c || !c->Volume) return STATUS_INVALID_DEVICE_REQUEST;
    switch (code) {
    case FSCTL_IS_VOLUME_MOUNTED: return STATUS_SUCCESS;
    case FSCTL_LOCK_VOLUME:
        if (!CanLockVolume(irp)) return STATUS_PRIVILEGE_NOT_HELD;
        F2PurgeIdleStreams(v, 1);
        if (v->Purging || v->Dismounted || v->Removing || c->Cleaned || irp->Cancel)
            return STATUS_ACCESS_DENIED;
        F2Trace(v, L"lock", c, IoGetRequestorProcessId(irp));
        /* A cleaned file object can still carry a mapped section. Never
         * treat CLEANUP alone as permission for an exclusive lock. */
        if (v->ActiveOpens != 1 || v->FileObjects != 1 || v->LockOwner)
            return STATUS_ACCESS_DENIED;
        /* The owner may dismount the volume or change it by itself. */
        if (!NT_SUCCESS(F2CommitLast(v))) return STATUS_IO_DEVICE_ERROR;
        {
            KIRQL saved;
            IoAcquireVpbSpinLock(&saved);
            v->LockOwner = sp->FileObject;
            SetFlag(v->Vpb->Flags, VPB_LOCKED);
            IoReleaseVpbSpinLock(saved);
        }
        return STATUS_SUCCESS;
    case FSCTL_UNLOCK_VOLUME:
        if (v->LockOwner != sp->FileObject) return STATUS_NOT_LOCKED;
        F2Unlock(v);
        return STATUS_SUCCESS;
    case FSCTL_DISMOUNT_VOLUME:
        if (v->LockOwner != sp->FileObject || v->FileObjects != 1) {
            /* Windows asks this before it takes a disk offline, and does so
             * whatever the answer is. */
            (void)F2WriteAllPages(v, NULL);
            if (!v->Dismounted && !v->Removing) (void)F2Commit(v);
            return STATUS_ACCESS_DENIED;
        }
        /* The exclusive owner must be able to unlock after dismount.
         * Do not publish a replacement VPB while that lock is held. */
        v->DismountPending = TRUE;
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

/* Allow only information requests. In particular, never pass arbitrary
 * IOCTLs, filesystem writes or volume mutations to the underlying disk. */
static NTSTATUS DeviceControl(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp,
                              PULONG_PTR written)
{
    if (!c || !c->Volume) return STATUS_INVALID_DEVICE_REQUEST;
    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_DISK_IS_WRITABLE: return v->Writable ? STATUS_SUCCESS : STATUS_MEDIA_WRITE_PROTECTED;
    case IOCTL_DISK_GET_LENGTH_INFO:
    case IOCTL_DISK_GET_DRIVE_GEOMETRY:
    case IOCTL_DISK_GET_DRIVE_GEOMETRY_EX:
    case IOCTL_DISK_GET_PARTITION_INFO_EX:
    case IOCTL_DISK_GET_DISK_ATTRIBUTES:
    case IOCTL_STORAGE_GET_DEVICE_NUMBER:
    case IOCTL_STORAGE_GET_DEVICE_NUMBER_EX:
    case IOCTL_STORAGE_QUERY_PROPERTY:
    case IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS:
    case IOCTL_VOLUME_IS_CLUSTERED:
    case IOCTL_VOLUME_IS_DYNAMIC:
    case IOCTL_VOLUME_IS_CSV:
    case IOCTL_MOUNTDEV_QUERY_DEVICE_NAME:
        if (!IoForwardIrpSynchronously(v->Target, irp)) return STATUS_IO_DEVICE_ERROR;
        *written = irp->IoStatus.Information;
        return irp->IoStatus.Status;
    default: return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static NTSTATUS Pnp(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, PULONG_PTR written)
{
    UCHAR minor = sp->MinorFunction;
    F2Trace(v, L"pnp", NULL, minor);
    if (minor == IRP_MN_QUERY_REMOVE_DEVICE) {
        F2PurgeIdleStreams(v, 0);
        if (v->FileObjects || v->Purging || v->Dismounted || v->Removing) return STATUS_DEVICE_BUSY;
        if (!NT_SUCCESS(F2CommitLast(v))) return STATUS_DEVICE_BUSY;
        v->Removing = TRUE;
    }
    if (minor == IRP_MN_CANCEL_REMOVE_DEVICE) v->Removing = FALSE;
    BOOLEAN removing = (BOOLEAN)(minor == IRP_MN_REMOVE_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL);
    if (removing) {
        v->Removing = TRUE;
        /* No lower read may still be in flight when removal is forwarded. */
        F2DrainReads(v);
    }
    NTSTATUS status = STATUS_IO_DEVICE_ERROR;
    if (IoForwardIrpSynchronously(v->Target, irp)) {
        status = irp->IoStatus.Status;
        *written = irp->IoStatus.Information;
    }
    if (removing) F2Detach(v);
    if (minor == IRP_MN_QUERY_REMOVE_DEVICE) {
        if (NT_SUCCESS(status)) F2Detach(v);
        else v->Removing = FALSE;
    }
    return status;
}

static NTSTATUS LockControl(F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, PBOOLEAN transferred)
{
    F2_FCB *f = c->Fcb;
    if (c->Volume || f->Node.kind != F2_FILE) return STATUS_INVALID_PARAMETER;
    if (!FlagOn(c->Access, FILE_READ_DATA | FILE_WRITE_DATA)) return STATUS_ACCESS_DENIED;
    switch (sp->MinorFunction) {
    case IRP_MN_LOCK:
        if (!f->Locks) {
            f->Locks = FsRtlAllocateFileLock(NULL, NULL);
            if (!f->Locks) return STATUS_INSUFFICIENT_RESOURCES;
        }
        f->RangeLocked = TRUE; /* Before the lock can be granted. */
        break;
    case IRP_MN_UNLOCK_SINGLE:
    case IRP_MN_UNLOCK_ALL:
    case IRP_MN_UNLOCK_ALL_BY_KEY:
        if (!f->Locks) return STATUS_RANGE_NOT_LOCKED;
        break;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    /* FsRtl owns completion, including errors and cancellable waiters.
     * Neither the IRP nor its stack location may be touched on return. */
    NTSTATUS status = FsRtlProcessFileLock(f->Locks, irp, NULL);
    F2UpdateRangeLocked(f);
    *transferred = TRUE;
    return status;
}

/* On a read-only volume the request stays pending until the handle closes.
 * Programs would treat a refusal as a broken directory. */
static NTSTATUS WatchDirectory(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, PBOOLEAN transferred)
{
    if (c->Volume || c->Fcb->Node.kind != F2_DIR) return STATUS_INVALID_PARAMETER;
    FsRtlNotifyFullChangeDirectory(v->NotifySync, &v->Notify, c, (PSTRING)&c->Name,
        BooleanFlagOn(sp->Flags, SL_WATCH_TREE), FALSE, sp->Parameters.NotifyDirectory.CompletionFilter,
        irp, NULL, NULL);
    *transferred = TRUE;
    return STATUS_PENDING;
}

/* Windows itself wants the volume to be on the disk. */
static BOOLEAN IsSystemFlush(PIRP irp, PIO_STACK_LOCATION sp)
{
    F2_CCB *c = sp->FileObject ? sp->FileObject->FsContext2 : NULL;
    return irp->RequestorMode == KernelMode && c && c->Volume;
}

/* Whether this request waits for the end of a sleep. It is called with Gate
 * held. Before Windows shuts down, it opens and flushes every volume itself
 * during such a sleep, which must not wait for anything. */
static BOOLEAN MayChange(PIRP irp, PIO_STACK_LOCATION sp)
{
    F2_CCB *c = sp->FileObject ? sp->FileObject->FsContext2 : NULL;
    F2_FCB *f = sp->FileObject ? sp->FileObject->FsContext : NULL;
    switch (sp->MajorFunction) {
    case IRP_MJ_WRITE: return !FlagOn(irp->Flags, IRP_PAGING_IO) || (f && f->PagesLead);
    case IRP_MJ_FLUSH_BUFFERS: return !IsSystemFlush(irp, sp);
    case IRP_MJ_SET_EA:
    case IRP_MJ_SET_VOLUME_INFORMATION: return TRUE;
    case IRP_MJ_SET_INFORMATION: return sp->Parameters.SetFile.FileInformationClass != FilePositionInformation;
    case IRP_MJ_CREATE: return sp->Parameters.Create.Options >> 24 != FILE_OPEN;
    case IRP_MJ_CLEANUP: return c && !c->Volume && c->Fcb && (c->DeleteOnClose || c->Fcb->DeletePending);
    case IRP_MJ_FILE_SYSTEM_CONTROL:
        if (sp->MinorFunction != IRP_MN_USER_FS_REQUEST && sp->MinorFunction != IRP_MN_KERNEL_CALL) return FALSE;
        switch (sp->Parameters.FileSystemControl.FsControlCode) {
        case FSCTL_LOCK_VOLUME:
        case FSCTL_DISMOUNT_VOLUME:
        case FSCTL_SET_REPARSE_POINT: return TRUE;
        default: return FALSE;
        }
    default: return FALSE;
    }
}

/* Whether what a program has changed must be on the disk before this ends. */
static BOOLEAN IsSaving(const F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp)
{
    PFILE_OBJECT file = sp->FileObject;
    const F2_CCB *c = file ? file->FsContext2 : NULL;
    if (!v->Writable || !c || c->Volume || KeGetCurrentIrql() != PASSIVE_LEVEL) return FALSE;
    return sp->MajorFunction == IRP_MJ_FLUSH_BUFFERS ||
        (sp->MajorFunction == IRP_MJ_WRITE && !FlagOn(irp->Flags, IRP_PAGING_IO) && FlagOn(file->Flags, FO_WRITE_THROUGH));
}

static NTSTATUS VolumeRequest(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp,
                              OUTPUT *out, PULONG_PTR written, PBOOLEAN transferred)
{
    UCHAR op = sp->MajorFunction;
    PFILE_OBJECT file = sp->FileObject;
    /* Windows opens every volume itself, without a name, when it prefetches a program. */
    if ((op == IRP_MJ_CREATE && (file->FileName.Length || file->RelatedFileObject)) || op == IRP_MJ_READ ||
        op == IRP_MJ_WRITE || op == IRP_MJ_SET_INFORMATION || op == IRP_MJ_DIRECTORY_CONTROL)
        v->LastUse = KeQueryInterruptTime();
    if (op == IRP_MJ_SHUTDOWN || op == IRP_MJ_FLUSH_BUFFERS) {
        if (v->Dismounted || v->DismountPending || v->Removing || v->Retiring) {
            BOOLEAN lost = v->Lost || (v->Writer && f2_is_changed(v->Writer, 0));
            return lost && op == IRP_MJ_FLUSH_BUFFERS && !IsSystemFlush(irp, sp) ? STATUS_VOLUME_DISMOUNTED : STATUS_SUCCESS;
        }
        /* Everything was committed when Windows announced it, see MayChange. */
        if (op == IRP_MJ_FLUSH_BUFFERS && IsSystemFlush(irp, sp) && F2IsAsleep(v)) return STATUS_SUCCESS;
        F2_CCB *flushed = file ? file->FsContext2 : NULL;
        NTSTATUS pages = flushed && KeGetCurrentIrql() == PASSIVE_LEVEL ?
            F2WriteAllPages(v, flushed->Volume ? NULL : flushed->Fcb) : STATUS_SUCCESS;
        if (v->Dismounted || v->Removing) return STATUS_VOLUME_DISMOUNTED;
        if (out->Saving && v->Writer && !v->Stopping && NT_SUCCESS(pages)) return F2FlushFile(v, flushed, &out->Save);
        NTSTATUS status = F2Commit(v);
        if (!NT_SUCCESS(pages)) return pages;
        /* A write can fail long after its request. Do not call it safe. */
        return NT_SUCCESS(status) && v->Writable && !v->Writer ? STATUS_IO_DEVICE_ERROR : status;
    }
    if (op == IRP_MJ_PNP) return Pnp(v, irp, sp, written);
    if (v->Retiring) return STATUS_DELETE_PENDING;
    if (v->DismountPending) {
        if (op == IRP_MJ_CREATE) return STATUS_ACCESS_DENIED;
        if (op == IRP_MJ_FILE_SYSTEM_CONTROL && file && file == v->LockOwner &&
            (sp->MinorFunction == IRP_MN_USER_FS_REQUEST || sp->MinorFunction == IRP_MN_KERNEL_CALL) &&
            sp->Parameters.FileSystemControl.FsControlCode == FSCTL_UNLOCK_VOLUME) {
            F2Unlock(v);
            return STATUS_SUCCESS;
        }
        return STATUS_VOLUME_DISMOUNTED;
    }
    if (op == IRP_MJ_FILE_SYSTEM_CONTROL && sp->MinorFunction == IRP_MN_VERIFY_VOLUME)
        return F2Verify(v, sp->Parameters.VerifyVolume.Vpb);
    NTSTATUS usable = v->Dismounted || v->Removing ? STATUS_VOLUME_DISMOUNTED : STATUS_SUCCESS;
    if (NT_SUCCESS(usable) && FlagOn(v->Vpb->RealDevice->Flags, DO_VERIFY_VOLUME)) usable = F2Verify(v, v->Vpb);
    if (!NT_SUCCESS(usable)) {
        /* The disk can be mounted again. Let Windows do that and repeat the
         * request, unless it starts at a file of the old volume. */
        if (op != IRP_MJ_CREATE || !file || file->RelatedFileObject || !v->Dismounted || v->Removing) return usable;
        *written = IO_REMOUNT;
        return STATUS_REPARSE;
    }
    if (irp->Cancel) return STATUS_CANCELLED;
    if (op == IRP_MJ_CREATE) {
        if (!file || !sp->Parameters.Create.SecurityContext) return STATUS_INVALID_PARAMETER;
        ULONG before = v->Io.Requests;
        NTSTATUS status = F2Open(v, irp, sp, written);
        if (NT_SUCCESS(status)) {
            F2Trace(v, L"open", file->FsContext2, IoGetRequestorProcessId(irp));
            F2_CCB *opened = file->FsContext2;
            if (opened->Fcb->Node.kind == F2_FILE && opened->Fcb->Node.inline_data)
                TraceInline(v, opened, irp, sp, L"open", before, status);
        }
        return status;
    }
    if (op == IRP_MJ_QUERY_VOLUME_INFORMATION)
        return F2QueryVolume(v, sp->Parameters.QueryVolume.FsInformationClass,
                             out->Data, out->Length, written);
    F2_CCB *c = file ? file->FsContext2 : NULL;
    /* A running program or a mapped file outlives its handle. Windows still
     * asks for its name, and the CCB keeps that until CLOSE. */
    if (!c || (c->Cleaned && !FlagOn(irp->Flags, IRP_PAGING_IO) && op != IRP_MJ_QUERY_INFORMATION))
        return STATUS_FILE_CLOSED;
    ULONG before = v->Io.Requests;
    switch (op) {
    case IRP_MJ_LOCK_CONTROL:
        return LockControl(c, irp, sp, transferred);
    case IRP_MJ_READ: {
        NTSTATUS status = ReadFileData(v, c, irp, sp, out, written);
        if (status != STATUS_VERIFY_REQUIRED) return status;
        /* Recheck identity with this volume's private override reads. Never
         * call back into the mount manager while holding the volume gate. */
        status = F2Verify(v, v->Vpb);
        return NT_SUCCESS(status) ? ReadFileData(v, c, irp, sp, out, written) : status;
    }
    case IRP_MJ_DIRECTORY_CONTROL:
        if (sp->MinorFunction == IRP_MN_NOTIFY_CHANGE_DIRECTORY)
            return WatchDirectory(v, c, irp, sp, transferred);
        return F2QueryDirectory(v, c, sp, out->Data, out->Length, written);
    case IRP_MJ_QUERY_INFORMATION: {
        /* GetCompressedFileSize asks for occupied blocks. Keep the stream
         * header's allocation bound large enough for mapped reads at EOF. */
        if (sp->Parameters.QueryFile.FileInformationClass == FileCompressionInformation &&
            !c->Volume && (c->Fcb->Node.sparse || c->Fcb->Node.cluster_pages)) {
            if (out->Length < sizeof(FILE_COMPRESSION_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
            uint64_t bytes;
            NTSTATUS measured = F2ScanAllocation(v, &c->Fcb->Node, 0, c->Fcb->Node.size,
                                                 NULL, 0, NULL, &bytes, NULL, irp);
            measured = F2CheckRequest(v, c, irp, sp, measured);
            if (!NT_SUCCESS(measured)) return measured;
            PFILE_COMPRESSION_INFORMATION info = out->Data;
            RtlZeroMemory(info, sizeof(*info));
            info->CompressedFileSize.QuadPart = (LONGLONG)bytes;
            *written = sizeof(*info);
            return STATUS_SUCCESS;
        }
        NTSTATUS status = F2QueryFile(v, irp, c, file, sp->Parameters.QueryFile.FileInformationClass,
                                      out->Data, out->Length, written);
        if (c->Fcb->Node.kind == F2_FILE && c->Fcb->Node.inline_data)
            TraceInline(v, c, irp, sp, L"info", before, status);
        return status;
    }
    case IRP_MJ_SET_INFORMATION:
        return SetInformation(v, c, irp, sp);
    case IRP_MJ_DEVICE_CONTROL:
        return DeviceControl(v, c, irp, sp, written);
    case IRP_MJ_FILE_SYSTEM_CONTROL:
        return FileSystemControl(v, c, irp, sp, out, written);
    case IRP_MJ_WRITE:
        return F2WriteFile(v, c, irp, sp, out->Data, out->Length, written, &out->Save);
    case IRP_MJ_SET_VOLUME_INFORMATION:
        if (sp->Parameters.SetVolume.FsInformationClass == FileFsLabelInformation)
            return F2SetLabel(v, sp, irp->AssociatedIrp.SystemBuffer);
        /* fall through */
    case IRP_MJ_SET_SECURITY:
    case IRP_MJ_SET_QUOTA:
        return v->Writable ? STATUS_INVALID_DEVICE_REQUEST : STATUS_MEDIA_WRITE_PROTECTED;
    case IRP_MJ_SET_EA:
        return F2SetEa(v, c, sp, out->EaList, written);
    case IRP_MJ_QUERY_EA: {
        NTSTATUS status = F2QueryEa(v, c, sp->Flags, sp->Parameters.QueryEa.EaIndex, out->EaList,
                                    sp->Parameters.QueryEa.EaListLength, out->Data, out->Length, written);
        if (c->Fcb->Node.kind == F2_FILE && c->Fcb->Node.inline_data)
            TraceInline(v, c, irp, sp, L"ea", before, status);
        return status;
    }
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

/* Takes over the locked buffer, if there is one. */
static NTSTATUS DispatchVolume(PDEVICE_OBJECT device, PIRP irp, PIO_STACK_LOCATION sp, PMDL locked,
                               PULONG_PTR written, PBOOLEAN transferred)
{
    F2_VCB *v = device->DeviceExtension;
    OUTPUT out = { .Owned = locked };
    /* The file object of every request but CREATE keeps the volume. */
    if (!ExAcquireRundownProtection(&v->Lifetime)) {
        NT_ASSERT(!locked);
        return STATUS_DELETE_PENDING;
    }
    F2_SAVE wait;
    F2_SAVE_ROLE role = F2SaveNothing;
    BOOLEAN pend = FALSE;
    LARGE_INTEGER position = {0};
    NTSTATUS status = MapOutput(irp, sp, &out);
    if (NT_SUCCESS(status) && !AnswerFast(v, irp, sp, &out, written, &status) &&
        !ReadBeside(v, irp, sp, &out, written)) {
        out.Saving = IsSaving(v, irp, sp);
        if (out.Saving) {
            InterlockedIncrement(&v->SavesInside);
            /* The program goes on while such a request waits for the disk. */
            pend = !IoIsOperationSynchronous(irp) && IoGetTopLevelIrp() == irp;
            position = sp->FileObject->CurrentByteOffset;
        }
        F2AcquireGate(v);
        if (v->Asleep && MayChange(irp, sp)) F2AwaitChanges(v);
        ULONG event = VolumeEvent(v, irp, sp);
        if (event == FSRTL_VOLUME_LOCK || event == FSRTL_VOLUME_DISMOUNT) {
            /* Listeners may close files synchronously. Never call them
             * with Gate held. Lifetime remains acquired throughout. */
            ExReleaseResourceLite(&v->Gate);
            (void)FsRtlNotifyVolumeEvent(sp->FileObject, event);
            F2AcquireGate(v);
            F2AwaitChanges(v);
        }
        PSECTION_OBJECT_POINTERS sections = NULL;
        F2_CCB *cleanup = NULL;
        F2_CLOSED closed = {0};
        __try {
            if (sp->MajorFunction == IRP_MJ_CLEANUP || sp->MajorFunction == IRP_MJ_CLOSE) {
                F2_CCB *handle = sp->FileObject->FsContext2;
                if (sp->MajorFunction == IRP_MJ_CLEANUP && handle && !handle->Cleaned &&
                    !handle->Volume && handle->Fcb->Node.kind == F2_FILE) {
                    cleanup = handle;
                    InterlockedIncrement(&v->CacheCleanups);
                }
                sections = F2ReleaseFile(v, sp->FileObject, IoGetRequestorProcess(irp),
                                         sp->MajorFunction == IRP_MJ_CLOSE ? &closed : NULL);
                if (sp->MajorFunction == IRP_MJ_CLEANUP && handle && !handle->Volume && v->Writable)
                    F2FinishDelete(v, handle);
                status = STATUS_SUCCESS;
            } else {
                status = VolumeRequest(v, irp, sp, &out, written, transferred);
            }
        } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ?
                    EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            status = GetExceptionCode();
            *written = 0;
            /* It can come from a call that was made without Gate. */
            if (!ExIsResourceAcquiredExclusiveLite(&v->Gate)) F2AcquireGate(v);
        }
        /* A paging request may already hold a stream that this would lock. */
        if (sp->MajorFunction != IRP_MJ_CLEANUP && sp->MajorFunction != IRP_MJ_CLOSE &&
            !FlagOn(irp->Flags, IRP_PAGING_IO) && KeGetCurrentIrql() == PASSIVE_LEVEL &&
            IoGetTopLevelIrp() == irp) F2PurgeLate(v);
        if (v->Dismounted && !v->Retiring && !v->FileObjects) F2ScheduleRetirement(v);
        if (out.Save != F2NeedNothing && NT_SUCCESS(status)) {
            if (pend) irp->IoStatus.Information = *written;
            role = F2JoinSave(v, irp, out.Save, pend ? NULL : &wait);
        }
        if (out.Saving) InterlockedDecrement(&v->SavesInside);
        ExReleaseResourceLite(&v->Gate);
        F2FreeClosed(&closed);
        if (cleanup) {
            ExWaitForRundownProtectionRelease(&cleanup->CachedReads);
            if (v->Writable) ExAcquireResourceExclusiveLite(&cleanup->Fcb->Resource, TRUE);
            (void)CcUninitializeCacheMap(sp->FileObject, NULL, NULL);
            if (v->Writable) ExReleaseResourceLite(&cleanup->Fcb->Resource);
        }
        /* Ask MM to discard sections that nobody needs again, or mark them
         * for deletion after the final mapping goes away. It writes what
         * programs changed in them before that. An in-use view stays
         * valid. MM may issue CLOSE for a different open synchronously.
         * The current CLEANUP IRP and its FCB stay live until completion.
         * If that cannot be written now, keep the pages for the time when
         * Windows is awake or really shuts down. */
        if (sections && (!cleanup || !cleanup->Fcb->PagesLead || F2SleepIsOver(v)))
            (void)MmForceSectionClosed(sections, TRUE);
        if (cleanup) InterlockedDecrement(&v->CacheCleanups);
        if (event == FSRTL_VOLUME_UNLOCK && NT_SUCCESS(status))
            (void)FsRtlNotifyVolumeEvent(sp->FileObject, FSRTL_VOLUME_UNLOCK);
        else if (event == FSRTL_VOLUME_LOCK && !NT_SUCCESS(status))
            (void)FsRtlNotifyVolumeEvent(sp->FileObject, FSRTL_VOLUME_LOCK_FAILED);
        else if (event == FSRTL_VOLUME_DISMOUNT && !NT_SUCCESS(status))
            (void)FsRtlNotifyVolumeEvent(sp->FileObject, FSRTL_VOLUME_DISMOUNT_FAILED);
    }
    if (out.EaList) ExFreePoolWithTag(out.EaList, F2_TAG);
    FreeBuffer(out.Owned);
    if (role != F2SaveNothing) {
        if (pend) {
            if (role == F2SaveAll) F2PostRequest(&v->Threads, irp);
            *transferred = TRUE;
            status = STATUS_PENDING;
        } else if (role == F2SaveAll) {
            status = F2Save(v);
        } else {
            KeWaitForSingleObject(&wait.Done, Executive, KernelMode, FALSE, NULL);
            status = wait.Status;
        }
        if (!NT_SUCCESS(status) && FlagOn(sp->FileObject->Flags, FO_SYNCHRONOUS_IO)) sp->FileObject->CurrentByteOffset = position;
    }
    ExReleaseRundownProtection(&v->Lifetime);
    return status;
}

/* Only a caller that may load drivers can open the control device. */
static NTSTATUS ControlRequest(PDEVICE_OBJECT device, PIRP irp, PIO_STACK_LOCATION sp, PULONG_PTR written)
{
    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
        if (sp->FileObject->FileName.Length || sp->FileObject->RelatedFileObject) return STATUS_OBJECT_NAME_NOT_FOUND;
        if (!SeSinglePrivilegeCheck(RtlConvertUlongToLuid(SE_LOAD_DRIVER_PRIVILEGE), irp->RequestorMode))
            return STATUS_PRIVILEGE_NOT_HELD;
        *written = FILE_OPENED;
        return STATUS_SUCCESS;
    case IRP_MJ_FILE_SYSTEM_CONTROL:
        return sp->MinorFunction == IRP_MN_MOUNT_VOLUME ?
            F2Mount(device->DriverObject, sp) : STATUS_INVALID_DEVICE_REQUEST;
    case IRP_MJ_DEVICE_CONTROL: {
        ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
        if (code != F2_CONTROL_QUERY && code != F2_CONTROL_PAUSE && code != F2_CONTROL_RESUME)
            return STATUS_INVALID_DEVICE_REQUEST;
        ULONG size = sp->Parameters.DeviceIoControl.OutputBufferLength;
        if (size < (ULONG)FIELD_OFFSET(F2_CONTROL_STATE, Features)) return STATUS_BUFFER_TOO_SMALL;
        if (code != F2_CONTROL_QUERY) {
            InterlockedExchange(&F2Paused, code == F2_CONTROL_PAUSE);
            F2UpdateVolumes();
        }
        F2_CONTROL_STATE state = {1, (ULONG)ReadAcquire(&F2Paused), (ULONG)ReadAcquire(&F2Volumes),
                                  F2SupportsWrites() ? F2_CONTROL_WRITES : 0};
        size = size < sizeof(state) ? (ULONG)FIELD_OFFSET(F2_CONTROL_STATE, Features) : sizeof(state);
        RtlCopyMemory(irp->AssociatedIrp.SystemBuffer, &state, size);
        *written = size;
        return STATUS_SUCCESS;
    }
    case IRP_MJ_SHUTDOWN:
        F2CommitAll(FALSE);
        return STATUS_SUCCESS;
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static NTSTATUS Complete(PIRP irp, PIO_STACK_LOCATION sp, NTSTATUS status, ULONG_PTR written, CCHAR boost)
{
    /* A disk can answer with a warning, for example that it is busy or needs
     * verification. If a program gives the place in an OVERLAPPED structure,
     * WriteFile takes that for success, with nothing written. */
    if ((sp->MajorFunction == IRP_MJ_READ || sp->MajorFunction == IRP_MJ_WRITE) &&
        !FlagOn(irp->Flags, IRP_PAGING_IO) && NT_WARNING(status)) status = STATUS_DEVICE_NOT_READY;
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = NT_ERROR(status) ? 0 : written;
    IoCompleteRequest(irp, boost);
    return status;
}

/* A read on a handle whose owner does not wait for it. Everything that needs no
 * disk gets its answer at once: errors, the end of the file and what is in
 * memory. FALSE sends the request down the normal path, for example while
 * nobody may use the volume. */
static BOOLEAN BeginRead(PDEVICE_OBJECT device, PIRP irp, PIO_STACK_LOCATION sp, NTSTATUS *status)
{
    F2_VCB *v = device->DeviceExtension;
    PFILE_OBJECT file = sp->FileObject;
    F2_CCB *c = file ? file->FsContext2 : NULL;
    if (sp->MajorFunction != IRP_MJ_READ || sp->MinorFunction != IRP_MN_NORMAL || FlagOn(irp->Flags, IRP_PAGING_IO) ||
        IoIsOperationSynchronous(irp) || KeGetCurrentIrql() != PASSIVE_LEVEL || IoGetTopLevelIrp() ||
        !c || c->Volume || c->Fcb->Node.kind != F2_FILE) return FALSE;
    LARGE_INTEGER offset = sp->Parameters.Read.ByteOffset;
    const ULONG length = sp->Parameters.Read.Length;
    if (!length || offset.QuadPart < 0 || offset.QuadPart >= F2CacheSizes(c->Fcb).FileSize.QuadPart || irp->Cancel ||
        !F2IsUsable(v)) return FALSE;
    const BOOLEAN direct = FlagOn(irp->Flags, IRP_NOCACHE) || FlagOn(file->Flags, FO_NO_INTERMEDIATE_BUFFERING);
    PMDL locked = NULL, mdl = FlagOn(irp->Flags, IRP_BUFFERED_IO) ? NULL : irp->MdlAddress;
    PVOID data = irp->AssociatedIrp.SystemBuffer;
    if (mdl) {
        /* Filters often lock the buffer of a request that can become pending. */
        data = MmGetMdlByteCount(mdl) < length ? NULL : MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
    } else if (!FlagOn(irp->Flags, IRP_BUFFERED_IO)) {
        data = irp->RequestorMode == KernelMode || IoGetRequestorProcess(irp) == PsGetCurrentProcess() ? irp->UserBuffer : NULL;
    }
    if (!data) return FALSE;
    /* Windows does not ask FastRead for these handles. Like there, the pages
     * can go straight to the program. */
    if (!direct && FastRead(file, &offset, length, FALSE, 0, data, &irp->IoStatus, device)) {
        *status = Complete(irp, sp, STATUS_SUCCESS, irp->IoStatus.Information, IO_NO_INCREMENT);
        return TRUE;
    }
    if (!mdl && !FlagOn(irp->Flags, IRP_BUFFERED_IO)) {
        /* Only this thread can do that. */
        if (!NT_SUCCESS(LockBuffer(irp, length, IoWriteAccess, &locked)) || !locked) return FALSE;
        mdl = locked;
        data = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
        if (!data) {
            FreeBuffer(locked);
            return FALSE;
        }
    }
    uint32_t done = 0;
    irp->Tail.Overlay.DriverContext[0] = locked;
    *status = direct ?
        F2StartRead(v, c->Fcb, (uint64_t)offset.QuadPart, data, mdl, length, &done, irp) :
        F2ReadKept(v, c->Fcb, (uint64_t)offset.QuadPart, data, length, &done) ? STATUS_SUCCESS : STATUS_RETRY;
    if (*status == STATUS_RETRY) {
        IoMarkIrpPending(irp);
        F2PostRequest(&v->Threads, irp);
        *status = STATUS_PENDING;
    } else if (*status != STATUS_PENDING) {
        FreeBuffer(locked);
        *status = Complete(irp, sp, STATUS_SUCCESS, done, IO_NO_INCREMENT);
    }
    return TRUE;
}

/* The disk has read everything. If something is wrong, or the volume may not be
 * used right now, do it again the normal way, which knows what to do. */
VOID F2EndRead(F2_VCB *v, PIRP irp, BOOLEAN good, uint32_t done)
{
    if (!good || irp->Cancel || !F2IsUsable(v)) {
        F2PostRequest(&v->Threads, irp);
        return;
    }
    FreeBuffer(irp->Tail.Overlay.DriverContext[0]);
    (void)Complete(irp, IoGetCurrentIrpStackLocation(irp), STATUS_SUCCESS, done, IO_DISK_INCREMENT);
}

VOID F2EndSave(PIRP irp, NTSTATUS status)
{
    (void)Complete(irp, IoGetCurrentIrpStackLocation(irp), status, irp->IoStatus.Information, IO_DISK_INCREMENT);
}

/* In a thread of the volume. The file object keeps it until the request is complete. */
VOID F2FinishPosted(PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG_PTR written = 0;
    BOOLEAN transferred = FALSE;
    FsRtlEnterFileSystem();
    IoSetTopLevelIrp(irp);
    NTSTATUS status;
    if (sp->MajorFunction == IRP_MJ_READ) {
        status = DispatchVolume(sp->DeviceObject, irp, sp, irp->Tail.Overlay.DriverContext[0], &written, &transferred);
    } else {
        /* Everything is done but to save it. */
        F2_VCB *v = sp->DeviceObject->DeviceExtension;
        BOOLEAN kept = ExAcquireRundownProtection(&v->Lifetime);
        NT_ASSERT(kept);
        status = F2Save(v);
        written = irp->IoStatus.Information;
        if (kept) ExReleaseRundownProtection(&v->Lifetime);
    }
    IoSetTopLevelIrp(NULL);
    FsRtlExitFileSystem();
    NT_ASSERT(!transferred);
    (void)Complete(irp, sp, status, written, IO_DISK_INCREMENT);
}

_Use_decl_annotations_
static NTSTATUS Dispatch(PDEVICE_OBJECT device, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG_PTR written = 0;
    BOOLEAN transferred = FALSE;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    KIRQL irql = KeGetCurrentIrql();
    if (irql == PASSIVE_LEVEL || (irql == APC_LEVEL &&
        (sp->MajorFunction == IRP_MJ_READ || sp->MajorFunction == IRP_MJ_WRITE ||
         sp->MajorFunction == IRP_MJ_CLEANUP || sp->MajorFunction == IRP_MJ_CLOSE))) {
        FsRtlEnterFileSystem();
        if (device != Control && BeginRead(device, irp, sp, &status)) {
            FsRtlExitFileSystem();
            return status;
        }
        BOOLEAN top = (IoGetTopLevelIrp() == NULL);
        if (top) IoSetTopLevelIrp(irp);
        if (device == Control) {
            status = ControlRequest(device, irp, sp, &written);
        } else {
            status = DispatchVolume(device, irp, sp, NULL, &written, &transferred);
        }
        if (top) IoSetTopLevelIrp(NULL);
        FsRtlExitFileSystem();
    }
    return transferred ? status : Complete(irp, sp, status, written, IO_NO_INCREMENT);
}

_Use_decl_annotations_
extern PULONG InitSafeBootMode; /* Not in the headers. */

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING servicePath)
{
    /* Windows starts file systems even in safe mode. Stay out of it, so that
     * a PC on which this driver crashes can still be repaired. */
    if (*InitSafeBootMode) return STATUS_NOT_SAFE_MODE_DRIVER;
    /* The filesys service already owns \FileSystem\F2FSwin as a driver
     * object. Its control device must have a distinct object name. */
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\FileSystem\\F2FSwinControl");
    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i) driver->MajorFunction[i] = Dispatch;
    driver->FastIoDispatch = &FastIo;
    NTSTATUS status = IoCreateDevice(driver, 0, &name, FILE_DEVICE_DISK_FILE_SYSTEM,
                                    FILE_DEVICE_SECURE_OPEN, FALSE, &Control);
    if (!NT_SUCCESS(status)) return status;
    /* Demand-start and low priority. No live unload while Windows may hold
     * file objects, mounted volumes or filter references to this filesystem. */
    SetFlag(Control->Flags, DO_LOW_PRIORITY_FILESYSTEM);
    /* This driver has no unload path. Registration is optional and occurs
     * only after the last fallible initialization step. */
    F2StartWrites(driver, servicePath);
    REGHANDLE provider = 0;
    if (NT_SUCCESS(EtwRegister(&LifetimeId, NULL, NULL, &provider)))
        LifetimeProvider = provider;
    ClearFlag(Control->Flags, DO_DEVICE_INITIALIZING);
    (void)IoRegisterShutdownNotification(Control);
    IoRegisterFileSystem(Control);
    F2WatchVolumes(Control);
    return STATUS_SUCCESS;
}
