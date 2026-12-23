/* SPDX-License-Identifier: GPL-3.0-only */
#include "f2verity.h"
#include <string.h>

#define VERITY_INDEX 11u
#define DESCRIPTOR_SIZE 256u
#define METADATA_ALIGN UINT64_C(65536)
#define MAX_PREFIX 128u

static uint32_t read32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t read64(const uint8_t *p)
{
    return read32(p) | (uint64_t)read32(p + 4) << 32;
}

static int zeroes(const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        if (p[i]) return 0;
    return 1;
}

/* Decompression can happen during any data or metadata fetch. Keep
 * the verifier's pages stable and scope decoded hits to this operation. */
static uint8_t *workspace(F2_VOLUME *v, const F2_NODE *node, uint32_t size)
{
    v->decoded = NULL;
    unsigned slot = node->cluster_pages ? F2_WORK_PROOF : F2_WORK_MAIN;
    return v->reserve ? v->reserve(v->context, slot, size) : NULL;
}

/* The private F2FS attribute 11:"v" identifies the descriptor, not the
 * tree root. f2_xattrs has already checked individual bounds and duplicates. */
static int location(F2_VOLUME *v, const F2_NODE *node, uint8_t *raw, uint64_t *pos, uint32_t *size)
{
    uint32_t used;
    int status = f2_xattrs(v, node, raw, F2_XATTR_MAX, &used);
    if (status != F2_OK) return status;
    for (uint32_t at = 0; at < used;) {
        const uint8_t *p = raw + at;
        uint32_t length = p[2] | (uint32_t)p[3] << 8;
        if (p[0] == VERITY_INDEX && p[1] == 1 && p[4] == 'v') {
            if (length != 16) return F2_BAD;
            if (read32(p + 5) != 1) return F2_UNSUPPORTED;
            *size = read32(p + 9);
            *pos = read64(p + 13);
            if (*size < DESCRIPTOR_SIZE || *size > 16384 || *pos > UINT64_MAX - *size ||
                *pos % 1024 || *pos < node->size) return F2_BAD;
            return F2_OK;
        }
        at += (4 + p[1] + length + 3u) & ~3u;
    }
    return F2_BAD;
}

/* Every tree block is full-sized. Count from the leaves, then lay the
 * levels out in reverse order from the next 64 KiB boundary to the
 * descriptor. A one-block file has a root hash but no tree blocks. */
static int layout(F2_VERITY *proof, uint64_t pos)
{
    uint64_t count = proof->size / proof->bytes + (proof->size % proof->bytes != 0);
    uint32_t fanout = proof->bytes / proof->hash_bytes;
    uint64_t offset = (proof->size + METADATA_ALIGN - 1) & ~(METADATA_ALIGN - 1);
    if (offset < proof->size || offset > pos) return F2_BAD;
    while (count > 1) {
        if (proof->levels >= F2_VERITY_LEVELS) return F2_BAD;
        count = (count + fanout - 1) / fanout;
        proof->start[proof->levels++] = count;
    }
    for (uint32_t i = proof->levels; i; --i) {
        count = proof->start[i - 1];
        if (count > (pos - offset) / proof->bytes) return F2_BAD;
        proof->start[i - 1] = offset;
        offset += count * proof->bytes;
    }
    return offset == pos ? F2_OK : F2_BAD;
}

