/* SPDX-License-Identifier: GPL-3.0-only */
#include "f2core.h"
#include "f2unicode.h"
#include "f2verity.h"
#include "f2lz4.h"
#include "f2lzo.h"
#include "f2zstd.h"
#include <string.h>

/* On-disk offsets follow include/linux/f2fs_fs.h. All reads are byte based
 * because the packed structures contain unaligned little-endian fields. */
#define SUPER_MAGIC 0xf2f52010u
#define SUPER_OFFSET 1024u
#define SUPER_CRC 3068u
#define SUPER_LABEL 124u
#define SUPER_LABEL_UNITS 512u
#define BLOCKS_PER_SEGMENT 512u
#define CP_CUR_NODE_SEG 36u
#define CP_CUR_NODE_OFF 68u
#define CP_CUR_DATA_SEG 84u
#define CP_CUR_DATA_OFF 116u
#define CP_FLAGS 132u
#define CP_BLOCKS 136u
#define CP_SUMMARY 140u
#define CP_SIT_BYTES 156u
#define CP_NAT_BYTES 160u
#define CP_CRC 164u
#define CP_ALLOC_TYPE 176u
#define CP_BITMAP 192u
#define CP_UNMOUNT 0x0001u
#define CP_ORPHANS 0x0002u
#define CP_COMPACT 0x0004u
#define CP_FASTBOOT 0x0020u
#define CP_CRC_RECOVERY 0x0040u
#define CP_NOCRC_RECOVERY 0x0200u
#define CP_NAT_BITS 0x0080u
#define CP_UNKNOWN 0xffff8000u
#define CP_INVALID (0x0008u | 0x0010u | 0x1000u | 0x2000u | 0x4000u | CP_UNKNOWN)
#define CP_LARGE_NAT_BITMAP 0x0400u
#define CP_QUOTA_LOST 0x0800u /* fsck.f2fs has to count again. Files are not affected. */
#define DATA_SUMMARIES 3u
#define NODE_SUMMARIES 3u
#define ALLOC_LFS 0u
#define ALLOC_SSR 1u
#define NAT_RECORD_SIZE 9u
#define NAT_PER_BLOCK(v) ((v)->block_size / NAT_RECORD_SIZE)
#define JOURNAL_RECORD_SIZE 13u
#define SIT_MAP_BYTES (BLOCKS_PER_SEGMENT / 8u)
#define RO_MAP_LIMIT (2304u * 1024u) /* One bit per FS block: 72 GiB at 4 KiB, 288 GiB at 16 KiB. */
#define SIT_RECORD_SIZE (2u + SIT_MAP_BYTES + 8u)
#define SIT_PER_BLOCK(v) ((v)->block_size / SIT_RECORD_SIZE)
#define SIT_JOURNAL_RECORD_SIZE (4u + SIT_RECORD_SIZE)
#define SIT_TYPE_SHIFT 10u
#define SIT_COUNT_MASK ((1u << SIT_TYPE_SHIFT) - 1)
#define SUMMARY_ENTRY_SIZE 7u
/* The reserved entry array scales with the summary size, even though
 * the segment still contains only 512 blocks. Compact entries use the
 * whole filesystem block after the two variable-length journals. */
#define SUMMARY_BYTES(v) (((v)->features & FEATURE_PACKED_SSA) ? F2_BLOCK : (v)->block_size)
#define SUMMARY_ENTRIES_SIZE(v) (SUMMARY_BYTES(v) / 8u * SUMMARY_ENTRY_SIZE)
#define SUMMARY_FOOTER(v) (SUMMARY_BYTES(v) - 5u)
#define SUMMARY_TYPE_DATA 0u
#define JOURNAL_SIZE(v) (SUMMARY_FOOTER(v) - SUMMARY_ENTRIES_SIZE(v))
#define COMPACT_START(v) (2u * JOURNAL_SIZE(v))
#define COMPACT_FIRST_COUNT(v) (((v)->block_size - 5u - COMPACT_START(v)) / SUMMARY_ENTRY_SIZE)
#define COMPACT_REST_COUNT(v) (((v)->block_size - 5u) / SUMMARY_ENTRY_SIZE)
#define INODE_ADDR_START 360u
#define NODE_FOOTER(v) ((v)->block_size - 24u)
#define INODE_NIDS(v) (NODE_FOOTER(v) - 20u)
#define INODE_MIN_EXTRA 4u
#define INODE_MAX_EXTRA 36u
#define INODE_FLAG_INLINE_XATTR 0x01u
#define INODE_MIN_XATTR_WORDS 6u
#define INODE_MAX_XATTR_WORDS(v) ((INODE_NIDS(v) - INODE_ADDR_START - INODE_MAX_EXTRA - 4u - 40u) / 4u)
#define XATTR_NODE_OFFSET 0x1fffffffu
#define XATTR_MAGIC 0xf2f52011u
#define XATTR_HEADER_SIZE 24u
#define XATTR_ENTRY_HEADER_SIZE 4u
#define XATTR_MAX_REFS 1024u
#define INODE_FLAG_EXTRA 0x20u
#define INODE_ADVICE_ENCRYPTED 0x04u
#define INODE_ADVICE_VERITY 0x40u
#define FEATURE_EXTRA_ATTR 0x0008u
#define FEATURE_INODE_CHECKSUM 0x0020u
#define FEATURE_INODE_CRTIME 0x0100u
#define FEATURE_QUOTA 0x0080u
#define FEATURE_EXTRA_DEPENDENTS (0x0010u | 0x0020u | 0x0040u | 0x0100u | 0x2000u)
#define FEATURE_FLEX_XATTR 0x0040u
#define FEATURE_SUPER_CHECKSUM 0x0800u
#define FEATURE_CASEFOLD 0x1000u
#define FEATURE_VERITY 0x0400u
#define ENCODING_UTF8_12_1 1u
#define INODE_CASEFOLD 0x40000000u
#define FEATURE_COMPRESSION 0x2000u
#define FEATURE_RO 0x4000u
#define FEATURE_PACKED_SSA 0x10000u
#define INODE_COMPRESS 0x0004u
#define INODE_NOCOMPRESS 0x0400u
#define COMPRESS_ADDR (UINT32_MAX - 1u)
#define CODEC_LZO 0u
#define CODEC_LZ4 1u
#define CODEC_ZSTD 2u
#define CODEC_LZORLE 3u
#define MODE_LZ4 1u
#define MODE_CHECKSUM 2u
#define MODE_ZSTD 4u
#define MODE_LZO 8u
#define MODE_LZORLE 16u
#define CLUSTER_HEADER 24u
#define POINTERS(v) (NODE_FOOTER(v) / 4u)
#define DIRENT_SIZE 11u
#define NAME_SLOT 8u
#define DIR_SLOT_COUNT(n) ((n) * 8u / ((DIRENT_SIZE + NAME_SLOT) * 8u + 1u))
#define DIR_MAX_BYTES (UINT64_C(256) * 1024u * 1024u)

enum {
    INODE_PAGE, NAT_PAGE, NODE_PAGE, PAYLOAD_PAGE,
    CP_FIRST_PAGE, CP_SECOND_PAGE, CP_OTHER_PAGE, NAT_BITMAP_PAGE,
    SIT_PAGE, SIT_BITMAP_PAGE, DATA_SUMMARY_PAGE, DIRECTORY_PAGE
};

_Static_assert(sizeof(F2_VOLUME) <= 55u * 1024u, "volume storage exceeds budget");
_Static_assert(F2_MAX_READ_BLOCKS >= F2_MAX_CLUSTER_PAGES - 1u, "short cluster address array");
_Static_assert(F2_MAX_READ_BLOCKS <= UINT8_MAX + 1u, "read index too small");
_Static_assert(sizeof(((F2_VOLUME *)0)->sit_journal[0].record) == SIT_RECORD_SIZE,
    "wrong SIT journal record storage");
_Static_assert(DIRECTORY_PAGE + 1 == F2_CACHE_PAGES, "wrong cache page count");
_Static_assert(2u * F2_MAX_BLOCK <= F2_XATTR_MAX,
    "insufficient xattr storage");

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
        ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/* Keep a single 64-bit value per timestamp in the directory cache.
 * F2FS stores floor seconds plus a nonnegative nanosecond fraction,
 * including before 1970. Preserve the existing 1601..9999 range. */
static int64_t timestamp(const uint8_t *p, const uint8_t *fraction)
{
    uint64_t raw = le64(p);
    int64_t seconds = raw <= INT64_MAX ? (int64_t)raw : -1 - (int64_t)(UINT64_MAX - raw);
    if (seconds < -11644473600LL || seconds > 253402300799LL) return 0;
    uint32_t ns = le32(fraction);
    return seconds * 10000000LL + (ns < 1000000000u ? ns / 100u : 0);
}

/* Eight bytes at a time. Every inode carries a checksum over its whole
 * block, so this dominates opening a path whose blocks are cached. */
static uint32_t crc_table[8][256];

/* Each mount writes the same values, even while another volume uses them. */
static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
        crc_table[0][i] = crc;
    }
    for (unsigned k = 1; k < 8; ++k) {
        for (unsigned i = 0; i < 256; ++i) {
            uint32_t crc = crc_table[k - 1][i];
            crc_table[k][i] = (crc >> 8) ^ crc_table[0][crc & 255];
        }
    }
}

static uint32_t crc32(uint32_t crc, const uint8_t *p, uint32_t size)
{
    for (; size >= 8; size -= 8, p += 8) {
        uint32_t a = crc ^ le32(p), b = le32(p + 4);
        crc = crc_table[7][a & 255] ^ crc_table[6][(a >> 8) & 255] ^
              crc_table[5][(a >> 16) & 255] ^ crc_table[4][a >> 24] ^
              crc_table[3][b & 255] ^ crc_table[2][(b >> 8) & 255] ^
              crc_table[1][(b >> 16) & 255] ^ crc_table[0][b >> 24];
    }
    while (size--) crc = (crc >> 8) ^ crc_table[0][(crc ^ *p++) & 255];
    return crc;
}

/* Translate a filesystem block once for all metadata and payload paths.
 * The caller may use a cache page, a cluster input or a private verity page. */
static int read_fs_block(F2_VOLUME *v, uint32_t address, uint8_t *out)
{
    if ((uint64_t)address >= v->bytes / v->block_size)
        return F2_BAD;
    uint32_t units = v->block_size / F2_BLOCK;
    uint64_t first = (uint64_t)address * units;
    if (units > 1 && v->read_blocks && units <= v->read_limit)
        return v->read_blocks(v->context, first, units, out) == F2_OK ? F2_OK : F2_IO;
    for (uint32_t i = 0; i < units; ++i) {
        if (v->read_block(v->context, first + i, out + i * F2_BLOCK) != F2_OK)
            return F2_IO;
    }
    return F2_OK;
}

/* One summary page, one page per tree depth and the SIT. Preserve the original
 * slot for the first block so mount and single-page callers can keep
 * using it. Additional slots use only the spare bytes on 4 KiB volumes. */
static const unsigned split_pages[] = { DATA_SUMMARY_PAGE, NODE_PAGE, CP_FIRST_PAGE, CP_SECOND_PAGE, SIT_PAGE };
_Static_assert(F2_CACHE_KEYS == F2_CACHE_PAGES +
    sizeof(split_pages) / sizeof(split_pages[0]) * (F2_CACHE_WAYS - 1u), "wrong cache key count");
_Static_assert(F2_CACHE_KEYS <= 32, "cache masks too small");

static unsigned cache_slot(const F2_VOLUME *v, unsigned group, uint32_t key)
{
    unsigned way = key % F2_CACHE_WAYS;
    if (!way || v->block_size != F2_BLOCK || !v->read_blocks ||
        v->recovery.count || v->recovery.orphan_count)
        return split_pages[group];
    return F2_CACHE_PAGES + group * (F2_CACHE_WAYS - 1u) + way - 1u;
}

static uint8_t *cache_page(F2_VOLUME *v, unsigned slot)
{
    if (slot < F2_CACHE_PAGES)
        return v->scratch[slot];
    unsigned extra = slot - F2_CACHE_PAGES;
    unsigned base = split_pages[extra / (F2_CACHE_WAYS - 1u)];
    return v->scratch[base] + (1u + extra % (F2_CACHE_WAYS - 1u)) * F2_BLOCK;
}

static int load_page(F2_VOLUME *v, uint32_t address, unsigned slot)
{
    uint32_t valid = 1u << slot;
    if ((v->scratch_valid & valid) != 0 && v->scratch_address[slot] == address)
        return F2_OK;

    v->scratch_valid &= ~valid;
    v->mapped_nodes &= ~valid;
    int status = read_fs_block(v, address, cache_page(v, slot));
    if (status != F2_OK)
        return status;
    v->scratch_address[slot] = address;
    v->scratch_valid |= valid;
    return F2_OK;
}

static int is_main(const F2_VOLUME *v, uint32_t address)
{
    return address >= v->main_blk && (uint64_t)address < v->main_end && address < UINT32_MAX - 1u;
}

static int msb_bit(const uint8_t *bitmap, uint32_t bit)
{
    return (bitmap[bit / 8] & (0x80u >> (bit % 8))) != 0;
}

static uint32_t main_segments(const F2_VOLUME *v)
{
    return (uint32_t)((v->main_end - v->main_blk) / BLOCKS_PER_SEGMENT);
}

static int valid_sit_record(const uint8_t *entry)
{
    uint32_t encoded = le16(entry);
    uint32_t count = encoded & SIT_COUNT_MASK;
    uint32_t type = encoded >> SIT_TYPE_SHIFT;
    if (count > BLOCKS_PER_SEGMENT || type >= DATA_SUMMARIES + NODE_SUMMARIES)
        return 0;

    uint32_t present = 0;
    for (unsigned i = 0; i < SIT_MAP_BYTES; ++i) {
        unsigned bits = entry[2 + i];
        /* Count set bits in a byte without platform-specific instructions. */
        bits -= (bits >> 1) & 0x55u;
        bits = (bits & 0x33u) + ((bits >> 2) & 0x33u);
        present += (bits + (bits >> 4)) & 0x0fu;
    }
    return count == present;
}

static int bitmap_selects_second(F2_VOLUME *v, uint32_t start, uint32_t bit,
    unsigned slot, int *second)
{
    uint32_t position = start + bit / 8;
    int status = load_page(v, v->checkpoint_block + position / v->block_size, slot);
    if (status != F2_OK)
        return status;
    *second = msb_bit(v->scratch[slot] + position % v->block_size, bit % 8);
    return F2_OK;
}

/* Node and data segments often use distant SIT pages. Keep them in
 * separate halves of the existing scratch page, sharing hits when both
 * live on the same page. Mount, recovery and 16 KiB use the original slot. */
static unsigned sit_slot(const F2_VOLUME *v, uint32_t sit, int is_node)
{
    unsigned slot = cache_slot(v, 4, (sit & 1u) + (is_node ? 2u : 0u));
    if ((v->scratch_valid & (1u << slot)) && v->scratch_address[slot] == sit)
        return slot;
    unsigned other = cache_slot(v, 4, (sit & 1u) + (is_node ? 0u : 2u));
    if ((v->scratch_valid & (1u << other)) && v->scratch_address[other] == sit)
        return other;
    return slot;
}

