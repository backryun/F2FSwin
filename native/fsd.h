/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <ntifs.h>
#include <ntdddisk.h>
#include <ntddstor.h>
#include "f2core.h"
#include "f2write.h"
#include "f2unicode.h"
#include "f2verity.h"

#define F2_TAG 'oR2F'
#define F2_NAME_MAX 255
#define F2_PATH_BYTES 32760u
#define F2_CACHED_SIZE (128u * 1024u) /* Smaller files do not use the Windows cache. */
/* 1 MiB was hardly faster in the guest, and a volume lock right after a close
 * was refused once. */
#define F2_READ_AHEAD (512u * 1024u)
typedef struct {
    int Length;
    uint8_t Bytes[F2_KEY_BYTES];
} F2_NAME_KEY;
typedef struct _F2_FCB {
    FSRTL_ADVANCED_FCB_HEADER Header;
    FAST_MUTEX Mutex;
    SECTION_OBJECT_POINTERS Sections;
    ERESOURCE Resource; /* On a writable volume, contents and size only change while it is held exclusively. */
    ERESOURCE Paging;
    LIST_ENTRY Link;
    LIST_ENTRY Kept; /* Empty while a file object uses the stream. */
    struct _F2_FCB *Next;
    SHARE_ACCESS Share;
    PFILE_LOCK Locks; /* Allocated on the first byte-range lock, shared by inode. */
    ULONG References;
    ULONG ActiveOpens;
    BOOLEAN CacheDisabled; /* Do not reuse cached bytes across media verification or a failed write. */
    BOOLEAN CacheStarting;
    BOOLEAN RangeLocked; /* A byte-range lock may be held. Changes under Gate. */
    BOOLEAN DeletePending; /* The name below goes with the last handle. */
    BOOLEAN Gone; /* The inode does not exist any more. */
    BOOLEAN Changed; /* Used by F2Commit. */
    volatile LONG PageReads; /* Requests that filled pages, counted under Gate. */
    /* The pages in memory can be newer than the volume, because a program can
     * change them through a mapping. From then on, buffered requests of all
     * handles use these pages. Set with Resource held exclusively and Gate. */
    BOOLEAN PagesLead;
    ULONGLONG Promised; /* Blocks that the engine keeps for the holes of such a file. */
    ULONG InPlace; /* So many bytes may change in place before somebody saves the file again. */
    UCHAR DeleteName[F2_NAME_MAX];
    ULONG DeleteBytes, DeleteParent;
    F2_NODE Node; /* Changes under Gate, and only on a writable volume. */
    F2_VERITY *Verity; /* Optional trailing allocation, shared by hard links. */
} F2_FCB;

/* FsRtl leaves FastIoIsQuestionable set after the last unlock. Call this
 * with Gate held after locks were released, which can also grant a waiter. */
static __inline VOID F2UpdateRangeLocked(F2_FCB *f)
{
    f->RangeLocked = (BOOLEAN)(FsRtlGetNextFileLock(f->Locks, TRUE) != NULL);
}

typedef struct _F2_CCB {
    F2_FCB *Fcb;
    EX_RUNDOWN_REF CachedReads; /* Drained by CLEANUP outside the volume gate. */
    LIST_ENTRY Link; /* All handles of the volume. */
    BOOLEAN Volume;
    BOOLEAN Cleaned;
    BOOLEAN DeleteOnClose;
    BOOLEAN FirstQuery;
    UCHAR UnusedBatches;
    UCHAR ConsecutiveMatches;
    ULONG OpenId; /* mount-local trace identifier, never a pointer */
    ULONG ParentIno; /* Final validated directory lookup, zero if unknown or if the name itself was followed. */
    UNICODE_STRING Name; /* owned full path with leading slash; empty for raw volume */
    UNICODE_STRING LinkTarget; /* verified volume path on a no-follow handle */
    NTSTATUS LinkError;
    BOOLEAN LinkDirectory;
    BOOLEAN ThroughLink; /* Name is the real path, not the one that was asked for. */
    UNICODE_STRING Pattern; /* owned, or empty for match-all */
    uint64_t Cursor;
    ULONG EaCursor; /* Number of visible attributes already returned. */
    ACCESS_MASK Access;
} F2_CCB;

