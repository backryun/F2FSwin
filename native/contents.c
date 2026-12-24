/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Whole contents of small files, decompressed and verified. Setting up the
 * Windows cache for them costs more than it saves, and Windows can drop the
 * pages of a file as soon as it is closed. Programs often open, read and
 * close the same small files again. Gate protects the list. */
#define MAX_BYTES (32u * 1024u * 1024u) /* Paged pool per volume */
#define BUCKETS 1024u

typedef struct _CONTENT {
    LIST_ENTRY Recent;
    struct _CONTENT *Next;
    ULONG Ino, Block, Size, Cost;
    UCHAR Data[1];
} CONTENT;
typedef struct _F2_CONTENTS {
    LIST_ENTRY Recent; /* Last used first. */
    ULONG Bytes;
    CONTENT *Bucket[BUCKETS];
} CONTENTS;

static CONTENT *Find(const CONTENTS *all, const F2_NODE *node)
{
    CONTENT *file = all ? all->Bucket[node->ino % BUCKETS] : NULL;
    while (file && (file->Ino != node->ino || file->Block != node->block || file->Size != node->size))
        file = file->Next;
    return file;
}

static VOID Remove(CONTENTS *all, CONTENT *file)
{
    CONTENT **link = &all->Bucket[file->Ino % BUCKETS];
    while (*link != file) link = &(*link)->Next;
    *link = file->Next;
    RemoveEntryList(&file->Recent);
    all->Bytes -= file->Cost;
    ExFreePoolWithTag(file, F2_TAG);
}

static BOOLEAN Insert(F2_VCB *v, _When_(return, __drv_aliasesMem) CONTENT *file)
{
    CONTENTS *all = v->Contents;
    if (!all) {
        all = v->Contents = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*all), F2_TAG);
        if (!all) return FALSE;
        InitializeListHead(&all->Recent);
    }
    while (all->Bytes + file->Cost > MAX_BYTES)
        Remove(all, CONTAINING_RECORD(all->Recent.Blink, CONTENT, Recent));
    all->Bytes += file->Cost;
    file->Next = all->Bucket[file->Ino % BUCKETS];
    all->Bucket[file->Ino % BUCKETS] = file;
    InsertHeadList(&all->Recent, &file->Recent);
    return TRUE;
}

static uint32_t Copy(const CONTENT *file, uint64_t offset, PUCHAR out, uint32_t length)
{
    uint32_t count = (uint32_t)min(length, file->Size - offset);
    RtlCopyMemory(out, file->Data + offset, count);
    return count;
}

BOOLEAN F2TrySmallRead(F2_VCB *v, const F2_NODE *node, const F2_VERITY *proof, uint64_t offset,
                       PUCHAR out, uint32_t length, uint32_t *done, PIRP irp)
{
    if (node->size >= F2_CACHE_READ_LIMIT || offset >= node->size || !length) return FALSE;
    CONTENT *file = Find(v->Contents, node);
    if (file) {
        RemoveEntryList(&file->Recent);
        InsertHeadList(&v->Contents->Recent, &file->Recent);
        *done = Copy(file, offset, out, length);
        return TRUE;
    }
    SIZE_T bytes = FIELD_OFFSET(CONTENT, Data) + (SIZE_T)node->size;
    file = ExAllocatePool2(POOL_FLAG_PAGED | POOL_FLAG_UNINITIALIZED, bytes, F2_TAG);
    if (!file) return FALSE;
    file->Ino = node->ino;
    file->Block = node->block;
    file->Size = (ULONG)node->size;
    file->Cost = (ULONG)(bytes > PAGE_SIZE ? ROUND_TO_PAGES(bytes) : bytes);
    /* Damage outside the request must not fail it. The caller reads just
     * the requested range after any error here. */
    ULONG epoch = v->LinkEpoch;
    if (!F2ReadWhole(v, node, proof, file->Data, irp)) {
        ExFreePoolWithTag(file, F2_TAG);
        return FALSE;
    }
    *done = Copy(file, offset, out, length);
    /* F2ReadWhole can release Gate. Another request may have kept the same
     * file, or verification may have dropped everything read before it. */
    if (v->LinkEpoch != epoch || Find(v->Contents, node) || !Insert(v, file))
        ExFreePoolWithTag(file, F2_TAG);
    return TRUE;
}

VOID F2DropContents(F2_VCB *v)
{
    CONTENTS *all = v->Contents;
    if (!all) return;
    while (!IsListEmpty(&all->Recent)) Remove(all, CONTAINING_RECORD(all->Recent.Flink, CONTENT, Recent));
    v->Contents = NULL;
    ExFreePoolWithTag(all, F2_TAG);
}
