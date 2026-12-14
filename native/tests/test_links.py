# SPDX-License-Identifier: GPL-3.0-only
"""Check link inodes produced by Linux 7.3.8 and reject damaged targets."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (
    BAD, BLOCK_SIZE, FILE, IO, OK, UNSUPPORTED, Image, Node, bind, fixture, opened, rewrite_inode, u32, walk,
)

SYMLINK = 4
SYMLINK_MAX = BLOCK_SIZE - 1
RAW_SHA256 = "a54b2eb37d28504821085d3efd5993b51ce8a5b8f7e560cf07f812e896d56307"
LINKS = {
    "rel": b"data.bin",
    "abs": b"/data.bin",
    "chain": b"rel",
    "sub/up": b"../data.bin",
    "dirlink": b"sub",
    "dangling": b"missing",
    "loop1": b"loop2",
    "loop2": b"loop1",
    "escape": b"../data.bin",
    "winpath": b"C:\\outside",
    "badcase": b"DATA.BIN",
    "sub/한글": b"../data.bin",
    "long": b"./" * 1950 + b"data.bin",
    "selfdir": b".",
}


def readlink(volume, node, capacity=SYMLINK_MAX):
    buffer = (c.c_uint8 * (capacity + 1))()
    c.memset(buffer, 0xcc, len(buffer))
    done = c.c_uint32(0xffffffff)
    status = volume.dll.f2_readlink(volume.handle, c.byref(node), buffer, capacity, c.byref(done))
    assert done.value <= capacity, done.value
    assert bytes(buffer[done.value:]) == b"\xcc" * (len(buffer) - done.value)
    return status, bytes(buffer[:done.value])


def inode_status(volume, ino):
    node = Node()
    return volume.dll.f2_inode(volume.handle, ino, c.byref(node))


def check_contents(dll, data):
    with opened(dll, Image(data)) as volume:
        info, label = volume.volume_info()
        assert label == "F2FS-LINKS" and info[3] & 1
        entries = dict(walk(volume, volume.inode(info[5])))
        hard_paths = ("data.bin", "alias.bin", "sub/hard.bin")
        for name in hard_paths:
            node = entries[name]
            assert node.kind == FILE and node.links == 3, name
            assert (node.ino, node.block) == (entries["data.bin"].ino, entries["data.bin"].block), name
            assert volume.read(node, 0, 16) == (OK, b"F2FSwin links\n"), name
            assert readlink(volume, node) == (UNSUPPORTED, b""), name
        for name, target in LINKS.items():
            node = entries[name]
            assert node.kind == SYMLINK and not node.unsupported, name
            assert node.size == len(target) and node.inline_data == (name != "long"), name
            assert readlink(volume, node, len(target)) == (OK, target), name
            assert readlink(volume, node, len(target) - 1) == (BAD, b""), name
            assert volume.read(node, 0, 16) == (UNSUPPORTED, b""), name
        return entries


def check_invalid_metadata(dll, data, entries):
    short = entries["rel"]
    for node, offset, layout, value in (
        (entries["data.bin"], 12, "<I", 0),
        (short, 12, "<I", 0),
        (short, 16, "<Q", 0),
        (short, 16, "<Q", BLOCK_SIZE),
        (short, 16, "<Q", short.addresses * 4 + 1),
    ):
        image = Image(data)
        rewrite_inode(image, node, lambda raw: struct.pack_into(layout, raw, offset, value))
        with opened(dll, image) as volume:
            assert inode_status(volume, node.ino) == BAD, (node.ino, offset, value)

    for offset, bit in ((2, 4), (2, 0x40), (80, 4)):
        image = Image(data)
        rewrite_inode(image, short, lambda raw: raw.__setitem__(offset, raw[offset] | bit))
        with opened(dll, image) as volume:
            node = volume.inode(short.ino)
            assert node.kind == SYMLINK and node.unsupported
            assert readlink(volume, node) == (UNSUPPORTED, b"")

    def embed_nul(raw):
        raw[short.data_start + 1] = 0

    image = Image(data)
    rewrite_inode(image, short, embed_nul)
    with opened(dll, image) as volume:
        assert readlink(volume, volume.inode(short.ino)) == (BAD, b"")


def check_external_block(dll, data, entries):
    short, long = entries["rel"], entries["long"]
    block = u32(data, long.block * BLOCK_SIZE + long.data_start)
    assert block > 0
    for address in (0, 0xffffffff, 0xfffffffe, long.block):
        image = Image(data)
        rewrite_inode(image, long, lambda raw: struct.pack_into("<I", raw, long.data_start, address))
        with opened(dll, image) as volume:
            assert readlink(volume, volume.inode(long.ino)) == (BAD, b""), address

    def borrow_block(raw):
        raw[3] &= ~0x0a  # clear inline data and inline data existence
        struct.pack_into("<I", raw, short.data_start - 4, block)

    image = Image(data)
    rewrite_inode(image, short, borrow_block)
    with opened(dll, image) as volume:
        node = volume.inode(short.ino)
        assert not node.inline_data
        assert readlink(volume, node) == (BAD, b"")

    image = Image(data)
    image.failed.add(block)
    with opened(dll, image) as volume:
        node = volume.inode(long.ino)
        assert readlink(volume, node) == (IO, b"")
        image.failed.clear()
        assert readlink(volume, node) == (OK, LINKS["long"])

    image = Image(data)
    image.mutate(block * BLOCK_SIZE + 1, b"\0")
    with opened(dll, image) as volume:
        assert readlink(volume, volume.inode(long.ino)) == (BAD, b"")

    image = Image(data)
    rewrite_inode(image, long, lambda raw: struct.pack_into("<Q", raw, 16, SYMLINK_MAX))
    extension = b"x" * (SYMLINK_MAX - long.size)
    image.mutate(block * BLOCK_SIZE + long.size, extension)
    with opened(dll, image) as volume:
        assert readlink(volume, volume.inode(long.ino)) == (OK, LINKS["long"] + extension)


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.f2_readlink.argtypes = [
        c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint8), c.c_uint32, c.POINTER(c.c_uint32),
    ]
    dll.f2_readlink.restype = c.c_int
    data = fixture("links-7.3.8")
    assert hashlib.sha256(data).hexdigest() == RAW_SHA256
    entries = check_contents(dll, data)
    check_invalid_metadata(dll, data, entries)
    check_external_block(dll, data, entries)
    print("PASS Linux 7.3.8 links: 3 hard link names, inline and external symlinks, invalid metadata and I/O.")


if __name__ == "__main__":
    main()