/* A returned record can point into SIT_PAGE. Consume it before the next lookup. */
static int find_sit_record(F2_VOLUME *v, uint32_t segment, int is_node, const uint8_t **result)
{
    const uint8_t *entry = NULL;
    for (uint32_t i = 0; i < v->sit_journal_count; ++i) {
        if (v->sit_journal[i].segment == segment) {
            entry = v->sit_journal[i].record;
            break;
        }
    }
    if (!entry) {
        uint32_t index = segment / SIT_PER_BLOCK(v);
        int second;
        int status = bitmap_selects_second(v, v->sit_bitmap_start, index, SIT_BITMAP_PAGE, &second);
        if (status != F2_OK)
            return status;
        /* Unlike NAT, the two SIT copies are contiguous halves. */
        uint32_t sit = v->sit + index + (second ? v->sit_bytes * 8 : 0);
        unsigned slot = sit_slot(v, sit, is_node);
        status = load_page(v, sit, slot);
        if (status != F2_OK)
            return status;
        entry = cache_page(v, slot) + (segment % SIT_PER_BLOCK(v)) * SIT_RECORD_SIZE;
        if (!valid_sit_record(entry))
            return F2_BAD;
    }
    *result = entry;
    return F2_OK;
}

static int sit_record(F2_VOLUME *v, uint32_t segment, const uint8_t **result)
{
    return find_sit_record(v, segment, 0, result);
}

static int check_live_block(F2_VOLUME *v, uint32_t address, int is_node)
{
    if (!is_main(v, address))
        return F2_BAD;
    uint32_t relative = address - v->main_blk;
    const uint8_t *entry;
    int status = find_sit_record(v, relative / BLOCKS_PER_SEGMENT, is_node, &entry);
    if (status != F2_OK)
        return status;
    uint32_t type = le16(entry) >> SIT_TYPE_SHIFT;
    if ((type >= DATA_SUMMARIES) != is_node ||
        !msb_bit(entry + 2, relative % BLOCKS_PER_SEGMENT))
        return F2_BAD;
    return F2_OK;
}

/* Interleaved data segments may straddle a node segment and collide
 * modulo four. Search all four tags before replacing the oldest page. */
static int load_summary(F2_VOLUME *v, uint32_t summary, unsigned *slot, uint32_t address)
{
    *slot = DATA_SUMMARY_PAGE;
    if (v->block_size != F2_BLOCK || !v->read_blocks || v->recovery.count || v->recovery.orphan_count)
        return load_page(v, summary, *slot);

    uint32_t mask = 0;
    int neighbor = 0;
    for (unsigned i = 0; i < F2_CACHE_WAYS; ++i) {
        unsigned key = cache_slot(v, 0, i);
        mask |= 1u << key;
        if (!(v->scratch_valid & (1u << key))) continue;
        uint32_t cached = v->scratch_address[key];
        if (cached == summary) {
            *slot = key;
            return F2_OK;
        }
        if (cached > summary && cached - summary < F2_CACHE_WAYS) neighbor = 1;
    }
    /* Fetch four aligned SSA pages only at a sequential segment crossing.
     * Keep checkpoint summaries and already cached neighbors independent. */
    if (neighbor || v->read_limit < F2_CACHE_WAYS || summary < v->ssa ||
        summary % F2_CACHE_WAYS || address != v->last_data + 1 ||
        (address - v->main_blk) % BLOCKS_PER_SEGMENT ||
        (uint64_t)(summary - v->ssa) + F2_CACHE_WAYS > main_segments(v)) {
        *slot = cache_slot(v, 0, v->summary_next);
        int status = load_page(v, summary, *slot);
        if (status == F2_OK) v->summary_next = (uint8_t)((v->summary_next + 1u) % F2_CACHE_WAYS);
        return status;
    }
    /* A short or failed read may have overwritten every old slot. */
    v->scratch_valid &= ~mask;
    v->summary_next = 0;
    int rc = v->read_blocks(v->context, summary, F2_CACHE_WAYS, v->scratch[DATA_SUMMARY_PAGE]);
    if (rc == F2_BATCH_IO) {
        v->summary_next = 1;
        return load_page(v, summary, *slot);
    }
    if (rc != F2_OK) return F2_IO;
    for (unsigned i = 0; i < F2_CACHE_WAYS; ++i)
        v->scratch_address[cache_slot(v, 0, summary + i)] = summary + i;
    v->scratch_valid |= mask;
    return F2_OK;
}

static int check_data_owner(F2_VOLUME *v, uint32_t address, uint32_t nid, uint32_t offset, uint8_t version)
{
    uint32_t relative = address - v->main_blk; /* Already checked against SIT. */
    uint32_t segment = relative / BLOCKS_PER_SEGMENT;
    uint32_t block_offset = relative % BLOCKS_PER_SEGMENT;
    uint32_t per_block = v->block_size / SUMMARY_BYTES(v);
    uint32_t summary = v->ssa + segment / per_block;
    uint32_t start = (segment % per_block) * SUMMARY_BYTES(v);
    uint32_t entry_pos = block_offset * SUMMARY_ENTRY_SIZE;
    int compact = 0;

    for (unsigned i = 0; i < DATA_SUMMARIES; ++i) {
        if (v->current_data[i].segment != segment)
            continue;
        if (block_offset >= v->current_data[i].entry_count)
            return F2_BAD;
        /* Checkpoint summaries start at a block boundary, even when packed. */
        start = 0;
        compact = (v->cp_flags & CP_COMPACT) != 0;
        if (compact) {
            uint32_t index = v->current_data[i].first_entry + block_offset;
            summary = v->summary_start;
            if (index < COMPACT_FIRST_COUNT(v)) {
                entry_pos = COMPACT_START(v) + index * SUMMARY_ENTRY_SIZE;
            } else {
                /* Clean compact checkpoints contain at most two data summary blocks. */
                summary++;
                entry_pos = (index - COMPACT_FIRST_COUNT(v)) * SUMMARY_ENTRY_SIZE;
            }
        } else {
            summary = v->summary_start + i;
        }
        break;
    }

    unsigned slot;
    int status = load_summary(v, summary, &slot, address);
    if (status != F2_OK)
        return status;
    const uint8_t *page = cache_page(v, slot) + start;
    if (!compact && page[SUMMARY_FOOTER(v)] != SUMMARY_TYPE_DATA)
        return F2_BAD;
    const uint8_t *entry = page + entry_pos;
    if (le32(entry) != nid || le16(entry + 5) != offset || entry[4] != version)
        return F2_BAD;
    v->last_data = address;
    return F2_OK;
}

static int check_super_header(const uint8_t *s)
{
    if (le32(s) != SUPER_MAGIC)
        return F2_NOT_F2FS;
    if ((le32(s + 2180) & FEATURE_SUPER_CHECKSUM) != 0 &&
        (le32(s + 32) != SUPER_CRC || crc32(SUPER_MAGIC, s, SUPER_CRC) != le32(s + SUPER_CRC)))
        return F2_BAD;
    return F2_OK;
}

static void parse_label(F2_VOLUME *v, const uint8_t *s)
{
    memset(v->label, 0, sizeof(v->label));
    for (unsigned i = 0; i < sizeof(v->label) / sizeof(v->label[0]); ++i) {
        uint16_t c = le16(s + SUPER_LABEL + 2 * i);
        if (c == 0)
            break;
        if (c < 32 || (c >= 127 && c < 160))
            c = (uint16_t)'_';
        if (c >= 0xd800 && c <= 0xdbff) {
            uint16_t next = le16(s + SUPER_LABEL + 2 * (i + 1));
            if (i + 1 < sizeof(v->label) / sizeof(v->label[0]) && next >= 0xdc00 && next <= 0xdfff) {
                v->label[i++] = c;
                v->label[i] = next;
                continue;
            }
            c = 0xfffd;
        } else if (c >= 0xdc00 && c <= 0xdfff) {
            c = 0xfffd;
        }
        v->label[i] = c;
    }
}

static int parse_super(F2_VOLUME *v, const uint8_t *s, uint32_t copy_offset)
{
    int status = check_super_header(s);
    if (status != F2_OK) return status;
    uint32_t features = le32(s + 2180);
    /* Unknown extensions, zoned storage and multiple devices can change
     * the mapping and summary geometry supported below. */
    uint32_t bits = le32(s + 16);
    if ((bits != 12 && bits != 14) || le32(s + 20) != 9 ||
        (features & ~(UINT32_C(0x3ffd) | FEATURE_RO | FEATURE_PACKED_SSA)) != 0 || s[2201] != 0)
        return F2_UNSUPPORTED;
    uint32_t block_size = 1u << bits;
    if (copy_offset && block_size != copy_offset)
        return F2_BAD;
    if ((features & FEATURE_EXTRA_DEPENDENTS) != 0 && (features & FEATURE_EXTRA_ATTR) == 0)
        return F2_BAD;
    if (features & FEATURE_CASEFOLD) {
        if (le16(s + 2758) != ENCODING_UTF8_12_1 ||
            (le16(s + 2760) & ~(F2_ENCODING_STRICT | F2_ENCODING_NO_COMPAT_FALLBACK)))
            return F2_UNSUPPORTED;
    }

    uint32_t sector_bits = le32(s + 8);
    if (sector_bits < 9 || sector_bits > 12 || le32(s + 12) != bits - sector_bits)
        return F2_BAD;
    uint64_t blocks = le64(s + 36);
    uint32_t cp = le32(s + 76);
    uint32_t sit_segments = le32(s + 56);
    uint32_t nat_segments = le32(s + 60);
    uint32_t payload = le32(s + 1664);
    if (blocks == 0 || blocks > (UINT64_C(1) << 32) || blocks > v->bytes / block_size ||
        cp < 2 || cp != le32(s + 72) || le32(s + 52) != 2 ||
        le32(s + 96) != 3 || le32(s + 100) != 1 || le32(s + 104) != 2 ||
        payload > BLOCKS_PER_SEGMENT - 3 || sit_segments < 2 || nat_segments < 2 ||
        ((sit_segments | nat_segments) & 1) != 0 || le32(s + 68) == 0)
        return F2_BAD;

    uint64_t end = cp;
    for (unsigned i = 0; i < 5; ++i) {
        if (end != le32(s + 76 + 4 * i))
            return F2_BAD;
        end += (uint64_t)le32(s + 52 + 4 * i) * BLOCKS_PER_SEGMENT;
    }
    if (end > blocks || end > cp + (uint64_t)le32(s + 48) * BLOCKS_PER_SEGMENT)
        return F2_BAD;
    uint32_t ssa = le32(s + 88);
    uint32_t main_block = le32(s + 92);
    /* Both RO block sizes omit the SSA. PACKED_SSA still selects the
     * checkpoint journal offsets. Refuse RO on a volume with an SSA so
     * a feature bit alone cannot turn off reverse mapping checks. */
    if (features & FEATURE_RO) {
        if (main_block != ssa)
            return F2_UNSUPPORTED;
        if (le32(s + 68) < 2 || !le32(s + 24) || !le32(s + 28) ||
            (uint64_t)le32(s + 44) * le32(s + 24) != le32(s + 68))
            return F2_BAD;
    } else if ((uint64_t)(main_block - ssa) *
               ((features & FEATURE_PACKED_SSA) ? block_size / F2_BLOCK : 1u) < le32(s + 68)) {
        return F2_BAD;
    }

    v->block_size = block_size;
    v->bytes = blocks * block_size;
    v->cp = cp;
    v->sit = le32(s + 80);
    v->nat = le32(s + 84);
    v->ssa = ssa;
    v->nat_bytes = nat_segments * (BLOCKS_PER_SEGMENT / 16u);
    v->sit_bytes = sit_segments * (BLOCKS_PER_SEGMENT / 16u);
    v->main_blk = main_block;
    v->main_end = end;
    for (unsigned i = 0; i < QUOTA_KINDS; ++i) v->quota_ino[i] = features & FEATURE_QUOTA ? le32(s + 2745 + 4 * i) : 0;
    v->payload = payload;
    v->features = features;
    v->encoding_flags = (features & FEATURE_CASEFOLD) ? le16(s + 2760) : 0;
    memcpy(v->uuid, s + 108, sizeof(v->uuid));
    v->seed = crc32(UINT32_MAX, v->uuid, sizeof(v->uuid));
    v->serial = crc32(SUPER_MAGIC, v->uuid, sizeof(v->uuid));
    parse_label(v, s);
    return F2_OK;
}

static int valid_checkpoint_crc(const F2_VOLUME *v, const uint8_t *p)
{
    uint32_t offset = le32(p + CP_CRC);
    if (offset < CP_BITMAP || offset > v->block_size - 4)
        return 0;
    uint32_t crc = crc32(SUPER_MAGIC, p, offset);
    crc = crc32(crc, p + offset + 4, v->block_size - offset - 4);
    return crc == le32(p + offset);
}

static int checkpoint_copy(F2_VOLUME *v, uint32_t address, unsigned slot)
{
    int status = load_page(v, address, slot);
    if (status != F2_OK)
        return status;
    const uint8_t *head = v->scratch[slot];
    uint32_t count = le32(head + CP_BLOCKS);
    if (count <= 2 || count > BLOCKS_PER_SEGMENT || !valid_checkpoint_crc(v, head))
        return F2_BAD;

    status = load_page(v, address + count - 1, CP_OTHER_PAGE);
    if (status != F2_OK)
        return status;
    const uint8_t *tail = v->scratch[CP_OTHER_PAGE];
    /* Both ends commit the version. Only the first contains the authoritative bitmap. */
    if (!valid_checkpoint_crc(v, tail) || le64(head) != le64(tail))
        return F2_BAD;
    return F2_OK;
}

static int valid_nid(const F2_VOLUME *v, uint32_t nid)
{
    return nid >= 3 && nid / NAT_PER_BLOCK(v) < v->nat_bytes * 8;
}

static int parse_sit_journal(F2_VOLUME *v, const uint8_t *journal)
{
    uint32_t count = le16(journal);
    if (count > (JOURNAL_SIZE(v) - 2) / SIT_JOURNAL_RECORD_SIZE ||
        count > sizeof(v->sit_journal) / sizeof(v->sit_journal[0]))
        return F2_BAD;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = journal + 2 + i * SIT_JOURNAL_RECORD_SIZE;
        uint32_t segment = le32(entry);
        if (segment >= main_segments(v) || !valid_sit_record(entry + 4))
            return F2_BAD;
        for (uint32_t j = 0; j < i; ++j) {
            if (v->sit_journal[j].segment == segment)
                return F2_BAD;
        }
        v->sit_journal[i].segment = segment;
        memcpy(v->sit_journal[i].record, entry + 4, SIT_RECORD_SIZE);
    }
    v->sit_journal_count = count;
    return F2_OK;
}

