/* SPDX-License-Identifier: GPL-3.0-only */
/* Built in place of f2core.c. The writer shares the parser's private
 * helpers this way, and the driver's translation unit stays untouched. */
#include "f2core.c"
#include "f2write.h"

#define WARM_DATA 1u
#define HOT_NODE_LOG DATA_SUMMARIES
#define LOGS (DATA_SUMMARIES + NODE_SUMMARIES)
#define WARM_NODE_LOG (DATA_SUMMARIES + 1u)
#define COLD_NODE_LOG (DATA_SUMMARIES + 2u)
#define FOOTER_COLD 1u
#define FOOTER_MARKS (LOG_FSYNC | LOG_DENTRY)
#define SEGMENT_BUSY 1u /* In use by the last checkpoint or taken since. */
#define SEGMENT_DIRTY 2u /* The record differs from the SIT block. */
#define INODE_PINNED 0x40u
#define INODE_INLINE_DATA 0x02u
#define INODE_DATA_EXIST 0x08u
#define INODE_FIXED (0x10u | 0x20u | 0x80000000u) /* Immutable, append only, device alias. */
#define INODE_EXTENT 348u /* The largest mapping, a hint that Linux reads through. */
#define FEATURE_QUOTA 0x0080u
#define CP_RESERVED_SEGMENTS 24u
#define CP_FREE_SEGMENTS 32u
#define CP_NODES 144u
#define CP_NEXT_NID 152u
#define CP_ELAPSED 168u

typedef struct {
    uint32_t segment, next;
    uint8_t alloc;
    uint8_t *summary; /* One block: the entries, an empty journal and the footer. */
} F2_LOG;

/* A node that changed since the last checkpoint. It has no new block
 * before the commit, however often it changes until then. */
typedef struct {
    uint32_t nid, ino;
    uint32_t block; /* In the last checkpoint, zero for a new node. */
    uint32_t chain; /* One-based index of the next one in the same bucket. */
    uint8_t version, log;
    uint8_t *page; /* NULL when the node is gone. */
} F2_DIRTY;

typedef struct {
    uint32_t nid, ino, block;
    uint8_t version;
} F2_NAT_UPDATE;

struct F2_WRITER {
    F2_VOLUME *v;
    F2_WRITE_OPS ops;
    F2_LOG log[LOGS];
    uint8_t *pack; /* First block of the checkpoint pack and its payload. */
    uint8_t *block; /* Transfer buffer. */
    uint8_t *spare; /* The same for summaries and inline contents. */
    uint8_t *sit; /* All records in their on-disk form. */
    uint8_t *state; /* SEGMENT_* of each segment. */
    F2_DIRTY *dirty;
    uint32_t *bucket; /* Finds a node in dirty by its number. */
    uint32_t dirty_count, dirty_capacity;
    uint32_t available, reserved, keep; /* The current request leaves keep segments free. */
    uint32_t cursor, next_nid;
    uint32_t pending[LOGS]; /* Blocks that the commit takes from each log. */
    uint64_t blocks; /* Allocated and reserved, as counted by the checkpoint. */
    uint32_t nodes;
    int failed;
};

static void put16(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value)
{
    put16(p, value);
    put16(p + 2, value >> 16);
}

static void put64(uint8_t *p, uint64_t value)
{
    put32(p, (uint32_t)value);
    put32(p + 4, (uint32_t)(value >> 32));
}

static int write_fs_block(F2_WRITER *w, uint32_t address, const uint8_t *data)
{
    uint32_t units = w->v->block_size / F2_BLOCK;
    return w->ops.write(w->ops.context, (uint64_t)address * units, units, data) == F2_OK ? F2_OK : F2_IO;
}

static uint8_t *segment_record(const F2_WRITER *w, uint32_t segment)
{
    return w->sit + (size_t)segment * SIT_RECORD_SIZE;
}

static uint32_t segment_blocks(const F2_WRITER *w, uint32_t segment)
{
    return le16(segment_record(w, segment)) & SIT_COUNT_MASK;
}

static const F2_LOG *log_of_segment(const F2_WRITER *w, uint32_t segment)
{
    for (unsigned i = 0; i < LOGS; ++i)
        if (w->log[i].segment == segment) return &w->log[i];
    return NULL;
}

/* A segment that lost its last block stays busy until the next commit,
 * because the last checkpoint still refers to its contents. */
static void find_free_segments(F2_WRITER *w)
{
    w->available = 0;
    for (uint32_t i = 0; i < main_segments(w->v); ++i) {
        if (segment_blocks(w, i) || log_of_segment(w, i)) {
            w->state[i] |= SEGMENT_BUSY;
        } else {
            w->state[i] &= SEGMENT_DIRTY;
            ++w->available;
        }
    }
}

/* How many segments a log still has to take for this many blocks. It may
 * not end on a full one, because a checkpoint names its next free block. */
static uint32_t new_segments(const F2_LOG *log, uint32_t blocks)
{
    if (!blocks) return log->next == BLOCKS_PER_SEGMENT;
    return log->alloc == ALLOC_LFS ? (log->next + blocks) / BLOCKS_PER_SEGMENT : 1 + blocks / BLOCKS_PER_SEGMENT;
}

/* Checked before each step that changes something. Besides one block of
 * data, a step changes the inode and at most three nodes below it, two of
 * which only point to others. The commit needs room for all of them.
 * Linux also expects its reserve to be free, to clean the volume later. */
static int check_room(const F2_WRITER *w)
{
    static const uint8_t step[LOGS] = { [WARM_DATA] = 1, [WARM_NODE_LOG] = 2, [COLD_NODE_LOG] = 2 };
    uint64_t needed = w->keep;
    for (unsigned i = 0; i < LOGS; ++i) needed += new_segments(&w->log[i], w->pending[i] + step[i]);
    return w->available >= needed ? F2_OK : F2_FULL;
}

/* Linux keeps the nodes of directories apart from those of files, and
 * both from the ones that point to other nodes. */
static uint8_t node_log(const F2_VOLUME *v, const uint8_t *page)
{
    uint32_t flags = le32(page + NODE_FOOTER(v) + 8), offset = flags >> 3, n = POINTERS(v);
    uint32_t last = 5 + 2 * n;
    if (offset == 3 || offset == 4 + n || offset == last || (offset > last && (offset - last - 1) % (n + 1) == 0))
        return COLD_NODE_LOG;
    return flags & FOOTER_COLD ? WARM_NODE_LOG : HOT_NODE_LOG;
}

