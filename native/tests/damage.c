/* SPDX-License-Identifier: GPL-3.0-only */
/* Damage the metadata and the compressed data of a volume at random, then read
 * and change it. The parser and the write engine may refuse anything, but they
 * must not touch memory that is not theirs, write outside of the volume, lose
 * memory or run forever. A volume that they commit has to be one that they can
 * mount.
 *
 * Built with /fsanitize=address by Run-DamageTests.ps1. The image comes from
 * the standard input. The same seed always does the same.
 *
 * usage: damage FIRST_SEED COUNT [save] < IMAGE
 * With "save", only write what is different in each damaged volume. */
#define f2_lz4_decode guarded_lz4
#define f2_lzo_decode guarded_lzo
#include "../f2write.c"
#undef f2_lz4_decode
#undef f2_lzo_decode
#include "../f2zstd.h"
#include <fcntl.h>
#include <io.h>
#include <sanitizer/asan_interface.h>
#include <stdio.h>
#include <stdlib.h>

#define READ_LIMIT 3000000u /* Blocks that one seed may read. */

static uint64_t seed, state, reads;

static void fail(const char *what)
{
    printf("seed %llu: %s\n", (unsigned long long)seed, what);
    fflush(stdout);
    _exit(1);
}

static void name_seed(void)
{
    fail("the sanitizer has stopped it");
}

static void *get(size_t bytes)
{
    void *memory = malloc(bytes);
    if (!memory) fail("out of memory");
    return memory;
}

static uint32_t any(void)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return (uint32_t)(state >> 16);
}

static uint32_t below(uint32_t limit)
{
    return limit ? any() % limit : 0;
}

/* Decoders get exactly the memory that they are told about. */
static uint8_t *exact[2];

static void lend(const uint8_t *in, uint32_t length, uint32_t room)
{
    exact[0] = get(length);
    memcpy(exact[0], in, length);
    exact[1] = get(room);
}

static int take_back(int result, uint8_t *out, uint32_t room)
{
    if (result == 1) memcpy(out, exact[1], room);
    free(exact[0]);
    free(exact[1]);
    return result;
}

int f2_lz4_decode(const uint8_t *in, uint32_t length, uint8_t *out, uint32_t room);
int f2_lzo_decode(const uint8_t *in, uint32_t length, uint8_t *out, uint32_t room);

int guarded_lz4(const uint8_t *in, uint32_t length, uint8_t *out, uint32_t room)
{
    lend(in, length, room);
    return take_back(f2_lz4_decode(exact[0], length, exact[1], room), out, room);
}

int guarded_lzo(const uint8_t *in, uint32_t length, uint8_t *out, uint32_t room)
{
    lend(in, length, room);
    return take_back(f2_lzo_decode(exact[0], length, exact[1], room), out, room);
}

static int guarded_zstd(const uint8_t *in, uint32_t length, uint8_t *out, uint32_t room, void *work, uint32_t bytes)
{
    lend(in, length, room);
    return take_back(f2_zstd_decode(exact[0], length, exact[1], room, work, bytes), out, room);
}

/* The volume: the original, and copies of the 4 KiB units that differ. */
static uint8_t *image, **changed;
static uint32_t units, *list, listed, size; /* The size of a block, once it is known. */

static uint8_t *change_unit(uint64_t unit)
{
    if (!changed[unit]) {
        changed[unit] = get(F2_BLOCK);
        memcpy(changed[unit], image + unit * F2_BLOCK, F2_BLOCK);
        list[listed++] = (uint32_t)unit;
    }
    return changed[unit];
}

static const uint8_t *look_unit(uint64_t unit)
{
    return changed[unit] ? changed[unit] : image + unit * F2_BLOCK;
}

static void restore_volume(void)
{
    while (listed) {
        uint32_t unit = list[--listed];
        free(changed[unit]);
        changed[unit] = NULL;
    }
}

static int read_unit(void *context, uint64_t block, uint8_t *out)
{
    (void)context;
    if (++reads > READ_LIMIT) fail("it does not come to an end");
    if (block >= units) return F2_IO;
    memcpy(out, look_unit(block), F2_BLOCK);
    return F2_OK;
}

static int read_units(void *context, uint64_t block, uint32_t count, uint8_t *out)
{
    if (count < 2 || count > F2_MAX_READ_BLOCKS) fail("a read of that many blocks");
    for (uint32_t i = 0; i < count; ++i)
        if (read_unit(context, block + i, out + (size_t)i * F2_BLOCK) != F2_OK) return F2_BATCH_IO;
    return F2_OK;
}

