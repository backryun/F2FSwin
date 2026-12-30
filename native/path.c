/* SPDX-License-Identifier: GPL-3.0-only */
#include "fsd.h"

/* Linux folds the name on disk. Undo any substitutes first. Without strict
 * encoding it compares invalid UTF-8 byte for byte, as for an empty key. */
static int FoldName(PCUNICODE_STRING name, uint8_t *key)
{
    ULONG units = name->Length / sizeof(WCHAR), i = 0;
    while (i < units && !F2_IS_SUBSTITUTE(name->Buffer[i])) ++i;
    if (i == units) return f2_fold_name(name->Buffer, units, key);
    UCHAR raw[F2_NAME_MAX];
    ULONG bytes = F2EncodeName(name, raw);
    if (!bytes) return -1;
    int length = f2_fold_utf8(raw, bytes, key);
    return length < 0 ? 0 : length;
}

NTSTATUS F2NameKey(const F2_VCB *v, PCUNICODE_STRING name, F2_NAME_KEY *key)
{
    key->Length = FoldName(name, key->Bytes);
    if (key->Length < 0 || (!key->Length && (v->Fs.encoding_flags & F2_ENCODING_STRICT)))
        return STATUS_OBJECT_NAME_INVALID;
    return STATUS_SUCCESS;
}

BOOLEAN F2MatchesKey(const F2_NAME_KEY *key, PCUNICODE_STRING name)
{
    if (key->Length <= 0) return FALSE;
    uint8_t bytes[F2_KEY_BYTES];
    int length = FoldName(name, bytes);
    return length == key->Length && RtlEqualMemory(bytes, key->Bytes, (SIZE_T)length);
}

typedef struct {
    WCHAR Buffer[F2_NAME_MAX];
    USHORT Length;
} F2_SPELLING;

/* A non-casefolded F2FS hash cannot locate other Windows spellings.
 * Keep a single complete large-directory index per volume, built only
 * during an otherwise necessary scan. Small parents do not evict it.
 * Every new name needs such a scan, so the index stays when a file comes or
 * goes, and only the row changes. Whenever that is not certain to be right,
 * drop it. The next scan builds another one. */
#define NAME_BUCKETS 4096u
#define NAME_PAGE_BYTES 65536u
#define NAME_PAGES 128u /* 8 MiB, over 100,000 typical names */
typedef struct _CHILD_ROW {
    struct _CHILD_ROW *Next, *NextId;
    ULONG Ino, Hash;
    USHORT Bytes;
    WCHAR Name[1];
} CHILD_ROW;
typedef struct _CHILD_PAGE {
    struct _CHILD_PAGE *Older;
    ULONG Used;
} CHILD_PAGE;
typedef struct _F2_NAMES {
    ULONG Ino, Pages, Building;
    uint64_t NextCursor;
    CHILD_PAGE *Page;
    /* One exact absolute prefix for this index, including the last slash. */
    F2_NODE Directory;
    USHORT PrefixBytes;
    BOOLEAN Sensitive;
    WCHAR Prefix[512];
    CHILD_ROW *Bucket[NAME_BUCKETS];
    USHORT ParentBytes;
    WCHAR Parent[512];
    CHILD_ROW *ById[NAME_BUCKETS];
} NAMES;

VOID F2DropNames(F2_VCB *v)
{
    NAMES *names = v->Names;
    if (!names) return;
    v->Names = NULL;
    while (names->Page) {
        CHILD_PAGE *page = names->Page;
        names->Page = page->Older;
        ExFreePoolWithTag(page, F2_TAG);
    }
    ExFreePoolWithTag(names, F2_TAG);
}

static BOOLEAN AddName(NAMES *names, ULONG ino, PCUNICODE_STRING name)
{
    ULONG hash;
    if (!NT_SUCCESS(RtlHashUnicodeString(name, TRUE, HASH_STRING_ALGORITHM_X65599, &hash))) return FALSE;
    ULONG bytes = (FIELD_OFFSET(CHILD_ROW, Name) + name->Length + 7u) & ~7u;
    CHILD_PAGE *page = names->Page;
    if (!page || bytes > NAME_PAGE_BYTES - page->Used) {
        if (names->Pages >= NAME_PAGES) return FALSE;
        page = ExAllocatePool2(POOL_FLAG_PAGED, NAME_PAGE_BYTES, F2_TAG);
        if (!page) return FALSE;
        page->Used = sizeof(*page);
        page->Older = names->Page;
        names->Page = page;
        ++names->Pages;
    }
    CHILD_ROW *row = (CHILD_ROW *)((PUCHAR)page + page->Used);
    page->Used += bytes;
    row->Ino = ino;
    row->Hash = hash;
    row->Bytes = name->Length;
    RtlCopyMemory(row->Name, name->Buffer, name->Length);
    row->Next = names->Bucket[hash % NAME_BUCKETS];
    names->Bucket[hash % NAME_BUCKETS] = row;
    row->NextId = names->ById[ino % NAME_BUCKETS];
    names->ById[ino % NAME_BUCKETS] = row;
    return TRUE;
}

