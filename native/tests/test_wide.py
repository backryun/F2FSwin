# SPDX-License-Identifier: GPL-3.0-only
"""Exercise compression and fs-verity together on Linux 7.3.8 and 7.4 with 16 KiB pages."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_wide_fixture import BLOCK, FORMATS, VERITY, contents
from test_core import (
    BAD, BLOCK_SIZE, CANCELLED, INTEGRITY, IO, NO_MEMORY, OK, UNSUPPORTED,
    Image, Node, bind, crc32, fixture, opened, u32, walk,
)
from test_verity import FILL, checked_read, metadata_start, open_verity, reference

SALT = bytes.fromhex("00112233445566778899aabbccddeeff")
COMPRESS_ADDR = 0xfffffffe
IMAGES = {
    "wide-7.3.8": "dcdbee3f80e87dbe08f0d541ecb2644fb13072452c118f06230c99cfafad7d33",
    "wide-7.4": "d1c88ac50ceb514ae280b2eda19f1f6113dd435a2d7c63b2b8cb0ca6717dd6e0",
}
HEADER = 24


def disk_offset(raw, node, logical):
    # This fixture keeps all data and verity metadata pointers in the inode.
    index, skip = divmod(logical, BLOCK)
    assert not node.inline_data and index < node.addresses
    address = u32(raw, node.block * BLOCK + node.data_start + 4 * index)
    assert u32(raw, 1024 + 92) <= address < len(raw) // BLOCK
    return address * BLOCK + skip


def compressed_pages(raw, node):
    start = node.block * BLOCK + node.data_start
    slots = struct.unpack_from(f"<{node.cluster_pages}I", raw, start)
    assert slots[0] == COMPRESS_ADDR
    count = sum(0 < value < COMPRESS_ADDR for value in slots[1:])
    assert count and all(value in (0, 0xffffffff) for value in slots[count + 1:])
    pages = [disk_offset(raw, node, i * BLOCK) for i in range(1, count + 1)]
    packed = b"".join(raw[p:p + BLOCK] for p in pages)
    length, checksum = struct.unpack_from("<II", packed)
    assert (count - 1) * BLOCK < HEADER + length <= len(packed)
    assert checksum == crc32(packed[HEADER:HEADER + length])
    return pages


def check_tree(volume, raw, node, expected, algorithm, size):
    tree, descriptor, digest = reference(expected, algorithm, size, SALT)
    start = metadata_start(node)
    stored = tree + descriptor
    for offset in range(0, len(stored), BLOCK):
        address = disk_offset(raw, node, start + offset)
        part = stored[offset:offset + BLOCK]
        assert raw[address:address + len(part)] == part, (node.ino, size, offset)
    proof = open_verity(volume, node)
    assert bytes(proof)[:64] == digest
    # An unaligned read can span several verification blocks in the same page.
    for offset in (size - 9, BLOCK - 11, 256 * BLOCK - 13, node.size - 5):
        got, _ = checked_read(volume, node, offset, BLOCK + 17, context=proof)
        assert got == expected[offset:offset + BLOCK + 17]


def check_files(dll, raw, files):
    for batch in (False, True):
        with opened(dll, Image(raw, batch=batch)) as vol:
            assert vol.volume_info()[1] == "F2FS-WIDE" and u32(raw, 1024 + 16) == 14
            nodes = dict(walk(vol, vol.inode(3)))
            assert nodes.keys() == files.keys()
            for name, node in nodes.items():
                expected = files[name]
                assert node.size == len(expected) and not node.unsupported, name
                assert node.verity == (name in VERITY)
                assert bool(node.cluster_pages) == (name in FORMATS)
                if name in FORMATS:
                    algorithm, log = FORMATS[name]
                    assert node.cluster_pages == 1 << log
                    codec = {"lz4": 1, "lzo": 8, "lzo-rle": 16, "zstd": 4}[algorithm.split(":")[0]]
                    assert node.compression == codec | 2
                    packed = compressed_pages(raw, node)
                    assert len(packed) == {"lz4.cmp": 3, "lz4hc.cmp": 2, "zstd.cmp": 3}.get(name, 1)
                    offset = (BLOCK << log) - 7
                    assert vol.read(node, offset, 211) == (OK, expected[offset:offset + 211])
                if name in VERITY:
                    check_tree(vol, raw, node, expected, *VERITY[name])
                assert vol.digest(node) == hashlib.sha256(expected).hexdigest(), name
    print("PASS 16 KiB single and batched reads, five compressed files, "
          "1 to 16 KiB Merkle trees, descriptors, measurements and file hashes.")
    return nodes


def check_faults(dll, raw, nodes, files):
    compressed, verified = nodes["zstd.cmp"], nodes["v16384.bin"]
    pages = compressed_pages(raw, compressed)
    assert len(pages) >= 2 and compressed.cluster_pages == 256
    start = metadata_start(verified)
    # 259 data blocks, two leaf blocks of SHA-512 digests and a root block.
    assert 256 * BLOCK < verified.size <= 512 * BLOCK
    root = disk_offset(raw, verified, start)
    descriptor = disk_offset(raw, verified, start + 3 * BLOCK)
    for target, offset in (
        (disk_offset(raw, verified, BLOCK - 1), 0),
        (root + BLOCK - 1, 0),
        (disk_offset(raw, verified, start + 2 * BLOCK - 1), 0),
        (disk_offset(raw, verified, start + 3 * BLOCK - 1), 256 * BLOCK),
        (descriptor + 16, 0),
    ):
        image = Image(raw, batch=True)
        image.flip(target)
        with opened(dll, image) as vol:
            assert checked_read(vol, verified, offset, 27, INTEGRITY)[1] == bytes([FILL]) * 27
            image.modified.clear()
            assert vol.read(verified, offset, 27) == (OK, files["v16384.bin"][offset:offset + 27])

    # All three 1 KiB leaf blocks share the root's 16 KiB page. Damage to
    # leaf 2 must only reject reads that actually depend on that leaf.
    small = nodes["v1024.bin"]
    image = Image(raw)
    image.flip(disk_offset(raw, small, metadata_start(small) + 2 * 1024 + 73))
    with opened(dll, image) as vol:
        proof = open_verity(vol, small)
        assert checked_read(vol, small, 0, 9, context=proof)[0] == files["v1024.bin"][:9]
        result = checked_read(vol, small, 32 * 1024, 9, INTEGRITY, context=proof)
        assert result[1] == bytes([FILL]) * 9

    image = Image(raw)
    image.mutate(descriptor + 2, b"\x0f")
    with opened(dll, image) as vol:
        open_verity(vol, verified, UNSUPPORTED)

    for offset, change in ((4, None), (BLOCK - 1, None), (0, len(pages) * BLOCK - HEADER + 1),
                           (0, (len(pages) - 1) * BLOCK - HEADER)):
        image = Image(raw)
        if change is None:
            image.flip(pages[0] + offset)
        else:
            image.mutate(pages[0] + offset, struct.pack("<I", change))
        with opened(dll, image) as vol:
            assert checked_read(vol, compressed, 0, 27, BAD)[1] == bytes([FILL]) * 27
            image.modified.clear()
            assert vol.read(compressed, 0, 27) == (OK, files["zstd.cmp"][:27])
    print("PASS 16 KiB payload, tree, descriptor, compression checksum and length errors, guarded retries.")


def check_workspace(dll, raw, nodes, files):
    node = nodes["zstd.cmp"]
    pages = compressed_pages(raw, node)
    required = (len(pages) + node.cluster_pages) * BLOCK + dll.f2_zstd_workspace_size()
    image = Image(raw, batch=True)
    with opened(dll, image) as vol:
        dll.workspace_limit(vol.handle, required - 1)
        assert vol.read(node, 0, 65) == (NO_MEMORY, b"")
        assert dll.workspace_bytes(vol.handle) == 0
        dll.workspace_limit(vol.handle, required)
        assert vol.read(node, 0, 65) == (OK, files["zstd.cmp"][:65])
        assert dll.workspace_bytes(vol.handle) == required
        # A hit avoids I/O. Reusing the buffer for verification evicts it.
        image.failed.add((pages[-1] + BLOCK - 1) // BLOCK_SIZE)
        assert vol.read(node, BLOCK, 65) == (OK, files["zstd.cmp"][BLOCK:BLOCK + 65])
        assert vol.read(nodes["v8192.bin"], 0, 65) == (OK, files["v8192.bin"][:65])
        assert vol.read(node, 0, 65) == (IO, b"")
        image.failed.clear()
        assert vol.read(node, 0, 65) == (OK, files["zstd.cmp"][:65])

    protected = nodes["v16384.bin"]
    with opened(dll, Image(raw)) as vol:
        # One page of data, two levels, one salted SHA-512 input.
        budget = 4 * BLOCK + 128
        dll.workspace_limit(vol.handle, budget - 1)
        assert vol.read(protected, 0, 65) == (NO_MEMORY, b"")
        dll.workspace_limit(vol.handle, budget)
        assert vol.read(protected, 0, 65) == (OK, files["v16384.bin"][:65])
        assert dll.workspace_bytes(vol.handle) == budget

    for name, address in (("zstd.cmp", pages[-1]), ("v16384.bin", disk_offset(raw, protected, 0)),
                          ("v16384.bin", disk_offset(raw, protected, metadata_start(protected)))):
        target = (address + BLOCK - 1) // BLOCK_SIZE
        flag = c.c_uint8()

        class CancelLastUnit(Image):
            def read_block(self, context, index, dest):
                result = super().read_block(context, index, dest)
                if index == target:
                    flag.value = 1
                return result

        with opened(dll, CancelLastUnit(raw)) as vol:
            current = nodes[name]
            assert checked_read(vol, current, 0, 65, CANCELLED, cancel=flag)[1] == bytes([FILL]) * 65
            vol.image.failed.add(target)
            assert vol.read(current, 0, 65) == (IO, b"")
            vol.image.failed.clear()
            assert vol.read(current, 0, 65) == (OK, files[name][:65])
    print("PASS 4 MiB cluster allocation limit, cache eviction, final 4 KiB I/O failures and cancellation.")


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.f2_zstd_workspace_size.argtypes = []
    dll.f2_zstd_workspace_size.restype = c.c_uint32
    dll.f2_open_verity.argtypes = [c.c_void_p, c.POINTER(Node), c.c_void_p]
    dll.f2_open_verity.restype = c.c_int
    dll.f2_read_verified.argtypes = [
        *dll.f2_read_cancellable.argtypes[:2], c.c_void_p, *dll.f2_read_cancellable.argtypes[2:],
    ]
    dll.f2_read_verified.restype = c.c_int
    files = contents()
    for stem, digest in IMAGES.items():
        raw = fixture(stem)
        assert hashlib.sha256(raw).hexdigest() == digest
        nodes = check_files(dll, raw, files)
        check_faults(dll, raw, nodes, files)
        check_workspace(dll, raw, nodes, files)
        print(f"PASS {stem}.")


if __name__ == "__main__":
    main()
