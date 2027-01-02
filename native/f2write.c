/* SPDX-License-Identifier: GPL-3.0-only */
/* Built in place of f2core.c, because the writer shares the private helpers
 * of the parser. */
#include "f2core.c"
#include "f2write.h"

#define HOT_DATA 0u
#define WARM_DATA 1u
#define HOT_NODE_LOG DATA_SUMMARIES
#define LOGS (DATA_SUMMARIES + NODE_SUMMARIES)
#define WARM_NODE_LOG (DATA_SUMMARIES + 1u)
#define COLD_NODE_LOG (DATA_SUMMARIES + 2u)
#define FOOTER_COLD 1u
#define FOOTER_MARKS (LOG_FSYNC | LOG_DENTRY)
/* With 4 KiB blocks, 1 GiB in one piece is enough for the next large files. */
#define MOST_WHOLE_SEGMENTS 512u
#define SPENT_BYTES (4u * 1024 * 1024)
#define COLLECTED_BYTES (1024u * 1024) /* What the caller of a write may keep for larger requests. */
#define SEGMENT_BUSY 1u /* In use by the last checkpoint or taken since. */
#define SEGMENT_DIRTY 2u /* The record differs from the SIT block. */
#define SEGMENT_SLACK 4u /* Has free blocks between those in use. */
#define SEGMENT_FIXED 8u /* Holds something that cannot move. */
#define SEGMENT_STALE 16u /* Free, but the disk still keeps what was there. */
#define INODE_PINNED 0x40u
#define INODE_ADVICE_LOST_PARENT 0x02u /* The name in the inode may not exist. */
#define INODE_INLINE_DATA 0x02u
#define INODE_INLINE_NAMES 0x04u
#define INODE_DATA_EXIST 0x08u
#define INODE_ALIAS 0x80000000u /* The file stands for a whole device. */
#define INODE_FIXED (0x10u | 0x20u | INODE_ALIAS) /* Immutable, append only. */
#define INODE_INDEX 0x1000u /* Linux sets it for every directory. */
#define INODE_PROJECT 0x20000000u /* Project numbers go to all in the directory. */
#define INODE_DIRECTORY_ONLY (0x10000u | INODE_PROJECT | INODE_CASEFOLD)
#define INODE_INHERITED (0x08u | 0x40u | 0x80u | INODE_DIRECTORY_ONLY) /* With sync, no dump, no atime. */
#define DEFAULT_XATTR_WORDS 50u
#define INODE_RELEASED 0x80u /* Linux does not change this compressed file either. */
#define INODE_SAVED 384u /* What compression saves. These blocks stay counted. */
#define INODE_EXTENT 348u /* The largest mapping, a hint that Linux reads through. */
#define CP_RESERVED_SEGMENTS 24u
#define CP_FREE_SEGMENTS 32u
#define CP_NODES 144u
#define CP_INODES 148u
#define CP_NEXT_NID 152u
#define CP_ELAPSED 168u

typedef struct {
    uint32_t segment, next;
    uint32_t room; /* Blocks that it can still take in this segment. */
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
    uint32_t owner[QUOTA_KINDS]; /* Of an inode in the last checkpoint, and what it counted for. */
    uint64_t blocks;
    uint64_t size; /* Of the file in the last checkpoint. */
} F2_DIRTY;

/* What one user, group or project has used since the last checkpoint. */
typedef struct {
    uint32_t kind, id;
    uint64_t at; /* Of the entry in the quota file. */
    int64_t blocks, inodes;
    int expected; /* The commit has room for a change. */
} F2_ACCOUNT;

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
    uint8_t **old; /* SIT blocks of the last checkpoint, where records changed. */
    uint8_t *state; /* SEGMENT_* of each segment. */
    uint8_t *quotas; /* A page of a quota file. */
    F2_ACCOUNT *account;
    uint32_t account_count, account_capacity;
    F2_DIRTY *dirty;
    uint32_t *bucket; /* Finds a node in dirty by its number. */
    uint32_t dirty_count, dirty_capacity;
    uint32_t available, reserved, keep; /* The current request leaves keep segments free. */
    uint32_t cursor, next_nid;
    uint32_t stale; /* The first segment that may be stale. */
    /* Segments with slack, for data and for nodes: all their free blocks,
     * the least that is worth a move, and the last segment looked at. */
    uint64_t slack[2];
    uint32_t level[2], slack_cursor[2];
    uint32_t pending[LOGS]; /* Blocks that the commit takes from each log. */
    uint32_t added, moved; /* Blocks of files since the last commit: new ones, and those of them that moved again. */
    F2_PENDING view; /* Lets the parser read what is not committed yet. */
    uint64_t blocks; /* Allocated and reserved, as counted by the checkpoint. */
    uint64_t promised; /* Kept for files that change in memory. */
    /* While blocks of a compressed file go: pages in a cluster, whether the
     * markers count, where the current cluster ends, and how much less it saves. */
    struct { uint32_t pages, end; int counted; int64_t saved; } cut;
    uint32_t nodes, inodes;
    uint32_t taken; /* Node numbers that are not free before the next commit. */
    int serious; /* More than the times of files that changed in place. */
    int quota_lost; /* The quota files are wrong, and the next checkpoint says so. */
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

/* The parser may still hold what the block had before. */
static void forget_block(F2_VOLUME *v, uint32_t address)
{
    for (uint32_t slot = 0; slot < F2_CACHE_KEYS; ++slot)
        if (v->scratch_address[slot] == address) v->scratch_valid &= ~(1u << slot);
}

