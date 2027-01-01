/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/* This C ABI is shared by the kernel driver and its image test harness.
 * The owner serializes each F2_VOLUME and its F2_SCRATCH. I/O callbacks
 * address 4 KiB units, independent of the on-disk filesystem block size.
 * No heap, CRT, OS calls or large kernel stack allocations inside the parser. */
#include <stdint.h>
#define F2_BLOCK 4096u
#define F2_MAX_BLOCK 16384u
#define F2_CACHE_PAGES 12u
#define F2_CACHE_WAYS (F2_MAX_BLOCK / F2_BLOCK)
/* Five scratch pages can each hold multiple 4 KiB blocks. */
#define F2_CACHE_KEYS (F2_CACHE_PAGES + 5u * (F2_CACHE_WAYS - 1u))
#define F2_OK 0
#define F2_END 1
#define F2_BAD 2
#define F2_UNSUPPORTED 3
#define F2_IO 4
#define F2_NOT_F2FS 5
#define F2_CANCELLED 6
#define F2_NO_MEMORY 7
#define F2_INTEGRITY 8
#define F2_HASH_ERROR 9
#define F2_DEFAULT_READ_BLOCKS 32u
#define F2_MAX_READ_BLOCKS 256u
#define F2_MAX_READ_RUNS 8u
#define F2_MAX_CLUSTER_PAGES 256u
#define F2_MAX_CLUSTER_BYTES (F2_MAX_CLUSTER_PAGES * F2_MAX_BLOCK)
#define F2_XATTR_MAX (2u * F2_MAX_BLOCK)
#define F2_WORKSPACE_LIMIT (2u * F2_MAX_CLUSTER_BYTES + 256u * 1024u)
#define F2_FILE 1u
#define F2_DIR 2u
#define F2_SPECIAL 3u
#define F2_SYMLINK 4u
#define F2_DENTRY_REGULAR 1u
#define F2_DENTRY_DIRECTORY 2u
#define F2_DENTRY_SYMLINK 7u
#define F2_SYMLINK_MAX (F2_BLOCK - 1u)
#define F2_ENCODING_STRICT 1u
#define F2_ENCODING_NO_COMPAT_FALLBACK 2u

typedef int (*F2_READ_BLOCK)(void *context, uint64_t block, uint8_t *out);
/* Optional synchronous read of 2..F2_MAX_READ_BLOCKS consecutive blocks.
 * Fill the entire (possibly unaligned) output or return an error. Return
 * F2_BATCH_IO only if a smaller demand read may safely be retried. */
typedef int (*F2_READ_BLOCKS)(void *context, uint64_t block, uint32_t count, uint8_t *out);
/* Both fields in each disjoint run are in filesystem blocks, unlike
 * the 4 KiB units of read_blocks. Concatenate results in read_buffer
 * in array order. F2_NO_MEMORY declines the group before
 * issuing I/O. Every other return must also leave no transfers pending. */
typedef struct {
    uint32_t first, count;
} F2_READ_RUN;
typedef int (*F2_READ_RUNS)(void *context, const F2_READ_RUN *runs, uint32_t count,
                            const volatile uint8_t *cancel);
/* Two independent buffers share one per-volume budget. A reservation
 * stays valid until the next reservation of the same slot or detach.
 * Outside verity the second slot can retain a previous 4 KiB-volume
 * decode. A verifier takes it back before beginning a verified read.
 * A zero-byte proof request releases this optional storage. */
enum { F2_WORK_MAIN, F2_WORK_PROOF, F2_WORK_COUNT };
typedef uint8_t *(*F2_RESERVE)(void *context, unsigned slot, uint32_t size);
/* Grow an independent mount allocation, preserving used bytes. On
 * failure the old pointer remains owned by the candidate. The caller
 * releases orphans, log and runs on failure, replacement or detach. */