static int parse_data_segments(F2_VOLUME *v, const uint8_t *head, int compact,
    uint32_t summary_pages)
{
    uint32_t entries = 0;
    for (unsigned i = 0; i < DATA_SUMMARIES; ++i) {
        uint32_t segment = le32(head + CP_CUR_DATA_SEG + 4 * i);
        uint32_t next = le16(head + CP_CUR_DATA_OFF + 2 * i);
        uint8_t alloc = head[CP_ALLOC_TYPE + i];
        if (segment >= main_segments(v) || next >= BLOCKS_PER_SEGMENT ||
            (alloc != ALLOC_LFS && alloc != ALLOC_SSR))
            return F2_BAD;
        if (v->features & FEATURE_RO) {
            /* Only hot data and hot node are active. The unused fields
             * can repeat segment zero, but must still be in range. */
            uint32_t node_segment = le32(head + CP_CUR_NODE_SEG + 4 * i);
            if (node_segment >= main_segments(v) ||
                le16(head + CP_CUR_NODE_OFF + 2 * i) >= BLOCKS_PER_SEGMENT ||
                (i == 0 && node_segment == segment))
                return F2_BAD;
        } else {
            for (unsigned j = 0; j < i; ++j) {
                if (v->current_data[j].segment == segment)
                    return F2_BAD;
            }
        }
        /* LFS records the used prefix. SSR keeps summaries for every slot
         * because live blocks can precede and follow the next free slot. */
        uint32_t count = alloc == ALLOC_SSR ? BLOCKS_PER_SEGMENT : next;
        v->current_data[i].segment = segment;
        v->current_data[i].first_entry = entries;
        v->current_data[i].entry_count = count;
        entries += count;
    }
    if (compact) {
        uint32_t expected = entries <= COMPACT_FIRST_COUNT(v) ? 1u : 2u;
        if (entries > COMPACT_FIRST_COUNT(v) + COMPACT_REST_COUNT(v) || expected != summary_pages)
            return F2_BAD;
    }
    return F2_OK;
}

static int parse_checkpoint(F2_VOLUME *v, uint32_t address, unsigned slot)
{
    const uint8_t *head = v->scratch[slot];
    uint32_t flags = le32(head + CP_FLAGS);
    uint64_t users = le64(head + 8), valid = le64(head + 16);
    if (!valid || valid > users || users > v->main_end - v->main_blk)
        return F2_BAD;
    if ((flags & CP_INVALID) || ((flags & CP_ORPHANS) && (flags & CP_UNMOUNT)) ||
        ((v->features & FEATURE_RO) && !(flags & CP_UNMOUNT)))
        return F2_BAD;

    uint32_t summary = le32(head + CP_SUMMARY);
    uint32_t tail = le32(head + CP_BLOCKS) - 1;
    int compact = (flags & CP_COMPACT) != 0;
    if (summary <= v->payload || summary >= tail ||
        ((summary > v->payload + 1) != ((flags & CP_ORPHANS) != 0)))
        return F2_BAD;
    /* Ordinary sync checkpoints omit the three node summaries. */
    uint32_t nodes = (flags & (CP_UNMOUNT | CP_FASTBOOT)) ? NODE_SUMMARIES : 0;
    uint32_t summaries = tail - summary;
    if (compact ? (summaries <= nodes || summaries >= nodes + DATA_SUMMARIES)
                : summaries != nodes + DATA_SUMMARIES)
        return F2_BAD;
    int status = parse_data_segments(v, head, compact, summaries - nodes);
    if (status != F2_OK)
        return status;
    /* NAT bits are an optional cache at the end of the checkpoint segment.
     * We don't use them. The checkpoint pack must still leave them room. */
    uint32_t nat_bits_blocks = (4 * v->nat_bytes + 8 + v->block_size - 1) / v->block_size;
    if ((flags & CP_NAT_BITS) != 0 && tail + 1 + nat_bits_blocks > BLOCKS_PER_SEGMENT)
        return F2_BAD;

    uint32_t crc_offset = le32(head + CP_CRC);
    int large = (flags & CP_LARGE_NAT_BITMAP) != 0;
    if (le32(head + CP_SIT_BYTES) != v->sit_bytes || le32(head + CP_NAT_BYTES) != v->nat_bytes ||
        crc_offset != (large ? CP_BITMAP : v->block_size - 4))
        return F2_BAD;
    uint32_t pack_bytes = (1 + v->payload) * v->block_size;
    uint32_t nat_bitmap = CP_BITMAP;
    uint32_t sit_bitmap = CP_BITMAP;
    if (large) {
        nat_bitmap += 4;
        sit_bitmap = nat_bitmap + v->nat_bytes;
    } else if (v->payload != 0) {
        sit_bitmap = v->block_size;
    } else {
        nat_bitmap += v->sit_bytes;
    }
    uint32_t nat_limit = large ? pack_bytes : crc_offset;
    uint32_t sit_limit = large || v->payload != 0 ? pack_bytes : crc_offset;
    if ((uint64_t)nat_bitmap + v->nat_bytes > nat_limit ||
        (uint64_t)sit_bitmap + v->sit_bytes > sit_limit ||
        (main_segments(v) + SIT_PER_BLOCK(v) - 1) / SIT_PER_BLOCK(v) > v->sit_bytes * 8)
        return F2_BAD;

    status = load_page(v, address + summary, CP_OTHER_PAGE);
    if (status != F2_OK)
        return status;
    const uint8_t *page = v->scratch[CP_OTHER_PAGE];
    const uint8_t *journal = page + (compact ? 0 : SUMMARY_ENTRIES_SIZE(v));
    uint32_t count = le16(journal);
    if (count > (JOURNAL_SIZE(v) - 2) / JOURNAL_RECORD_SIZE ||
        count > sizeof(v->journal) / sizeof(v->journal[0]))
        return F2_BAD;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = journal + 2 + i * JOURNAL_RECORD_SIZE;
        uint32_t nid = le32(entry);
        uint32_t owner = le32(entry + 5);
        uint32_t block = le32(entry + 9);
        if (!valid_nid(v, nid) || (block != 0 && (!is_main(v, block) || !valid_nid(v, owner))))
            return F2_BAD;
        for (uint32_t j = 0; j < i; ++j) {
            if (v->journal[j].nid == nid)
                return F2_BAD;
        }
        v->journal[i].nid = nid;
        v->journal[i].owner = owner;
        v->journal[i].addr = block;
        v->journal[i].version = entry[4];
    }
    if (!compact) {
        /* Cold-data summary is third among the normal data summaries. */
        status = load_page(v, address + summary + DATA_SUMMARIES - 1, CP_OTHER_PAGE);
        if (status != F2_OK)
            return status;
    }
    status = parse_sit_journal(v, v->scratch[CP_OTHER_PAGE] + (compact ? JOURNAL_SIZE(v) : SUMMARY_ENTRIES_SIZE(v)));
    if (status != F2_OK)
        return status;

    v->checkpoint_block = address;
    v->free_blocks = users - valid;
    v->cp_flags = flags;
    v->cp_version = le64(head);
    v->summary_start = address + summary;
    v->nat_bitmap_start = nat_bitmap;
    v->sit_bitmap_start = sit_bitmap;
    v->journal_count = count;
    return F2_OK;
}

static int check_ro_allocation(F2_VOLUME *v, const uint8_t *head);
static int recover_view(F2_VOLUME *v, const uint8_t *head, F2_GROW grow, uint8_t *xattrs);

int f2_mount(F2_VOLUME *v, F2_READ_BLOCK read_block, void *context, uint64_t capacity,
             F2_RESERVE reserve, F2_SCRATCH *scratch, F2_GROW grow)
{
    crc_init();
    memset(v, 0, sizeof(*v));
    if (capacity < 2u * F2_BLOCK)
        return F2_NOT_F2FS;
    v->read_block = read_block;
    v->read_limit = F2_DEFAULT_READ_BLOCKS;
    v->reserve = reserve;
    v->context = context;
    v->bytes = capacity;
    v->scratch = scratch->page;

    /* Both superblocks occupy just the first 4 KiB of their own block.
     * Probe the backup at each supported stride without caching a short page. */
    static const uint32_t offsets[] = {0, F2_BLOCK, F2_MAX_BLOCK};
    int super_error = F2_NOT_F2FS;
    uint32_t other_super = 0;
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        if (offsets[i] + F2_BLOCK > capacity)
            break;
        int status = read_block(context, offsets[i] / F2_BLOCK, v->scratch[CP_OTHER_PAGE]);
        if (status == F2_OK)
            status = parse_super(v, v->scratch[CP_OTHER_PAGE] + SUPER_OFFSET, offsets[i]);
        if (status == F2_OK) {
            super_error = F2_OK;
            other_super = offsets[i] ? 0 : v->block_size / F2_BLOCK;
            break;
        }
        if (super_error == F2_NOT_F2FS || status == F2_UNSUPPORTED)
            super_error = status;
    }
    if (super_error != F2_OK)
        return super_error;

    uint32_t second = v->cp + BLOCKS_PER_SEGMENT;
    int first_status = checkpoint_copy(v, v->cp, CP_FIRST_PAGE);
    int second_status = checkpoint_copy(v, second, CP_SECOND_PAGE);
    if (first_status == F2_IO || second_status == F2_IO)
        return F2_IO;
    if (first_status != F2_OK && second_status != F2_OK)
        return F2_BAD;
    /* A small positive serial delta is newer, including uint64_t wrap. */
    uint64_t delta = le64(v->scratch[CP_SECOND_PAGE]) - le64(v->scratch[CP_FIRST_PAGE]);
    int use_second = first_status != F2_OK ||
        (second_status == F2_OK && delta != 0 && delta < (UINT64_C(1) << 63));
    int status = parse_checkpoint(v, use_second ? second : v->cp,
        use_second ? CP_SECOND_PAGE : CP_FIRST_PAGE);
    if (status != F2_OK)
        return status;
    if (v->features & FEATURE_RO) {
        status = check_ro_allocation(v, v->scratch[use_second ? CP_SECOND_PAGE : CP_FIRST_PAGE]);
    } else {
        status = recover_view(v, v->scratch[use_second ? CP_SECOND_PAGE : CP_FIRST_PAGE],
                              grow, scratch->xattrs);
    }
    if (status != F2_OK)
        return status;
    /* A lost feature bit must not turn a checksummed log into an
     * unchecked one. Only replay without inode CRCs when the other
     * superblock independently confirms the format and volume ID. */
    if (v->recovery.count && !(v->features & FEATURE_INODE_CHECKSUM)) {
        v->scratch_valid &= ~(1u << CP_OTHER_PAGE);
        status = read_block(context, other_super, v->scratch[CP_OTHER_PAGE]);
        if (status != F2_OK) return status;
        const uint8_t *s = v->scratch[CP_OTHER_PAGE] + SUPER_OFFSET;
        if (check_super_header(s) != F2_OK || le32(s + 2180) != v->features ||
            le32(s + 16) != (v->block_size == F2_BLOCK ? 12u : 14u) ||
            memcmp(s + 108, v->uuid, sizeof(v->uuid)))
            return F2_BAD;
    }
    status = f2_inode(v, 3, &v->root);
    if (status != F2_OK)
        return status;
    if (v->root.kind != F2_DIR)
        return F2_BAD;
    return v->root.unsupported ? F2_UNSUPPORTED : F2_OK;
}

static int checkpoint_nat(F2_VOLUME *v, uint32_t nid, uint32_t *ino, uint32_t *block, uint8_t *version)
{
    if (!valid_nid(v, nid))
        return F2_BAD;

    uint32_t address = 0, found_owner = 0;
    uint8_t nat_version = 0;
    int in_journal = 0;
    for (uint32_t i = 0; i < v->journal_count; ++i) {
        if (v->journal[i].nid == nid) {
            address = v->journal[i].addr;
            found_owner = v->journal[i].owner;
            nat_version = v->journal[i].version;
            in_journal = 1;
            break;
        }
    }
    if (!in_journal) {
        uint32_t index = nid / NAT_PER_BLOCK(v);
        int second;
        int status = bitmap_selects_second(v, v->nat_bitmap_start, index, NAT_BITMAP_PAGE, &second);
        if (status != F2_OK)
            return status;
        uint32_t nat = v->nat + (index / BLOCKS_PER_SEGMENT) * (2 * BLOCKS_PER_SEGMENT) +
            index % BLOCKS_PER_SEGMENT;
        if (second)
            nat += BLOCKS_PER_SEGMENT;
        status = load_page(v, nat, NAT_PAGE);
        if (status != F2_OK)
            return status;
        const uint8_t *entry = v->scratch[NAT_PAGE] + (nid % NAT_PER_BLOCK(v)) * NAT_RECORD_SIZE;
        nat_version = entry[0];
        found_owner = le32(entry + 1);
        address = le32(entry + 5);
    }
    *ino = found_owner;
    *block = address;
    *version = nat_version;
    return F2_OK;
}

/* The read-only view never commits a checkpoint. A clean checkpoint
 * can predate a remount that left matching nodes in the warm log. */
int f2_volume_dirty(const F2_VOLUME *v)
{
    return !(v->cp_flags & CP_UNMOUNT) || v->recovery.count != 0 || v->recovery.orphan_count != 0;
}

int f2_same_recovery(const F2_VOLUME *a, const F2_VOLUME *b)
{
    if (memcmp(&a->recovery, &b->recovery, sizeof(a->recovery)) != 0)
        return 0;
    if (a->recovery.count && memcmp(a->log, b->log, a->recovery.count * sizeof(*a->log)))
        return 0;
    if (a->recovery.run_count && memcmp(a->runs, b->runs, a->recovery.run_count * sizeof(*a->runs)))
        return 0;
    return !a->recovery.orphan_count ||
        memcmp(a->orphans, b->orphans, a->recovery.orphan_count * sizeof(uint32_t)) == 0;
}