static int write_units(void *context, uint64_t block, uint32_t count, const uint8_t *data)
{
    (void)context;
    if (!count || block + count > units) fail("a write outside of the volume");
    for (uint32_t i = 0; i < count; ++i) memcpy(change_unit(block + i), data + (size_t)i * F2_BLOCK, F2_BLOCK);
    return F2_OK;
}

static int flush_nothing(void *context)
{
    (void)context;
    return F2_OK;
}

/* Sometimes one request for memory fails. */
static long held;
static uint32_t scarce;

static void *ask(size_t bytes)
{
    return scarce && !--scarce ? NULL : get(bytes);
}

static void *allocate(void *context, uint32_t bytes)
{
    (void)context;
    void *memory = ask(bytes);
    held += memory != NULL;
    return memory;
}

static void release(void *context, void *memory)
{
    (void)context;
    if (!memory) fail("released nothing");
    --held;
    free(memory);
}

typedef struct {
    F2_VOLUME fs;
    F2_SCRATCH *scratch;
    uint8_t *transfer, *work[F2_WORK_COUNT];
    uint32_t bytes[F2_WORK_COUNT];
} MOUNTED;

static uint8_t *reserve_work(void *context, unsigned slot, uint32_t bytes)
{
    MOUNTED *m = context;
    if (!bytes && slot == F2_WORK_PROOF) {
        m->fs.previous = NULL;
        free(m->work[slot]);
        m->work[slot] = NULL;
        m->bytes[slot] = 0;
        return NULL;
    }
    if (!bytes || slot >= F2_WORK_COUNT || bytes > F2_WORKSPACE_LIMIT - m->bytes[!slot]) return NULL;
    if (bytes > m->bytes[slot]) {
        free(m->work[slot]);
        m->work[slot] = ask(bytes);
        m->bytes[slot] = m->work[slot] ? bytes : 0;
    }
    return m->work[slot];
}

static void *grow(void *context, void *old, uint32_t used, uint32_t bytes)
{
    (void)context;
    if (used > bytes) return NULL;
    void *grown = ask(bytes);
    if (!grown) return NULL;
    if (old) memcpy(grown, old, used);
    free(old);
    return grown;
}

/* Not SHA-2, so files with fs-verity can be opened but not read. */
static int hash(void *context, uint32_t digest_bytes, const uint8_t *data, uint32_t length, uint8_t *digest)
{
    (void)context;
    memset(digest, 0, digest_bytes);
    for (uint32_t i = 0; i < length; ++i) digest[i % digest_bytes] = (uint8_t)(digest[i % digest_bytes] * 31 + data[i]);
    return F2_OK;
}

/* The pages of the parser are one allocation with room for 16 KiB each. With
 * 4 KiB blocks, let the sanitizer guard the room that is not in use. */
static void guard_pages(MOUNTED *m)
{
    for (unsigned i = 0; i < F2_CACHE_PAGES; ++i) {
        unsigned split = 0;
        while (split < sizeof(split_pages) / sizeof(*split_pages) && split_pages[split] != i) ++split;
        if (split == sizeof(split_pages) / sizeof(*split_pages))
            __asan_poison_memory_region(m->scratch->page[i] + F2_BLOCK, F2_MAX_BLOCK - F2_BLOCK);
    }
}

static MOUNTED *mount(int *status)
{
    MOUNTED *m = get(sizeof(*m));
    memset(m, 0, sizeof(*m));
    m->scratch = get(sizeof(*m->scratch));
    m->transfer = get(F2_MAX_READ_BLOCKS * F2_BLOCK);
    int sure = size == F2_BLOCK && !changed[0] && !changed[1];
    if (sure) guard_pages(m);
    *status = f2_mount(&m->fs, read_unit, m, (uint64_t)units * F2_BLOCK, reserve_work, m->scratch, grow);
    m->fs.decode_zstd = guarded_zstd;
    m->fs.hash = hash;
    m->fs.read_buffer = m->transfer;
    m->fs.read_blocks = read_units;
    if (below(2)) m->fs.read_limit = F2_MAX_READ_BLOCKS;
    if (*status == F2_OK && m->fs.block_size == F2_BLOCK && !sure) guard_pages(m);
    return m;
}

static void unmount(MOUNTED *m)
{
    free(m->fs.orphans);
    free(m->fs.log);
    free(m->fs.runs);
    for (unsigned i = 0; i < F2_WORK_COUNT; ++i) free(m->work[i]);
    free(m->transfer);
    free(m->scratch);
    free(m);
}

