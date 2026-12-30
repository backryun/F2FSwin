/* SPDX-License-Identifier: GPL-3.0-only */
/* Read-only reconstruction after the newest complete checkpoint. All
 * state belongs to the candidate mount. No writeback or block allocation. */
#define LOG_FSYNC 2u
#define LOG_DENTRY 4u
#define WARM_NODE 1u

/* Heap sort keeps stack use constant. Chronological indices break ties
 * so records for one inode or nid stay in their original log order. */
enum order { ORPHAN_ID, LOG_INODE, LOG_NID, LOG_POSITION, DATA_BLOCK,
             LOG_PARENT, LOG_HASH, LOG_REPLACED };

static int before(const F2_VOLUME *v, enum order key, uint32_t a, uint32_t b)
{
    if (key == ORPHAN_ID) return a < b;
    if (key == DATA_BLOCK) return v->runs[a].first < v->runs[b].first;
    const F2_LOG_NODE *x = &v->log[a], *y = &v->log[b];
    if (key == LOG_PARENT || key == LOG_HASH) {
        if (x->parent != y->parent) return x->parent < y->parent;
        if (key == LOG_HASH && x->name_hash != y->name_hash) return x->name_hash < y->name_hash;
    } else if (key == LOG_REPLACED) {
        if (x->replaced != y->replaced) return x->replaced < y->replaced;
    } else if (key == LOG_NID) {
        if (x->nid != y->nid) return x->nid < y->nid;
    } else {
        if (x->ino != y->ino) return x->ino < y->ino;
        if (key == LOG_POSITION && (x->flags >> 3) != (y->flags >> 3))
            return (x->flags >> 3) < (y->flags >> 3);
    }
    return a < b;
}

static void sift_index(const F2_VOLUME *v, enum order key, uint32_t *ids, uint32_t root, uint32_t count)
{
    uint32_t value = ids[root];
    while (root < count / 2) {
        uint32_t child = root * 2 + 1;
        if (child + 1 < count && before(v, key, ids[child], ids[child + 1])) ++child;
        if (!before(v, key, value, ids[child])) break;
        ids[root] = ids[child];
        root = child;
    }
    ids[root] = value;
}

static void sort_index(const F2_VOLUME *v, enum order key, uint32_t *ids, uint32_t count)
{
    if (count < 2) return;
    for (uint32_t i = count / 2; i; --i)
        sift_index(v, key, ids, i - 1, count);
    for (uint32_t i = count - 1; i; --i) {
        uint32_t last = ids[i];
        ids[i] = ids[0];
        ids[0] = last;
        sift_index(v, key, ids, 0, i);
    }
}

static int recover_orphans(F2_VOLUME *v, const uint8_t *head, F2_GROW grow)
{
    uint32_t start = v->checkpoint_block + v->payload + 1;
    if (start == v->summary_start) return F2_OK;
    /* parse_checkpoint bounds the whole pack to one 512-block segment.
     * Only the last block can be partial. Check its trailer first to
     * allocate exactly enough space for the complete index. */
    uint32_t blocks = v->summary_start - start;
    uint32_t slots = (v->block_size - 16) / 4;
    uint32_t total = 0;
    int sorted = 1;
    for (uint32_t index = blocks; index; --index) {
        int status = load_page(v, start + index - 1, CP_OTHER_PAGE);
        if (status != F2_OK) return status;
        const uint8_t *list = v->scratch[CP_OTHER_PAGE];
        const uint8_t *tail = list + v->block_size - 16;
        uint32_t count = le32(tail + 8);
        if (le32(tail) || le16(tail + 4) != index || le16(tail + 6) != blocks ||
            !count || count > slots || (index != blocks && count != slots) || le32(tail + 12))
            return F2_BAD;
        uint32_t base = (index - 1) * slots;
        if (index == blocks) {
            total = base + count;
            /* At least the root inode must remain linked. */
            if (total >= le32(head + 148) || total >= le32(head + 144) ||
                total >= v->main_end - v->main_blk)
                return F2_BAD;
            for (uint32_t i = count; i < slots; ++i)
                if (le32(list + i * 4)) return F2_BAD;
            v->orphans = grow ? grow(v->context, NULL, 0, total * (uint32_t)sizeof(uint32_t)) : NULL;
            if (!v->orphans) return F2_NO_MEMORY;
        }
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t ino = le32(list + i * 4);
            if (ino <= 3 || !valid_nid(v, ino)) return F2_BAD;
            v->orphans[base + i] = ino;
        }
    }
    for (uint32_t i = 1; i < total; ++i)
        if (v->orphans[i] < v->orphans[i - 1]) { sorted = 0; break; }
    if (!sorted) sort_index(v, ORPHAN_ID, v->orphans, total);
    for (uint32_t i = 1; i < total; ++i)
        if (v->orphans[i] == v->orphans[i - 1]) return F2_BAD;

    /* Publish the count only after validation. map_node must still be
     * able to read the unlinked inodes while checking their identities. */
    for (uint32_t i = 0; i < total; ++i) {
        uint32_t ino = v->orphans[i], block;
        int status = map_node(v, ino, ino, 0, INODE_PAGE, &block, NULL);
        if (status != F2_OK) return status;
        F2_NODE node;
        status = parse_inode(v, ino, block, v->scratch[INODE_PAGE], INODE_ORPHAN, &node);
        if (status != F2_OK) return status;
    }
    v->recovery.orphan_count = total;
    return F2_OK;
}

/* A previous clean unmount can still be the latest checkpoint after a
 * remount and crash. Probe its next warm-node slot as well. */
