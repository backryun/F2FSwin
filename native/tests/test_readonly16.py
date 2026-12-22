# SPDX-License-Identifier: GPL-3.0-only
"""16 KiB RO volumes use the full block for nodes, even with packed summaries."""

import ctypes as c
import hashlib
import lzma
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (
    BAD, FILE, FIXTURES, IO, NO_MEMORY, OK, SIT_RECORD_SIZE, UNSUPPORTED,
    Image, bind, crc32, opened, u32, walk,
)
from test_readonly import FILE_HASHES, READONLY, TracedImage, reject

BLOCK = 16384
PACKED = 0x10000
MAIN = 3074
INODE = 15873
DIRECT = 15869
FIRST = 3076
NAT = 2050 * BLOCK
SIT = 1026 * BLOCK
SEGMENTS = 25
IMAGES = {
    "readonly16": "b5512cb621de83e716d289cad8c3a8c7469da4ae9c81a21ee0b573345a27c4bd",
    "readonly16-packed": "060c6eb4d266e550dd027a72fc1db3b8a2b3cf2292103136f2b21c25bfacc797",
}
HASHES = FILE_HASHES | {"bulk.bin": "2d506659ba0b2d50b7d0fbaa723c06ccc6623e7f0e385eaf264e6defafe230a6"}


def super_fields(image, fields):
    for base in (1024, BLOCK + 1024):
        for field, value in fields.items():
            image.mutate(base + field, struct.pack("<I", value))


def check_files(dll, data, features):
    from test_sparse import ranges
    for base in (1024, BLOCK + 1024):
        assert u32(data, base + 2180) == features and u32(data, base + 64) == 0
        assert u32(data, base + 88) == u32(data, base + 92) == MAIN
    for batch in (False, True):
        image = TracedImage(data, batch=batch)
        if batch:
            image.flip(1024)  # Fall back to the copy at a 16 KiB stride.
        with opened(dll, image) as vol:
            info, label = vol.volume_info()
            assert label == "F2FS-RO16" and info[:2] == [len(data), features]
            files = dict(walk(vol, vol.inode(3)))
            assert {p: vol.digest(n) for p, n in files.items() if n.kind == FILE} == HASHES
            bulk = files["bulk.bin"]
            assert not bulk.sparse and ranges(vol, bulk) == [(0, bulk.size)]
            assert (bulk.block, bulk.addresses, bulk.size) == (INODE, 3945, 4096 * BLOCK + 137)
            assert u32(data, INODE * BLOCK + bulk.data_start) == FIRST
            assert u32(data, INODE * BLOCK + BLOCK - 44) == 8
            assert u32(data, NAT + 8 * 9 + 5) == DIRECT
            assert u32(data, DIRECT * BLOCK) == FIRST + bulk.addresses
            for page in (1, *range(510, 4096, 512), bulk.addresses, 4096):
                want = bytes([65 + (page - 1) % 26]) * 17 + bytes([65 + page % 26]) * 137
                assert vol.read(bulk, page * BLOCK - 17, 154) == (OK, want)
            assert vol.read(bulk, bulk.size - 1, 42) == (OK, b"O")
            assert vol.read(bulk, bulk.size + 1, 42) == (OK, b"")
            image.batches.clear()
            expected = b"".join(bytes([65 + i]) * BLOCK for i in range(8))
            assert vol.read(bulk, 0, 8 * BLOCK) == (OK, expected)
            if batch:
                assert (FIRST * 4, 32) in image.batches
                # A transport limit smaller than one filesystem block
                # must also apply to the single-page fallback.
                dll.set_read_limit(vol.handle, 3)
                image.batches.clear()
                assert vol.read(bulk, 0, len(expected)) == (OK, expected)
                assert not image.batches
                for units in (64, 128, 256):
                    dll.set_read_limit(vol.handle, units)
                    image.batches.clear()
                    pages = units // 4
                    expected = b"".join(bytes([65 + i % 26]) * BLOCK for i in range(pages + 2))
                    assert vol.read(bulk, 0, len(expected)) == (OK, expected)
                    assert (FIRST * 4, units) in image.batches
                    assert ((FIRST + pages) * 4, 8) in image.batches
                    assert max(count for _, count in image.batches) == units
            else:
                assert not image.batches
    print(f"PASS 16 KiB RO {features:#x}, four Linux hashes, eight segment edges, direct node and EOF.")


def check_journals(dll, data, packed):
    # Neither summary entry array establishes ownership. Make both journal
    # overrides mandatory, at the offset selected by the feature bit.
    offset = 3584 if packed else 14336
    nat_journal = 3 * BLOCK + offset
    sit_journal = 5 * BLOCK + offset
    record = NAT + 8 * 9
    image = Image(data)
    image.mutate(record, bytes(9))
    image.mutate(SIT, bytes(SIT_RECORD_SIZE))
    image.mutate(nat_journal, struct.pack("<HI", 1, 8) + data[record:record + 9])
    image.mutate(sit_journal, struct.pack("<HI", 1, 0) + data[SIT:SIT + SIT_RECORD_SIZE])
    with opened(dll, image) as vol:
        assert vol.volume_info()[0][4] == 1
        assert vol.read(vol.inode(4), 3945 * BLOCK, 1) == (OK, b"T")
    super_fields(image, {2180: READONLY | (0 if packed else PACKED)})
    reject(dll, image, "wrong journal offsets")
    for pos, limit in ((nat_journal, 38 if packed else 157), (sit_journal, 6 if packed else 26)):
        image = Image(data)
        image.mutate(pos, struct.pack("<H", limit + 1))
        reject(dll, image, "journal beyond summary")
    print("PASS RO NAT and SIT overrides and limits at journal offset", offset)


