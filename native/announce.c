/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"
#include <initguid.h>
#include <wdmguid.h>
/* fsd.h only declares these two. */
DEFINE_GUID(GUID_DEVINTERFACE_VOLUME, 0x53f5630dL, 0xb6bf, 0x11d0, 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b);
DEFINE_GUID(GUID_DEVINTERFACE_HIDDEN_VOLUME, 0x7f108a28L, 0x9833, 0x4b3b, 0xb7, 0x80, 0x2c, 0x6b, 0x5f, 0xa5, 0xc0, 0x62);

/* Windows hides volumes on partitions with a Linux type. They have a device,
 * but only the interface for hidden volumes, so they get no name, no drive
 * letter and no place in Explorer. Register the interface of an ordinary
 * volume for those that this driver has mounted and leave the rest to Windows.
 *
 * Withdraw it as soon as the driver no longer serves the volume. Explorer
 * would otherwise offer to format a disk that nothing can read. */
typedef struct {
    LIST_ENTRY Link;
    UNICODE_STRING Hidden; /* Interface name given by Windows. */
    UNICODE_STRING Shown;  /* Interface name registered here, or empty. */
    BOOLEAN Enabled;
} VOLUME;
typedef struct {
    LIST_ENTRY Link;
    BOOLEAN Arrived;
    UNICODE_STRING Name;
} CHANGE;

static PDEVICE_OBJECT Control;
static PIO_WORKITEM Work;
static volatile LONG Pending;
static LIST_ENTRY Volumes; /* Used only by the work item. */
static LIST_ENTRY Changes;
static KSPIN_LOCK ChangeLock;
static PVOID Registration;

/* Windows announces a volume only once. */
static __drv_allocatesMem(Mem) PVOID Allocate(BOOLEAN paged, SIZE_T bytes)
{
    ULONGLONG since = KeQueryInterruptTime();
    PVOID memory;
    do memory = paged ? ExAllocatePool2(POOL_FLAG_PAGED, bytes, F2_TAG) : ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, F2_TAG);
    while (!memory && F2AwaitMemory(since, F2_PATIENCE));
    return memory;
}

/* Look for either superblock without letting a file system mount. */
static BOOLEAN HasF2fs(PDEVICE_OBJECT device)
{
    const ULONG bytes = 2 * F2_BLOCK;
    PUCHAR data = Allocate(FALSE, bytes);
    if (!data) return FALSE;
    KEVENT event;
    IO_STATUS_BLOCK result;
    LARGE_INTEGER start = {0};
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_READ, device, data, bytes, &start, &event, &result);
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    if (irp) {
        status = IoCallDriver(device, irp);
        if (status == STATUS_PENDING) {
            KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
            status = result.Status;
        }
    }
    static const UCHAR magic[4] = {0x10, 0x20, 0xF5, 0xF2};
    BOOLEAN found = NT_SUCCESS(status) && (RtlEqualMemory(data + 1024, magic, sizeof(magic)) ||
                                           RtlEqualMemory(data + F2_BLOCK + 1024, magic, sizeof(magic)));
    ExFreePoolWithTag(data, F2_TAG);
    return found;
}

/* Opening the root directory makes Windows look for a file system. */
static VOID TryMount(PCUNICODE_STRING volume)
{
    UNICODE_STRING root;
    root.MaximumLength = (USHORT)(volume->Length + sizeof(WCHAR));
    root.Buffer = Allocate(TRUE, root.MaximumLength);
    if (!root.Buffer) return;
    RtlCopyUnicodeString(&root, volume);
    (void)RtlAppendUnicodeToString(&root, L"\\");
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK result;
    HANDLE handle;
    InitializeObjectAttributes(&attributes, &root, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenFile(&handle, FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes, &result,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT)))
        ZwClose(handle);
    ExFreePoolWithTag(root.Buffer, F2_TAG);
}

static BOOLEAN IsMounted(PDEVICE_OBJECT device)
{
    KIRQL saved;
    IoAcquireVpbSpinLock(&saved);
    PVPB vpb = device->Vpb;
    BOOLEAN mounted = vpb && FlagOn(vpb->Flags, VPB_MOUNTED) && vpb->DeviceObject &&
        vpb->DeviceObject->DriverObject == Control->DriverObject;
    IoReleaseVpbSpinLock(saved);
    return mounted;
}

static VOID Withdraw(VOLUME *volume)
{
    if (volume->Enabled) (void)IoSetDeviceInterfaceState(&volume->Shown, FALSE);
    volume->Enabled = FALSE;
}