typedef void *(*F2_GROW)(void *context, void *old, uint32_t used, uint32_t bytes);
/* Kernel callers wrap the codec in a stack callout. Return 1 on success,
 * 0 for invalid frame data, or -1 if the callout could not be run. */
typedef int (*F2_DECODE_ZSTD)(const uint8_t *, uint32_t, uint8_t *, uint32_t, void *, uint32_t);
/* SHA-256 (32) or SHA-512 (64). Return F2_OK only after filling the digest. */
typedef int (*F2_HASH)(void *context, uint32_t digest_bytes, const uint8_t *data,
                       uint32_t length, uint8_t *digest);

typedef struct {
    uint64_t size;
    int64_t atime, mtime, ctime, birth; /* 100 ns ticks since 1970-01-01 UTC */
    uint32_t ino, block, kind, links;
    uint32_t data_start, addresses;
    uint32_t compression; /* Parser-private mode. Zero for ordinary files. */
    uint32_t cluster_pages; /* Zero or a power of two from 4 through 256. */
    uint32_t xattr_words, xattr_nid;
    uint32_t uid, gid;
    uint16_t mode; /* Linux inode type and permission bits. */
    uint8_t unsupported, inline_data, verity, sparse;
    uint8_t casefold; /* Only a directory can apply folding to its children. */
} F2_NODE;

/* Caller-owned, off the kernel stack and outside the device extension. */
typedef struct {
    uint8_t page[F2_CACHE_PAGES][F2_MAX_BLOCK];
    uint8_t xattrs[F2_XATTR_MAX]; /* Serialized with the page cache. */
} F2_SCRATCH;

/* Bounded replay state, copied with the volume on media verification.
 * A record identifies a pinned page on the read-only device, not a buffer
 * in the scratch cache shared with a candidate mount. */
#define F2_LOG_MAX UINT16_MAX /* One-based record number in the high half of a claim. */
typedef struct {
    uint32_t block, nid, ino, flags, crc, parent, replaced, name_hash;
    uint32_t xattr_nid; /* External reference on this inode page, zero on other nodes. */
    /* Also only of inodes: the other nodes, the size in blocks, the first
     * page outside, and where the file was cut since the checkpoint. */
    uint32_t roots[5], pages, first, cut;
    uint8_t version, selected, created, new_roots;
} F2_LOG_NODE;

/* A contiguous range in one logged node. The high half identifies the
 * record (one-based) and the low half its first address slot. */
typedef struct {
    uint32_t first, last, owner;
} F2_DATA_RUN;

typedef struct {
    uint32_t count, selected, names, orphan_count;
    uint32_t node_segment[3], run_count, replacements;
} F2_RECOVERY;

#define QUOTA_KINDS 3u

typedef struct F2_VOLUME F2_VOLUME;

/* Changes that no checkpoint has yet, from the write engine. node returns
 * the current page of a changed node, or F2_END if the checkpoint is right
 * about it. data checks the owner of every data block instead of the SIT and
 * SSA of the checkpoint. Neither may run while the engine changes something. */
typedef struct {
    int (*node)(void *writer, uint32_t nid, uint32_t *owner, const uint8_t **page,
                uint32_t *block, uint8_t *version);
    int (*data)(void *writer, F2_VOLUME *v, uint32_t block, uint32_t nid, uint8_t version, uint32_t slot);
    void *writer;
} F2_PENDING;

