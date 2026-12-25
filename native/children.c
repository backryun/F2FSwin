/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Names that were found before, with the inode behind each. Opening a file
 * looks up every directory on its path, and each step decodes an inode and
 * searches the directory again. A result stays right until something on the
 * volume changes or the media is verified again. Gate protects everything. */
#define BUCKETS 8192u
#define PAGE_BYTES 65536u /* Paged pool, allocated on demand */
#define MAX_PAGES 64u     /* 4 MiB, over 20,000 typical names */

typedef struct _CHILD {
    struct _CHILD *Next;
    ULONG Parent, Hash;
    USHORT Bytes;
    BOOLEAN Sensitive;
    F2_NODE Node;
    WCHAR Name[1];
} CHILD;
typedef struct _F2_CHILDREN {
    PUCHAR Page[MAX_PAGES]; /* Filled in turn. A full round replaces the oldest page. */
    ULONG Used[MAX_PAGES], Current;
    CHILD *Bucket[BUCKETS];
} CHILDREN;

static ULONG RowBytes(ULONG name)
{
    return (FIELD_OFFSET(CHILD, Name) + name + 7u) & ~7u;
}

static ULONG HashName(ULONG parent, PCUNICODE_STRING name)
{
    ULONG hash = parent;
    for (ULONG i = 0; i < name->Length / sizeof(WCHAR); ++i) hash = hash * 65599u + name->Buffer[i];
    return hash ^ hash >> 15;
}

static CHILD *Find(const CHILDREN *all, ULONG parent, BOOLEAN sensitive, PCUNICODE_STRING name, ULONG hash)
{
    CHILD *row = all ? all->Bucket[hash % BUCKETS] : NULL;
    while (row && (row->Hash != hash || row->Parent != parent || row->Sensitive != sensitive ||
                   row->Bytes != name->Length || !RtlEqualMemory(row->Name, name->Buffer, row->Bytes)))
        row = row->Next;
    return row;
}

BOOLEAN F2FindChild(const F2_VCB *v, ULONG parent, BOOLEAN sensitive, PCUNICODE_STRING name, F2_NODE *node)
{
    const CHILD *row = Find(v->Children, parent, sensitive, name, HashName(parent, name));
    if (row) *node = row->Node;
    return row != NULL;
}

/* Take room at the end of the current page, or start the next one. */
static CHILD *TakeRow(CHILDREN *all, ULONG bytes)
{
    ULONG page = all->Current;
    if (all->Page[page] && bytes > PAGE_BYTES - all->Used[page]) {
        page = all->Current = (page + 1) % MAX_PAGES;
        for (ULONG at = 0; at < all->Used[page];) {
            CHILD *old = (CHILD *)(all->Page[page] + at);
            CHILD **link = &all->Bucket[old->Hash % BUCKETS];
            while (*link != old) link = &(*link)->Next;
            *link = old->Next;
            at += RowBytes(old->Bytes);
        }
        all->Used[page] = 0;
    }
    if (!all->Page[page]) {
        all->Page[page] = ExAllocatePool2(POOL_FLAG_PAGED, PAGE_BYTES, F2_TAG);
        if (!all->Page[page]) return NULL;
    }
    CHILD *row = (CHILD *)(all->Page[page] + all->Used[page]);
    all->Used[page] += bytes;
    return row;
}

/* Lookups with and without case sensitivity can differ in what they reject. */
VOID F2KeepChild(F2_VCB *v, ULONG parent, BOOLEAN sensitive, PCUNICODE_STRING name, const F2_NODE *node)
{
    CHILDREN *all = v->Children;
    if (!all) {
        all = v->Children = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*all), F2_TAG);
        if (!all) return;
    }
    CHILD *row = TakeRow(all, RowBytes(name->Length));
    if (!row) return;
    row->Parent = parent;
    row->Sensitive = sensitive;
    row->Hash = HashName(parent, name);
    row->Bytes = name->Length;
    row->Node = *node;
    RtlCopyMemory(row->Name, name->Buffer, name->Length);
    row->Next = all->Bucket[row->Hash % BUCKETS];
    all->Bucket[row->Hash % BUCKETS] = row;
}

VOID F2DropChildren(F2_VCB *v)
{
    CHILDREN *all = v->Children;
    if (!all) return;
    v->Children = NULL;
    for (ULONG i = 0; i < MAX_PAGES && all->Page[i]; ++i) ExFreePoolWithTag(all->Page[i], F2_TAG);
    ExFreePoolWithTag(all, F2_TAG);
}