typedef struct {
    PVOID Bounce;
    ULONG BounceBlocks;
    NTSTATUS Status;
    ULONG Requests; /* Lower reads submitted by this I/O context, modulo 2^32. */
} F2_BLOCK_IO;

/* See async.c. */
typedef struct {
    KSPIN_LOCK Lock;
    LIST_ENTRY Requests; /* For which no thread is free. */
    LIST_ENTRY Idle; /* The last one comes first. */
    ULONG Count;
    BOOLEAN Stopping;
    KEVENT Stopped;
    PIO_WORKITEM Work; /* For when there is no thread. */
} F2_THREADS;
NTSTATUS F2InitializeThreads(F2_THREADS *t, PDEVICE_OBJECT device);
VOID F2PostRequest(F2_THREADS *t, PIRP irp); /* Marked as pending, at up to DISPATCH_LEVEL. */
VOID F2StopThreads(F2_THREADS *t);
VOID F2FinishPosted(PIRP irp); /* Called by a thread. */

#define F2_WRITE_BLOCKS 256u
#define F2_WRITE_RUNS 2u
#define F2_WRITE_BUFFERS 4u /* For those runs, and for others on their way to the disk. */
#define F2_PLACES 64u /* Runs of blocks that wait to change in place. */
#define F2_MAX_READERS 32u
typedef struct { uint64_t First; ULONG Count, Data; } F2_WRITE_RUN; /* Data is the first of its blocks in memory. */
typedef struct { ULONG Count; F2_WRITE_RUN Run[F2_WRITE_BUFFERS + F2_PLACES]; } F2_WAITING; /* See pending.c. */
typedef struct {
    KEVENT Event;
    PIRP Request;
    PMDL Mdl;
    PETHREAD Thread; /* For a write, since it can take longer than the request it came with. */
    ULONG Bytes;
} F2_TRANSFER;
/* What makes a change durable. */
typedef enum { F2NeedNothing, F2NeedFlush, F2NeedCheckpoint } F2_NEED;
#define F2_STREAM_BUCKETS 512u
#define F2_INODE_BUCKETS 64u
#define F2_INLINE_PAGES 48u
#define F2_INLINE_PAGE_BYTES 65536u
typedef struct _F2_VCB {
    PDEVICE_OBJECT Target;
    /* For every request to the disk that is made with Gate held, or while
     * nobody else knows the volume. They never have to wait for memory. */
    PIRP Request;
    PMDL Mdl;
    FILE_FS_SECTOR_SIZE_INFORMATION Sectors;
    ULONG Sector; /* As the disk itself says it. */
    PVPB Vpb;
    F2_BLOCK_IO Io;
    EX_RUNDOWN_REF Reads;
    struct _F2_READER *Readers[F2_MAX_READERS];
    volatile LONG ReadersBusy; /* A bit for each. Whoever sets it owns the reader and its pointer. */
    volatile LONG ReadersBrief; /* Those of them that only do a small read. */
    volatile LONG64 Crowded; /* The interrupt time when one of the last readers was needed. */
    KEVENT ReaderFree; /* Set after a read while the owner of Gate waits for one of them. */
    volatile LONG ReaderWanted;
    KEVENT SlotFree; /* The same for requests that wait without Gate. */
    volatile LONG SlotWaiters;
    F2_THREADS Threads;
    struct { PUCHAR Data; ULONG Bytes; } Workspace[F2_WORK_COUNT];
    ERESOURCE Gate;
    volatile BOOLEAN GateReads; /* The owner of Gate waits for the disk. */
    LIST_ENTRY Files;
    LIST_ENTRY Handles;
    F2_FCB *Streams[F2_STREAM_BUCKETS]; /* Files by inode number. */
    LIST_ENTRY Kept; /* Streams without file objects, closed last first. */
    ULONG KeptCount;
    PNOTIFY_SYNC NotifySync;
    LIST_ENTRY Notify; /* Directory change requests, pending until CLEANUP or detach. */
    ULONG ActiveOpens; /* CREATE through the first CLEANUP, or CLOSE if omitted */
    ULONG FileObjects; /* CREATE through CLOSE, including outstanding mappings */
    ULONG MountId;
    ULONG NextOpenId;
    BOOLEAN DismountPending; /* logical dismount while the owner still holds VPB_LOCKED */
    BOOLEAN Purging;
    BOOLEAN PurgeLate; /* Pages in memory belong to a disk or to changes that are gone. */
    volatile LONG CacheCleanups; /* Can drop to zero without Gate. */
    BOOLEAN Dismounted;
    BOOLEAN Removing;
    PFILE_OBJECT LockOwner;
    EX_RUNDOWN_REF Lifetime;
    PIO_WORKITEM RetireWork;
    KTIMER RetireTimer;
    KDPC RetireDpc;
    PVPB Spare;
    ULONGLONG Capacity;
    BOOLEAN Verifying;
    BOOLEAN Retiring;
    struct { PVOID Provider, Hash; } Sha[2]; /* Serialized by Gate. */
    F2_SCRATCH *Scratch;
    F2_WRITER *Writer; /* NULL when nothing may change (any more). */
    BOOLEAN Writable; /* Fixed at mount, for paths that do not take Gate. */
    BOOLEAN Lost; /* Some changes never reached the disk. */
    BOOLEAN Discards; /* The disk wants to know which blocks are free. */
    BOOLEAN TrimDue; /* It may not know those from before the mount. */
    BOOLEAN Trimming; /* It is being told about them. */
    BOOLEAN Stopping; /* Windows shuts down. Commit every change at once. */
    volatile LONG Sleeps; /* F2Sleeps when somebody last took Gate. */
    LONG Prepared; /* The number of the next sleep, once its commit has begun. */
    BOOLEAN Asleep; /* Everything was committed for that, and nothing may change. */
    ULONGLONG Promised; /* The sum over all files. */
    ULONG ReadEpoch; /* Private readers copy the volume again when it differs. */
    struct {
        PUCHAR Data;
        F2_WAITING Waiting;
        ULONG Last; /* The run that grew last. */
        F2_TRANSFER Transfer[F2_WRITE_BUFFERS];
        BOOLEAN Sent[F2_WRITE_BUFFERS]; /* The disk may still be reading this one. */
        ULONG Turn[F2_WRITE_BUFFERS], Turns; /* The order in which they were sent. */
        BOOLEAN Failed;
        BOOLEAN Unflushed; /* The disk may have blocks that changed in place in its cache only. */
    } Out;
    LIST_ENTRY MountLink;
    KTIMER CommitTimer;
    KDPC CommitDpc;
    PIO_WORKITEM CommitWork;
    volatile LONG CommitQueued;
    BOOLEAN CommitWaits; /* Until the volume is quiet, since nothing has changed. */
    /* Requests that end when their change is on the disk, see F2JoinSave. */
    LIST_ENTRY Savers; /* IRPs, without the one that saves for all. */
    BOOLEAN SaveBegun; /* There is such a one. */
    F2_NEED Unsaved; /* What is still missing for some of them. */
    volatile LONG SavesJoined; /* How many there are, with that one. */
    volatile LONG SavesInside; /* More of them that have not made their change yet. */
    LONG SavesExpected; /* This many will probably come. */
    ULONGLONG SaveTime; /* What the last time took. */
    ULONGLONG LastUse; /* The interrupt time of the last request for contents or names. */
    struct _F2_LINK_INDEX *LinkIndex;
    ULONG LinkEpoch; /* Changes whenever verification or detach drops the index. */
    struct _F2_NAMES *Names;
    struct _F2_CHILDREN *Children;
    struct _F2_BLOCKS *Blocks;
    EX_PUSH_LOCK BlocksLock;
    struct _F2_CONTENTS *Contents;
    EX_PUSH_LOCK ContentsLock; /* Changes need Gate as well. */
    struct _F2_INODE_ROW *Inodes[F2_INODE_BUCKETS];
    PUCHAR InlinePages[F2_INLINE_PAGES];
    ULONG InlinePage, InlineUsed;
    F2_VOLUME Fs;
} F2_VCB;