struct F2_VOLUME {
    F2_READ_BLOCK read_block;
    F2_RESERVE reserve; /* Shared by the RO mount check, decompression and verified reads. */
    F2_DECODE_ZSTD decode_zstd;
    void *context;
    uint64_t bytes, cp_version, main_end;
    uint64_t free_blocks; /* Last committed user block budget less valid blocks. */
    uint32_t features, cp_flags, journal_count, serial, block_size;
    uint16_t label[32]; /* NUL-terminated or 32 code units */
    uint16_t encoding_flags;
    F2_NODE root;
    uint8_t uuid[16];
    /* Parser-private fields. All backing storage belongs to the caller. */
    uint32_t cp, nat, sit, ssa, nat_bytes, sit_bytes, main_blk, seed, payload;
    uint32_t quota_ino[QUOTA_KINDS]; /* Hidden files that count for users, groups and projects. */
    uint32_t nat_bitmap_start, sit_bitmap_start, sit_journal_count;
    uint32_t summary_start;
    struct { uint32_t segment, first_entry, entry_count; } current_data[3];
    /* Largest journals occupy 2,043 bytes in an ordinary 16 KiB summary. */
    struct { uint32_t nid, owner, addr; uint8_t version; } journal[157];
    struct { uint32_t segment; uint8_t record[74]; } sit_journal[26];
    uint32_t checkpoint_block, scratch_valid, scratch_address[F2_CACHE_KEYS];
    uint32_t mapped_nodes; /* Slots with a validated checkpoint mapping. */
    uint32_t last_data; /* Previous checked physical address, for SSA read-ahead only. */
    uint8_t summary_next; /* Rotate individual refills across the summary buffer. */
    uint8_t reading_data; /* Set while a single block of file contents is read, for a metadata cache. */
    uint8_t node_version[F2_CACHE_KEYS];
    uint8_t (*scratch)[F2_MAX_BLOCK];
    /* Plain reads and cluster decoding never need the address array together. */
    uint32_t data_blocks[F2_MAX_READ_BLOCKS];
    uint8_t read_order[F2_MAX_READ_BLOCKS];
    /* Both entries share one file key. A null decoded pointer invalidates
     * both, including when verification takes over either workspace. */
    const uint8_t *decoded, *previous;
    uint64_t decoded_first, previous_first;
    uint32_t decoded_ino, decoded_block, decoded_pages, decoded_mode;
    F2_READ_BLOCKS read_blocks; /* Install after a successful mount. */
    uint32_t read_limit; /* Maximum run in 4 KiB units, independent of block_size. */
    uint32_t straight_limit; /* The same for whole blocks that read_blocks puts straight into the caller's output. */
    /* Optional private transfer buffer, at least read_limit units. Its
     * contents expire at the next lower read. Never aliases caller output. */
    uint8_t *read_buffer;
    F2_READ_RUNS read_runs;
    F2_HASH hash;
    uint32_t *orphans; /* Sorted inode numbers, separate from reusable workspace. */
    F2_LOG_NODE *log; /* One allocation with five trailing arrays of log indices. */
    uint32_t *by_nid, *by_path, *by_name, *by_hash, *by_replaced;
    F2_DATA_RUN *runs;
    uint32_t *by_block; /* Trailing index into runs, ordered by physical block. */
    F2_RECOVERY recovery;
    const F2_PENDING *pending; /* NULL on a read-only volume. */
};

typedef struct {
    uint32_t ino;
    uint16_t length;
    uint8_t name[256]; /* exact UTF-8 bytes followed by NUL, no dot entries */
    uint8_t type; /* F2FS dentry type hint. Always validate an inode before opening it. */
} F2_ENTRY;

int f2_mount(F2_VOLUME *v, F2_READ_BLOCK read_block, void *context, uint64_t capacity,
             F2_RESERVE reserve, F2_SCRATCH *scratch, F2_GROW grow);
int f2_same_recovery(const F2_VOLUME *a, const F2_VOLUME *b);
int f2_volume_dirty(const F2_VOLUME *v);
int f2_inode(F2_VOLUME *v, uint32_t ino, F2_NODE *out);
/* Optional directory read-ahead. All returned inode numbers lie in the
 * same aligned group of 32 as ino. Non-NULL inline_bytes points to exactly
 * node->size bytes of a supported regular file. For ordinary block-backed
 * files, direct contains up to min(node->addresses, F2_DIRECT_COUNT)
 * raw addresses. They still require live and owner checks. Pointers expire on
 * callback return. The callback must not issue I/O. This can be the I/O bounce
 * buffer. F2_END means use f2_inode instead. Only F2_BATCH_IO indicates
 * a transfer failure that may be confined to an unrelated neighbor. */