/* After any change, the copy of the directory's inode may be old, and with
 * another name for a directory above it, the paths as well. */
VOID F2ForgetPaths(F2_VCB *v)
{
    if (v->Names) v->Names->PrefixBytes = v->Names->ParentBytes = 0;
}

/* The index of this directory, if there is one, and a name on the disk in the
 * spelling of the index. It does not have names that Windows cannot show. */
static NAMES *IndexOf(F2_VCB *v, ULONG parent, const UCHAR *raw, ULONG bytes, PUNICODE_STRING name)
{
    NAMES *names = v->Names;
    if (!names) return NULL;
    if (names->Building == parent) {
        /* The listing may already be past the place of this name. */
        F2DropNames(v);
        return NULL;
    }
    if (names->Ino != parent) return NULL;
    F2_ENTRY entry;
    entry.length = (uint16_t)bytes;
    RtlCopyMemory(entry.name, raw, bytes);
    return NT_SUCCESS(F2DecodeName(&entry, name)) ? names : NULL;
}

/* Call both right after the engine has done it, with the name on the disk. */
VOID F2NameAdded(F2_VCB *v, ULONG parent, const UCHAR *raw, ULONG bytes, ULONG ino)
{
    WCHAR wide[F2_NAME_MAX];
    UNICODE_STRING name = { 0, sizeof(wide), wide };
    /* The number of a deleted directory can come back for a new one. */
    if (v->Names && (v->Names->Ino == ino || v->Names->Building == ino)) F2DropNames(v);
    NAMES *names = IndexOf(v, parent, raw, bytes, &name);
    if (names && !AddName(names, ino, &name)) F2DropNames(v);
}

VOID F2NameRemoved(F2_VCB *v, ULONG parent, const UCHAR *raw, ULONG bytes)
{
    WCHAR wide[F2_NAME_MAX];
    UNICODE_STRING name = { 0, sizeof(wide), wide };
    ULONG hash;
    NAMES *names = IndexOf(v, parent, raw, bytes, &name);
    if (!names) return;
    if (NT_SUCCESS(RtlHashUnicodeString(&name, TRUE, HASH_STRING_ALGORITHM_X65599, &hash))) {
        for (CHILD_ROW **link = &names->Bucket[hash % NAME_BUCKETS]; *link; link = &(*link)->Next) {
            CHILD_ROW *row = *link;
            if (row->Hash != hash || row->Bytes != name.Length ||
                !RtlEqualMemory(row->Name, name.Buffer, name.Length)) continue;
            *link = row->Next;
            for (link = &names->ById[row->Ino % NAME_BUCKETS]; *link != row;) link = &(*link)->NextId;
            *link = row->NextId;
            return; /* Its memory stays with the page. */
        }
    }
    F2DropNames(v);
}

/* Keep the listed parent separate from the spelling-sensitive lookup
 * prefix. It is never a shortcut for resolving a path supplied by a user. */
VOID F2IndexParent(F2_VCB *v, const F2_CCB *parent)
{
    NAMES *names = v->Names;
    if (!names || !names->Ino || names->Ino != parent->Fcb->Node.ino ||
        names->ParentBytes || parent->ThroughLink || !parent->Name.Length ||
        parent->Name.Length > sizeof(names->Parent) || parent->Name.Buffer[0] != L'\\') return;
    RtlCopyMemory(names->Parent, parent->Name.Buffer, parent->Name.Length);
    names->ParentBytes = parent->Name.Length;
}

/* A complete enumeration proves reachability. Never look up an arbitrary
 * caller-supplied inode in the NAT. Ambiguous rows use the normal walk. */
NTSTATUS F2OpenListedId(F2_VCB *v, ULONG ino, F2_CCB *c, F2_NODE *node)
{
    NAMES *names = v->Names;
    if (!names || !names->Ino || !names->ParentBytes || ino == v->Fs.root.ino)
        return STATUS_NOT_FOUND;
    const CHILD_ROW *match = NULL;
    for (const CHILD_ROW *p = names->ById[ino % NAME_BUCKETS]; p; p = p->NextId) {
        if (p->Ino != ino) continue;
        if (match) return STATUS_NOT_FOUND;
        match = p;
    }
    if (!match) return STATUS_NOT_FOUND;
    F2_NODE found;
    int rc = f2_inode(&v->Fs, match->Ino, &found);
    if (rc != F2_OK) return F2Status(v, rc);
    if (found.kind != F2_FILE || found.links != 1 || found.unsupported) return STATUS_NOT_FOUND;
    ULONG prefix = names->ParentBytes;
    ULONG slash = prefix > sizeof(WCHAR) ? sizeof(WCHAR) : 0;
    ULONG bytes = prefix + slash + match->Bytes;
    PWCHAR full = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes + sizeof(WCHAR), F2_TAG);
    if (!full) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(full, names->Parent, prefix);
    if (slash) full[prefix / sizeof(WCHAR)] = L'\\';
    RtlCopyMemory((PUCHAR)full + prefix + slash, match->Name, match->Bytes);
    c->Name.Buffer = full;
    c->Name.Length = (USHORT)bytes;
    c->Name.MaximumLength = (USHORT)(bytes + sizeof(WCHAR));
    c->ParentIno = names->Ino;
    *node = found;
    return STATUS_SUCCESS;
}

