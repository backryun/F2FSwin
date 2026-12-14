/* SPDX-License-Identifier: GPL-3.0-only */
/* Read-only reconstruction after the newest complete checkpoint. All
 * state belongs to the candidate mount. No writeback or block allocation. */
#define LOG_FSYNC 2u
#define LOG_DENTRY 4u
#define WARM_NODE 1u
#define RECOVERY_DIR_LIMIT 4096u

static int recover_orphans(F2_VOLUME *v)
{
    uint32_t start = v->checkpoint_block + v->payload + 1;
    if (start == v->summary_start) return F2_OK;
    if (v->summary_start - start != 1) return F2_UNSUPPORTED;
    int status = load_page(v, start, CP_OTHER_PAGE);
    if (status != F2_OK) return status;
    const uint8_t *list = v->scratch[CP_OTHER_PAGE];
    const uint8_t *tail = list + v->block_size - 16;
    uint32_t count = le32(tail + 8);
    if (le32(tail) || le16(tail + 4) != 1 || le16(tail + 6) != 1 ||
        !count || count > (v->block_size - 16) / 4 || le32(tail + 12))
        return F2_BAD;
    if (count > F2_ORPHANS) return F2_UNSUPPORTED;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t ino = le32(list + i * 4), block;
        if (ino <= 3 || is_orphan(v, ino)) return F2_BAD;
        status = map_node(v, ino, ino, 0, INODE_PAGE, &block, NULL);
        if (status != F2_OK) return status;
        F2_NODE node;
        status = parse_inode(v, ino, block, v->scratch[INODE_PAGE], 1, &node);
        if (status != F2_OK) return status;
        v->recovery.orphan[v->recovery.orphan_count++] = ino;
    }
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
        if ((le64(footer + 12) & mask) != (expected & mask)) return F2_OK;
        if (view->count == F2_LOG_NODES) return F2_UNSUPPORTED;
        if (!(v->cp_flags & CP_CRC_RECOVERY) || (v->cp_flags & CP_NOCRC_RECOVERY) ||
            head[CP_ALLOC_TYPE + DATA_SUMMARIES + WARM_NODE] != ALLOC_LFS)
            return F2_UNSUPPORTED;
        uint32_t relative = block - v->main_blk;
        if (relative / BLOCKS_PER_SEGMENT != segment) return F2_UNSUPPORTED;
        if (relative % BLOCKS_PER_SEGMENT < next) return F2_BAD;
        const uint8_t *sit;
        status = sit_record(v, segment, &sit);
        if (status != F2_OK) return status;
        if (le16(sit) >> SIT_TYPE_SHIFT != DATA_SUMMARIES + WARM_NODE ||
            msb_bit(sit + 2, relative % BLOCKS_PER_SEGMENT))
            return F2_BAD;
        for (uint32_t i = 0; i < view->count; ++i)
            if (view->log[i].block == block) return F2_BAD;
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
        if ((following - v->main_blk) / BLOCKS_PER_SEGMENT == segment) {
            if (following != block + 1) return F2_BAD;
        } else if ((following - v->main_blk) % BLOCKS_PER_SEGMENT ||
                   relative % BLOCKS_PER_SEGMENT != BLOCKS_PER_SEGMENT - 1) {
            return F2_UNSUPPORTED;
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
            if ((r->flags & LOG_DENTRY) && !(other->flags & LOG_DENTRY))
                return F2_UNSUPPORTED;
            replaced = 1;
        }
        if (replaced) continue;
        uint32_t offset = r->flags >> 3;
        if (offset > 2 || (offset && (r->flags & LOG_DENTRY))) return F2_UNSUPPORTED;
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
                if (le32(v->scratch[NODE_PAGE] + 68) != le32(v->scratch[CP_OTHER_PAGE] + 68))
                    return F2_BAD;
                /* Never silently drop an indirect subtree that is still
                 * part of the checkpoint or reinterpret its slot layout. */
                const uint8_t *old_ids = v->scratch[NODE_PAGE] + INODE_NIDS(v);
                const uint8_t *new_ids = v->scratch[CP_OTHER_PAGE] + INODE_NIDS(v);
                for (unsigned k = 0; k < 5; ++k) {
                    uint32_t id = le32(old_ids + k * 4);
                    if (id && id != le32(new_ids + k * 4)) return F2_UNSUPPORTED;
                }
            }
        } else {
            r->created = 1;
            if (!offset && (r->flags & (LOG_DENTRY | LOG_FSYNC)) != (LOG_DENTRY | LOG_FSYNC))
                return F2_UNSUPPORTED;
        }
        if (replayed(v, r->nid)) return F2_BAD;
        r->selected = 1;
    }
    return F2_OK;
}

