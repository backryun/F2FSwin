/* SPDX-License-Identifier: GPL-3.0-only */
/* Bring a volume up to date that nobody unmounted. The mount has read and
 * checked everything that was saved after the last checkpoint, for its view
 * in memory (see f2recovery.inc). Here it becomes a change like any other,
 * and one commit makes all of it durable. Until then, neither the log nor the
 * blocks that it refers to may be overwritten, so that after a power cut the
 * next mount finds the same as this one. */

/* Pages of the log wait in memory for the commit. */
#define REDO_BYTES_LIMIT (64u * 1024 * 1024)

/* No log and no summary moves into this segment before the commit. */
static void keep_segment(F2_WRITER *w, uint32_t segment)
{
    if (w->state[segment] & SEGMENT_BUSY) return;
    w->state[segment] |= SEGMENT_BUSY;
    --w->available;
}

static int segment_log(const F2_WRITER *w, uint32_t segment)
{
    const F2_LOG *log = log_of_segment(w, segment);
    return log ? (int)(log - w->log) : -1;
}

/* Saved data stays where it is. It went to the free ends of the current
 * segments and to empty ones, and there is no usable summary of either. */
static int claim_runs(F2_WRITER *w, uint32_t count, unsigned *moved)
{
    F2_VOLUME *v = w->v;
    F2_LOG other = { .segment = UINT32_MAX, .summary = w->block };
    uint8_t *record = NULL;
    int status = F2_OK;
    for (uint32_t j = 0; j < count; ++j) {
        const F2_DATA_RUN *run = &v->runs[v->by_block[j]];
        const F2_LOG_NODE *r = &v->log[(run->owner >> 16) - 1];
        uint32_t slot = run->owner & 0xffffu;
        for (uint32_t block = run->first; block <= run->last; ++block, ++slot) {
            uint32_t segment = (block - v->main_blk) / BLOCKS_PER_SEGMENT;
            uint32_t bit = (block - v->main_blk) % BLOCKS_PER_SEGMENT;
            int log = segment_log(w, segment);
            if (log >= (int)DATA_SUMMARIES) return F2_BAD;
            if (log < 0 && other.segment != segment) {
                if (other.segment != UINT32_MAX) status = store_summary(w, &other);
                if (status == F2_OK) status = change_record(w, segment, &record);
                if (status != F2_OK) return status;
                if (segment_blocks(w, segment)) return F2_BAD;
                keep_segment(w, segment);
                put16(record, WARM_DATA << SIT_TYPE_SHIFT);
                memcpy(record + 2 + SIT_MAP_BYTES, w->pack + CP_ELAPSED, 8);
                memset(w->block, 0, v->block_size);
                w->block[SUMMARY_FOOTER(v)] = SUMMARY_TYPE_DATA;
                other.segment = segment;
            }
            if (log >= 0) *moved |= 1u << log;
            status = change_record(w, segment, &record);
            if (status != F2_OK) return status;
            if (msb_bit(record + 2, bit)) return F2_BAD;
            put16(record, le16(record) + 1u);
            record[2 + bit / 8] |= (uint8_t)(0x80u >> (bit % 8));
            uint8_t *entry = (log < 0 ? w->block : w->log[log].summary) + bit * SUMMARY_ENTRY_SIZE;
            put32(entry, r->nid);
            entry[4] = r->version;
            put16(entry + 5, slot);
        }
    }
    return other.segment == UINT32_MAX ? F2_OK : store_summary(w, &other);
}

/* Compare the addresses in both versions of a node. The new blocks have
 * been claimed already. */
static int redo_addresses(F2_WRITER *w, const F2_DIRTY *node, const uint8_t *old, uint32_t old_count,
                          const uint8_t *new, uint32_t new_count)
{
    for (uint32_t i = 0; i < old_count || i < new_count; ++i) {
        uint32_t before = i < old_count ? le32(old + 4 * i) : 0, after = i < new_count ? le32(new + 4 * i) : 0;
        int status = F2_OK;
        if (before == after) continue;
        if (before) status = drop_data(w, before, node, i);
        if (status == F2_OK && after) status = count_block(w, node->ino, 1);
        if (status == F2_OK && is_written(after))
            status = check_owned(w, w->v, after, node->nid, node->version, i);
        if (status != F2_OK) return status;
    }
    return F2_OK;
}