int f2_open_verity(F2_VOLUME *v, const F2_NODE *node, F2_VERITY *proof)
{
    memset(proof, 0, sizeof(*proof));
    if (!node->verity || node->unsupported || node->kind != F2_FILE ||
        node->inline_data || !v->hash) return F2_UNSUPPORTED;

    uint8_t *raw = workspace(v, node, F2_XATTR_MAX);
    if (!raw) return F2_NO_MEMORY;
    uint64_t pos;
    uint32_t size;
    int status = location(v, node, raw, &pos, &size);
    if (status != F2_OK) return status;
    status = f2_verity_pages(v, node, pos / v->block_size, raw, 1, NULL, NULL);
    if (status != F2_OK) return status;

    /* location() requires 1 KiB alignment, so the 256-byte descriptor
     * fits in one filesystem page even for a subpage tree. */
    const uint8_t *d = raw + pos % v->block_size;
    if (d[0] != 1 || (d[1] != 1 && d[1] != 2) || d[2] < 10 || d[2] > 14 ||
        (1u << d[2]) > v->block_size)
        return F2_UNSUPPORTED;
    if (read32(d + 4)) return F2_UNSUPPORTED;
    if (size != DESCRIPTOR_SIZE || read64(d + 8) != node->size ||
        d[3] > 32 || !zeroes(d + 80 + d[3], 32 - d[3]) || !zeroes(d + 112, 144))
        return F2_BAD;
    proof->bytes = 1u << d[2];
    proof->hash_bytes = d[1] == 1 ? 32 : 64;
    proof->salt_bytes = d[3];
    proof->size = node->size;
    if (!zeroes(d + 16 + proof->hash_bytes, 64 - proof->hash_bytes) ||
        (!node->size && !zeroes(d + 16, 64))) return F2_BAD;
    status = layout(proof, pos);
    if (status != F2_OK) return status;
    memcpy(proof->root, d + 16, proof->hash_bytes);
    memcpy(proof->salt, d + 80, proof->salt_bytes);
    status = v->hash(v->context, proof->hash_bytes, d, DESCRIPTOR_SIZE, proof->digest);
    if (status != F2_OK) return status;
    proof->ino = node->ino;
    proof->block = node->block;
    return F2_OK;
}

/* Untrusted data pages, a salted hash input and one authenticated
 * block per level. The cache is scoped to this read, including paging I/O. */
typedef struct {
    uint64_t index[F2_VERITY_LEVELS];
    uint8_t *data, *input, *tree;
} VERIFY_READ;

static int verify_block(F2_VOLUME *v, const F2_VERITY *proof, VERIFY_READ *work,
                        const uint8_t *data, const uint8_t *expected)
{
    uint8_t digest[64];
    uint32_t length = proof->bytes;
    if (proof->salt_bytes) {
        uint32_t pad = 2 * proof->hash_bytes;
        memcpy(work->input + pad, data, proof->bytes);
        data = work->input;
        length += pad;
    }
    int status = v->hash(v->context, proof->hash_bytes, data, length, digest);
    if (status != F2_OK) return status;
    return memcmp(expected, digest, proof->hash_bytes) == 0 ? F2_OK : F2_INTEGRITY;
}

/* Start from the pinned root. A child digest becomes usable only after
 * the parent block containing it has passed its own hash check. */
static int verify_path(F2_VOLUME *v, const F2_NODE *node, const F2_VERITY *proof,
                       VERIFY_READ *work, uint64_t number, const volatile uint8_t *cancel,
                       const uint8_t **leaf)
{
    uint32_t fanout = proof->bytes / proof->hash_bytes;
    uint64_t path[F2_VERITY_LEVELS];
    const uint8_t *expected = proof->root;
    for (uint32_t i = 0; i < proof->levels; ++i) {
        path[i] = number;
        number /= fanout;
    }
    for (uint32_t i = proof->levels; i; --i) {
        uint32_t level = i - 1;
        uint64_t index = path[level] / fanout;
        uint8_t *block = work->tree + level * v->block_size;
        uint64_t pos = proof->start[level] + index * proof->bytes;
        const uint8_t *entry = block + pos % v->block_size;
        if (work->index[level] != index) {
            if (cancel && *cancel) return F2_CANCELLED;
            int status = f2_verity_pages(v, node, pos / v->block_size, block, 1, NULL, cancel);
            if (status != F2_OK) return status;
            status = verify_block(v, proof, work, entry, expected);
            if (status != F2_OK) return status;
            work->index[level] = index;
        }
        expected = entry + (path[level] % fanout) * proof->hash_bytes;
    }
    *leaf = expected;
    return F2_OK;
}