/* The checkpoint pack holds the summaries of the current segments. Only
 * a segment that a log leaves needs its entry in the summary area. */
static int store_summary(F2_WRITER *w, const F2_LOG *log)
{
    F2_VOLUME *v = w->v;
    uint32_t per_block = v->block_size / SUMMARY_BYTES(v);
    uint32_t address = v->ssa + log->segment / per_block;
    const uint8_t *data = log->summary;
    if (per_block > 1) {
        int status = read_fs_block(v, address, w->spare);
        if (status != F2_OK) return status;
        memcpy(w->spare + (log->segment % per_block) * SUMMARY_BYTES(v), log->summary, SUMMARY_BYTES(v));
        data = w->spare;
    }
    v->scratch_valid = v->mapped_nodes = 0;
    return write_fs_block(w, address, data);
}

static int next_segment(F2_WRITER *w, unsigned index)
{
    F2_VOLUME *v = w->v;
    F2_LOG *log = &w->log[index];
    if (!w->available) return F2_FULL;
    int status = store_summary(w, log);
    if (status != F2_OK) return status;
    do {
        w->cursor = (w->cursor + 1) % main_segments(v);
    } while (w->state[w->cursor] & SEGMENT_BUSY);
    --w->available;
    w->state[w->cursor] = SEGMENT_BUSY | SEGMENT_DIRTY;
    uint8_t *record = segment_record(w, w->cursor);
    put16(record, index << SIT_TYPE_SHIFT);
    memcpy(record + 2 + SIT_MAP_BYTES, w->pack + CP_ELAPSED, 8);
    log->segment = w->cursor;
    log->next = 0;
    log->alloc = ALLOC_LFS;
    memset(log->summary, 0, v->block_size);
    log->summary[SUMMARY_FOOTER(v)] = index >= DATA_SUMMARIES;
    return F2_OK;
}

/* Append only. A log that Linux left in slack reuse mode is not continued,
 * and blocks freed since the last commit are never taken again. */
static int take_block(F2_WRITER *w, unsigned index, uint32_t nid, uint8_t version,
                      uint32_t slot, uint32_t *address)
{
    F2_LOG *log = &w->log[index];
    if (log->alloc != ALLOC_LFS || log->next == BLOCKS_PER_SEGMENT) {
        int status = next_segment(w, index);
        if (status != F2_OK) return status;
    }
    uint8_t *record = segment_record(w, log->segment);
    uint32_t next = log->next++;
    put16(record, ((segment_blocks(w, log->segment) + 1) | index << SIT_TYPE_SHIFT));
    record[2 + next / 8] |= (uint8_t)(0x80u >> (next % 8));
    w->state[log->segment] |= SEGMENT_DIRTY;
    uint8_t *entry = log->summary + next * SUMMARY_ENTRY_SIZE;
    put32(entry, nid);
    entry[4] = version;
    put16(entry + 5, slot);
    *address = w->v->main_blk + log->segment * BLOCKS_PER_SEGMENT + next;
    return F2_OK;
}

static int drop_block(F2_WRITER *w, uint32_t address, int is_node)
{
    if (!is_main(w->v, address)) return F2_BAD;
    uint32_t segment = (address - w->v->main_blk) / BLOCKS_PER_SEGMENT;
    uint32_t bit = (address - w->v->main_blk) % BLOCKS_PER_SEGMENT;
    uint8_t *record = segment_record(w, segment);
    if ((le16(record) >> SIT_TYPE_SHIFT >= DATA_SUMMARIES) != is_node || !msb_bit(record + 2, bit))
        return F2_BAD;
    put16(record, le16(record) - 1u);
    record[2 + bit / 8] &= (uint8_t)~(0x80u >> (bit % 8));
    w->state[segment] |= SEGMENT_DIRTY;
    return F2_OK;
}

/* Before a data block is read or dropped, its reverse mapping must name
 * the same address slot. Covers blocks written since the commit as well. */
static int check_owned(F2_WRITER *w, uint32_t address, uint32_t nid, uint8_t version, uint32_t slot)
{
    F2_VOLUME *v = w->v;
    if (!is_main(v, address)) return F2_BAD;
    uint32_t segment = (address - v->main_blk) / BLOCKS_PER_SEGMENT;
    uint32_t bit = (address - v->main_blk) % BLOCKS_PER_SEGMENT;
    const uint8_t *record = segment_record(w, segment);
    if (le16(record) >> SIT_TYPE_SHIFT >= DATA_SUMMARIES || !msb_bit(record + 2, bit)) return F2_BAD;
    const F2_LOG *log = log_of_segment(w, segment);
    const uint8_t *summary;
    if (log) {
        summary = log->summary;
    } else {
        uint32_t per_block = v->block_size / SUMMARY_BYTES(v);
        int status = load_page(v, v->ssa + segment / per_block, DATA_SUMMARY_PAGE);
        if (status != F2_OK) return status;
        summary = v->scratch[DATA_SUMMARY_PAGE] + (segment % per_block) * SUMMARY_BYTES(v);
    }
    const uint8_t *entry = summary + bit * SUMMARY_ENTRY_SIZE;
    return summary[SUMMARY_FOOTER(v)] == SUMMARY_TYPE_DATA && le32(entry) == nid &&
        entry[4] == version && le16(entry + 5) == slot ? F2_OK : F2_BAD;
}

static F2_DIRTY *find_dirty(const F2_WRITER *w, uint32_t nid)
{
    uint32_t i = w->dirty_capacity ? w->bucket[nid % w->dirty_capacity] : 0;
    while (i && w->dirty[i - 1].nid != nid) i = w->dirty[i - 1].chain;
    return i ? &w->dirty[i - 1] : NULL;
}

static void link_dirty(F2_WRITER *w, uint32_t index)
{
    uint32_t *head = &w->bucket[w->dirty[index].nid % w->dirty_capacity];
    w->dirty[index].chain = *head;
    *head = index + 1;
}

