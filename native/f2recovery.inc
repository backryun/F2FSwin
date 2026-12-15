/* SPDX-License-Identifier: GPL-3.0-only */
/* Read-only reconstruction after the newest complete checkpoint. All
 * state belongs to the candidate mount. No writeback or block allocation. */
#define LOG_FSYNC 2u
#define LOG_DENTRY 4u
#define WARM_NODE 1u
#define RECOVERY_DIR_LIMIT 4096u

/* Orphans are recorded in unlink order. Sort once without recursion or
 * a second allocation, then use binary search on every lookup. */
static void sift_orphan(uint32_t *ids, uint32_t root, uint32_t count)
{
    uint32_t value = ids[root];
    while (root < count / 2) {
        uint32_t child = root * 2 + 1;
        if (child + 1 < count && ids[child] < ids[child + 1]) ++child;
        if (ids[child] <= value) break;
        ids[root] = ids[child];
        root = child;
    }
    ids[root] = value;
}

static void sort_orphans(uint32_t *ids, uint32_t count)
{
    for (uint32_t i = count / 2; i; --i)
        sift_orphan(ids, i - 1, count);
    for (uint32_t i = count - 1; i; --i) {
        uint32_t last = ids[i];
        ids[i] = ids[0];
        ids[0] = last;
        sift_orphan(ids, 0, i);
    }
}

static int recover_orphans(F2_VOLUME *v, const uint8_t *head, F2_ALLOC_ORPHANS allocate)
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
            v->orphans = allocate ? allocate(v->context, total) : NULL;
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
    if (!sorted) sort_orphans(v->orphans, total);
    for (uint32_t i = 1; i < total; ++i)
        if (v->orphans[i] == v->orphans[i - 1]) return F2_BAD;

    /* Publish the count only after validation. map_node must still be
     * able to read the unlinked inodes while checking their identities. */
    for (uint32_t i = 0; i < total; ++i) {
        uint32_t ino = v->orphans[i], block;
        int status = map_node(v, ino, ino, 0, INODE_PAGE, &block, NULL);
        if (status != F2_OK) return status;
        F2_NODE node;
        status = parse_inode(v, ino, block, v->scratch[INODE_PAGE], 1, &node);
        if (status != F2_OK) return status;
    }
    v->recovery.orphan_count = total;
    return F2_OK;
}

/* A previous clean unmount can still be the latest checkpoint after a
 * remount and crash. Probe its next warm-node slot as well. */
static int scan_log(F2_VOLUME *v, const uint8_t *head)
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
        if (view->count == F2_LOG_NODES) return F2_UNSUPPORTED;
        if (!(v->cp_flags & CP_CRC_RECOVERY) || (v->cp_flags & CP_NOCRC_RECOVERY) ||
            head[CP_ALLOC_TYPE + DATA_SUMMARIES + WARM_NODE] != ALLOC_LFS)
            return F2_UNSUPPORTED;
        F2_LOG_NODE *r = &view->log[view->count++];
        r->block = block;
        r->nid = le32(footer);
        r->ino = le32(footer + 4);
        r->flags = le32(footer + 8);
        r->crc = crc32(SUPER_MAGIC, p, v->block_size);
        if (!valid_nid(v, r->nid) || !valid_nid(v, r->ino) || r->ino == 3 || r->nid == 3 ||
            ((r->nid == r->ino) != ((r->flags >> 3) == 0)) || is_orphan(v, r->ino))
            return F2_BAD;
        if (r->nid == r->ino) {
            /* This record can redirect reads to post-checkpoint blocks. */
            if (!(v->features & FEATURE_INODE_CHECKSUM) || !(p[3] & INODE_FLAG_EXTRA) ||
                le16(p + INODE_ADDR_START) < 12)
                return F2_UNSUPPORTED;
            F2_NODE node;
            status = parse_inode(v, r->ino, block, p, 0, &node);
            if (status != F2_OK) return status;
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
                if ((view->log[i].block - v->main_blk) / BLOCKS_PER_SEGMENT == dest)
                    return F2_BAD;
        }
        block = following;
    }
}

/* The final fsync for each owner commits the preceding records for that
 * owner only. Keep the last image of each nid in that committed prefix. */