/* Gate owns dispatch state. Private readers drop it only after pinning
 * the mount snapshot, and release their pins before reacquiring Gate. */
extern volatile LONG F2Sleeps;

/* Windows gets memory back by writing pages, perhaps to this very volume. Wait
 * for that where a request would fail that nobody repeats. Without memory for a
 * change that has begun, everything since the last checkpoint is lost, and when
 * a mount fails, Windows offers to format the volume. Take longer there. */
#define F2_PATIENCE (1ull * 10 * 1000 * 1000)
#define F2_PATIENCE_FOR_DATA (10ull * 10 * 1000 * 1000)
BOOLEAN F2AwaitMemory(ULONGLONG since, ULONGLONG limit); /* FALSE when it has been enough. */

/* While the number is odd, the PC is about to sleep, or it is awake again and
 * nobody has said so yet. */
static __inline BOOLEAN F2MaySleep(const volatile F2_VCB *v)
{
    LONG sleeps = ReadAcquire(&F2Sleeps);
    return ReadAcquire(&v->Sleeps) != sleeps || (sleeps & 1);
}

/* Checks for requests without Gate. Their file object keeps the CCB, the FCB,
 * the VPB and the volume device, but not the byte-range locks. Verification,
 * removal and such locks can start at any time. */
static __inline BOOLEAN F2IsUsable(const volatile F2_VCB *v)
{
    return !v->Dismounted && !v->DismountPending && !v->Removing && !v->LockOwner &&
        !F2MaySleep(v) &&
        !FlagOn(*(const volatile ULONG *)&v->Vpb->RealDevice->Flags, DO_VERIFY_VOLUME);
}

