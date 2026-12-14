/* SPDX-License-Identifier: GPL-3.0-only */
#include "f2lzo.h"
#include "f2core.h"

/* Build only the bounds-checked LZO1X decoder. The optional RLE extension
 * is local to this translation unit. See vendor/minilzo/README.md. */
#define LZO_CFG_FREESTANDING 1
#define MINILZO_CFG_SKIP_LZO_PTR 1
#define MINILZO_CFG_SKIP_LZO_UTIL 1
#define MINILZO_CFG_SKIP_LZO_STRING 1
#define MINILZO_CFG_SKIP_LZO_INIT 1
#define MINILZO_CFG_SKIP_LZO1X_1_COMPRESS 1
#define MINILZO_CFG_SKIP_LZO1X_DECOMPRESS 1
#define F2FSWIN_LZO 1
#include "vendor/minilzo/minilzo.c"

_Static_assert(MINILZO_VERSION == 0x20a0, "Review miniLZO updates and the LZO-RLE extension");
_Static_assert(LZO1X_MEM_DECOMPRESS == 0, "Decoder needs workspace");

#define F2_LZO_INPUT_LIMIT (F2_MAX_CLUSTER_BYTES + F2_MAX_CLUSTER_BYTES / 16u + 128u)

int f2_lzo_decode(const uint8_t *src, uint32_t src_size, uint8_t *dst, uint32_t dst_size)
{
    if (!src || !dst || src_size < 3 || src_size > F2_LZO_INPUT_LIMIT ||
        dst_size > F2_MAX_CLUSTER_BYTES)
        return 0;
    lzo_uint produced = dst_size;
    int status = lzo1x_decompress_safe(src, src_size, dst, &produced, NULL);
    return status == LZO_E_OK && produced == dst_size;
}
