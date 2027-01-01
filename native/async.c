/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* A program can open a file so that its requests do not keep it waiting, and
 * then have many of them open at once. What neither memory nor a single
 * request to the disk can answer is done by threads of the volume.
 *
 * Each volume has threads of its own. The disk of one volume can be a file on
 * another, so a read there must never wait for a thread that is busy here.
 * More threads than private readers would only wait for one of those. */
#define MAX_THREADS F2_MAX_READERS
#define IDLE_TIME (10ll * 10 * 1000 * 1000)
/* As the workers of Windows. At the usual priority, any program that computes
 * would hold up the reads of all others. */
#define THREAD_PRIORITY 12

/* On the stack of a thread that has nothing to do. Whoever takes it off the
 * list does so and wakes the thread with the lock held. */
typedef struct {
    LIST_ENTRY Link;
    KEVENT Wake;
    PIRP Request;
    BOOLEAN Taken;
} IDLE_THREAD;

NTSTATUS F2InitializeThreads(F2_THREADS *t, PDEVICE_OBJECT device)
{
    KeInitializeSpinLock(&t->Lock);
    InitializeListHead(&t->Requests);
    InitializeListHead(&t->Idle);
    KeInitializeEvent(&t->Stopped, NotificationEvent, FALSE);
    t->Work = IoAllocateWorkItem(device);
    return t->Work ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* NULL when the thread has to end. It does not count any more then, and the
 * volume can disappear at once. */
static PIRP NextRequest(F2_THREADS *t, BOOLEAN wait)
{
    IDLE_THREAD self;
    KIRQL saved;
    self.Request = NULL;
    self.Taken = FALSE;
    KeInitializeEvent(&self.Wake, SynchronizationEvent, FALSE);
    KeAcquireSpinLock(&t->Lock, &saved);
    if (!IsListEmpty(&t->Requests)) {
        self.Request = CONTAINING_RECORD(RemoveHeadList(&t->Requests), IRP, Tail.Overlay.ListEntry);
    } else if (wait && !t->Stopping) {
        LARGE_INTEGER limit;
        limit.QuadPart = -IDLE_TIME;
        InsertHeadList(&t->Idle, &self.Link); /* The others can end if this one is enough. */
        KeReleaseSpinLock(&t->Lock, saved);
        (void)KeWaitForSingleObject(&self.Wake, Executive, KernelMode, FALSE, &limit);
        KeAcquireSpinLock(&t->Lock, &saved);
        if (!self.Taken) RemoveEntryList(&self.Link);
    }
    if (!self.Request && !--t->Count && t->Stopping) KeSetEvent(&t->Stopped, IO_NO_INCREMENT, FALSE);
    KeReleaseSpinLock(&t->Lock, saved);
    return self.Request;
}

static KSTART_ROUTINE ReadThread;
_Use_decl_annotations_
static VOID ReadThread(PVOID context)
{
    F2_THREADS *t = context;
    PIRP irp;
    (void)KeSetPriorityThread(KeGetCurrentThread(), THREAD_PRIORITY);
    while ((irp = NextRequest(t, TRUE)) != NULL) F2FinishPosted(irp);
    (void)PsTerminateSystemThread(STATUS_SUCCESS);
}

/* It counts as a thread until it has found nothing more to do. */
static IO_WORKITEM_ROUTINE ReadWorker;
_Use_decl_annotations_
static VOID ReadWorker(PDEVICE_OBJECT device, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    F2_THREADS *t = context;
    PIRP irp;
    while (t && (irp = NextRequest(t, FALSE)) != NULL) F2FinishPosted(irp);
}

static BOOLEAN StartThread(F2_THREADS *t)
{
    OBJECT_ATTRIBUTES attributes;
    HANDLE thread;
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, &attributes, NULL, NULL, ReadThread, t))) return FALSE;
    (void)ZwClose(thread);
    return TRUE;
}

/* The IRP belongs to a thread from here on. If there is none, and there cannot
 * be one here or for lack of memory, a worker of Windows does it. */
VOID F2PostRequest(F2_THREADS *t, PIRP irp)
{
    for (BOOLEAN tried = KeGetCurrentIrql() != PASSIVE_LEVEL;; tried = TRUE) {
        KIRQL saved;
        BOOLEAN taken = TRUE, work = FALSE;
        KeAcquireSpinLock(&t->Lock, &saved);
        if (!IsListEmpty(&t->Idle)) {
            IDLE_THREAD *idle = CONTAINING_RECORD(RemoveHeadList(&t->Idle), IDLE_THREAD, Link);
            idle->Request = irp;
            idle->Taken = TRUE;
            KeSetEvent(&idle->Wake, IO_NO_INCREMENT, FALSE);
        } else if (tried || t->Count == MAX_THREADS) {
            InsertTailList(&t->Requests, &irp->Tail.Overlay.ListEntry);
            work = !t->Count;
            if (work) ++t->Count;
        } else {
            taken = FALSE;
            ++t->Count;
        }
        /* The last time has begun to run if nothing counts. */
        if (work) IoQueueWorkItem(t->Work, ReadWorker, DelayedWorkQueue, t);
        KeReleaseSpinLock(&t->Lock, saved);
        if (taken) return;
        if (!StartThread(t)) {
            KeAcquireSpinLock(&t->Lock, &saved);
            --t->Count;
            KeReleaseSpinLock(&t->Lock, saved);
        }
    }
}

/* When no file object is left, so there are no requests either. The threads
 * still use the volume for a moment after they have finished their last one. */
VOID F2StopThreads(F2_THREADS *t)
{
    KIRQL saved;
    KeAcquireSpinLock(&t->Lock, &saved);
    NT_ASSERT(IsListEmpty(&t->Requests));
    t->Stopping = TRUE;
    BOOLEAN wait = t->Count != 0;
    while (!IsListEmpty(&t->Idle)) {
        IDLE_THREAD *idle = CONTAINING_RECORD(RemoveHeadList(&t->Idle), IDLE_THREAD, Link);
        idle->Taken = TRUE;
        KeSetEvent(&idle->Wake, IO_NO_INCREMENT, FALSE);
    }
    KeReleaseSpinLock(&t->Lock, saved);
    if (!wait) return;
    KeWaitForSingleObject(&t->Stopped, Executive, KernelMode, FALSE, NULL);
    /* The last one set the event with the lock held. */
    KeAcquireSpinLock(&t->Lock, &saved);
    KeReleaseSpinLock(&t->Lock, saved);
}
