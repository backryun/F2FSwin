# SPDX-License-Identifier: GPL-3.0-only
"""Check both superblocks, cross-boundary reads and invalid sector geometry."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sector_fixture import HASHES, load
from test_core import BAD, OK, Image, bind, crc32, opened


def check(dll, block, logical, probe):
    raw = load(block, logical)
    bits = block.bit_length() - 1
    shift = logical.bit_length() - 1
    for start in (1024, block + 1024):
        assert struct.unpack_from("<III", raw, start + 8) == (shift, bits - shift, bits)
    for batch in (False, True):
        with opened(dll, Image(raw, batch=batch)) as volume:
            node = dict(volume.directory(volume.inode(3)))["probe.bin"]
            assert node.size == len(probe) and volume.digest(node) == hashlib.sha256(probe).hexdigest()
            for edge in (512, 4096, 16384, 131072, len(probe)):
                start = edge - 1
                assert volume.read(node, start, block + 3) == (OK, probe[start:start + block + 3])

    # Preserve checksums so the geometry check, not a CRC failure, rejects the volume.
    for sector_bits, per_block in ((8, bits - 8), (13, max(0, bits - 13)), (shift, bits - shift + 1)):
        image = Image(raw)
        for start in (1024, block + 1024):
            sb = bytearray(raw[start:start + 3072])
            struct.pack_into("<II", sb, 8, sector_bits, per_block)
            struct.pack_into("<I", sb, 3068, crc32(sb[:3068]))
            image.mutate(start, bytes(sb))
        with opened(dll, image, BAD):
            pass
    print(f"PASS F2FS block={block} logical={logical}: reads, EOF, invalid geometry")


if __name__ == "__main__":
    library = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(library)
    payload = bytes((i * 17 + i // 512 + i // 4096) % 251 for i in range(262144 + 137))
    for geometry in HASHES:
        check(library, *geometry, payload)