/* Free what an existing file had below its inode and has lost since: all
 * nodes that the new page does not name any more, and the end of the rest. */
static int redo_roots(F2_WRITER *w, const F2_NODE *node, uint8_t *old, const uint8_t *new, uint64_t cut)
{
    F2_VOLUME *v = w->v;
    uint32_t n = POINTERS(v), offset = 1;
    int status = F2_OK;
    memset(&w->cut, 0, sizeof(w->cut));
    for (uint32_t i = 0; status == F2_OK && i < 5; ++i) {
        uint8_t *p = old + INODE_NIDS(v) + 4 * i;
        if (le32(p) && le32(p) != le32(new + INODE_NIDS(v) + 4 * i)) {
            status = cut_node(w, node->ino, le32(p), offset, i / 2, n, 0);
            put32(p, 0);
        }
        offset += i < 2 ? 1 : n + 1;
    }
    if (status != F2_OK || node->inline_data) return status;
    uint8_t before[20];
    memcpy(before, old + INODE_NIDS(v), sizeof(before));
    status = cut_roots(w, node, old, cut);
    return status == F2_OK && memcmp(before, old + INODE_NIDS(v), sizeof(before)) ? F2_BAD : status;
}

/* Take over a page of the log. The inode comes before the other nodes of
 * its file, because it counts their blocks. */
static int redo_node(F2_WRITER *w, const F2_LOG_NODE *r)
{
    F2_VOLUME *v = w->v;
    F2_NODE before = {0}, after = {0};
    F2_DIRTY node = { .nid = r->nid, .ino = r->ino, .version = r->version }, *changed = NULL;
    uint32_t offset = r->flags >> 3;
    uint8_t *inode;
    int status = read_fs_block(v, r->block, w->block);
    if (status != F2_OK) return status;
    if (crc32(SUPER_MAGIC, w->block, v->block_size) != r->crc) return F2_BAD;
    if (!offset) status = parse_inode(v, r->ino, r->block, w->block, 0, &after);
    if (status == F2_OK && offset) status = change_inode(w, r->ino, &inode);
    if (status == F2_OK) status = r->created ? add_dirty(w, node, w->block, &changed) :
        change_node(w, r->nid, r->ino, offset, &changed);
    if (status != F2_OK) return status;
    node = *changed; /* The pointer expires, the page stays. */
    if (!node.page) return F2_BAD;
    if (r->created) {
        ++w->nodes;
        ++w->taken;
        if (!offset) {
            put64(node.page + 24, 1);
            ++w->inodes;
            ++w->blocks;
        } else {
            status = count_block(w, r->ino, 1);
        }
    } else if (!offset) {
        status = parse_inode(v, r->ino, node.block, node.page, 0, &before);
    }
    if (status != F2_OK) return status;

    if (offset != XATTR_NODE_OFFSET) {
        uint32_t old_count = 0, new_count = POINTERS(v), start = 0;
        if (!offset) {
            start = after.inline_data ? before.data_start : after.data_start;
            old_count = before.inline_data ? 0 : before.addresses;
            new_count = after.inline_data ? 0 : after.addresses;
            if (old_count && new_count && (before.data_start != start || old_count != new_count)) return F2_UNSUPPORTED;
        } else if (!r->created) {
            old_count = new_count;
        }
        status = redo_addresses(w, &node, node.page + start, old_count, w->block + start, new_count);
        if (status == F2_OK && !offset && !r->created) status = redo_roots(w, &before, node.page, w->block, r->cut);
    }
    if (status == F2_OK && before.xattr_nid && before.xattr_nid != after.xattr_nid) {
        F2_DIRTY xattrs;
        status = look_node(w, before.xattr_nid, r->ino, XATTR_NODE_OFFSET, NODE_PAGE, &xattrs);
        if (status == F2_OK) status = drop_node(w, xattrs);
    }
    if (status != F2_OK) return status;

    if (!offset) {
        uint64_t blocks = le64(node.page + 24);
        memcpy(node.page, w->block, v->block_size);
        put64(node.page + 24, blocks);
        /* These nodes were never written. Others take their place below. */
        for (uint32_t i = 2; i < 5; ++i)
            if (r->new_roots & (1u << i)) put32(node.page + INODE_NIDS(v) + 4 * i, 0);
        uint32_t owner[QUOTA_KINDS];
        read_owners(node.page, owner);
        return is_quota_file(v, r->ino) ? F2_OK : expect_owners(w, owner);
    }
    if (!r->created) {
        memcpy(node.page, w->block, v->block_size);
    }
    return F2_OK;
}