/* Only the unused suffix of a current LFS data segment can supply new
 * blocks. Already allocated blocks must still pass the original SIT and
 * summary owner checks. Refuse a transfer from another inode or slot. */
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
    if (type >= DATA_SUMMARIES) return F2_BAD;
    if (msb_bit(sit + 2, bit)) {
        if (r->created) return F2_BAD;
        return check_data_owner(v, block, r->nid, slot, r->version);
    }
    if (v->current_data[type].segment != segment) return F2_UNSUPPORTED;
    if (bit < v->current_data[type].entry_count) return F2_BAD;
    uint32_t *claim = &v->recovery.owner[type][bit];
    if (*claim) return F2_BAD;
    uint32_t index = (uint32_t)(r - v->recovery.log);
    *claim = ((index + 1) << 16) | slot;
    return F2_OK;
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
        for (unsigned i = 0; i < 5; ++i) {
            uint32_t nid = le32(ids + 4 * i);
            if (!nid) continue;
            if (inode.inline_data) return F2_BAD;
            if (i >= 2) return F2_UNSUPPORTED;
            const F2_LOG_NODE *child = replayed(v, nid);
            if (r->created && (!child || !child->created)) return F2_BAD;
            uint32_t addr;
            status = map_node(v, nid, inode.ino, i + 1, NODE_PAGE, &addr, NULL);
            if (status != F2_OK) return status;
        }
        if (inode.inline_data) return F2_OK;
        p += inode.data_start;
    } else {
        if (inode.inline_data || le32(p + INODE_NIDS(v) + 4 * (offset - 1)) != r->nid)
            return F2_BAD;
        uint32_t addr;
        status = map_node(v, r->nid, inode.ino, offset, NODE_PAGE, &addr, NULL);
        if (status != F2_OK) return status;
        if (addr != r->block) return F2_BAD;
        p = v->scratch[NODE_PAGE];
        count = POINTERS(v);
        first = inode.addresses + (uint64_t)(offset - 1) * count;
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

/* Validate the name against the checkpoint and previously accepted names.
 * Do not guess which existing link to remove on replacement or rename. */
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
    for (;;) {
        F2_ENTRY entry;
        if (!*budget) return F2_UNSUPPORTED;
        --*budget;
        status = f2_next(v, &dir, &cursor, &entry);
        if (status == F2_END) break;
        if (status != F2_OK) return status;
        if (length == entry.length && !memcmp(entry.name, name, length))
            return !r->created && r->ino == entry.ino ? F2_OK : F2_UNSUPPORTED;
        if (entry.ino == r->ino) return F2_UNSUPPORTED;
    }
    if (!r->created) return F2_UNSUPPORTED;
    r->parent = parent;
    r->dentry = 1;
    return F2_OK;
}

static int recover_view(F2_VOLUME *v, const uint8_t *head)
{
    int status = recover_orphans(v);
    if (status != F2_OK) return status;
    status = scan_log(v, head);
    if (status != F2_OK) return status;
    if (!(v->cp_flags & CP_UNMOUNT) || v->recovery.count) {
        if (!(v->cp_flags & CP_CRC_RECOVERY) || (v->cp_flags & CP_NOCRC_RECOVERY))
            return F2_UNSUPPORTED;
        for (unsigned i = 0; i < NODE_SUMMARIES; ++i) {
            uint32_t segment = le32(head + CP_CUR_NODE_SEG + 4 * i);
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