int f2_read_verified(F2_VOLUME *v, const F2_NODE *node, const F2_VERITY *proof,
                     uint64_t offset, uint8_t *out, uint32_t length, uint32_t *done,
                     const volatile uint8_t *cancel)
{
    *done = 0;
    if (cancel && *cancel) return F2_CANCELLED;
    if (!node->verity || node->unsupported || node->kind != F2_FILE || !v->hash)
        return F2_UNSUPPORTED;
    if (!proof || proof->ino != node->ino || proof->block != node->block || proof->size != node->size ||
        proof->levels > F2_VERITY_LEVELS || proof->salt_bytes > 32 ||
        (proof->hash_bytes != 32 && proof->hash_bytes != 64) ||
        proof->bytes < 1024 || proof->bytes > v->block_size ||
        (proof->bytes & (proof->bytes - 1u))) return F2_BAD;
    if (offset >= node->size || !length) return F2_OK;
    if (length > node->size - offset) length = (uint32_t)(node->size - offset);

    VERIFY_READ work;
    uint32_t page_size = v->block_size;
    uint64_t end = (offset + length - 1) / page_size + 1;
    uint64_t requested = end - offset / page_size;
    uint32_t extra = proof->levels * page_size + proof->bytes + MAX_PREFIX;
    uint32_t pages = 1;
    if (!node->cluster_pages && v->read_blocks) {
        uint32_t units = v->read_limit < F2_DEFAULT_READ_BLOCKS ? v->read_limit : F2_DEFAULT_READ_BLOCKS;
        uint32_t limit = units / (page_size / F2_BLOCK);
        if (limit > 1) pages = requested < limit ? (uint32_t)requested : limit;
    }
    work.data = workspace(v, node, pages * page_size + extra);
    if (!work.data && pages > 1) {
        pages = 1;
        work.data = workspace(v, node, page_size + extra);
    }
    if (!work.data) return F2_NO_MEMORY;
    work.input = work.data + pages * page_size;
    work.tree = work.input + proof->bytes + MAX_PREFIX;
    memset(work.index, 0xff, sizeof(work.index));
    memset(work.input, 0, MAX_PREFIX);
    memcpy(work.input, proof->salt, proof->salt_bytes);

    uint64_t loaded = 0;
    uint32_t count = 0;
    uint32_t copied = 0;
    while (copied < length) {
        if (cancel && *cancel) return F2_CANCELLED;
        const uint8_t *expected;
        int status = verify_path(v, node, proof, &work, offset / proof->bytes, cancel, &expected);
        if (status != F2_OK) return status;
        uint64_t page = offset / page_size;
        if (page - loaded >= count) {
            if (cancel && *cancel) return F2_CANCELLED;
            uint32_t capacity = end - page < pages ? (uint32_t)(end - page) : pages;
            status = f2_verity_pages(v, node, page, work.data, capacity, &count, cancel);
            if (status != F2_OK) return status;
            if (cancel && *cancel) return F2_CANCELLED;
            uint64_t valid = node->size - page * page_size;
            uint32_t bytes = count * page_size;
            if (valid < bytes) memset(work.data + valid, 0, bytes - (uint32_t)valid);
            loaded = page;
        }
        uint32_t skip = (uint32_t)(offset % proof->bytes);
        uint32_t take = proof->bytes - skip;
        if (take > length - copied) take = length - copied;
        const uint8_t *data = work.data + (page - loaded) * page_size + offset % page_size - skip;
        status = verify_block(v, proof, &work, data, expected);
        if (status != F2_OK) return status;
        if (cancel && *cancel) return F2_CANCELLED;
        memcpy(out + copied, data + skip, take);
        copied += take;
        offset += take;
    }
    *done = copied;
    return F2_OK;
}
