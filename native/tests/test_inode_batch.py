# SPDX-License-Identifier: GPL-3.0-only
"""Compare directory read-ahead against individual validated inode reads."""

import ctypes as c
import lzma
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (
    BAD, BLOCK_SIZE, END, FIXTURES, IO, OK, SIT_RECORD_SIZE, Image, Node, bind, fixture,
    opened, rewrite_inode, sit_location, sit_without_block, u32,
)

BATCH_IO = 10
STORE = c.CFUNCTYPE(None, c.c_void_p, c.POINTER(Node), c.c_int)


class Trace(Image):
    def __init__(self, data):
        super().__init__(data, batch=True)
        self.runs = []
        self.singles = 0

    def read_block(self, context, index, dest):
        self.singles += 1
        return super().read_block(context, index, dest)

    def read_blocks(self, context, index, count, dest):
        self.runs.append((index, count))
        return super().read_blocks(context, index, count, dest)


def batch(vol, ino, units=32, expected=OK):
    rows = []
    guard = b"X" * 16
    size = units * BLOCK_SIZE
    buffer = c.create_string_buffer(guard + bytes(size) + guard)

    @STORE
    def keep(_context, node, empty):
        rows.append((node.contents.ino, bytes(node.contents), empty))

    status = vol.dll.f2_inode_batch(vol.handle, ino, c.byref(buffer, len(guard)), units, keep, None)
    assert status in (expected if isinstance(expected, tuple) else (expected,)), (ino, status, expected)
    assert buffer.raw[:16] == buffer.raw[16 + size:32 + size] == guard
    if status != OK:
        assert not rows
        return {}
    assert rows and rows[0][0] == ino
    assert len(set(n for n, _, _ in rows)) == len(rows)
    assert all(n // 32 == ino // 32 for n, _, _ in rows)
    return {n: (node, empty) for n, node, empty in rows}


def check_runs(dll, data):
    image = Trace(data)
    with opened(dll, image) as vol:
        for n, first, last in ((50, 32, 63), (454, 448, 454), (455, 455, 479), (517, 517, 543)):
            rows = batch(vol, n)
            assert rows.keys() == set(range(first, last + 1))
            assert image.runs[-1] == (vol.inode(first).block, len(rows))
            for ino, (raw, empty) in rows.items():
                assert raw == bytes(vol.inode(ino)) and empty
        assert len(batch(vol, 50, units=8)) == 8
        dll.set_read_limit(vol.handle, 4)
        assert len(batch(vol, 50)) == 4
        batch(vol, 50, units=1, expected=END)
        batch(vol, 3, expected=END)  # journal mapping
        batch(vol, 0xffffffff, expected=BAD)
    with opened(dll, Image(data)) as vol:
        batch(vol, 50, expected=END)
    print("PASS inode batches match individual reads across NAT and segment boundaries, limits and fallback.")


def check_listing(dll, data, count):
    # Use separate mounts so the reference scan cannot warm parser pages
    # or replace the directory cursor state of the batched scan.
    single, bulk = Trace(data), Trace(data)
    with opened(dll, single) as a, opened(dll, bulk) as b:
        parent_a, parent_b = a.inode(4), b.inode(4)
        single.singles = bulk.singles = 0
        cursor_a, cursor_b = c.c_uint64(), c.c_uint64()
        cached = {}
        for _ in range(count):
            rc, entry = a.next_entry(parent_a, cursor_a)
            result, actual = b.next_entry(parent_b, cursor_b)
            assert rc == result == OK and cursor_a.value == cursor_b.value
            assert bytes(entry) == bytes(actual)
            ino = entry.ino
            reference = a.inode(ino)
            if ino not in cached:
                # F2_END is the normal result for isolated and journaled nodes.
                rows = batch(b, ino, expected=(OK, END))
                cached.update({number: row[0] for number, row in rows.items()})
            actual_node = cached[ino] if ino in cached else bytes(b.inode(ino))
            assert actual_node == bytes(reference), ino
        assert a.next_entry(parent_a, cursor_a)[0] == b.next_entry(parent_b, cursor_b)[0] == END
        calls = bulk.singles + len(bulk.runs)
        assert bulk.runs and calls < single.singles
        print(f"PASS {count:,} entries, cursors and inodes identical. Reads {single.singles:,} to {calls:,}.")


def check_errors(dll, data):
    with opened(dll, Image(data)) as vol:
        target, neighbor = vol.inode(50), vol.inode(51)
    for offset in (368, 4072, 4076, 4080):
        image = Trace(data)
        if offset == 368:
            image.flip(neighbor.block * BLOCK_SIZE + offset)
        else:
            # Repair the checksum so the footer alone must reject this node.
            rewrite_inode(image, neighbor, lambda p: struct.pack_into("<I", p, offset, 0x55555555))
        with opened(dll, image) as vol:
            rows = batch(vol, 50)
            assert len(rows) == 31 and 51 not in rows and rows[50][0] == bytes(target)
            batch(vol, 51, expected=BAD)
    image = Trace(data)
    rewrite_inode(image, neighbor, lambda p: struct.pack_into("<B", p, 4051, 1))
    with opened(dll, image) as vol:
        rows = batch(vol, 50)
        assert rows[50][1] and not rows[51][1]

    # A missing live bit, mismatched NAT owner or noncontiguous mapping
    # must stop the transfer before the offending block.
    _, bit, _, _, _, sit = sit_location(data, neighbor.block)
    nat = 3072 * BLOCK_SIZE + 51 * 9
    assert u32(data, nat + 5) == neighbor.block
    for offset, change in (
        (sit, sit_without_block(data[sit:sit + SIT_RECORD_SIZE], bit)),
        (nat + 1, struct.pack("<I", 52)),
        (nat + 5, struct.pack("<I", neighbor.block + 1)),
    ):
        image = Trace(data)
        image.mutate(offset, change)
        with opened(dll, image) as vol:
            assert max(batch(vol, 50)) == 50
            start, count = image.runs[-1]
            assert start + count == neighbor.block
            # A lone mapping falls back before reading its footer.
            batch(vol, 51, expected=END if offset == nat + 5 else BAD)
            assert dll.f2_inode(vol.handle, 51, c.byref(Node())) == BAD
    image = Trace(data)
    with opened(dll, image) as vol:
        image.failed.add(3072)
        batch(vol, 50, expected=IO)
        image.failed.clear()
        image.failed.add(neighbor.block)
        batch(vol, 50, expected=BATCH_IO)
        assert bytes(vol.inode(50)) == bytes(target)
        image.failed.clear()
        assert len(batch(vol, 50)) == 32
    print("PASS inode CRC, footer, EA, NAT, SIT, unrelated sector failure and retry.")


def check_wide(dll):
    data = fixture("wide-7.3.8")
    image = Trace(data)
    # Move seven mappings from the compact journal into the active NAT
    # page without changing any inode or its checksum.
    summary = 513 * 16384
    assert struct.unpack_from("<H", data, summary)[0] == 12
    image.mutate(summary, struct.pack("<H", 5))
    for i in range(5, 12):
        at = summary + 2 + i * 13
        nid = u32(data, at)
        image.mutate(2560 * 16384 + nid * 9, data[at + 4:at + 13])
    with opened(dll, image) as vol:
        rows = batch(vol, 11)
        assert image.runs[-1] == (4617 * 4, 28) and rows.keys() == set(range(8, 15))
        for ino, (raw, empty) in rows.items():
            assert raw == bytes(vol.inode(ino)) and bool(empty) == (ino in (8, 9))
        assert len(batch(vol, 11, units=16)) == 4
        batch(vol, 11, units=4, expected=END)
    print("PASS 16 KiB inode transfers, nonempty EA regions and 4 KiB I/O unit limits.")


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.f2_inode_batch.argtypes = [c.c_void_p, c.c_uint32, c.c_void_p, c.c_uint32, STORE, c.c_void_p]
    dll.f2_inode_batch.restype = c.c_int
    data = fixture("lookup-7.3.8")
    check_runs(dll, data)
    check_listing(dll, data, 8196)
    check_errors(dll, data)
    del data
    if len(sys.argv) == 3:
        check_listing(dll, Path(sys.argv[2]).read_bytes(), 24580)
    check_wide(dll)
    with opened(dll, Trace(fixture("replay-7.3.8"))) as vol:
        batch(vol, 50, expected=END)
    with lzma.open(FIXTURES / "orphans-4096-7.3.8.img.xz") as source:
        with opened(dll, Trace(source.read())) as vol:
            batch(vol, 50, expected=END)
    print("PASS recovery and orphan views retain individual inode lookup.")


if __name__ == "__main__":
    main()