VOID F2AcquireGate(F2_VCB *v);
VOID F2NoticeSleep(F2_VCB *v);
NTSTATUS F2Status(F2_VCB *v, int code);
VOID F2DrainReads(F2_VCB *v);
BOOLEAN F2TryPrivateRead(F2_VCB *v, const F2_NODE *node, uint64_t offset, PUCHAR out,
                         PMDL mdl, uint32_t length, uint32_t *done, PIRP irp, NTSTATUS *status);
/* The optional MDL describes the same memory as out. */
BOOLEAN F2ReadShared(F2_VCB *v, F2_FCB *f, uint64_t offset, PUCHAR out, PMDL mdl, uint32_t length, uint32_t *done, PIRP irp);
/* Both never wait for anything. F2StartRead returns STATUS_PENDING when the
 * disk has the request and calls F2EndRead, at up to DISPATCH_LEVEL. With
 * STATUS_RETRY, somebody who can wait has to do all of it. */
BOOLEAN F2ReadKept(F2_VCB *v, F2_FCB *f, uint64_t offset, PUCHAR out, uint32_t length, uint32_t *done);
NTSTATUS F2StartRead(F2_VCB *v, F2_FCB *f, uint64_t offset, PUCHAR out, PMDL mdl, uint32_t length, uint32_t *done, PIRP irp);
VOID F2EndRead(F2_VCB *v, PIRP irp, BOOLEAN good, uint32_t done);
/* A non-NULL storage or VCN pointer selects a size or extent scan.
 * Offset and length bound the byte range used for private reader selection. */
NTSTATUS F2ScanAllocation(F2_VCB *v, const F2_NODE *node, uint64_t offset, uint64_t length,
                          void *out, uint32_t capacity, uint32_t *count, uint64_t *storage,
                          uint64_t *vcn, PIRP irp);
/* Give a reader or a walk parser state of its own. Only the immutable
 * recovery arrays are borrowed, never the mount's scratch, decoded data,
 * hash provider or workspace. Discard the copy when the volume is verified. */
static __inline VOID F2CopyParser(F2_VOLUME *fs, const F2_VOLUME *mount, uint8_t (*scratch)[F2_MAX_BLOCK])
{
    *fs = *mount;
    fs->scratch = scratch;
    fs->scratch_valid = 0;
    fs->mapped_nodes = 0;
    fs->last_data = 0;
    fs->summary_next = 0;
    fs->decoded = NULL;
    fs->previous = NULL;
    fs->reserve = NULL;
    fs->decode_zstd = NULL;
    fs->hash = NULL;
}
/* Call between two steps of a walk over the volume, with zero in *since at
 * first. This fails if the request was cancelled. After F2_GATE_SLICE it
 * lets waiting requests run and repeats the dispatch checks. When *released
 * is set, reload everything that was read from the VCB. */
