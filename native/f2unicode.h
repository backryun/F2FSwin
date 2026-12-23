/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include <stdint.h>

#define F2_KEY_BYTES 255u

/* Fold one UTF-16 component to a UTF-8 key, using Unicode 12.1. The
 * caller supplies F2_KEY_BYTES. Positive lengths exclude the final NUL.
 * Zero requests an exact match (empty or too long after folding).
 * A negative value means the original name is not a valid component. */
int f2_fold_name(const uint16_t *name, uint32_t units, uint8_t *out);

/* Same key and return convention for a length-delimited disk name. */
int f2_fold_utf8(const uint8_t *name, uint32_t bytes, uint8_t *out);

/* Decode one scalar value. Return its length, or zero for invalid UTF-8. */
uint32_t f2_decode_utf8(const uint8_t *text, uint32_t bytes, uint32_t *cp);
