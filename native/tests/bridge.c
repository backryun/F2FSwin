/* SPDX-License-Identifier: GPL-3.0-only */
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include "../f2write.h"
#include "../f2zstd.h"

#define TEST_API __declspec(dllexport)

static int hash_test(void *context, uint32_t digest_bytes, const uint8_t *data,
                     uint32_t length, uint8_t *digest)
{
    (void)context;
    BCRYPT_ALG_HANDLE algorithm = digest_bytes == 32 ? BCRYPT_SHA256_ALG_HANDLE : BCRYPT_SHA512_ALG_HANDLE;
    return BCryptHash(algorithm, NULL, 0, (PUCHAR)data, length, digest, digest_bytes) == 0 ? F2_OK : F2_HASH_ERROR;
}

/* Keep the workspace owned by the harness just as the kernel VCB owns it. */
typedef struct {
    F2_VOLUME fs;
    F2_SCRATCH scratch;
    uint8_t *transfer;
    uint8_t *buffer[F2_WORK_COUNT];
    uint32_t bytes[F2_WORK_COUNT], limit;
} TEST_VOLUME;

static uint8_t *reserve_test(void *context, unsigned slot, uint32_t size)
{
    TEST_VOLUME *v = context;
    if (!size && slot == F2_WORK_PROOF) {
        v->fs.previous = NULL;
        free(v->buffer[slot]);
        v->buffer[slot] = NULL;
        v->bytes[slot] = 0;
        return NULL;
    }
    if (!size || slot >= F2_WORK_COUNT) return NULL;
    uint32_t other = v->bytes[slot == F2_WORK_MAIN ? F2_WORK_PROOF : F2_WORK_MAIN];
    if (other > v->limit || size > v->limit - other || size > F2_WORKSPACE_LIMIT - other) return NULL;
    if (size > v->bytes[slot]) {
        free(v->buffer[slot]);
        v->buffer[slot] = malloc(size);
        v->bytes[slot] = v->buffer[slot] ? size : 0;
    }
    return v->buffer[slot];
}

TEST_API void workspace_limit(F2_VOLUME *volume, uint32_t limit)
{
    TEST_VOLUME *v = (TEST_VOLUME *)volume;
    v->limit = limit;
}

static void *grow_recovery(void *context, void *old, uint32_t used, uint32_t bytes)
{
    TEST_VOLUME *v = context;
    if (used > bytes || bytes > v->limit) return NULL;
    void *p = malloc(bytes);
    if (p && old) {
        memcpy(p, old, used);
        free(old);
    }
    return p;
}

TEST_API uint32_t replay_count(const F2_VOLUME *volume)
{
    return volume->recovery.count;
}

TEST_API uint32_t replay_runs(const F2_VOLUME *volume)
{
    return volume->recovery.run_count;
}

TEST_API const uint32_t *orphan_index(const F2_VOLUME *volume, uint32_t *count)
{
    *count = volume->recovery.orphan_count;
    return volume->orphans;
}

TEST_API int same_recovery(const F2_VOLUME *a, const F2_VOLUME *b)
{
    return f2_same_recovery(a, b);
}

TEST_API int mount_image(F2_VOLUME *volume, F2_READ_BLOCK read_block, uint64_t bytes)
{
    TEST_VOLUME *v = (TEST_VOLUME *)volume;
    free(volume->orphans);
    free(volume->log);
    free(volume->runs);
    int status = f2_mount(volume, read_block, v, bytes, reserve_test, &v->scratch, grow_recovery);
    if (status != F2_OK) {
        free(volume->orphans);
        free(volume->log);
        free(volume->runs);
        volume->runs = NULL;
        volume->by_block = NULL;
        volume->recovery.run_count = 0;
        volume->orphans = NULL;
        volume->log = NULL;
        volume->by_nid = volume->by_path = volume->by_name = NULL;
        volume->by_hash = volume->by_replaced = NULL;
        volume->recovery.replacements = 0;
        volume->recovery.count = volume->recovery.selected = volume->recovery.names = 0;
        volume->recovery.orphan_count = 0;
    }
    v->fs.decode_zstd = f2_zstd_decode;
    v->fs.hash = hash_test;
    return status;
}

TEST_API uint32_t workspace_bytes(F2_VOLUME *volume)
{
    TEST_VOLUME *v = (TEST_VOLUME *)volume;
    return v->bytes[F2_WORK_MAIN] + v->bytes[F2_WORK_PROOF];
}

TEST_API void set_read_blocks(F2_VOLUME *volume, F2_READ_BLOCKS callback)
{
    TEST_VOLUME *v = (TEST_VOLUME *)volume;
    if (callback && !v->transfer)
        v->transfer = malloc(F2_MAX_READ_BLOCKS * F2_BLOCK);
    volume->read_buffer = v->transfer;
    volume->read_blocks = callback;
}

TEST_API void set_read_limit(F2_VOLUME *volume, uint32_t blocks)
{
    volume->read_limit = blocks;
}

TEST_API void set_straight_limit(F2_VOLUME *volume, uint32_t blocks)
{
    volume->straight_limit = blocks;
}

TEST_API uint8_t *set_read_runs(F2_VOLUME *volume, F2_READ_RUNS callback)
{
    volume->read_runs = callback;
    return volume->read_buffer;
}

TEST_API F2_VOLUME *new_volume(void)
{
    return calloc(1, sizeof(TEST_VOLUME));
}

TEST_API void delete_volume(F2_VOLUME *volume)
{
    if (volume) {
        TEST_VOLUME *v = (TEST_VOLUME *)volume;
        free(volume->orphans);
        free(volume->log);
        free(volume->runs);
        free(v->transfer);
        for (unsigned i = 0; i < F2_WORK_COUNT; ++i)
            free(v->buffer[i]);
    }
    free(volume);
}

TEST_API void inspect_volume(const F2_VOLUME *volume, uint64_t values[6], uint16_t label[32])
{
    values[0] = volume->bytes;
    values[1] = volume->features;
    values[2] = volume->cp_version;
    values[3] = volume->cp_flags;
    values[4] = volume->journal_count;
    values[5] = volume->root.ino;
    memcpy(label, volume->label, sizeof(volume->label));
}

TEST_API void root_node(const F2_VOLUME *volume, F2_NODE *node)
{
    *node = volume->root;
}

TEST_API uint64_t free_blocks(const F2_VOLUME *volume)
{
    return volume->free_blocks;
}

TEST_API uint32_t node_size(void)
{
    return (uint32_t)sizeof(F2_NODE);
}

TEST_API uint32_t entry_size(void)
{
    return (uint32_t)sizeof(F2_ENTRY);
}

static void *allocate_test(void *context, uint32_t bytes)
{
    (void)context;
    return malloc(bytes);
}

static void release_test(void *context, void *memory)
{
    (void)context;
    free(memory);
}

TEST_API int open_writer(F2_VOLUME *volume, int (*write)(void *, uint64_t, uint32_t, const uint8_t *),
                         int (*replace)(void *, uint64_t, uint32_t, const uint8_t *),
                         int (*flush)(void *), const F2_TIME *redo, F2_WRITER **writer)
{
    F2_WRITE_OPS ops = { write, replace, flush, allocate_test, release_test, NULL };
    return f2_writer_open(volume, &ops, redo, writer);
}