/* What the original has where. */
enum { SUPERBLOCKS, CHECKPOINTS, NAT_BLOCKS, SIT_BLOCKS, SUMMARIES, NODES, NAMES, QUOTAS, CLUSTERS, KINDS };
static const uint8_t weight[KINDS] = { 2, 10, 14, 10, 8, 40, 12, 6, 14 }; /* Of 116. */
static uint32_t *target[KINDS], targets[KINDS], *nids, nid_count, pack[2], pack_blocks[2];
static F2_VOLUME good;

static uint8_t *original(uint32_t block)
{
    return image + (size_t)block * size;
}

static void add_target(int kind, uint32_t block)
{
    if (targets[kind] % 1024 == 0) {
        target[kind] = realloc(target[kind], (targets[kind] + 1024) * sizeof(uint32_t));
        if (!target[kind]) fail("out of memory");
    }
    target[kind][targets[kind]++] = block;
}

static void add_range(int kind, uint32_t first, uint32_t end)
{
    for (; first < end; ++first) {
        uint32_t i = 0;
        while (i < size && !original(first)[i]) ++i;
        if (i < size) add_target(kind, first);
    }
}

/* The first blocks of a file. Of a compressed one, only where a cluster begins. */
static void add_contents(int kind, const uint8_t *inode)
{
    uint32_t before = 0;
    uint32_t start = INODE_ADDR_START + (inode[3] & INODE_FLAG_EXTRA ? le16(inode + INODE_ADDR_START) : 0);
    for (uint32_t i = 0; i < 400 && start + 4 * i < size - 300; ++i) {
        uint32_t address = le32(inode + start + 4 * i);
        if (is_main(&good, address) && (kind != CLUSTERS || before == COMPRESS_ADDR)) add_target(kind, address);
        before = address;
    }
}

static void survey(void)
{
    int status;
    MOUNTED *m = mount(&status);
    if (status != F2_OK) fail("this image does not mount");
    good = m->fs;
    size = good.block_size;
    add_target(SUPERBLOCKS, 0);
    if (size == F2_BLOCK) add_target(SUPERBLOCKS, 1);
    for (uint32_t i = 0; i < 2; ++i) {
        pack[i] = good.cp + i * BLOCKS_PER_SEGMENT;
        pack_blocks[i] = le32(original(pack[i]) + CP_BLOCKS);
        if (pack_blocks[i] <= BLOCKS_PER_SEGMENT) add_range(CHECKPOINTS, pack[i], pack[i] + pack_blocks[i]);
    }
    add_range(SIT_BLOCKS, good.sit, good.nat);
    add_range(NAT_BLOCKS, good.nat, good.ssa);
    add_range(SUMMARIES, good.ssa, good.main_blk);
    uint32_t most = good.nat_bytes * 8 * NAT_PER_BLOCK(&good);
    nids = get(most * sizeof(*nids));
    for (uint32_t nid = 3; nid < most; ++nid) {
        uint32_t owner, block;
        uint8_t version;
        if (checkpoint_nat(&m->fs, nid, &owner, &block, &version) != F2_OK || !is_main(&good, block)) continue;
        nids[nid_count++] = nid;
        add_target(NODES, block);
        const uint8_t *inode = original(block);
        if (nid != owner) continue;
        if (is_quota_file(&good, nid)) add_contents(QUOTAS, inode);
        else if ((inode[1] & 0xf0) == 0x40 && !(inode[3] & INODE_INLINE_NAMES)) add_contents(NAMES, inode);
        else if ((inode[1] & 0xf0) == 0x80) add_contents(CLUSTERS, inode);
    }
    /* What Linux saved after the checkpoint, several times to find it. */
    for (uint32_t i = 0; i < 4 * good.recovery.count; ++i) add_target(NODES, good.log[i % good.recovery.count].block);
    unmount(m);
}

/* Something that could pass for the old value, or that nobody expects. */
static uint32_t odd_value(uint32_t old)
{
    static const uint32_t limits[] = {
        0, 1, 2, 3, 4, 5, 6, 511, 512, 513, 1023, 1024, 4095, 4096, 0xffff, 0x10000, 0x7fffffff, 0x80000000,
        COMPRESS_ADDR, UINT32_MAX
    };
    switch (below(10)) {
    case 0: return old + 1;
    case 1: return old - 1;
    case 2: return old ^ 1u << below(32);
    case 3: return nid_count ? nids[below(nid_count)] : 3;
    case 4: return good.main_blk + below((uint32_t)(good.main_end - good.main_blk));
    case 5: return targets[NODES] ? target[NODES][below(targets[NODES])] : 0;
    case 6: return (uint32_t)good.main_end - 2 + below(4);
    case 7: return any();
    case 8: return old - below(64);
    default: return limits[below(sizeof(limits) / sizeof(*limits))];
    }
}