/* Directory queries may restart, skip entries, interleave handles or retry
 * the last row of a short buffer. Only extend an unbroken prefix from zero.
 * Ino stays zero until the parser reports EOF at the end of that prefix. */
VOID F2IndexName(F2_VCB *v, const F2_NODE *dir, uint64_t cursor, uint64_t next,
                 const F2_ENTRY *entry, PCUNICODE_STRING name)
{
    NAMES *names = v->Names;
    if (dir->casefold || dir->inline_data || dir->size <= 2u * v->Fs.block_size) return;
    if (names && names->Ino == dir->ino) return;
    if (!names || names->Building != dir->ino) {
        if (cursor || !entry) return;
        F2DropNames(v);
        names = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*names), F2_TAG);
        if (!names) return;
        names->Building = dir->ino;
        v->Names = names;
    }
    if (cursor != names->NextCursor) return;
    if (!entry) {
        names->Ino = dir->ino;
        names->Building = 0;
    } else if (name && !AddName(names, entry->ino, name)) {
        F2DropNames(v);
    } else {
        names->NextCursor = next;
    }
}

static int Probe(F2_VCB *v, F2_NODE *dir, PCUNICODE_STRING part, const F2_NAME_KEY *key, F2_ENTRY *entry)
{
    UCHAR raw[F2_NAME_MAX];
    ULONG bytes = F2EncodeName(part, raw);
    if (!bytes) return F2_END;
    const UCHAR *hashName = key && key->Length > 0 ? key->Bytes : raw;
    ULONG hashBytes = key && key->Length > 0 ? (ULONG)key->Length : bytes;
    return f2_lookup_exact(&v->Fs, dir, raw, bytes, hashName, hashBytes, entry);
}

/* Exact matches take precedence. Do not pick a file arbitrarily if multiple
 * on-disk names have the same case-insensitive spelling. */
static NTSTATUS SearchChild(F2_VCB *v, F2_NODE *node, PCUNICODE_STRING part, BOOLEAN sensitive,
                            F2_SPELLING *spelling)
{
    F2_ENTRY entry;
    WCHAR wide[F2_NAME_MAX + 1];
    F2_NAME_KEY key;
    UNICODE_STRING candidate = { 0, sizeof(wide), wide };
    uint64_t cursor = 0;
    uint32_t found = 0;
    BOOLEAN ambiguous = FALSE;
    BOOLEAN fold = node->casefold && !sensitive;
    if (fold) {
        NTSTATUS status = F2NameKey(v, part, &key);
        if (!NT_SUCCESS(status)) return status;
    }

    BOOLEAN large = !node->inline_data && node->size > 2u * v->Fs.block_size;
    BOOLEAN indexed = FALSE, building = FALSE;
    CHILD_ROW *row = NULL;
    ULONG hash = 0;
    if (large && !node->casefold && v->Names && v->Names->Ino == node->ino) {
        if (NT_SUCCESS(RtlHashUnicodeString(part, TRUE, HASH_STRING_ALGORITHM_X65599, &hash))) {
            indexed = TRUE;
            row = v->Names->Bucket[hash % NAME_BUCKETS];
        }
    }
    if (large && !indexed) {
        int rc = Probe(v, node, part, fold ? &key : NULL, &entry);
        if (rc == F2_OK) {
            NTSTATUS status = F2DecodeName(&entry, &candidate);
            if (NT_SUCCESS(status) && RtlEqualUnicodeString(&candidate, part, FALSE)) {
                if (spelling) {
                    spelling->Length = candidate.Length;
                    RtlCopyMemory(spelling->Buffer, candidate.Buffer, candidate.Length);
                }
                return F2Status(v, F2ChildInode(v, entry.ino, node));
            }
        } else if (rc != F2_END) {
            return F2Status(v, rc);
        }
        if (!node->casefold && !sensitive) {
            F2DropNames(v);
            v->Names = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(NAMES), F2_TAG);
            building = v->Names != NULL;
        }
    }
    for (;;) {
        if (indexed) {
            while (row && row->Hash != hash) row = row->Next;
            if (!row) break;
            candidate.Buffer = row->Name;
            candidate.Length = candidate.MaximumLength = row->Bytes;
            entry.ino = row->Ino;
            row = row->Next;
        } else {
            int rc = f2_next(&v->Fs, node, &cursor, &entry);
            if (rc == F2_END) {
                if (building) v->Names->Ino = node->ino;
                break;
            }
            if (rc != F2_OK) {
                if (building) F2DropNames(v);
                return F2Status(v, rc);
            }
            NTSTATUS status = F2DecodeName(&entry, &candidate);
            if (status == STATUS_OBJECT_NAME_INVALID) continue;
            if (!NT_SUCCESS(status)) {
                if (building) F2DropNames(v);
                return status;
            }
            if (building && !AddName(v->Names, entry.ino, &candidate)) {
                F2DropNames(v);
                building = FALSE;
            }
        }
        BOOLEAN exact = RtlEqualUnicodeString(&candidate, part, FALSE);
        if (!exact) {
            if (sensitive) continue;
            if (fold ? !F2MatchesKey(&key, &candidate) : !RtlEqualUnicodeString(&candidate, part, TRUE))
                continue;
        }
        ambiguous = !exact && found != 0;
        found = entry.ino;
        if (spelling) {
            spelling->Length = candidate.Length;
            RtlCopyMemory(spelling->Buffer, candidate.Buffer, candidate.Length);
        }
        if (exact) {
            if (building) F2DropNames(v);
            break;
        }
    }
    if (ambiguous) return STATUS_OBJECT_NAME_COLLISION;
    if (!found) return STATUS_OBJECT_NAME_NOT_FOUND;
    return F2Status(v, F2ChildInode(v, found, node));
}

