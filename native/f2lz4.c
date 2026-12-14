#include "f2lz4.h"

#define LZ4_LENGTH_EXTENSION 15u
#define LZ4_MIN_MATCH 4u
#define LZ4_LAST_LITERALS 5u
#define LZ4_LAST_MATCH_DISTANCE 12u

/* Bound the count as each extension byte is added, before copying anything. */
static int read_length(const uint8_t *src, uint32_t size, uint32_t *pos,
                       uint32_t nibble, uint32_t base, uint32_t limit, uint32_t *length)
{
    uint32_t count = nibble + base;
    if (count > limit)
        return 0;
    if (nibble == LZ4_LENGTH_EXTENSION) {
        uint32_t extra;
        do {
            if (*pos == size)
                return 0;
            extra = src[(*pos)++];
            if (extra > limit - count)
                return 0;
            count += extra;
        } while (extra == 255);
    }
    *length = count;
    return 1;
}

int f2_lz4_decode(const uint8_t *src, uint32_t src_size, uint8_t *dst, uint32_t dst_size)
{
    /* Independent LZ4 blocks as produced by the Linux compressor. */
    if (!src || !dst)
        return 0;

    uint32_t input = 0;
    uint32_t output = 0;
    while (input < src_size) {
        const uint32_t token = src[input++];
        const uint32_t match_nibble = token & 15u;
        uint32_t literals;
        if (!read_length(src, src_size, &input, token >> 4, 0, dst_size - output, &literals) ||
            literals > src_size - input)
            return 0;

        for (uint32_t i = 0; i < literals; ++i)
            dst[output + i] = src[input + i];
        input += literals;
        output += literals;

        if (input == src_size) {
            /* Linux encodes the last sequence with an unused low nibble of 0.
             * A block with a match must finish with at least five literals. */
            return match_nibble == 0 && output == dst_size &&
                (literals == output || literals >= LZ4_LAST_LITERALS);
        }

        if (src_size - input < 2 || dst_size - output < LZ4_LAST_MATCH_DISTANCE)
            return 0;
        const uint32_t distance = src[input] | ((uint32_t)src[input + 1] << 8);
        input += 2;
        if (distance == 0 || distance > output)
            return 0;

        uint32_t match;
        if (!read_length(src, src_size, &input, match_nibble, LZ4_MIN_MATCH,
                         dst_size - output - LZ4_LAST_LITERALS, &match))
            return 0;

        /* Later bytes in an overlapping match can use bytes generated here. */
        const uint32_t source = output - distance;
        for (uint32_t i = 0; i < match; ++i)
            dst[output + i] = dst[source + i];
        output += match;
    }
    return 0;
}