/* Remember a node, with a copy of its page unless it is gone. */
static int add_dirty(F2_WRITER *w, F2_DIRTY node, const uint8_t *page, F2_DIRTY **out)
{
    if (w->dirty_count == w->dirty_capacity) {
        uint32_t capacity = w->dirty_capacity ? w->dirty_capacity * 2 : 16;
        uint32_t entry = (uint32_t)(sizeof(F2_DIRTY) + sizeof(uint32_t));
        F2_DIRTY *grown = capacity > UINT32_MAX / entry ? NULL :
            w->ops.allocate(w->ops.context, capacity * entry);
        if (!grown) return F2_NO_MEMORY;
        if (w->dirty) {
            memcpy(grown, w->dirty, w->dirty_count * sizeof(*grown));
            w->ops.release(w->ops.context, w->dirty);
        }
        w->dirty = grown;
        w->bucket = (uint32_t *)(grown + capacity);
        w->dirty_capacity = capacity;
        memset(w->bucket, 0, capacity * sizeof(*w->bucket));
        for (uint32_t i = 0; i < w->dirty_count; ++i) link_dirty(w, i);
    }
    node.page = NULL;
    if (page) {
        node.page = w->ops.allocate(w->ops.context, w->v->block_size);
        if (!node.page) return F2_NO_MEMORY;
        memcpy(node.page, page, w->v->block_size);
        node.log = node_log(w->v, page);
        ++w->pending[node.log];
    }
    w->dirty[w->dirty_count] = node;
    link_dirty(w, w->dirty_count);
    *out = &w->dirty[w->dirty_count++];
    return F2_OK;
}

static void drop_dirty(F2_WRITER *w)
{
    while (w->dirty_count) {
        uint8_t *page = w->dirty[--w->dirty_count].page;
        if (page) w->ops.release(w->ops.context, page);
    }
    if (w->bucket) memset(w->bucket, 0, w->dirty_capacity * sizeof(*w->bucket));
    memset(w->pending, 0, sizeof(w->pending));
}

/* The current state of a node. Its page is only for reading and expires
 * when the same slot is loaded again or the node becomes dirty. */
static int look_node(F2_WRITER *w, uint32_t nid, uint32_t ino, uint32_t offset, unsigned slot, F2_DIRTY *out)
{
    const F2_DIRTY *known = find_dirty(w, nid);
    if (known) {
        *out = *known;
        return known->page && known->ino == ino && valid_footer(w->v, known->page, nid, ino, offset) ? F2_OK : F2_BAD;
    }
    memset(out, 0, sizeof(*out));
    out->nid = nid;
    out->ino = ino;
    out->page = w->v->scratch[slot];
    return map_node(w->v, nid, ino, offset, slot, &out->block, &out->version);
}

/* The returned pointer expires when another node becomes dirty. Its page
 * stays until the commit or until the node goes. */
static int change_node(F2_WRITER *w, uint32_t nid, uint32_t ino, uint32_t offset, F2_DIRTY **out)
{
    F2_DIRTY node;
    int status = look_node(w, nid, ino, offset, NODE_PAGE, &node);
    if (status != F2_OK) return status;
    *out = find_dirty(w, nid);
    return *out ? F2_OK : add_dirty(w, node, node.page, out);
}

/* Blocks in use by the volume and by the file, which counts its nodes too. */
static int count_block(F2_WRITER *w, uint32_t ino, int more)
{
    uint8_t *blocks = find_dirty(w, ino)->page + 24;
    if (!more && (le64(blocks) <= 1 || w->blocks <= 1)) return F2_BAD;
    put64(blocks, more ? le64(blocks) + 1 : le64(blocks) - 1);
    w->blocks = more ? w->blocks + 1 : w->blocks - 1;
    return F2_OK;
}

/* A number that the last checkpoint still uses is not taken again before
 * the next one. */
static int new_node(F2_WRITER *w, uint32_t ino, uint32_t offset, F2_DIRTY **out)
{
    F2_VOLUME *v = w->v;
    F2_DIRTY node = {0};
    uint32_t left = v->nat_bytes * 8 * NAT_PER_BLOCK(v), owner, block = 1;
    for (; left && block; --left) {
        if (!valid_nid(v, ++w->next_nid)) w->next_nid = 3;
        if (find_dirty(w, w->next_nid)) continue;
        int status = checkpoint_nat(v, w->next_nid, &owner, &block, &node.version);
        if (status != F2_OK) return status;
    }
    if (block) return F2_FULL;
    node.nid = w->next_nid;
    node.ino = ino;
    uint8_t *footer = w->block + NODE_FOOTER(v);
    memset(w->block, 0, v->block_size);
    put32(footer, node.nid);
    put32(footer + 4, ino);
    put32(footer + 8, offset << 3 | (le32(find_dirty(w, ino)->page + NODE_FOOTER(v) + 8) & FOOTER_COLD));
    int status = add_dirty(w, node, w->block, out);
    if (status != F2_OK) return status;
    ++w->nodes;
    return count_block(w, ino, 1);
}

/* The number becomes free with the commit. A higher version then tells
 * the next node with this number from the old one. */
static int drop_node(F2_WRITER *w, F2_DIRTY node)
{
    F2_DIRTY *known = find_dirty(w, node.nid);
    int status = known ? F2_OK : add_dirty(w, node, NULL, &known);
    if (status != F2_OK) return status;
    if (known->page) {
        w->ops.release(w->ops.context, known->page);
        known->page = NULL;
        --w->pending[known->log];
    }
    if (known->block) ++known->version;
    --w->nodes;
    return count_block(w, node.ino, 0);
}

static int drop_data(F2_WRITER *w, uint32_t address, const F2_DIRTY *node, uint32_t slot)
{
    if (address != UINT32_MAX) {
        int status = check_owned(w, address, node->nid, node->version, slot);
        if (status == F2_OK) status = drop_block(w, address, 0);
        if (status != F2_OK) return status;
    }
    return count_block(w, node->ino, 0);
}

static void seal_inode(const F2_VOLUME *v, uint8_t *p)
{
    if (!(v->features & FEATURE_INODE_CHECKSUM) || !(p[3] & INODE_FLAG_EXTRA) ||
        le16(p + INODE_ADDR_START) < 12)
        return;
    put32(p + 368, 0);
    uint32_t crc = crc32(v->seed, p + NODE_FOOTER(v) + 4, 4);
    crc = crc32(crc, p + 68, 4);
    put32(p + 368, crc32(crc, p, v->block_size));
}