/* Linux only saves the last level of a file. Hang a new node into the
 * levels above, and create those that are missing. */
static int attach_leaf(F2_WRITER *w, const F2_LOG_NODE *r)
{
    F2_VOLUME *v = w->v;
    LOG_PATH path = {0};
    F2_DIRTY *node;
    uint8_t *page;
    if (!leaf_path(v, r->flags >> 3, &path)) return F2_BAD;
    int status = change_inode(w, r->ino, &page);
    if (status != F2_OK) return status;
    const uint32_t offsets[] = { path.root, path.middle };
    uint32_t position = INODE_NIDS(v) + 4 * path.slot, levels = path.slot < 2 ? 0 : path.slot < 4 ? 1 : 2;
    for (uint32_t i = 0; i < levels; ++i) {
        uint32_t nid = le32(page + position);
        status = nid ? change_node(w, nid, r->ino, offsets[i], &node) : new_node(w, r->ino, offsets[i], 1, &node);
        if (status != F2_OK) return status;
        if (!nid) put32(page + position, node->nid);
        page = node->page;
        position = 4 * (i + 1 < levels ? path.child : path.index);
    }
    uint32_t old = le32(page + position);
    if (!levels) return old == r->nid ? F2_OK : F2_BAD;
    if (old) status = cut_node(w, r->ino, old, r->flags >> 3, 0, POINTERS(v), 0);
    put32(page + position, r->nid);
    return status;
}

/* A new file gets its name, which another one may have had before. */
static int redo_name(F2_WRITER *w, const F2_LOG_NODE *r, const F2_TIME *now)
{
    F2_NODE dir = {0}, old;
    F2_NAME name;
    F2_SPOT found, room;
    const uint8_t *look, *inode = find_dirty(w, r->ino)->page;
    uint8_t *folder = NULL;
    int status = look_directory(w, r->parent, &dir, &look);
    if (status == F2_OK) status = set_name(w->v, &dir, inode + 92, le32(inode + 88), &name);
    if (status != F2_OK) return status;
    status = find_name(w, &dir, look, &name, 0, &found, &room);
    if (status != (r->replaced ? F2_OK : F2_END)) return status == F2_OK || status == F2_END ? F2_BAD : status;
    if (r->replaced) {
        if (found.ino != r->replaced) return F2_BAD;
        status = look_inode(w, r->replaced, &old, &look);
        if (status == F2_OK) status = check_removal(w, &old, look);
    } else {
        status = F2_OK;
    }
    if (status == F2_OK) status = change_inode(w, r->parent, &folder);
    if (status != F2_OK) return status;
    status = r->replaced ? redirect_name(w, &dir, folder, &found, r->ino, F2_DENTRY_REGULAR, NULL) :
        add_name(w, &dir, folder, &name, room, r->ino, F2_DENTRY_REGULAR);
    if (status != F2_OK) return status;
    touch(folder, 1, now);
    touch(folder, 2, now);
    return r->replaced ? drop_link(w, r->replaced, now) : F2_OK;
}

/* A file that was deleted while a program still had it open. */
static int drop_orphan(F2_WRITER *w, uint32_t ino)
{
    F2_NODE node;
    uint8_t *inode;
    int status = change_inode(w, ino, &inode);
    if (status == F2_OK) status = parse_inode(w->v, ino, find_dirty(w, ino)->block, inode,
                                               INODE_ORPHAN | INODE_CHANGED, &node);
    if (status == F2_OK && (le32(inode + 80) & INODE_ALIAS)) status = F2_UNSUPPORTED;
    return status == F2_OK ? drop_inode(w, &node) : status;
}