static int select_log(F2_VOLUME *v)
{
    F2_RECOVERY *view = &v->recovery;
    for (uint32_t i = 0; i < view->count; ++i) {
        F2_LOG_NODE *r = &view->log[i];
        uint32_t last = 0;
        for (uint32_t j = i; j < view->count; ++j) {
            const F2_LOG_NODE *other = &view->log[j];
            if (other->ino == r->ino && (other->flags & LOG_FSYNC))
                last = j + 1;
        }
        if (!last) continue;
        int replaced = 0;
        for (uint32_t j = i + 1; j < last; ++j) {
            const F2_LOG_NODE *other = &view->log[j];
            if (other->nid != r->nid) continue;
            if (r->ino != other->ino || (r->flags >> 3) != (other->flags >> 3))
                return F2_BAD;
            replaced = 1;
        }
        if (replaced) continue;
        uint32_t offset = r->flags >> 3;
        if (offset && (r->flags & LOG_DENTRY)) return F2_UNSUPPORTED;
        /* Linux records the last fsynced dentry separately. The latest
         * inode image may have only the fsync bit after another write. */
        if (!offset && (r->flags & LOG_DENTRY) && !(r->flags & LOG_FSYNC))
            return F2_UNSUPPORTED;
        if (!offset && !(r->flags & LOG_DENTRY)) {
            for (uint32_t j = i; j; --j) {
                const F2_LOG_NODE *prior = &view->log[j - 1];
                if (prior->nid != r->nid || !(prior->flags & LOG_DENTRY)) continue;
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
                break;
            }
        }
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
                    node.cluster_pages || node.xattr_nid || node.links != 1)
                    return F2_UNSUPPORTED;
                status = load_page(v, r->block, CP_OTHER_PAGE);
                if (status != F2_OK) return status;
                if (crc32(SUPER_MAGIC, v->scratch[CP_OTHER_PAGE], v->block_size) != r->crc ||
                    le32(v->scratch[NODE_PAGE] + 68) != le32(v->scratch[CP_OTHER_PAGE] + 68))
                    return F2_BAD;
                /* Never silently drop an indirect subtree that is still
                 * part of the checkpoint or reinterpret its slot layout. */
                const uint8_t *old_ids = v->scratch[NODE_PAGE] + INODE_NIDS(v);
                const uint8_t *new_ids = v->scratch[CP_OTHER_PAGE] + INODE_NIDS(v);
                for (unsigned k = 0; k < 5; ++k) {
                    uint32_t id = le32(old_ids + k * 4);
                    if (id && id != le32(new_ids + k * 4)) return F2_UNSUPPORTED;
                    if (!id && le32(new_ids + k * 4)) r->new_roots |= (uint8_t)(1u << k);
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
        for (uint32_t j = 0; j < i; ++j) {
            const F2_LOG_NODE *other = &view->log[j];
            if (other->selected && other->ino == r->ino && (other->flags >> 3) == offset)
                return F2_BAD;
        }
        if (replayed(v, r->nid)) return F2_BAD;
        r->selected = 1;
    }
    return F2_OK;
}

/* Accept a new segment only if the checkpoint treated it as entirely
 * free. Never let a data claim overlap a node segment, even its tail. */
static int claim_log_data(F2_VOLUME *v, const F2_LOG_NODE *r, uint32_t block, uint32_t slot)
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
    F2_RECOVERY *view = &v->recovery;
    uint32_t *claim = recovery_owner(v, block);
    if (!claim) {
        int active = 0;
        for (unsigned i = 0; i < DATA_SUMMARIES; ++i) {
            if (view->node_segment[i] == segment) return F2_BAD;
            if (v->current_data[i].segment == segment) {
                if (type != i) return F2_BAD;
                active = 1;
            }
        }
        if (!active) {
            if (le16(sit) & SIT_COUNT_MASK) return F2_UNSUPPORTED;
            for (uint32_t j = 0; j < view->count; ++j)
                if ((view->log[j].block - v->main_blk) / BLOCKS_PER_SEGMENT == segment)
                    return F2_BAD;
        }
        if (view->data_count == F2_LOG_DATA_SEGMENTS) return F2_UNSUPPORTED;
        view->data_segment[view->data_count] = segment;
        claim = &view->owner[view->data_count++][bit];
    }
    for (unsigned i = 0; i < DATA_SUMMARIES; ++i)
        if (v->current_data[i].segment == segment && bit < v->current_data[i].entry_count)
            return F2_BAD;
    if (*claim) return F2_BAD;
    uint32_t index = (uint32_t)(r - v->recovery.log);
    *claim = ((index + 1) << 16) | slot;
    return F2_OK;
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
        if (!nid) return r->created ? F2_OK : F2_BAD;
        if (r->created) return F2_BAD;
    } else if (r->created != !!(inode && (inode->new_roots & (1u << path->slot)))) {
        return F2_BAD;
    }
    return nid == r->nid ? F2_OK : F2_BAD;
}

static int validate_new_root(F2_VOLUME *v, uint32_t ino, unsigned slot, uint32_t nid)
{
    if (!valid_nid(v, nid) || nid <= 3) return F2_BAD;
    uint32_t owner, old;
    uint8_t version;
    int status = checkpoint_nat(v, nid, &owner, &old, &version);
    if (status != F2_OK) return status;
    if (old || replayed(v, nid)) return F2_BAD;
    int found = 0;
    for (uint32_t j = 0; j < v->recovery.count; ++j) {
        const F2_LOG_NODE *r = &v->recovery.log[j];
        if (!r->selected || r->ino != ino || !r->created) continue;
        LOG_PATH leaf = {0};
        if (leaf_path(v, r->flags >> 3, &leaf) && leaf.slot == slot) found = 1;
    }
    return found ? F2_OK : F2_BAD;
}