/* The way to the address of a page. Step 0 is the inode, the others are
 * the nodes below it. */
typedef struct {
    uint32_t depth, found; /* The last step, and the last one that exists. */
    uint32_t nid[4], offset[4], position[4]; /* Byte position of what leads on. */
    uint32_t slot, address;
    uint8_t version; /* Of the last node that exists. */
} F2_PLACE;

static int set_path(const F2_VOLUME *v, const F2_NODE *node, uint64_t page, F2_PLACE *at)
{
    uint32_t n = POINTERS(v), root;
    uint64_t wide = (uint64_t)n * n;
    memset(at, 0, sizeof(*at));
    at->nid[0] = node->ino;
    if (page < node->addresses) {
        at->slot = (uint32_t)page;
        at->position[0] = node->data_start + 4 * at->slot;
        return F2_OK;
    }
    page -= node->addresses;
    if (page < 2u * n) {
        root = (uint32_t)(page / n);
        at->depth = 1;
        at->offset[1] = 1 + root;
    } else if ((page -= 2u * n) < 2u * wide) {
        root = 2 + (uint32_t)(page / wide);
        at->depth = 2;
        at->position[1] = (uint32_t)(page / n % n);
        at->offset[1] = 3 + (root - 2) * (n + 1);
        at->offset[2] = at->offset[1] + 1 + at->position[1];
    } else if ((page -= 2u * wide) < wide * n) {
        root = 4;
        at->depth = 3;
        at->position[1] = (uint32_t)(page / wide);
        at->position[2] = (uint32_t)(page / n % n);
        at->offset[1] = 5 + 2 * n;
        at->offset[2] = at->offset[1] + 1 + at->position[1] * (n + 1);
        at->offset[3] = at->offset[2] + 1 + at->position[2];
    } else {
        return F2_BAD;
    }
    at->slot = (uint32_t)(page % n);
    at->position[0] = INODE_NIDS(v) + 4 * root;
    at->position[1] *= 4;
    at->position[2] *= 4;
    at->position[at->depth] = 4 * at->slot;
    return F2_OK;
}

static int find_page(F2_WRITER *w, const F2_NODE *node, uint64_t page, F2_PLACE *at)
{
    static const unsigned slots[] = { INODE_PAGE, NODE_PAGE, CP_FIRST_PAGE, CP_SECOND_PAGE };
    int status = set_path(w->v, node, page, at);
    for (uint32_t i = 0; status == F2_OK; ++i) {
        F2_DIRTY step;
        status = look_node(w, at->nid[i], node->ino, at->offset[i], slots[i], &step);
        if (status != F2_OK) break;
        at->found = i;
        at->version = step.version;
        uint32_t next = le32(step.page + at->position[i]);
        if (i == at->depth) at->address = next;
        if (i == at->depth || !next) break;
        at->nid[i + 1] = next;
    }
    return status;
}

static int is_written(uint32_t address)
{
    return address && address != UINT32_MAX;
}

/* What the page holds now. Anything past the end of the file is not part
 * of it, whatever the block has there. */
static int read_page(F2_WRITER *w, const F2_NODE *node, uint64_t page, uint32_t address)
{
    uint32_t size = w->v->block_size;
    memset(w->block, 0, size);
    if (!is_written(address) || page * size >= node->size) return F2_OK;
    int status = read_fs_block(w->v, address, w->block);
    uint64_t left = node->size - page * size;
    if (left < size) memset(w->block + left, 0, (size_t)(size - left));
    return status;
}

/* Replace part of one page. The old block stays as it is on the disk. */
static int replace_page(F2_WRITER *w, const F2_NODE *node, uint64_t page, uint32_t within,
                        const uint8_t *data, uint32_t bytes)
{
    F2_VOLUME *v = w->v;
    F2_PLACE at;
    F2_DIRTY *leaf;
    int status = check_room(w);
    if (status != F2_OK) return status;
    status = find_page(w, node, page, &at);
    if (status == F2_OK && is_written(at.address))
        status = check_owned(w, at.address, at.nid[at.depth], at.version, at.slot);
    if (status != F2_OK) return status;
    if (!at.address) {
        if (v->features & FEATURE_QUOTA) return F2_UNSUPPORTED;
        if (w->blocks + at.depth - at.found >= le64(w->pack + 8)) return F2_FULL;
    }

    status = change_node(w, at.nid[at.found], node->ino, at.offset[at.found], &leaf);
    for (uint32_t i = at.found; status == F2_OK && i < at.depth; ++i) {
        uint8_t *parent = leaf->page;
        status = new_node(w, node->ino, at.offset[i + 1], &leaf);
        if (status == F2_OK) put32(parent + at.position[i], leaf->nid);
    }
    if (status != F2_OK) return status;
    if (bytes != v->block_size) {
        status = read_page(w, node, page, at.address);
        if (status != F2_OK) return status;
        memcpy(w->block + within, data, bytes);
        data = w->block;
    }
    uint32_t address;
    status = take_block(w, WARM_DATA, leaf->nid, leaf->version, at.slot, &address);
    if (status == F2_OK) status = write_fs_block(w, address, data);
    if (status == F2_OK && is_written(at.address)) status = drop_block(w, at.address, 0);
    if (status == F2_OK && !at.address) status = count_block(w, node->ino, 1);
    if (status != F2_OK) return status;
    put32(leaf->page + at.position[at.depth], address);
    memset(find_dirty(w, node->ino)->page + INODE_EXTENT, 0, 12);
    return F2_OK;
}

/* Give back the pages of a subtree from the given one on. If that is its
 * first one, the node goes as well. Level 0 holds the addresses of data. */
