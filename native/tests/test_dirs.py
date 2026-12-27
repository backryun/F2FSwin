# SPDX-License-Identifier: GPL-3.0-only
"""Check large parent replay, exact lookup, collisions and checkpoint aliases."""

from collections import Counter
import ctypes as c
import hashlib
import lzma
import mmap
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (
    BAD, BLOCK_SIZE, END, FIXTURES, IO, NO_MEMORY, OK, UNSUPPORTED,
    Entry, Image, Node, bind, opened, rewrite_inode, u32,
)
from test_lookup import probe

CASES = {
    4096: ("5f9b59726f41ac2590cbbe95d52256859785028244c5dd0335e35cd4a6d237fd", 16658, 2045, 34304, 2164),
    16384: ("4332b213c52a814c6467d2bf657c22dad1dd48f813bb5e5a5b3c295bb52c0f85", 16713, 509, 18275, 9382),
}
NEW = {b"replace.txt": b"after\n", b"file-062009.txt": b"new\n",
       b"file-028019.txt": b"alpha\n", b"file-075349.txt": b"beta\n"}


class Trace(Image):
    def __init__(self, raw):
        self.reads = Counter()
        super().__init__(raw)

    def read_block(self, context, index, dest):
        self.reads[index] += 1
        return super().read_block(context, index, dest)


def row(i):
    return f"row-{i:05d}-{i:0176d}.txt".encode()


def listing(vol, parent):
    cursor = c.c_uint64()
    entries = {}
    while True:
        previous = cursor.value
        rc, entry = vol.next_entry(parent, cursor)
        if rc == END:
            return entries
        assert rc == OK and entry.type == 1 and previous < cursor.value
        name = bytes(entry.name[:entry.length])
        assert name not in entries and len(entries) < 10005
        entries[name] = entry.ino


def compare(dll, raw, b, start, pages):
    expected = {row(i): f"record {i:05d}\n".encode() for i in range(10000)}
    expected.update({b"file-058145.txt": b"original\n", b"replace.txt": b"before\n"})
    for replay in (False, True):
        image = Trace(raw)
        if not replay:
            image.flip((start + 1) * b - 8)
        else:
            expected.update(NEW)
        with opened(dll, image) as vol:
            assert vol.volume_info()[1] == f"DIRS-{b}"
            mount_reads = image.reads.copy()
            parent = dict(vol.directory(vol.inode(3)))["many"]
            assert parent.ino == 4 and parent.size == pages * b
            entries = listing(vol, parent)
            assert entries.keys() == expected.keys() and len(set(entries.values())) == len(entries)
            assert list(entries.items()) == list(listing(vol, parent).items())
            if not replay:
                old = entries[b"replace.txt"]
            else:
                assert entries[b"replace.txt"] != old
                assert dll.f2_inode(vol.handle, old, c.byref(Node())) == BAD
                assert list(entries)[-4:] == list(NEW)
                # Check every mapped directory page, including the two direct
                # leaves of the 4 KiB fixture, against the mount read trace.
                slots = min(pages, parent.addresses)
                addresses = list(struct.unpack_from(f"<{slots}I", raw, parent.block * b + parent.data_start))
                for i in range(2 if b == 4096 else 0):
                    nid = u32(raw, parent.block * b + b - 44 + i * 4)
                    leaves = [n for n in mount_reads if u32(raw, (n + 1) * b - 24) == nid
                              and u32(raw, (n + 1) * b - 20) == 4]
                    assert len(leaves) == 1
                    addresses.extend(struct.unpack_from("<1018I", raw, leaves[0] * b))
                units = b // BLOCK_SIZE
                data = {x * units + k for x in addresses[:pages] if x for k in range(units)}
                assert len(data) > 256 * units and all(mount_reads[n] == 1 for n in data)
                assert sum(mount_reads.values()) < len(data) + 128 * units
                image.reads.clear()
                for name in NEW:
                    assert probe(vol, parent, name) == entries[name]
                assert not (data & image.reads.keys())
                for name in (b"file-058145.txt", row(9999), row(0), row(4781)):
                    assert probe(vol, parent, name) == entries[name]
                probe(vol, parent, b"absent", expected=END)
                print(f"PASS {b} bytes, {len(data) // units} allocated pages scanned once, two TEA collisions.")
            for name, ino in entries.items():
                node = vol.inode(ino)
                assert node.size == len(expected[name]) and vol.read(node, 0, 32) == (OK, expected[name])
    print(f"PASS {b} bytes, 10002 checkpoint and 10005 replayed files, sizes, contents and repeat listings.")


