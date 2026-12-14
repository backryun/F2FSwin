/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <stdint.h>

/* Independent LZO1X or LZO-RLE block. Buffers must not overlap. A return
 * value of 1 means all input was consumed and exactly dst_size bytes were
 * produced. On failure (0) discard the entire destination. */
int f2_lzo_decode(const uint8_t *src, uint32_t src_size, uint8_t *dst, uint32_t dst_size);