/* The area for names in an inode, before the attributes. */
static uint32_t inline_names(const uint8_t *p, uint32_t *bytes)
{
    uint32_t start = INODE_ADDR_START + 4, words = DEFAULT_XATTR_WORDS;
    if ((p[3] & INODE_FLAG_EXTRA) && le16(p + INODE_ADDR_START) <= INODE_MAX_EXTRA) {
        start += le16(p + INODE_ADDR_START);
        if ((good.features & FEATURE_FLEX_XATTR) && le16(p + INODE_ADDR_START + 2) < 400) words = le16(p + INODE_ADDR_START + 2);
    }
    *bytes = INODE_NIDS(&good) - 4 * words - start;
    return start;
}

static int is_inode(const uint8_t *p)
{
    return le32(p + NODE_FOOTER(&good)) == le32(p + NODE_FOOTER(&good) + 4);
}

/* A name at the end of its block that needs more room than there is. */
static void stretch_name(uint8_t *p, uint32_t bytes)
{
    static const uint32_t lengths[] = { 1, 8, 9, 16, 60, 200, 255, 256, 300, 0xffff };
    F2_LAYOUT at = name_layout(bytes);
    uint32_t slot = at.slots - 1 - below(below(2) ? 4 : 50);
    /* The bits behind the last slot belong to nobody. */
    for (uint32_t i = slot; i < 8 * at.records; ++i) p[i / 8] |= (uint8_t)(1u << i % 8);
    uint8_t *record = p + at.records + slot * DIRENT_SIZE;
    put32(record + 4, nid_count ? nids[below(nid_count)] : 4);
    put16(record + 8, lengths[below(sizeof(lengths) / sizeof(*lengths))]);
    record[10] = F2_DENTRY_REGULAR;
    memset(p + at.names + slot * NAME_SLOT, 'n', bytes - at.names - slot * NAME_SLOT);
}

/* More entries than a journal in the checkpoint can have. All could be right. */
static void fill_journal(uint32_t *block, uint8_t *p, int segments)
{
    uint32_t bytes = segments ? SIT_JOURNAL_RECORD_SIZE : JOURNAL_RECORD_SIZE, at = SUMMARY_ENTRIES_SIZE(&good);
    if (good.cp_flags & CP_COMPACT) at = segments ? JOURNAL_SIZE(&good) : 0;
    *block = good.summary_start + (at == SUMMARY_ENTRIES_SIZE(&good) && segments ? DATA_SUMMARIES - 1 : 0);
    memcpy(p, original(*block), size);
    uint32_t fit = (size - at - 2) / bytes, count = below(2) ? (JOURNAL_SIZE(&good) - 2) / bytes + below(4) : below(fit + 3);
    put16(p + at, count);
    for (uint32_t i = 0; i < count && i < fit; ++i) {
        uint8_t *entry = p + at + 2 + i * bytes;
        memset(entry, 0, bytes);
        put32(entry, segments ? i : 4 + i);
        if (segments) continue;
        put32(entry + 5, 4 + i);
        put32(entry + 9, target[NODES][i % targets[NODES]]);
    }
}

/* Most fields are near the start. Hit those more often than the rest. */
static uint32_t choose_place(int kind, const uint8_t *p)
{
    int inode = kind == NODES && is_inode(p);
    if (below(3) && (kind == NAMES || (inode && (p[3] & INODE_INLINE_NAMES) && below(2)))) {
        uint32_t start = 0, bytes = size;
        if (inode) start = inline_names(p, &bytes);
        F2_LAYOUT at = name_layout(bytes);
        static const uint8_t fields[] = { 0, 4, 8, 8, 8, 10 };
        if (!below(4)) return start + below(at.slots / 8);
        return start + at.records + DIRENT_SIZE * below(below(2) ? 12 : at.slots) + fields[below(6)];
    }
    if (inode && below(4)) return below(3) ? below(400) : INODE_NIDS(&good) - 240 + below(260);
    if (kind == NODES && !below(3)) return NODE_FOOTER(&good) - 4 + below(24);
    if (kind == CHECKPOINTS && below(3)) return below(256);
    if (kind == CLUSTERS && below(2)) return below(CLUSTER_HEADER + 40);
    if (kind == SIT_BLOCKS && below(2)) return SIT_RECORD_SIZE * below(below(2) ? 8 : SIT_PER_BLOCK(&good)) + below(2);
    if (kind == SUPERBLOCKS) return SUPER_OFFSET + below(below(4) ? 120 : 3064);
    return below(below(2) ? size - 8 : 64);
}