static int scan_log(F2_VOLUME *v, const uint8_t *head, F2_GROW grow)
{
    uint32_t segment = le32(head + CP_CUR_NODE_SEG + 4 * WARM_NODE);
    uint32_t next = le16(head + CP_CUR_NODE_OFF + 2 * WARM_NODE);
    if (segment >= main_segments(v) || next >= BLOCKS_PER_SEGMENT) return F2_BAD;
    uint32_t block = v->main_blk + segment * BLOCKS_PER_SEGMENT + next;
    uint64_t expected = v->cp_version;
    if (v->cp_flags & CP_CRC_RECOVERY)
        expected |= (uint64_t)le32(head + le32(head + CP_CRC)) << 32;
    uint64_t mask = (v->cp_flags & CP_NOCRC_RECOVERY) ? UINT32_MAX : UINT64_MAX;
    F2_RECOVERY *view = &v->recovery;
    uint32_t capacity = 0;
    for (;;) {
        if (!is_main(v, block)) return F2_BAD;
        int status = load_page(v, block, CP_OTHER_PAGE);
        if (status != F2_OK) return status;
        const uint8_t *p = v->scratch[CP_OTHER_PAGE];
        const uint8_t *footer = p + NODE_FOOTER(v);
        int stale = (le64(footer + 12) & mask) != (expected & mask);
        if (stale && !view->count) return F2_OK;
        uint32_t relative = block - v->main_blk;
        uint32_t current = relative / BLOCKS_PER_SEGMENT;
        const uint8_t *sit;
        status = sit_record(v, current, &sit);
        if (status != F2_OK) return status;
        if (current == segment) {
            if (relative % BLOCKS_PER_SEGMENT < next ||
                le16(sit) >> SIT_TYPE_SHIFT != DATA_SUMMARIES + WARM_NODE ||
                msb_bit(sit + 2, relative % BLOCKS_PER_SEGMENT))
                return F2_BAD;
        } else {
            /* After a segment switch the old SIT type is stale. The
             * segment must have been empty and outside every CP cursor. */
            if (le16(sit) & SIT_COUNT_MASK) return F2_BAD;
            for (unsigned j = 0; j < NODE_SUMMARIES; ++j)
                if (current == le32(head + CP_CUR_NODE_SEG + 4 * j) ||
                    current == v->current_data[j].segment) return F2_BAD;
        }
        if (stale) return F2_OK;
        if (view->count == F2_LOG_MAX) return F2_UNSUPPORTED;
        if (!(v->cp_flags & CP_CRC_RECOVERY) || (v->cp_flags & CP_NOCRC_RECOVERY) ||
            head[CP_ALLOC_TYPE + DATA_SUMMARIES + WARM_NODE] != ALLOC_LFS)
            return F2_UNSUPPORTED;
        /* A clean mount never allocates a log. Only the records need to
         * survive growth. Build the trailing indices after the last read. */
        if (view->count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            if (capacity > F2_LOG_MAX) capacity = F2_LOG_MAX;
            uint32_t bytes = capacity * (uint32_t)(sizeof(*v->log) + 5 * sizeof(uint32_t));
            uint32_t used = view->count * (uint32_t)sizeof(*v->log);
            void *padded = grow ? grow(v->context, v->log, used, bytes) : NULL;
            if (!padded) return F2_NO_MEMORY;
            v->log = padded;
        }
        F2_LOG_NODE *r = &v->log[view->count++];
        memset(r, 0, sizeof(*r));
        r->block = block;
        r->nid = le32(footer);
        r->ino = le32(footer + 4);
        r->flags = le32(footer + 8);
        r->crc = crc32(SUPER_MAGIC, p, v->block_size);
        if (!valid_nid(v, r->nid) || !valid_nid(v, r->ino) || r->ino == 3 || r->nid == 3 ||
            ((r->nid == r->ino) != ((r->flags >> 3) == 0)) || is_orphan(v, r->ino))
            return F2_BAD;
        if (r->nid == r->ino) {
            /* parse_inode checks the CRC when present. A short inode
             * must never opt out on a volume that requires it. Without
             * extra attributes the same bytes can be a data address. */
            if ((v->features & FEATURE_INODE_CHECKSUM) &&
                (!(p[3] & INODE_FLAG_EXTRA) || le16(p + INODE_ADDR_START) < 12))
                return F2_UNSUPPORTED;
            F2_NODE node;
            status = parse_inode(v, r->ino, block, p, 0, &node);
            if (status != F2_OK) return status;
            r->xattr_nid = node.xattr_nid;
            r->pages = (uint32_t)((node.size + v->block_size - 1) / v->block_size);
            r->first = node.inline_data ? UINT32_MAX : node.addresses;
            for (unsigned k = 0; k < 5; ++k) r->roots[k] = le32(p + INODE_NIDS(v) + 4 * k);
        }
        uint32_t following = le32(footer + 20);
        /* Even the terminator must be a possible next allocation. A
         * backwards link into the checkpoint is not an old log tail. */
        if (!is_main(v, following)) return F2_BAD;
        if ((following - v->main_blk) / BLOCKS_PER_SEGMENT == current) {
            if (following != block + 1) return F2_BAD;
        } else if ((following - v->main_blk) % BLOCKS_PER_SEGMENT ||
                   relative % BLOCKS_PER_SEGMENT != BLOCKS_PER_SEGMENT - 1) {
            return F2_UNSUPPORTED;
        } else {
            uint32_t dest = (following - v->main_blk) / BLOCKS_PER_SEGMENT;
            if (dest == segment) return F2_BAD;
            for (uint32_t i = 0; i < view->count; ++i)
                if ((v->log[i].block - v->main_blk) / BLOCKS_PER_SEGMENT == dest)
                    return F2_BAD;
        }
        block = following;
    }
}

/* Convert the footer node offset back into a leaf position. Internal
 * node numbers occupy gaps in the sequence and cannot carry file data. */
typedef struct {
    uint32_t slot, root, middle, child, index, ordinal;
} LOG_PATH;

static int leaf_path(const F2_VOLUME *v, uint32_t offset, LOG_PATH *path)
{
    uint32_t n = POINTERS(v);
    uint32_t twice = 5 + 2 * n;
    if (!offset || offset == 3 || offset == twice) return 0;
    if (offset <= 2) {
        path->slot = offset - 1;
        path->ordinal = path->slot;
    } else if (offset < twice) {
        uint32_t group = (offset - 3) / (n + 1);
        path->slot = 2 + group;
        path->root = 3 + group * (n + 1);
        if (path->root == offset) return 0;
        path->index = offset - path->root - 1;
        path->ordinal = 2 + group * n + path->index;
    } else {
        path->slot = 4;
        path->root = twice;
        path->child = (offset - twice - 1) / (n + 1);
        path->middle = twice + 1 + path->child * (n + 1);
        if (path->child >= n || path->middle == offset) return 0;
        path->index = offset - path->middle - 1;
        path->ordinal = 2 + 2 * n + path->child * n + path->index;
    }
    return 1;
}

/* The entry in the inode through which the file reaches a leaf. */
static uint32_t leaf_slot(const F2_VOLUME *v, const F2_LOG_NODE *r)
{
    LOG_PATH path = {0};
    return leaf_path(v, r->flags >> 3, &path) ? path.slot : 0;
}

/* Whether the log has a leaf that its inode names and the checkpoint does not
 * know. */
static int check_saved(F2_VOLUME *v, uint32_t ino, uint32_t nid, int *missing)
{
    uint32_t owner, old = 0;
    uint8_t version;
    if (!nid) return F2_OK;
    int status = checkpoint_nat(v, nid, &owner, &old, &version);
    if (status != F2_OK || old) return status;
    for (uint32_t i = 0; i < v->recovery.count; ++i)
        if (v->log[i].ino == ino && v->log[i].nid == nid) return F2_OK;
    *missing = 1;
    return F2_OK;
}