#define F2_GATE_SLICE 10000u /* 1 ms */
#define F2_GATE_POLL 500u /* 50 us */
NTSTATUS F2YieldGate(F2_VCB *v, const F2_CCB *c, PIRP irp, ULONGLONG *since, BOOLEAN *released);
VOID F2Trace(F2_VCB *v, PCWSTR action, F2_CCB *c, ULONG detail);
/* A driver without an unload routine stays loaded until Windows restarts.
 * While paused it refuses to mount. The caller dismounts what is mounted.
 * Each request on the control device returns the state after it. */
#define F2_CONTROL(function) CTL_CODE(FILE_DEVICE_DISK_FILE_SYSTEM, function, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define F2_CONTROL_QUERY F2_CONTROL(0x800)
#define F2_CONTROL_PAUSE F2_CONTROL(0x801)
#define F2_CONTROL_RESUME F2_CONTROL(0x802)
typedef struct {
    ULONG Interface; /* 1 */
    ULONG Paused;
    ULONG Volumes; /* Mounted, or being mounted right now. */
    ULONG Features; /* Came later. Callers with a smaller buffer do not get it. */
} F2_CONTROL_STATE;
#define F2_CONTROL_WRITES 1u /* An administrator can allow writing. */
extern volatile LONG F2Paused, F2Volumes;
/* Give volumes on Linux partitions a drive letter while they are mounted. */
VOID F2WatchVolumes(PDEVICE_OBJECT control);
VOID F2UpdateVolumes(VOID);
NTSTATUS F2Mount(PDRIVER_OBJECT driver, PIO_STACK_LOCATION stack);
NTSTATUS F2GetSectors(PDEVICE_OBJECT target, PFILE_FS_SECTOR_SIZE_INFORMATION result);
NTSTATUS F2Verify(F2_VCB *v, PVPB vpb);
VOID F2Detach(F2_VCB *v);
VOID F2ScheduleRetirement(F2_VCB *v);
NTSTATUS F2Open(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION stack, PULONG_PTR result);
NTSTATUS F2Resolve(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, F2_CCB *c, F2_NODE *node);
NTSTATUS F2OpenId(F2_VCB *v, PIRP irp, PCUNICODE_STRING id, F2_CCB *c, F2_NODE *node);
NTSTATUS F2OpenListedId(F2_VCB *v, ULONG ino, F2_CCB *c, F2_NODE *node);
VOID F2IndexParent(F2_VCB *v, const F2_CCB *parent);
VOID F2DropLinkIndex(F2_VCB *v);
VOID F2DropNames(F2_VCB *v);
VOID F2ForgetPaths(F2_VCB *v);
VOID F2NameAdded(F2_VCB *v, ULONG parent, const UCHAR *raw, ULONG bytes, ULONG ino);
VOID F2NameRemoved(F2_VCB *v, ULONG parent, const UCHAR *raw, ULONG bytes);
/* Keep only a name that is spelled as on the disk and was not found before. */
BOOLEAN F2FindChild(const F2_VCB *v, ULONG parent, BOOLEAN sensitive, PCUNICODE_STRING name, F2_NODE *node);
VOID F2KeepChild(F2_VCB *v, ULONG parent, BOOLEAN sensitive, PCUNICODE_STRING name, const F2_NODE *node);
VOID F2DropChildren(F2_VCB *v);
/* Both take 4 KiB units and return parser codes. F2CachedRead needs PASSIVE_LEVEL
 * and reads what is missing through the buffer of io. */
int F2CachedRead(F2_VCB *v, const F2_BLOCK_IO *io, F2_READ_BLOCKS read, void *context,
                 uint64_t block, uint32_t count, uint8_t *out);