static const F2_LOG_NODE *replacement(const F2_VOLUME *v, uint32_t ino)
{
    uint32_t lo = 0, hi = v->recovery.replacements;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const F2_LOG_NODE *r = &v->log[v->by_replaced[mid]];
        if (r->replaced == ino) return r;
        if (r->replaced < ino) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

static int checkpoint_orphan(const F2_VOLUME *v, uint32_t ino)
{
    uint32_t lo = 0, hi = v->recovery.orphan_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (v->orphans[mid] == ino) return 1;
        if (v->orphans[mid] < ino) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

static int is_orphan(const F2_VOLUME *v, uint32_t ino)
{
    return checkpoint_orphan(v, ino) || replacement(v, ino) != NULL;
}

static const F2_LOG_NODE *replayed(const F2_VOLUME *v, uint32_t nid)
{
    uint32_t lo = 0, hi = v->recovery.selected;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const F2_LOG_NODE *record = &v->log[v->by_nid[mid]];
        if (record->nid == nid) return record;
        if (record->nid < nid) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

/* A free slot at checkpoint time can only belong to the single validated
 * log record and address index that claimed it during replay. */
static uint32_t recovery_owner(const F2_VOLUME *v, uint32_t address)
{
    uint32_t lo = 0, hi = v->recovery.run_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const F2_DATA_RUN *run = &v->runs[v->by_block[mid]];
        if (address < run->first) hi = mid;
        else if (address > run->last) lo = mid + 1;
        else return run->owner + (address - run->first);
    }
    return 0;
}

static int valid_footer(const F2_VOLUME *v, const uint8_t *page, uint32_t nid,
                        uint32_t owner, uint32_t node_offset)
{
    const uint8_t *footer = page + NODE_FOOTER(v);
    return le32(footer) == nid && le32(footer + 4) == owner && le32(footer + 8) >> 3 == node_offset;
}

static int map_node(F2_VOLUME *v, uint32_t nid, uint32_t owner, uint32_t node_offset,
    unsigned slot, uint32_t *block, uint8_t *version)
{
    if (is_orphan(v, owner)) return F2_BAD;
    if (v->pending) {
        const uint8_t *page;
        uint32_t found;
        uint8_t current;
        int status = v->pending->node(v->pending->writer, nid, &found, &page, block, &current);
        if (status == F2_OK) {
            if (found != owner || !valid_footer(v, page, nid, owner, node_offset)) return F2_BAD;
            v->scratch_valid &= ~(1u << slot);
            v->mapped_nodes &= ~(1u << slot);
            memcpy(cache_page(v, slot), page, v->block_size);
            if (version) *version = current;
        }
        if (status != F2_END) return status;
    }
    /* The read path installs read_blocks only after mount. Keep the NAT
     * version with the verified page, never across replacement or replay.
     * A different logical path may still refer to the same nid. */
    uint32_t bit = 1u << slot;
    int reuse = version && v->read_blocks && !v->recovery.count && !v->recovery.orphan_count;
    if (reuse && (v->mapped_nodes & v->scratch_valid & bit) &&
        valid_footer(v, cache_page(v, slot), nid, owner, node_offset)) {
        *block = v->scratch_address[slot];
        *version = v->node_version[slot];
        return F2_OK;
    }
    uint32_t address, found_owner;
    uint8_t nat_version;
    int status;
    const F2_LOG_NODE *record = replayed(v, nid);
    if (record) {
        address = record->block;
        found_owner = record->ino;
        nat_version = record->version;
    } else {
        status = checkpoint_nat(v, nid, &found_owner, &address, &nat_version);
        if (status != F2_OK) return status;
        status = check_live_block(v, address, 1);
        if (status != F2_OK) return status;
    }
    if (found_owner != owner) return F2_BAD;
    status = load_page(v, address, slot);
    if (status != F2_OK)
        return status;
    if (record && crc32(SUPER_MAGIC, cache_page(v, slot), v->block_size) != record->crc)
        return F2_BAD;
    if (!valid_footer(v, cache_page(v, slot), nid, owner, node_offset))
        return F2_BAD;
    if (reuse) {
        v->node_version[slot] = nat_version;
        v->mapped_nodes |= bit;
    }
    *block = address;
    if (version)
        *version = nat_version;
    return F2_OK;
}

/* Compression rounds down only data address arrays. NID arrays and footer
 * offsets still use every slot, including in the double-indirect tree. */
static uint32_t direct_slots(const F2_VOLUME *v, const F2_NODE *node)
{
    return node->cluster_pages ? POINTERS(v) - POINTERS(v) % node->cluster_pages : POINTERS(v);
}

static uint64_t external_slots(const F2_VOLUME *v, uint32_t direct)
{
    return (uint64_t)direct * (2u + 2u * POINTERS(v) + POINTERS(v) * POINTERS(v));
}

/* Minimum on-disk i_blocks for a hole-free, uncompressed file. Each level
 * has two roots in the inode before it needs the next level. Count only
 * the nodes required to reach EOF, without reading any of them. */
static uint64_t dense_blocks(const F2_VOLUME *v, const F2_NODE *node, uint64_t pages)
{
    uint64_t blocks = 1 + pages + (node->xattr_nid != 0);
    if (pages <= node->addresses) return blocks;
    uint32_t slots = POINTERS(v);
    uint64_t direct = (pages - node->addresses + slots - 1) / slots;
    blocks += direct;
    if (direct > 2) {
        uint64_t indirect = (direct - 2 + slots - 1) / slots;
        blocks += indirect + (indirect > 2);
    }
    return blocks;
}

/* What only the caller knows about an inode: it has no name any more, or the
 * write engine has changed it and leaves its checksum to the commit. */
enum { INODE_ORPHAN = 1, INODE_CHANGED = 2 };

static int parse_inode(F2_VOLUME *v, uint32_t ino, uint32_t address, const uint8_t *p,
                       unsigned state, F2_NODE *out)
{
    F2_NODE node = {0};
    node.block = address;
    uint8_t flags = p[3];
    uint32_t xattr_nid = le32(p + 76);
    if (le64(p + 24) == 0 || xattr_nid == ino || (xattr_nid != 0 && !valid_nid(v, xattr_nid)))
        return F2_BAD;

    uint32_t extra = 0;
    if ((flags & INODE_FLAG_EXTRA) != 0) {
        extra = le16(p + INODE_ADDR_START);
        if (extra < INODE_MIN_EXTRA || extra > INODE_MAX_EXTRA || extra % 4 != 0 ||
            (v->features & FEATURE_EXTRA_ATTR) == 0)
            return F2_BAD;
    }
    if ((v->features & FEATURE_FLEX_XATTR) != 0 && extra == 0)
        return F2_BAD;
    if (!(state & INODE_CHANGED) && (v->features & FEATURE_INODE_CHECKSUM) != 0 && extra >= 12) {
        static const uint8_t zero[4] = {0};
        uint32_t crc = crc32(v->seed, p + NODE_FOOTER(v) + 4, 4);
        crc = crc32(crc, p + 68, 4);
        crc = crc32(crc, p, 368);
        crc = crc32(crc, zero, 4);
        crc = crc32(crc, p + 372, v->block_size - 372);
        if (crc != le32(p + 368))
            return F2_BAD;
    }

    node.mode = le16(p);
    node.uid = le32(p + 4);
    node.gid = le32(p + 8);
    switch (node.mode & 0xf000u) {
    case 0x8000u: node.kind = F2_FILE; break;
    case 0x4000u: node.kind = F2_DIR; break;
    case 0xa000u: node.kind = F2_SYMLINK; break;
    default: node.kind = F2_SPECIAL; break;
    }
    node.links = le32(p + 12);
    if ((node.links == 0) != ((state & INODE_ORPHAN) != 0) || (node.kind == F2_DIR && node.links == 1))
        return F2_BAD;
    node.unsupported = (p[2] & INODE_ADVICE_ENCRYPTED) != 0 ||
        node.kind == F2_SPECIAL;
    if (((flags & 4) != 0 && node.kind != F2_DIR) || ((flags & 2) != 0 && node.kind == F2_DIR))
        return F2_BAD;

    node.inline_data = (flags & 6) != 0;
    node.data_start = INODE_ADDR_START + extra + (node.inline_data ? 4u : 0u);
    uint32_t words = (INODE_NIDS(v) - node.data_start) / 4;
    uint32_t xattr_words;
    if ((v->features & FEATURE_FLEX_XATTR) != 0) {
        xattr_words = le16(p + INODE_ADDR_START + 2);
        if (xattr_words > INODE_MAX_XATTR_WORDS(v) ||
            ((flags & INODE_FLAG_INLINE_XATTR) != 0 && xattr_words < INODE_MIN_XATTR_WORDS))
            return F2_BAD;
    } else {
        xattr_words = (flags & 5) != 0 ? 50u : 0u;
    }
    if (xattr_words >= words)
        return F2_BAD;
    node.addresses = words - xattr_words;
    node.xattr_words = (flags & INODE_FLAG_INLINE_XATTR) != 0 ? xattr_words : 0;
    node.xattr_nid = xattr_nid;
    node.size = le64(p + 16);
    /* A directory can carry an inheritance flag without compressed data. */
    uint32_t attributes = le32(p + 80);
    if (attributes & INODE_CASEFOLD) {
        if (node.kind != F2_DIR || !(v->features & FEATURE_CASEFOLD))
            return F2_BAD;
        node.casefold = 1;
    }
    if (node.kind == F2_SYMLINK && (attributes & INODE_COMPRESS) != 0)
        node.unsupported = 1;
    if ((node.kind == F2_FILE || node.kind == F2_DIR) && (attributes & INODE_COMPRESS) != 0) {
        if (!(v->features & FEATURE_COMPRESSION) || extra < 36 ||
            (attributes & INODE_NOCOMPRESS) || (node.kind == F2_FILE && node.inline_data))
            return F2_BAD;
        if (le64(p + 384) >= le64(p + 24) || p[393] < 2 || p[393] > 8)
            return F2_BAD;
        /* Only regular files use compressed address geometry. A directory
         * can pass the policy to children but never rounds its own slots. */
        if (node.kind == F2_FILE) {
            uint8_t level = p[395];
            node.cluster_pages = 1u << p[393];
            node.addresses -= node.addresses % node.cluster_pages;
            if (p[392] == CODEC_LZ4 && (!level || (level >= 3 && level <= 16)))
                node.compression = MODE_LZ4;
            else if (p[392] == CODEC_ZSTD && level <= 22)
                node.compression = MODE_ZSTD;
            else if (p[392] == CODEC_LZO && !level)
                node.compression = MODE_LZO;
            else if (p[392] == CODEC_LZORLE && !level)
                node.compression = MODE_LZORLE;
            else
                node.unsupported = 1;
            if ((p[394] & ~1u) != 0)
                node.unsupported = 1;
            if (p[394] & 1u)
                node.compression |= MODE_CHECKSUM;
        }
    }
    node.verity = (p[2] & INODE_ADVICE_VERITY) != 0;
    if (node.verity && (!(v->features & FEATURE_VERITY) || node.kind != F2_FILE || node.inline_data))
        node.unsupported = 1;
    uint64_t max = (node.addresses + external_slots(v, direct_slots(v, &node))) * v->block_size;
    if (node.size > max || (node.inline_data && node.kind != F2_DIR && node.size > node.addresses * 4u))
        return F2_BAD;
    if (node.kind == F2_SYMLINK && !node.unsupported && (!node.size || node.size > F2_SYMLINK_MAX))
        return F2_BAD;

    /* F2FS has no sparse flag. Preallocation can hide a deficit, so also
     * inspect the inode's address slots. Only map_page locates data for a
     * range query. This path must not reuse the shared batch buffer for I/O. */
    if (node.kind == F2_FILE && !node.unsupported && !node.inline_data &&
        !node.cluster_pages && !node.verity) {
        uint64_t pages = (node.size + v->block_size - 1) / v->block_size;
        if (dense_blocks(v, &node, pages) > le64(p + 24))
            node.sparse = 1;
        if (!node.sparse && pages > node.addresses && !v->recovery.count) {
            /* A whole subtree may be absent even with reservations past
             * EOF. During replay individual leaves can replace a gap. */
            uint64_t remaining = pages - node.addresses, width = POINTERS(v);
            for (unsigned i = 0; i < 5; ++i) {
                if (!le32(p + INODE_NIDS(v) + 4 * i)) {
                    node.sparse = 1;
                    break;
                }
                if (remaining <= width) break;
                remaining -= width;
                if (i == 1 || i == 3) width *= POINTERS(v);
            }
        }
        for (uint32_t i = 0; !node.sparse && i < node.addresses && i < pages; ++i) {
            uint32_t block = le32(p + node.data_start + i * 4u);
            if (!block || block == UINT32_MAX) node.sparse = 1;
        }
    }

    node.ino = ino;
    node.atime = timestamp(p + 32, p + 56);
    node.ctime = timestamp(p + 40, p + 60);
    node.mtime = timestamp(p + 48, p + 64);
    node.birth = (v->features & FEATURE_INODE_CRTIME) && extra >= 24 ?
                 timestamp(p + 372, p + 380) : node.ctime;
    *out = node;
    return F2_OK;
}

static int is_changed_node(const F2_VOLUME *v, uint32_t nid)
{
    uint32_t owner, block;
    const uint8_t *page;
    uint8_t version;
    return v->pending && v->pending->node(v->pending->writer, nid, &owner, &page, &block, &version) == F2_OK;
}

int f2_inode(F2_VOLUME *v, uint32_t ino, F2_NODE *out)
{
    uint32_t address;
    int status = map_node(v, ino, ino, 0, INODE_PAGE, &address, NULL);
    if (status != F2_OK) return status;
    return parse_inode(v, ino, address, v->scratch[INODE_PAGE], is_changed_node(v, ino) ? INODE_CHANGED : 0, out);
}

/* Only follow consecutive inode mappings on the requested NAT page and
 * in the same live node segment. checkpoint_nat honors journal overrides.
 * The requested mapping has already brought both tables into scratch. */
static int adjacent_inode(F2_VOLUME *v, uint32_t ino, uint32_t address)
{
    uint32_t owner, block;
    uint8_t version;
    return checkpoint_nat(v, ino, &owner, &block, &version) == F2_OK &&
        owner == ino && block == address && check_live_block(v, block, 1) == F2_OK;
}

static int empty_inode_ea(const F2_VOLUME *v, const uint8_t *page, const F2_NODE *node)
{
    if (node->xattr_nid) return 0;
    uint32_t bytes = node->xattr_words * 4u;
    if (bytes && bytes < XATTR_HEADER_SIZE) return 0;
    for (uint32_t i = INODE_NIDS(v) - bytes; i < INODE_NIDS(v); ++i)
        if (page[i]) return 0;
    return 1;
}

static void emit_inode(const F2_VOLUME *v, const uint8_t *page, const F2_NODE *node,
                       F2_STORE_INODE store, void *context)
{
    /* parse_inode has checked the payload against the address area,
     * excluding the inline xattrs, node IDs and footer. */
    const uint8_t *bytes = NULL;
    F2_DIRECT direct = {0};
    const F2_DIRECT *mapping = NULL;
    if (node->kind == F2_FILE && node->size && !node->unsupported &&
        !node->verity && !node->cluster_pages && !node->compression) {
        if (node->inline_data) {
            bytes = page + node->data_start;
        } else {
            for (uint32_t i = 0; i < F2_DIRECT_COUNT && i < node->addresses; ++i)
                direct.block[i] = le32(page + node->data_start + 4u * i);
            mapping = &direct;
        }
    }
    store(context, node, empty_inode_ea(v, page, node), bytes, mapping);
}

int f2_list_inode(F2_VOLUME *v, uint32_t ino, F2_NODE *out, F2_STORE_INODE store, void *context)
{
    int status = f2_inode(v, ino, out);
    if (status == F2_OK && store && !v->recovery.count && !v->recovery.orphan_count)
        emit_inode(v, v->scratch[INODE_PAGE], out, store, context);
    return status;
}

int f2_inode_batch(F2_VOLUME *v, uint32_t ino, uint8_t *buffer, uint32_t units,
                   F2_STORE_INODE store, void *context)
{
    if (!v->read_blocks || !buffer || !store || v->recovery.count || v->recovery.orphan_count || v->pending)
        return F2_END;
    uint32_t stride = v->block_size / F2_BLOCK;
    if (units > v->read_limit) units = v->read_limit;
    uint32_t width = F2_INODE_GROUP;
    while (width > 1 && width * stride > units) width /= 2;
    if (width == 1) return F2_END;
    for (uint32_t i = 0; i < v->journal_count; ++i)
        if (v->journal[i].nid == ino) return F2_END;

    uint32_t owner, block;
    uint8_t version;
    int status = checkpoint_nat(v, ino, &owner, &block, &version);
    if (status != F2_OK) return status;
    if (owner != ino) return F2_BAD;
    status = check_live_block(v, block, 1);
    if (status != F2_OK) return status;

    uint32_t left = 0, right = 0, pos = ino % width;
    uint32_t nat = ino % NAT_PER_BLOCK(v);
    uint32_t offset = (block - v->main_blk) % BLOCKS_PER_SEGMENT;
    while (left < pos && left < nat && left < offset &&
           adjacent_inode(v, ino - left - 1, block - left - 1)) ++left;
    while (pos + right + 1 < width && nat + right + 1 < NAT_PER_BLOCK(v) &&
           offset + right + 1 < BLOCKS_PER_SEGMENT &&
           adjacent_inode(v, ino + right + 1, block + right + 1)) ++right;
    uint32_t count = left + 1 + right;
    if (count == 1) return F2_END;
    if (v->read_blocks(v->context, (uint64_t)(block - left) * stride, count * stride, buffer) != F2_OK)
        return F2_BATCH_IO;

    /* No further reads while using the shared transfer buffer. Validate the
     * demand page first. A malformed neighbor cannot poison a later lookup. */
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index = (left + i) % count;
        uint32_t nid = ino - left + index;
        const uint8_t *page = buffer + index * v->block_size;
        F2_NODE node;
        if (!valid_footer(v, page, nid, nid, 0) ||
            parse_inode(v, nid, block - left + index, page, 0, &node) != F2_OK) {
            if (!i) return F2_BAD;
            continue;
        }
        emit_inode(v, page, &node, store, context);
    }
    return F2_OK;
}

/* mkfs -O ro has no SSA. Even current summary entries can contain stale
 * bytes after sload. Collect the live data bits from SIT once, then consume
 * each exactly once while following the address trees of all live inodes. */
typedef struct {
    uint8_t *data;
    uint32_t nodes_left, inodes_left, data_left;
} RO_MAP;

static int ro_claim_data(F2_VOLUME *v, RO_MAP *map, const uint8_t *p, uint32_t count,
                         uint32_t cluster_pages)
{
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t block = le32(p + i * 4);
        if (!block || block == UINT32_MAX)
            continue;
        if (block == COMPRESS_ADDR && cluster_pages && i % cluster_pages == 0)
            continue;
        if (!is_main(v, block))
            return F2_BAD;
        uint32_t bit = block - v->main_blk;
        if (!msb_bit(map->data, bit) || !map->data_left)
            return F2_BAD;
        map->data[bit / 8] &= (uint8_t)~(0x80u >> (bit % 8));
        --map->data_left;
    }
    return F2_OK;
}