static int validate_log_node(F2_VOLUME *v, F2_LOG_NODE *r)
{
    F2_NODE inode;
    int status = f2_inode(v, r->ino, &inode);
    if (status != F2_OK) return status;
    if (inode.kind != F2_FILE || inode.unsupported || inode.links != 1 ||
        inode.verity || inode.cluster_pages || inode.xattr_nid)
        return F2_UNSUPPORTED;
    const uint8_t *p = v->scratch[INODE_PAGE];
    uint32_t offset = r->flags >> 3;
    uint32_t count = inode.addresses;
    uint64_t first = 0;
    if (!offset) {
        if (r->block != inode.block) return F2_BAD;
        const uint8_t *ids = p + INODE_NIDS(v);
        const uint32_t roots[] = { 1, 2, 3, 4 + POINTERS(v), 5 + 2 * POINTERS(v) };
        for (unsigned i = 0; i < 5; ++i) {
            uint32_t nid = le32(ids + 4 * i);
            if (!nid) continue;
            if (inode.inline_data) return F2_BAD;
            for (unsigned j = 0; j < i; ++j)
                if (le32(ids + 4 * j) == nid) return F2_BAD;
            if (i >= 2 && (r->new_roots & (1u << i))) {
                status = validate_new_root(v, r->ino, i, nid);
                if (status != F2_OK) return status;
                continue;
            }
            const F2_LOG_NODE *child = replayed(v, nid);
            if ((r->new_roots & (1u << i)) && (!child || !child->created)) return F2_BAD;
            uint32_t addr;
            status = map_node(v, nid, inode.ino, roots[i], NODE_PAGE, &addr, NULL);
            if (status != F2_OK) return status;
        }
        if (inode.inline_data) return F2_OK;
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
        if (address && (first + i) * v->block_size >= inode.size)
            return F2_UNSUPPORTED;
        status = claim_log_data(v, r, address, i);
        if (status != F2_OK) return status;
    }
    return F2_OK;
}

/* A committed dentry can supersede a checkpoint entry after unlink and
 * recreation. Only hide one verified, single-link regular file in the
 * same directory. Never infer another link or a cross-directory move. */
static int recover_name(F2_VOLUME *v, F2_LOG_NODE *r, uint32_t *budget)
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
    F2_NODE dir;
    status = f2_inode(v, parent, &dir);
    if (status != F2_OK) return status;
    if (dir.kind != F2_DIR || dir.unsupported || dir.casefold ||
        dir.size > 256u * v->block_size)
        return F2_UNSUPPORTED;
    uint64_t cursor = 0;
    uint32_t replaced = 0;
    for (;;) {
        F2_ENTRY entry;
        if (!*budget) return F2_UNSUPPORTED;
        --*budget;
        status = f2_next(v, &dir, &cursor, &entry);
        if (status == F2_END) break;
        if (status != F2_OK) return status;
        if (length == entry.length && !memcmp(entry.name, name, length)) {
            if (!r->created && r->ino == entry.ino) return F2_OK;
            if (!r->created || replaced || replayed(v, entry.ino)) return F2_UNSUPPORTED;
            F2_NODE old;
            status = f2_inode(v, entry.ino, &old);
            if (status != F2_OK) return status;
            const uint8_t *prior = v->scratch[INODE_PAGE];
            if (old.kind != F2_FILE || old.unsupported || old.links != 1 ||
                le32(prior + 84) != parent || le32(prior + 88) != length ||
                memcmp(prior + 92, name, length))
                return F2_UNSUPPORTED;
            replaced = entry.ino;
        }
        if (entry.ino == r->ino) return F2_UNSUPPORTED;
    }
    if (!r->created) return F2_UNSUPPORTED;
    r->parent = parent;
    r->replaced = replaced;
    return F2_OK;
}

static int recover_view(F2_VOLUME *v, const uint8_t *head, F2_ALLOC_ORPHANS allocate_orphans)
{
    int status = recover_orphans(v, head, allocate_orphans);
    if (status != F2_OK) return status;
    status = scan_log(v, head);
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
    if (status != F2_OK) return status;
    for (uint32_t i = 0; i < v->recovery.count; ++i) {
        F2_LOG_NODE *r = &v->recovery.log[i];
        if (!r->selected) continue;
        status = validate_log_node(v, r);
        if (status != F2_OK) return status;
    }
    uint32_t budget = RECOVERY_DIR_LIMIT;
    for (uint32_t i = 0; i < v->recovery.count; ++i) {
        F2_LOG_NODE *r = &v->recovery.log[i];
        if (!r->selected || !(r->flags & LOG_DENTRY)) continue;
        status = recover_name(v, r, &budget);
        if (status != F2_OK) return status;
    }
    return F2_OK;
}