static int cut_node(F2_WRITER *w, uint32_t ino, uint32_t nid, uint32_t offset, uint32_t level, uint64_t first)
{
    static const unsigned slots[] = { NODE_PAGE, CP_FIRST_PAGE, CP_SECOND_PAGE };
    uint32_t n = POINTERS(w->v);
    uint64_t width = level == 0 ? 1 : level == 1 ? n : (uint64_t)n * n;
    F2_DIRTY node, *changed;
    int status = look_node(w, nid, ino, offset, slots[level], &node);
    for (uint32_t i = (uint32_t)(first / width); status == F2_OK && i < n; ++i) {
        uint32_t child = le32(node.page + 4 * i);
        uint64_t rest = i == first / width ? first % width : 0;
        if (!child) continue;
        status = level ? cut_node(w, ino, child, offset + 1 + i * (level == 2 ? n + 1 : 1), level - 1, rest) :
            drop_data(w, child, &node, i);
        if (status != F2_OK || !first || rest) continue;
        status = change_node(w, nid, ino, offset, &changed);
        if (status != F2_OK) break;
        node.page = changed->page;
        put32(node.page + 4 * i, 0);
    }
    return status == F2_OK && !first ? drop_node(w, node) : status;
}

/* Everything from node->size on reads as zero afterwards and has no block.
 * F2_FULL leaves the file as it was. */
static int trim(F2_WRITER *w, const F2_NODE *node)
{
    F2_VOLUME *v = w->v;
    uint32_t n = POINTERS(v), rest = (uint32_t)(node->size % v->block_size);
    uint64_t first = node->size / v->block_size;
    int status = F2_OK;
    if (v->features & FEATURE_QUOTA) return F2_UNSUPPORTED;
    if (rest) {
        F2_PLACE at;
        status = find_page(w, node, first, &at);
        if (status == F2_OK && is_written(at.address)) {
            status = read_fs_block(v, at.address, w->block);
            while (status == F2_OK && rest < v->block_size && !w->block[rest]) ++rest;
            if (status == F2_OK && rest < v->block_size)
                status = replace_page(w, node, first, 0, w->block, 0);
        }
        ++first;
    }

    uint8_t *page = find_dirty(w, node->ino)->page;
    F2_DIRTY inode = *find_dirty(w, node->ino);
    for (uint64_t i = first; status == F2_OK && i < node->addresses; ++i) {
        uint8_t *p = page + node->data_start + 4 * i;
        if (!le32(p)) continue;
        status = drop_data(w, le32(p), &inode, (uint32_t)i);
        put32(p, 0);
    }
    uint64_t start = node->addresses, width = n;
    uint32_t offset = 1;
    for (uint32_t root = 0; status == F2_OK && root < 5; ++root) {
        uint8_t *p = page + INODE_NIDS(v) + 4 * root;
        uint32_t level = root / 2;
        if (level && !(root % 2)) width *= n;
        if (le32(p) && first < start + width) {
            uint64_t kept = first > start ? first - start : 0;
            status = cut_node(w, node->ino, le32(p), offset, level, kept);
            if (!kept) put32(p, 0);
        }
        start += width;
        offset += level ? n + 1 : 1;
    }
    memset(page + INODE_EXTENT, 0, 12);
    return status;
}

/* Linux does not open larger files, whatever the inode has room for. */
static uint64_t largest_size(const F2_VOLUME *v)
{
    uint64_t bytes = external_slots(v, POINTERS(v)) * v->block_size;
    return bytes < UINT64_C(1) << 44 ? bytes : UINT64_C(1) << 44;
}

/* Read the inode in its current state and make it writable. */
static int open_file(F2_WRITER *w, uint32_t ino, F2_NODE *node, uint8_t **page)
{
    F2_DIRTY inode, *changed;
    int status = look_node(w, ino, ino, 0, INODE_PAGE, &inode);
    if (status == F2_OK) status = parse_inode(w->v, ino, inode.block, inode.page, 0, node);
    if (status != F2_OK) return status;
    if (node->kind != F2_FILE || node->unsupported || node->verity || node->cluster_pages ||
        (inode.page[3] & INODE_PINNED) || (le32(inode.page + 80) & INODE_FIXED))
        return F2_UNSUPPORTED;
    status = check_room(w);
    if (status != F2_OK) return status;
    status = change_node(w, ino, ino, 0, &changed);
    if (status == F2_OK) *page = changed->page;
    return status;
}

static uint32_t inline_capacity(const F2_NODE *node)
{
    return node->addresses * 4;
}

/* Move the contents from the inode to a block of their own. */
static int leave_inode(F2_WRITER *w, F2_NODE *node, uint8_t *p)
{
    F2_VOLUME *v = w->v;
    uint32_t bytes = (uint32_t)node->size;
    if (v->features & FEATURE_QUOTA) return F2_UNSUPPORTED;
    if (w->blocks >= le64(w->pack + 8)) return F2_FULL;
    /* Once the contents are out of the inode, the block has to work out. */
    int status = check_room(w);
    if (status != F2_OK) return status;
    memcpy(w->spare, p + node->data_start, bytes);
    /* The addresses start one word earlier than inline contents. */
    memset(p + node->data_start - 4, 0, 4 + (size_t)inline_capacity(node));
    p[3] = (uint8_t)(p[3] & ~(INODE_INLINE_DATA | INODE_DATA_EXIST));
    seal_inode(v, p);
    status = parse_inode(v, node->ino, node->block, p, 0, node);
    return status == F2_OK && bytes ? replace_page(w, node, 0, 0, w->spare, bytes) : status;
}

static void finish_inode(const F2_VOLUME *v, uint8_t *p, uint64_t size, const F2_TIME *now)
{
    put64(p + 16, size);
    put64(p + 40, (uint64_t)now->seconds);
    put64(p + 48, (uint64_t)now->seconds);
    put32(p + 60, now->nanoseconds);
    put32(p + 64, now->nanoseconds);
    seal_inode(v, p);
}