/* A node cannot be used twice: NAT fixes its physical location and the
 * footer fixes its unique owner and tree offset. No recursive kernel calls.
 * Each level keeps its own page, just as in address_for_page(). */
static int ro_claim_tree(F2_VOLUME *v, RO_MAP *map, const F2_NODE *inode,
                         uint32_t nid, uint32_t offset, unsigned depth)
{
    static const unsigned slots[] = { NODE_PAGE, CP_FIRST_PAGE, CP_SECOND_PAGE };
    enum { levels = sizeof(slots) / sizeof(slots[0]) };
    struct { uint32_t offset, next; } path[levels];
    if (depth >= levels)
        return F2_BAD;
    unsigned level = depth;
    for (;;) {
        uint32_t address;
        if (!map->nodes_left)
            return F2_BAD;
        int status = map_node(v, nid, inode->ino, offset, slots[level], &address, NULL);
        if (status != F2_OK)
            return status;
        --map->nodes_left;
        if (level == 0) {
            status = ro_claim_data(v, map, v->scratch[slots[0]], direct_slots(v, inode),
                                   inode->cluster_pages);
            if (status != F2_OK)
                return status;
            ++level;
        } else {
            path[level].offset = offset;
            path[level].next = 0;
        }
        while (level <= depth) {
            if (path[level].next == POINTERS(v)) {
                ++level;
                continue;
            }
            uint32_t index = path[level].next++;
            nid = le32(v->scratch[slots[level]] + index * 4);
            if (nid) {
                offset = path[level].offset + 1 + index * (level == 2 ? POINTERS(v) + 1 : 1);
                --level;
                break;
            }
        }
        if (level > depth)
            return F2_OK;
    }
}

static int ro_claim_inode(F2_VOLUME *v, RO_MAP *map, uint32_t ino, uint32_t address)
{
    const uint32_t offsets[] = { 1, 2, 3, 4 + POINTERS(v), 5 + 2 * POINTERS(v) };
    F2_NODE inode;
    int status = f2_inode(v, ino, &inode);
    if (status != F2_OK)
        return status;
    if (inode.block != address || !map->nodes_left || !map->inodes_left)
        return F2_BAD;
    --map->nodes_left;
    --map->inodes_left;
    if (inode.xattr_nid) {
        uint32_t block;
        if (!map->nodes_left)
            return F2_BAD;
        status = map_node(v, inode.xattr_nid, ino, XATTR_NODE_OFFSET, NODE_PAGE, &block, NULL);
        if (status != F2_OK)
            return status;
        --map->nodes_left;
    }
    if (inode.inline_data || inode.kind == F2_SPECIAL)
        return F2_OK;
    const uint8_t *raw = v->scratch[INODE_PAGE];
    status = ro_claim_data(v, map, raw + inode.data_start, inode.addresses, inode.cluster_pages);
    if (status != F2_OK)
        return status;
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t nid = le32(raw + INODE_NIDS(v) + i * 4);
        if (!nid)
            continue;
        status = ro_claim_tree(v, map, &inode, nid, offsets[i], i / 2);
        if (status != F2_OK)
            return status;
    }
    return F2_OK;
}

/* Only the two active logs have meaningful allocation cursors. SSR can
 * have live blocks beyond the next free slot, whereas LFS cannot. */
static int ro_free_cursor(const uint8_t *entry, uint32_t next, uint8_t alloc)
{
    if (alloc != ALLOC_LFS && alloc != ALLOC_SSR)
        return 0;
    uint32_t end = alloc == ALLOC_SSR ? next + 1 : BLOCKS_PER_SEGMENT;
    for (uint32_t i = next; i < end; ++i)
        if (msb_bit(entry + 2, i))
            return 0;
    return 1;
}

static int check_ro_allocation(F2_VOLUME *v, const uint8_t *head)
{
    uint32_t segments = main_segments(v);
    uint64_t valid = le64(head + 16);
    RO_MAP map = {0};
    map.nodes_left = le32(head + 144);
    map.inodes_left = le32(head + 148);
    if (!map.inodes_left || map.inodes_left > map.nodes_left || map.nodes_left > valid)
        return F2_BAD;
    if (segments > RO_MAP_LIMIT / SIT_MAP_BYTES)
        return F2_UNSUPPORTED;
    map.data = v->reserve ? v->reserve(v->context, F2_WORK_MAIN, segments * SIT_MAP_BYTES) : NULL;
    if (!map.data)
        return F2_NO_MEMORY;
    uint32_t nodes = 0;
    for (uint32_t s = 0; s < segments; ++s) {
        const uint8_t *entry;
        int status = sit_record(v, s, &entry);
        if (status != F2_OK)
            return status;
        if (s == le32(head + CP_CUR_DATA_SEG) &&
            !ro_free_cursor(entry, le16(head + CP_CUR_DATA_OFF), head[CP_ALLOC_TYPE]))
            return F2_BAD;
        if (s == le32(head + CP_CUR_NODE_SEG) &&
            !ro_free_cursor(entry, le16(head + CP_CUR_NODE_OFF), head[CP_ALLOC_TYPE + DATA_SUMMARIES]))
            return F2_BAD;
        uint8_t *bits = map.data + s * SIT_MAP_BYTES;
        uint32_t count = le16(entry) & SIT_COUNT_MASK;
        if ((le16(entry) >> SIT_TYPE_SHIFT) < DATA_SUMMARIES) {
            memcpy(bits, entry + 2, SIT_MAP_BYTES);
            map.data_left += count;
        } else {
            memset(bits, 0, SIT_MAP_BYTES);
            nodes += count;
        }
    }
    if (nodes != map.nodes_left || nodes + map.data_left != valid)
        return F2_BAD;

    /* Read all checkpoint fields above before reusing the CP scratch pages. */
    for (uint32_t s = 0; s < segments; ++s) {
        const uint8_t *entry;
        int status = sit_record(v, s, &entry);
        if (status != F2_OK)
            return status;
        if ((le16(entry) >> SIT_TYPE_SHIFT) < DATA_SUMMARIES || !(le16(entry) & SIT_COUNT_MASK))
            continue;
        uint8_t bits[SIT_MAP_BYTES];
        memcpy(bits, entry + 2, sizeof(bits));
        for (uint32_t i = 0; i < BLOCKS_PER_SEGMENT; ++i) {
            if (!msb_bit(bits, i))
                continue;
            uint32_t address = v->main_blk + s * BLOCKS_PER_SEGMENT + i;
            status = load_page(v, address, INODE_PAGE);
            if (status != F2_OK)
                return status;
            const uint8_t *footer = v->scratch[INODE_PAGE] + NODE_FOOTER(v);
            if (le32(footer) == le32(footer + 4)) {
                status = ro_claim_inode(v, &map, le32(footer), address);
                if (status != F2_OK)
                    return status;
            }
        }
    }
    return map.inodes_left || map.nodes_left || map.data_left ? F2_BAD : F2_OK;
}

static uint32_t xattr_entry_size(const uint8_t *entry)
{
    uint32_t payload = (uint32_t)entry[1] + le16(entry + 2);
    return (XATTR_ENTRY_HEADER_SIZE + payload + 3u) & ~3u;
}

/* When the last record exactly fills the region the implied terminator
 * follows the last on-disk byte. All other positions are 4-byte aligned. */
static int check_xattrs(const uint8_t *entries, uint32_t size, uint32_t *used)
{
    uint32_t pos = 0;
    while (pos < size) {
        const uint8_t *entry = entries + pos;
        if (le32(entry) == 0)
            break;
        uint32_t length = xattr_entry_size(entry);
        if (entry[0] == 0 || length > size - pos)
            return F2_BAD;
        for (uint32_t i = 0; i < entry[1]; ++i)
            if (!entry[XATTR_ENTRY_HEADER_SIZE + i])
                return F2_BAD;
        for (uint32_t prior = 0; prior < pos;) {
            const uint8_t *other = entries + prior;
            if (other[0] == entry[0] && other[1] == entry[1] &&
                memcmp(other + XATTR_ENTRY_HEADER_SIZE, entry + XATTR_ENTRY_HEADER_SIZE, entry[1]) == 0)
                return F2_BAD;
            prior += xattr_entry_size(other);
        }
        pos += length;
    }
    *used = pos;
    return F2_OK;
}

int f2_xattrs(F2_VOLUME *v, const F2_NODE *node, uint8_t *storage, uint32_t capacity, uint32_t *used)
{
    *used = 0;
    if (!node->xattr_words && !node->xattr_nid)
        return F2_OK;
    if (node->xattr_words > INODE_MAX_XATTR_WORDS(v))
        return F2_BAD;
    uint32_t inline_bytes = node->xattr_words * 4u;
    uint32_t size = inline_bytes + (node->xattr_nid ? NODE_FOOTER(v) : 0u);
    if (!storage || capacity < size)
        return F2_NO_MEMORY;
    if (size < XATTR_HEADER_SIZE)
        return F2_BAD;

    F2_NODE current;
    int status = f2_inode(v, node->ino, &current);
    if (status != F2_OK)
        return status;
    if (current.block != node->block || current.xattr_nid != node->xattr_nid ||
        current.xattr_words != node->xattr_words)
        return F2_BAD;
    if (inline_bytes)
        memcpy(storage, v->scratch[INODE_PAGE] + INODE_NIDS(v) - inline_bytes, inline_bytes);
    if (node->xattr_nid) {
        uint32_t address;
        status = map_node(v, node->xattr_nid, node->ino, XATTR_NODE_OFFSET, NODE_PAGE, &address, NULL);
        if (status != F2_OK)
            return status;
        memcpy(storage + inline_bytes, v->scratch[NODE_PAGE], NODE_FOOTER(v));
    }

    if (le32(storage) != XATTR_MAGIC) {
        /* A freshly allocated inline region can still be entirely zero. */
        if (node->xattr_nid)
            return F2_BAD;
        for (uint32_t i = 0; i < size; ++i)
            if (storage[i] != 0)
                return F2_BAD;
        return F2_OK;
    }
    uint32_t refs = le32(storage + 4);
    if (!refs || refs > XATTR_MAX_REFS)
        return F2_BAD;

    status = check_xattrs(storage + XATTR_HEADER_SIZE, size - XATTR_HEADER_SIZE, used);
    if (status == F2_OK) memmove(storage, storage + XATTR_HEADER_SIZE, *used);
    return status;
}

/* One traversal belongs to one inode and one serialized read or directory
 * query. Each depth owns a distinct scratch page for the duration of that
 * call. A zero nid cannot match a mapped node. */
typedef struct {
    uint32_t nid, offset;
    uint8_t version, slot;
} F2_PATH_NODE;

/* Fsync writes leaves, not the new intermediate index pages. A leaf
 * validated at mount can supply a path missing from the checkpoint. */