/* A value may span the inode and its external node. When a later inode
 * keeps that node without a new external write, the prefix must still
 * match the one paired with it. Never join two generations of a value. */
static int check_xattr_prefix(F2_VOLUME *v, const F2_LOG_NODE *latest,
                              const F2_LOG_NODE *prior)
{
    F2_NODE old, current;
    int status;
    if (prior) {
        status = load_page(v, prior->block, NODE_PAGE);
        if (status != F2_OK) return status;
        const uint8_t *p = v->scratch[NODE_PAGE];
        if (crc32(SUPER_MAGIC, p, v->block_size) != prior->crc) return F2_BAD;
        status = parse_inode(v, prior->ino, prior->block, p, 0, &old);
    } else {
        status = f2_inode(v, latest->ino, &old);
    }
    if (status != F2_OK) return status;
    if (old.xattr_nid != latest->xattr_nid) return F2_BAD;
    status = load_page(v, latest->block, CP_OTHER_PAGE);
    if (status != F2_OK) return status;
    const uint8_t *p = v->scratch[CP_OTHER_PAGE];
    if (crc32(SUPER_MAGIC, p, v->block_size) != latest->crc) return F2_BAD;
    status = parse_inode(v, latest->ino, latest->block, p, 0, &current);
    if (status != F2_OK) return status;
    if (old.xattr_words != current.xattr_words) return F2_UNSUPPORTED;
    uint32_t bytes = old.xattr_words * 4u;
    uint32_t start = INODE_NIDS(v) - bytes;
    return memcmp(v->scratch[prior ? NODE_PAGE : INODE_PAGE] + start, p + start, bytes)
        ? F2_UNSUPPORTED : F2_OK;
}

/* The same for a change to attributes that already had a node. */
static int check_unfinished_xattr(F2_VOLUME *v, const F2_LOG_NODE *inode, int *missing)
{
    const F2_LOG_NODE *external = NULL, *prior = NULL;
    for (uint32_t i = v->recovery.count; i; --i) {
        const F2_LOG_NODE *r = &v->log[i - 1];
        if (r->ino != inode->ino) continue;
        if (!external && (r->flags >> 3) == XATTR_NODE_OFFSET) external = r;
        else if (external && r->nid == r->ino) prior = r;
        if (prior) break;
    }
    if (external > inode) return F2_OK;
    int status = check_xattr_prefix(v, inode, prior);
    if (status != F2_UNSUPPORTED) return status == F2_IO ? status : F2_OK;
    *missing = 1;
    return F2_OK;
}

/* A power cut can interrupt an fsync, so that only a part of the nodes at the
 * end of the log is there. Nobody was told that this file is safe. Leave out
 * an inode without the new leaves that it names, and nodes without the inode
 * that would name them. Everywhere else, this means damage. The levels above
 * the leaves are never in the log. Without any leaf, they are most likely
 * empty, because the file was cut after somebody wrote there. */
static int drop_unfinished(F2_VOLUME *v)
{
    F2_RECOVERY *view = &v->recovery;
    while (view->count) {
        uint32_t ino = v->log[view->count - 1].ino, first = view->count, roots[6] = {0};
        const F2_LOG_NODE *inode = NULL;
        int missing = 0;
        for (; first && v->log[first - 1].ino == ino; --first)
            if (!inode && v->log[first - 1].nid == ino) inode = &v->log[first - 1];
        uint32_t end = inode ? (uint32_t)(inode - v->log) + 1 : first;
        for (uint32_t i = first; !inode && i; --i)
            if (v->log[i - 1].nid == ino) inode = &v->log[i - 1];
        if (inode) {
            memcpy(roots, inode->roots, sizeof(inode->roots));
            roots[5] = inode->xattr_nid;
        } else {
            uint32_t owner, block;
            uint8_t version;
            int status = checkpoint_nat(v, ino, &owner, &block, &version);
            if (status == F2_OK && block) {
                F2_NODE node;
                status = f2_inode(v, ino, &node);
                for (unsigned k = 0; status == F2_OK && k < 5; ++k)
                    roots[k] = le32(v->scratch[INODE_PAGE] + INODE_NIDS(v) + 4 * k);
                roots[5] = node.xattr_nid;
            }
            if (status != F2_OK) return status;
        }
        uint32_t count = view->count;
        for (uint32_t i = end; i < view->count; ++i) {
            const F2_LOG_NODE *r = &v->log[i];
            LOG_PATH path = {0};
            int xattrs = (r->flags >> 3) == XATTR_NODE_OFFSET;
            if (r->nid == ino) continue;
            if (!xattrs && !leaf_path(v, r->flags >> 3, &path)) return F2_BAD;
            uint32_t slot = xattrs ? 5 : path.slot;
            if (slot < 2 || xattrs ? roots[slot] == r->nid : roots[slot] != 0) continue;
            view->count = i;
            break;
        }
        if (end > first) {
            for (unsigned k = 0; !missing && k < 6; ++k) {
                if (k >= 2 && k < 5) continue;
                int status = check_saved(v, ino, roots[k], &missing);
                if (status != F2_OK) return status;
            }
            if (!missing && inode->xattr_nid) {
                int status = check_unfinished_xattr(v, inode, &missing);
                if (status != F2_OK) return status;
            }
            if (missing) view->count = end - 1;
        }
        if (view->count == count) return F2_OK;
    }
    return F2_OK;
}

/* The latest inode can omit the dentry bit set by an earlier fsync. */
static int inherit_dentry(F2_VOLUME *v, F2_LOG_NODE *r, const F2_LOG_NODE *prior)
{
    if (!(prior->flags & LOG_FSYNC)) return F2_UNSUPPORTED;
    int rc = load_page(v, prior->block, NODE_PAGE);
    if (rc != F2_OK) return rc;
    rc = load_page(v, r->block, CP_OTHER_PAGE);
    if (rc != F2_OK) return rc;
    const uint8_t *a = v->scratch[NODE_PAGE], *b = v->scratch[CP_OTHER_PAGE];
    uint32_t n = le32(a + 88);
    if (crc32(SUPER_MAGIC, a, v->block_size) != prior->crc ||
        crc32(SUPER_MAGIC, b, v->block_size) != r->crc ||
        le32(a + 68) != le32(b + 68) || !n || n > 255 ||
        memcmp(a + 84, b + 84, 8 + n)) return F2_BAD;
    r->flags |= LOG_DENTRY;
    return F2_OK;
}

/* Walk one owner's committed records backwards. Clearing i_xattr_nid
 * retires every older xattr page, even when a later creation used a
 * different nid. Keep those pages in the log for media verification. */