static VOID Update(VOLUME *volume)
{
    /* This access does not mount the volume. */
    PFILE_OBJECT file;
    PDEVICE_OBJECT top;
    if (!NT_SUCCESS(IoGetDeviceObjectPointer(&volume->Hidden, FILE_READ_ATTRIBUTES, &file, &top))) return;
    PDEVICE_OBJECT device = file->DeviceObject;
    if (!IsMounted(device) && !ReadAcquire(&F2Paused) && HasF2fs(top)) TryMount(&volume->Hidden);
    if (!IsMounted(device)) {
        Withdraw(volume);
    } else if (!volume->Enabled) {
        if (!volume->Shown.Buffer) {
            PDEVICE_OBJECT physical = IoGetDeviceAttachmentBaseRef(device);
            if (!NT_SUCCESS(IoRegisterDeviceInterface(physical, &GUID_DEVINTERFACE_VOLUME, NULL, &volume->Shown)))
                volume->Shown.Buffer = NULL;
            ObDereferenceObject(physical);
        }
        volume->Enabled = volume->Shown.Buffer && NT_SUCCESS(IoSetDeviceInterfaceState(&volume->Shown, TRUE));
    }
    ObDereferenceObject(file);
}

static VOID FreeVolume(_In_ __drv_freesMem(Mem) VOLUME *volume)
{
    if (volume->Shown.Buffer) RtlFreeUnicodeString(&volume->Shown);
    ExFreePoolWithTag(volume->Hidden.Buffer, F2_TAG);
    ExFreePoolWithTag(volume, F2_TAG);
}

/* A volume that left takes its interfaces with it. */
static VOID Apply(_In_ __drv_freesMem(Mem) CHANGE *change)
{
    VOLUME *volume = NULL;
    for (PLIST_ENTRY link = Volumes.Flink; link != &Volumes; link = link->Flink) {
        VOLUME *known = CONTAINING_RECORD(link, VOLUME, Link);
        if (RtlEqualUnicodeString(&known->Hidden, &change->Name, TRUE)) volume = known;
    }
    if (change->Arrived && !volume) {
        volume = Allocate(TRUE, sizeof(*volume));
        if (volume) {
            volume->Hidden = change->Name;
            change->Name.Buffer = NULL;
            InsertTailList(&Volumes, &volume->Link);
        }
    } else if (!change->Arrived && volume) {
        RemoveEntryList(&volume->Link);
        FreeVolume(volume);
    }
    if (change->Name.Buffer) ExFreePoolWithTag(change->Name.Buffer, F2_TAG);
    ExFreePoolWithTag(change, F2_TAG);
}

static IO_WORKITEM_ROUTINE Worker;
_Use_decl_annotations_
static VOID Worker(PDEVICE_OBJECT device, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(context);
    LONG seen;
    do {
        seen = ReadAcquire(&Pending);
        PLIST_ENTRY link;
        while ((link = ExInterlockedRemoveHeadList(&Changes, &ChangeLock)) != NULL)
            Apply(CONTAINING_RECORD(link, CHANGE, Link));
        for (link = Volumes.Flink; link != &Volumes; link = link->Flink)
            Update(CONTAINING_RECORD(link, VOLUME, Link));
        /* Requests that came in meanwhile did not queue the item again. */
    } while (InterlockedCompareExchange(&Pending, 0, seen) != seen);
}

VOID F2UpdateVolumes(VOID)
{
    if (Work && InterlockedIncrement(&Pending) == 1) IoQueueWorkItem(Work, Worker, DelayedWorkQueue, NULL);
}

static DRIVER_NOTIFICATION_CALLBACK_ROUTINE Notice;
_Use_decl_annotations_
static NTSTATUS Notice(PVOID data, PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION notice = data;
    BOOLEAN arrived = IsEqualGUID(&notice->Event, &GUID_DEVICE_INTERFACE_ARRIVAL);
    if (!arrived && !IsEqualGUID(&notice->Event, &GUID_DEVICE_INTERFACE_REMOVAL)) return STATUS_SUCCESS;
    CHANGE *change = Allocate(FALSE, sizeof(*change));
    if (!change) return STATUS_SUCCESS;
    USHORT bytes = notice->SymbolicLinkName->Length;
    change->Arrived = arrived;
    change->Name.Buffer = Allocate(TRUE, bytes + sizeof(WCHAR));
    if (!change->Name.Buffer) {
        ExFreePoolWithTag(change, F2_TAG);
        return STATUS_SUCCESS;
    }
    change->Name.MaximumLength = (USHORT)(bytes + sizeof(WCHAR));
    RtlCopyUnicodeString(&change->Name, notice->SymbolicLinkName);
    ExInterlockedInsertTailList(&Changes, &change->Link, &ChangeLock);
    F2UpdateVolumes();
    return STATUS_SUCCESS;
}

/* Optional. Without it, volumes on Linux partitions just stay hidden. */
VOID F2WatchVolumes(PDEVICE_OBJECT control)
{
    ULONGLONG since = KeQueryInterruptTime();
    Control = control;
    InitializeListHead(&Volumes);
    InitializeListHead(&Changes);
    KeInitializeSpinLock(&ChangeLock);
    do Work = IoAllocateWorkItem(control);
    while (!Work && F2AwaitMemory(since, F2_PATIENCE));
    if (!Work) return;
    (void)IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES, (PVOID)&GUID_DEVINTERFACE_HIDDEN_VOLUME,
        control->DriverObject, Notice, NULL, &Registration);
}