static NTSTATUS Child(F2_VCB *v, F2_NODE *node, PCUNICODE_STRING part, BOOLEAN sensitive,
                      F2_SPELLING *spelling)
{
    if (node->kind != F2_DIR) return STATUS_NOT_A_DIRECTORY;
    if (node->unsupported) return STATUS_NOT_SUPPORTED;
    ULONG parent = node->ino;
    if (F2FindChild(v, parent, sensitive, part, node)) {
        if (spelling) {
            spelling->Length = part->Length;
            RtlCopyMemory(spelling->Buffer, part->Buffer, part->Length);
        }
        return STATUS_SUCCESS;
    }
    NTSTATUS status = SearchChild(v, node, part, sensitive, spelling);
    if (NT_SUCCESS(status) && spelling && spelling->Length == part->Length &&
        RtlEqualMemory(spelling->Buffer, part->Buffer, part->Length))
        F2KeepChild(v, parent, sensitive, part, node);
    return status;
}

NTSTATUS F2Lookup(F2_VCB *v, ULONG parent, PCUNICODE_STRING name, BOOLEAN sensitive, F2_NODE *node,
                  UNICODE_STRING *found)
{
    F2_SPELLING spelling;
    int code = f2_inode(&v->Fs, parent, node);
    if (code != F2_OK) return F2Status(v, code);
    NTSTATUS status = Child(v, node, name, sensitive, &spelling);
    if (!NT_SUCCESS(status)) return status;
    if (spelling.Length > found->MaximumLength) return STATUS_NAME_TOO_LONG;
    RtlCopyMemory(found->Buffer, spelling.Buffer, spelling.Length);
    found->Length = spelling.Length;
    return STATUS_SUCCESS;
}

/* Resolve Linux paths here, never in the Windows object namespace. The
 * byte queue grows backwards so nested links precede the remaining path.
 * Only links need this scratch space. Nothing points to it after the walk. */
#define F2_LINK_HOPS 40u
typedef struct {
    uint8_t Pending[F2_PATH_BYTES];
    WCHAR Path[F2_PATH_BYTES / sizeof(WCHAR) + 1];
    F2_SPELLING Spelling;
} LINK_WORK;

typedef struct {
    ULONG Hops, Lookups;
} LINK_LIMIT;