static int select_xattrs(F2_VOLUME *v, uint32_t *limit, uint32_t first, uint32_t end)
{
    const F2_LOG_NODE *latest = NULL, *external = NULL, *prior = NULL;
    int cleared = 0;
    while (end > first) {
        uint32_t i = v->by_path[--end];
        if (!limit[i]) continue;
        const F2_LOG_NODE *r = &v->log[i];
        if (r->nid == r->ino) {
            if (!latest) latest = r;
            if (external && !prior) prior = r;
            if (!r->xattr_nid) {
                if (latest->xattr_nid && !external) return F2_BAD;
                cleared = 1;
            }
        } else if ((r->flags >> 3) == XATTR_NODE_OFFSET) {
            if (r->flags & LOG_DENTRY) return F2_BAD;
            if (cleared) limit[i] = 0;
            else if (!external) external = r;
        }
    }
    if (!latest) return F2_OK;
    if (external && external->nid != latest->xattr_nid) return F2_BAD;
    if (latest->xattr_nid && (!external || latest > external))
        return check_xattr_prefix(v, latest, prior);
    return F2_OK;
}

/* Take records out of an index that turned out to be obsolete. */
static uint32_t keep_selected(const F2_VOLUME *v, uint32_t *ids, uint32_t count)
{
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (v->log[ids[i]].selected) ids[kept++] = ids[i];
    return kept;
}

/* A leaf goes when its file is cut before it, and when the file grows again,
 * another one takes its place. Linux logs neither, but the inode names all
 * nodes at the top. Its sizes tell about the ones below. Refuse what stays
 * ambiguous. A cut that no fsync has seen shows in the number of blocks,
 * which the write engine compares. */
static int select_leaves(F2_VOLUME *v, uint32_t *limit, uint32_t first, uint32_t end)
{
    F2_LOG_NODE *latest = NULL;
    uint32_t cut = UINT32_MAX, changed = 0;
    for (uint32_t j = end; j > first; --j) {
        uint32_t i = v->by_path[j - 1];
        F2_LOG_NODE *r = &v->log[i];
        LOG_PATH path = {0};
        if (!limit[i]) continue;
        if (r->nid == r->ino) {
            if (!latest) latest = r;
            if (r->pages < cut) cut = r->pages;
            for (unsigned k = 0; k < 5; ++k)
                if (r->roots[k] != latest->roots[k]) changed |= 1u << k;
            continue;
        }
        if (!latest || !leaf_path(v, r->flags >> 3, &path)) continue;
        uint32_t root = latest->roots[path.slot];
        int gone = !root || (changed & (1u << path.slot)) || (path.slot < 2 && root != r->nid);
        if (!gone && latest->first != UINT32_MAX)
            gone = (uint64_t)latest->first + (uint64_t)path.ordinal * POINTERS(v) >= cut;
        if (!gone && path.slot >= 2) {
            uint32_t owner, old_root = 0, old_leaf = 0;
            uint8_t version;
            int status = checkpoint_nat(v, root, &owner, &old_root, &version);
            if (status == F2_OK) status = checkpoint_nat(v, r->nid, &owner, &old_leaf, &version);
            if (status != F2_OK) return status;
            gone = old_leaf && !old_root; /* An old leaf cannot be below a new node. */
        }
        for (uint32_t k = j - 1; !gone && path.slot >= 2 && k > first; --k) {
            const F2_LOG_NODE *prior = &v->log[v->by_path[k - 1]];
            if (prior->nid != prior->ino) continue;
            if (!prior->roots[path.slot] || prior->roots[path.slot] == root) break;
            /* One fsync writes its nodes in the order of their numbers, so this
             * leaf came with the inode before it or with the one after it. */
            gone = r->nid > r->ino;
            for (uint32_t later = j; !gone && later < end; ++later) {
                const F2_LOG_NODE *next = &v->log[v->by_path[later]];
                gone = limit[v->by_path[later]] && next->flags >> 3 == r->flags >> 3;
            }
            if (!gone) return F2_UNSUPPORTED;
        }
        if (gone) limit[i] = 0;
    }
    if (latest) latest->cut = cut;
    return F2_OK;
}

/* Without an inode CRC, require the old inode to corroborate the
 * address layout and the stored name. Inline data can become external
 * without changing the extra attribute or inline xattr reservation. */
static int same_inode_layout(const F2_VOLUME *v, const uint8_t *old, const uint8_t *p)
{
    if ((old[3] ^ p[3]) & (INODE_FLAG_EXTRA | INODE_FLAG_INLINE_XATTR)) return 0;
    if ((p[3] & INODE_FLAG_EXTRA) && le16(old + INODE_ADDR_START) != le16(p + INODE_ADDR_START))
        return 0;
    if ((v->features & FEATURE_FLEX_XATTR) &&
        le16(old + INODE_ADDR_START + 2) != le16(p + INODE_ADDR_START + 2)) return 0;
    uint32_t length = le32(old + 88);
    return length <= 255 && !memcmp(old + 84, p + 84, 8 + length);
}

/* Sort indices, leaving the log in disk order for replay and verification.
 * Reuse the name index to hold each owner's exclusive commit boundary. */
