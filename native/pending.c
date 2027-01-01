/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Blocks that still have to go to the disk. The engine never writes to a
 * block that the last checkpoint uses, so they only have to be there before
 * the next one. Until then small requests can grow into large ones. Names
 * and contents go to different logs, hence two runs of adjacent blocks. No
 * block is in both. Gate protects everything here. A reader without Gate looks
 * at the runs as they were when it began. Their blocks stay as they are until
 * it is done, even if they have gone to the disk meanwhile. */

static PUCHAR BlockData(const F2_VCB *v, ULONG run, uint64_t index)
{
    return v->Out.Data + (run * F2_WRITE_BLOCKS + (SIZE_T)index) * F2_BLOCK;
}

/* A run that the disk did not take stays, so that readers still find its
 * blocks. Without memory for the request, the next attempt may succeed. */
static int SendRun(F2_VCB *v, ULONG run)
{
    if (v->Out.Failed) return F2_IO;
    if (!v->Out.Run[run].Count) return F2_OK;
    NTSTATUS status = F2WriteDevice(v, v->Out.Run[run].First, v->Out.Run[run].Count, BlockData(v, run, 0));
    if (NT_SUCCESS(status)) {
        v->Out.Run[run].Count = 0;
        return F2_OK;
    }
    if (status == STATUS_INSUFFICIENT_RESOURCES) return F2_NO_MEMORY;
    v->Out.Failed = TRUE;
    return F2_IO;
}

int F2SendWrites(F2_VCB *v)
{
    int code = v->Out.Failed ? F2_IO : F2_OK;
    for (ULONG run = 0; code == F2_OK && run < F2_WRITE_RUNS; ++run) code = SendRun(v, run);
    return code;
}

VOID F2DropWrites(F2_VCB *v)
{
    for (ULONG run = 0; run < F2_WRITE_RUNS; ++run) v->Out.Run[run].Count = 0;
}

static int QueueBlock(F2_VCB *v, uint64_t block, const uint8_t *data)
{
    ULONG run;
    for (run = 0; run < F2_WRITE_RUNS; ++run) {
        if (block - v->Out.Run[run].First >= v->Out.Run[run].Count) continue;
        RtlCopyMemory(BlockData(v, run, block - v->Out.Run[run].First), data, F2_BLOCK);
        return F2_OK;
    }
    for (run = 0; run < F2_WRITE_RUNS; ++run)
        if (v->Out.Run[run].Count && block == v->Out.Run[run].First + v->Out.Run[run].Count) break;
    if (run == F2_WRITE_RUNS || v->Out.Run[run].Count == F2_WRITE_BLOCKS) {
        /* Start a new run in place of the full one, or of the one that was
         * not used last. */
        if (run == F2_WRITE_RUNS) run = (v->Out.Last + 1) % F2_WRITE_RUNS;
        int code = SendRun(v, run);
        if (code != F2_OK) return code;
        v->Out.Run[run].First = block;
    }
    RtlCopyMemory(BlockData(v, run, v->Out.Run[run].Count++), data, F2_BLOCK);
    v->Out.Last = run;
    return F2_OK;
}

int F2QueueWrites(F2_VCB *v, uint64_t block, uint32_t count, const uint8_t *data)
{
    int code = v->Out.Failed ? F2_IO : F2_OK;
    for (uint32_t i = 0; code == F2_OK && i < count; ++i) code = QueueBlock(v, block + i, data + i * F2_BLOCK);
    return code;
}

/* Copy what the disk does not have yet. TRUE if that is all of it. */
BOOLEAN F2PatchBlocks(const F2_VCB *v, const F2_WRITE_RUN *runs, uint64_t block, uint32_t count, uint8_t *out)
{
    uint64_t found = 0;
    for (ULONG run = 0; run < F2_WRITE_RUNS; ++run) {
        uint64_t start = runs[run].First, first = max(block, start);
        uint64_t end = min(block + count, start + runs[run].Count);
        if (first >= end) continue;
        RtlCopyMemory(out + (SIZE_T)(first - block) * F2_BLOCK, BlockData(v, run, first - start),
                      (SIZE_T)(end - first) * F2_BLOCK);
        found += end - first;
    }
    return found == count;
}