static uint32_t log_path_start(const F2_VOLUME *v, uint32_t ino, uint32_t offset)
{
    uint32_t lo = 0, hi = v->recovery.selected;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const F2_LOG_NODE *r = &v->log[v->by_path[mid]];
        if (r->ino < ino || (r->ino == ino && (r->flags >> 3) < offset)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static uint32_t missing_leaf(const F2_VOLUME *v, uint32_t ino, uint32_t offset)
{
    uint32_t i = log_path_start(v, ino, offset);
    if (i < v->recovery.selected) {
        const F2_LOG_NODE *r = &v->log[v->by_path[i]];
        if (r->created && r->ino == ino && (r->flags >> 3) == offset)
            return r->nid;
    }
    return 0;
}

/* Listing a directory alternates between its inode and each child's inode.
 * Keep the parent available without displacing the child's inline data. */
static unsigned inode_slot(const F2_NODE *node)
{
    return node->kind == F2_DIR ? DIRECTORY_PAGE : INODE_PAGE;
}

/* Both fresh and listed addresses must pass the same per-block checks. */
static int validate_data_block(F2_VOLUME *v, const F2_NODE *node, uint32_t parent_nid,
    uint32_t parent_offset, uint8_t parent_version, uint64_t page_index,
    uint32_t block, uint32_t *address)
{
    if (block == UINT32_MAX)
        block = 0; /* Allocated but unwritten, equivalent to a hole. */
    if (block == COMPRESS_ADDR) {
        if (node->kind != F2_FILE || !node->cluster_pages || page_index % node->cluster_pages != 0)
            return F2_BAD;
        *address = block;
        return F2_OK;
    }
    if (block != 0) {
        uint32_t claim = recovery_owner(v, block);
        if (claim) {
            const F2_LOG_NODE *r = &v->log[(claim >> 16) - 1];
            if (r->nid != parent_nid || r->ino != node->ino ||
                (claim & 0xffffu) != parent_offset || r->version != parent_version)
                return F2_BAD;
            *address = block;
            return F2_OK;
        }
        int status = v->pending ? v->pending->data(v->pending->writer, v, block, parent_nid, parent_version,
                                                   parent_offset) : check_live_block(v, block, 0);
        if (status != F2_OK)
            return status;
        if (!v->pending && !(v->features & FEATURE_RO)) {
            status = check_data_owner(v, block, parent_nid, parent_offset, parent_version);
            if (status != F2_OK)
                return status;
        }
    }
    *address = block;
    return F2_OK;
}

static int map_page(F2_VOLUME *v, const F2_NODE *node, uint8_t inode_version,
    F2_PATH_NODE cached[3], uint64_t page_index, uint32_t *address, uint64_t *span, uint64_t *prefix)
{
    /* The checkpoint comparison buffers are free after mount. Cache each level
     * separately so sequential reads don't keep reloading parent nodes. */
    const uint8_t *inode = v->scratch[inode_slot(node)];
    uint32_t block, parent_nid = node->ino, parent_offset;
    uint8_t parent_version = inode_version;
    if (page_index < node->addresses) {
        parent_offset = (uint32_t)page_index;
        block = le32(inode + node->data_start + 4 * parent_offset);
    } else {
        uint64_t index = page_index - node->addresses;
        uint32_t direct = direct_slots(v, node);
        uint64_t indirect = (uint64_t)direct * POINTERS(v);
        if (index >= external_slots(v, direct))
            return F2_BAD;
        uint32_t slot, depth;
        uint32_t path[3], offsets[3];
        if (index < 2 * direct) {
            slot = (uint32_t)index / direct;
            depth = 1;
            offsets[0] = slot + 1;
        } else if ((index -= 2 * direct) < 2 * indirect) {
            slot = 2 + (uint32_t)(index / indirect);
            depth = 2;
            path[0] = (uint32_t)(index / direct) % POINTERS(v);
            offsets[0] = 3 + (slot - 2) * (POINTERS(v) + 1);
            offsets[1] = offsets[0] + 1 + path[0];
        } else {
            index -= 2 * indirect;
            slot = 4;
            depth = 3;
            path[0] = (uint32_t)(index / indirect);
            path[1] = (uint32_t)(index / direct) % POINTERS(v);
            offsets[0] = 5 + 2 * POINTERS(v);
            offsets[1] = offsets[0] + 1 + path[0] * (POINTERS(v) + 1);
            offsets[2] = offsets[1] + 1 + path[1];
        }
        path[depth - 1] = (uint32_t)(index % direct);
        parent_offset = path[depth - 1];
        block = le32(inode + INODE_NIDS(v) + 4 * slot);
        if (block && depth > 1 && v->recovery.count) {
            const F2_LOG_NODE *root = replayed(v, node->ino);
            if (root && (root->new_roots & (1u << slot))) block = 0;
        }
        for (uint32_t i = 0; i < depth; ++i) {
            if (!block) {
                /* A missing node covers the remainder of its subtree.
                 * Recovery may supply individual leaves below that gap. */
                if (span || prefix) {
                    uint64_t width = direct;
                    if (!v->recovery.count)
                        for (uint32_t j = i + 1; j < depth; ++j) width *= POINTERS(v);
                    if (span) *span = width - index % width;
                    if (prefix) *prefix = 1 + index % width;
                }
                if (depth == 1 || !v->recovery.count) break;
                i = depth - 1;
                if (!cached[i].nid && cached[i].offset == offsets[i]) break;
                block = missing_leaf(v, node->ino, offsets[i]);
                if (!block) {
                    cached[i].nid = 0;
                    cached[i].offset = offsets[i];
                    break;
                }
                if (span) *span = 1;
                if (prefix) *prefix = 1;
            }
            if (v->recovery.count && depth > 1 && i == depth - 1) {
                /* The checkpoint may still name a leaf that went away with
                 * the end of the file, and that another one has replaced. */
                const F2_LOG_NODE *root = replayed(v, node->ino);
                uint32_t leaf = missing_leaf(v, node->ino, offsets[i]);
                if (leaf) block = leaf;
                else if (root && page_index - path[i] >= root->cut) block = 0;
                if (!block) {
                    if (span) *span = direct - path[i];
                    if (prefix) *prefix = 1 + path[i];
                    break;
                }
            }
            parent_nid = block;
            /* Avoid alternating between NAT and SIT pages for every 4 KiB.
             * Reuse only a fully validated node at the same logical offset.
             * Every data block still goes through the live and owner checks. */
            if (cached[i].nid != parent_nid || cached[i].offset != offsets[i]) {
                uint32_t address_node;
                unsigned node_slot = cache_slot(v, i + 1, parent_nid);
                int status = map_node(v, parent_nid, node->ino, offsets[i], node_slot,
                    &address_node, &parent_version);
                if (status != F2_OK)
                    return status;
                cached[i].nid = parent_nid;
                cached[i].offset = offsets[i];
                cached[i].version = parent_version;
                cached[i].slot = (uint8_t)node_slot;
            } else {
                parent_version = cached[i].version;
            }
            block = le32(cache_page(v, cached[i].slot) + 4 * path[i]);
        }
    }
    return validate_data_block(v, node, parent_nid, parent_offset, parent_version,
                               page_index, block, address);
}

static int address_for_page(F2_VOLUME *v, const F2_NODE *node, uint8_t inode_version,
    F2_PATH_NODE cached[3], uint64_t page_index, uint32_t *address)
{
    return map_page(v, node, inode_version, cached, page_index, address, NULL, NULL);
}

static uint32_t blocks_in(const F2_VOLUME *v, uint32_t limit)
{
    if (limit > F2_MAX_READ_BLOCKS) limit = F2_MAX_READ_BLOCKS;
    return v->read_blocks ? limit / (v->block_size / F2_BLOCK) : 1;
}

static uint32_t run_limit(const F2_VOLUME *v)
{
    return blocks_in(v, v->read_limit);
}

/* The full address list has passed allocation and ownership checks.
 * Keep physical gaps, transfer limits and cancellation as boundaries. */
static int read_packed(F2_VOLUME *v, uint8_t *out, uint32_t count, const volatile uint8_t *cancel)
{
    uint32_t units = v->block_size / F2_BLOCK;
    uint32_t limit = run_limit(v);
    for (uint32_t i = 0; i < count;) {
        if (cancel && *cancel) return F2_CANCELLED;
        uint32_t first = v->data_blocks[i];
        uint32_t run = 1;
        while (run < limit && run < count - i &&
               (uint64_t)first + run == v->data_blocks[i + run])
            ++run;
        if (run == 1) {
            int status = read_fs_block(v, first, out);
            if (status != F2_OK) return status;
        } else if (v->read_blocks(v->context, (uint64_t)first * units, run * units, out) != F2_OK) {
            return F2_IO;
        }
        out += run * v->block_size;
        i += run;
    }
    return F2_OK;
}

/* The first slot is a compression marker. The remaining slots contain
 * a nonempty run of payload blocks followed by optional reservations.
 * Size queries and reads must agree even when reservations are released. */
static int map_packed(F2_VOLUME *v, const F2_NODE *node, uint8_t version, F2_PATH_NODE cached[3],
    uint64_t first, const volatile uint8_t *cancel, uint32_t *count)
{
    uint32_t blocks = 0;
    for (uint32_t i = 1; i < node->cluster_pages; ++i) {
        if (cancel && *cancel) return F2_CANCELLED;
        uint32_t address;
        int status = address_for_page(v, node, version, cached, first + i, &address);
        if (status != F2_OK) return status;
        if (!address) continue;
        if (blocks != i - 1u) return F2_BAD;
        v->data_blocks[blocks++] = address;
    }
    if (!blocks) return F2_BAD;
    *count = blocks;
    return F2_OK;
}

/* Cache a complete decode only. A verity reader must still authenticate
 * the logical bytes before returning them, including on a cache hit. */
static int read_cluster(F2_VOLUME *v, const F2_NODE *node, uint8_t version, F2_PATH_NODE cached[3],
    uint64_t first, const volatile uint8_t *cancel, const uint8_t **decoded)
{
    uint32_t pages = node->cluster_pages;
    if (pages < 4 || pages > F2_MAX_CLUSTER_PAGES)
        return F2_BAD;
    int same_file = v->decoded && v->decoded_ino == node->ino && v->decoded_block == node->block &&
        v->decoded_pages == pages && v->decoded_mode == node->compression;
    if (same_file && v->decoded_first == first) {
        *decoded = v->decoded;
        return F2_OK;
    }
    int keep = same_file && !node->verity && v->read_blocks && v->block_size == F2_BLOCK &&
        !v->recovery.count && !v->recovery.orphan_count;
    if (keep && v->previous && v->previous_first == first) {
        *decoded = v->previous;
        return F2_OK;
    }
    uint32_t count;
    int status = map_packed(v, node, version, cached, first, cancel, &count);
    if (status != F2_OK) return status;

    /* No on-disk compressed length participates in the allocation. Charge
     * only the occupied input blocks, output cluster and optional decoder. */
    uint32_t output_size = pages * v->block_size;
    uint32_t input_size = count * v->block_size;
    uint32_t buffers = input_size + output_size;
    uint32_t context_size = (node->compression & MODE_ZSTD) ? f2_zstd_workspace_size() : 0;
    if (!v->reserve || ((node->compression & MODE_ZSTD) && !v->decode_zstd))
        return F2_UNSUPPORTED;
    if (buffers > F2_WORKSPACE_LIMIT || context_size > F2_WORKSPACE_LIMIT - buffers)
        return F2_NO_MEMORY;
    /* A backward seek can preserve the prior result in the idle proof
     * buffer. Forward scans, including mixed storage, need no copy.
     * Reserve it before the main slot, which owns the old plaintext. */
    const uint8_t *prior = v->decoded;
    v->decoded = NULL; /* either reservation may invalidate the cache */
    uint8_t *saved = NULL;
    if (keep && first < v->decoded_first) {
        saved = v->reserve(v->context, F2_WORK_PROOF, output_size);
        if (saved) memcpy(saved, prior, output_size);
    }
    uint8_t *packed = v->reserve(v->context, F2_WORK_MAIN, buffers + context_size);
    if (!packed && !node->verity && v->block_size == F2_BLOCK && v->read_blocks) {
        /* Optional storage must never prevent the required decode. */
        v->reserve(v->context, F2_WORK_PROOF, 0);
        v->previous = NULL;
        saved = NULL;
        packed = v->reserve(v->context, F2_WORK_MAIN, buffers + context_size);
    }
    if (!packed)
        return F2_NO_MEMORY;
    uint8_t *plain = packed + input_size;
    status = read_packed(v, packed, count, cancel);
    if (status != F2_OK) return status;
    if (cancel && *cancel)
        return F2_CANCELLED;

    uint32_t length = le32(packed);
    if (!length || length > input_size - CLUSTER_HEADER ||
        length + CLUSTER_HEADER <= input_size - v->block_size)
        return F2_BAD;
    for (uint32_t i = 8; i < CLUSTER_HEADER; i += 4) {
        if (le32(packed + i) != 0)
            return F2_UNSUPPORTED;
    }
    uint32_t checksum = (node->compression & MODE_CHECKSUM) ?
        crc32(SUPER_MAGIC, packed + CLUSTER_HEADER, length) : 0;
    if (le32(packed + 4) != checksum)
        return F2_BAD;
    if (cancel && *cancel)
        return F2_CANCELLED;
    int valid;
    if (node->compression & MODE_ZSTD)
        valid = v->decode_zstd(packed + CLUSTER_HEADER, length, plain, output_size,
            packed + buffers, context_size);
    else if (node->compression & (MODE_LZO | MODE_LZORLE))
        valid = f2_lzo_decode(packed + CLUSTER_HEADER, length, plain, output_size);
    else
        valid = f2_lz4_decode(packed + CLUSTER_HEADER, length, plain, output_size);
    if (valid != 1)
        return valid < 0 ? F2_NO_MEMORY : F2_BAD;
    if (cancel && *cancel)
        return F2_CANCELLED;
    v->previous = saved;
    v->previous_first = v->decoded_first;
    v->decoded_ino = node->ino;
    v->decoded_block = node->block;
    v->decoded_first = first;
    v->decoded_pages = pages;
    v->decoded_mode = node->compression;
    v->decoded = plain;
    *decoded = plain;
    return F2_OK;
}

/* Data, Merkle trees and descriptors use the same cluster mapping. Look
 * at the first slot before interpreting a later slot as a physical page.
 * Return either the whole decoded cluster or the requested plain block. */
static int resolve_page(F2_VOLUME *v, const F2_NODE *node, uint8_t version, F2_PATH_NODE path[3],
                        uint64_t page, const volatile uint8_t *cancel,
                        uint32_t *block, const uint8_t **decoded)
{
    *decoded = NULL;
    uint64_t first = node->cluster_pages ? page - page % node->cluster_pages : page;
    int status = address_for_page(v, node, version, path, first, block);
    if (status != F2_OK)
        return status;
    if (*block == COMPRESS_ADDR)
        return read_cluster(v, node, version, path, first, cancel, decoded);
    if (first != page)
        return address_for_page(v, node, version, path, page, block);
    return F2_OK;
}

static int load_inode_page(F2_VOLUME *v, const F2_NODE *node, uint8_t *version)
{
    uint32_t pages = node->cluster_pages;
    if (pages) {
        uint32_t codec = node->compression & ~MODE_CHECKSUM;
        if (pages < 4 || pages > F2_MAX_CLUSTER_PAGES || (pages & (pages - 1u)) ||
            node->kind != F2_FILE || node->inline_data || node->addresses % pages != 0 ||
            (codec != MODE_LZ4 && codec != MODE_ZSTD && codec != MODE_LZO && codec != MODE_LZORLE))
            return F2_BAD;
    }
    /* A new inode has no block before the next checkpoint. */
    if ((!is_main(v, node->block) && (node->block || !v->pending)) || node->data_start < INODE_ADDR_START ||
        node->data_start > INODE_NIDS(v) || (!pages && !node->addresses) ||
        node->addresses > (INODE_NIDS(v) - node->data_start) / 4)
        return F2_BAD;
    uint32_t address;
    int status = map_node(v, node->ino, node->ino, 0, inode_slot(node), &address, version);
    if (status != F2_OK)
        return status;
    return address == node->block ? F2_OK : F2_BAD;
}

/* Report logical offsets only. Do not expose device addresses, bytes past
 * EOF or the physical layout of a packed cluster. A range-aware copy must
 * still read every authenticated byte, even when the file contains holes. */
static int walk_ranges(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint64_t length,
    void *out, uint32_t capacity, uint32_t *used, uint64_t *storage, const volatile uint8_t *cancel)
{
    *used = 0;
    if (cancel && *cancel) return F2_CANCELLED;
    if (node->kind != F2_FILE || node->unsupported) return F2_UNSUPPORTED;
    if (!length || offset >= node->size) return F2_OK;
    if (length > node->size - offset) length = node->size - offset;
    uint64_t end = offset + length;
    if (!storage && (node->inline_data || node->cluster_pages || node->verity)) {
        F2_RANGE range = {offset, length};
        if (!capacity) return F2_END;
        memcpy(out, &range, sizeof(range));
        *used = 1;
        return F2_OK;
    }

    uint8_t version;
    int status = load_inode_page(v, node, &version);
    if (status != F2_OK) return status;
    F2_PATH_NODE path[3] = {0};
    F2_RANGE run = {0};
    uint64_t bytes = 0;
    uint32_t count = 0;
    while (offset < end) {
        if (cancel && *cancel) return F2_CANCELLED;
        uint64_t page = offset / v->block_size, span = 1;
        uint32_t block;
        status = map_page(v, node, version, path, page, &block, &span, NULL);
        if (status != F2_OK) return status;
        if (storage && block == COMPRESS_ADDR) {
            uint32_t packed;
            status = map_packed(v, node, version, path, page, cancel, &packed);
            if (status != F2_OK) return status;
            bytes += (uint64_t)packed * v->block_size;
            offset = (page + node->cluster_pages) * v->block_size;
            continue;
        }
        uint64_t next = (page + span) * v->block_size;
        if (next > end) next = end;
        if (storage) {
            if (block) bytes += v->block_size;
        } else if (block) {
            if (!run.length) {
                if (count == capacity) {
                    *used = count;
                    return F2_END;
                }
                run.offset = offset;
            }
            run.length = next - run.offset;
        }
        if (run.length && (!block || next == end)) {
            /* METHOD_NEITHER permits unaligned output. Never consult
             * previously published records in caller-owned memory. */
            memcpy((uint8_t *)out + (size_t)count * sizeof(run), &run, sizeof(run));
            ++count;
            run.length = 0;
        }
        offset = next;
    }
    if (cancel && *cancel) return F2_CANCELLED;
    if (storage) *storage = bytes;
    *used = count;
    return F2_OK;
}

int f2_ranges(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint64_t length,
              void *out, uint32_t capacity, uint32_t *used, const volatile uint8_t *cancel)
{
    return walk_ranges(v, node, offset, length, out, capacity, used, NULL, cancel);
}

/* No payload or hidden metadata is returned. Never use i_ext as evidence
 * of contiguity. Validate every mapped page against the current snapshot. */
int f2_extents(F2_VOLUME *v, const F2_NODE *node, uint64_t *start, void *out,
               uint32_t capacity, uint32_t *used, const volatile uint8_t *cancel)
{
    *used = 0;
    if (cancel && *cancel) return F2_CANCELLED;
    if (node->kind != F2_FILE || node->unsupported || node->cluster_pages ||
        node->compression || node->verity) return F2_UNSUPPORTED;
    uint64_t end = node->size / v->block_size + (node->size % v->block_size != 0);
    if (node->inline_data || *start >= end) return F2_OK;
    if (!capacity && out) return F2_END;
    uint8_t version;
    int status = load_inode_page(v, node, &version);
    if (status != F2_OK) return status;
    F2_PATH_NODE path[3] = {0};
    uint64_t base = *start, span = 1;
    uint32_t first;
    status = map_page(v, node, version, path, base, &first, &span, NULL);
    if (status != F2_OK) return status;
    uint64_t next = base + span;
    /* A continuation normally needs only one look behind. Missing
     * subtrees can cover billions of holes in either direction. */
    while (base) {
        if (cancel && *cancel) return F2_CANCELLED;
        uint32_t previous;
        uint64_t prefix = 1;
        status = map_page(v, node, version, path, base - 1, &previous, NULL, &prefix);
        if (status != F2_OK) return status;
        if (first ? (!previous || (uint64_t)previous + 1 != first) : previous != 0) break;
        first = previous;
        base -= prefix;
    }
    if (out) *start = base;
    uint32_t count = 0;
    for (;;) {
        if (cancel && *cancel) return F2_CANCELLED;
        uint32_t block = 0;
        span = 1;
        if (next < end) {
            status = map_page(v, node, version, path, next, &block, &span, NULL);
            if (status != F2_OK) return status;
            if (first ? (uint64_t)first + (next - base) == block : block == 0) {
                next += span;
                continue;
            }
        }
        if (cancel && *cancel) return F2_CANCELLED;
        if (count == UINT32_MAX) return F2_UNSUPPORTED;
        if (out) {
            F2_EXTENT run = {next < end ? next : end, first ? (int64_t)first : -1};
            memcpy((uint8_t *)out + (size_t)count * sizeof(run), &run, sizeof(run));
        }
        ++count;
        if (next >= end || (out && count == capacity)) {
            *used = count;
            return next >= end ? F2_OK : F2_END;
        }
        base = next;
        first = block;
        next += span;
    }
}

int f2_storage_size(F2_VOLUME *v, const F2_NODE *node, uint64_t *bytes, const volatile uint8_t *cancel)
{
    uint32_t ignored;
    *bytes = 0;
    if (node->inline_data || (!node->cluster_pages && (!node->sparse || node->verity)))
        return F2_UNSUPPORTED;
    return walk_ranges(v, node, 0, node->size, NULL, 0, &ignored, bytes, cancel);
}

/* A verity descriptor and its tree follow EOF. Apply the normal allocation
 * checks for this layout, with an independent upper bound on logical pages.
 * The verifier passes private storage, never the caller's output buffer. */
int f2_verity_pages(F2_VOLUME *v, const F2_NODE *node, uint64_t page, uint8_t *out,
                    uint32_t capacity, uint32_t *count, const volatile uint8_t *cancel)
{
    if (!node->verity || node->unsupported || node->kind != F2_FILE || node->inline_data ||
        !capacity || (!count && capacity != 1))
        return F2_BAD;
    if (count) {
        uint64_t end = node->size / v->block_size + (node->size % v->block_size != 0);
        if (page >= end || capacity > end - page) return F2_BAD;
        *count = 1;
    }
    uint8_t version;
    int status = load_inode_page(v, node, &version);
    if (status != F2_OK) return status;
    if (page >= node->addresses + external_slots(v, direct_slots(v, node)))
        return F2_BAD;
    F2_PATH_NODE path[3] = {0};
    uint32_t block;
    const uint8_t *decoded;
    status = resolve_page(v, node, version, path, page, cancel, &block, &decoded);
    if (status != F2_OK) return status;
    if (cancel && *cancel) return F2_CANCELLED;
    if (decoded) {
        memcpy(out, decoded + (page % node->cluster_pages) * v->block_size, v->block_size);
        return F2_OK;
    }
    if (!block) {
        if (!count) return F2_BAD;
        memset(out, 0, v->block_size);
        return F2_OK;
    }
    if (count && capacity > 1 && !node->cluster_pages && v->read_blocks) {
        uint32_t limit = run_limit(v);
        if (limit > capacity) limit = capacity;
        while (*count < limit) {
            uint32_t next;
            if (cancel && *cancel) return F2_CANCELLED;
            status = address_for_page(v, node, version, path, page + *count, &next);
            if (status != F2_OK) return status;
            if ((uint64_t)block + *count != next) break;
            ++*count;
        }
        if (*count > 1) {
            uint32_t units = v->block_size / F2_BLOCK;
            if (cancel && *cancel) return F2_CANCELLED;
            return v->read_blocks(v->context, (uint64_t)block * units, *count * units, out)
                == F2_OK ? F2_OK : F2_IO;
        }
    }
    return read_fs_block(v, block, out);
}

int f2_readlink(F2_VOLUME *v, const F2_NODE *node, uint8_t *out, uint32_t capacity, uint32_t *done)
{
    *done = 0;
    if (node->kind != F2_SYMLINK || node->unsupported || node->compression || node->cluster_pages)
        return F2_UNSUPPORTED;
    if (!node->size || node->size > F2_SYMLINK_MAX || node->size > capacity || !out)
        return F2_BAD;

    uint8_t version;
    int status = load_inode_page(v, node, &version);
    if (status != F2_OK)
        return status;

    const uint8_t *path;
    if (node->inline_data) {
        if (node->size > node->addresses * 4u)
            return F2_BAD;
        path = v->scratch[INODE_PAGE] + node->data_start;
    } else {
        uint32_t block;
        F2_PATH_NODE cached[3] = {0};
        status = address_for_page(v, node, version, cached, 0, &block);
        if (status != F2_OK)
            return status;
        if (block == 0)
            return F2_BAD;
        status = load_page(v, block, PAYLOAD_PAGE);
        if (status != F2_OK)
            return status;
        path = v->scratch[PAYLOAD_PAGE];
    }

    uint32_t size = (uint32_t)node->size;
    for (uint32_t i = 0; i < size; ++i)
        if (!path[i])
            return F2_BAD;
    memcpy(out, path, size);
    *done = size;
    return F2_OK;
}

int f2_read(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint8_t *out, uint32_t length, uint32_t *done)
{
    return f2_read_cancellable(v, node, offset, out, length, done, NULL);
}

int f2_read_cancellable(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint8_t *out,
                        uint32_t length, uint32_t *done, const volatile uint8_t *cancel)
{
    return f2_read_listed(v, node, offset, out, length, done, cancel, NULL);
}

static int listed_address(F2_VOLUME *v, const F2_NODE *node, const F2_DIRECT *direct,
                          uint8_t version, uint64_t page, uint32_t *block)
{
    if (page >= F2_DIRECT_COUNT || page >= node->addresses) return F2_BAD;
    return validate_data_block(v, node, node->ino, (uint32_t)page, version,
                               page, direct->block[page], block);
}

/* A gap interrupted an otherwise batchable read. The first run and the
 * block immediately after it have already passed the normal mapping checks.
 * Stop at holes and never include an unrequested block to bridge a gap. */
static int read_fragments(F2_VOLUME *v, const F2_NODE *node, uint8_t version,
    F2_PATH_NODE path[3], uint64_t page, uint32_t first, uint32_t next,
    uint32_t limit, uint32_t *count, uint8_t *out, uint32_t skip, uint32_t length,
    const volatile uint8_t *cancel)
{
    uint32_t *blocks = v->data_blocks;
    uint8_t *order = v->read_order;
    uint32_t n = *count;
    for (uint32_t i = 0; i < n; ++i) blocks[i] = first + i;
    blocks[n++] = next;
    while (n < limit) {
        if (cancel && *cancel) return F2_CANCELLED;
        int rc = address_for_page(v, node, version, path, page + n, &blocks[n]);
        if (rc != F2_OK) return rc;
        if (!blocks[n]) break;
        ++n;
    }

    /* Sort only indices, never file data. The window is at most 256
     * pages. Increasing runs append without searching or moving bytes. */
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t pos = i;
        if (i && blocks[order[i - 1]] > blocks[i]) {
            uint32_t lo = 0;
            while (lo < pos) {
                uint32_t mid = (lo + pos) / 2;
                if (blocks[order[mid]] < blocks[i]) lo = mid + 1;
                else pos = mid;
            }
            memmove(order + pos + 1, order + pos, i - pos);
        }
        order[pos] = (uint8_t)i;
    }

    /* Only the private readers can overlap disjoint transfers. A declined
     * group falls back to serial I/O for the rest of this window. */
    F2_READ_RUNS group = v->read_runs;
    for (uint32_t i = 0; i < n;) {
        if (cancel && *cancel) return F2_CANCELLED;
        uint32_t start = blocks[order[i]], run = 1;
        int scatter = skip || n > length / v->block_size;
        while (i + run < n && (uint64_t)start + run == blocks[order[i + run]]) {
            if (order[i + run] != order[i] + run) scatter = 1;
            ++run;
        }
        int filled = 0;
        if (group && i + run < n) {
            F2_READ_RUN runs[F2_MAX_READ_RUNS];
            runs[0].first = start;
            runs[0].count = run;
            uint32_t end = i + run, used = 1;
            while (end < n && used < F2_MAX_READ_RUNS) {
                uint32_t base = end;
                uint32_t address = blocks[order[end++]];
                while (end < n && (uint64_t)address + (end - base) == blocks[order[end]])
                    ++end;
                runs[used].first = address;
                runs[used++].count = end - base;
            }
            int rc = group(v->context, runs, used, cancel);
            if (rc == F2_NO_MEMORY) {
                group = NULL;
            } else if (rc != F2_OK) {
                return rc == F2_CANCELLED ? rc : F2_IO;
            } else {
                filled = scatter = 1;
                run = end - i;
            }
        }
        uint8_t *dest = scatter ? v->read_buffer : out + order[i] * v->block_size;
        if (!filled) {
            uint32_t units = v->block_size / F2_BLOCK;
            v->reading_data = 1;
            int rc = run * units == 1 ? v->read_block(v->context, start, dest) :
                v->read_blocks(v->context, (uint64_t)start * units, run * units, dest);
            v->reading_data = 0;
            if (rc != F2_OK) return F2_IO;
        }
        if (scatter) {
            /* The next lower transfer may overwrite the entire buffer. */
            for (uint32_t j = 0; j < run; ++j) {
                if (cancel && *cancel) return F2_CANCELLED;
                uint32_t logical = order[i + j];
                uint32_t begin = logical ? 0 : skip;
                uint32_t at = logical * v->block_size + begin - skip;
                uint32_t bytes = v->block_size - begin;
                if (bytes > length - at) bytes = length - at;
                memcpy(out + at, dest + j * v->block_size + begin, bytes);
            }
        }
        i += run;
    }
    *count = n;
    return F2_OK;
}

int f2_read_listed(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint8_t *out,
                   uint32_t length, uint32_t *done, const volatile uint8_t *cancel,
                   const F2_DIRECT *direct)
{
    *done = 0;
    if (cancel && *cancel)
        return F2_CANCELLED;
    if (node->kind != F2_FILE || node->unsupported)
        return F2_UNSUPPORTED;
    if (node->verity) {
        F2_VERITY proof;
        int rc = f2_open_verity(v, node, &proof);
        if (rc != F2_OK) return rc;
        return f2_read_verified(v, node, &proof, offset, out, length, done, cancel);
    }
    if (offset >= node->size || length == 0)
        return F2_OK;

    uint64_t available = node->size - offset;
    if (length > available)
        length = (uint32_t)available;
    uint8_t inode_version;
    int status;
    /* Never mix snapshots within a read. Fall back for the entire request
     * if even the last byte needs an address outside the saved prefix. */
    uint64_t last = (offset + length - 1) / v->block_size;
    if (direct && last < F2_DIRECT_COUNT && last < node->addresses &&
        !node->inline_data && !node->compression && !node->cluster_pages &&
        !v->recovery.count && !v->recovery.orphan_count) {
        uint32_t owner, address;
        status = checkpoint_nat(v, node->ino, &owner, &address, &inode_version);
        if (status != F2_OK) return status;
        if (owner != node->ino || address != node->block) return F2_BAD;
        status = check_live_block(v, address, 1);
    } else {
        direct = NULL;
        status = load_inode_page(v, node, &inode_version);
    }
    if (status != F2_OK)
        return status;

    if (node->inline_data) {
        if (offset + length > node->addresses * 4u)
            return F2_BAD;
        if (cancel && *cancel)
            return F2_CANCELLED;
        memcpy(out, v->scratch[INODE_PAGE] + node->data_start + (uint32_t)offset, length);
        *done = length;
        return F2_OK;
    }

    F2_PATH_NODE cached[3] = {0};
    uint32_t copied = 0;
    while (copied < length) {
        if (cancel && *cancel)
            return F2_CANCELLED;
        uint32_t skip = (uint32_t)(offset % v->block_size);
        uint32_t take = v->block_size - skip;
        if (take > length - copied)
            take = length - copied;

        uint64_t page = offset / v->block_size;
        uint32_t block;
        const uint8_t *plain = NULL;
        status = direct ? listed_address(v, node, direct, inode_version, page, &block) :
            resolve_page(v, node, inode_version, cached, page, cancel, &block, &plain);
        if (status != F2_OK)
            return status;
        if (plain) {
            if (cancel && *cancel)
                return F2_CANCELLED;
            uint32_t size = node->cluster_pages * v->block_size;
            skip = (uint32_t)(offset % size);
            take = size - skip;
            if (take > length - copied)
                take = length - copied;
            memcpy(out + copied, plain + skip, take);
            copied += take;
            offset += take;
            continue;
        }
        /* A plain run in a mixed file ends before the next cluster marker.
         * Physical adjacency alone never establishes ownership. */
        uint32_t count = 1;
        uint32_t units = v->block_size / F2_BLOCK;
        uint32_t left = length - copied;
        int ordinary = v->read_buffer && !direct && !node->cluster_pages &&
            !node->compression && !v->recovery.count && !v->recovery.orphan_count;
        if (v->read_blocks && block && (take == v->block_size || (ordinary && take < left))) {
            /* Only the existing transfer buffer may receive bytes outside
             * the user's range. Round to intersecting pages without wrapping
             * a near-4 GiB request. */
            uint32_t covered = ordinary ?
                1 + (uint32_t)(((uint64_t)skip + left - 1) / v->block_size) : left / v->block_size;
            uint32_t limit = run_limit(v);
            if (node->cluster_pages) {
                uint32_t cluster = node->cluster_pages - (uint32_t)(page % node->cluster_pages);
                if (limit > cluster) limit = cluster;
            }
            uint32_t next = 0;
            if (limit > covered) limit = covered;
            /* Whole blocks in a row need no room in the transfer buffer. */
            uint32_t straight = ordinary && !skip ? blocks_in(v, v->straight_limit) : 0;
            if (straight > left / v->block_size) straight = left / v->block_size;
            if (straight < limit) straight = limit;
            while (count < straight) {
                if (cancel && *cancel)
                    return F2_CANCELLED;
                status = direct ? listed_address(v, node, direct, inode_version, page + count, &next) :
                    address_for_page(v, node, inode_version, cached, page + count, &next);
                if (status != F2_OK)
                    return status;
                if ((uint64_t)block + count != next)
                    break;
                ++count;
            }
            /* A private reader can overlap even two disjoint pages. Keep
             * the serial reorder threshold for readers without a queue. */
            if (count < limit && next && (limit >= 4 || v->read_runs) && ordinary) {
                status = read_fragments(v, node, inode_version, cached, page, block,
                                        next, limit, &count, out + copied, skip, left, cancel);
                if (status != F2_OK) return status;
                take = count * v->block_size - skip;
                if (take > left) take = left;
                copied += take;
                offset += take;
                continue;
            }
        }
        if (cancel && *cancel)
            return F2_CANCELLED;
        if (count > 1 || (block && ordinary && !skip && take == v->block_size && v->read_blocks && v->straight_limit)) {
            take = count * v->block_size - skip;
            int clipped = skip || take > left;
            if (take > left) take = left;
            uint8_t *dest = clipped ? v->read_buffer : out + copied;
            if (!dest) return F2_BAD;
            v->reading_data = 1;
            status = v->read_blocks(v->context, (uint64_t)block * units, count * units, dest);
            v->reading_data = 0;
            if (status != F2_OK)
                return F2_IO;
            if (cancel && *cancel) return F2_CANCELLED;
            if (clipped) memcpy(out + copied, dest + skip, take);
        } else if (block == 0) {
            memset(out + copied, 0, take);
        } else {
            v->reading_data = 1;
            status = load_page(v, block, PAYLOAD_PAGE);
            v->reading_data = 0;
            if (status != F2_OK)
                return status;
            if (cancel && *cancel)
                return F2_CANCELLED;
            memcpy(out + copied, v->scratch[PAYLOAD_PAGE] + skip, take);
        }
        copied += take;
        offset += take;
    }
    if (cancel && *cancel)
        return F2_CANCELLED;
    *done = copied;
    return F2_OK;
}

static int entry_bit(const uint8_t *p, uint32_t bit)
{
    return (p[bit / 8] & (1u << (bit % 8))) != 0;
}

/* F2FS TEA directory hash. Each group starts with four words filled
 * with the remaining byte count. Bytes shift into the low end. */
static uint32_t directory_hash(const uint8_t *key, uint32_t length)
{
    uint32_t x = 0x67452301u, y = 0xefcdab89u;
    while (length) {
        uint32_t words[4], n = length < 16 ? length : 16;
        for (unsigned i = 0; i < 4; ++i) words[i] = length * 0x01010101u;
        for (unsigned i = 0; i < n; ++i)
            words[i / 4] = (words[i / 4] << 8) | key[i];
        uint32_t a = x, b = y, round = 0;
        for (unsigned i = 0; i < 16; ++i) {
            round += 0x9e3779b9u;
            a += ((b << 4) + words[0]) ^ (b + round) ^ ((b >> 5) + words[1]);
            b += ((a << 4) + words[2]) ^ (a + round) ^ ((a >> 5) + words[3]);
        }
        x += a;
        y += b;
        key += n;
        length -= n;
    }
    return x;
}

typedef struct {
    const uint8_t *name;
    uint32_t length, hash;
    const uint8_t *folded; /* Only replay validation checks for ambiguous spellings. */
    uint32_t folded_length;
} F2_PROBE;

/* Hash matches are candidates. Read the pinned log page in a slot that
 * cannot displace the current directory or one of its indirect nodes. */
static int logged_name(F2_VOLUME *v, const F2_LOG_NODE *r, unsigned slot,
                       const uint8_t **name, uint32_t *length)
{
    uint32_t address;
    int status = map_node(v, r->ino, r->ino, 0, slot, &address, NULL);
    if (status != F2_OK) return status;
    const uint8_t *p = v->scratch[slot];
    *length = le32(p + 88);
    if (address != r->block || !*length || *length > 255 || le32(p + 84) != r->parent)
        return F2_BAD;
    *name = p + 92;
    return F2_OK;
}

static int find_logged_name(F2_VOLUME *v, uint32_t count, uint32_t parent,
                            const F2_PROBE *probe, uint32_t *index)
{
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const F2_LOG_NODE *r = &v->log[v->by_hash[mid]];
        if (r->parent < parent || (r->parent == parent && r->name_hash < probe->hash))
            lo = mid + 1;
        else hi = mid;
    }
    for (; lo < count; ++lo) {
        const F2_LOG_NODE *r = &v->log[v->by_hash[lo]];
        if (r->parent != parent || r->name_hash != probe->hash) break;
        const uint8_t *name;
        uint32_t length;
        int status = logged_name(v, r, CP_OTHER_PAGE, &name, &length);
        if (status != F2_OK) return status;
        if (length == probe->length && !memcmp(name, probe->name, length)) {
            *index = v->by_hash[lo];
            return F2_OK;
        }
        if (probe->folded) {
            uint8_t key[F2_KEY_BYTES];
            int n = f2_fold_utf8(name, length, key);
            if (n > 0 && (uint32_t)n == probe->folded_length && !memcmp(key, probe->folded, (size_t)n))
                return F2_UNSUPPORTED;
        }
    }
    return F2_END;
}