static int select_log(F2_VOLUME *v)
{
    F2_RECOVERY *view = &v->recovery;
    uint32_t count = view->count;
    v->by_nid = (uint32_t *)(v->log + count);
    v->by_path = v->by_nid + count;
    v->by_name = v->by_path + count;
    v->by_hash = v->by_name + count;
    v->by_replaced = v->by_hash + count;
    uint32_t *limit = v->by_name;
    for (uint32_t i = 0; i < count; ++i)
        v->by_nid[i] = v->by_path[i] = i;
    sort_index(v, LOG_INODE, v->by_path, count);
    uint32_t last = 0, owner_id = 0;
    for (uint32_t j = count; j; --j) {
        uint32_t i = v->by_path[j - 1];
        const F2_LOG_NODE *r = &v->log[i];
        if (owner_id != r->ino) {
            owner_id = r->ino;
            last = 0;
        }
        if (!last && (r->flags & LOG_FSYNC)) last = i + 1;
        limit[i] = last;
    }
    for (uint32_t first = 0; first < count;) {
        uint32_t end = first + 1;
        while (end < count && v->log[v->by_path[first]].ino == v->log[v->by_path[end]].ino)
            ++end;
        int status = select_xattrs(v, limit, first, end);
        if (status == F2_OK) status = select_leaves(v, limit, first, end);
        if (status != F2_OK) return status;
        first = end;
    }

    sort_index(v, LOG_NID, v->by_nid, count);
    uint32_t selected = 0;
    const F2_LOG_NODE *dentry = NULL;
    for (uint32_t j = 0; j < count; ++j) {
        uint32_t i = v->by_nid[j];
        F2_LOG_NODE *r = &v->log[i];
        if (dentry && dentry->nid != r->nid) dentry = NULL;
        if (r->flags & LOG_DENTRY) dentry = r;
        if (!limit[i]) continue;
        if (j + 1 < count && v->by_nid[j + 1] < limit[i]) {
            const F2_LOG_NODE *next = &v->log[v->by_nid[j + 1]];
            if (next->nid == r->nid) {
                if (next->ino != r->ino || (next->flags >> 3) != (r->flags >> 3))
                    return F2_BAD;
                continue;
            }
        }
        if (selected && v->log[v->by_nid[selected - 1]].nid == r->nid) return F2_BAD;
        if ((r->flags & LOG_DENTRY) && ((r->flags >> 3) || !(r->flags & LOG_FSYNC)))
            return F2_UNSUPPORTED;
        if (!(r->flags >> 3) && !(r->flags & LOG_DENTRY) && dentry) {
            int rc = inherit_dentry(v, r, dentry);
            if (rc != F2_OK) return rc;
        }
        v->by_nid[selected] = v->by_path[selected] = i;
        ++selected;
        r->selected = 1;
    }
    sort_index(v, LOG_POSITION, v->by_path, selected);
    for (uint32_t j = 1; j < selected; ++j) {
        F2_LOG_NODE *a = &v->log[v->by_path[j - 1]], *b = &v->log[v->by_path[j]];
        if (a->ino != b->ino || (a->flags >> 3) != (b->flags >> 3)) continue;
        if (leaf_slot(v, a) < 2) return F2_BAD;
        a->selected = 0; /* Cut off and written again between two inodes. */
    }
    (void)keep_selected(v, v->by_path, selected);
    selected = keep_selected(v, v->by_nid, selected);

    /* Lookups must see the checkpoint until every selected record has
     * been checked against its original NAT entry and inode layout. */
    for (uint32_t i = 0; i < count; ++i) {
        F2_LOG_NODE *r = &v->log[i];
        if (!r->selected) continue;
        uint32_t offset = r->flags >> 3;
        uint32_t owner, old;
        int status = checkpoint_nat(v, r->nid, &owner, &old, &r->version);
        if (status != F2_OK) return status;
        if (old) {
            if (owner != r->ino) return F2_BAD;
            uint32_t actual;
            status = map_node(v, r->nid, owner, offset, NODE_PAGE, &actual, NULL);
            if (status != F2_OK) return status;
            if (actual != old) return F2_BAD;
            if (!offset) {
                F2_NODE node;
                status = parse_inode(v, owner, old, v->scratch[NODE_PAGE], 0, &node);
                if (status != F2_OK) return status;
                if (node.kind != F2_FILE || node.unsupported || node.verity ||
                    node.cluster_pages || node.links != 1)
                    return F2_UNSUPPORTED;
                if (node.xattr_nid) {
                    uint32_t xblock;
                    status = map_node(v, node.xattr_nid, owner, XATTR_NODE_OFFSET,
                                      CP_OTHER_PAGE, &xblock, NULL);
                    if (status != F2_OK) return status;
                }
                status = load_page(v, r->block, CP_OTHER_PAGE);
                if (status != F2_OK) return status;
                if (crc32(SUPER_MAGIC, v->scratch[CP_OTHER_PAGE], v->block_size) != r->crc ||
                    le32(v->scratch[NODE_PAGE] + 68) != le32(v->scratch[CP_OTHER_PAGE] + 68))
                    return F2_BAD;
                if (!(v->features & FEATURE_INODE_CHECKSUM) &&
                    !same_inode_layout(v, v->scratch[NODE_PAGE], v->scratch[CP_OTHER_PAGE]))
                    return F2_BAD;
                /* What the file no longer names went when it was cut. */
                const uint8_t *old_ids = v->scratch[NODE_PAGE] + INODE_NIDS(v);
                const uint8_t *new_ids = v->scratch[CP_OTHER_PAGE] + INODE_NIDS(v);
                for (unsigned k = 0; k < 5; ++k) {
                    uint32_t id = le32(old_ids + k * 4);
                    if (id != le32(new_ids + k * 4) && le32(new_ids + k * 4)) r->new_roots |= (uint8_t)(1u << k);
                }
            }
        } else {
            r->created = 1;
            if (!offset && !(r->flags & LOG_DENTRY))
                return F2_UNSUPPORTED;
            if (!offset) {
                int rc = load_page(v, r->block, CP_OTHER_PAGE);
                if (rc != F2_OK) return rc;
                if (crc32(SUPER_MAGIC, v->scratch[CP_OTHER_PAGE], v->block_size) != r->crc)
                    return F2_BAD;
                for (unsigned k = 0; k < 5; ++k)
                    if (le32(v->scratch[CP_OTHER_PAGE] + INODE_NIDS(v) + k * 4))
                        r->new_roots |= (uint8_t)(1u << k);
            }
        }
    }
    view->selected = selected;
    return F2_OK;
}

/* Bound the nonpaged allocation for a maximally fragmented log. One
 * entry covers consecutive physical blocks in consecutive slots of a
 * single node. A hole, a checkpoint block or a new node ends the run. */
#define RUN_BYTES_LIMIT (4u * 1024u * 1024u)
#define RUN_BYTES ((uint32_t)(sizeof(F2_DATA_RUN) + sizeof(uint32_t)))

typedef struct {
    F2_GROW grow;
    uint32_t count, capacity;
} RUN_BUILDER;

