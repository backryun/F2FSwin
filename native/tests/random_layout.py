# SPDX-License-Identifier: GPL-3.0-only
"""Derive fragmented and sparse test layouts from the pinned sample."""

import hashlib
import struct
import zlib

BLOCK = 4096
FIRST = 8704
COUNT = 2048
START = 1024
FIRST_SUMMARY = 3584 + 9
FILE_HASH = "327ebca47b0cb611ada6dfcbcae6d404a8f42045c105bee023bb412e589eb291"
SAMPLE_HASH = "4e30f9a73c0719be93c35721d5fc0f739b24451b67742dda4e1b19f56aa7b6da"


def external_hole(sample):
    """Remove logical block 3000 of large.bin, below the first indirect node."""
    if hashlib.sha256(sample).hexdigest() != SAMPLE_HASH:
        raise ValueError("Unexpected source image for sparse layout")
    image = bytearray(sample)
    inode = 6901 * BLOCK
    # The inode has 873 addresses, followed by two 1018-slot direct nodes.
    # Slot 91 of the next leaf owns physical block 10680 in closed segment 12.
    struct.pack_into("<I", image, 8194 * BLOCK + 91 * 4, 0)
    struct.pack_into("<Q", image, inode + 24, 3332)  # 3327 data + 4 nodes + inode
    image[inode + 348:inode + 360] = bytes(12)  # invalidate the cached extent
    sit = 1536 * BLOCK + 12 * 74
    struct.pack_into("<H", image, sit, 0x5ff)  # warm data, 511 live blocks
    image[sit + 2 + 440 // 8] &= 0x7f
    # Both copies of the active checkpoint header cover the valid block count.
    for block in (512, 519):
        start = block * BLOCK
        struct.pack_into("<Q", image, start + 16, 3651)
        crc = zlib.crc32(image[start:start + BLOCK - 4], 0xf2f52010 ^ 0xffffffff) ^ 0xffffffff
        struct.pack_into("<I", image, start + BLOCK - 4, crc)
    return bytes(image)


def fragment(sample):
    # Logical pages 1024..3071 of folder/large.bin occupy four complete
    # closed segments. Interleave them one block at a time. The set of
    # live blocks, NAT mappings and current checkpoint summaries stay put.
    if hashlib.sha256(sample).hexdigest() != SAMPLE_HASH:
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