static int check_checkpoint_name(F2_VOLUME *v, const F2_NODE *dir, uint32_t pending,
                                 const F2_ENTRY *entry);

static int directory_scan(F2_VOLUME *v, const F2_NODE *dir, uint64_t *cursor,
                          const F2_PROBE *probe, F2_ENTRY *out, uint32_t pending)
{
    if (dir->kind != F2_DIR || dir->unsupported || dir->size > DIR_MAX_BYTES)
        return F2_UNSUPPORTED;

    uint8_t inode_version;
    int status = load_inode_page(v, dir, &inode_version);
    if (status != F2_OK)
        return status;

    uint32_t bytes = dir->inline_data ? dir->addresses * 4u : v->block_size;
    uint32_t slots = DIR_SLOT_COUNT(bytes);
    if (slots == 0)
        return F2_BAD;
    uint32_t names = bytes - NAME_SLOT * slots;
    uint32_t records = names - DIRENT_SIZE * slots;
    uint64_t count = dir->inline_data ? 1 : (dir->size + v->block_size - 1) / v->block_size;
    uint64_t position = *cursor;
    uint32_t slot = (uint32_t)(position % slots);

    uint32_t level = 0, depth = 0, bias = 0;
    uint64_t base_page = 0, bucket_end = 0;
    if (probe) {
        const uint8_t *inode = v->scratch[DIRECTORY_PAGE];
        depth = le32(inode + 72);
        bias = inode[347];
        if (!depth || depth > 63) return F2_END;
    }
    F2_PATH_NODE cached[3] = {0};
    for (uint64_t page = position / slots; page < count; ++page, slot = 0) {
        if (probe && page >= bucket_end) {
            if (level >= depth) return F2_END;
            uint32_t shift = level + bias;
            uint32_t buckets = 1u << (shift < 31 ? shift : 30u);
            uint32_t width = level < 31 ? 2u : 4u;
            page = base_page + (uint64_t)(probe->hash % buckets) * width;
            if (page >= count) return F2_END;
            bucket_end = page + width;
            base_page += (uint64_t)buckets * width;
            ++level;
        }
        const uint8_t *p;
        if (dir->inline_data) {
            p = v->scratch[DIRECTORY_PAGE] + dir->data_start;
        } else {
            uint32_t block;
            status = address_for_page(v, dir, inode_version, cached, page, &block);
            if (status != F2_OK)
                return status;
            if (block == 0)
                continue;
            status = load_page(v, block, PAYLOAD_PAGE);
            if (status != F2_OK)
                return status;
            p = v->scratch[PAYLOAD_PAGE];
        }

        while (slot < slots) {
            if (!entry_bit(p, slot)) {
                ++slot;
                continue;
            }
            const uint8_t *record = p + records + slot * DIRENT_SIZE;
            uint16_t length = le16(record + 8);
            uint32_t used = ((uint32_t)length + NAME_SLOT - 1) / NAME_SLOT;
            if (length == 0 || length > 255 || used > slots - slot)
                return F2_BAD;
            for (uint32_t i = 1; i < used; ++i) {
                if (!entry_bit(p, slot + i))
                    return F2_BAD;
            }
            const uint8_t *name = p + names + slot * NAME_SLOT;
            slot += used;
            if (probe && (length != probe->length || le32(record) != probe->hash ||
                          memcmp(name, probe->name, length) != 0))
                continue;
            if ((length == 1 && name[0] == '.') ||
                (length == 2 && name[0] == '.' && name[1] == '.'))
                continue;
            for (unsigned i = 0; i < length; ++i) {
                if (name[i] == 0 || name[i] == '/')
                    return F2_BAD;
            }
            uint32_t ino = le32(record + 4);
            if (!valid_nid(v, ino) || ino == dir->ino)
                return F2_BAD;
            if (checkpoint_orphan(v, ino)) return F2_BAD;
            const F2_LOG_NODE *r = replacement(v, ino);
            if (r) {
                if (r->parent != dir->ino) return F2_BAD;
                const uint8_t *current;
                uint32_t size;
                status = logged_name(v, r, CP_OTHER_PAGE, &current, &size);
                if (status != F2_OK) return status;
                if (size != length || memcmp(current, name, length)) return F2_BAD;
                continue;
            }

            out->ino = ino;
            out->length = length;
            out->type = record[10];
            memcpy(out->name, name, length);
            out->name[length] = 0;
            /* During replay keep the inode and indirect traversal live
             * across entries. The name check uses only CP_OTHER_PAGE. */
            if (pending) {
                status = check_checkpoint_name(v, dir, pending, out);
                if (status != F2_OK) return status;
                continue;
            }
            *cursor = page * slots + slot;
            return F2_OK;
        }
    }
    if (pending) return F2_OK;
    if (probe) return F2_END;
    /* Append newly committed names after all physical directory slots.
     * The cursor remains monotonic even for holes and skipped log records. */
    uint64_t base = count * slots;
    uint32_t lo = 0, hi = v->recovery.names;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2, i = v->by_name[mid];
        uint32_t parent = v->log[i].parent;
        if (parent < dir->ino || (parent == dir->ino && base + i < position)) lo = mid + 1;
        else hi = mid;
    }
    if (lo < v->recovery.names) {
        uint32_t i = v->by_name[lo];
        const F2_LOG_NODE *r = &v->log[i];
        if (r->parent != dir->ino) return F2_END;
        const uint8_t *name;
        uint32_t length;
        status = logged_name(v, r, CP_OTHER_PAGE, &name, &length);
        if (status != F2_OK) return status;
        out->ino = r->ino;
        out->length = (uint16_t)length;
        out->type = F2_DENTRY_REGULAR; /* Replay accepts regular files only. */
        memcpy(out->name, name, length);
        out->name[length] = 0;
        *cursor = base + i + 1;
        return F2_OK;
    }
    return F2_END;
}