static int claim_log_data(F2_VOLUME *v, const F2_LOG_NODE *r, uint32_t block,
                          uint32_t slot, RUN_BUILDER *builder)
{
    if (!block || block == UINT32_MAX) return F2_OK;
    if (!is_main(v, block)) return F2_BAD;
    uint32_t relative = block - v->main_blk;
    uint32_t segment = relative / BLOCKS_PER_SEGMENT;
    uint32_t bit = relative % BLOCKS_PER_SEGMENT;
    const uint8_t *sit;
    int status = sit_record(v, segment, &sit);
    if (status != F2_OK) return status;
    uint32_t type = le16(sit) >> SIT_TYPE_SHIFT;
    if (msb_bit(sit + 2, bit)) {
        if (r->created || type >= DATA_SUMMARIES) return F2_BAD;
        return check_data_owner(v, block, r->nid, slot, r->version);
    }
    int active = 0;
    for (unsigned i = 0; i < DATA_SUMMARIES; ++i) {
        if (v->recovery.node_segment[i] == segment) return F2_BAD;
        if (v->current_data[i].segment == segment) {
            if (type != i || bit < v->current_data[i].entry_count) return F2_BAD;
            active = 1;
        }
    }
    if (!active && (le16(sit) & SIT_COUNT_MASK)) return F2_UNSUPPORTED;

    uint32_t index = (uint32_t)(r - v->log);
    uint32_t owner = ((index + 1) << 16) | slot;
    if (builder->count) {
        F2_DATA_RUN *prev = &v->runs[builder->count - 1];
        if (prev->last + 1 == block && (prev->owner >> 16) == index + 1 &&
            (prev->owner & 0xffffu) + (prev->last - prev->first) + 1 == slot) {
            prev->last = block;
            return F2_OK;
        }
    }
    if (builder->count == builder->capacity) {
        if (builder->capacity == RUN_BYTES_LIMIT / RUN_BYTES) return F2_UNSUPPORTED;
        uint32_t capacity = builder->capacity ? builder->capacity * 2 : 16;
        if (capacity > RUN_BYTES_LIMIT / RUN_BYTES) capacity = RUN_BYTES_LIMIT / RUN_BYTES;
        uint32_t used = builder->count * (uint32_t)sizeof(*v->runs);
        F2_DATA_RUN *runs = builder->grow(v->context, v->runs, used, capacity * RUN_BYTES);
        if (!runs) return F2_NO_MEMORY;
        v->runs = runs;
        builder->capacity = capacity;
    }
    F2_DATA_RUN *next = &v->runs[builder->count++];
    next->first = next->last = block;
    next->owner = owner;
    return F2_OK;
}

/* Reject any overlap before directory replay or file reads can consult
 * the index. An entire segment used for logged nodes is off limits,
 * including empty slots before or after those nodes. */
static int index_runs(F2_VOLUME *v, uint32_t count)
{
    if (!count) return F2_OK;
    uint32_t *order = (uint32_t *)(v->runs + count);
    for (uint32_t i = 0; i < count; ++i) order[i] = i;
    sort_index(v, DATA_BLOCK, order, count);
    for (uint32_t i = 1; i < count; ++i)
        if (v->runs[order[i - 1]].last >= v->runs[order[i]].first) return F2_BAD;

    uint32_t previous = UINT32_MAX;
    for (uint32_t i = 0; i < v->recovery.count; ++i) {
        uint32_t segment = (v->log[i].block - v->main_blk) / BLOCKS_PER_SEGMENT;
        if (segment == previous) continue;
        previous = segment;
        uint32_t first = v->main_blk + segment * BLOCKS_PER_SEGMENT;
        uint32_t lo = 0, hi = count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (v->runs[order[mid]].last < first) lo = mid + 1;
            else hi = mid;
        }
        if (lo < count && v->runs[order[lo]].first <= first + (BLOCKS_PER_SEGMENT - 1))
            return F2_BAD;
    }
    v->by_block = order;
    v->recovery.run_count = count;
    return F2_OK;
}

/* Existing branches must resolve to the same nid. A missing checkpoint
 * branch may only be filled by a newly allocated leaf at that offset. */
static int validate_leaf(F2_VOLUME *v, const F2_LOG_NODE *r, const LOG_PATH *path)
{
    const uint8_t *ids = v->scratch[INODE_PAGE] + INODE_NIDS(v);
    uint32_t nid = le32(ids + 4 * path->slot), addr;
    if (!nid) return F2_BAD;
    const F2_LOG_NODE *inode = replayed(v, r->ino);
    if (path->slot >= 2) {
        if (inode && (inode->new_roots & (1u << path->slot)))
            return r->created ? F2_OK : F2_BAD;
        int status = map_node(v, nid, r->ino, path->root, NODE_PAGE, &addr, NULL);
        if (status != F2_OK) return status;
        if (path->slot == 4) {
            nid = le32(v->scratch[NODE_PAGE] + 4 * path->child);
            if (!nid) return r->created ? F2_OK : F2_BAD;
            status = map_node(v, nid, r->ino, path->middle, NODE_PAGE, &addr, NULL);
            if (status != F2_OK) return status;
        }
        nid = le32(v->scratch[NODE_PAGE] + 4 * path->index);
        if (r->created) return F2_OK; /* Maybe in place of one that was cut off. */
    } else if (r->created != !!(inode && (inode->new_roots & (1u << path->slot)))) {
        return F2_BAD;
    }
    return nid == r->nid ? F2_OK : F2_BAD;
}

static int validate_new_root(F2_VOLUME *v, uint32_t nid)
{
    if (!valid_nid(v, nid) || nid <= 3) return F2_BAD;
    uint32_t owner, old;
    uint8_t version;
    int status = checkpoint_nat(v, nid, &owner, &old, &version);
    if (status != F2_OK) return status;
    return old || replayed(v, nid) ? F2_BAD : F2_OK;
}

static int validate_log_node(F2_VOLUME *v, F2_LOG_NODE *r, RUN_BUILDER *builder, uint8_t *xattrs)
{
    F2_NODE inode;
    int status = f2_inode(v, r->ino, &inode);
    if (status != F2_OK) return status;
    if (inode.kind != F2_FILE || inode.unsupported || inode.links != 1 ||
        inode.verity || inode.cluster_pages)
        return F2_UNSUPPORTED;
    const uint8_t *p = v->scratch[INODE_PAGE];
    uint32_t offset = r->flags >> 3;
    /* An xattr node contains bytes, never data block addresses. Validate
     * the joined stream once per file, including a return to inline EA. */
    if (offset == XATTR_NODE_OFFSET && inode.xattr_nid != r->nid) return F2_BAD;
    if (!offset || (offset == XATTR_NODE_OFFSET && !replayed(v, inode.ino))) {
        uint32_t used;
        status = f2_xattrs(v, &inode, xattrs, F2_XATTR_MAX, &used);
        if (status != F2_OK) return status;
    }
    if (offset == XATTR_NODE_OFFSET) return F2_OK;
    uint32_t count = inode.addresses;
    uint64_t first = 0;
    uint32_t blocks = 1 + !!inode.xattr_nid;
    int has_roots = 0;
    if (!offset) {
        if (r->block != inode.block) return F2_BAD;
        const uint8_t *ids = p + INODE_NIDS(v);
        const uint32_t roots[] = { 1, 2, 3, 4 + POINTERS(v), 5 + 2 * POINTERS(v) };
        for (unsigned i = 0; i < 5; ++i) {
            uint32_t nid = le32(ids + 4 * i);
            if (!nid) continue;
            has_roots = 1;
            ++blocks;
            if (inode.inline_data) return F2_BAD;
            for (unsigned j = 0; j < i; ++j)
                if (le32(ids + 4 * j) == nid) return F2_BAD;
            if (i >= 2 && (r->new_roots & (1u << i))) {
                status = validate_new_root(v, nid);
                if (status != F2_OK) return status;
                continue;
            }
            const F2_LOG_NODE *child = replayed(v, nid);
            if ((r->new_roots & (1u << i)) && (!child || !child->created)) return F2_BAD;
            uint32_t addr;
            status = map_node(v, nid, inode.ino, roots[i], NODE_PAGE, &addr, NULL);
            if (status != F2_OK) return status;
        }
        if (inode.inline_data) count = 0;
        p += inode.data_start;
    } else {
        LOG_PATH leaf = {0};
        if (inode.inline_data || !leaf_path(v, offset, &leaf)) return F2_BAD;
        status = validate_leaf(v, r, &leaf);
        if (status != F2_OK) return status;
        uint32_t addr;
        status = map_node(v, r->nid, inode.ino, offset, NODE_PAGE, &addr, NULL);
        if (status != F2_OK) return status;
        if (addr != r->block) return F2_BAD;
        p = v->scratch[NODE_PAGE];
        count = POINTERS(v);
        first = inode.addresses + (uint64_t)leaf.ordinal * count;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t address = le32(p + 4 * i);
        if (address) ++blocks;
        if (address && (first + i) * v->block_size >= inode.size)
            return F2_UNSUPPORTED;
        status = claim_log_data(v, r, address, i, builder);
        if (status != F2_OK) return status;
    }
    /* For a file contained in the inode, every allocated block is
     * accounted for. With child nodes we only know a lower bound. */
    if (!offset && !(v->features & FEATURE_INODE_CHECKSUM)) {
        uint64_t allocated = le64(v->scratch[INODE_PAGE] + 24);
        if (allocated < blocks || allocated > v->main_end - v->main_blk ||
            (!has_roots && allocated != blocks)) return F2_BAD;
    }
    return F2_OK;
}