static NTSTATUS Ascend(F2_VCB *v, LINK_WORK *work, ULONG *length, F2_NODE *node, LINK_LIMIT *limit)
{
    if (*length <= 1) return STATUS_ACCESS_DENIED;
    /* The prefix contains only resolved, exact names. Reopen it from this
     * volume's root instead of trusting an on-disk ".." or parent hint. */
    ULONG n = *length;
    while (n > 1 && work->Path[n - 1] != L'\\') --n;
    if (n > 1) --n;
    *length = n;
    *node = v->Fs.root;
    for (ULONG i = 1; i < n; ++i) {
        ULONG start = i;
        while (i < n && work->Path[i] != L'\\') ++i;
        USHORT bytes = (USHORT)((i - start) * sizeof(WCHAR));
        UNICODE_STRING part = {bytes, bytes, work->Path + start};
        if (++limit->Lookups > F2_PATH_BYTES / sizeof(WCHAR)) return STATUS_NAME_TOO_LONG;
        NTSTATUS status = Child(v, node, &part, TRUE, NULL);
        if (!NT_SUCCESS(status)) return status;
        if (node->kind != F2_DIR || node->unsupported) return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS WalkLink(F2_VCB *v, const F2_NODE *parent, F2_NODE *node, LINK_WORK *work,
                         ULONG *length, LINK_LIMIT *limit)
{
    F2_NODE directory = *parent;
    ULONG pos = sizeof(work->Pending);
    for (;;) {
        if (node->unsupported) return STATUS_NOT_SUPPORTED;
        if (node->kind == F2_SYMLINK) {
            if (++limit->Hops > F2_LINK_HOPS) return STATUS_REPARSE_POINT_NOT_RESOLVED;
            if (node->size > pos) return STATUS_NAME_TOO_LONG;
            pos -= (ULONG)node->size;
            uint32_t got;
            int code = f2_readlink(&v->Fs, node, work->Pending + pos, (ULONG)node->size, &got);
            if (code != F2_OK) return F2Status(v, code);
            if (!got || got != node->size) return STATUS_FILE_CORRUPT_ERROR;
            if (work->Pending[pos] == '/') {
                if (got > 1 && work->Pending[pos + 1] == '/') return STATUS_OBJECT_NAME_INVALID;
                directory = v->Fs.root;
                *length = 1;
            }
            *node = directory;
        }
        if (pos == sizeof(work->Pending)) return STATUS_SUCCESS;
        if (node->kind != F2_DIR) return STATUS_NOT_A_DIRECTORY;
        while (pos < sizeof(work->Pending) && work->Pending[pos] == '/') ++pos;
        if (pos == sizeof(work->Pending)) return STATUS_SUCCESS;

        ULONG start = pos;
        while (pos < sizeof(work->Pending) && work->Pending[pos] != '/') ++pos;
        ULONG count = pos - start;
        const uint8_t *p = work->Pending + start;
        if (count == 1 && p[0] == '.') continue;
        if (count == 2 && p[0] == '.' && p[1] == '.') {
            NTSTATUS status = Ascend(v, work, length, node, limit);
            if (!NT_SUCCESS(status)) return status;
            continue;
        }
        if (count > F2_NAME_MAX) return STATUS_OBJECT_NAME_INVALID;
        F2_ENTRY entry;
        entry.length = (uint16_t)count;
        RtlCopyMemory(entry.name, p, count);
        WCHAR wide[F2_NAME_MAX + 1];
        UNICODE_STRING part = {0, sizeof(wide), wide};
        NTSTATUS status = F2DecodeName(&entry, &part);
        if (!NT_SUCCESS(status)) return status;
        directory = *node;
        if (++limit->Lookups > F2_PATH_BYTES / sizeof(WCHAR)) return STATUS_NAME_TOO_LONG;
        /* Linux link text follows the policy of each directory on disk. */
        status = Child(v, node, &part, !directory.casefold, &work->Spelling);
        if (!NT_SUCCESS(status)) return status;
        if (node->kind == F2_SYMLINK) continue;

        ULONG chars = work->Spelling.Length / sizeof(WCHAR);
        if (*length + (*length > 1 ? 1u : 0u) + chars > F2_PATH_BYTES / sizeof(WCHAR))
            return STATUS_NAME_TOO_LONG;
        if (*length > 1) work->Path[(*length)++] = L'\\';
        RtlCopyMemory(work->Path + *length, work->Spelling.Buffer, work->Spelling.Length);
        *length += chars;
    }
}

/* On success the caller owns the resolved name, including any unparsed
 * Windows suffix. The resolved prefix always uses on-disk spelling. */
static NTSTATUS Follow(F2_VCB *v, const F2_NODE *parent, PCWCH base, ULONG chars,
                       F2_NODE *node, LINK_LIMIT *limit, UNICODE_STRING *result,
                       PCWCH tail, ULONG remaining, ULONG *resume)
{
    if (!chars || !base || *base != L'\\' || chars > F2_PATH_BYTES / sizeof(WCHAR))
        return STATUS_OBJECT_PATH_INVALID;
    LINK_WORK *work = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*work), F2_TAG);
    if (!work) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(work->Path, base, chars * sizeof(WCHAR));
    NTSTATUS status = WalkLink(v, parent, node, work, &chars, limit);
    if (NT_SUCCESS(status) && result) {
        /* Root already ends in a slash. The suffix starts after the original
         * separator, so no duplicate separator is needed there. */
        if (remaining && chars > 1) work->Path[chars++] = L'\\';
        ULONG bytes = (chars + remaining) * sizeof(WCHAR);
        if (bytes > F2_PATH_BYTES) {
            status = STATUS_NAME_TOO_LONG;
        } else {
            PWCHAR path = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes + sizeof(WCHAR), F2_TAG);
            if (!path) {
                status = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                RtlCopyMemory(path, work->Path, chars * sizeof(WCHAR));
                if (remaining) RtlCopyMemory(path + chars, tail, remaining * sizeof(WCHAR));
                result->Buffer = path;
                result->Length = (USHORT)bytes;
                result->MaximumLength = (USHORT)(bytes + sizeof(WCHAR));
                *resume = chars;
            }
        }
    }
    ExFreePoolWithTag(work, F2_TAG);
    return status;
}

static BOOLEAN TargetReadError(NTSTATUS status)
{
    return status == STATUS_FILE_CORRUPT_ERROR || status == STATUS_IO_DEVICE_ERROR ||
           status == STATUS_DEVICE_DATA_ERROR || status == STATUS_CRC_ERROR;
}