int f2_next(F2_VOLUME *v, const F2_NODE *dir, uint64_t *cursor, F2_ENTRY *out)
{
    return directory_scan(v, dir, cursor, NULL, out, 0);
}

int f2_lookup_exact(F2_VOLUME *v, const F2_NODE *dir, const uint8_t *name, uint32_t length,
                    const uint8_t *key, uint32_t key_length, F2_ENTRY *out)
{
    if (!name || !key || !length || length > 255 || !key_length || key_length > 255) return F2_BAD;
    if (dir->inline_data || dir->size <= 2u * v->block_size) return F2_END;
    F2_PROBE probe = {name, length, directory_hash(key, key_length), NULL, 0};
    if (v->recovery.names) {
        if (dir->kind != F2_DIR || dir->unsupported || dir->size > DIR_MAX_BYTES)
            return F2_UNSUPPORTED;
        uint32_t index;
        int status = find_logged_name(v, v->recovery.names, dir->ino, &probe, &index);
        if (status == F2_OK) {
            uint8_t version;
            status = load_inode_page(v, dir, &version);
            if (status != F2_OK) return status;
            out->ino = v->log[index].ino;
            out->length = (uint16_t)length;
            out->type = F2_DENTRY_REGULAR;
            memcpy(out->name, name, length);
            out->name[length] = 0;
            return F2_OK;
        }
        if (status != F2_END) return status;
    }
    uint64_t cursor = 0;
    return directory_scan(v, dir, &cursor, &probe, out, 0);
}

/* Uses this translation unit's private NAT, SIT, inode and directory helpers. */
#include "f2recovery.inc"
