/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Blocks that still have to go to the disk. The engine gives most changes a
 * block that the last checkpoint does not use, so they only have to be there
 * before the next one. Until then small requests can grow into large ones. Names
 * and contents go to different logs, hence two runs of adjacent blocks.
 *
 * Contents that change in place come after them, in as many runs as they need,
 * and all go to the disk at once. They would only break the other runs. No block
 * is in two of them, because what the last checkpoint uses is not free.
 *
 * Gate protects everything here. A reader without Gate looks at the runs as they
 * were when it began. Their blocks stay as they are until it is done, even if
 * they have gone to the disk meanwhile. */
#define PLACES_START (F2_WRITE_RUNS * F2_WRITE_BLOCKS)
#define PLACES_END (PLACES_START + F2_WRITE_BLOCKS)

static PUCHAR BlockData(const F2_VCB *v, const F2_WRITE_RUN *run, uint64_t index)
{
    return v->Out.Data + (run->Data + (SIZE_T)index) * F2_BLOCK;
}

BOOLEAN F2PrepareWrites(F2_VCB *v)
{
    v->Out.Data = ExAllocatePool2(POOL_FLAG_NON_PAGED, PLACES_END * F2_BLOCK, F2_TAG);
    if (!v->Out.Data) return FALSE;
    for (ULONG run = 0; run < F2_WRITE_RUNS; ++run) v->Out.Waiting.Run[run].Data = run * F2_WRITE_BLOCKS;
    v->Out.Waiting.Count = F2_WRITE_RUNS;
    return TRUE;
}

static int SendResult(F2_VCB *v, NTSTATUS status)
{
    if (NT_SUCCESS(status)) return F2_OK;
    if (status == STATUS_INSUFFICIENT_RESOURCES) return F2_NO_MEMORY;
    v->Out.Failed = TRUE;
    return F2_IO;
}

/* A run that the disk did not take stays, so that readers still find its
 * blocks. Without memory for the request, the next attempt may succeed. */
static int SendRun(F2_VCB *v, F2_WRITE_RUN *run)
{
    if (v->Out.Failed) return F2_IO;
    if (!run->Count) return F2_OK;
    int code = SendResult(v, F2WriteDevice(v, run->First, run->Count, BlockData(v, run, 0)));
    if (code == F2_OK) run->Count = 0;
    return code;
}

int F2SendPlaces(F2_VCB *v)
{
    F2_WAITING *w = &v->Out.Waiting;
    if (v->Out.Failed) return F2_IO;
    if (w->Count <= F2_WRITE_RUNS) return F2_OK;
    v->Out.Unflushed = TRUE;
    int code = SendResult(v, F2WriteRuns(v, w->Run + F2_WRITE_RUNS, w->Count - F2_WRITE_RUNS));
    if (code == F2_OK) w->Count = F2_WRITE_RUNS;
    return code;
}

int F2SendWrites(F2_VCB *v)
{
    int code = v->Out.Failed ? F2_IO : F2_OK;
    for (ULONG run = 0; code == F2_OK && run < F2_WRITE_RUNS; ++run) code = SendRun(v, &v->Out.Waiting.Run[run]);
    return code == F2_OK ? F2SendPlaces(v) : code;
}

VOID F2DropWrites(F2_VCB *v)
{
    for (ULONG run = 0; run < F2_WRITE_RUNS; ++run) v->Out.Waiting.Run[run].Count = 0;
    if (v->Out.Data) v->Out.Waiting.Count = F2_WRITE_RUNS;
    v->Out.Unflushed = FALSE;
}

static int QueueBlock(F2_VCB *v, uint64_t block, const uint8_t *data)
{
    F2_WRITE_RUN *runs = v->Out.Waiting.Run;
    ULONG run;
    for (run = 0; run < F2_WRITE_RUNS; ++run) {
        if (block - runs[run].First >= runs[run].Count) continue;
        RtlCopyMemory(BlockData(v, &runs[run], block - runs[run].First), data, F2_BLOCK);
        return F2_OK;
    }
    for (run = 0; run < F2_WRITE_RUNS; ++run)
        if (runs[run].Count && block == runs[run].First + runs[run].Count) break;
    if (run == F2_WRITE_RUNS || runs[run].Count == F2_WRITE_BLOCKS) {
        /* Start a new run in place of the full one, or of the one that was
         * not used last. */
        if (run == F2_WRITE_RUNS) run = (v->Out.Last + 1) % F2_WRITE_RUNS;
        int code = SendRun(v, &runs[run]);
        if (code != F2_OK) return code;
        runs[run].First = block;
    }
    RtlCopyMemory(BlockData(v, &runs[run], runs[run].Count++), data, F2_BLOCK);
    v->Out.Last = run;
    return F2_OK;
}

static int QueuePlace(F2_VCB *v, uint64_t block, const uint8_t *data)
{
    F2_WAITING *w = &v->Out.Waiting;
    for (ULONG run = F2_WRITE_RUNS; run < w->Count; ++run) {
        if (block - w->Run[run].First >= w->Run[run].Count) continue;
        RtlCopyMemory(BlockData(v, &w->Run[run], block - w->Run[run].First), data, F2_BLOCK);
        return F2_OK;
    }
    F2_WRITE_RUN *last = w->Count > F2_WRITE_RUNS ? &w->Run[w->Count - 1] : NULL;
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