/* Keep the original bytes for replacement and enumeration. Only the
 * hash and the ambiguity check use the parent's Unicode comparison key. */
static int recovery_probe(const F2_VOLUME *v, uint32_t fold, const uint8_t *name,
                          uint32_t length, uint8_t *key, F2_PROBE *probe)
{
    probe->name = name;
    probe->length = length;
    probe->folded = NULL;
    probe->folded_length = 0;
    if (fold) {
        int n = f2_fold_utf8(name, length, key);
        if (n > 0) {
            probe->folded = key;
            probe->folded_length = (uint32_t)n;
            probe->hash = directory_hash(key, (uint32_t)n);
            return F2_OK;
        }
        if (v->encoding_flags & F2_ENCODING_STRICT) return F2_BAD;
    }
    probe->hash = directory_hash(name, length);
    return F2_OK;
}

/* Somebody deleted this file again, and another one has its name now. */
static void drop_logged_file(F2_VOLUME *v, uint32_t ino)
{
    for (uint32_t i = log_path_start(v, ino, 0); i < v->recovery.selected && v->log[v->by_path[i]].ino == ino; ++i)
        v->log[v->by_path[i]].selected = 0;
}

static void drop_logged_files(F2_VOLUME *v)
{
    (void)keep_selected(v, v->by_path, v->recovery.selected);
    v->recovery.selected = keep_selected(v, v->by_nid, v->recovery.selected);
}

/* Build the index before publishing any names. In particular, a previous
 * replacement must not hide a checkpoint entry from a later validation. */
static int prepare_name(F2_VOLUME *v, F2_LOG_NODE *r, F2_NODE *dir)
{
    uint32_t address;
    int status = map_node(v, r->ino, r->ino, 0, CP_OTHER_PAGE, &address, NULL);
    if (status != F2_OK) return status;
    const uint8_t *p = v->scratch[CP_OTHER_PAGE];
    uint32_t parent = le32(p + 84), length = le32(p + 88);
    const uint8_t *name = p + 92;
    if (address != r->block || !valid_nid(v, parent) || parent == r->ino ||
        !length || length > 255 || (length == 1 && name[0] == '.') ||
        (length == 2 && name[0] == '.' && name[1] == '.'))
        return F2_BAD;
    for (uint32_t i = 0; i < length; ++i)
        if (!name[i] || name[i] == '/') return F2_BAD;
    r->parent = parent;
    if ((v->features & FEATURE_CASEFOLD) && dir->ino != parent) {
        status = f2_inode(v, parent, dir);
        if (status != F2_OK) return status;
        if (dir->kind != F2_DIR || dir->unsupported) return F2_UNSUPPORTED;
    }
    F2_PROBE probe;
    uint8_t key[F2_KEY_BYTES];
    status = recovery_probe(v, dir->casefold, name, length, key, &probe);
    if (status != F2_OK) return status;
    r->name_hash = probe.hash;
    return F2_OK;
}

/* Recompute the hash from each checkpoint name. A misplaced dentry, a
 * stale stored hash or a second reference to a new inode must not be
 * missed by probing just the bucket where a name ought to be. */
static int check_checkpoint_name(F2_VOLUME *v, const F2_NODE *dir, uint32_t pending,
                                 const F2_ENTRY *entry)
{
    const F2_LOG_NODE *owner = replayed(v, entry->ino);
    if (owner && (owner->created || owner->nid != owner->ino)) return F2_BAD;
    F2_PROBE probe;
    uint8_t key[F2_KEY_BYTES];
    int status = recovery_probe(v, dir->casefold, entry->name, entry->length, key, &probe);
    if (status != F2_OK) return status;
    uint32_t index;
    status = find_logged_name(v, pending, dir->ino, &probe, &index);
    if (status == F2_END)
        return owner && (owner->flags & LOG_DENTRY) ? F2_UNSUPPORTED : F2_OK;
    if (status != F2_OK) return status;
    F2_LOG_NODE *r = &v->log[index];
    if (r->replaced) return F2_BAD;
    if (r->created ? owner >= r : owner != r) return F2_UNSUPPORTED;
    /* A match to the original inode needs no new entry. Clear that
     * temporary marker after the complete parent has been checked. */
    r->replaced = entry->ino;
    return F2_OK;
}

static int check_parent(F2_VOLUME *v, uint32_t parent, uint32_t count, uint64_t *remaining,
                        F2_NODE *dir)
{
    int status = f2_inode(v, parent, dir);
    if (status != F2_OK) return status;
    if (dir->kind != F2_DIR || dir->unsupported || dir->size > DIR_MAX_BYTES)
        return F2_UNSUPPORTED;
    /* Charge each distinct parent once, including holes and inline data. */
    uint64_t bytes = dir->inline_data ? v->block_size :
        ((dir->size + v->block_size - 1) / v->block_size) * v->block_size;
    if (bytes > *remaining) return F2_UNSUPPORTED;
    *remaining -= bytes;
    F2_ENTRY entry;
    uint64_t cursor = 0;
    return directory_scan(v, dir, &cursor, NULL, &entry, count);
}