static int redo_view(F2_WRITER *w, const F2_RECOVERY *view, const F2_TIME *now)
{
    F2_VOLUME *v = w->v;
    unsigned moved = view->count ? 1u << WARM_NODE_LOG : 0;
    if (view->selected > REDO_BYTES_LIMIT / v->block_size) return F2_UNSUPPORTED;
    for (uint32_t i = 0; i < view->count; ++i)
        keep_segment(w, (v->log[i].block - v->main_blk) / BLOCKS_PER_SEGMENT);
    int status = claim_runs(w, view->run_count, &moved);
    for (unsigned i = 0; status == F2_OK && i < LOGS; ++i)
        if (moved & (1u << i)) status = next_segment(w, i);
    for (int others = 0; others < 2; ++others)
        for (uint32_t i = 0; status == F2_OK && i < view->selected; ++i) {
            const F2_LOG_NODE *r = &v->log[v->by_nid[i]];
            if ((r->nid != r->ino) == others) status = redo_node(w, r);
        }
    /* From here on, new nodes find all numbers of the log in use. */
    for (uint32_t i = 0; status == F2_OK && i < view->selected; ++i) {
        const F2_LOG_NODE *r = &v->log[v->by_nid[i]];
        if (r->created && r->nid != r->ino && r->flags >> 3 != XATTR_NODE_OFFSET) status = attach_leaf(w, r);
    }
    for (uint32_t i = 0; status == F2_OK && i < view->selected; ++i) {
        const F2_LOG_NODE *r = &v->log[v->by_nid[i]];
        uint8_t *inode = find_dirty(w, r->ino)->page;
        memset(inode + INODE_EXTENT, 0, 12);
        if (r->nid != r->ino) continue;
        /* Linux counted the blocks as well. If something went away that the
         * log does not show, the file would get old contents back. Only the
         * last fsync can miss some, because a power cut interrupted it. */
        status = read_fs_block(v, r->block, w->block);
        uint64_t ours = le64(inode + 24), linux = le64(w->block + 24);
        for (uint32_t k = 2; k < 5; ++k) /* Nodes without any leaf are not made again. */
            ours += le32(w->block + INODE_NIDS(v) + 4 * k) && !le32(inode + INODE_NIDS(v) + 4 * k);
        if (status == F2_OK && ours != linux && (ours > linux || v->log[view->count - 1].ino != r->ino))
            status = F2_UNSUPPORTED;
    }
    for (uint32_t i = 0; status == F2_OK && i < view->names; ++i)
        status = redo_name(w, &v->log[v->by_name[i]], now);
    for (uint32_t i = 0; status == F2_OK && i < view->orphan_count; ++i) status = drop_orphan(w, v->orphans[i]);
    if (status == F2_OK && w->blocks > le64(w->pack + 8)) status = F2_FULL;
    if (status == F2_OK) status = refresh_root(w);
    return status == F2_OK ? f2_commit(w) : status;
}

/* From now on, the parser only knows the last checkpoint and what has changed
 * since. If something fails, even while the new checkpoint is read again, the
 * old one and everything after it are still on the disk. */
static int redo_log(F2_WRITER *w, const F2_TIME *now)
{
    F2_VOLUME *v = w->v, *old = w->ops.allocate(w->ops.context, (uint32_t)sizeof(*old));
    if (!old) return F2_NO_MEMORY;
    *old = *v;
    memset(&v->recovery, 0, sizeof(v->recovery));
    v->scratch_valid = v->mapped_nodes = 0;
    v->decoded = v->previous = NULL;
    int status = redo_view(w, &old->recovery, now);
    if (status != F2_OK) {
        *v = *old;
        v->scratch_valid = v->mapped_nodes = 0;
        v->decoded = v->previous = NULL;
    }
    w->ops.release(w->ops.context, old);
    return status;
}