/* With the right checksum, the damage gets past the first check. */
static void seal(int kind, uint32_t block, uint8_t *p)
{
    uint8_t *super = p + SUPER_OFFSET;
    if (kind == SUPERBLOCKS && (le32(super + 2180) & FEATURE_SUPER_CHECKSUM))
        put32(super + SUPER_CRC, crc32(SUPER_MAGIC, super, SUPER_CRC));
    if (kind == NODES && is_inode(p)) seal_inode(&good, p);
    for (uint32_t i = 0; kind == CHECKPOINTS && i < 2; ++i) {
        uint32_t last = pack[i] + pack_blocks[i] - 1, at = le32(p + CP_CRC);
        if (block != pack[i] && block != last) continue;
        if (at <= size - 4) {
            uint32_t crc = crc32(SUPER_MAGIC, p, at);
            put32(p + at, at + 4 < size ? crc32(crc, p + at + 4, size - at - 4) : crc);
        }
        /* The first and the last block of a pack are the same. */
        uint32_t other = block != pack[i] ? pack[i] : below(2) ? last : pack[i] + le32(p + CP_BLOCKS) - 1;
        for (uint32_t k = 0; other < good.main_blk && k < size / F2_BLOCK; ++k)
            memcpy(change_unit((uint64_t)other * (size / F2_BLOCK) + k), p + k * F2_BLOCK, F2_BLOCK);
    }
}

/* The checksum of a cluster is for all of its blocks, usually neighbors. */
static void seal_cluster(uint32_t block)
{
    uint64_t unit = (uint64_t)block * (size / F2_BLOCK);
    uint32_t left = le32(look_unit(unit)), crc = SUPER_MAGIC, start = CLUSTER_HEADER;
    if (!le32(look_unit(unit) + 4)) return;
    for (uint64_t i = unit; left && i < units; ++i, start = 0) {
        uint32_t bytes = left < F2_BLOCK - start ? left : F2_BLOCK - start;
        crc = crc32(crc, look_unit(i) + start, bytes);
        left -= bytes;
    }
    put32(change_unit(unit) + 4, crc);
}

static void damage(void)
{
    uint32_t count = 1 + below(3) + (below(4) ? 0 : below(12)), ratio = size / F2_BLOCK;
    int only = below(3) ? KINDS : (int)below(KINDS);
    uint8_t *p = get(size);
    while (count--) {
        int kind = 0;
        for (uint32_t left = below(116); kind < KINDS - 1 && left >= weight[kind]; ++kind) left -= weight[kind];
        if (only < KINDS) kind = only;
        if (!targets[kind]) kind = NODES;
        if (!targets[kind]) continue;
        uint32_t block = target[kind][below(targets[kind])];
        if (kind == CHECKPOINTS && below(3)) block = good.checkpoint_block;
        for (uint32_t i = 0; i < ratio; ++i) memcpy(p + i * F2_BLOCK, look_unit((uint64_t)block * ratio + i), F2_BLOCK);
        int names = kind == NAMES || (kind == NODES && is_inode(p) && (p[3] & INODE_INLINE_NAMES));
        if (names && !below(4)) {
            uint32_t bytes = size, start = kind == NAMES ? 0 : inline_names(p, &bytes);
            stretch_name(p + start, bytes);
        }
        if (kind == CHECKPOINTS && !below(6)) fill_journal(&block, p, below(2));
        for (uint32_t i = 1 + below(3); i--;) {
            uint32_t at = choose_place(kind, p), bytes;
            if (at > size - 4) at = size - 4;
            switch (below(6)) {
            case 0: p[at] ^= (uint8_t)(1u << below(8)); break;
            case 1: p[at] = (uint8_t)any(); break;
            case 2: put16(p + at, odd_value(le16(p + at))); break;
            case 3: at &= ~3u; /* fall through */
            case 4: put32(p + at, odd_value(le32(p + at))); break;
            default: /* A part of another block, from the same place or not. */
                bytes = 1 + below(below(4) ? 32 : 600);
                if (bytes > size - at) bytes = size - at;
                memcpy(p + at, original(target[kind][below(targets[kind])]) +
                       (below(2) ? at : below(size - bytes + 1)), bytes);
            }
        }
        if (below(12)) seal(kind, block, p);
        for (uint32_t i = 0; i < ratio; ++i)
            memcpy(change_unit((uint64_t)block * ratio + i), p + i * F2_BLOCK, F2_BLOCK);
        if (kind == CLUSTERS && below(6)) seal_cluster(block);
    }
    free(p);
}

/* What the volume shows, for the changes later. */
#define MOST_NAMES 400
static struct {
    uint32_t ino, parent, kind, length;
    uint64_t size;
    uint8_t name[256];
} known[MOST_NAMES];
static uint32_t known_count;

