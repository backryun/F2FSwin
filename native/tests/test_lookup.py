# SPDX-License-Identifier: GPL-3.0-only
"""Compare every TEA probe with the ordinary directory cursor on the Linux fixture."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import BAD, BLOCK_SIZE, END, IO, OK, Entry, Image, Node, bind, fixture, opened, rewrite_inode, u32


class Trace(Image):
    def __init__(self, data):
        self.blocks = set()
        super().__init__(data)

    def read_block(self, context, index, dest):
        self.blocks.add(index)
        return super().read_block(context, index, dest)


def probe(vol, node, name, key=None, expected=OK):
    if key is None:
        key = name
    entry = Entry()
    rc = vol.dll.f2_lookup_exact(vol.handle, c.byref(node), name, len(name), key, len(key), c.byref(entry))
    assert rc == expected, (name, rc, expected)
    if rc == OK:
        assert entry.type == 1 and bytes(entry.name[:entry.length]) == name
    return entry.ino


def check_all(dll, data):
    trace = Trace(data)
    with opened(dll, trace) as vol:
        root = vol.inode(3)
        node = vol.inode(4)
        assert node.size == 126 * BLOCK_SIZE and not node.inline_data
        assert u32(data, node.block * BLOCK_SIZE + 72) == 6
        assert vol.inode(8201).links == 3
        probe(vol, root, b"many", expected=END)
        cursor = c.c_uint64()
        entries = {}
        addresses = {u32(data, node.block * BLOCK_SIZE + node.data_start + i * 4) for i in range(126)} - {0}
        while True:
            rc, entry = vol.next_entry(node, cursor)
            if rc == END:
                break
            assert rc == OK and entry.type == 1
            name = bytes(entry.name[:entry.length])
            assert name not in entries
            entries[name] = entry.ino
        assert len(entries) == 8196 and entries[b"other.bin"] == 8201
        assert entries[b"ReadMe.txt"] != entries[b"README.txt"] and "한글-lookup.txt".encode() in entries
        assert all(f"document-{n}.txt".encode() in entries for n in range(10000, 18192))
        peak = 0
        for name, ino in entries.items():
            trace.blocks.clear()
            assert probe(vol, node, name) == ino
            peak = max(peak, len(trace.blocks & addresses))
        assert 6 <= peak <= 12 and len(addresses) > 100, (peak, len(addresses))
        probe(vol, node, b"readme.txt", expected=END)
        probe(vol, node, b"x" * 256, expected=BAD)
        probe(vol, node, b"", expected=BAD)
        # A matching hash alone is insufficient. Use a different same-length name.
        probe(vol, node, b"readme.txt", key=b"ReadMe.txt", expected=END)
        last = next(reversed(entries))
        print(f"PASS {len(entries)} Linux entries, 6 hash levels, at most {peak} of {len(addresses)} data pages.")
        return node, last, entries[last], addresses


def check_listing(dll, data):
    trace = Trace(data)
    with opened(dll, trace) as vol:
        parent = vol.inode(4)
        cursor = c.c_uint64()
        # Alternate parent and child inode loads just as a detailed listing does.
        rc, first = vol.next_entry(parent, cursor)
        assert rc == OK
        vol.inode(first.ino)
        trace.blocks.clear()
        for _ in range(8195):
            rc, entry = vol.next_entry(parent, cursor)
            assert rc == OK
            assert vol.inode(entry.ino).ino == entry.ino
        assert vol.next_entry(parent, cursor)[0] == END
        assert parent.block not in trace.blocks
        # Replacing the directory page must invalidate its old address even on error.
        root = vol.inode(3)
        assert vol.next_entry(root, c.c_uint64())[0] == OK
        trace.failed.add(parent.block)
        cursor.value = 0
        assert vol.next_entry(parent, cursor)[0] == IO and not cursor.value
        trace.failed.clear()
        rc, again = vol.next_entry(parent, cursor)
        assert rc == OK and again.ino == first.ino
    print("PASS parent inode retained across 8,195 children, directory switch, I/O error and retry.")


def check_errors(dll, data, node, last, ino, addresses):
    trace = Trace(data)
    with opened(dll, trace) as vol:
        assert probe(vol, node, last) == ino
        reads = trace.blocks & addresses
    # An I/O error on an unrelated bucket must not block this open.
    image = Image(data)
    image.failed.update(addresses - reads)
    with opened(dll, image) as vol:
        assert probe(vol, node, last) == ino
    image = Image(data)
    image.failed.add(next(iter(reads)))
    with opened(dll, image) as vol:
        probe(vol, node, last, expected=IO)
        image.failed.clear()
        assert probe(vol, node, last) == ino
    for offset, value in ((72, 0), (72, 64), (347, 255)):
        image = Image(data)
        rewrite_inode(image, node, lambda raw: struct.pack_into("<B", raw, offset, value))
        with opened(dll, image) as vol:
            probe(vol, node, last, expected=END)
            rc, entry = vol.next_entry(node, c.c_uint64())
            assert rc == OK and entry.ino
    print("PASS unrelated buckets skipped, selected I/O error and retry, depth and bucket bounds.")


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.f2_lookup_exact.argtypes = [c.c_void_p, c.POINTER(Node), c.c_char_p, c.c_uint32,
                                    c.c_char_p, c.c_uint32, c.POINTER(Entry)]
    dll.f2_lookup_exact.restype = c.c_int
    data = fixture("lookup-7.3.8")
    assert hashlib.sha256(data).hexdigest() == "c221927dcfee6c7461ccef2132ff7670fedfda48fbb7b68c5899945f5272e4cc"
    check_errors(dll, data, *check_all(dll, data))
    check_listing(dll, data)


if __name__ == "__main__":
    main()