#define F2_INODE_GROUP 32u
#define F2_BATCH_IO 10
#define F2_DIRECT_COUNT 4u
typedef struct {
    uint32_t block[F2_DIRECT_COUNT];
} F2_DIRECT;
typedef void (*F2_STORE_INODE)(void *context, const F2_NODE *node, int empty_ea,
                               const uint8_t *inline_bytes, const F2_DIRECT *direct);
/* Same callback lifetime for a single validated directory child. */
int f2_list_inode(F2_VOLUME *v, uint32_t ino, F2_NODE *out, F2_STORE_INODE store, void *context);
int f2_inode_batch(F2_VOLUME *v, uint32_t ino, uint8_t *buffer, uint32_t units,
                   F2_STORE_INODE store, void *context);
/* Read raw, aligned xattr entries with no header or terminator. Supply
 * F2_XATTR_MAX bytes of caller-owned scratch and discard it on error. */
int f2_xattrs(F2_VOLUME *v, const F2_NODE *node, uint8_t *storage, uint32_t capacity, uint32_t *used);
/* Return the raw path bytes without a terminator. On error *done is zero. */
int f2_readlink(F2_VOLUME *v, const F2_NODE *node, uint8_t *out, uint32_t capacity, uint32_t *done);
int f2_read(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint8_t *out, uint32_t length, uint32_t *done);
/* Logical byte ranges, clipped to the request and EOF. F2_END means more
 * ranges remain. Only the reported complete records may be consumed. */
typedef struct {
    uint64_t offset, length;
} F2_RANGE;
int f2_ranges(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint64_t length,
              void *out, uint32_t capacity, uint32_t *used, const volatile uint8_t *cancel);
/* File and volume block numbers for plain file data. The first VCN is
 * rounded down to the run containing the input VCN. LCN -1 is a hole.
 * A NULL output requests only the remaining count, leaving start intact. */
typedef struct {
    uint64_t next;
    int64_t lcn;
} F2_EXTENT;
int f2_extents(F2_VOLUME *v, const F2_NODE *node, uint64_t *start, void *out,
               uint32_t capacity, uint32_t *used, const volatile uint8_t *cancel);
/* Count data blocks for sparse or compressed files. Stop at logical EOF,
 * excluding address nodes and fs-verity metadata. No payload I/O. */
int f2_storage_size(F2_VOLUME *v, const F2_NODE *node, uint64_t *bytes, const volatile uint8_t *cancel);
/* The optional byte belongs to the caller for this synchronous call only.
 * Discard the entire output on failure, including cancellation. */
int f2_read_cancellable(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint8_t *out,
                        uint32_t length, uint32_t *done, const volatile uint8_t *cancel);
/* Optional addresses copied by F2_STORE_INODE for this exact inode on this
 * mount. Discard them on verification, just like the listed inode itself. */
int f2_read_listed(F2_VOLUME *v, const F2_NODE *node, uint64_t offset, uint8_t *out,
                   uint32_t length, uint32_t *done, const volatile uint8_t *cancel,
                   const F2_DIRECT *direct);
/* Opaque resumable cursor, 0 initially. Returns F2_END after the final entry. */
int f2_next(F2_VOLUME *v, const F2_NODE *dir, uint64_t *cursor, F2_ENTRY *out);
/* Probe only the buckets selected by the on-disk hash. F2_END is a hint
 * to fall back to the normal name comparison and recovery view. */
int f2_lookup_exact(F2_VOLUME *v, const F2_NODE *dir, const uint8_t *name, uint32_t length,
                    const uint8_t *key, uint32_t key_length, F2_ENTRY *out);