static void remember(uint32_t ino, uint32_t parent, uint32_t kind, uint64_t bytes, const uint8_t *name, uint32_t length)
{
    if (known_count == MOST_NAMES) return;
    known[known_count].ino = ino;
    known[known_count].parent = parent;
    known[known_count].kind = kind;
    known[known_count].length = length;
    known[known_count].size = bytes;
    memcpy(known[known_count++].name, name, length);
}

/* Read everything that the parser says is there. */
static void look_at(void *context, const F2_NODE *node, int empty_ea, const uint8_t *contents, const F2_DIRECT *direct)
{
    volatile uint32_t sum = 0;
    (void)context;
    (void)empty_ea;
    for (uint64_t i = 0; contents && i < node->size; ++i) sum += contents[i];
    for (uint32_t i = 0; direct && i < F2_DIRECT_COUNT; ++i) sum += direct->block[i];
}

static void use_file(F2_VOLUME *v, const F2_NODE *node)
{
    uint32_t used = 0, done = 0, bytes = 1 + below(F2_SYMLINK_MAX);
    uint8_t *buffer = get(F2_XATTR_MAX);
    f2_xattrs(v, node, buffer, F2_XATTR_MAX, &used);
    free(buffer);
    if (node->kind == F2_SYMLINK) {
        buffer = get(bytes);
        f2_readlink(v, node, buffer, bytes, &done);
        free(buffer);
    }
    if (node->kind != F2_FILE) return;
    for (uint32_t i = 0; i < 4; ++i) {
        uint64_t at = i == 0 ? 0 : ((uint64_t)any() << 13) % (node->size + 1);
        bytes = 1 + below(below(3) ? 9000 : 300000);
        if (i == 1 && node->size > bytes) at = node->size - bytes / 2;
        buffer = get(bytes);
        f2_read(v, node, at, buffer, bytes, &done);
        if (done > bytes) fail("more bytes than requested");
        free(buffer);
    }
    uint64_t start = 0, stored;
    uint32_t count = 1 + below(20);
    buffer = get(count * sizeof(F2_EXTENT));
    f2_ranges(v, node, 0, node->size, buffer, count, &used, NULL);
    f2_extents(v, node, &start, buffer, count, &used, NULL);
    f2_extents(v, node, &start, NULL, 0, &used, NULL);
    f2_storage_size(v, node, &stored, NULL);
    free(buffer);
}

static void walk(F2_VOLUME *v, uint32_t ino, uint32_t depth)
{
    F2_NODE folder, node = {0};
    F2_ENTRY *entry = get(sizeof(*entry)), *found = get(sizeof(*found));
    uint64_t cursor = 0;
    int usable = f2_inode(v, ino, &folder) == F2_OK && folder.kind == F2_DIR;
    if (usable) use_file(v, &folder);
    for (uint32_t i = 0; usable && i < 300 && known_count < MOST_NAMES; ++i) {
        if (f2_next(v, &folder, &cursor, entry) != F2_OK) break;
        if (entry->length > 255 || entry->name[entry->length]) fail("a name without an end");
        int status = below(2) ? f2_inode(v, entry->ino, &node) : f2_list_inode(v, entry->ino, &node, look_at, NULL);
        remember(entry->ino, ino, status == F2_OK ? node.kind : 0, status == F2_OK ? node.size : 0,
                 entry->name, entry->length);
        if (!below(8)) {
            uint8_t key[255];
            int folded = f2_fold_utf8(entry->name, entry->length, key);
            f2_lookup_exact(v, &folder, entry->name, entry->length, key, folded > 0 ? (uint32_t)folded : 0, found);
        }
        if (!below(20)) {
            uint32_t count = 8 * v->block_size / F2_BLOCK;
            uint8_t *buffer = get((size_t)count * F2_BLOCK);
            f2_inode_batch(v, entry->ino, buffer, count, look_at, NULL);
            free(buffer);
        }
        if (status != F2_OK) continue;
        if (!below(3) || known_count < 20) use_file(v, &node);
        if (node.kind == F2_DIR && depth < 5) walk(v, entry->ino, depth + 1);
    }
    free(entry);
    free(found);
}

/* One allocation holds all buffers of the writer. Give each its own, so that
 * the sanitizer sees an overflow from one into the next. */
static uint8_t *buffers[LOGS + 5];

static uint8_t *move_buffer(uint32_t index, const uint8_t *from, size_t bytes)
{
    buffers[index] = get(bytes);
    memcpy(buffers[index], from, bytes);
    return buffers[index];
}

