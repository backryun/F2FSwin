/* SPDX-License-Identifier: GPL-3.0-only */
#include "f2lz4.h"
#include "f2core.h"
#include <string.h>

/* Build the unmodified upstream library without heap or CRT startup.
 * /Gy and /OPT:REF discard the unused entry points in the driver. */
#define LZ4_FREESTANDING 1
/* Keep even the unreferenced compressor within the WDK stack budget
 * while compiling the combined upstream source. Decoder is unaffected. */
#define LZ4_MEMORY_USAGE 10
#define LZ4_memcpy memcpy
#define LZ4_memmove memmove
#define LZ4_memset memset
#if defined(_MSC_VER)
#pragma warning(push)
/* Upstream lz4.c:580 copies bytes 0..3 of v[8] to 4..7 after two
 * 2-byte writes. WDK /analyze still emits the older MSVC false positive. */
#pragma warning(disable: 6385)
#endif
#include "vendor/lz4/lz4.c"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

_Static_assert(LZ4_VERSION_NUMBER == 11101, "Review LZ4 changes before updating");
#define F2_LZ4_LIMIT (F2_MAX_CLUSTER_PAGES * F2_BLOCK)
_Static_assert(LZ4_COMPRESSBOUND(F2_LZ4_LIMIT) <= INT_MAX, "LZ4 int size limit");

/* The safe decoder can accept offset zero and ignores the final match
 * nibble. Reject both for Linux F2FS. Walk only the input fields needed
 * to find them. Upstream checks match ranges and produces all output. */
static int valid_tokens(const uint8_t *src, uint32_t size)
{
    uint32_t pos = 0;
    while (pos < size) {
        uint32_t token = src[pos++];
        uint32_t literals = token >> 4;
        if (literals == 15) {
            uint32_t extra;
            do {
                if (pos == size)
                    return 0;
                extra = src[pos++];
                if (literals > size || extra > size - literals)
                    return 0;
                literals += extra;
            } while (extra == 255);
        }
        if (literals > size - pos)
            return 0;
        pos += literals;
        if (pos == size)
            return (token & 15u) == 0;
        if (size - pos < 2 || !(src[pos] | src[pos + 1]))
            return 0;
        pos += 2;
        if ((token & 15u) == 15u) {
            do {
                if (pos == size)
                    return 0;
            } while (src[pos++] == 255);
        }
    }
    return 0;
}

int f2_lz4_decode(const uint8_t *src, uint32_t src_size, uint8_t *dst, uint32_t dst_size)
{
    if (!src || !dst || !src_size || src_size > LZ4_COMPRESSBOUND(F2_LZ4_LIMIT) ||
        dst_size > F2_LZ4_LIMIT || !valid_tokens(src, src_size))
        return 0;
    return LZ4_decompress_safe((const char *)src, (char *)dst,
                               (int)src_size, (int)dst_size) == (int)dst_size;
}
