# SPDX-License-Identifier: GPL-3.0-only
"""Generate a fragmented copy of the pinned sample without changing file bytes."""

import hashlib
import struct

BLOCK = 4096
FIRST = 8704
COUNT = 2048
START = 1024
FIRST_SUMMARY = 3584 + 9
FILE_HASH = "327ebca47b0cb611ada6dfcbcae6d404a8f42045c105bee023bb412e589eb291"


def fragment(sample):
    # Logical pages 1024..3071 of folder/large.bin occupy four complete
    # closed segments. Interleave them one block at a time. The set of
    # live blocks, NAT mappings and current checkpoint summaries stay put.
    if hashlib.sha256(sample).hexdigest() != "4e30f9a73c0719be93c35721d5fc0f739b24451b67742dda4e1b19f56aa7b6da":
        raise ValueError("Unexpected source image for fragmented layout")
    image = bytearray(sample)
    extent = 6901 * BLOCK + 348
    if struct.unpack_from("<III", sample, extent) != (START, FIRST, COUNT):
        raise ValueError("Unexpected large.bin extent")
    image[extent:extent + 12] = bytes(12)
    nodes = {253: 8192, 254: 8193, 256: 8194}

    def summary(index):
        return (FIRST_SUMMARY + index // 512) * BLOCK + 7 * (index % 512)

    for i in range(COUNT):
        dest = (i % 4) * 512 + i // 4
        record = sample[summary(i):summary(i) + 7]
        nid, version, slot = struct.unpack("<IBH", record)
        pointer = nodes[nid] * BLOCK + slot * 4
        if version or slot >= 1018 or struct.unpack_from("<I", sample, pointer)[0] != FIRST + i:
            raise ValueError("Unexpected direct node or summary entry")
        struct.pack_into("<I", image, pointer, FIRST + dest)
        image[summary(dest):summary(dest) + 7] = record
        source = (FIRST + i) * BLOCK
        target = (FIRST + dest) * BLOCK
        image[target:target + BLOCK] = sample[source:source + BLOCK]
    return bytes(image)