static BOOLEAN Unresolved(NTSTATUS status)
{
    return status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_OBJECT_PATH_NOT_FOUND ||
           status == STATUS_NOT_A_DIRECTORY || status == STATUS_ACCESS_DENIED ||
           status == STATUS_OBJECT_NAME_INVALID || status == STATUS_REPARSE_POINT_NOT_RESOLVED ||
           status == STATUS_NAME_TOO_LONG || status == STATUS_NOT_SUPPORTED || TargetReadError(status);
}

NTSTATUS F2LinkDirectory(F2_VCB *v, const F2_CCB *parent, const F2_NODE *link, BOOLEAN *directory)
{
    LINK_LIMIT limit = {0};
    F2_NODE target = *link;
    NTSTATUS status = Follow(v, &parent->Fcb->Node, parent->Name.Buffer,
        parent->Name.Length / sizeof(WCHAR), &target, &limit, NULL, NULL, 0, NULL);
    *directory = NT_SUCCESS(status) && target.kind == F2_DIR;
    /* A bad target does not invalidate the directory entry itself. */
    return Unresolved(status) ? STATUS_SUCCESS : status;
}

/* A Unicode match can grow or shrink the component. Only the untouched
 * suffix is moved. Grow geometrically for paths with many expanding names. */
static NTSTATUS SetSpelling(UNICODE_STRING *path, ULONG start, ULONG end, const F2_SPELLING *name)
{
    ULONG prefix = start * sizeof(WCHAR);
    ULONG suffix = end * sizeof(WCHAR);
    ULONG tail = path->Length - suffix;
    ULONG bytes = prefix + name->Length + tail;
    if (bytes > F2_PATH_BYTES) return STATUS_NAME_TOO_LONG;
    PWCHAR buffer = path->Buffer;
    if (bytes + sizeof(WCHAR) > path->MaximumLength) {
        ULONG capacity = max(bytes + sizeof(WCHAR), 2u * path->MaximumLength);
        capacity = min(capacity, F2_PATH_BYTES + sizeof(WCHAR));
        buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, capacity, F2_TAG);
        if (!buffer) return STATUS_INSUFFICIENT_RESOURCES;
        RtlCopyMemory(buffer, path->Buffer, prefix);
        path->MaximumLength = (USHORT)capacity;
    }
    /* The name buffers always reserve a trailing WCHAR. Move it with the
     * suffix even for a final component that shrinks. */
    if (buffer != path->Buffer || prefix + name->Length != suffix)
        RtlMoveMemory((PUCHAR)buffer + prefix + name->Length, path->Buffer + end, tail + sizeof(WCHAR));
    RtlCopyMemory(buffer + start, name->Buffer, name->Length);
    if (buffer != path->Buffer) ExFreePoolWithTag(path->Buffer, F2_TAG);
    path->Buffer = buffer;
    path->Length = (USHORT)bytes;
    return STATUS_SUCCESS;
}