int F2ReadDevice(F2_VCB *v, uint64_t block, uint32_t count, uint8_t *out);
NTSTATUS F2WriteDevice(F2_VCB *v, uint64_t block, uint32_t count, PVOID data);
/* F2FinishRun waits for the disk. Until then, the blocks must not change.
 * STATUS_INSUFFICIENT_RESOURCES if F2WriteDevice has to do it instead. */
VOID F2StartRun(F2_VCB *v, const F2_WRITE_RUN *run, F2_TRANSFER *t);
NTSTATUS F2FinishRun(F2_VCB *v, F2_TRANSFER *t);
NTSTATUS F2FlushDevice(F2_VCB *v);
BOOLEAN F2IsDiskWritable(F2_VCB *v);
typedef struct {
    DEVICE_MANAGE_DATA_SET_ATTRIBUTES Head;
    DEVICE_DATA_SET_RANGE Range[32]; /* In bytes. */
} F2_DISCARD;
BOOLEAN F2CanDiscard(F2_VCB *v);
NTSTATUS F2DiscardBlocks(F2_VCB *v, F2_DISCARD *request, ULONG count);
VOID F2CopyLabel(const F2_VCB *v, PVPB vpb);
VOID F2UpdateBlocks(F2_VCB *v, uint64_t block, uint32_t count, const uint8_t *data);
VOID F2DropBlocks(F2_VCB *v);
/* FALSE leaves the request to the normal read path. Both can release Gate. */
BOOLEAN F2TrySmallRead(F2_VCB *v, const F2_NODE *node, const F2_VERITY *proof, uint64_t offset,
                       PUCHAR out, uint32_t length, uint32_t *done, PIRP irp);
BOOLEAN F2ReadWhole(F2_VCB *v, const F2_NODE *node, const F2_VERITY *proof, PUCHAR out, PIRP irp);
/* Needs only a critical region. FALSE if the contents are not in memory. */
BOOLEAN F2CopyContents(F2_VCB *v, const F2_NODE *node, uint64_t offset, PUCHAR out,
                       uint32_t length, uint32_t *done);
VOID F2DropContents(F2_VCB *v);
VOID F2IndexName(F2_VCB *v, const F2_NODE *dir, uint64_t cursor, uint64_t next,
                 const F2_ENTRY *entry, PCUNICODE_STRING name);
VOID F2DropInodes(F2_VCB *v);
int F2ChildInode(F2_VCB *v, ULONG ino, F2_NODE *node);
BOOLEAN F2EmptyEa(F2_VCB *v, const F2_NODE *node);
const F2_DIRECT *F2ListedBlocks(F2_VCB *v, const F2_NODE *node, ULONG irpFlags, ULONG fileFlags);
BOOLEAN F2TryInlineRead(F2_VCB *v, const F2_NODE *node, uint64_t offset, PUCHAR out,
                        uint32_t length, uint32_t *done, ULONG irpFlags, ULONG fileFlags);
NTSTATUS F2QueryLinks(F2_VCB *v, PIRP irp, const F2_CCB *ccb, BOOLEAN full, PVOID buffer, ULONG size,
                      PULONG_PTR written);
NTSTATUS F2LinkDirectory(F2_VCB *v, const F2_CCB *parent, const F2_NODE *link, BOOLEAN *directory);
NTSTATUS F2NameKey(const F2_VCB *v, PCUNICODE_STRING name, F2_NAME_KEY *key);
BOOLEAN F2MatchesKey(const F2_NAME_KEY *key, PCUNICODE_STRING name);
NTSTATUS F2GetReparse(F2_CCB *c, PVOID buffer, ULONG size, PULONG_PTR written);
/* CLOSE unlinks the handle and perhaps its stream under Gate. Free both after. */
typedef struct {
    F2_CCB *Handle;
    F2_FCB *Stream;
} F2_CLOSED;
PSECTION_OBJECT_POINTERS F2ReleaseFile(F2_VCB *v, PFILE_OBJECT file, PEPROCESS process, F2_CLOSED *closed);
VOID F2FreeClosed(const F2_CLOSED *closed);
VOID F2DropLocks(F2_VCB *v);
F2_FCB *F2FindStream(F2_VCB *v, ULONG ino);
VOID F2SetNode(F2_VCB *v, F2_FCB *f, const F2_NODE *node);
VOID F2ForgetStream(F2_VCB *v, F2_FCB *f);
NTSTATUS F2FlushImage(F2_VCB *v, F2_FCB *f, BOOLEAN deleting);
/* Make room for a longer name first, before anything has changed. */
BOOLEAN F2ReserveName(F2_CCB *c, PCUNICODE_STRING path);
VOID F2SetName(F2_CCB *c, PCUNICODE_STRING path, ULONG parent);
NTSTATUS F2Lookup(F2_VCB *v, ULONG parent, PCUNICODE_STRING name, BOOLEAN sensitive, F2_NODE *node,
                  UNICODE_STRING *found);
