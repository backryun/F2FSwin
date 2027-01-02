/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Blocks that still have to go to the disk. The engine gives most changes a
 * block that the last checkpoint does not use, so they only have to be there
 * before the next one. Until then small requests can grow into large ones. Names
 * and contents go to different logs, hence two runs of adjacent blocks. When one
 * is full, the disk gets it while the next one grows in another buffer. Whoever
 * needs a buffer only waits if all are on their way.
 *
 * Contents that change in place come after them, in as many runs as they need,
 * and all go to the disk at once. They would only break the other runs. No block
 * is in two of them, because what the last checkpoint uses is not free.
 *
 * Gate protects everything here. A reader without Gate looks at the runs as they
 * were when it began. Their blocks stay as they are until it is done, even if
 * they have gone to the disk meanwhile. The same holds for the disk. */
#define PLACES_START (F2_WRITE_BUFFERS * F2_WRITE_BLOCKS)
#define PLACES_END (PLACES_START + F2_WRITE_BLOCKS)

static PUCHAR BlockData(const F2_VCB *v, const F2_WRITE_RUN *run, uint64_t index)
{
    return v->Out.Data + (run->Data + (SIZE_T)index) * F2_BLOCK;
}

BOOLEAN F2PrepareWrites(F2_VCB *v)
{
    v->Out.Data = ExAllocatePool2(POOL_FLAG_NON_PAGED, PLACES_END * F2_BLOCK, F2_TAG);
    if (!v->Out.Data) return FALSE;
    for (ULONG run = 0; run < F2_WRITE_BUFFERS; ++run) v->Out.Waiting.Run[run].Data = run * F2_WRITE_BLOCKS;
    v->Out.Waiting.Count = F2_WRITE_BUFFERS;
    return TRUE;
}

/* Without memory for the request, this has to work with the one that the volume
 * always has. If even that fails, the next attempt may succeed. */
static int FinishRun(F2_VCB *v, const F2_WRITE_RUN *run, F2_TRANSFER *t)
{
    NTSTATUS status = F2FinishRun(v, t);
    if (status == STATUS_INSUFFICIENT_RESOURCES) status = F2WriteDevice(v, run->First, run->Count, BlockData(v, run, 0));
    if (NT_SUCCESS(status)) return F2_OK;
    if (status == STATUS_INSUFFICIENT_RESOURCES) return F2_NO_MEMORY;
    v->Out.Failed = TRUE;
    return F2_IO;
}

static VOID SendRun(F2_VCB *v, ULONG run)
{
    if (v->Out.Sent[run] || !v->Out.Waiting.Run[run].Count) return;
    F2StartRun(v, &v->Out.Waiting.Run[run], &v->Out.Transfer[run]);
    v->Out.Sent[run] = TRUE;
    v->Out.Turn[run] = v->Out.Turns++;
}

/* A run that the disk did not take stays, so that readers still find its
 * blocks. */
static int AwaitRun(F2_VCB *v, ULONG run)
{
    if (!v->Out.Sent[run]) return F2_OK;
    int code = FinishRun(v, &v->Out.Waiting.Run[run], &v->Out.Transfer[run]);
    v->Out.Sent[run] = FALSE;
    if (code == F2_OK) v->Out.Waiting.Run[run].Count = 0;
    return code;
}

int F2SendPlaces(F2_VCB *v)
{
    F2_TRANSFER transfer[16];
    F2_WAITING *w = &v->Out.Waiting;
    int code = F2_OK;
    if (v->Out.Failed) return F2_IO;
    if (w->Count <= F2_WRITE_BUFFERS) return F2_OK;
    v->Out.Unflushed = TRUE;
    for (ULONG first = F2_WRITE_BUFFERS; first < w->Count; first += RTL_NUMBER_OF(transfer)) {
        ULONG part = min(w->Count - first, RTL_NUMBER_OF(transfer));
        for (ULONG i = 0; i < part; ++i) F2StartRun(v, &w->Run[first + i], &transfer[i]);
        for (ULONG i = 0; i < part; ++i) {
            int result = FinishRun(v, &w->Run[first + i], &transfer[i]);
            if (code == F2_OK || result == F2_IO) code = result;
        }
    }
    if (code == F2_OK) w->Count = F2_WRITE_BUFFERS;
    return code;
}

int F2SendWrites(F2_VCB *v)
{
    int code = F2_IO;
    if (!v->Out.Failed) {
        for (ULONG run = 0; run < F2_WRITE_BUFFERS; ++run) SendRun(v, run);
        code = F2SendPlaces(v);
    }
    for (ULONG run = 0; run < F2_WRITE_BUFFERS; ++run) {
        int result = AwaitRun(v, run);
        if (code == F2_OK || result == F2_IO) code = result;
    }
    return code;
}

/* The disk may still read from the memory, which goes away after this. */
VOID F2DropWrites(F2_VCB *v)
{
    for (ULONG run = 0; run < F2_WRITE_BUFFERS; ++run) {
        if (v->Out.Sent[run]) (void)F2FinishRun(v, &v->Out.Transfer[run]);
        v->Out.Sent[run] = FALSE;
        v->Out.Waiting.Run[run].Count = 0;
    }
    if (v->Out.Data) v->Out.Waiting.Count = F2_WRITE_BUFFERS;
    v->Out.Unflushed = FALSE;
}

