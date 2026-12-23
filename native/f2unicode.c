/* SPDX-License-Identifier: GPL-3.0-only */
#include "f2unicode.h"
#include <string.h>

typedef struct {
    uint32_t code;
    uint16_t offset, count;
} F2_MAPPING;

typedef struct {
    uint32_t first, last;
    uint8_t value;
} F2_PROPERTY;

#include "vendor/unicode/ucd_12_1.h"

static const F2_MAPPING *mapping(uint32_t cp)
{
    uint32_t lo = 0, hi = sizeof(mappings) / sizeof(mappings[0]);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (cp < mappings[mid].code)
            hi = mid;
        else if (cp > mappings[mid].code)
            lo = mid + 1;
        else
            return &mappings[mid];
    }
    return NULL;
}

static uint8_t property(uint32_t cp)
{
    if (cp < 0xad) return 0;
    uint32_t lo = 0, hi = sizeof(properties) / sizeof(properties[0]);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (cp < properties[mid].first)
            hi = mid;
        else if (cp > properties[mid].last)
            lo = mid + 1;
        else
            return properties[mid].value;
    }
    return 0;
}

typedef struct {
    uint8_t *data;
    uint32_t length;
    uint32_t marks;
    uint8_t order[F2_KEY_BYTES];
} F2_KEY;

static uint32_t width(uint32_t cp)
{
    return cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
}

/* Stable canonical ordering. The class is stored once per output byte
 * so even a four-byte combining mark always moves as a unit. */
static void append(F2_KEY *key, uint32_t cp)
{
    uint8_t cls = property(cp);
    if (cls == 255) {
        key->marks = key->length;
        return;
    }
    uint32_t n = width(cp);
    if (key->length + n >= F2_KEY_BYTES) {
        key->length = F2_KEY_BYTES;
        return;
    }
    uint32_t pos = key->length;
    if (cls == 0) {
        key->marks = pos + n;
    } else {
        while (pos > key->marks && key->order[pos - 1] > cls)
            --pos;
        if (pos < key->length) {
            memmove(key->data + pos + n, key->data + pos, key->length - pos);
            memmove(key->order + pos + n, key->order + pos, key->length - pos);
        }
        memset(key->order + pos, cls, n);
    }
    key->length += n;
    static const uint8_t lead[] = {0, 0, 0xc0, 0xe0, 0xf0};
    for (uint32_t i = n - 1; i; --i) {
        key->data[pos + i] = (uint8_t)(0x80 | (cp & 63));
        cp >>= 6;
    }
    key->data[pos] = (uint8_t)(lead[n] | cp);
}

static void expand(F2_KEY *key, uint32_t cp)
{
    if (cp < 128) {
        append(key, cp >= 'A' && cp <= 'Z' ? cp + 32 : cp);
    } else if (cp >= 0xac00 && cp <= 0xd7a3) {
        /* Hangul syllables consist of a leading consonant, a vowel and
         * an optional trailing consonant (Unicode section 3.12). */
        uint32_t index = cp - 0xac00;
        append(key, 0x1100 + index / (21 * 28));
        append(key, 0x1161 + (index / 28) % 21);
        if (index % 28) append(key, 0x11a7 + index % 28);
    } else {
        const F2_MAPPING *m = mapping(cp);
        if (!m) {
            append(key, cp);
            return;
        }
        for (uint32_t i = 0; i < m->count; ++i)
            append(key, scalars[m->offset + i]);
    }
}

static int finish(F2_KEY *key)
{
    /* The Linux lookup buffer also has to fit the trailing NUL. */
    if (key->length == F2_KEY_BYTES) key->length = 0;
    key->data[key->length] = 0;
    return (int)key->length;
}

int f2_fold_name(const uint16_t *name, uint32_t units, uint8_t *out)
{
    if (!out || !name || !units || units > F2_KEY_BYTES) return -1;
    F2_KEY key = {0};
    key.data = out;
    uint32_t original = 0;
    for (uint32_t i = 0; i < units; ++i) {
        uint32_t cp = name[i];
        if (cp == 0 || (cp >= 0xdc00 && cp <= 0xdfff)) return -1;
        if (cp >= 0xd800 && cp <= 0xdbff) {
            if (++i == units || name[i] < 0xdc00 || name[i] > 0xdfff) return -1;
            cp = 0x10000 + (cp - 0xd800) * 1024 + (name[i] - 0xdc00);
        }
        original += width(cp);
        if (original > F2_KEY_BYTES) return -1;
        if (key.length < F2_KEY_BYTES) expand(&key, cp);
    }
    return finish(&key);
}

uint32_t f2_decode_utf8(const uint8_t *text, uint32_t bytes, uint32_t *cp)
{
    if (!bytes) return 0;
    uint32_t c = text[0], n = 1;
    if (c >= 0x80) {
        if (c < 0xc2 || c > 0xf4) return 0;
        n = c < 0xe0 ? 2u : c < 0xf0 ? 3u : 4u;
        if (bytes < n) return 0;
        c &= 0x7fu >> n;
        for (uint32_t i = 1; i < n; ++i) {
            if ((text[i] & 0xc0) != 0x80) return 0;
            c = (c << 6) | (text[i] & 63u);
        }
        if (width(c) != n || (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) return 0;
    }
    *cp = c;
    return n;
}

int f2_fold_utf8(const uint8_t *name, uint32_t bytes, uint8_t *out)
{
    if (!name || !out || !bytes || bytes > F2_KEY_BYTES) return -1;
    F2_KEY key = {0};
    key.data = out;
    for (uint32_t i = 0; i < bytes;) {
        uint32_t cp, n = f2_decode_utf8(name + i, bytes - i, &cp);
        if (!n || !cp) return -1;
        i += n;
        if (key.length < F2_KEY_BYTES) expand(&key, cp);
    }
    return finish(&key);
}