def errors(dll, raw, b, start, first, offset):
    location = first * b + offset
    ino = u32(raw, (start + 1) * b - 24)
    assert u32(raw, location) == 0xfae2e2ad
    # An unrelated spelling under the same parent points at a newly allocated inode.
    image = Image(raw)
    image.mutate(location + 4, struct.pack("<I", ino))
    with opened(dll, image, BAD):
        pass
    # Match actual UTF-8 bytes even when the stored hash is stale.
    image = Image(raw)
    image.flip(location + 22)
    with opened(dll, image) as vol:
        assert probe(vol, vol.inode(4), b"replace.txt") == ino
    # Two checkpoint slots claim the replaced name. Leave the other hash intact.
    image = Image(raw)
    image.mutate(location + 8, struct.pack("<H", 11))
    slots = b * 8 // 153
    slot = (offset - (b - slots * 19)) // 11
    image.mutate((first + 1) * b - (slots - slot) * 8, b"replace.txt")
    with opened(dll, image, BAD):
        pass
    image = Image(raw)
    with opened(dll, image) as vol, opened(dll, Image(raw)) as other:
        assert dll.same_recovery(vol.handle, other.handle)
        dll.workspace_limit(vol.handle, 0)
        assert dll.mount_image(vol.handle, image.callback, len(raw)) == NO_MEMORY
        dll.workspace_limit(vol.handle, 0xffffffff)
        image.failed.add(first * b // BLOCK_SIZE)
        assert dll.mount_image(vol.handle, image.callback, len(raw)) == IO
        image.failed.clear()
        assert dll.mount_image(vol.handle, image.callback, len(raw)) == OK
        assert dll.same_recovery(vol.handle, other.handle)
        parent = vol.inode(4)
        image.failed.add((start + 3) * b // BLOCK_SIZE)
        probe(vol, parent, b"file-075349.txt", expected=IO)
        image.failed.clear()
        assert probe(vol, parent, b"file-075349.txt") == ino + 3
    print(f"PASS {b} bytes, aliases, stale hashes, duplicate checkpoint names, allocation, I/O and retry.")


def grouping(dll, raw, start):
    image = Image(raw)
    rewrite_inode(image, Node(block=start + 3), lambda p: p.__setitem__(slice(92, 107), b"file-028019.txt"))
    with opened(dll, image) as vol:  # The later file replaces the one that had this name.
        last = u32(raw, (start + 4) * (1 << u32(raw, 1040)) - 24)
        assert probe(vol, vol.inode(4), b"file-028019.txt") == last
        names = list(listing(vol, vol.inode(4)))
        assert names[-1] == b"file-028019.txt" and b"file-075349.txt" not in names
    # Identical bytes can be replayed under two different parents. Keep
    # the log in its original order even when the parent IDs interleave.
    def relocate(p):
        struct.pack_into("<II11s", p, 84, 3, 11, b"replace.txt")
    image = Image(raw)
    rewrite_inode(image, Node(block=start + 1), relocate)
    with opened(dll, image) as vol:
        root = dict(vol.directory(vol.inode(3)))
        assert root.keys() == {"replace.txt", "many"}
        assert vol.read(root["replace.txt"], 0, 8) == (OK, b"new\n")
        children = listing(vol, root["many"])
        assert list(children)[-3:] == [b"replace.txt", b"file-028019.txt", b"file-075349.txt"]
        assert vol.read(vol.inode(children[b"replace.txt"]), 0, 8) == (OK, b"after\n")
    # A sparse parent exactly at the aggregate limit fits on its own.
    def enlarge(p):
        struct.pack_into("<Q", p, 16, 256 << 20)
    rewrite_inode(image, Node(block=4098), enlarge)
    with opened(dll, image, UNSUPPORTED):
        pass
    image = Image(raw)
    rewrite_inode(image, Node(block=4098), enlarge)
    with opened(dll, image) as vol:
        assert probe(vol, vol.inode(4), b"replace.txt") == 10009
    print("PASS duplicate log names, same spelling in different parents, order and aggregate scan limit.")


def run(dll, b):
    sha, start, pages, first, offset = CASES[b]
    with mmap.mmap(-1, (256 if b == 4096 else 512) << 20) as raw:
        with lzma.open(FIXTURES / f"dirs-{b}-7.3.8.img.xz") as f:
            while chunk := f.read(1 << 20):
                raw.write(chunk)
        assert raw.tell() == len(raw) and hashlib.sha256(raw).hexdigest() == sha
        compare(dll, raw, b, start, pages)
        errors(dll, raw, b, start, first, offset)
        if b == 4096:
            grouping(dll, raw, start)


if __name__ == "__main__":
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.same_recovery.argtypes = [c.c_void_p, c.c_void_p]
    dll.f2_lookup_exact.argtypes = [c.c_void_p, c.POINTER(Node), c.c_char_p, c.c_uint32,
                                    c.c_char_p, c.c_uint32, c.POINTER(Entry)]
    for size in CASES:
        run(dll, size)
