# SPDX-License-Identifier: GPL-3.0-only
"""Verify Linux 7.3.8 fs-verity over decompressed 4 KiB and 16 KiB F2FS pages."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import active_nodes
from make_combined4k_fixture import SALT, payload
from make_wide_fixture import BLOCK, COMBINED, COMBINED_STEM, FORMATS, contents
from test_core import (
    BAD, BLOCK_SIZE, CANCELLED, INTEGRITY, IO, NO_MEMORY, OK, Image, Node,
    bind, crc32, fixture, opened, u32, walk,
)
from test_verity import FILL, checked_read, metadata_start, open_verity, reference
from test_wide import COMPRESS_ADDR, HEADER, check_tree, compressed_pages, disk_offset


IMAGES_4K = {
    "combined4k-7.3.8": "f49eb811e8837b112901ef2db12548e242e33900caf268ebe10f61d1ffceaf2f",
    "combined4k-7.4": "fe701a3f6bdb9a8fd182c036247dff838253969455ed5a77c2b22846a5bf244f",
}


def check_4k(dll, stem):
    raw = fixture(stem)
    assert hashlib.sha256(raw).hexdigest() == IMAGES_4K[stem]
    data = payload()
    tree, descriptor, digest = reference(data, 1, BLOCK_SIZE, bytes.fromhex(SALT))
    assert digest[:32].hex() == "71e8ca0e73667b4781f4622a0b9443d8206d6089a11dd11608cd18f6c38108df"
    with opened(dll, Image(raw, batch=True)) as vol:
        node = dict(walk(vol, vol.inode(3)))["deep.cmp"]
        assert node.verity and node.cluster_pages == 4 and not node.unsupported
        assert node.size == len(data) and node.addresses < 1024
        assert u32(raw, node.block * BLOCK_SIZE + node.data_start) == COMPRESS_ADDR
        proof = open_verity(vol, node)
        assert bytes(proof)[:64] == digest
        assert vol.digest(node) == hashlib.sha256(data).hexdigest()
        for end in (node.addresses * BLOCK_SIZE, 1024 * BLOCK_SIZE, node.size):
            got, _ = checked_read(vol, node, end - 13, 73, context=proof)
            assert got == data[end - 13:end + 60]
    print(f"PASS {stem}, 4 KiB LZ4 and verity across the inode, direct node, plain tail and EOF.")

    nid = u32(raw, node.block * BLOCK_SIZE + 4052)
    owner, direct = active_nodes(raw)[nid]
    assert owner == node.ino
    slots = direct * BLOCK_SIZE + 4 * (metadata_start(node) // BLOCK_SIZE - node.addresses)
    blocks = struct.unpack_from("<11I", raw, slots)
    stored = b"".join(raw[i * BLOCK_SIZE:(i + 1) * BLOCK_SIZE] for i in blocks)
    assert stored.startswith(tree + descriptor)
    check_packed_tree(dll, raw, node, slots, blocks, tree, data)


def check_packed_tree(dll, raw, node, slots, blocks, tree, data):
    # Linux stored the tree as plain pages. Model a compressed cluster of
    # four leaves in memory. A single LZ4 match repeats 26 SHA-256 hashes.
    def extension(n):
        return b"\xff" * (n // 255) + bytes([n % 255])

    plain = tree[4 * BLOCK_SIZE:8 * BLOCK_SIZE]
    period = 26 * 32
    assert plain[period:] == plain[:-period]
    header = b"\xff" + extension(period - 15)
    packed = bytearray(header + plain[:period] + struct.pack("<H", period)
                       + extension(len(plain) - period - 5 - 19) + b"\x50" + plain[-5:])
    image = Image(raw, batch=True)
    image.mutate(slots + 4 * 4, struct.pack("<4I", COMPRESS_ADDR, blocks[5], 0xffffffff, 0xffffffff))
    offset = 3 * 128 * BLOCK_SIZE  # One root block precedes the leaves.
    with opened(dll, image) as vol:
        proof = open_verity(vol, node)
        for status in (OK, INTEGRITY):
            frame = struct.pack("<II16x", len(packed), crc32(packed)) + packed
            image.mutate(blocks[5] * BLOCK_SIZE, frame.ljust(BLOCK_SIZE, b"\0"))
            got, region = checked_read(vol, node, offset, 23, status, context=proof)
            if status == OK:
                assert got == data[offset:offset + 23]
            else:
                assert region == bytes([FILL]) * 23
            packed[len(header)] ^= 1
    print("PASS synthetic compressed Merkle leaves, including a changed hash with a valid CRC.")


def check_files(dll, raw, files):
    with opened(dll, Image(raw, batch=True)) as vol:
        nodes = dict(walk(vol, vol.inode(3)))
        assert nodes.keys() == files.keys() and COMBINED.keys() == FORMATS.keys()
        for name, (algorithm, size) in COMBINED.items():
            node = nodes[name]
            expected = files[name]
            boundary = BLOCK << FORMATS[name][1]
            assert node.verity and node.cluster_pages * BLOCK == boundary and not node.unsupported, name
            assert node.size == len(expected) == boundary + 137
            compressed_pages(raw, node)  # Physical marker and compressed payload CRC.
            tail = disk_offset(raw, node, boundary)
            assert raw[tail:tail + 137] == expected[boundary:]
            check_tree(vol, raw, node, expected, algorithm, size)
            assert vol.digest(node) == hashlib.sha256(expected).hexdigest(), name
            proof = open_verity(vol, node)
            for offset in (boundary - 37, boundary, node.size - 1, node.size, node.size + 1):
                got, _ = checked_read(vol, node, offset, 211, context=proof)
                assert got == expected[offset:offset + 211], (name, offset)
    print("PASS five Linux compressed files with fs-verity, Merkle trees, measurements, raw tails and EOF.")
    return nodes


def check_integrity(dll, raw, node, expected):
    # Change one literal in the first LZ4 sequence without altering the stream
    # layout. A correct new cluster CRC still cannot satisfy the pinned root.
    pages = compressed_pages(raw, node)
    packed = b"".join(raw[pos:pos + BLOCK] for pos in pages)
    payload = bytearray(packed[HEADER:HEADER + u32(packed, 0)])
    literal = payload.index(expected[:256])
    payload[literal] ^= 1
    assert HEADER + literal < BLOCK
    image = Image(raw, batch=True)
    with opened(dll, image) as vol:
        proof = open_verity(vol, node)
        assert checked_read(vol, node, 0, 19, context=proof)[0] == expected[:19]
        image.flip(pages[0] + HEADER + literal)
        checked_read(vol, node, 0, 19, BAD, context=proof)
        image.mutate(pages[0] + 4, struct.pack("<I", crc32(payload)))
        # Match the guest's --combined-corrupt disk. A fault in the first
        # verification block must leave even a multi-page request untouched.
        for size in (1, 19, BLOCK_SIZE, node.cluster_pages * BLOCK):
            _, region = checked_read(vol, node, 0, size, INTEGRITY, context=proof)
            assert region == bytes([FILL]) * size
        image.modified.clear()
        for target, offset in ((metadata_start(node), 0), (node.size - 1, node.size - 19)):
            image.flip(disk_offset(raw, node, target))
            result = checked_read(vol, node, offset, 19, INTEGRITY, context=proof)
            assert result[1] == bytes([FILL]) * 19
            image.modified.clear()
            assert checked_read(vol, node, offset, 19, context=proof)[0] == expected[offset:offset + 19]
    print("PASS compressed CRC errors, valid CRC with changed plaintext, tree and raw tail corruption.")


def check_workspace(dll, raw, node, expected):
    pages = compressed_pages(raw, node)
    # Zstd input and 4 MiB output coexist with the data page, two Merkle
    # levels and a salted SHA-512 input until verification finishes.
    budget = (len(pages) + node.cluster_pages + 4) * BLOCK + dll.f2_zstd_workspace_size() + 128
    last = (pages[-1] + BLOCK - 1) // BLOCK_SIZE
    flag = c.c_uint8()

    class CancelPayload(Image):
        def read_block(self, context, index, dest):
            status = super().read_block(context, index, dest)
            if index == last:
                flag.value = 1
            return status

    image = CancelPayload(raw)
    with opened(dll, image) as vol:
        proof = open_verity(vol, node)
        dll.workspace_limit(vol.handle, budget - 1)
        checked_read(vol, node, 0, 31, NO_MEMORY, context=proof)
        dll.workspace_limit(vol.handle, budget)
        result = checked_read(vol, node, 0, 31, CANCELLED, context=proof, cancel=flag)
        assert flag.value and result[1] == bytes([FILL]) * 31
        image.failed.add(last)
        checked_read(vol, node, 0, 31, IO, context=proof)
        image.failed.clear()
        assert checked_read(vol, node, 0, 31, context=proof)[0] == expected[:31]
        assert dll.workspace_bytes(vol.handle) == budget
    print("PASS combined workspace limit, cancelled Zstd input, I/O failure and retry with the same proof.")


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    lib.f2_zstd_workspace_size.argtypes = []
    lib.f2_zstd_workspace_size.restype = c.c_uint32
    lib.f2_open_verity.argtypes = [c.c_void_p, c.POINTER(Node), c.c_void_p]
    lib.f2_open_verity.restype = c.c_int
    lib.f2_read_verified.argtypes = [
        *lib.f2_read_cancellable.argtypes[:2], c.c_void_p, *lib.f2_read_cancellable.argtypes[2:],
    ]
    lib.f2_read_verified.restype = c.c_int
    for stem in IMAGES_4K:
        check_4k(lib, stem)
    data = fixture(COMBINED_STEM)
    assert hashlib.sha256(data).hexdigest() == "9429b6f3157915a21cc6834d0ec72bc090e263ad2c42ffc1dabc5c11168e15d3"
    originals = contents()
    entries = check_files(lib, data, originals)
    check_integrity(lib, data, entries["lz4.cmp"], originals["lz4.cmp"])
    check_workspace(lib, data, entries["zstd.cmp"], originals["zstd.cmp"])