NTSTATUS F2Resolve(F2_VCB *v, PIRP irp, PIO_STACK_LOCATION sp, F2_CCB *c, F2_NODE *node)
{
    PFILE_OBJECT file = sp->FileObject;
    PFILE_OBJECT relative = file->RelatedFileObject;
    UNICODE_STRING supplied = file->FileName;
    BOOLEAN sensitive = BooleanFlagOn(sp->Flags, SL_CASE_SENSITIVE);
    F2_CCB *parent = NULL;
    ULONG base = 0, slash = 0;
    if (supplied.Length % sizeof(WCHAR) || (supplied.Length && !supplied.Buffer))
        return STATUS_OBJECT_NAME_INVALID;
    if (relative) {
        if (relative->Vpb != v->Vpb || !relative->FsContext2)
            return STATUS_INVALID_PARAMETER;
        parent = relative->FsContext2;
        if (parent->Cleaned || parent->Fcb != relative->FsContext)
            return STATUS_FILE_CLOSED;
    }
    if (FlagOn(sp->Parameters.Create.Options, FILE_OPEN_BY_FILE_ID))
        return F2OpenId(v, irp, &supplied, c, node);

    /* FileStreamInformation advertises one unnamed data stream. Strip its
     * explicit type before resolving the file so aliases share one FCB.
     * Never reinterpret a named stream as the contents of the base file. */
    BOOLEAN dataStream = FALSE;
    for (ULONG i = 0; i < supplied.Length / sizeof(WCHAR); ++i) {
        /* cmd.exe opens "*.txt" and expects this status before it searches. */
        if (supplied.Buffer[i] != L':') {
            if (supplied.Buffer[i] != L'\\' && F2Forbidden(supplied.Buffer[i])) return STATUS_OBJECT_NAME_INVALID;
            continue;
        }
        static const UNICODE_STRING type = RTL_CONSTANT_STRING(L"::$DATA");
        USHORT length = (USHORT)(supplied.Length - i * sizeof(WCHAR));
        UNICODE_STRING suffix = { length, length, supplied.Buffer + i };
        if (!i || supplied.Buffer[i - 1] == L'\\' || !RtlEqualUnicodeString(&suffix, &type, TRUE))
            return STATUS_OBJECT_NAME_INVALID;
        supplied.Length -= length;
        dataStream = TRUE;
        break;
    }
    if (parent) {
        if (supplied.Length && (supplied.Buffer[0] == L'\\' || parent->Volume ||
            parent->Fcb->Node.kind != F2_DIR)) return STATUS_OBJECT_PATH_INVALID;
        base = parent->Name.Length;
        c->ThroughLink = parent->ThroughLink;
        if (!supplied.Length) c->ParentIno = parent->ParentIno;
        if (supplied.Length && base > sizeof(WCHAR)) slash = sizeof(WCHAR);
    } else if (supplied.Length && supplied.Buffer[0] != L'\\') {
        return STATUS_OBJECT_PATH_SYNTAX_BAD;
    }

    if (!supplied.Length && (!parent || parent->Volume)) {
        RtlZeroMemory(node, sizeof(*node));
        node->size = v->Fs.bytes;
        node->kind = F2_FILE;
        c->Volume = TRUE;
        return STATUS_SUCCESS;
    }
    *node = parent ? parent->Fcb->Node : v->Fs.root;
    BOOLEAN trailing = (supplied.Length >= sizeof(WCHAR) &&
        (parent || supplied.Length > sizeof(WCHAR)) &&
        supplied.Buffer[supplied.Length / sizeof(WCHAR) - 1] == L'\\');
    if (trailing) supplied.Length -= sizeof(WCHAR);
    ULONG bytes = base + slash + supplied.Length;
    if (bytes > F2_PATH_BYTES) return STATUS_NAME_TOO_LONG;
    PWCHAR full = ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes + sizeof(WCHAR), F2_TAG);
    if (!full) return STATUS_INSUFFICIENT_RESOURCES;
    c->Name.Buffer = full;
    c->Name.MaximumLength = (USHORT)(bytes + sizeof(WCHAR));
    if ((base && !NT_SUCCESS(RtlAppendUnicodeStringToString(&c->Name, &parent->Name))) ||
        (slash && !NT_SUCCESS(RtlAppendUnicodeToString(&c->Name, L"\\"))) ||
        (supplied.Length && !NT_SUCCESS(RtlAppendUnicodeStringToString(&c->Name, &supplied))) ||
        c->Name.Length != bytes)
        return STATUS_NAME_TOO_LONG;
    ULONG n = bytes / sizeof(WCHAR);
    ULONG pos = relative ? (base + slash) / sizeof(WCHAR) : 1;
    /* Copying siblings would otherwise reload the same ancestors and evict
     * the child's NAT page on every open. Only skip complete components.
     * The normal lookup still handles the final name and any links. */
    NAMES *index = v->Names;
    if (!relative && index && index->PrefixBytes && index->Sensitive == sensitive &&
        bytes > index->PrefixBytes && RtlEqualMemory(full, index->Prefix, index->PrefixBytes)) {
        *node = index->Directory;
        pos = index->PrefixBytes / sizeof(WCHAR);
    }
    LINK_LIMIT limit = {0};
    while (pos < n) {
        ULONG start = pos;
        while (pos < n && full[pos] != L'\\') ++pos;
        if (pos == start || pos - start > F2_NAME_MAX) return STATUS_OBJECT_NAME_INVALID;
        UNICODE_STRING part;
        part.Length = part.MaximumLength = (USHORT)((pos - start) * sizeof(WCHAR));
        part.Buffer = full + start;
        F2_NODE directory = *node;
        F2_SPELLING spelling;
        NTSTATUS status = Child(v, node, &part, sensitive, &spelling);
        if (status == STATUS_OBJECT_NAME_NOT_FOUND && pos < n) return STATUS_OBJECT_PATH_NOT_FOUND;
        /* A new file can take this name. */
        if (status == STATUS_OBJECT_NAME_NOT_FOUND) c->ParentIno = directory.ino;
        if (!NT_SUCCESS(status)) return status;
        status = SetSpelling(&c->Name, start, pos, &spelling);
        if (!NT_SUCCESS(status)) return status;
        full = c->Name.Buffer;
        pos = start + spelling.Length / sizeof(WCHAR);
        n = c->Name.Length / sizeof(WCHAR);
        if (node->kind != F2_SYMLINK) {
            if (pos == n) c->ParentIno = directory.ino;
            ++pos;
            /* Child can replace the index. Never retain an alias, a path
             * rewritten by case folding, or a path reached through a link. */
            index = v->Names;
            if (!relative && !c->ThroughLink && pos < n && node->kind == F2_DIR &&
                index && index->Ino == node->ino && pos <= RTL_NUMBER_OF(index->Prefix) &&
                pos * sizeof(WCHAR) <= supplied.Length &&
                RtlEqualMemory(full, supplied.Buffer, pos * sizeof(WCHAR))) {
                index->Directory = *node;
                index->Sensitive = sensitive;
                index->PrefixBytes = (USHORT)(pos * sizeof(WCHAR));
                RtlCopyMemory(index->Prefix, full, index->PrefixBytes);
            }
            continue;
        }

        F2_NODE target = *node;
        UNICODE_STRING resolved = {0};
        /* A rename replaces the link and not what it leads to. */
        BOOLEAN noFollow = pos == n && (FlagOn(sp->Parameters.Create.Options, FILE_OPEN_REPARSE_POINT) ||
                                        FlagOn(sp->Flags, SL_OPEN_TARGET_DIRECTORY));
        ULONG next = pos < n ? pos + 1 : n;
        status = Follow(v, &directory, full, start == 1 ? 1 : start - 1, &target, &limit,
                        &resolved, full + next, n - next, &pos);
        if (noFollow) {
            if (!NT_SUCCESS(status) && !Unresolved(status)) return status;
            c->ParentIno = directory.ino;
            if (TargetReadError(status)) c->LinkError = status;
            c->LinkDirectory = NT_SUCCESS(status) && target.kind == F2_DIR;
            c->LinkTarget = resolved;
            break;
        }
        if (!NT_SUCCESS(status)) {
            if (status == STATUS_OBJECT_NAME_NOT_FOUND && next < n) return STATUS_OBJECT_PATH_NOT_FOUND;
            return status;
        }
        ExFreePoolWithTag(full, F2_TAG);
        c->Name = resolved;
        c->ThroughLink = TRUE;
        full = resolved.Buffer;
        n = resolved.Length / sizeof(WCHAR);
        *node = target;
    }
    if (trailing && node->kind != F2_DIR && !c->LinkDirectory) return STATUS_NOT_A_DIRECTORY;
    if (node->unsupported || node->kind == F2_SPECIAL) return STATUS_NOT_SUPPORTED;
    if (dataStream && node->kind != F2_FILE) return STATUS_OBJECT_NAME_NOT_FOUND;
    return STATUS_SUCCESS;
}