/* A buffer for a new run. Not more than one may hold another one that grows. */
static int FindBuffer(F2_VCB *v, PULONG run)
{
    ULONG oldest = F2_WRITE_BUFFERS;
    for (*run = 0; *run < F2_WRITE_BUFFERS; ++*run) {
        if (!v->Out.Waiting.Run[*run].Count) return F2_OK;
        if (v->Out.Sent[*run] && (oldest == F2_WRITE_BUFFERS || v->Out.Turns - v->Out.Turn[*run] >
                                  v->Out.Turns - v->Out.Turn[oldest])) oldest = *run;
    }
    NT_ASSERT(oldest < F2_WRITE_BUFFERS);
    *run = oldest;
    return AwaitRun(v, oldest);
}

static int QueueBlock(F2_VCB *v, uint64_t block, const uint8_t *data)
{
    F2_WRITE_RUN *runs = v->Out.Waiting.Run;
    ULONG run, next = F2_WRITE_BUFFERS, growing = 0;
    for (run = 0; run < F2_WRITE_BUFFERS; ++run) {
        if (block - runs[run].First < runs[run].Count) {
            if (v->Out.Sent[run]) {
                /* The disk could take the new contents first and then the old. */
                int code = AwaitRun(v, run);
                if (code != F2_OK) return code;
                continue;
            }
            RtlCopyMemory(BlockData(v, &runs[run], block - runs[run].First), data, F2_BLOCK);
            return F2_OK;
        }
        if (v->Out.Sent[run] || !runs[run].Count) continue;
        ++growing;
        if (block == runs[run].First + runs[run].Count) next = run;
    }
    if (next == F2_WRITE_BUFFERS || runs[next].Count == F2_WRITE_BLOCKS) {
        /* Start a new run in place of the full one, or of the one that was
         * not used last. */
        if (next < F2_WRITE_BUFFERS) {
            SendRun(v, next);
        } else if (growing >= F2_WRITE_RUNS) {
            for (run = 0; run < F2_WRITE_BUFFERS; ++run) if (run != v->Out.Last) SendRun(v, run);
        }
        int code = FindBuffer(v, &next);
        if (code != F2_OK) return code;
        runs[next].First = block;
    }
    RtlCopyMemory(BlockData(v, &runs[next], runs[next].Count++), data, F2_BLOCK);
    v->Out.Last = next;
    return F2_OK;
}

static int QueuePlace(F2_VCB *v, uint64_t block, const uint8_t *data)
{
    F2_WAITING *w = &v->Out.Waiting;
    for (ULONG run = F2_WRITE_BUFFERS; run < w->Count; ++run) {
        if (block - w->Run[run].First >= w->Run[run].Count) continue;
        RtlCopyMemory(BlockData(v, &w->Run[run], block - w->Run[run].First), data, F2_BLOCK);
        return F2_OK;
    }
    F2_WRITE_RUN *last = w->Count > F2_WRITE_BUFFERS ? &w->Run[w->Count - 1] : NULL;
    ULONG end = last ? last->Data + last->Count : PLACES_START;
    BOOLEAN next = last && block == last->First + last->Count;
    if (end == PLACES_END || (!next && w->Count == RTL_NUMBER_OF(w->Run))) {
        int code = F2SendPlaces(v);
        if (code != F2_OK) return code;
        next = FALSE;
        end = PLACES_START;
    }
    if (!next) {
        last = &w->Run[w->Count++];
        last->First = block;
        last->Count = 0;
        last->Data = end;
    }
    RtlCopyMemory(BlockData(v, last, last->Count++), data, F2_BLOCK);
    return F2_OK;
}

int F2QueueWrites(F2_VCB *v, uint64_t block, uint32_t count, const uint8_t *data)
{
    int code = v->Out.Failed ? F2_IO : F2_OK;
    for (uint32_t i = 0; code == F2_OK && i < count; ++i) code = QueueBlock(v, block + i, data + i * F2_BLOCK);
    return code;
}

int F2QueuePlaces(F2_VCB *v, uint64_t block, uint32_t count, const uint8_t *data)
{
    int code = v->Out.Failed ? F2_IO : F2_OK;
    for (uint32_t i = 0; code == F2_OK && i < count; ++i) code = QueuePlace(v, block + i, data + i * F2_BLOCK);
    return code;
}

/* Copy what the disk does not have yet. TRUE if that is all of it. */
BOOLEAN F2PatchBlocks(const F2_VCB *v, const F2_WAITING *waiting, uint64_t block, uint32_t count, uint8_t *out)
{
    uint64_t found = 0;
    for (const F2_WRITE_RUN *run = waiting->Run; run < waiting->Run + waiting->Count; ++run) {
        uint64_t start = run->First, first = max(block, start);
        uint64_t end = min(block + count, start + run->Count);
        if (first >= end) continue;
        RtlCopyMemory(out + (SIZE_T)(first - block) * F2_BLOCK, BlockData(v, run, first - start),
                      (SIZE_T)(end - first) * F2_BLOCK);
        found += end - first;
    }
    return found == count;
}
