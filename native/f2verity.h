/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include "f2core.h"

#define F2_VERITY_LEVELS 8u

/* Immutable for the lifetime of an open stream. Level 0 contains the
 * hashes of the file data. start[] stores byte offsets within the inode. */
typedef struct {
    uint8_t digest[64], root[64], salt[32];
    uint64_t start[F2_VERITY_LEVELS], size;
    uint32_t ino, block, bytes, hash_bytes, salt_bytes, levels;
} F2_VERITY;

int f2_open_verity(F2_VOLUME *v, const F2_NODE *node, F2_VERITY *proof);
int f2_read_verified(F2_VOLUME *v, const F2_NODE *node, const F2_VERITY *proof,
                     uint64_t offset, uint8_t *out, uint32_t length, uint32_t *done,
                     const volatile uint8_t *cancel);

/* A NULL count requests exactly one hidden metadata page. Payload reads
 * return the number of whole pages staged for verification before EOF. */
int f2_verity_pages(F2_VOLUME *v, const F2_NODE *node, uint64_t page, uint8_t *out,
                    uint32_t capacity, uint32_t *count, const volatile uint8_t *cancel);