static int write_file(F2_WRITER *w, uint32_t ino, uint64_t offset, const uint8_t *data,
                      uint32_t length, const F2_TIME *now, uint32_t *done)
{
    F2_VOLUME *v = w->v;
    F2_NODE node;
    uint8_t *p;
    int status = open_file(w, ino, &node, &p);
    if (status != F2_OK) return status;
    if (offset > largest_size(v) || length > largest_size(v) - offset) return F2_UNSUPPORTED;
    if (node.inline_data && offset + length > inline_capacity(&node)) status = leave_inode(w, &node, p);
    if (status == F2_OK && node.inline_data) {
        uint8_t *contents = p + node.data_start;
        if (offset > node.size) memset(contents + node.size, 0, (size_t)(offset - node.size));
        memcpy(contents + offset, data, length);
        p[3] |= INODE_DATA_EXIST;
        *done = length;
    } else if (status == F2_OK && offset > node.size) {
        status = trim(w, &node);
    }
    while (status == F2_OK && *done < length) {
        uint32_t within = (uint32_t)((offset + *done) % v->block_size);
        uint32_t bytes = v->block_size - within;
        if (bytes > length - *done) bytes = length - *done;
        status = replace_page(w, &node, (offset + *done) / v->block_size, within, data + *done, bytes);
        if (status == F2_OK) *done += bytes;
    }
    if (*done) finish_inode(v, p, offset + *done > node.size ? offset + *done : node.size, now);
    else seal_inode(v, p);
    return status;
}

static int resize_file(F2_WRITER *w, uint32_t ino, uint64_t size, const F2_TIME *now)
{
    F2_VOLUME *v = w->v;
    F2_NODE node;
    uint8_t *p;
    int status = open_file(w, ino, &node, &p);
    if (status != F2_OK) return status;
    if (size > largest_size(v)) return F2_UNSUPPORTED;
    if (node.inline_data && size > inline_capacity(&node)) status = leave_inode(w, &node, p);
    if (size < node.size) node.size = size;
    if (status == F2_OK && node.inline_data) {
        memset(p + node.data_start + node.size, 0, (size_t)(inline_capacity(&node) - node.size));
        if (!size) p[3] = (uint8_t)(p[3] & ~INODE_DATA_EXIST);
    } else if (status == F2_OK) {
        status = trim(w, &node);
    }
    if (status == F2_OK) finish_inode(v, p, size, now);
    else seal_inode(v, p);
    return status;
}

static int finish_request(F2_WRITER *w, int status)
{
    w->failed = status != F2_OK && status != F2_FULL && status != F2_UNSUPPORTED;
    return status;
}

int f2_write(F2_WRITER *w, uint32_t ino, uint64_t offset, const uint8_t *data,
             uint32_t length, const F2_TIME *now, uint32_t *done)
{
    *done = 0;
    if (w->failed) return F2_IO;
    w->keep = w->reserved;
    return length ? finish_request(w, write_file(w, ino, offset, data, length, now, done)) : F2_OK;
}

int f2_resize(F2_WRITER *w, uint32_t ino, uint64_t size, const F2_TIME *now)
{
    if (w->failed) return F2_IO;
    /* Without cleaning, a full volume gets space back only this way. */
    w->keep = w->reserved / 2;
    return finish_request(w, resize_file(w, ino, size, now));
}

/* Returns the copy that the new checkpoint selects. */
static int switch_copy(F2_WRITER *w, uint32_t start, uint32_t bit)
{
    uint8_t *p = w->pack + start + bit / 8;
    *p ^= (uint8_t)(0x80u >> (bit % 8));
    return msb_bit(p, bit % 8);
}

static int write_nodes(F2_WRITER *w, F2_NAT_UPDATE *updates, uint32_t *count)
{
    F2_VOLUME *v = w->v;
    for (uint32_t i = 0; i < w->dirty_count; ++i) {
        F2_DIRTY *node = &w->dirty[i];
        uint32_t address = 0;
        int status = node->page ? take_block(w, node->log, node->nid, 0, 0, &address) : F2_OK;
        if (status == F2_OK && node->block) status = drop_block(w, node->block, 1);
        if (status != F2_OK) return status;
        if (node->page) {
            /* No checkpoint has version zero. After a crash these nodes must
             * not look like a log that can be rolled forward. */
            uint8_t *footer = node->page + NODE_FOOTER(v);
            put32(footer + 8, le32(footer + 8) & ~FOOTER_MARKS);
            put64(footer + 12, 0);
            put32(footer + 20, address + 1);
            if (node->nid == node->ino) seal_inode(v, node->page);
            status = write_fs_block(w, address, node->page);
            if (status != F2_OK) return status;
        } else if (!node->block) {
            continue; /* Came and went since the last commit. */
        }

        uint32_t j = 0;
        while (j < v->journal_count && updates[j].nid != node->nid) ++j;
        if (j == v->journal_count) j = (*count)++;
        updates[j].nid = node->nid;
        updates[j].ino = node->ino;
        updates[j].block = address;
        updates[j].version = node->version;
    }
    return F2_OK;
}

static int write_nat(F2_WRITER *w, F2_NAT_UPDATE *updates, uint32_t count)
{
    F2_VOLUME *v = w->v;
    for (uint32_t gap = count / 2; gap; gap /= 2) {
        for (uint32_t i = gap; i < count; ++i) {
            F2_NAT_UPDATE moved = updates[i];
            uint32_t j = i;
            for (; j >= gap && updates[j - gap].nid > moved.nid; j -= gap) updates[j] = updates[j - gap];
            updates[j] = moved;
        }
    }
    for (uint32_t i = 0; i < count;) {
        uint32_t index = updates[i].nid / NAT_PER_BLOCK(v);
        uint32_t first = v->nat + (index / BLOCKS_PER_SEGMENT) * (2 * BLOCKS_PER_SEGMENT) +
            index % BLOCKS_PER_SEGMENT;
        int second = switch_copy(w, v->nat_bitmap_start, index);
        int status = read_fs_block(v, first + (second ? 0 : BLOCKS_PER_SEGMENT), w->block);
        if (status != F2_OK) return status;
        for (; i < count && updates[i].nid / NAT_PER_BLOCK(v) == index; ++i) {
            uint8_t *entry = w->block + (updates[i].nid % NAT_PER_BLOCK(v)) * NAT_RECORD_SIZE;
            entry[0] = updates[i].version;
            put32(entry + 1, updates[i].ino);
            put32(entry + 5, updates[i].block);
        }
        status = write_fs_block(w, first + (second ? BLOCKS_PER_SEGMENT : 0), w->block);
        if (status != F2_OK) return status;
    }
    return F2_OK;
}

