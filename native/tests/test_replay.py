# SPDX-License-Identifier: GPL-3.0-only
"""Verify recovered paths, block ownership and Linux sparse samples."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_replay_fixture import LARGE, NEW, STEM, expected, log_blocks
from test_core import (
    BAD, BLOCK_SIZE, IO, OK, UNSUPPORTED, Image, Node, bind, fixture, opened,
    page, rewrite_inode, sit_location, u32, walk,
)


def compare(vol, replay):
    sizes, samples = expected(replay)
    for _ in range(2):
        entries = dict(walk(vol, vol.inode(3)))
        assert entries.keys() == sizes.keys() | {"sub"}
    assert entries["packed.zst"].cluster_pages == 4
    assert u32(page(vol.image.data, entries["packed.zst"].block), 396) == 0xfffffffe
    for name, size in sizes.items():
        assert entries[name].size == size, name
    for key, data in samples.items():
        name, _, block = key.partition("@")
        actual = vol.read(entries[name], int(block or 0) * BLOCK_SIZE, BLOCK_SIZE if block else len(data))
        assert actual == (OK, data), key
    if replay:
        assert entries["sub/replace.txt"].ino == 15
        assert vol.dll.f2_inode(vol.handle, 5, c.byref(Node())) == BAD
        for name, (first, last) in LARGE.items():
            for index in (first, last):
                offset = index * BLOCK_SIZE
                assert vol.read(entries[name], offset - 12, 21) == (OK, bytes(12) + NEW)
                assert vol.read(entries[name], offset - BLOCK_SIZE, 8192) == (
                    OK, bytes(BLOCK_SIZE) + NEW.ljust(4096 if index == first else len(NEW), b"\0"))
    return entries


def check_paths(lib, raw, chain):
    for batch in (False, True):
        with opened(lib, Image(raw, batch=batch)) as vol:
            compare(vol, True)
        image = Image(raw, batch=batch)
        image.flip(chain[0] * 4096 + 4088)
        with opened(lib, image) as vol:
            compare(vol, False)
    # An interrupted log still commits the first name and indirect leaf,
    # but never exposes the later double-indirect extension.
    cut = Image(raw)
    cut.flip(chain[-2] * 4096 + 4088)
    with opened(lib, cut) as vol:
        entries = dict(walk(vol, vol.inode(3)))
        node = entries["fresh.bin"]
        assert node.size == LARGE["fresh.bin"][0] * 4096 + len(NEW)
        assert vol.read(node, node.size - len(NEW), 32) == (OK, NEW)
    print("PASS 155 records, two node segments, sparse indirect leaves, dentry reuse and compressed checkpoint.")


def check_rejection(lib, raw, chain):
    def reject(image, *status):
        with opened(lib, image, *(status or (BAD, UNSUPPORTED))):
            pass

    def change_inode(index, offset, value):
        image = Image(raw)
        rewrite_inode(image, Node(block=chain[index]), lambda n: struct.pack_into("<I", n, offset, value))
        reject(image)

    # Wrong log boundary, a return to an old segment and a current data segment.
    for block in (6145, 4608, 5632, 4096):
        change_inode(11, 4092, block)
    for b in (chain[11], chain[12], chain[-1], chain[-1] + 1):
        image = Image(raw)
        image.failed.add(b)
        reject(image, IO)
    image = Image(raw)
    mapping = sit_location(raw, chain[12])[-1]
    image.mutate(mapping, struct.pack("<HB", 1, 0x80))
    reject(image, BAD)
    # A child cannot be an internal node, have a conflicting owner,
    # refer to a missing root or reuse a block claimed by another leaf.
    for offset, value in ((4080, 3 * 8 + 3), (4080, 2041 * 8 + 3), (4076, 8), (710 * 4, 6788),
                          (710 * 4, 6144), (710 * 4, 5119), (710 * 4, 4096), (710 * 4, 0xfffffffe)):
        image = Image(raw)
        image.mutate(chain[-1] * 4096 + offset, struct.pack("<I", value))
        reject(image)
    # A node at the end that the inode does not name looks like an fsync that
    # the reset has interrupted. The new indirect node is empty then.
    image = Image(raw)
    image.mutate(chain[-1] * 4096 + 4080, struct.pack("<I", 0xfffffffb))
    with opened(lib, image) as vol:
        assert lib.replay_count(vol.handle) == len(chain) - 1
        node = vol.inode(u32(raw, chain[-1] * 4096 + 4076))
        assert vol.read(node, node.size - 32, 32) == (OK, bytes(32))
    for offset, value in ((4068, 18), (4068, 19), (4068, 11), (84, 4)):
        change_inode(-2, offset, value)
    change_inode(-4, 92, 0x41414141)
    change_inode(-4, 4080, 3)
    # A third file with the same name hides the second one as well.
    image = Image(raw)
    rewrite_inode(image, Node(block=chain[146]),
                  lambda n: struct.pack_into("<I11s", n, 88, 11, b"replace.txt"))
    with opened(lib, image) as vol:
        entries = dict(walk(vol, vol.inode(3)))
        assert entries["sub/replace.txt"].ino == 16 and "sub/extra.txt" not in entries
        for ino in (5, 15):
            assert vol.dll.f2_inode(vol.handle, ino, c.byref(Node())) == BAD
    # The old file was saved after the new one got its name.
    image = Image(raw)
    rewrite_inode(image, Node(block=chain[146]),
                  lambda n: n.__setitem__(slice(84, 347), page(raw, chain[149])[84:347]))
    reject(image, UNSUPPORTED)
    print("PASS segment aliases, cursor and I/O errors, invalid roots, conflicting leaves and reused names.")


def check_limit(lib, raw, chain):
    # Extend the first run of overwrites through a third node segment.
    # None of the overwritten inode pages consumes a new data claim.
    original = page(raw, chain[0])
    blocks = chain[:12] + list(range(6144, 6656)) + list(range(7168, 7413))
    assert len(blocks) == 769
    image = Image(raw)
    template = Image(raw)
    for i, block in enumerate(blocks):
        following = blocks[i + 1] if i + 1 < len(blocks) else block + 1
        rewrite_inode(template, Node(block=chain[0]), lambda n: struct.pack_into("<I", n, 4092, following))
        image.mutate(block * BLOCK_SIZE, template.modified[chain[0]])
        if i == 0:
            assert image.modified[block] == original
    # Both sides of the former fixed array boundary must now replay.
    with opened(lib, image) as vol:
        assert lib.replay_count(vol.handle) == 769
        compare(vol, False)
    image.flip(blocks[-1] * BLOCK_SIZE + 4088)
    with opened(lib, image) as vol:
        compare(vol, False)
        assert lib.replay_count(vol.handle) == 768
    print("PASS 768 and 769 records across three segments.")


def check_data_segments(lib, raw, chain):
    # The last loop.bin update and both sparse files already use segment
    # 5. Add nine distinct empty segments in the hole before block 4100.
    image = Image(raw)
    leaf = chain[148]
    for slot in range(9):
        address = 4096 + (30 + slot) * 512
        image.mutate(leaf * BLOCK_SIZE + 4 * slot, struct.pack("<I", address))
    with opened(lib, image) as vol:
        compare(vol, True)
    image.mutate(leaf * BLOCK_SIZE + 4 * 9, struct.pack("<I", 4096 + 39 * 512))
    with opened(lib, image) as vol:
        compare(vol, True)
    # An address in the unused suffix of the second node segment must
    # still be rejected, even after ten unrelated segments were added.
    image.mutate(leaf * BLOCK_SIZE + 4 * 10, struct.pack("<I", 6655))
    with opened(lib, image, BAD):
        pass
    print("PASS ten and eleven replay data segments and rejection of a log segment tail.")


if __name__ == "__main__":
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.replay_count.argtypes = [c.c_void_p]
    data = fixture(STEM)
    digest = "d068df318c5cc982281ce829cf2cc94b0c955bfcebd0d41f2743ebc99d9a345b"
    assert hashlib.sha256(data).hexdigest() == digest
    blocks = log_blocks(data)
    assert blocks == list(range(5108, 5120)) + list(range(6144, 6287))
    check_paths(dll, data, blocks)
    check_rejection(dll, data, blocks)
    check_limit(dll, data, blocks)
    check_data_segments(dll, data, blocks)
    assert hashlib.sha256(data).hexdigest() == digest