static void separate_buffers(F2_WRITER *w)
{
    uint32_t bytes = w->v->block_size, segments = main_segments(w->v);
    for (uint32_t i = 0; i < LOGS; ++i) w->log[i].summary = move_buffer(i, w->log[i].summary, bytes);
    w->block = move_buffer(LOGS, w->block, bytes);
    w->spare = move_buffer(LOGS + 1, w->spare, bytes);
    w->quotas = move_buffer(LOGS + 2, w->quotas, bytes);
    w->sit = move_buffer(LOGS + 3, w->sit, (size_t)segments * SIT_RECORD_SIZE);
    w->state = move_buffer(LOGS + 4, w->state, segments);
}

static int replace_attributes(F2_VOLUME *v, F2_WRITER *w, uint32_t ino, const F2_TIME *now)
{
    F2_NODE node;
    uint8_t *entries = get(F2_XATTR_MAX);
    uint32_t used = 0;
    int status = f2_inode(v, ino, &node);
    if (status == F2_OK) status = f2_xattrs(v, &node, entries, F2_XATTR_MAX, &used);
    if (status == F2_OK) {
        uint32_t value = 4 * below(90) + 2;
        if (below(2) && used + 6 + value <= F2_XATTR_MAX) {
            memset(entries + used, 'n', 6 + (size_t)value);
            entries[used] = 1; /* user.nn */
            entries[used + 1] = 2;
            put16(entries + used + 2, value);
            used += 6 + value;
        }
        status = f2_set_xattrs(w, ino, entries, below(3) ? used : 0, now);
    }
    free(entries);
    /* A damaged file is no reason to stop the writer. */
    return status == F2_BAD && !w->failed ? F2_OK : status;
}

static uint32_t commits;

static int commit_all(F2_WRITER *w)
{
    uint64_t first;
    int status = f2_commit(w);
    if (status != F2_OK) return status;
    ++commits;
    for (uint32_t count; (count = f2_take_stale(w, 4096, &first)) != 0;)
        if (first + count > units) fail("free blocks outside of the volume");
    return F2_OK;
}

static int change_something(F2_VOLUME *v, F2_WRITER *w)
{
    static const F2_TIME now = { 1800000000, 5 };
    static const uint8_t attribute[16] = { 1, 1, 8, 0, 'x', 1, 2, 3, 4, 5, 6, 7, 8 };
    uint32_t i = below(known_count), k = below(known_count), done = 0, made = 0, mode = any() & 07777;
    uint32_t ino = known_count ? known[i].ino : 3, parent = known_count ? known[i].parent : 3, folder = 3;
    if (known_count && below(2)) folder = known[k].kind == F2_DIR ? known[k].ino : known[k].parent;
    const uint8_t *name = known_count ? known[i].name : (const uint8_t *)"x";
    uint32_t length = known_count ? known[i].length : 1;
    uint8_t fresh[256];
    uint32_t fresh_length = (uint32_t)snprintf((char *)fresh, sizeof(fresh), "new %u", any());
    for (uint32_t more = below(200); more; --more) fresh[fresh_length++] = 'n';
    int status = F2_OK;

    switch (below(16)) {
    case 0: case 1: case 2: case 3: {
        uint32_t bytes = 1 + below(below(3) ? 9000 : 200000);
        uint64_t at = (uint64_t)any() << below(24);
        if (below(4)) at %= (known_count ? known[i].size : 0) + 20000;
        uint8_t *data = get(bytes);
        memset(data, (int)any(), bytes);
        status = below(2) ? f2_replace(w, ino, at, data, bytes, &now) : F2_UNSUPPORTED;
        if (status == F2_UNSUPPORTED) status = f2_write(w, ino, at, data, bytes, &now, &done);
        if (done > bytes) fail("more bytes than there were");
        free(data);
        break;
    }
    case 4: status = f2_resize(w, ino, below(2) ? below(100000) : (uint64_t)any() << below(16), &now); break;
    case 5: case 6: {
        F2_OWNER owner = { below(3) * 1000, below(3) * 100, below(3) ? 0100644u : 040755u };
        status = f2_create(w, folder, fresh, fresh_length, &owner, attribute, below(2) ? 16 : 0, &now, &made);
        if (status != F2_OK) break;
        remember(made, folder, owner.mode & 0x8000u ? F2_FILE : F2_DIR, 0, fresh, fresh_length);
        if (!below(5)) status = f2_make_symlink(w, folder, fresh, fresh_length, (const uint8_t *)"some/file", 9, &now);
        break;
    }
    case 7: case 8: status = f2_remove(w, parent, name, length, &now); break;
    case 9:
        if (known_count && !below(3))
            status = f2_rename(w, parent, name, length, folder, known[k].name, known[k].length, below(2), &now);
        else status = f2_rename(w, parent, name, length, folder, fresh, fresh_length, below(2), &now);
        break;
    case 10: status = f2_link(w, ino, folder, fresh, fresh_length, &now); break;
    case 11: {
        F2_STATUS all = { &now, &now, &now, &now, below(2) ? &mode : NULL };
        status = f2_set_status(w, ino, &all);
        break;
    }
    case 12: status = replace_attributes(v, w, ino, &now); break;
    case 13: status = f2_clean(w, below(2000)); break;
    case 14: {
        uint64_t missing;
        status = f2_missing_blocks(w, ino, any(), &missing);
        f2_promise(w, below(100));
        (void)f2_free_blocks(w);
        (void)f2_is_worn(w);
        (void)f2_is_spent(w);
        (void)f2_needs_commit(w);
        break;
    }
    default:
        status = commit_all(w);
        if (status != F2_OK || below(4)) break;
        known_count = 0;
        walk(v, 3, 0);
    }
    return status;
}