static int check_replacement(F2_VOLUME *v, const F2_LOG_NODE *r)
{
    const uint8_t *name;
    uint32_t length;
    int status = logged_name(v, r, CP_OTHER_PAGE, &name, &length);
    if (status != F2_OK) return status;
    F2_NODE old;
    status = f2_inode(v, r->replaced, &old);
    if (status != F2_OK) return status;
    const uint8_t *prior = v->scratch[INODE_PAGE];
    if (old.kind != F2_FILE || old.unsupported || old.links != 1 ||
        le32(prior + 84) != r->parent || le32(prior + 88) != length ||
        memcmp(prior + 92, name, length))
        return F2_UNSUPPORTED;
    return F2_OK;
}

static int recover_names(F2_VOLUME *v)
{
    F2_NODE dir = {0};
    uint32_t count = 0;
    for (uint32_t i = 0; i < v->recovery.count; ++i) {
        F2_LOG_NODE *r = &v->log[i];
        if (!r->selected || !(r->flags & LOG_DENTRY)) continue;
        int status = prepare_name(v, r, &dir);
        if (status != F2_OK) return status;
        v->by_hash[count++] = i;
    }
    if (!count) return F2_OK;
    sort_index(v, LOG_HASH, v->by_hash, count);
    /* Of new files with the same name, only the last one still exists. */
    dir.ino = 0;
    for (uint32_t j = 1; j < count; ++j) {
        const F2_LOG_NODE *r = &v->log[v->by_hash[j]], *before = &v->log[v->by_hash[j - 1]];
        if (r->parent != before->parent || r->name_hash != before->name_hash) continue;
        const uint8_t *name = NULL;
        uint32_t length = 0, index = 0;
        int status = dir.ino == r->parent ? F2_OK : f2_inode(v, r->parent, &dir);
        if (status == F2_OK) status = logged_name(v, r, NODE_PAGE, &name, &length);
        if (status != F2_OK) return status;
        F2_PROBE probe;
        uint8_t key[F2_KEY_BYTES];
        status = recovery_probe(v, dir.casefold, name, length, key, &probe);
        if (status == F2_OK) status = find_logged_name(v, j, r->parent, &probe, &index);
        if (status == F2_END) continue;
        if (status != F2_OK) return status;
        if (!r->created || !v->log[index].created) return F2_UNSUPPORTED;
        /* The place of the earlier one, so that a third is found as well. */
        drop_logged_file(v, v->log[index].ino);
        for (uint32_t k = 0; k < j; ++k)
            if (v->by_hash[k] == index) v->by_hash[k] = v->by_hash[j];
    }
    drop_logged_files(v);
    sort_index(v, LOG_HASH, v->by_hash, count);
    uint32_t distinct = 0;
    for (uint32_t j = 0; j < count; ++j)
        if (!j || v->by_hash[j] != v->by_hash[j - 1]) v->by_hash[distinct++] = v->by_hash[j];
    count = distinct;

    dir.ino = 0;
    uint64_t remaining = DIR_MAX_BYTES;
    for (uint32_t j = 0; j < count; ++j) {
        const F2_LOG_NODE *r = &v->log[v->by_hash[j]];
        if (dir.ino == r->parent) continue;
        int status = check_parent(v, r->parent, count, &remaining, &dir);
        if (status != F2_OK) return status;
    }

    uint32_t names = 0, replacements = 0;
    for (uint32_t j = 0; j < count; ++j) {
        uint32_t i = v->by_hash[j];
        F2_LOG_NODE *r = &v->log[i];
        if (!r->created) {
            if (r->replaced != r->ino) return F2_UNSUPPORTED;
            r->replaced = 0;
            continue;
        }
        if (r->replaced) {
            /* What was saved of the old file before that does not matter. */
            drop_logged_file(v, r->replaced);
            v->by_replaced[replacements++] = i;
        }
        v->by_hash[names] = v->by_name[names] = i;
        ++names;
    }
    drop_logged_files(v);
    for (uint32_t i = 0; i < replacements; ++i) {
        int status = check_replacement(v, &v->log[v->by_replaced[i]]);
        if (status != F2_OK) return status;
    }
    sort_index(v, LOG_REPLACED, v->by_replaced, replacements);
    for (uint32_t i = 1; i < replacements; ++i)
        if (v->log[v->by_replaced[i - 1]].replaced == v->log[v->by_replaced[i]].replaced)
            return F2_BAD;
    sort_index(v, LOG_PARENT, v->by_name, names);
    v->recovery.replacements = replacements;
    v->recovery.names = names;
    return F2_OK;
}

static int recover_view(F2_VOLUME *v, const uint8_t *head, F2_GROW grow, uint8_t *xattrs)
{
    int status = recover_orphans(v, head, grow);
    if (status != F2_OK) return status;
    status = scan_log(v, head, grow);
    if (status == F2_OK) status = drop_unfinished(v);
    if (status != F2_OK) return status;
    if (!(v->cp_flags & CP_UNMOUNT) || v->recovery.count) {
        if (!(v->cp_flags & CP_CRC_RECOVERY) || (v->cp_flags & CP_NOCRC_RECOVERY))
            return F2_UNSUPPORTED;
        for (unsigned i = 0; i < NODE_SUMMARIES; ++i) {
            uint32_t segment = le32(head + CP_CUR_NODE_SEG + 4 * i);
            v->recovery.node_segment[i] = segment;
            if (segment >= main_segments(v) ||
                le16(head + CP_CUR_NODE_OFF + 2 * i) >= BLOCKS_PER_SEGMENT ||
                head[CP_ALLOC_TYPE + DATA_SUMMARIES + i] > ALLOC_SSR)
                return F2_BAD;
            for (unsigned j = 0; j < DATA_SUMMARIES; ++j)
                if (v->current_data[j].segment == segment ||
                    (j < i && le32(head + CP_CUR_NODE_SEG + 4 * j) == segment))
                    return F2_BAD;
        }
    }
    if (!v->recovery.count) return F2_OK;
    status = select_log(v);
    if (status == F2_OK) status = recover_names(v);
    if (status != F2_OK) return status;
    RUN_BUILDER builder = {grow, 0, 0};
    for (uint32_t i = 0; i < v->recovery.count; ++i) {
        F2_LOG_NODE *r = &v->log[i];
        if (!r->selected) continue;
        status = validate_log_node(v, r, &builder, xattrs);
        if (status != F2_OK) return status;
    }
    return index_runs(v, builder.count);
}
