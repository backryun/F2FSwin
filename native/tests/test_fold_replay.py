# SPDX-License-Identifier: GPL-3.0-only
"""Check casefolded fsync names against the two Linux 7.3.8 boots."""

import ctypes as c
import hashlib
import lzma
import mmap
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (BAD, END, FIXTURES, OK, UNSUPPORTED, Entry, Image, Node,
                       bind, crc32, opened, rewrite_super, u32, walk)
from test_lookup import probe
from test_orphans import replace_block

START = 6148
CASES = {
    4096: ("1e1607766ffbd0e161b141ee27531c9f1e519a460a620efaca0fcc7e3a0600b9", 34304),
    16384: ("0e794b39a18c43838b52d6a3f2420c2cb8d424ba03741560cf77cb284d282b1f", 5634),
}
LOG = {
    "many/Replace.txt": b"after\n", "small/Straße.txt": b"street\n",
    "many/한글.txt": b"hangul\n", "many/CAFÉ.txt": b"coffee\n",
    "many/FILE-062009.txt": b"new\n", "many/File-028019.txt": b"alpha\n",
    "many/FILE-075349.txt": b"beta\n", "plain/base.txt": b"lower\n",
}


def compare(dll, raw, b):
    expected = {f"many/Row-{i:04d}-{i:032d}.txt": b"row\n" for i in range(512)}
    expected.update({"small/Keep.txt": b"keep\n", "many/File-058145.txt": b"original\n",
                     "plain/Base.txt": b"upper\n", "many/Replace.txt": b"before\n"})
    for replay in (False, True):
        image = Image(raw)
        if replay:
            expected.update(LOG)
        else:
            image.flip((START + 1) * b - 8)
        with opened(dll, image) as vol:
            assert vol.volume_info()[1] == f"FOLD-{b}"
            tree = dict(walk(vol, vol.inode(3)))
            assert tree.keys() == expected.keys() | {"many", "small", "plain"}
            assert len({node.ino for node in tree.values()}) == len(tree)
            assert tree["small"].casefold and tree["small"].inline_data
            assert tree["many"].casefold and tree["many"].size > 2 * b
            assert not tree["plain"].casefold
            for path, body in expected.items():
                assert vol.read(tree[path], 0, 32) == (OK, body), path
            if not replay:
                old = tree["many/Replace.txt"].ino
                continue
            assert tree["many/Replace.txt"].ino != old
            assert dll.f2_inode(vol.handle, old, c.byref(Node())) == BAD
            for name, key in (("Replace.txt", "replace.txt"), ("CAFÉ.txt", "cafe\u0301.txt"),
                              ("한글.txt", "\u1112\u1161\u11ab\u1100\u1173\u11af.txt"),
                              ("File-058145.txt", "file-058145.txt"), ("FILE-062009.txt", "file-062009.txt"),
                              ("File-028019.txt", "file-028019.txt"), ("FILE-075349.txt", "file-075349.txt")):
                assert probe(vol, tree["many"], name.encode(), key.encode()) == tree["many/" + name].ino
                probe(vol, tree["many"], key.encode(), expected=END)
    print(f"PASS {b} bytes, 516 checkpoint and 523 replayed files, inline, multi-block and plain parents.")


def rename(image, b, index, name):
    address = START + index
    p = bytearray(image.data[address * b:(address + 1) * b])
    seed = crc32(image.data[1132:1148], 0xffffffff)
    seed = crc32(p[68:72], crc32(p[-20:-16], seed))
    assert crc32(p[:368] + bytes(4) + p[372:], seed) == u32(p, 368)
    struct.pack_into("<I", p, 88, len(name))
    p[92:92 + len(name)] = name
    struct.pack_into("<I", p, 368, crc32(p[:368] + bytes(4) + p[372:], seed))
    replace_block(image, b, address, p)


def conflicts(dll, raw, b, first):
    end = (first + 1) * b
    assert raw[end - 16:end - 1] == b"File-058145.txt"
    image = Image(raw)
    image.mutate(end - 16, b"file-062009.txt")
    with opened(dll, image, UNSUPPORTED):
        pass
    for index, name in ((1, b"KEEP.TXT"), (2, "cafe\u0301.txt".encode()),
                        (3, b"REPLACE.TXT"), (6, b"FILE-028019.TXT")):
        image = Image(raw)
        rename(image, b, index, name)
        with opened(dll, image, UNSUPPORTED):
            pass
    # The stored hash cannot hide a folded alias in another bucket.
    image = Image(raw)
    image.mutate(end - 16, b"file-028019.txt")
    with opened(dll, image, UNSUPPORTED):
        pass
    for name in (b"\xed\xa0\x80", b"A" * 255, "\u200d".encode(), "ΐ".encode() * 43):
        image = Image(raw)
        rename(image, b, 3, name)
        with opened(dll, image) as vol:
            assert probe(vol, vol.inode(5), name) == 526
        rewrite_super(image, 2758, 0x10001, b)
        with opened(dll, image, BAD):
            pass
    image = Image(raw)
    rewrite_super(image, 2758, 0x10001, b)
    with opened(dll, image):
        pass
    image.mutate(end - 16, b"\xff")
    with opened(dll, image, BAD):
        pass
    print(f"PASS {b} bytes, folded aliases in checkpoint and log, stale hash, strict and opaque disk names.")


def run(dll, b):
    sha, first = CASES[b]
    with mmap.mmap(-1, (256 if b == 4096 else 512) << 20) as raw:
        with lzma.open(FIXTURES / f"fold-{b}-7.3.8.img.xz") as f:
            while chunk := f.read(1 << 20):
                raw.write(chunk)
        assert raw.tell() == len(raw) and hashlib.sha256(raw).hexdigest() == sha
        compare(dll, raw, b)
        conflicts(dll, raw, b, first)


if __name__ == "__main__":
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.f2_lookup_exact.argtypes = [c.c_void_p, c.POINTER(Node), c.c_char_p, c.c_uint32,
                                    c.c_char_p, c.c_uint32, c.POINTER(Entry)]
    for size in CASES:
        run(dll, size)
