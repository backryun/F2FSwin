/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Raw copies of the filesystem blocks read last, mostly inodes, directory
 * blocks and allocation tables. Opening a path needs several of each, and
 * the parser itself keeps only a few pages. It checks a block from here
 * exactly like one from the disk. A copy stays right until the media is
 * verified again, since every write changes it too. Everybody here holds Gate
 * or a pin on Reads. Changes wait for these pins, and BlocksLock keeps readers
 * from each other. */
#define CHUNK_PAGES 16u /* 64 KiB of paged pool, allocated on demand */
#define MAX_PAGES (CHUNK_PAGES * 256u) /* 16 MiB */
#define BUCKETS 4096u
/* Reading 64 KiB takes a disk little longer than a single block. Neighbors
 * are often needed next, since inodes and tables are stored together. */
#define AROUND 16u
C_ASSERT((AROUND & (AROUND - 1)) == 0 && AROUND * F2_BLOCK >= F2_MAX_BLOCK);

typedef struct _F2_BLOCKS {
    PUCHAR Chunk[MAX_PAGES / CHUNK_PAGES];
    ULONG Count, Limit, Hand;
    USHORT Bucket[BUCKETS]; /* Page number plus one, or zero. */
    struct {
        uint64_t Block;
        USHORT Next;
        BOOLEAN Used; /* Since the hand last passed. */
    } Page[MAX_PAGES];
} BLOCKS;
C_ASSERT(MAX_PAGES < MAXUSHORT);

static PUCHAR PageData(const BLOCKS *b, ULONG page)
{
    return b->Chunk[page / CHUNK_PAGES] + page % CHUNK_PAGES * F2_BLOCK;
}

static ULONG Find(const BLOCKS *b, uint64_t block)
{
    ULONG page = b->Bucket[block % BUCKETS];
    while (page && b->Page[page - 1].Block != block) page = b->Page[page - 1].Next;
    return page;
}

/* Take a new page while the cache may grow, then the first one that was not
 * used since the last pass. Return its number plus one. */
static ULONG TakePage(BLOCKS *b)
{
    if (b->Count < b->Limit) {
        if (b->Count % CHUNK_PAGES == 0)
            b->Chunk[b->Count / CHUNK_PAGES] = ExAllocatePool2(POOL_FLAG_PAGED, CHUNK_PAGES * F2_BLOCK, F2_TAG);
        if (b->Chunk[b->Count / CHUNK_PAGES]) return ++b->Count;
        b->Limit = b->Count; /* Stay at this size when memory is short. */
    }
    if (!b->Count) return 0;
    while (b->Page[b->Hand].Used) {
        b->Page[b->Hand].Used = FALSE;
        b->Hand = (b->Hand + 1) % b->Count;
    }
    ULONG page = b->Hand + 1;
    b->Hand = page % b->Count;
    USHORT *link = &b->Bucket[b->Page[page - 1].Block % BUCKETS];
    while (*link != page) link = &b->Page[*link - 1].Next;
    *link = b->Page[page - 1].Next;
    return page;
}

/* Neighbors that nobody asked for are the first to go. */
static VOID Keep(BLOCKS *b, uint64_t block, const uint8_t *data, BOOLEAN wanted)
{
    ULONG page = Find(b, block);
    if (page) {
        if (wanted) b->Page[page - 1].Used = TRUE;
        return;
    }
    page = TakePage(b);
    if (!page) return;
    RtlCopyMemory(PageData(b, page - 1), data, F2_BLOCK);
    b->Page[page - 1].Block = block;
    b->Page[page - 1].Used = wanted;
    b->Page[page - 1].Next = b->Bucket[block % BUCKETS];
    b->Bucket[block % BUCKETS] = (USHORT)page;
}

int F2CachedRead(F2_VCB *v, const F2_BLOCK_IO *io, F2_READ_BLOCKS read, void *context,
                 uint64_t block, uint32_t count, uint8_t *out)
{
    uint32_t i = 0;
    ExAcquirePushLockShared(&v->BlocksLock);
    BLOCKS *b = v->Blocks;
    for (ULONG page; b && i < count && (page = Find(b, block + i)) != 0; ++i) {
        if (!b->Page[page - 1].Used) b->Page[page - 1].Used = TRUE;
        RtlCopyMemory(out + i * F2_BLOCK, PageData(b, page - 1), F2_BLOCK);
    }
    ExReleasePushLockShared(&v->BlocksLock);
    if (i == count) return F2_OK;

    uint64_t first = block & ~(uint64_t)(AROUND - 1), end = v->Fs.bytes / F2_BLOCK;
    uint32_t total = end - first < AROUND ? (uint32_t)(end - first) : AROUND;
    if (total < count || total > io->BounceBlocks || block - first + count > total ||
        read(context, first, total, io->Bounce) != F2_OK)
        return read(context, block, count, out); /* Report only the requested blocks. */
    /* The parser can pass the transfer buffer itself as the destination.
     * Keep the neighbors before the requested blocks move to its start. */
    const uint8_t *data = io->Bounce;
    ExAcquirePushLockExclusive(&v->BlocksLock);
    if (!v->Blocks && (v->Blocks = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*b), F2_TAG)) != NULL)
        v->Blocks->Limit = MAX_PAGES;
    b = v->Blocks;
    for (i = 0; b && i < total; ++i)
        Keep(b, first + i, data + i * F2_BLOCK, (BOOLEAN)(first + i >= block && first + i < block + count));
    ExReleasePushLockExclusive(&v->BlocksLock);
    RtlMoveMemory(out, data + (block - first) * F2_BLOCK, count * F2_BLOCK);
    return F2_OK;
}

VOID F2UpdateBlocks(F2_VCB *v, uint64_t block, uint32_t count, const uint8_t *data)
{
    ExAcquirePushLockExclusive(&v->BlocksLock);
    for (uint32_t i = 0; v->Blocks && i < count; ++i) {
        ULONG page = Find(v->Blocks, block + i);
        if (page) RtlCopyMemory(PageData(v->Blocks, page - 1), data + i * F2_BLOCK, F2_BLOCK);
    }
    ExReleasePushLockExclusive(&v->BlocksLock);
}

VOID F2DropBlocks(F2_VCB *v)
{
    ExAcquirePushLockExclusive(&v->BlocksLock);
    BLOCKS *b = v->Blocks;
    v->Blocks = NULL;
    ExReleasePushLockExclusive(&v->BlocksLock);
    if (!b) return;
    for (ULONG i = 0; i < RTL_NUMBER_OF(b->Chunk) && b->Chunk[i]; ++i) ExFreePoolWithTag(b->Chunk[i], F2_TAG);
    ExFreePoolWithTag(b, F2_TAG);
}