/* Project the verified destination as a relative Windows symlink. Never
 * return a drive, object-manager name or unvalidated on-disk path. */
NTSTATUS F2GetReparse(F2_CCB *c, PVOID buffer, ULONG size, PULONG_PTR written)
{
    *written = 0;
    if (!c || c->Volume || !c->Fcb || c->Fcb->Node.kind != F2_SYMLINK)
        return STATUS_NOT_A_REPARSE_POINT;
    if (!c->LinkTarget.Buffer)
        return c->LinkError ? c->LinkError : STATUS_REPARSE_POINT_NOT_RESOLVED;

    PCWCH src = c->Name.Buffer, dst = c->LinkTarget.Buffer;
    ULONG n = c->Name.Length / sizeof(WCHAR);
    ULONG m = c->LinkTarget.Length / sizeof(WCHAR);
    /* Express the destination from the directory containing the link. */
    ULONG base = n;
    while (base > 1 && src[base - 1] != L'\\') --base;
    ULONG start = 1;
    while (start < base && start < m) {
        ULONG i = start;
        while (i < base && src[i] != L'\\' && i < m && src[i] == dst[i]) ++i;
        if (i == base || src[i] != L'\\' || (i < m && dst[i] != L'\\')) break;
        start = i + 1;
    }
    ULONG up = 0;
    for (ULONG i = start; i < base; ++i)
        if (src[i] == L'\\') ++up;
    /* A caller may combine this name with the original alias path. Its
     * parent need not be the parent of the resolved directory. */
    if (up && c->ThroughLink) return STATUS_REPARSE_POINT_NOT_RESOLVED;
    ULONG suffix = start < m ? m - start : 0;
    ULONG chars = suffix + 3 * up;
    if (!suffix) chars = up ? chars - 1 : 1;
    ULONG bytes = chars * sizeof(WCHAR);
    ULONG header = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);
    ULONG total = header + 2 * bytes;
    if (total > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) return STATUS_NAME_TOO_LONG;
    if (!buffer || size < total) return STATUS_BUFFER_TOO_SMALL;

    PREPARSE_DATA_BUFFER data = buffer;
    RtlZeroMemory(data, header);
    data->ReparseTag = IO_REPARSE_TAG_SYMLINK;
    data->ReparseDataLength = (USHORT)(total - REPARSE_DATA_BUFFER_HEADER_SIZE);
    data->SymbolicLinkReparseBuffer.Flags = SYMLINK_FLAG_RELATIVE;
    data->SymbolicLinkReparseBuffer.SubstituteNameLength = (USHORT)bytes;
    data->SymbolicLinkReparseBuffer.PrintNameOffset = (USHORT)bytes;
    data->SymbolicLinkReparseBuffer.PrintNameLength = (USHORT)bytes;
    PWCHAR p = data->SymbolicLinkReparseBuffer.PathBuffer;
    ULONG offset = 0;
    for (ULONG i = 0; i < up; ++i) {
        p[offset++] = L'.';
        p[offset++] = L'.';
        if (i + 1 < up || suffix) p[offset++] = L'\\';
    }
    if (suffix) RtlCopyMemory(p + offset, dst + start, suffix * sizeof(WCHAR));
    else if (!up) p[0] = L'.';
    RtlCopyMemory(p + chars, p, bytes);
    *written = total;
    return STATUS_SUCCESS;
}