/* Whether the handle, the volume and the request are still good after Gate
 * was free. Returns status if they are. */
NTSTATUS F2CheckRequest(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, NTSTATUS status);
/* Changes, for volumes that an administrator made writable. */
VOID F2StartWrites(PDRIVER_OBJECT driver, PUNICODE_STRING servicePath);
BOOLEAN F2SupportsWrites(VOID);
NTSTATUS F2AttachWriter(PDEVICE_OBJECT device); /* During the mount. The rest needs Gate. */
VOID F2DetachWriter(F2_VCB *v);
/* Blocks wait in memory until a run is full. Send them before anything reads
 * the disk without Gate, and before a flush. Those that change in place wait
 * apart from the others. */
BOOLEAN F2PrepareWrites(F2_VCB *v);
int F2QueueWrites(F2_VCB *v, uint64_t block, uint32_t count, const uint8_t *data);
int F2QueuePlaces(F2_VCB *v, uint64_t block, uint32_t count, const uint8_t *data);
int F2SendWrites(F2_VCB *v); /* All. */
int F2SendPlaces(F2_VCB *v);
VOID F2DropWrites(F2_VCB *v);
static __inline BOOLEAN F2HasPlaces(const F2_VCB *v) /* That are not safe yet. */
{
    return v->Out.Unflushed || v->Out.Waiting.Count > F2_WRITE_BUFFERS;
}
VOID F2FreeRecovery(F2_VOLUME *fs);
BOOLEAN F2PatchBlocks(const F2_VCB *v, const F2_WAITING *waiting, uint64_t block, uint32_t count, uint8_t *out);
NTSTATUS F2Commit(F2_VCB *v);
NTSTATUS F2CommitLast(F2_VCB *v); /* Before the disk goes to somebody else. */
VOID F2CommitAll(BOOLEAN sleep); /* Without Gate. */
/* A request whose change must be on the disk before it ends calls F2JoinSave
 * with Gate held. The first one then calls F2Save without Gate, which does what
 * all need that have joined by then. The others wait for that, or have become
 * pending if they gave no place to wait, and do not belong to the caller any
 * more. */
typedef struct {
    KEVENT Done;
    NTSTATUS Status;
} F2_SAVE;
typedef enum { F2SaveNothing, F2SaveAll, F2SaveWaits } F2_SAVE_ROLE;
F2_SAVE_ROLE F2JoinSave(F2_VCB *v, PIRP irp, F2_NEED need, F2_SAVE *wait);
NTSTATUS F2Save(F2_VCB *v);
VOID F2EndSave(PIRP irp, NTSTATUS status); /* Completes a pending one. */
BOOLEAN F2IsAsleep(F2_VCB *v);
VOID F2AwaitChanges(F2_VCB *v); /* With Gate, lets go of it. */
BOOLEAN F2SleepIsOver(F2_VCB *v); /* Waits for that without Gate. */
BOOLEAN F2IsReadOnly(const F2_NODE *node);
/* All attributes that a file gets from a create request. The caller frees them. */
typedef struct {
    PUCHAR Entries; /* NULL if the request names none. */
    ULONG Bytes;
} F2_NEW_EA;
NTSTATUS F2NewEa(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, const F2_NODE *old, F2_NEW_EA *ea);
NTSTATUS F2CreateFile(F2_VCB *v, PIO_STACK_LOCATION sp, F2_CCB *c, BOOLEAN directory, const F2_NEW_EA *ea,
                      F2_NODE *node);