static int write_sit(F2_WRITER *w)
{
    F2_VOLUME *v = w->v;
    uint32_t segments = main_segments(v);
    for (uint32_t first = 0; first < segments; first += SIT_PER_BLOCK(v)) {
        uint32_t count = segments - first < SIT_PER_BLOCK(v) ? segments - first : SIT_PER_BLOCK(v);
        int changed = 0;
        for (uint32_t i = first; i < first + count; ++i) {
            changed |= w->state[i] & SEGMENT_DIRTY;
            w->state[i] &= SEGMENT_BUSY;
        }
        if (!changed) continue;
        uint32_t index = first / SIT_PER_BLOCK(v);
        memset(w->block, 0, v->block_size);
        memcpy(w->block, segment_record(w, first), count * SIT_RECORD_SIZE);
        int second = switch_copy(w, v->sit_bitmap_start, index);
        int status = write_fs_block(w, v->sit + index + (second ? v->sit_bytes * 8 : 0), w->block);
        if (status != F2_OK) return status;
    }
    return F2_OK;
}

/* The pack that is not in use. It counts only once its last block, a copy
 * of the first one, is there too. That block waits for everything else. */
static int write_pack(F2_WRITER *w)
{
    F2_VOLUME *v = w->v;
    uint8_t *head = w->pack;
    uint32_t address = v->checkpoint_block == v->cp ? v->cp + BLOCKS_PER_SEGMENT : v->cp;
    uint32_t summary = 1 + v->payload, tail = summary + LOGS, unused = 0;
    for (uint32_t i = 0; i < main_segments(v); ++i)
        unused += !segment_blocks(w, i) && !log_of_segment(w, i);
    put64(head, le64(head) + 1);
    put64(head + 16, w->blocks);
    put32(head + CP_NODES, w->nodes);
    put32(head + CP_NEXT_NID, w->next_nid);
    put32(head + CP_FREE_SEGMENTS, unused);
    for (unsigned i = 0; i < DATA_SUMMARIES; ++i) {
        const F2_LOG *data = &w->log[i], *node = &w->log[DATA_SUMMARIES + i];
        put32(head + CP_CUR_DATA_SEG + 4 * i, data->segment);
        put16(head + CP_CUR_DATA_OFF + 2 * i, data->next);
        put32(head + CP_CUR_NODE_SEG + 4 * i, node->segment);
        put16(head + CP_CUR_NODE_OFF + 2 * i, node->next);
        head[CP_ALLOC_TYPE + i] = data->alloc;
        head[CP_ALLOC_TYPE + DATA_SUMMARIES + i] = node->alloc;
    }
    /* Every checkpoint describes a complete volume with nothing to replay.
     * The optional NAT bits would need an update. Without the flag Linux
     * reads the NAT itself. */
    put32(head + CP_FLAGS, (le32(head + CP_FLAGS) & CP_LARGE_NAT_BITMAP) | CP_UNMOUNT | CP_CRC_RECOVERY);
    put32(head + CP_SUMMARY, summary);
    put32(head + CP_BLOCKS, tail + 1);
    uint32_t offset = le32(head + CP_CRC);
    uint32_t crc = crc32(SUPER_MAGIC, head, offset);
    put32(head + offset, crc32(crc, head + offset + 4, v->block_size - offset - 4));

    int status = F2_OK;
    for (uint32_t i = 0; status == F2_OK && i < summary; ++i)
        status = write_fs_block(w, address + i, head + i * v->block_size);
    for (uint32_t i = 0; status == F2_OK && i < LOGS; ++i)
        status = write_fs_block(w, address + summary + i, w->log[i].summary);
    if (status == F2_OK && w->ops.flush(w->ops.context) != F2_OK) status = F2_IO;
    if (status == F2_OK) status = write_fs_block(w, address + tail, head);
    if (status == F2_OK && w->ops.flush(w->ops.context) != F2_OK) status = F2_IO;
    if (status != F2_OK) return status;

    /* Continue from what is on the disk now. */
    v->scratch_valid = v->mapped_nodes = 0;
    v->decoded = v->previous = NULL;
    status = checkpoint_copy(v, address, CP_FIRST_PAGE);
    if (status == F2_OK) status = parse_checkpoint(v, address, CP_FIRST_PAGE);
    return status == F2_OK ? f2_inode(v, 3, &v->root) : status;
}

static int commit(F2_WRITER *w, F2_NAT_UPDATE *updates)
{
    F2_VOLUME *v = w->v;
    uint32_t count = v->journal_count;
    /* The new checkpoint starts with empty journals. */
    for (uint32_t i = 0; i < count; ++i) {
        updates[i].nid = v->journal[i].nid;
        updates[i].ino = v->journal[i].owner;
        updates[i].block = v->journal[i].addr;
        updates[i].version = v->journal[i].version;
    }
    int status = write_nodes(w, updates, &count);
    /* The next free block of a log must exist, so a full one moves on. */
    for (unsigned i = 0; status == F2_OK && i < LOGS; ++i)
        if (w->log[i].next == BLOCKS_PER_SEGMENT) status = next_segment(w, i);
    if (status == F2_OK) status = write_nat(w, updates, count);
    if (status == F2_OK) status = write_sit(w);
    return status == F2_OK ? write_pack(w) : status;
}

int f2_commit(F2_WRITER *w)
{
    if (w->failed) return F2_IO;
    w->failed = 1;
    uint32_t count = w->v->journal_count + w->dirty_count;
    F2_NAT_UPDATE *updates = w->ops.allocate(w->ops.context, (count + 1) * (uint32_t)sizeof(*updates));
    if (!updates) return F2_NO_MEMORY;
    int status = commit(w, updates);
    w->ops.release(w->ops.context, updates);
    if (status != F2_OK) return status;
    drop_dirty(w);
    find_free_segments(w);
    w->failed = 0;
    return F2_OK;
}

/* Moving a block of a section with several segments has further rules. */
static int check_sections(F2_WRITER *w)
{
    for (uint32_t i = 0; i < 2; ++i) {
        int status = read_fs_block(w->v, i, w->block);
        if (status != F2_OK) return status;
        const uint8_t *s = w->block + SUPER_OFFSET;
        if (check_super_header(s) == F2_OK) return le32(s + 24) == 1 ? F2_OK : F2_UNSUPPORTED;
    }
    return F2_BAD;
}

