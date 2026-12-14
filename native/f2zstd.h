/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#include <stdint.h>

/* One dictionary-free Zstd frame per F2FS cluster. Buffers must not overlap.
 * A caller owns the 8-byte aligned workspace and may reuse it after any return.
 * On failure, discard the output buffer. */
uint32_t f2_zstd_workspace_size(void);
int f2_zstd_decode(const uint8_t *src, uint32_t src_size, uint8_t *dst, uint32_t dst_size,
                   void *workspace, uint32_t workspace_size);