def check_checkpoint(dll, data, features):
    image = Image(data)
    super_fields(image, {2180: features & ~READONLY})
    reject(dll, image, "ordinary volume without an SSA")
    # Keep the first and last checkpoint blocks valid, including their CRCs.
    # A fastboot pack has the same number of summaries as a clean one, but
    # cannot establish a clean unmount for a read-only image.
    cp = 2 * BLOCK
    head = bytearray(data[cp:cp + BLOCK])
    assert u32(head, 132) == 0x81 and u32(head, 136) == 8 and u32(head, 164) == BLOCK - 4
    struct.pack_into("<I", head, 132, 0xa0)
    struct.pack_into("<I", head, BLOCK - 4, crc32(head[:-4]))
    image = Image(data)
    for index in (2, 9, 514, 521):
        for part in range(0, BLOCK, 4096):
            image.mutate(index * BLOCK + part, bytes(head[part:part + 4096]))
    reject(dll, image, "RO without a clean unmount")


def check_external_hole(dll, data):
    from test_sparse import allocated, ranges
    # Extend EOF into the next unallocated slot of the existing direct
    # node. All 4097 original data blocks and their SIT bits stay intact.
    image = Image(data, batch=True)
    end = 4097 * BLOCK
    image.mutate(INODE * BLOCK + 16, struct.pack("<Q", end + 1))
    with opened(dll, image) as vol:
        node = vol.inode(4)
        assert node.sparse and node.size == end + 1
        assert allocated(vol, node) == end and ranges(vol, node) == [(0, end)]
        assert vol.read(node, end, 2) == (OK, b"\0")
    print("PASS 16 KiB external trailing hole at a one-byte EOF boundary.")


def check_allocation(dll, data):
    # Reach both the fourth 4 KiB transfer of an inode and the first direct
    # node. A repeated owner and an unclaimed live bit must each fail mount.
    for at, value in (
        (INODE * BLOCK + 360 + 3944 * 4, FIRST),
        (DIRECT * BLOCK, FIRST),
        (DIRECT * BLOCK, 0),
        (DIRECT * BLOCK, FIRST + 4097),
        (DIRECT * BLOCK, INODE),
        (DIRECT * BLOCK + BLOCK - 20, 6),
        (DIRECT * BLOCK + BLOCK - 16, 2 << 3),
        (NAT + 8 * 9 + 1, 6),
    ):
        image = Image(data)
        image.mutate(at, struct.pack("<I", value))
        reject(dll, image, (at, value))
    image = Image(data)
    # Exchange a live SIT bit with a free one, keeping all counts intact.
    at = SIT + 8 * SIT_RECORD_SIZE + 2
    assert data[at] == 0xe0
    image.mutate(at, b"\xc8")
    reject(dll, image, "wrong SIT bits")
    for block in (3, 5, 1026, 2050, INODE, DIRECT):
        image = Image(data)
        image.failed.add(block * 4 + 3)
        reject(dll, image, "metadata last-quarter I/O", IO)
    for batch in (False, True):
        image = Image(data, batch=batch)
        image.failed.add(FIRST * 4 + 3)
        with opened(dll, image) as vol:
            bulk = vol.inode(4)
            assert vol.read(bulk, 0, BLOCK) == (IO, b"")
            image.failed.clear()
            assert vol.read(bulk, 0, BLOCK) == (OK, b"A" * BLOCK)
    print("PASS RO address conflicts, missing data, SIT, NAT, footer and last-quarter I/O failures.")


def check_limit(dll, data):
    image = Image(data)
    handle = dll.new_volume()
    assert handle
    try:
        dll.workspace_limit(handle, SEGMENTS * 64 - 1)
        assert dll.mount_image(handle, image.callback, len(data)) == NO_MEMORY
        dll.workspace_limit(handle, SEGMENTS * 64)
        assert dll.mount_image(handle, image.callback, len(data)) == OK
        assert dll.workspace_bytes(handle) == SEGMENTS * 64
    finally:
        dll.delete_volume(handle)

    # The unused SIT already has enough zero entries to describe the extra
    # free segments. No read beyond the original image is allowed.
    limit = 36864
    for count, status in ((limit, OK), (limit + 1, UNSUPPORTED)):
        blocks = MAIN + count * 512
        image = Image(data, capacity=blocks * BLOCK)
        super_fields(image, {36: blocks, 44: count, 48: count + 6, 68: count})
        with opened(dll, image, status) as vol:
            assert dll.workspace_bytes(vol.handle) == (count * 64 if status == OK else 0)
    print("PASS 16 KiB RO bitmap allocation failure, retry, synthetic 288 GiB main area and one segment over.")


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    for stem, sha in IMAGES.items():
        with lzma.open(FIXTURES / f"{stem}-7.3.8.img.xz") as source:
            data = source.read((256 << 20) + 1)
        assert len(data) == 256 << 20 and hashlib.sha256(data).hexdigest() == sha
        packed = stem.endswith("-packed")
        features = READONLY | (PACKED if packed else 0)
        check_files(dll, data, features)
        check_checkpoint(dll, data, features)
        check_journals(dll, data, packed)
        check_external_hole(dll, data)
        check_allocation(dll, data)
        if not packed:
            check_limit(dll, data)
        del data


if __name__ == "__main__":
    main()