static int load_logs(F2_WRITER *w)
{
    F2_VOLUME *v = w->v;
    int compact = (v->cp_flags & CP_COMPACT) != 0;
    uint32_t nodes = v->checkpoint_block + le32(w->pack + CP_BLOCKS) - 1 - NODE_SUMMARIES;
    for (unsigned i = 0; i < LOGS; ++i) {
        F2_LOG *log = &w->log[i];
        int is_node = i >= DATA_SUMMARIES;
        uint32_t k = is_node ? i - DATA_SUMMARIES : i;
        log->segment = le32(w->pack + (is_node ? CP_CUR_NODE_SEG : CP_CUR_DATA_SEG) + 4 * k);
        log->next = le16(w->pack + (is_node ? CP_CUR_NODE_OFF : CP_CUR_DATA_OFF) + 2 * k);
        log->alloc = w->pack[CP_ALLOC_TYPE + i];
        if (log->segment >= main_segments(v) || log->next >= BLOCKS_PER_SEGMENT || log->alloc > ALLOC_SSR)
            return F2_BAD;
        for (unsigned j = 0; j < i; ++j)
            if (w->log[j].segment == log->segment) return F2_BAD;
        const uint8_t *record = segment_record(w, log->segment);
        if (segment_blocks(w, log->segment) && (uint32_t)le16(record) >> SIT_TYPE_SHIFT != i) return F2_BAD;
        for (uint32_t bit = log->next; bit < (log->alloc == ALLOC_SSR ? log->next + 1 : BLOCKS_PER_SEGMENT); ++bit)
            if (msb_bit(record + 2, bit)) return F2_BAD;

        if (compact && !is_node) {
            for (uint32_t slot = 0; slot < v->current_data[i].entry_count; ++slot) {
                uint32_t index = v->current_data[i].first_entry + slot;
                int first = index < COMPACT_FIRST_COUNT(v);
                int status = load_page(v, v->summary_start + !first, DATA_SUMMARY_PAGE);
                if (status != F2_OK) return status;
                uint32_t position = first ? COMPACT_START(v) + index * SUMMARY_ENTRY_SIZE :
                    (index - COMPACT_FIRST_COUNT(v)) * SUMMARY_ENTRY_SIZE;
                memcpy(log->summary + slot * SUMMARY_ENTRY_SIZE,
                       v->scratch[DATA_SUMMARY_PAGE] + position, SUMMARY_ENTRY_SIZE);
            }
        } else {
            int status = read_fs_block(v, is_node ? nodes + k : v->summary_start + i, w->block);
            if (status != F2_OK) return status;
            if (w->block[SUMMARY_FOOTER(v)] != (uint8_t)is_node) return F2_BAD;
            memcpy(log->summary, w->block, BLOCKS_PER_SEGMENT * SUMMARY_ENTRY_SIZE);
        }
        log->summary[SUMMARY_FOOTER(v)] = (uint8_t)is_node;
    }
    return F2_OK;
}

static int load_volume(F2_WRITER *w)
{
    F2_VOLUME *v = w->v;
    int status = check_sections(w);
    for (uint32_t i = 0; status == F2_OK && i <= v->payload; ++i)
        status = read_fs_block(v, v->checkpoint_block + i, w->pack + i * v->block_size);
    uint64_t used[2] = {0};
    for (uint32_t i = 0; status == F2_OK && i < main_segments(v); ++i) {
        const uint8_t *record;
        status = sit_record(v, i, &record);
        if (status != F2_OK) break;
        memcpy(segment_record(w, i), record, SIT_RECORD_SIZE);
        used[le16(record) >> SIT_TYPE_SHIFT >= DATA_SUMMARIES] += le16(record) & SIT_COUNT_MASK;
    }
    if (status != F2_OK) return status;
    for (uint32_t i = 0; i < v->sit_journal_count; ++i)
        w->state[v->sit_journal[i].segment] = SEGMENT_DIRTY;
    w->blocks = le64(w->pack + 16);
    w->nodes = le32(w->pack + CP_NODES);
    w->next_nid = le32(w->pack + CP_NEXT_NID);
    w->reserved = le32(w->pack + CP_RESERVED_SEGMENTS);
    /* Reserved blocks have no address yet, so data may be below the total. */
    if (used[1] != w->nodes || used[0] + used[1] > w->blocks) return F2_BAD;
    status = load_logs(w);
    if (status != F2_OK) return status;
    w->cursor = w->log[WARM_DATA].segment;
    find_free_segments(w);
    return F2_OK;
}

void f2_writer_close(F2_WRITER *w)
{
    if (!w) return;
    F2_WRITE_OPS ops = w->ops;
    drop_dirty(w);
    if (w->dirty) ops.release(ops.context, w->dirty);
    if (w->pack) ops.release(ops.context, w->pack);
    ops.release(ops.context, w);
}

int f2_writer_open(F2_VOLUME *v, const F2_WRITE_OPS *ops, F2_WRITER **writer)
{
    *writer = NULL;
    if ((v->features & FEATURE_RO) || f2_volume_dirty(v)) return F2_UNSUPPORTED;
    F2_WRITER *w = ops->allocate(ops->context, (uint32_t)sizeof(*w));
    if (!w) return F2_NO_MEMORY;
    memset(w, 0, sizeof(*w));
    w->v = v;
    w->ops = *ops;
    uint32_t segments = main_segments(v);
    uint64_t pack = (uint64_t)(1 + v->payload) * v->block_size;
    uint64_t bytes = pack + (uint64_t)(LOGS + 2) * v->block_size + (uint64_t)segments * (SIT_RECORD_SIZE + 1);
    int status = F2_NO_MEMORY;
    if (bytes <= UINT32_MAX) w->pack = ops->allocate(ops->context, (uint32_t)bytes);
    if (w->pack) {
        memset(w->pack, 0, (size_t)bytes);
        w->block = w->pack + pack;
        w->spare = w->block + v->block_size;
        for (unsigned i = 0; i < LOGS; ++i) w->log[i].summary = w->spare + (i + 1) * v->block_size;
        w->sit = w->spare + (LOGS + 1) * v->block_size;
        w->state = w->sit + (size_t)segments * SIT_RECORD_SIZE;
        status = load_volume(w);
    }
    if (status == F2_OK) *writer = w;
    else f2_writer_close(w);
    return status;
}