static void change(F2_VOLUME *v, uint32_t steps)
{
    static const F2_WRITE_OPS ops = { write_units, write_units, flush_nothing, allocate, release, NULL };
    static const F2_TIME now = { 1800000000, 0 };
    F2_WRITER *w;
    F2_NODE node;
    held = 0;
    scarce = below(6) ? 0 : 1 + below(400);
    int status = f2_writer_open(v, &ops, &now, &w);
    if (status == F2_OK) {
        separate_buffers(w);
        if (!below(3)) f2_mark_stale(w);
        while (steps--) {
            status = change_something(v, w);
            /* As in the driver, nothing goes on after any other error. */
            if (status != F2_OK && status != F2_END && status != F2_UNSUPPORTED && status < F2_FULL) break;
            if (!below(10) && f2_inode(v, known_count ? known[below(known_count)].ino : 3, &node) == F2_OK)
                use_file(v, &node);
        }
        if (below(2)) (void)commit_all(w);
        (void)f2_writer_close(w);
        for (uint32_t i = 0; i < LOGS + 5; ++i) free(buffers[i]);
        walk(v, 3, 4);
    }
    if (held) fail("the engine keeps memory");
    scarce = 0;
}

static uint32_t mounted;

static void start(void)
{
    reads = 0;
    known_count = commits = 0;
    /* Neighboring seeds have nothing in common, and none is zero. */
    state = (seed + 1) * 0x9e3779b97f4a7c15u;
    damage();
}

/* The seed, the number of 4 KiB units, and for each its number and contents. */
static void save(void)
{
    start();
    uint32_t head[] = { (uint32_t)seed, listed };
    fwrite(head, sizeof(head), 1, stdout);
    for (uint32_t i = 0; i < listed; ++i) {
        fwrite(&list[i], sizeof(list[i]), 1, stdout);
        fwrite(changed[list[i]], F2_BLOCK, 1, stdout);
    }
    restore_volume();
}

static void run(void)
{
    int status;
    start();
    for (uint32_t round = 0; round < 2; ++round) {
        scarce = round || below(2) ? 0 : 1 + below(below(2) ? 3 : 60);
        MOUNTED *m = mount(&status);
        if (status == F2_NO_MEMORY) {
            /* As in the driver, another attempt with enough of it. */
            unmount(m);
            m = mount(&status);
            if (status == F2_NO_MEMORY) fail("it wants memory that nobody has");
        }
        if (status == F2_OK) {
            mounted += !round;
            known_count = 0;
            walk(&m->fs, 3, 0);
            change(&m->fs, round ? 5 : 5 + below(40));
        } else if (round) {
            fail("nobody can mount what was committed");
        }
        unmount(m);
        if (!commits) break;
    }
    restore_volume();
}

int main(int argc, char **argv)
{
    int only_save = argc == 4 && !strcmp(argv[3], "save");
    if (argc != 3 && !only_save) return 2;
    size_t capacity = 512u << 20, bytes;
    image = get(capacity);
    _setmode(_fileno(stdin), _O_BINARY);
    bytes = fread(image, 1, capacity, stdin);
    image = realloc(image, bytes);
    if (!image) return 2;
    units = (uint32_t)(bytes / F2_BLOCK);
    changed = get(units * sizeof(*changed));
    memset(changed, 0, units * sizeof(*changed));
    list = get(units * sizeof(*list));
    state = 1;
    survey();
    __asan_set_death_callback(name_seed);
    uint64_t end = strtoull(argv[1], NULL, 10) + strtoull(argv[2], NULL, 10);
    if (only_save) _setmode(_fileno(stdout), _O_BINARY);
    for (seed = strtoull(argv[1], NULL, 10); seed < end; ++seed) {
        if (only_save) save();
        else run();
    }
    if (!only_save) printf("%u mounted\n", mounted);
    return 0;
}