NTSTATUS F2Overwrite(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, F2_CCB *c, const F2_NEW_EA *ea);
NTSTATUS F2WriteFile(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp, PVOID data, ULONG length,
                     PULONG_PTR written, F2_NEED *save); /* What the caller still has to do. */
NTSTATUS F2FlushFile(F2_VCB *v, F2_CCB *c, F2_NEED *save); /* After its pages were written. */
NTSTATUS F2SetInformation(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp);
NTSTATUS F2SetLabel(F2_VCB *v, PIO_STACK_LOCATION sp, const FILE_FS_LABEL_INFORMATION *info);
NTSTATUS F2SetReparse(F2_VCB *v, F2_CCB *c, PIRP irp, PIO_STACK_LOCATION sp);
VOID F2FinishDelete(F2_VCB *v, F2_CCB *c);
/* These release Gate. Afterwards, check the request again. */
NTSTATUS F2WritePages(F2_VCB *v, F2_FCB *f, LONGLONG offset, ULONG length);
NTSTATUS F2WriteAllPages(F2_VCB *v, F2_FCB *only);
CC_FILE_SIZES F2CacheSizes(const F2_FCB *f);
VOID F2StartCache(F2_FCB *f, PFILE_OBJECT file, PCC_FILE_SIZES sizes); /* With Resource held exclusively, without Gate. May raise. */
VOID F2ForgetPages(F2_VCB *v, F2_FCB *f);
VOID F2DropKeptStreams(F2_VCB *v);
VOID F2PurgeIdleStreams(F2_VCB *v, ULONG allowedOpens);
VOID F2PurgeLate(F2_VCB *v); /* At PASSIVE_LEVEL, in a request that Windows did not start inside another. */
VOID F2Unlock(F2_VCB *v);
/* The caller supplies room for F2_NAME_MAX characters. Names that Windows
 * cannot use contain substitutes, which F2EncodeName turns back into the
 * bytes on disk. It writes up to F2_NAME_MAX bytes and returns zero if the
 * name does not fit or is not valid UTF-16. */
#define F2_NAME_SUBSTITUTE 0xF000u
static __inline BOOLEAN F2Forbidden(ULONG c)
{
    return c < 0x20 || c == L'\\' || c == L':' || c == L'<' || c == L'>' ||
           c == L'"' || c == L'|' || c == L'?' || c == L'*';
}
#define F2_IS_SUBSTITUTE(c) ((c) > F2_NAME_SUBSTITUTE && (c) <= F2_NAME_SUBSTITUTE + 0xFFu)
NTSTATUS F2DecodeName(const F2_ENTRY *entry, UNICODE_STRING *name);
ULONG F2EncodeName(PCUNICODE_STRING name, PUCHAR raw);
NTSTATUS F2EaSize(F2_VCB *v, const F2_NODE *node, PULONG size);
NTSTATUS F2QueryEa(F2_VCB *v, F2_CCB *ccb, UCHAR flags, ULONG index,
                   PFILE_GET_EA_INFORMATION list, ULONG listSize, PVOID buffer, ULONG size, PULONG_PTR written);
/* Takes a copy of the request, which it changes. *written is the place of an error. */
NTSTATUS F2SetEa(F2_VCB *v, F2_CCB *ccb, PIO_STACK_LOCATION sp, PVOID list, PULONG_PTR written);
NTSTATUS F2StoreEa(F2_VCB *v, F2_CCB *c, const FILE_OBJECT *file, const UCHAR *entries, ULONG bytes);
NTSTATUS F2QueryFile(F2_VCB *v, PIRP irp, F2_CCB *ccb, PFILE_OBJECT file, FILE_INFORMATION_CLASS type,
                     PVOID buffer, ULONG size, PULONG_PTR written);
NTSTATUS F2QueryVolume(F2_VCB *v, FS_INFORMATION_CLASS type, PVOID buffer, ULONG size,
                       PULONG_PTR written);
NTSTATUS F2QueryDirectory(F2_VCB *v, F2_CCB *ccb, PIO_STACK_LOCATION stack,
                          PVOID buffer, ULONG size, PULONG_PTR written);
