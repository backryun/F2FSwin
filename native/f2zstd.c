/* SPDX-License-Identifier: GPL-3.0-only */
#include "f2zstd.h"
#include "f2core.h"

/* The decoder uses only the caller's workspace. Leave the upstream
 * allocation-backed entry points without an allocator. */
#define ZSTD_DEPS_MALLOC
#define ZSTD_malloc(size) ((void)(size), (void *)0)
#define ZSTD_calloc(count, size) ((void)(count), (void)(size), (void *)0)
#define ZSTD_free(address) ((void)(address))
#define XXH_NO_STDLIB
#define DYNAMIC_BMI2 0
#define NDEBUG /* Avoid a CRT assertion handler in the third-party decoder. */

#if defined(_MSC_VER)
#pragma warning(push)
/* Upstream FSE explicitly compares compile-time bit-container widths. */
#pragma warning(disable: 6326)
#endif
#include "vendor/zstd/zstddeclib.c"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

_Static_assert(ZSTD_VERSION_NUMBER == 10600, "Review Zstd changes before updating");
_Static_assert(ZSTD_DISABLE_ASM && !DYNAMIC_BMI2 && !ZSTD_LEGACY_SUPPORT && !ZSTD_TRACE,
               "Check the kernel decoder build settings");
#define F2_ZSTD_MAX_CLUSTER (F2_MAX_CLUSTER_PAGES * F2_BLOCK)
_Static_assert(sizeof(ZSTD_DCtx) <= F2_WORKSPACE_LIMIT - 2u * F2_ZSTD_MAX_CLUSTER,
               "Zstd context exceeds the reserved workspace budget");

uint32_t f2_zstd_workspace_size(void)
{
    _Static_assert(sizeof(ZSTD_DCtx) <= UINT32_MAX, "Zstd workspace size overflow");
    return (uint32_t)ZSTD_estimateDCtxSize();
}

int f2_zstd_decode(const uint8_t *src, uint32_t src_size, uint8_t *dst, uint32_t dst_size,
                   void *workspace, uint32_t workspace_size)
{
    if (!src || !src_size || !dst || !dst_size || dst_size > F2_ZSTD_MAX_CLUSTER ||
        src_size >= dst_size || !workspace || (uintptr_t)workspace % 8 != 0 ||
        workspace_size < f2_zstd_workspace_size())
        return 0;

    ZSTD_FrameHeader header;
    if (ZSTD_getFrameHeader(&header, src, src_size) != 0 ||
        header.frameType != ZSTD_frame || header.dictID != 0 ||
        header.windowSize > dst_size ||
        (header.frameContentSize != ZSTD_CONTENTSIZE_UNKNOWN && header.frameContentSize != dst_size) ||
        ZSTD_findFrameCompressedSize(src, src_size) != src_size)
        return 0;

    ZSTD_DCtx *ctx = ZSTD_initStaticDCtx(workspace, workspace_size);
    return ctx && ZSTD_decompressDCtx(ctx, dst, dst_size, src, src_size) == dst_size;
}
