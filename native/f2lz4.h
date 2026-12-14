/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <stdint.h>

/* The caller supplies nonoverlapping buffers of the stated sizes. Success
 * consumes all input and fills the entire output. Discard output on failure. */
int f2_lz4_decode(const uint8_t *src, uint32_t src_size, uint8_t *dst, uint32_t dst_size);