static int write_fs_block(F2_WRITER *w, uint32_t address, const uint8_t *data)
{
    uint32_t units = w->v->block_size / F2_BLOCK;
    forget_block(w->v, address);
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

/* As the last checkpoint has it. */
static const uint8_t *old_record(const F2_WRITER *w, uint32_t segment)
{
    const uint8_t *block = w->old[segment / SIT_PER_BLOCK(w->v)];
    return block ? block + (size_t)(segment % SIT_PER_BLOCK(w->v)) * SIT_RECORD_SIZE : segment_record(w, segment);
}

/* Every change to a record starts here. */
static int change_record(F2_WRITER *w, uint32_t segment, uint8_t **record)
{
    uint32_t index = segment / SIT_PER_BLOCK(w->v), first = index * SIT_PER_BLOCK(w->v);
    if (!w->old[index]) {
        uint32_t count = main_segments(w->v) - first;
        if (count > SIT_PER_BLOCK(w->v)) count = SIT_PER_BLOCK(w->v);
        w->old[index] = w->ops.allocate(w->ops.context, count * SIT_RECORD_SIZE);
        if (!w->old[index]) return F2_NO_MEMORY;
        memcpy(w->old[index], segment_record(w, first), count * SIT_RECORD_SIZE);
    }
    w->state[segment] |= SEGMENT_DIRTY;
    *record = segment_record(w, segment);
    return F2_OK;
}

static void forget_old_records(F2_WRITER *w)
{
    for (uint32_t i = 0; w->old && i * SIT_PER_BLOCK(w->v) < main_segments(w->v); ++i) {
        if (w->old[i]) w->ops.release(w->ops.context, w->old[i]);
        w->old[i] = NULL;
    }
}

static const F2_LOG *log_of_segment(const F2_WRITER *w, uint32_t segment)
{
    for (unsigned i = 0; i < LOGS; ++i)
        if (w->log[i].segment == segment) return &w->log[i];
    return NULL;
}

/* From here on, a block that neither this map nor the last checkpoint uses. */
static uint32_t next_free(const F2_WRITER *w, uint32_t segment, uint32_t bit)
{
    const uint8_t *now = segment_record(w, segment) + 2, *old = old_record(w, segment) + 2;
    while (bit < BLOCKS_PER_SEGMENT && (msb_bit(now, bit) || msb_bit(old, bit))) ++bit;
    return bit;
}

/* After a commit. A segment that loses its last block stays busy until the
 * next one, because the last checkpoint still refers to its contents. */
static void find_free_segments(F2_WRITER *w)
{
    forget_old_records(w);
    for (unsigned i = 0; i < LOGS; ++i) {
        F2_LOG *log = &w->log[i];
        log->room = 0;
        for (uint32_t bit = log->next; bit < BLOCKS_PER_SEGMENT; bit = next_free(w, log->segment, bit + 1)) ++log->room;
    }
    w->taken = w->nodes;
    w->available = w->stale = w->added = w->moved = 0;
    memset(w->slack, 0, sizeof(w->slack));
    memset(w->level, 0, sizeof(w->level));
    for (uint32_t i = 0; i < main_segments(w->v); ++i) {
        uint32_t blocks = segment_blocks(w, i), left = BLOCKS_PER_SEGMENT - blocks;
        int is_node = le16(segment_record(w, i)) >> SIT_TYPE_SHIFT >= DATA_SUMMARIES;
        int written = w->state[i] & (SEGMENT_BUSY | SEGMENT_STALE);
        w->state[i] &= SEGMENT_DIRTY | SEGMENT_FIXED;
        if (log_of_segment(w, i)) {
            w->state[i] |= SEGMENT_BUSY;
        } else if (!blocks) {
            ++w->available;
            if (written) w->state[i] |= SEGMENT_STALE;
        } else {
            w->state[i] |= left ? SEGMENT_BUSY | SEGMENT_SLACK : SEGMENT_BUSY;
            w->slack[is_node] += left;
            if (w->level[is_node] < (left + 1) / 2) w->level[is_node] = (left + 1) / 2;
        }
    }
}

/* No checkpoint refers to a block that was written after the last one, so
 * its contents may still change in place. */
static int is_fresh(const F2_WRITER *w, uint32_t address)
{
    uint32_t segment = (address - w->v->main_blk) / BLOCKS_PER_SEGMENT;
    return !msb_bit(old_record(w, segment) + 2, (address - w->v->main_blk) % BLOCKS_PER_SEGMENT);
}

/* The slack that the logs for data or for nodes need for these blocks. A
 * log may not end on a full segment, because a checkpoint names its next
 * free block. Each log but the last may leave most of a segment unused. */
static uint64_t slack_needed(const F2_WRITER *w, const uint16_t step[LOGS], unsigned kind, uint32_t *segments)
{
    uint64_t blocks = 0;
    *segments = 0;
    for (unsigned i = kind * DATA_SUMMARIES; i < (kind ? LOGS : DATA_SUMMARIES); ++i) {
        uint32_t count = w->pending[i] + step[i];
        if (count < w->log[i].room) continue;
        count -= w->log[i].room;
        blocks += (blocks ? BLOCKS_PER_SEGMENT : 1u) + count;
        *segments += 1 + count / BLOCKS_PER_SEGMENT;
    }
    return blocks;
}

/* How many free segments the logs need for these blocks. With reuse, a
 * kind of log counts only if it does not fit into the slack. */
static uint32_t new_segments(const F2_WRITER *w, const uint16_t step[LOGS], int reuse)
{
    uint32_t total = 0, segments;
    for (unsigned kind = 0; kind < 2; ++kind)
        if (slack_needed(w, step, kind, &segments) > w->slack[kind] || !reuse) total += segments;
    return total;
}

/* What one write to a file can change at most: a block of data, the inode
 * and three nodes below it, two of which only point to others. */
static const uint16_t data_step[LOGS] = { [WARM_DATA] = 1, [WARM_NODE_LOG] = 2, [COLD_NODE_LOG] = 2 };

static const uint16_t no_step[LOGS] = {0};

/* One page of a quota file, the inode and a node below it. The inode is only
 * hot as long as Linux has not used the file. */
static const uint16_t quota_step[LOGS] = { [WARM_DATA] = 1, [HOT_NODE_LOG] = 1, [WARM_NODE_LOG] = 2 };

static int has_quotas(const F2_WRITER *w)
{
    return (w->v->features & FEATURE_QUOTA) && !w->quota_lost;
}

/* Checked before each step, which then does not run out of segments. The
 * commit needs room for all changed nodes. Linux also expects its reserve
 * to be free, to clean the volume later. */
static int check_room(const F2_WRITER *w, const uint16_t step[LOGS], uint32_t keep)
{
    uint16_t all[LOGS];
    /* A request changes up to four inodes, each with its own owners. */
    for (unsigned i = 0; i < LOGS; ++i) all[i] = step[i] + (has_quotas(w) ? 4 * QUOTA_KINDS * quota_step[i] : 0);
    uint32_t needed = new_segments(w, all, 1);
    return !needed || w->available >= (uint64_t)keep + needed ? F2_OK : F2_FULL;
}

/* With more free ones than this, nobody has to save space or to clean. */
static uint64_t enough_segments(const F2_WRITER *w)
{
    uint32_t whole = main_segments(w->v) / 8;
    return (uint64_t)w->reserved + LOGS + (whole < MOST_WHOLE_SEGMENTS ? whole : MOST_WHOLE_SEGMENTS);
}

/* A fresh block can change in place, but then the disk gets a small request
 * for it between the blocks that go to the log in order. At the end of the log
 * it is one of them. Its old place is lost until the next commit, so this must
 * not happen more often than blocks are added, and only if there is plenty of
 * room. What is close to the end of the log may not be on the disk yet. */
static int should_move(const F2_WRITER *w, uint32_t address)
{
    const F2_LOG *log = &w->log[WARM_DATA];
    uint32_t end = w->v->main_blk + log->segment * BLOCKS_PER_SEGMENT + log->next;
    if (w->moved >= w->added || (address < end && end - address <= COLLECTED_BYTES / w->v->block_size)) return 0;
    return w->available > enough_segments(w) + new_segments(w, no_step, 0) + w->promised / BLOCKS_PER_SEGMENT;
}

/* By the place of a node in its file. */
static int points_to_nodes(const F2_VOLUME *v, uint32_t offset)
{
    uint32_t n = POINTERS(v), last = 5 + 2 * n;
    return offset != XATTR_NODE_OFFSET && (offset == 3 || offset == 4 + n || offset == last ||
        (offset > last && (offset - last - 1) % (n + 1) == 0));
}

/* Whether the user's share has room for new blocks. */
static int has_space(const F2_WRITER *w, uint32_t blocks)
{
    uint64_t share = le64(w->pack + 8);
    if (w->blocks > share || blocks > share - w->blocks) return 0;
    return !w->promised || f2_free_blocks(w) >= blocks;
}

/* Linux keeps the nodes of directories apart from those of files, and
 * both from the ones that point to other nodes. */
static uint8_t node_log(const F2_VOLUME *v, const uint8_t *page)
{
    uint32_t flags = le32(page + NODE_FOOTER(v) + 8);
    if (points_to_nodes(v, flags >> 3)) return COLD_NODE_LOG;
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

/* A segment with many free blocks, or at least one that has any. */
static int find_slack(F2_WRITER *w, int is_node, uint32_t *segment)
{
    uint32_t segments = main_segments(w->v), *cursor = &w->slack_cursor[is_node];
    if (!w->slack[is_node]) return 0;
    for (; w->level[is_node]; w->level[is_node] /= 2) {
        for (uint32_t i = 0; i < segments; ++i) {
            *cursor = (*cursor + 1) % segments;
            if (!(w->state[*cursor] & SEGMENT_SLACK)) continue;
            uint32_t old = le16(old_record(w, *cursor));
            if (old >> SIT_TYPE_SHIFT >= DATA_SUMMARIES != is_node ||
                BLOCKS_PER_SEGMENT - (old & SIT_COUNT_MASK) < w->level[is_node]) continue;
            *segment = *cursor;
            return 1;
        }
    }
    return 0;
}

/* Linux takes the free blocks between others when space runs low, too. The
 * summary keeps its entries for the blocks in use, also in the old
 * checkpoint, and the rest of it may change on the disk at any time. */
static int open_slack(F2_WRITER *w, unsigned index, uint32_t segment)
{
    F2_VOLUME *v = w->v;
    F2_LOG *log = &w->log[index];
    uint32_t per_block = v->block_size / SUMMARY_BYTES(v);
    uint8_t *record;
    int status = read_fs_block(v, v->ssa + segment / per_block, w->spare);
    if (status != F2_OK) return status;
    const uint8_t *stored = w->spare + (size_t)(segment % per_block) * SUMMARY_BYTES(v);
    if (stored[SUMMARY_FOOTER(v)] != (index >= DATA_SUMMARIES)) return F2_BAD;
    status = change_record(w, segment, &record);
    if (status != F2_OK) return status;
    put16(record, segment_blocks(w, segment) | index << SIT_TYPE_SHIFT);
    memcpy(log->summary, stored, BLOCKS_PER_SEGMENT * SUMMARY_ENTRY_SIZE);
    w->state[segment] &= ~SEGMENT_SLACK;
    log->segment = segment;
    log->next = next_free(w, segment, 0);
    log->room = BLOCKS_PER_SEGMENT - (le16(old_record(w, segment)) & SIT_COUNT_MASK);
    log->alloc = ALLOC_SSR;
    w->slack[index >= DATA_SUMMARIES] -= log->room;
    return F2_OK;
}

static int next_segment(F2_WRITER *w, unsigned index)
{
    F2_VOLUME *v = w->v;
    F2_LOG *log = &w->log[index];
    uint32_t segment;
    uint8_t *record;
    int status = store_summary(w, log);
    if (status != F2_OK) return status;
    /* Whole segments are faster and stay in order, but only while there are
     * more of them than all logs may need. */
    if (w->available <= (uint64_t)w->reserved + LOGS + new_segments(w, no_step, 0) &&
        find_slack(w, index >= DATA_SUMMARIES, &segment)) return open_slack(w, index, segment);
    if (!w->available) return F2_FULL;
    do {
        w->cursor = (w->cursor + 1) % main_segments(v);
    } while (w->state[w->cursor] & SEGMENT_BUSY);
    status = change_record(w, w->cursor, &record);
    if (status != F2_OK) return status;
    --w->available;
    w->state[w->cursor] = (uint8_t)((w->state[w->cursor] | SEGMENT_BUSY) & ~(SEGMENT_FIXED | SEGMENT_STALE));
    put16(record, index << SIT_TYPE_SHIFT);
    memcpy(record + 2 + SIT_MAP_BYTES, w->pack + CP_ELAPSED, 8);
    log->segment = w->cursor;
    log->next = 0;
    log->room = BLOCKS_PER_SEGMENT;
    log->alloc = ALLOC_LFS;
    memset(log->summary, 0, v->block_size);
    log->summary[SUMMARY_FOOTER(v)] = index >= DATA_SUMMARIES;
    return F2_OK;
}

/* Blocks freed since the last commit are never taken again. */
static int take_block(F2_WRITER *w, unsigned index, uint32_t nid, uint8_t version,
                      uint32_t slot, uint32_t *address)
{
    F2_LOG *log = &w->log[index];
    uint8_t *record;
    int status = log->room ? F2_OK : next_segment(w, index);
    if (status != F2_OK) return status;
    status = change_record(w, log->segment, &record);
    if (status != F2_OK) return status;
    uint32_t next = log->next;
    put16(record, ((segment_blocks(w, log->segment) + 1) | index << SIT_TYPE_SHIFT));
    record[2 + next / 8] |= (uint8_t)(0x80u >> (next % 8));
    log->next = next_free(w, log->segment, next + 1);
    --log->room;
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
    int status = change_record(w, segment, &record);
    if (status != F2_OK) return status;
    put16(record, le16(record) - 1u);
    record[2 + bit / 8] &= (uint8_t)~(0x80u >> (bit % 8));
    return F2_OK;
}

/* Before a data block is read or dropped, its reverse mapping must name
 * the same address slot. Covers blocks written since the commit as well. */
static int check_owned(const F2_WRITER *w, F2_VOLUME *v, uint32_t address, uint32_t nid,
                       uint8_t version, uint32_t slot)
{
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

static uint32_t project_of(const uint8_t *inode)
{
    return (inode[3] & INODE_FLAG_EXTRA) && le16(inode + INODE_ADDR_START) >= 8 ? le32(inode + 364) : 0;
}

static void read_owners(const uint8_t *inode, uint32_t owner[QUOTA_KINDS])
{
    owner[0] = le32(inode + 4);
    owner[1] = le32(inode + 8);
    owner[2] = project_of(inode);
}

static int is_quota_file(const F2_VOLUME *v, uint32_t ino)
{
    return ino == v->quota_ino[0] || ino == v->quota_ino[1] || ino == v->quota_ino[2];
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
        if (node.nid == node.ino && node.block) {
            read_owners(page, node.owner);
            node.blocks = le64(page + 24) - 1;
            node.size = le64(page + 16);
        }
    }
    w->serious = 1;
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
    w->serious = 0;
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

/* For an inode from look_node. */
static int parse_node(const F2_WRITER *w, const F2_DIRTY *inode, F2_NODE *out)
{
    return parse_inode(w->v, inode->ino, inode->block, inode->page,
                       find_dirty(w, inode->ino) ? INODE_CHANGED : 0, out);
}

static int expect_owners(F2_WRITER *w, const uint32_t owner[QUOTA_KINDS]);

/* The returned pointer expires when another node becomes dirty. Its page
 * stays until the commit or until the node goes. */
static int change_node(F2_WRITER *w, uint32_t nid, uint32_t ino, uint32_t offset, F2_DIRTY **out)
{
    F2_DIRTY node;
    int status = look_node(w, nid, ino, offset, NODE_PAGE, &node);
    if (status == F2_OK && nid == ino && has_quotas(w) && !is_quota_file(w->v, ino)) {
        uint32_t owner[QUOTA_KINDS];
        read_owners(node.page, owner);
        status = expect_owners(w, owner);
        if (status == F2_OK) status = look_node(w, nid, ino, offset, NODE_PAGE, &node);
    }
    if (status != F2_OK) return status;
    w->serious = 1;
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
 * the next one. Without an owner, the node is a new inode. */
static int new_node(F2_WRITER *w, uint32_t ino, uint32_t offset, int cold, F2_DIRTY **out)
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
    node.ino = ino ? ino : node.nid;
    uint8_t *footer = w->spare + NODE_FOOTER(v);
    memset(w->spare, 0, v->block_size);
    put32(footer, node.nid);
    put32(footer + 4, node.ino);
    put32(footer + 8, offset << 3 | (cold ? FOOTER_COLD : 0));
    int status = add_dirty(w, node, w->spare, out);
    if (status != F2_OK) return status;
    ++w->nodes;
    ++w->taken;
    if (ino) return count_block(w, ino, 1);
    ++w->inodes;
    ++w->blocks;
    return F2_OK;
}

/* The number becomes free with the commit. A higher version then tells
 * the next node with this number from the old one. */
static int drop_node(F2_WRITER *w, F2_DIRTY node)
{
    F2_DIRTY *known = find_dirty(w, node.nid);
    int status = known ? F2_OK : add_dirty(w, node, NULL, &known);
    if (status == F2_OK && node.nid != node.ino) status = count_block(w, node.ino, 0);
    if (status != F2_OK) return status;
    if (node.nid == node.ino) {
        /* All other blocks of the file are gone by now. */
        if (!known->page || le64(known->page + 24) != 1 || w->blocks <= 1) return F2_BAD;
        --w->blocks;
        --w->inodes;
    }
    if (known->page) {
        w->ops.release(w->ops.context, known->page);
        known->page = NULL;
        --w->pending[known->log];
    }
    if (known->block) ++known->version;
    --w->nodes;
    return F2_OK;
}

static int drop_data(F2_WRITER *w, uint32_t address, const F2_DIRTY *node, uint32_t slot)
{
    if (address == COMPRESS_ADDR) {
        if (!w->cut.pages || slot % w->cut.pages) return F2_BAD;
        w->cut.end = slot + w->cut.pages;
        w->cut.saved += w->cut.pages;
        return w->cut.counted ? count_block(w, node->ino, 0) : F2_OK;
    }
    if (slot < w->cut.end && address != UINT32_MAX) --w->cut.saved;
    if (address != UINT32_MAX) {
        int status = check_owned(w, w->v, address, node->nid, node->version, slot);
        if (status == F2_OK) status = drop_block(w, address, 0);
        if (status != F2_OK) return status;
    }
    return count_block(w, node->ino, 0);
}

/* Only on the way to the disk. Nobody checks the inodes that are still in
 * memory, and this would take a good part of the time of every small write. */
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
    uint32_t n = POINTERS(v), slots = direct_slots(v, node), root;
    uint64_t wide = (uint64_t)slots * n;
    memset(at, 0, sizeof(*at));
    at->nid[0] = node->ino;
    if (page < node->addresses) {
        at->slot = (uint32_t)page;
        at->position[0] = node->data_start + 4 * at->slot;
        return F2_OK;
    }
    page -= node->addresses;
    if (page < 2u * slots) {
        root = (uint32_t)(page / slots);
        at->depth = 1;
        at->offset[1] = 1 + root;
    } else if ((page -= 2u * slots) < 2u * wide) {
        root = 2 + (uint32_t)(page / wide);
        at->depth = 2;
        at->position[1] = (uint32_t)(page / slots % n);
        at->offset[1] = 3 + (root - 2) * (n + 1);
        at->offset[2] = at->offset[1] + 1 + at->position[1];
    } else if ((page -= 2u * wide) < wide * n) {
        root = 4;
        at->depth = 3;
        at->position[1] = (uint32_t)(page / wide);
        at->position[2] = (uint32_t)(page / slots % n);
        at->offset[1] = 5 + 2 * n;
        at->offset[2] = at->offset[1] + 1 + at->position[1] * (n + 1);
        at->offset[3] = at->offset[2] + 1 + at->position[2];
    } else {
        return F2_BAD;
    }
    at->slot = (uint32_t)(page % slots);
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

/* Replace part of one page. A block that the last checkpoint uses stays as
 * it is on the disk. For names and quotas, the caller has checked the room. */
static int replace_page(F2_WRITER *w, const F2_NODE *node, uint64_t page, uint32_t within,
                        const uint8_t *data, uint32_t bytes)
{
    F2_VOLUME *v = w->v;
    F2_PLACE at;
    F2_DIRTY *leaf;
    int ordinary = node->kind != F2_DIR && !is_quota_file(v, node->ino), fresh;
    int status = ordinary ? check_room(w, data_step, w->keep) : F2_OK;
    if (status != F2_OK) return status;
    status = find_page(w, node, page, &at);
    if (status == F2_OK && is_written(at.address))
        status = check_owned(w, v, at.address, at.nid[at.depth], at.version, at.slot);
    if (status != F2_OK) return status;
    fresh = is_written(at.address) && is_fresh(w, at.address);
    if (fresh && (!ordinary || !should_move(w, at.address))) {
        if (bytes != v->block_size) {
            status = read_page(w, node, page, at.address);
            if (status != F2_OK) return status;
            memcpy(w->block + within, data, bytes);
            data = w->block;
        }
        return write_fs_block(w, at.address, data);
    }
    if (!at.address) {
        if (!has_space(w, at.depth - at.found + 1)) return F2_FULL;
        if (node->kind != F2_DIR && check_room(w, data_step, w->reserved) != F2_OK) return F2_FULL;
    }

    status = change_node(w, at.nid[at.found], node->ino, at.offset[at.found], &leaf);
    for (uint32_t i = at.found; status == F2_OK && i < at.depth; ++i) {
        uint8_t *parent = leaf->page;
        status = new_node(w, node->ino, at.offset[i + 1], node->kind != F2_DIR, &leaf);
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
    status = take_block(w, node->kind == F2_DIR ? HOT_DATA : WARM_DATA, leaf->nid, leaf->version, at.slot, &address);
    if (status == F2_OK) status = write_fs_block(w, address, data);
    if (status == F2_OK && is_written(at.address)) status = drop_block(w, at.address, 0);
    if (status == F2_OK && !at.address) status = count_block(w, node->ino, 1);
    if (status != F2_OK) return status;
    if (ordinary) ++*(fresh ? &w->moved : &w->added);
    put32(leaf->page + at.position[at.depth], address);
    memset(find_dirty(w, node->ino)->page + INODE_EXTENT, 0, 12);
    return F2_OK;
}

/* Give back the pages of a subtree from the given one on. If that is its
 * first one, the node goes as well. Level 0 holds the addresses of data,
 * but not always in all of its slots. */
static int cut_node(F2_WRITER *w, uint32_t ino, uint32_t nid, uint32_t offset, uint32_t level, uint32_t direct,
                    uint64_t first)
{
    static const unsigned slots[] = { NODE_PAGE, CP_FIRST_PAGE, CP_SECOND_PAGE };
    uint32_t n = POINTERS(w->v);
    uint64_t width = level == 0 ? 1 : level == 1 ? direct : (uint64_t)direct * n;
    F2_DIRTY node, *changed;
    int status = look_node(w, nid, ino, offset, slots[level], &node);
    w->cut.end = 0;
    for (uint32_t i = (uint32_t)(first / width); status == F2_OK && i < n; ++i) {
        uint32_t child = le32(node.page + 4 * i);
        uint64_t rest = i == first / width ? first % width : 0;
        if (!child) continue;
        status = level ? cut_node(w, ino, child, offset + 1 + i * (level == 2 ? n + 1 : 1), level - 1, direct, rest) :
            drop_data(w, child, &node, i);
        if (status != F2_OK || !first || rest) continue;
        status = change_node(w, nid, ino, offset, &changed);
        if (status != F2_OK) break;
        node.page = changed->page;
        put32(node.page + 4 * i, 0);
    }
    return status == F2_OK && !first ? drop_node(w, node) : status;
}

/* The engine does not compress. Before it changes a compressed cluster, it
 * stores the contents as plain pages up to node->size. Linux reads files with
 * both kinds. All slots of a cluster are in one node. F2_FULL leaves the
 * cluster as it was. */
static int open_cluster(F2_WRITER *w, const F2_NODE *node, uint64_t page)
{
    F2_VOLUME *v = w->v;
    uint32_t count = node->cluster_pages, size = v->block_size, packed = 0, before = 0, done = 0;
    uint16_t step[LOGS] = { [WARM_NODE_LOG] = 2, [COLD_NODE_LOG] = 2 };
    F2_PLACE at;
    F2_DIRTY *leaf;
    if (!count) return F2_OK;
    page -= page % count;
    int status = find_page(w, node, page, &at);
    if (status != F2_OK || at.address != COMPRESS_ADDR) return status;
    uint64_t bytes = node->size > page * size ? node->size - page * size : 0;
    if (bytes > (uint64_t)count * size) bytes = (uint64_t)count * size;
    uint32_t after = (uint32_t)((bytes + size - 1) / size);
    step[WARM_DATA] = (uint16_t)after;
    status = change_node(w, at.nid[at.depth], node->ino, at.offset[at.depth], &leaf);
    if (status != F2_OK) return status;
    uint8_t *slots = leaf->page + at.position[at.depth];
    for (uint32_t i = 1; i < count; ++i) {
        packed += is_written(le32(slots + 4 * i));
        before += le32(slots + 4 * i) != 0;
    }
    uint8_t *saved = find_dirty(w, node->ino)->page + INODE_SAVED;
    if (le64(saved)) ++before; /* The marker. */
    if (after > before && !has_space(w, after - before)) return F2_FULL;
    status = check_room(w, step, w->reserved);
    if (status != F2_OK) return status;
    if (packed >= count || (le64(saved) && le64(saved) < count - packed)) return F2_UNSUPPORTED;

    uint8_t *plain = w->ops.allocate(w->ops.context, count * size);
    if (!plain) return F2_NO_MEMORY;
    memset(plain, 0, (size_t)count * size);
    status = bytes ? f2_read(v, node, page * size, plain, (uint32_t)bytes, &done) : F2_OK;
    if (status == F2_OK && bytes && done != bytes) status = F2_BAD;
    v->decoded = v->previous = NULL;
    for (uint32_t i = 1; status == F2_OK && i < count; ++i) {
        uint32_t address = le32(slots + 4 * i);
        if (!is_written(address)) continue;
        status = check_owned(w, v, address, leaf->nid, leaf->version, at.slot + i);
        if (status == F2_OK) status = drop_block(w, address, 0);
    }
    for (uint32_t i = 0; status == F2_OK && i < count; ++i) {
        uint32_t address = 0;
        if (i < after) status = take_block(w, WARM_DATA, leaf->nid, leaf->version, at.slot + i, &address);
        if (status == F2_OK && address) status = write_fs_block(w, address, plain + (size_t)i * size);
        put32(slots + 4 * i, address);
    }
    w->ops.release(w->ops.context, plain);
    if (status != F2_OK) return status == F2_FULL ? F2_BAD : status;
    if (le64(saved)) put64(saved, le64(saved) - (count - packed));
    uint8_t *total = find_dirty(w, node->ino)->page + 24;
    if (le64(total) <= before || w->blocks <= before) return F2_BAD;
    put64(total, le64(total) - before + after);
    w->blocks = w->blocks - before + after;
    memset(find_dirty(w, node->ino)->page + INODE_EXTENT, 0, 12);
    return F2_OK;
}

/* Free the nodes of a file from this page on, with all blocks below them. */
static int cut_roots(F2_WRITER *w, const F2_NODE *node, uint8_t *inode, uint64_t first)
{
    uint32_t n = POINTERS(w->v), slots = direct_slots(w->v, node), offset = 1;
    uint64_t start = node->addresses, width = slots;
    int status = F2_OK;
    for (uint32_t root = 0; status == F2_OK && root < 5; ++root) {
        uint8_t *p = inode + INODE_NIDS(w->v) + 4 * root;
        uint32_t level = root / 2;
        if (level && !(root % 2)) width *= n;
        if (le32(p) && first < start + width) {
            uint64_t kept = first > start ? first - start : 0;
            status = cut_node(w, node->ino, le32(p), offset, level, slots, kept);
            if (!kept) put32(p, 0);
        }
        start += width;
        offset += level ? n + 1 : 1;
    }
    return status;
}

/* Everything from node->size on reads as zero afterwards and has no block.
 * F2_FULL leaves the file as it was. */
static int trim(F2_WRITER *w, const F2_NODE *node)
{
    F2_VOLUME *v = w->v;
    uint32_t rest = (uint32_t)(node->size % v->block_size);
    uint64_t first = node->size / v->block_size;
    int status = F2_OK;
    if (node->cluster_pages && node->size % ((uint64_t)node->cluster_pages * v->block_size))
        status = open_cluster(w, node, first);
    if (status == F2_OK && rest) {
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
    memset(&w->cut, 0, sizeof(w->cut));
    w->cut.pages = node->cluster_pages;
    w->cut.counted = node->cluster_pages && le64(page + INODE_SAVED);
    for (uint64_t i = first; status == F2_OK && i < node->addresses; ++i) {
        uint8_t *p = page + node->data_start + 4 * i;
        if (!le32(p)) continue;
        status = drop_data(w, le32(p), &inode, (uint32_t)i);
        put32(p, 0);
    }
    if (status == F2_OK) status = cut_roots(w, node, page, first);
    memset(page + INODE_EXTENT, 0, 12);
    if (status == F2_OK && w->cut.counted) {
        if (w->cut.saved < 0 || (uint64_t)w->cut.saved > le64(page + INODE_SAVED)) return F2_BAD;
        put64(page + INODE_SAVED, le64(page + INODE_SAVED) - (uint64_t)w->cut.saved);
    }
    return status;
}

/* Linux does not open larger files, whatever the inode has room for. */
static uint64_t largest_size(const F2_VOLUME *v, const F2_NODE *node)
{
    uint64_t bytes = external_slots(v, direct_slots(v, node)) * v->block_size;
    return bytes < UINT64_C(1) << 44 ? bytes : UINT64_C(1) << 44;
}

static int is_fixed_file(const F2_NODE *node, const uint8_t *page)
{
    return node->kind != F2_FILE || node->unsupported || node->verity ||
        (node->cluster_pages && (page[3] & INODE_RELEASED)) || (page[3] & INODE_PINNED) || (le32(page + 80) & INODE_FIXED);
}

/* Read the inode in its current state and make it writable. */
static int open_file(F2_WRITER *w, uint32_t ino, F2_NODE *node, uint8_t **page)
{
    F2_DIRTY inode, *changed;
    int status = look_node(w, ino, ino, 0, INODE_PAGE, &inode);
    if (status == F2_OK) status = parse_node(w, &inode, node);
    if (status != F2_OK) return status;
    if (is_fixed_file(node, inode.page)) return F2_UNSUPPORTED;
    status = check_room(w, data_step, w->keep);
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
    if (!has_space(w, 1)) return F2_FULL;
    /* Once the contents are out of the inode, the block has to work out. */
    int status = check_room(w, data_step, w->reserved);
    if (status != F2_OK) return status;
    memcpy(w->spare, p + node->data_start, bytes);
    /* The addresses start one word earlier than inline contents. */
    memset(p + node->data_start - 4, 0, 4 + (size_t)inline_capacity(node));
    p[3] = (uint8_t)(p[3] & ~(INODE_INLINE_DATA | INODE_DATA_EXIST));
    status = parse_inode(v, node->ino, node->block, p, INODE_CHANGED, node);
    return status == F2_OK && bytes ? replace_page(w, node, 0, 0, w->spare, bytes) : status;
}

static void finish_inode(uint8_t *p, uint64_t size, const F2_TIME *now)
{
    put64(p + 16, size);
    put64(p + 40, (uint64_t)now->seconds);
    put64(p + 48, (uint64_t)now->seconds);
    put32(p + 60, now->nanoseconds);
    put32(p + 64, now->nanoseconds);
}

static int write_file(F2_WRITER *w, uint32_t ino, uint64_t offset, const uint8_t *data,
                      uint32_t length, const F2_TIME *now, uint32_t *done)
{
    F2_VOLUME *v = w->v;
    F2_NODE node;
    uint8_t *p;
    int status = open_file(w, ino, &node, &p);
    if (status != F2_OK) return status;
    if (offset > largest_size(v, &node) || length > largest_size(v, &node) - offset) return F2_UNSUPPORTED;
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
        status = open_cluster(w, &node, (offset + *done) / v->block_size);
        if (status == F2_OK) status = replace_page(w, &node, (offset + *done) / v->block_size, within, data + *done, bytes);
        if (status == F2_OK) *done += bytes;
    }
    if (*done) finish_inode(p, offset + *done > node.size ? offset + *done : node.size, now);
    return status;
}

/* Find a page whose block is the same in the last checkpoint. Since a block that
 * was free then is fresh, and one that was not cannot be taken before the next
 * commit, a block that is not fresh has always belonged to this page. */
static int find_saved_page(F2_WRITER *w, const F2_NODE *node, uint64_t page, F2_PLACE *at)
{
    int status = find_page(w, node, page, at);
    if (status != F2_OK) return status;
    if (!is_written(at->address)) return F2_UNSUPPORTED;
    status = check_owned(w, w->v, at->address, at->nid[at->depth], at->version, at->slot);
    return status == F2_OK && is_fresh(w, at->address) ? F2_UNSUPPORTED : status;
}

/* Only contents change here. The times of the file follow with the next commit,
 * which nobody has to wait for. */
static int replace_contents(F2_WRITER *w, uint32_t ino, uint64_t offset, const uint8_t *data,
                            uint32_t length, const F2_TIME *now)
{
    F2_VOLUME *v = w->v;
    F2_NODE node;
    F2_DIRTY inode, *changed = NULL;
    F2_PLACE at;
    int status = look_node(w, ino, ino, 0, INODE_PAGE, &inode), serious = w->serious;
    if (status == F2_OK) status = parse_node(w, &inode, &node);
    if (status != F2_OK) return status;
    const F2_DIRTY *known = find_dirty(w, ino);
    /* With another size in the last checkpoint, a crash could hide the new bytes
     * or show zeros in place of old ones. */
    if (is_fixed_file(&node, inode.page) || is_quota_file(v, ino) || node.inline_data || node.cluster_pages ||
        (known && known->size != node.size) || offset > node.size || length > node.size - offset) return F2_UNSUPPORTED;
    if (check_room(w, data_step, w->keep) != F2_OK) return F2_UNSUPPORTED;
    uint64_t last = (offset + length - 1) / v->block_size;
    for (uint64_t page = offset / v->block_size; status == F2_OK && page <= last; ++page)
        status = find_saved_page(w, &node, page, &at);
    if (status == F2_OK) status = change_node(w, ino, ino, 0, &changed);
    w->serious = serious;
    if (status != F2_OK) return status;
    for (uint32_t done = 0, bytes; status == F2_OK && done < length; done += bytes) {
        uint64_t page = (offset + done) / v->block_size;
        uint32_t within = (uint32_t)((offset + done) % v->block_size);
        bytes = v->block_size - within < length - done ? v->block_size - within : length - done;
        uint32_t first = within / F2_BLOCK, end = (within + bytes + F2_BLOCK - 1) / F2_BLOCK;
        const uint8_t *from = data + done;
        status = find_saved_page(w, &node, page, &at);
        if (status == F2_OK && (within % F2_BLOCK || bytes % F2_BLOCK)) {
            status = read_page(w, &node, page, at.address);
            memcpy(w->block + within, from, bytes);
            from = w->block + first * F2_BLOCK;
        }
        if (status != F2_OK) break;
        forget_block(v, at.address);
        if (w->ops.replace(w->ops.context, (uint64_t)at.address * (v->block_size / F2_BLOCK) + first, end - first, from) != F2_OK)
            status = F2_IO;
    }
    if (status == F2_OK) finish_inode(changed->page, node.size, now);
    return status;
}

static int resize_file(F2_WRITER *w, uint32_t ino, uint64_t size, const F2_TIME *now)
{
    F2_VOLUME *v = w->v;
    F2_NODE node;
    uint8_t *p;
    int status = open_file(w, ino, &node, &p);
    if (status != F2_OK) return status;
    if (size > largest_size(v, &node)) return F2_UNSUPPORTED;
    if (node.inline_data && size > inline_capacity(&node)) status = leave_inode(w, &node, p);
    if (size < node.size) node.size = size;
    if (status == F2_OK && node.inline_data) {
        memset(p + node.data_start + node.size, 0, (size_t)(inline_capacity(&node) - node.size));
        if (!size) p[3] = (uint8_t)(p[3] & ~INODE_DATA_EXIST);
    } else if (status == F2_OK) {
        status = trim(w, &node);
    }
    if (status == F2_OK) finish_inode(p, size, now);
    return status;
}

/* The three arrays in a block of names, or in the contents of an inode.
 * Bits in front tell which slots are in use. */
typedef struct {
    uint32_t slots, records, names;
} F2_LAYOUT;

static F2_LAYOUT name_layout(uint32_t bytes)
{
    F2_LAYOUT at = { DIR_SLOT_COUNT(bytes), 0, 0 };
    at.names = bytes - NAME_SLOT * at.slots;
    at.records = at.names - DIRENT_SIZE * at.slots;
    return at;
}

static uint32_t name_slots(uint32_t length)
{
    return (length + NAME_SLOT - 1) / NAME_SLOT;
}

/* A name and, in a casefolded directory, what other spellings fold to. */
typedef struct {
    const uint8_t *name;
    uint32_t length, hash, folded;
    uint8_t key[F2_KEY_BYTES];
} F2_NAME;

static int set_name(const F2_VOLUME *v, const F2_NODE *dir, const uint8_t *name, uint32_t length, F2_NAME *out)
{
    if (!length || length > 255 || (name[0] == '.' && (length == 1 || (length == 2 && name[1] == '.'))))
        return F2_UNSUPPORTED;
    for (uint32_t i = 0; i < length; ++i)
        if (!name[i] || name[i] == '/') return F2_UNSUPPORTED;
    out->name = name;
    out->length = length;
    out->folded = 0;
    if (dir->casefold) {
        int folded = f2_fold_utf8(name, length, out->key);
        if (folded < 0 && (v->encoding_flags & F2_ENCODING_STRICT)) return F2_UNSUPPORTED;
        if (folded > 0) out->folded = (uint32_t)folded;
    }
    out->hash = out->folded ? directory_hash(out->key, out->folded) : directory_hash(name, length);
    return F2_OK;
}

/* A slot in one page of a directory. Contents in the inode are page 0. */
#define NO_SLOT UINT32_MAX
typedef struct {
    uint64_t page;
    uint32_t slot, level, ino;
} F2_SPOT;

/* Find a name in one page, and the first gap that is wide enough for it.
 * exact asks for this spelling only. */
static int scan_names(const uint8_t *p, uint32_t bytes, const F2_NAME *name, int exact,
                      F2_SPOT *found, uint32_t *gap)
{
    F2_LAYOUT at = name_layout(bytes);
    uint32_t free = 0;
    *gap = NO_SLOT;
    for (uint32_t i = 0, length; i < at.slots; i += name_slots(length)) {
        length = 1;
        if (!entry_bit(p, i)) {
            if (++free == name_slots(name->length) && *gap == NO_SLOT) *gap = i + 1 - free;
            continue;
        }
        free = 0;
        const uint8_t *record = p + at.records + i * DIRENT_SIZE;
        const uint8_t *text = p + at.names + i * NAME_SLOT;
        length = le16(record + 8);
        if (!length || length > 255 || name_slots(length) > at.slots - i) return F2_BAD;
        int same = length == name->length && !memcmp(text, name->name, length);
        if (!same && !exact && name->folded) {
            uint8_t key[F2_KEY_BYTES];
            int folded = f2_fold_utf8(text, length, key);
            same = folded > 0 && (uint32_t)folded == name->folded && !memcmp(key, name->key, name->folded);
        }
        if (same) {
            found->slot = i;
            found->ino = le32(record + 4);
            return F2_OK;
        }
    }
    return F2_END;
}

/* Read a page of names in its current state. A missing one has no names. */
static int read_names(F2_WRITER *w, const F2_NODE *dir, uint64_t page)
{
    F2_PLACE at;
    memset(w->block, 0, w->v->block_size);
    if (page * w->v->block_size >= dir->size) return F2_OK;
    int status = find_page(w, dir, page, &at);
    if (status != F2_OK || !is_written(at.address)) return status;
    status = check_owned(w, w->v, at.address, at.nid[at.depth], at.version, at.slot);
    return status == F2_OK ? read_fs_block(w->v, at.address, w->block) : status;
}

static uint64_t name_pages(const F2_VOLUME *v, const F2_NODE *dir)
{
    return dir->inline_data ? 1 : (dir->size + v->block_size - 1) / v->block_size;
}

/* Each level has more buckets than the one before, and the hash picks one
 * of each. room is where Linux would put the name, if it is new. */
static int find_name(F2_WRITER *w, const F2_NODE *dir, const uint8_t *inode, const F2_NAME *name, int exact,
                     F2_SPOT *found, F2_SPOT *room)
{
    F2_VOLUME *v = w->v;
    uint32_t depth = le32(inode + 72), gap = NO_SLOT;
    uint64_t first = 0, pages = name_pages(v, dir);
    memset(found, 0, sizeof(*found));
    memset(room, 0, sizeof(*room));
    room->slot = NO_SLOT;
    if (dir->inline_data)
        return scan_names(inode + dir->data_start, dir->addresses * 4, name, exact, found, &room->slot);
    if (!depth || depth > 63) return F2_BAD;
    /* A name that finds no room below gets another level. */
    for (uint32_t level = 0; level < depth || (level == depth && level < 63 && room->slot == NO_SLOT); ++level) {
        uint32_t shift = level + inode[347], width = level < 31 ? 2 : 4;
        uint32_t buckets = 1u << (shift < 31 ? shift : 30u);
        uint64_t page = first + (uint64_t)(name->hash % buckets) * width;
        for (uint64_t end = page + width; page < end; ++page) {
            int status = read_names(w, dir, page);
            if (status == F2_OK) status = scan_names(w->block, v->block_size, name, exact, found, &gap);
            found->page = page;
            if (status != F2_END) return status;
            if (gap == NO_SLOT || room->slot != NO_SLOT || (page + 1) * v->block_size > DIR_MAX_BYTES) continue;
            room->page = page;
            room->slot = gap;
            room->level = level;
        }
        first += (uint64_t)buckets * width;
        if (first * v->block_size > DIR_MAX_BYTES) break;
    }
    /* Older kernels folded some characters differently. Unless the volume
     * rules them out, Linux looks for their names everywhere. */
    if (!dir->casefold || (v->encoding_flags & F2_ENCODING_NO_COMPAT_FALLBACK)) return F2_END;
    for (uint64_t page = 0; page < pages; ++page) {
        int status = read_names(w, dir, page);
        if (status == F2_OK) status = scan_names(w->block, v->block_size, name, exact, found, &gap);
        found->page = page;
        if (status != F2_END) return status;
    }
    return F2_END;
}

static void put_name(uint8_t *p, uint32_t bytes, uint32_t slot, const F2_NAME *name, uint32_t ino, uint8_t type)
{
    F2_LAYOUT at = name_layout(bytes);
    uint8_t *record = p + at.records + slot * DIRENT_SIZE;
    put32(record, name->hash);
    put32(record + 4, ino);
    put16(record + 8, name->length);
    record[10] = type;
    memcpy(p + at.names + slot * NAME_SLOT, name->name, name->length);
    for (uint32_t i = slot; i < slot + name_slots(name->length); ++i) {
        p[i / 8] |= (uint8_t)(1u << (i % 8));
        if (i > slot) put16(p + at.records + i * DIRENT_SIZE + 8, 0);
    }
}

/* Store the page of names in the transfer buffer, or just the inode. */
static int store_names(F2_WRITER *w, const F2_NODE *dir, uint64_t page)
{
    return dir->inline_data ? F2_OK : replace_page(w, dir, page, 0, w->block, w->v->block_size);
}

/* The names of a directory that no longer fit into its inode keep their
 * slots in a block of their own. */
static int expand_directory(F2_WRITER *w, F2_NODE *dir, uint8_t *inode)
{
    F2_VOLUME *v = w->v;
    /* With more buckets on the first level they would have to move. */
    if (inode[347]) return F2_UNSUPPORTED;
    const uint8_t *from = inode + dir->data_start;
    F2_LAYOUT old = name_layout(dir->addresses * 4), all = name_layout(v->block_size);
    memset(w->block, 0, v->block_size);
    for (uint32_t i = 0; i < old.slots; ++i)
        if (entry_bit(from, i)) w->block[i / 8] |= (uint8_t)(1u << (i % 8));
    memcpy(w->block + all.records, from + old.records, old.slots * DIRENT_SIZE);
    memcpy(w->block + all.names, from + old.names, old.slots * NAME_SLOT);

    uint32_t start = dir->data_start - 4;
    memset(inode + start, 0, INODE_NIDS(v) - 4 * dir->xattr_words - start);
    inode[3] = (uint8_t)(inode[3] & ~INODE_INLINE_NAMES);
    put64(inode + 16, v->block_size);
    put32(inode + 72, 1);
    int status = parse_inode(v, dir->ino, dir->block, inode, INODE_CHANGED, dir);
    return status == F2_OK ? store_names(w, dir, 0) : status;
}

/* room comes from find_name, for a name that is not there yet. */
static int add_name(F2_WRITER *w, F2_NODE *dir, uint8_t *inode, const F2_NAME *name, F2_SPOT room,
                    uint32_t ino, uint8_t type)
{
    F2_VOLUME *v = w->v;
    int status;
    if (dir->inline_data && room.slot == NO_SLOT) {
        F2_SPOT found;
        status = expand_directory(w, dir, inode);
        if (status == F2_OK) status = find_name(w, dir, inode, name, 1, &found, &room);
        if (status != F2_END) return status == F2_OK ? F2_BAD : status;
    }
    if (room.slot == NO_SLOT) return F2_UNSUPPORTED;
    if (dir->inline_data) {
        put_name(inode + dir->data_start, dir->addresses * 4, room.slot, name, ino, type);
    } else {
        status = read_names(w, dir, room.page);
        if (status != F2_OK) return status;
        put_name(w->block, v->block_size, room.slot, name, ino, type);
        if (dir->size < (room.page + 1) * v->block_size) dir->size = (room.page + 1) * v->block_size;
        put64(inode + 16, dir->size);
        if (le32(inode + 72) <= room.level) put32(inode + 72, room.level + 1);
    }
    return store_names(w, dir, room.page);
}

/* Give back a page in the middle. Its node stays, even if it is empty. */
static int drop_page(F2_WRITER *w, const F2_NODE *node, uint64_t page)
{
    F2_PLACE at;
    F2_DIRTY *leaf;
    int status = find_page(w, node, page, &at);
    if (status != F2_OK || !at.address) return status;
    status = change_node(w, at.nid[at.depth], node->ino, at.offset[at.depth], &leaf);
    if (status == F2_OK) status = drop_data(w, at.address, leaf, at.slot);
    if (status != F2_OK) return status;
    put32(leaf->page + at.position[at.depth], 0);
    memset(find_dirty(w, node->ino)->page + INODE_EXTENT, 0, 12);
    return F2_OK;
}

static int remove_name(F2_WRITER *w, const F2_NODE *dir, uint8_t *inode, const F2_SPOT *spot)
{
    uint8_t *p = dir->inline_data ? inode + dir->data_start : w->block;
    F2_LAYOUT at = name_layout(dir->inline_data ? dir->addresses * 4 : w->v->block_size);
    int status = dir->inline_data ? F2_OK : read_names(w, dir, spot->page);
    if (status != F2_OK) return status;
    uint32_t length = le16(p + at.records + spot->slot * DIRENT_SIZE + 8), used = 0;
    for (uint32_t i = spot->slot; i < spot->slot + name_slots(length); ++i)
        p[i / 8] &= (uint8_t)~(1u << (i % 8));
    for (uint32_t i = 0; i < at.slots; ++i) used += (uint32_t)entry_bit(p, i);
    if (used || dir->inline_data) return store_names(w, dir, spot->page);
    return drop_page(w, dir, spot->page);
}

/* Which directory and name an inode belongs to, for Linux's own recovery. */
static void set_origin(uint8_t *inode, uint32_t parent, const uint8_t *name, uint32_t length)
{
    put32(inode + 84, parent);
    put32(inode + 88, length);
    memset(inode + 92, 0, 255);
    memcpy(inode + 92, name, length);
}

/* Let an existing name stand for another inode. It keeps its spelling,
 * which the inode takes over if its page is given. */
static int redirect_name(F2_WRITER *w, const F2_NODE *dir, uint8_t *inode, const F2_SPOT *spot,
                         uint32_t ino, uint8_t type, uint8_t *origin)
{
    F2_LAYOUT at = name_layout(dir->inline_data ? dir->addresses * 4 : w->v->block_size);
    uint8_t *p = dir->inline_data ? inode + dir->data_start : w->block;
    int status = dir->inline_data ? F2_OK : read_names(w, dir, spot->page);
    if (status != F2_OK) return status;
    uint8_t *record = p + at.records + spot->slot * DIRENT_SIZE;
    put32(record + 4, ino);
    record[10] = type;
    if (origin) set_origin(origin, dir->ino, p + at.names + spot->slot * NAME_SLOT, le16(record + 8));
    return store_names(w, dir, spot->page);
}

/* F2_END if there is nothing but the directory itself and its parent. */
static int find_any_name(F2_WRITER *w, const F2_NODE *dir, const uint8_t *inode)
{
    uint32_t bytes = dir->inline_data ? dir->addresses * 4 : w->v->block_size;
    F2_LAYOUT at = name_layout(bytes);
    const uint8_t *p = dir->inline_data ? inode + dir->data_start : w->block;
    for (uint64_t page = 0; page < name_pages(w->v, dir); ++page) {
        int status = dir->inline_data ? F2_OK : read_names(w, dir, page);
        if (status != F2_OK) return status;
        for (uint32_t i = 0; i < at.slots; ++i) {
            if (!entry_bit(p, i)) continue;
            const uint8_t *text = p + at.names + i * NAME_SLOT;
            uint32_t length = le16(p + at.records + i * DIRENT_SIZE + 8);
            if (text[0] != '.' || length > 2 || (length == 2 && text[1] != '.')) return F2_OK;
        }
    }
    return F2_END;
}

/* The type that Linux keeps next to a name. */
static uint8_t name_type(uint32_t mode)
{
    static const uint8_t types[16] = { [1] = 5, [2] = 3, [4] = F2_DENTRY_DIRECTORY, [6] = 4,
                                       [8] = F2_DENTRY_REGULAR, [10] = F2_DENTRY_SYMLINK, [12] = 6 };
    return types[mode >> 12 & 15];
}

/* Read an inode in its current state. The page is only for reading. */
static int look_inode(F2_WRITER *w, uint32_t ino, F2_NODE *node, const uint8_t **page)
{
    F2_DIRTY inode;
    int status = look_node(w, ino, ino, 0, INODE_PAGE, &inode);
    if (status == F2_OK) status = parse_node(w, &inode, node);
    *page = inode.page;
    return status;
}

static int change_inode(F2_WRITER *w, uint32_t ino, uint8_t **page)
{
    F2_DIRTY *changed;
    int status = change_node(w, ino, ino, 0, &changed);
    if (status == F2_OK) *page = changed->page;
    return status;
}

static int look_directory(F2_WRITER *w, uint32_t ino, F2_NODE *dir, const uint8_t **page)
{
    int status = look_inode(w, ino, dir, page);
    if (status != F2_OK) return status;
    return dir->kind != F2_DIR || dir->unsupported || dir->size > DIR_MAX_BYTES ||
        (le32(*page + 80) & INODE_FIXED) ? F2_UNSUPPORTED : F2_OK;
}

/* Everything that a change of names can need, so that it does not stop
 * half way. A new name can take a block, nodes and node numbers. */
static int check_name_room(const F2_WRITER *w, int adds)
{
    static const uint16_t step[LOGS] = {
        [HOT_DATA] = 4, [HOT_NODE_LOG] = 6, [WARM_NODE_LOG] = 2, [COLD_NODE_LOG] = 4
    };
    const F2_VOLUME *v = w->v;
    if (adds && (!has_space(w, 8) || w->taken + 8 > v->nat_bytes * 8 * NAT_PER_BLOCK(v)))
        return F2_FULL;
    return check_room(w, step, w->keep);
}

static void touch(uint8_t *inode, uint32_t field, const F2_TIME *now)
{
    put64(inode + 32 + 8 * field, (uint64_t)now->seconds);
    put32(inode + 56 + 4 * field, now->nanoseconds);
}

static void add_links(uint8_t *inode, uint32_t more)
{
    put32(inode + 12, le32(inode + 12) + more);
}

/* Attributes start in the inode and go on in a node of their own when that
 * has no room. The last ones are followed by zeros. */
static int replace_xattrs(F2_WRITER *w, uint32_t ino, const uint8_t *entries, uint32_t bytes, const F2_TIME *now)
{
    F2_VOLUME *v = w->v;
    F2_NODE node;
    F2_DIRTY *outside, old;
    const uint8_t *look;
    uint8_t *p = NULL;
    uint32_t used, needed = bytes ? XATTR_HEADER_SIZE + bytes + 4 : 0;
    int status = look_inode(w, ino, &node, &look);
    if (status != F2_OK) return status;
    if ((node.kind != F2_FILE && node.kind != F2_DIR) || node.unsupported || (le32(look + 80) & INODE_FIXED) ||
        check_xattrs(entries, bytes, &used) != F2_OK || used != bytes) return F2_UNSUPPORTED;
    uint32_t inside = 4 * node.xattr_words;
    if (needed > inside + NODE_FOOTER(v)) return F2_UNSUPPORTED;
    int grows = needed > inside && !node.xattr_nid;
    status = check_name_room(w, grows);
    if (status != F2_OK) return status;

    uint8_t *area = w->ops.allocate(w->ops.context, inside + v->block_size);
    if (!area) return F2_NO_MEMORY;
    memset(area, 0, (size_t)inside + v->block_size);
    if (bytes) {
        put32(area, XATTR_MAGIC);
        put32(area + 4, 1);
        memcpy(area + XATTR_HEADER_SIZE, entries, bytes);
    }
    status = change_inode(w, ino, &p);
    if (status == F2_OK && inside) memcpy(p + INODE_NIDS(v) - inside, area, inside);
    if (status == F2_OK && needed > inside) {
        status = grows ? new_node(w, ino, XATTR_NODE_OFFSET, node.kind != F2_DIR, &outside) :
            change_node(w, node.xattr_nid, ino, XATTR_NODE_OFFSET, &outside);
        if (status == F2_OK) memcpy(outside->page, area + inside, NODE_FOOTER(v));
        if (status == F2_OK) put32(p + 76, outside->nid);
        else if (status == F2_FULL) status = F2_BAD;
    } else if (status == F2_OK && node.xattr_nid) {
        status = look_node(w, node.xattr_nid, ino, XATTR_NODE_OFFSET, NODE_PAGE, &old);
        if (status == F2_OK) status = drop_node(w, old);
        put32(p + 76, 0);
    }
    w->ops.release(w->ops.context, area);
    if (status != F2_OK) return status;
    touch(p, 1, now);
    return F2_OK;
}

#include "f2acl.inc"

static int make_inode(F2_WRITER *w, const F2_NODE *parent, const uint8_t *from, const F2_NAME *name,
                      const F2_OWNER *owner, const F2_TIME *now, uint32_t *ino)
{
    F2_VOLUME *v = w->v;
    F2_DIRTY *node;
    int directory = (owner->mode & 0xf000u) == 0x4000u;
    int status = new_node(w, 0, 0, !directory, &node);
    if (status != F2_OK) return status;
    uint8_t *p = node->page;
    uint32_t flags = le32(from + 80) & (directory ? INODE_INHERITED : INODE_INHERITED & ~INODE_DIRECTORY_ONLY);
    uint32_t mode = owner->mode, gid = owner->gid, start = INODE_ADDR_START;
    if (parent->mode & 0x400u) { /* The group of the directory goes to all in it. */
        gid = parent->gid;
        if (directory) mode |= 0x400u;
    }
    put16(p, mode);
    p[3] = INODE_FLAG_INLINE_XATTR | (directory ? INODE_INLINE_NAMES : INODE_INLINE_DATA);
    put32(p + 4, owner->uid);
    put32(p + 8, gid);
    put32(p + 12, directory ? 2 : 1);
    put64(p + 24, 1);
    for (uint32_t i = 0; i < 3; ++i) touch(p, i, now);
    /* Tells files apart that had the same number one after the other. */
    put32(p + 68, crc32(crc32(v->seed, p + 32, 36), w->pack, 8) ^ node->nid);
    if (v->features & FEATURE_EXTRA_ATTR) {
        p[3] |= INODE_FLAG_EXTRA;
        start += INODE_MAX_EXTRA;
        put16(p + INODE_ADDR_START, INODE_MAX_EXTRA);
        if (v->features & FEATURE_FLEX_XATTR) put16(p + INODE_ADDR_START + 2, DEFAULT_XATTR_WORDS);
        if ((le32(from + 80) & INODE_PROJECT) && (from[3] & INODE_FLAG_EXTRA)) memcpy(p + 364, from + 364, 4);
        if (v->features & FEATURE_INODE_CRTIME) {
            put64(p + 372, (uint64_t)now->seconds);
            put32(p + 380, now->nanoseconds);
        }
    }
    if (directory) {
        flags |= INODE_INDEX;
        if (le32(from + 80) & INODE_COMPRESS) { /* A setting for the files in it. */
            flags |= INODE_COMPRESS;
            memcpy(p + 392, from + 392, 4);
        }
        F2_NAME self = { (const uint8_t *)"..", 1, 0, 0, {0} };
        uint32_t bytes = INODE_NIDS(v) - 4 * DEFAULT_XATTR_WORDS - 4 - start;
        put_name(p + start + 4, bytes, 0, &self, node->nid, F2_DENTRY_DIRECTORY);
        self.length = 2;
        put_name(p + start + 4, bytes, 1, &self, parent->ino, F2_DENTRY_DIRECTORY);
        put64(p + 16, bytes);
        put32(p + 72, 1);
    }
    put32(p + 80, flags);
    set_origin(p, parent->ino, name->name, name->length);
    *ino = node->nid;
    uint32_t payer[QUOTA_KINDS];
    read_owners(p, payer);
    return expect_owners(w, payer);
}

/* Take back an inode that has no name yet, and its attributes. */
static int undo_inode(F2_WRITER *w, uint32_t ino)
{
    uint32_t outside = le32(find_dirty(w, ino)->page + 76);
    int status = outside ? drop_node(w, *find_dirty(w, outside)) : F2_OK;
    return status == F2_OK ? drop_node(w, *find_dirty(w, ino)) : status;
}

static int create_inode(F2_WRITER *w, uint32_t parent, const uint8_t *text, uint32_t length,
                        const F2_OWNER *owner, const uint8_t *entries, uint32_t bytes, const F2_TIME *now,
                        uint32_t *ino)
{
    F2_NODE dir = {0};
    F2_NAME name;
    F2_SPOT found, room = {0};
    const uint8_t *look = NULL;
    uint8_t *inode = NULL;
    uint8_t type = name_type(owner->mode);
    if (type != F2_DENTRY_REGULAR && type != F2_DENTRY_DIRECTORY) return F2_UNSUPPORTED;
    int status = look_directory(w, parent, &dir, &look);
    if (status == F2_OK) status = set_name(w->v, &dir, text, length, &name);
    if (status == F2_OK) status = find_name(w, &dir, look, &name, 0, &found, &room);
    if (status != F2_END) return status == F2_OK ? F2_EXISTS : status;
    status = check_name_room(w, 1);
    if (status == F2_OK) status = change_inode(w, parent, &inode);
    if (status == F2_OK) status = make_inode(w, &dir, inode, &name, owner, now, ino);
    if (status != F2_OK) return status;
    if (bytes) status = replace_xattrs(w, *ino, entries, bytes, now);
    if (status == F2_OK) status = add_name(w, &dir, inode, &name, room, *ino, type);
    if (status == F2_FULL || status == F2_UNSUPPORTED) {
        int undone = undo_inode(w, *ino);
        return undone == F2_OK ? status : undone;
    }
    if (status != F2_OK) return status;
    if (type == F2_DENTRY_DIRECTORY) add_links(inode, 1);
    touch(inode, 1, now);
    touch(inode, 2, now);
    return F2_OK;
}

static int create_name(F2_WRITER *w, uint32_t parent, const uint8_t *text, uint32_t length,
                       const F2_OWNER *owner, const uint8_t *entries, uint32_t bytes, const F2_TIME *now,
                       uint32_t *ino)
{
    F2_OWNER actual = *owner;
    uint8_t *all;
    int status = inherit_acl(w, parent, &actual.mode, entries, &bytes, &all);
    if (status == F2_OK) status = create_inode(w, parent, text, length, &actual, all ? all : entries, bytes, now, ino);
    if (all) w->ops.release(w->ops.context, all);
    return status;
}

/* Whether the last name of this inode may go. */
static int check_removal(F2_WRITER *w, const F2_NODE *node, const uint8_t *page)
{
    uint32_t flags = le32(page + 80);
    if (flags & INODE_FIXED) return F2_UNSUPPORTED;
    if (node->kind == F2_DIR) {
        if (node->unsupported || node->size > DIR_MAX_BYTES) return F2_UNSUPPORTED;
        int status = find_any_name(w, node, page);
        return status == F2_END ? F2_OK : status == F2_OK ? F2_NOT_EMPTY : status;
    }
    /* Linux compresses nothing but files. */
    return node->links == 1 && node->kind != F2_FILE && (flags & INODE_COMPRESS) ? F2_UNSUPPORTED : F2_OK;
}

/* One name less. The last one takes the contents and the inode along. */
/* The inode has changed already, and no name leads to it any more. */
static int drop_inode(F2_WRITER *w, F2_NODE *node)
{
    int status = F2_OK;
    node->size = 0;
    if (!node->inline_data && node->kind != F2_SPECIAL) status = trim(w, node);
    if (status == F2_OK && node->xattr_nid) {
        F2_DIRTY xattrs;
        status = look_node(w, node->xattr_nid, node->ino, XATTR_NODE_OFFSET, NODE_PAGE, &xattrs);
        if (status == F2_OK) status = drop_node(w, xattrs);
    }
    return status == F2_OK ? drop_node(w, *find_dirty(w, node->ino)) : status;
}

static int drop_link(F2_WRITER *w, uint32_t ino, const F2_TIME *now)
{
    F2_NODE node;
    const uint8_t *look;
    uint8_t *inode = NULL;
    int status = look_inode(w, ino, &node, &look);
    if (status == F2_OK) status = change_inode(w, ino, &inode);
    if (status != F2_OK) return status;
    if (node.kind != F2_DIR && node.links > 1) {
        add_links(inode, UINT32_MAX);
        touch(inode, 1, now);
        return F2_OK;
    }
    return drop_inode(w, &node);
}

static int unlink_name(F2_WRITER *w, uint32_t parent, const uint8_t *text, uint32_t length, const F2_TIME *now)
{
    F2_NODE dir = {0}, node = {0};
    F2_NAME name;
    F2_SPOT found = {0}, room;
    const uint8_t *look = NULL;
    uint8_t *inode = NULL;
    int status = look_directory(w, parent, &dir, &look);
    if (status == F2_OK) status = set_name(w->v, &dir, text, length, &name);
    if (status == F2_OK) status = find_name(w, &dir, look, &name, 0, &found, &room);
    if (status == F2_OK) status = look_inode(w, found.ino, &node, &look);
    if (status == F2_OK) status = check_removal(w, &node, look);
    if (status == F2_OK) status = check_name_room(w, 0);
    if (status == F2_OK) status = change_inode(w, parent, &inode);
    if (status == F2_OK) status = remove_name(w, &dir, inode, &found);
    if (status != F2_OK) return status;
    if (node.kind == F2_DIR) add_links(inode, UINT32_MAX);
    touch(inode, 1, now);
    touch(inode, 2, now);
    return drop_link(w, found.ino, now);
}

/* A directory must not move below itself. */
static int check_ancestors(F2_WRITER *w, uint32_t dir, uint32_t moved)
{
    for (uint32_t left = w->nodes; left; --left) {
        F2_NODE node;
        const uint8_t *page;
        if (dir == moved) return F2_UNSUPPORTED;
        if (dir == 3) return F2_OK;
        int status = look_inode(w, dir, &node, &page);
        if (status != F2_OK) return status;
        if (node.kind != F2_DIR) return F2_BAD;
        dir = le32(page + 84);
    }
    return F2_BAD;
}

/* Some directories only take files of their own project. */
static int is_foreign(const uint8_t *directory, uint32_t project)
{
    return (le32(directory + 80) & INODE_PROJECT) && (directory[3] & INODE_FLAG_EXTRA) &&
        le32(directory + 364) != project;
}

static int rename_name(F2_WRITER *w, uint32_t old_parent, const uint8_t *old_text, uint32_t old_length,
                       uint32_t new_parent, const uint8_t *new_text, uint32_t new_length,
                       int replace, const F2_TIME *now)
{
    F2_VOLUME *v = w->v;
    F2_NODE from = {0}, to = {0}, node = {0}, target = {0};
    F2_NAME name;
    F2_SPOT old = {0}, found = {0}, room = {0};
    const uint8_t *look = NULL;
    uint8_t *source = NULL, *dest = NULL, *inode = NULL;

    /* First only look, so that a refusal changes nothing. */
    int status = look_directory(w, old_parent, &from, &look);
    if (status == F2_OK) status = set_name(v, &from, old_text, old_length, &name);
    if (status == F2_OK) status = find_name(w, &from, look, &name, 0, &old, &room);
    if (status == F2_OK) status = look_inode(w, old.ino, &node, &look);
    if (status != F2_OK) return status;
    if ((le32(look + 80) & INODE_FIXED) || (look[2] & INODE_ADVICE_ENCRYPTED)) return F2_UNSUPPORTED;
    uint32_t project = project_of(look);
    int moved = node.kind == F2_DIR && old_parent != new_parent;
    if (moved) status = check_ancestors(w, new_parent, old.ino);
    if (status == F2_OK) status = look_directory(w, new_parent, &to, &look);
    if (status != F2_OK) return status;
    if (is_foreign(look, project)) return F2_UNSUPPORTED;
    status = set_name(v, &to, new_text, new_length, &name);
    if (status == F2_OK) status = find_name(w, &to, look, &name, 0, &found, &room);
    if (status != F2_OK && status != F2_END) return status;
    int exists = status == F2_OK;
    if (exists && found.ino == old.ino) {
        /* Another name of the same file stays, like in Linux. The same
         * name can still change its spelling. */
        if (old_parent != new_parent || found.page != old.page || found.slot != old.slot) return F2_OK;
        status = look_directory(w, new_parent, &to, &look);
        if (status == F2_OK) status = find_name(w, &to, look, &name, 1, &found, &room);
        if (status != F2_END) return status;
        exists = 0;
    }
    if (exists) {
        if (!replace) return F2_EXISTS;
        status = look_inode(w, found.ino, &target, &look);
        if (status == F2_OK && (target.kind == F2_DIR) != (node.kind == F2_DIR)) status = F2_EXISTS;
        if (status == F2_OK) status = check_removal(w, &target, look);
        if (status != F2_OK) return status;
    }

    status = check_name_room(w, !exists);
    if (status == F2_OK) status = change_inode(w, old_parent, &source);
    if (status == F2_OK) status = change_inode(w, new_parent, &dest);
    if (status == F2_OK) status = change_inode(w, old.ino, &inode);
    if (status != F2_OK) return status;
    uint8_t type = name_type(node.mode);
    status = exists ? redirect_name(w, &to, dest, &found, old.ino, type, inode) :
        add_name(w, &to, dest, &name, room, old.ino, type);
    if (status == F2_OK && exists) status = drop_link(w, found.ino, now);
    if (status != F2_OK) return status;

    /* Its page and slot are the same, even if the names left the inode. */
    status = look_directory(w, old_parent, &from, &look);
    if (status == F2_OK) status = remove_name(w, &from, source, &old);
    if (status != F2_OK) return status;
    if (!exists) set_origin(inode, new_parent, name.name, name.length);
    if (moved) {
        name.name = (const uint8_t *)"..";
        name.length = 2;
        name.hash = 0;
        status = find_name(w, &node, inode, &name, 1, &old, &room);
        if (status == F2_OK) status = redirect_name(w, &node, inode, &old, new_parent, F2_DENTRY_DIRECTORY, NULL);
        if (status != F2_OK) return status == F2_END ? F2_BAD : status;
        add_links(source, UINT32_MAX);
        add_links(dest, 1);
    }
    if (target.kind == F2_DIR) add_links(dest, UINT32_MAX);
    touch(inode, 1, now);
    for (uint32_t i = 1; i < 3; ++i) {
        touch(source, i, now);
        touch(dest, i, now);
    }
    return F2_OK;
}

static int link_name(F2_WRITER *w, uint32_t ino, uint32_t parent, const uint8_t *text, uint32_t length,
                     const F2_TIME *now)
{
    F2_VOLUME *v = w->v;
    F2_NODE dir = {0}, node = {0};
    F2_NAME name;
    F2_SPOT found, room = {0};
    F2_DIRTY target = {0};
    const uint8_t *look = NULL;
    uint8_t *folder = NULL, *inode = NULL;
    int status = look_directory(w, parent, &dir, &look);
    if (status == F2_OK) status = look_node(w, ino, ino, 0, NODE_PAGE, &target);
    if (status == F2_OK) status = parse_node(w, &target, &node);
    if (status != F2_OK) return status;
    if (node.kind == F2_DIR || !node.links || node.links == UINT32_MAX || (le32(target.page + 80) & INODE_FIXED) ||
        (target.page[2] & INODE_ADVICE_ENCRYPTED) || is_foreign(look, project_of(target.page))) return F2_UNSUPPORTED;
    status = set_name(v, &dir, text, length, &name);
    if (status == F2_OK) status = find_name(w, &dir, look, &name, 0, &found, &room);
    if (status != F2_END) return status == F2_OK ? F2_EXISTS : status;
    status = check_name_room(w, 1);
    if (status == F2_OK) status = change_inode(w, parent, &folder);
    if (status == F2_OK) status = change_inode(w, ino, &inode);
    if (status == F2_OK) status = add_name(w, &dir, folder, &name, room, ino, name_type(node.mode));
    if (status != F2_OK) return status;
    add_links(inode, 1);
    /* The parent in the inode may be the wrong one from now on. */
    inode[2] |= INODE_ADVICE_LOST_PARENT;
    touch(inode, 1, now);
    touch(folder, 1, now);
    touch(folder, 2, now);
    return F2_OK;
}

/* What an empty directory leaves behind looks like a new file afterwards. */
static void clear_directory(F2_WRITER *w, const F2_NODE *node, uint8_t *p)
{
    F2_VOLUME *v = w->v;
    F2_DIRTY *known = find_dirty(w, node->ino);
    uint32_t start = INODE_ADDR_START + (p[3] & INODE_FLAG_EXTRA ? le16(p + INODE_ADDR_START) : 0);
    uint8_t *footer = p + NODE_FOOTER(v);
    memset(p + start, 0, INODE_NIDS(v) - 4 * node->xattr_words - start);
    memset(p + 392, 0, 4); /* How files in it would have been compressed. */
    p[3] = (uint8_t)((p[3] & ~INODE_INLINE_NAMES) | INODE_INLINE_DATA);
    put32(p + 12, 1);
    put64(p + 16, 0);
    put32(p + 72, 0);
    put32(p + 80, le32(p + 80) & ~(INODE_INDEX | INODE_DIRECTORY_ONLY | INODE_COMPRESS));
    put32(footer + 8, le32(footer + 8) | FOOTER_COLD);
    --w->pending[known->log];
    known->log = node_log(v, p);
    ++w->pending[known->log];
}

/* Windows first makes an empty file or directory and then says what it is. */
static int turn_into_link(F2_WRITER *w, uint32_t parent, const uint8_t *text, uint32_t length,
                          const uint8_t *target, uint32_t bytes, const F2_TIME *now)
{
    static const uint16_t step[LOGS] = {
        [HOT_DATA] = 4, [WARM_DATA] = 1, [HOT_NODE_LOG] = 6, [WARM_NODE_LOG] = 4, [COLD_NODE_LOG] = 4
    };
    F2_VOLUME *v = w->v;
    F2_NODE dir = {0}, node = {0};
    F2_NAME name;
    F2_SPOT found = {0}, room;
    const uint8_t *look = NULL;
    uint8_t *folder = NULL, *inode = NULL;
    if (!bytes || bytes > F2_SYMLINK_MAX) return F2_UNSUPPORTED;
    for (uint32_t i = 0; i < bytes; ++i)
        if (!target[i]) return F2_UNSUPPORTED;
    int status = look_directory(w, parent, &dir, &look);
    if (status == F2_OK) status = set_name(v, &dir, text, length, &name);
    if (status == F2_OK) status = find_name(w, &dir, look, &name, 0, &found, &room);
    if (status == F2_OK) status = look_inode(w, found.ino, &node, &look);
    if (status != F2_OK) return status;
    int directory = node.kind == F2_DIR;
    if ((node.kind != F2_FILE && !directory) || node.unsupported || (le32(look + 80) & INODE_FIXED))
        return F2_UNSUPPORTED;
    if (directory) status = find_any_name(w, &node, look);
    if (status != (directory ? F2_END : F2_OK)) return status == F2_OK ? F2_NOT_EMPTY : status;
    if (!node.inline_data || (!directory && node.size) || node.links != (directory ? 2u : 1u)) return F2_NOT_EMPTY;
    if (!has_space(w, 8)) return F2_FULL;
    status = check_room(w, step, w->keep);
    if (status == F2_OK) status = drop_acls(w, &node, now);
    if (status == F2_OK) status = look_inode(w, found.ino, &node, &look);
    if (status == F2_OK && node.xattr_nid) status = F2_NOT_EMPTY;
    if (status == F2_OK) status = change_inode(w, parent, &folder);
    if (status == F2_OK) status = change_inode(w, found.ino, &inode);
    if (status != F2_OK) return status;

    if (directory) {
        clear_directory(w, &node, inode);
        add_links(folder, UINT32_MAX);
    }
    put16(inode, 0x81ffu); /* Contents go to files only. */
    status = parse_inode(v, node.ino, node.block, inode, INODE_CHANGED, &node);
    if (status == F2_OK && bytes <= inline_capacity(&node)) {
        memcpy(inode + node.data_start, target, bytes);
        inode[3] |= INODE_DATA_EXIST;
    } else if (status == F2_OK) {
        status = leave_inode(w, &node, inode);
        if (status == F2_OK) status = replace_page(w, &node, 0, 0, target, bytes);
    }
    if (status == F2_OK) status = redirect_name(w, &dir, folder, &found, node.ino, F2_DENTRY_SYMLINK, NULL);
    if (status != F2_OK) return status == F2_FULL ? F2_BAD : status;
    put16(inode, 0xa1ffu);
    finish_inode(inode, bytes, now);
    touch(folder, 1, now);
    touch(folder, 2, now);
    return F2_OK;
}

/* The parser starts every path at its copy of the root directory. */
static int refresh_root(F2_WRITER *w)
{
    const F2_DIRTY *root = find_dirty(w, 3);
    return root ? parse_inode(w->v, 3, root->block, root->page, INODE_CHANGED, &w->v->root) : F2_OK;
}

static int finish_request(F2_WRITER *w, int status)
{
    w->failed = status != F2_OK && status != F2_END && status != F2_UNSUPPORTED && status < F2_FULL;
    if (!w->failed && refresh_root(w) != F2_OK) {
        w->failed = 1;
        status = F2_BAD;
    }
    return status;
}

int f2_write(F2_WRITER *w, uint32_t ino, uint64_t offset, const uint8_t *data,
             uint32_t length, const F2_TIME *now, uint32_t *done)
{
    *done = 0;
    if (w->failed) return F2_IO;
    /* Replacing blocks takes no space for good. New ones need the reserve. */
    w->keep = w->reserved / 2;
    return length ? finish_request(w, write_file(w, ino, offset, data, length, now, done)) : F2_OK;
}

int f2_replace(F2_WRITER *w, uint32_t ino, uint64_t offset, const uint8_t *data, uint32_t length, const F2_TIME *now)
{
    if (w->failed) return F2_IO;
    w->keep = w->reserved / 2;
    return length ? finish_request(w, replace_contents(w, ino, offset, data, length, now)) : F2_OK;
}

int f2_resize(F2_WRITER *w, uint32_t ino, uint64_t size, const F2_TIME *now)
{
    if (w->failed) return F2_IO;
    /* Without cleaning, a full volume gets space back only this way. */
    w->keep = w->reserved / 2;
    return finish_request(w, resize_file(w, ino, size, now));
}

static int set_status(F2_WRITER *w, uint32_t ino, const F2_STATUS *new)
{
    F2_NODE node;
    const uint8_t *look;
    uint8_t *p = NULL;
    int status = look_inode(w, ino, &node, &look);
    if (status != F2_OK) return status;
    if (le32(look + 80) & INODE_FIXED) return F2_UNSUPPORTED;
    F2_TIME changed = { (int64_t)le64(look + 40), le32(look + 60) };
    status = check_name_room(w, 0);
    if (status == F2_OK && new->permissions && (node.kind == F2_FILE || node.kind == F2_DIR) && !node.unsupported)
        status = change_acl(w, ino, *new->permissions, &changed);
    if (status == F2_OK) status = change_inode(w, ino, &p);
    if (status != F2_OK) return status;
    if (new->accessed) touch(p, 0, new->accessed);
    if (new->changed) touch(p, 1, new->changed);
    if (new->modified) touch(p, 2, new->modified);
    if (new->created && (w->v->features & FEATURE_INODE_CRTIME) && (p[3] & INODE_FLAG_EXTRA) &&
        le16(p + INODE_ADDR_START) >= 24) {
        put64(p + 372, (uint64_t)new->created->seconds);
        put32(p + 380, new->created->nanoseconds);
    }
    if (new->permissions) put16(p, (node.mode & 0xf000u) | (*new->permissions & 0xfffu));
    return F2_OK;
}

int f2_set_status(F2_WRITER *w, uint32_t ino, const F2_STATUS *status)
{
    if (w->failed) return F2_IO;
    w->keep = w->reserved / 2;
    return finish_request(w, set_status(w, ino, status));
}

int f2_set_xattrs(F2_WRITER *w, uint32_t ino, const uint8_t *entries, uint32_t bytes, const F2_TIME *now)
{
    if (w->failed) return F2_IO;
    w->keep = w->reserved;
    return finish_request(w, replace_xattrs(w, ino, entries, bytes, now));
}

int f2_create(F2_WRITER *w, uint32_t parent, const uint8_t *name, uint32_t length,
              const F2_OWNER *owner, const uint8_t *entries, uint32_t bytes, const F2_TIME *now, uint32_t *ino)
{
    *ino = 0;
    if (w->failed) return F2_IO;
    w->keep = w->reserved;
    int status = finish_request(w, create_name(w, parent, name, length, owner, entries, bytes, now, ino));
    if (status != F2_OK) *ino = 0;
    return status;
}

int f2_remove(F2_WRITER *w, uint32_t parent, const uint8_t *name, uint32_t length, const F2_TIME *now)
{
    if (w->failed) return F2_IO;
    w->keep = w->reserved / 2;
    return finish_request(w, unlink_name(w, parent, name, length, now));
}

int f2_link(F2_WRITER *w, uint32_t ino, uint32_t parent, const uint8_t *name, uint32_t length, const F2_TIME *now)
{
    if (w->failed) return F2_IO;
    w->keep = w->reserved;
    return finish_request(w, link_name(w, ino, parent, name, length, now));
}

int f2_make_symlink(F2_WRITER *w, uint32_t parent, const uint8_t *name, uint32_t length,
                    const uint8_t *target, uint32_t bytes, const F2_TIME *now)
{
    if (w->failed) return F2_IO;
    w->keep = w->reserved;
    return finish_request(w, turn_into_link(w, parent, name, length, target, bytes, now));
}

int f2_rename(F2_WRITER *w, uint32_t old_parent, const uint8_t *old_name, uint32_t old_length,
              uint32_t new_parent, const uint8_t *new_name, uint32_t new_length,
              int replace, const F2_TIME *now)
{
    if (w->failed) return F2_IO;
    w->keep = w->reserved;
    return finish_request(w, rename_name(w, old_parent, old_name, old_length, new_parent, new_name, new_length,
                                         replace, now));
}

/* Any node by its number alone, as a reverse mapping names it. */
static int look_any_node(F2_WRITER *w, uint32_t nid, F2_DIRTY *out)
{
    const F2_DIRTY *known = find_dirty(w, nid);
    uint32_t ino, block;
    uint8_t version;
    if (known) {
        *out = *known;
        return known->page ? F2_OK : F2_BAD;
    }
    int status = checkpoint_nat(w->v, nid, &ino, &block, &version);
    if (status == F2_OK) status = is_main(w->v, block) ? load_page(w->v, block, NODE_PAGE) : F2_BAD;
    if (status != F2_OK) return status;
    uint32_t offset = le32(w->v->scratch[NODE_PAGE] + NODE_FOOTER(w->v) + 8) >> 3;
    return look_node(w, nid, ino, offset, NODE_PAGE, out);
}

/* Give a block of data another place, with the same contents. F2_BAD means
 * that it has to stay and that nothing has changed. */
static int move_data(F2_WRITER *w, unsigned index, uint32_t address, const uint8_t *entry)
{
    F2_VOLUME *v = w->v;
    uint32_t nid = le32(entry), slot = le16(entry + 5), start = 0, limit = 4 * POINTERS(v), moved;
    uint16_t step[LOGS] = { [HOT_NODE_LOG] = 2, [WARM_NODE_LOG] = 2 };
    F2_DIRTY node, inode, *changed;
    int status = look_any_node(w, nid, &node);
    if (status != F2_OK) return status;
    uint32_t offset = le32(node.page + NODE_FOOTER(v) + 8) >> 3;
    if (nid == node.ino) {
        if (node.page[3] & (INODE_INLINE_DATA | INODE_INLINE_NAMES)) return F2_BAD;
        start = INODE_ADDR_START + (node.page[3] & INODE_FLAG_EXTRA ? le16(node.page + INODE_ADDR_START) : 0);
        limit = INODE_NIDS(v);
    } else if (offset == XATTR_NODE_OFFSET || points_to_nodes(v, offset)) {
        return F2_BAD;
    }
    start += 4 * slot;
    if (node.version != entry[4] || start > limit - 4 || le32(node.page + start) != address) return F2_BAD;
    status = look_node(w, node.ino, node.ino, 0, INODE_PAGE, &inode);
    if (status != F2_OK) return status;
    if ((inode.page[3] & INODE_PINNED) || (le32(inode.page + 80) & INODE_ALIAS)) return F2_BAD;
    /* Linux reads through this hint, so it must not name the old place. */
    uint32_t first = le32(inode.page + INODE_EXTENT + 4), count = le32(inode.page + INODE_EXTENT + 8);
    int hinted = address >= first && address - first < count;

    step[index] = 1;
    status = check_room(w, step, w->reserved / 2);
    if (status == F2_OK) status = read_fs_block(v, address, w->block);
    if (status != F2_OK) return status;
    status = change_node(w, nid, node.ino, offset, &changed);
    if (status != F2_OK) return status == F2_BAD ? F2_IO : status;
    uint8_t *page = changed->page;
    status = take_block(w, index, nid, node.version, slot, &moved);
    if (status == F2_FULL) return status;
    if (status == F2_OK) status = write_fs_block(w, moved, w->block);
    if (status == F2_OK) status = drop_block(w, address, 0);
    if (status == F2_OK) put32(page + start, moved);
    if (status == F2_OK && hinted) {
        status = change_node(w, node.ino, node.ino, 0, &changed);
        if (status == F2_OK) memset(changed->page + INODE_EXTENT, 0, 12);
    }
    return status == F2_OK ? F2_OK : F2_IO;
}

/* The commit writes a changed node to another place anyway. */
static int move_node(F2_WRITER *w, uint32_t address, uint32_t nid)
{
    uint16_t step[LOGS] = {0};
    F2_DIRTY node, *changed;
    if (find_dirty(w, nid)) return find_dirty(w, nid)->block == address ? F2_OK : F2_BAD;
    int status = look_any_node(w, nid, &node);
    if (status != F2_OK) return status;
    if (node.block != address) return F2_BAD;
    step[node_log(w->v, node.page)] = 1;
    status = check_room(w, step, w->reserved / 2);
    return status == F2_OK ? add_dirty(w, node, node.page, &changed) : status;
}

/* The segment with the fewest blocks that the free ones of others can take
 * in. Without that, cleaning would only move the free space around. Returns
 * the number of its blocks, or zero if there is none. */
static uint32_t find_victim(const F2_WRITER *w, uint32_t *segment)
{
    uint32_t best = BLOCKS_PER_SEGMENT, segments;
    for (uint32_t i = 0; i < main_segments(w->v); ++i) {
        uint32_t blocks = segment_blocks(w, i), index = le16(segment_record(w, i)) >> SIT_TYPE_SHIFT;
        if ((w->state[i] & (SEGMENT_SLACK | SEGMENT_FIXED)) != SEGMENT_SLACK || !blocks || blocks >= best) continue;
        uint32_t left = BLOCKS_PER_SEGMENT - (le16(old_record(w, i)) & SIT_COUNT_MASK);
        unsigned kind = index >= DATA_SUMMARIES;
        uint16_t step[LOGS] = {0};
        step[index] = (uint16_t)blocks;
        if (slack_needed(w, step, kind, &segments) > w->slack[kind] - left) continue;
        best = blocks;
        *segment = i;
    }
    return best < BLOCKS_PER_SEGMENT ? best : 0;
}

static int empty_segment(F2_WRITER *w, uint32_t segment, uint8_t *summary, uint32_t *moved)
{
    F2_VOLUME *v = w->v;
    uint32_t per_block = v->block_size / SUMMARY_BYTES(v), index = le16(segment_record(w, segment)) >> SIT_TYPE_SHIFT;
    unsigned kind = index >= DATA_SUMMARIES;
    /* Nothing new may come here. */
    w->state[segment] &= ~SEGMENT_SLACK;
    w->slack[kind] -= BLOCKS_PER_SEGMENT - (le16(old_record(w, segment)) & SIT_COUNT_MASK);
    int status = read_fs_block(v, v->ssa + segment / per_block, w->spare);
    const uint8_t *stored = w->spare + (size_t)(segment % per_block) * SUMMARY_BYTES(v);
    if (status == F2_OK && stored[SUMMARY_FOOTER(v)] != kind) status = F2_BAD;
    if (status == F2_OK) memcpy(summary, stored, BLOCKS_PER_SEGMENT * SUMMARY_ENTRY_SIZE);
    for (uint32_t bit = 0; status == F2_OK && bit < BLOCKS_PER_SEGMENT; ++bit) {
        const uint8_t *entry = summary + bit * SUMMARY_ENTRY_SIZE;
        uint32_t address = v->main_blk + segment * BLOCKS_PER_SEGMENT + bit;
        if (!msb_bit(segment_record(w, segment) + 2, bit)) continue;
        status = kind ? move_node(w, address, le32(entry)) : move_data(w, index, address, entry);
        *moved += status == F2_OK;
    }
    return status;
}

int f2_is_worn(const F2_WRITER *w)
{
    uint32_t segment, blocks;
    if (w->failed || w->available >= enough_segments(w)) return 0;
    blocks = find_victim(w, &segment);
    return blocks && blocks <= BLOCKS_PER_SEGMENT / 2;
}

int f2_is_spent(const F2_WRITER *w)
{
    return !w->failed && w->moved >= w->added && w->moved >= SPENT_BYTES / w->v->block_size &&
        w->available > enough_segments(w);
}

int f2_clean(F2_WRITER *w, uint32_t blocks)
{
    uint32_t segment, moved = 0, emptied = 0;
    if (w->failed) return F2_IO;
    uint8_t *summary = w->ops.allocate(w->ops.context, BLOCKS_PER_SEGMENT * SUMMARY_ENTRY_SIZE);
    if (!summary) return finish_request(w, F2_NO_MEMORY);
    int status = F2_OK;
    while (status == F2_OK && moved < blocks && find_victim(w, &segment)) {
        status = empty_segment(w, segment, summary, &moved);
        emptied += status == F2_OK;
        /* A pinned file, or a damaged reverse mapping. Leave it alone. */
        if (status == F2_BAD) {
            w->state[segment] |= SEGMENT_FIXED;
            status = F2_OK;
        }
    }
    w->ops.release(w->ops.context, summary);
    if (status == F2_OK || status == F2_FULL) status = emptied ? F2_OK : F2_FULL;
    return finish_request(w, status);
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
            w->state[i] &= SEGMENT_BUSY | SEGMENT_FIXED | SEGMENT_STALE;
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
    put32(head + CP_INODES, w->inodes);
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
    put32(head + CP_FLAGS, (le32(head + CP_FLAGS) & CP_LARGE_NAT_BITMAP) | CP_UNMOUNT | CP_CRC_RECOVERY |
          (w->quota_lost ? CP_QUOTA_LOST : 0));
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
    return status == F2_OK ? parse_checkpoint(v, address, CP_FIRST_PAGE) : status;
}

#include "f2quota.inc"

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
    int status = settle_quotas(w);
    if (status != F2_OK) return status;
    uint32_t count = w->v->journal_count + w->dirty_count;
    F2_NAT_UPDATE *updates = w->ops.allocate(w->ops.context, (count + 1) * (uint32_t)sizeof(*updates));
    if (!updates) return F2_NO_MEMORY;
    status = commit(w, updates);
    w->ops.release(w->ops.context, updates);
    if (status != F2_OK) return status;
    drop_dirty(w);
    find_free_segments(w);
    status = f2_inode(w->v, 3, &w->v->root);
    w->failed = status != F2_OK;
    return status;
}

void f2_mark_stale(F2_WRITER *w)
{
    for (uint32_t i = 0; i < main_segments(w->v); ++i)
        if (!(w->state[i] & SEGMENT_BUSY)) w->state[i] |= SEGMENT_STALE;
    w->stale = 0;
}

uint32_t f2_take_stale(F2_WRITER *w, uint32_t blocks, uint64_t *first)
{
    uint32_t units = w->v->block_size / F2_BLOCK * BLOCKS_PER_SEGMENT, count = 0;
    *first = 0;
    for (; !w->failed && w->stale < main_segments(w->v) && blocks - count >= units; ++w->stale) {
        if (!(w->state[w->stale] & SEGMENT_STALE)) {
            if (count) break;
            continue;
        }
        if (!count) *first = (uint64_t)w->v->main_blk * (units / BLOCKS_PER_SEGMENT) + (uint64_t)w->stale * units;
        w->state[w->stale] &= ~SEGMENT_STALE;
        count += units;
    }
    return count;
}

/* The superblocks are not part of a checkpoint. A mount takes the first
 * good one, so there always is one that is not being written. */
static int write_label(F2_WRITER *w, const uint16_t *label, uint32_t length)
{
    F2_VOLUME *v = w->v;
    int written = 0;
    for (uint32_t i = 2; i--;) {
        uint8_t *s = w->block + SUPER_OFFSET;
        int status = read_fs_block(v, i, w->block);
        if (status != F2_OK) return status;
        if (check_super_header(s) != F2_OK) continue;
        for (uint32_t k = 0; k < SUPER_LABEL_UNITS; ++k) put16(s + SUPER_LABEL + 2 * k, k < length ? label[k] : 0);
        if (v->features & FEATURE_SUPER_CHECKSUM) put32(s + SUPER_CRC, crc32(SUPER_MAGIC, s, SUPER_CRC));
        status = write_fs_block(w, i, w->block);
        if (status == F2_OK && w->ops.flush(w->ops.context) != F2_OK) status = F2_IO;
        if (status != F2_OK) return status;
        written = 1;
        parse_label(v, s);
    }
    return written ? F2_OK : F2_BAD;
}

int f2_set_label(F2_WRITER *w, const uint16_t *label, uint32_t length)
{
    if (w->failed) return F2_IO;
    if (length > sizeof(w->v->label) / sizeof(w->v->label[0])) return F2_UNSUPPORTED;
    for (uint32_t i = 0; i < length; ++i) {
        uint32_t c = label[i];
        if (c < 32 || (c >= 127 && c < 160) || (c >= 0xdc00 && c <= 0xdfff)) return F2_UNSUPPORTED;
        if (c >= 0xd800 && c <= 0xdbff && (++i == length || label[i] < 0xdc00 || label[i] > 0xdfff)) return F2_UNSUPPORTED;
    }
    return finish_request(w, write_label(w, label, length));
}

int f2_is_changed(const F2_WRITER *w, uint32_t ino)
{
    return ino ? find_dirty(w, ino) != NULL : w->dirty_count != 0;
}

int f2_needs_commit(const F2_WRITER *w)
{
    return w->serious;
}

int f2_missing_blocks(F2_WRITER *w, uint32_t ino, uint64_t size, uint64_t *blocks)
{
    const F2_VOLUME *v = w->v;
    F2_NODE node;
    const uint8_t *page;
    *blocks = 0;
    if (w->failed) return F2_IO;
    int status = look_inode(w, ino, &node, &page);
    if (status != F2_OK) return status;
    if (is_fixed_file(&node, page) || size > largest_size(v, &node)) return F2_UNSUPPORTED;
    if (node.inline_data && size <= inline_capacity(&node)) return F2_OK;
    uint64_t n = POINTERS(v), pages = size / v->block_size + (size % v->block_size != 0);
    uint64_t total = 1 + (node.xattr_nid != 0) + pages;
    if (pages > node.addresses) {
        uint32_t slots = direct_slots(v, &node);
        uint64_t direct = (pages - node.addresses + slots - 1) / slots, indirect = direct > 2 ? (direct - 2 + n - 1) / n : 0;
        total += direct + indirect + (indirect > 2);
    }
    /* Blocks past the end of the file count as well, which is rare. */
    uint64_t used = le64(page + 24);
    if (total > used) *blocks = total - used;
    /* Compressed clusters get all their blocks when somebody changes them. */
    if (node.cluster_pages) *blocks += le64(page + INODE_SAVED);
    return F2_OK;
}

void f2_promise(F2_WRITER *w, uint64_t blocks)
{
    w->promised = blocks;
}

uint64_t f2_used_blocks(const F2_WRITER *w)
{
    return w->blocks;
}

/* What Windows may promise to programs. The logs need some of the space for
 * themselves, so it can end before the user's share of the blocks does.
 * Cleaning can turn the rest of the slack into free segments. */
uint64_t f2_free_blocks(const F2_WRITER *w)
{
    uint64_t share = le64(w->pack + 8), room = w->log[WARM_DATA].room, kept = w->reserved + LOGS, slack = 0;
    share = share > w->blocks ? share - w->blocks : 0;
    for (unsigned kind = 0; kind < 2; ++kind)
        if (w->slack[kind] > DATA_SUMMARIES * BLOCKS_PER_SEGMENT)
            slack += w->slack[kind] - DATA_SUMMARIES * BLOCKS_PER_SEGMENT;
    if (slack < BLOCKS_PER_SEGMENT && check_room(w, data_step, w->reserved) != F2_OK) return 0;
    if (w->available > kept) room += (w->available - kept) * BLOCKS_PER_SEGMENT;
    room += slack;
    if (room > share) room = share;
    return room > w->promised ? room - w->promised : 0;
}

static int pending_node(void *writer, uint32_t nid, uint32_t *owner, const uint8_t **page,
                        uint32_t *block, uint8_t *version)
{
    const F2_DIRTY *node = find_dirty(writer, nid);
    if (!node) return F2_END;
    *owner = node->ino;
    *page = node->page;
    *block = node->block;
    *version = node->version;
    return node->page ? F2_OK : F2_BAD;
}

static int pending_data(void *writer, F2_VOLUME *v, uint32_t block, uint32_t nid, uint8_t version, uint32_t slot)
{
    return check_owned(writer, v, block, nid, version, slot);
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
        } else if (is_node && !(v->cp_flags & (CP_UNMOUNT | CP_FASTBOOT))) {
            /* Linux saves these summaries only when it unmounts. */
            uint32_t first = v->main_blk + log->segment * BLOCKS_PER_SEGMENT;
            for (uint32_t bit = 0; bit < BLOCKS_PER_SEGMENT; ++bit) {
                if (!msb_bit(record + 2, bit)) continue;
                int status = read_fs_block(v, first + bit, w->block);
                if (status != F2_OK) return status;
                memcpy(log->summary + bit * SUMMARY_ENTRY_SIZE, w->block + NODE_FOOTER(v), 4);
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
    w->inodes = le32(w->pack + CP_INODES);
    w->next_nid = le32(w->pack + CP_NEXT_NID);
    w->reserved = le32(w->pack + CP_RESERVED_SEGMENTS);
    w->quota_lost = (v->cp_flags & CP_QUOTA_LOST) != 0;
    /* Reserved blocks have no address yet, so data may be below the total. */
    if (used[1] != w->nodes || used[0] + used[1] > w->blocks) return F2_BAD;
    status = load_logs(w);
    if (status != F2_OK) return status;
    w->cursor = w->slack_cursor[0] = w->slack_cursor[1] = w->log[WARM_DATA].segment;
    find_free_segments(w);
    return F2_OK;
}

static void free_writer(F2_WRITER *w)
{
    F2_WRITE_OPS ops = w->ops;
    drop_dirty(w);
    forget_old_records(w);
    if (w->dirty) ops.release(ops.context, w->dirty);
    if (w->account) ops.release(ops.context, w->account);
    if (w->old) ops.release(ops.context, w->old);
    if (w->pack) ops.release(ops.context, w->pack);
    ops.release(ops.context, w);
}

int f2_writer_close(F2_WRITER *w)
{
    if (!w) return F2_OK;
    F2_VOLUME *v = w->v;
    /* Back to what the last checkpoint says. */
    v->pending = NULL;
    v->scratch_valid = v->mapped_nodes = 0;
    free_writer(w);
    return f2_inode(v, 3, &v->root);
}

#include "f2redo.inc"

int f2_writer_open(F2_VOLUME *v, const F2_WRITE_OPS *ops, const F2_TIME *redo, F2_WRITER **writer)
{
    const int dirty = f2_volume_dirty(v);
    *writer = NULL;
    if ((v->features & FEATURE_RO) || (dirty && !redo)) return F2_UNSUPPORTED;
    F2_WRITER *w = ops->allocate(ops->context, (uint32_t)sizeof(*w));
    if (!w) return F2_NO_MEMORY;
    memset(w, 0, sizeof(*w));
    w->v = v;
    w->ops = *ops;
    uint32_t segments = main_segments(v);
    uint64_t pack = (uint64_t)(1 + v->payload) * v->block_size;
    uint64_t bytes = pack + (uint64_t)(LOGS + 3) * v->block_size + (uint64_t)segments * (SIT_RECORD_SIZE + 1);
    int status = F2_NO_MEMORY;
    uint32_t table = (segments / SIT_PER_BLOCK(v) + 1) * (uint32_t)sizeof(*w->old);
    w->old = ops->allocate(ops->context, table);
    if (w->old) memset(w->old, 0, table);
    if (w->old && bytes <= UINT32_MAX) w->pack = ops->allocate(ops->context, (uint32_t)bytes);
    if (w->pack) {
        memset(w->pack, 0, (size_t)bytes);
        w->block = w->pack + pack;
        w->spare = w->block + v->block_size;
        w->quotas = w->spare + v->block_size;
        for (unsigned i = 0; i < LOGS; ++i) w->log[i].summary = w->quotas + (i + 1) * v->block_size;
        w->sit = w->quotas + (LOGS + 1) * v->block_size;
        w->state = w->sit + (size_t)segments * SIT_RECORD_SIZE;
        status = load_volume(w);
    }
    if (status == F2_OK) {
        w->view.node = pending_node;
        w->view.data = pending_data;
        w->view.writer = w;
        v->pending = &w->view;
        if (dirty) status = redo_log(w, redo);
    }
    if (status != F2_OK) {
        v->pending = NULL;
        free_writer(w);
        return status;
    }
    *writer = w;
    return F2_OK;
}
