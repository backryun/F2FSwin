# SPDX-License-Identifier: GPL-3.0-only
"""Check packed and ordinary SSA ownership independently of the parser's address lookup."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from random_layout import scatter_packed
from test_core import (
    BAD, BLOCK_SIZE, CANCELLED, FILE, FIXTURES, IO, NO_MEMORY, OK, READ_RUNS, UNSUPPORTED, Image, bind, crc32, fixture,
    opened, rewrite_super, u32, walk,
)

BLOCK = 16384
PACKED = 0x10000
SEGMENT = 512 * BLOCK
HASHES = {
    "bulk.bin": "01951f373f912e97cddc6ba7fa7fb55148e4dbde89712da15c79b3d5fd45d721",
    "empty.bin": "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
    "short.txt": "f326c32d6d800983b85fb59427880b294f74866a9b87e84e545c3e9a5d0280a3",
    "sub/nested.txt": "bb70ffd267283e2ec6f326f2e8f66da6b6e7e6f47c67e07feff8c571d65421c1",
}


def test_files(dll, data, packed=True):
    for batch in (True, False):
        with opened(dll, Image(data, batch=batch)) as vol:
            info, label = vol.volume_info()
            assert label == ("F2FS-PACKED" if packed else "F2FS-PLAIN")
            assert info[:2] == [len(data), PACKED if packed else 0]
            files = dict(walk(vol, vol.inode(3)))
            assert {p: vol.digest(n) for p, n in files.items() if n.kind == FILE} == HASHES
            node = files["bulk.bin"]
            assert node.size == 34 * 1024**2 + 137
            for page in (1, 512, 1024, 1536, 2048, 2176):
                want = bytes([65 + (page - 1) % 26]) * 13 + bytes([65 + page % 26]) * 137
                assert vol.read(node, page * BLOCK - 13, 150) == (OK, want)
            assert vol.read(node, 0, 9 * BLOCK) == (OK, b"".join(bytes([65+i]) * BLOCK for i in range(9)))
    print("PASS 16 KiB", label, "four hashes, segment transitions, batched and single reads.")
    return node


def test_scattered(dll, data, node):
    image = Image(scatter_packed(data), batch=True)
    ratio = BLOCK // BLOCK_SIZE
    groups = []
    expected = b"".join(bytes([65 + i % 26]) * BLOCK for i in range(580))

    @READ_RUNS
    def read_runs(context, runs, count, cancel):
        group = [tuple(runs[i]) for i in range(count)]
        groups.append(group)
        if failure:
            return failure
        total = sum(n for _, n in group)
        if not 2 <= count <= 8 or total * ratio > limit:
            return BAD
        for start, n in reversed(group):
            total -= n
            if image.read_blocks(context, start * ratio, n * ratio, buffer + total * BLOCK):
                return IO
        return OK

    with opened(dll, image) as vol:
        # Check serial fallback including an incomplete first and last page.
        assert vol.digest(node) == HASHES["bulk.bin"]
        assert vol.read(node, 5, len(expected) - 13) == (OK, expected[5:-8])
        buffer = dll.set_read_runs(vol.handle, read_runs)
        assert buffer
        failure = OK
        for limit in (8, 32, 63, 256):
            dll.set_read_limit(vol.handle, limit)
            groups.clear()
            assert vol.read(node, 0, 2 * BLOCK) == (OK, expected[:2 * BLOCK])
            assert groups == [[(7680, 1), (7688, 1)]]
            groups.clear()
            assert vol.read(node, BLOCK - 1, 2) == (OK, expected[BLOCK - 1:BLOCK + 1])
            assert groups == [[(7680, 1), (7688, 1)]]
            assert vol.read(node, 5, len(expected) - 13) == (OK, expected[5:-8])
        for failure in (NO_MEMORY, IO, CANCELLED):
            groups.clear()
            actual = vol.read(node, 0, 64 * BLOCK)
            assert len(groups) == 1
            assert actual == ((OK, expected[:64 * BLOCK]) if failure == NO_MEMORY else (failure, b""))
        failure = OK
        image.failed.add(7688 * ratio + 3)
        assert vol.read(node, 0, 2 * BLOCK) == (IO, b"")
        image.failed.clear()
        assert vol.digest(node) == HASHES["bulk.bin"]
    # No part of a group may reach the device if the last owner is wrong.
    groups.clear()
    image.flip(3584 * BLOCK + 7 * BLOCK_SIZE + 7 * (63 * 8) + 4)
    with opened(dll, image) as vol:
        buffer = dll.set_read_runs(vol.handle, read_runs)
        dll.set_read_limit(vol.handle, 256)
        assert vol.read(node, 0, 64 * BLOCK) == (BAD, b"")
        assert not groups
    print("PASS scattered 16 KiB runs, transfer units, unaligned reads, bad owners, errors and retry.")


def test_owners(dll, data, node, stride=BLOCK_SIZE):
    base = u32(data, 1024 + 88) * BLOCK
    for i, segment in enumerate((7, 8, 9, 10)):
        start = base + segment * stride
        assert struct.unpack_from("<IBH", data, start) == (node.ino, 0, i * 512)
        for delta in (0, 4, 5, stride - 5):
            image = Image(data, batch=True)
            image.flip(start + delta)
            with opened(dll, image) as vol:
                assert vol.read(node, i * SEGMENT, BLOCK) == (BAD, b"")
                other = 2 if i == 1 else 1
                assert vol.read(node, other * SEGMENT, 1) == (OK, bytes([65 + other * 512 % 26]))
    # Segment 12 is still open. Its SSA record cannot override the checkpoint.
    image = Image(data)
    image.flip(base + 12 * stride)
    with opened(dll, image) as vol:
        assert vol.read(node, 4 * SEGMENT, 1)[0] == OK
    image.flip((512 + 2) * BLOCK)
    with opened(dll, image) as vol:
        assert vol.read(node, 4 * SEGMENT, 1) == (BAD, b"")
    print("PASS four SSA records, independent footers, parent IDs, versions, offsets and current log.")


def test_compact(dll, data, node, journal=507):
    # Synthesize an SSR first log so the second log starts past 4 KiB.
    image = Image(data)
    cp = 512 * BLOCK
    head = bytearray(data[cp:cp + BLOCK])
    struct.pack_into("<II", head, 132, u32(head, 132) | 4, 6)
    head[176] = 1
    struct.pack_into("<I", head, BLOCK - 4, crc32(head[:-4]))
    for pos in (cp, cp + 5 * BLOCK):
        for j in range(0, BLOCK, BLOCK_SIZE):
            image.mutate(pos + j, bytes(head[j:j + BLOCK_SIZE]))
    summary = cp + BLOCK
    entries = summary + 2 * journal
    image.mutate(summary, bytes(2 * journal) + data[summary:summary + 7])
    second = entries + 512 * 7
    part = data[summary + BLOCK:summary + BLOCK + 129 * 7]
    cut = min(len(part), BLOCK_SIZE - second % BLOCK_SIZE)
    image.mutate(second, part[:cut])
    if cut < len(part):
        image.mutate(second + cut, part[cut:])
    with opened(dll, image) as vol:
        assert vol.digest(node) == HASHES["bulk.bin"]
    image.flip(second)
    with opened(dll, image) as vol:
        assert vol.read(node, 4 * SEGMENT, 1) == (BAD, b"")
    print("PASS synthetic compact checkpoint with entries beyond the first 4 KiB.")


def test_geometry(dll, data, node):
    backup = Image(data)
    backup.flip(1024)
    with opened(dll, backup) as vol:
        assert vol.inode(4).size == node.size
    for field, value, status in ((16, 13, UNSUPPORTED),
                                 (12, 3, BAD), (2180, PACKED | 0x4000, UNSUPPORTED)):
        image = Image(data)
        for base in (0, BLOCK):
            image.mutate(base + 1024 + field, struct.pack("<I", value))
        with opened(dll, image, status):
            pass
    with opened(dll, Image(data, len(data) - 1), BAD):
        pass
    first = u32(data, node.block * BLOCK + node.data_start)
    for batch in (True, False):
        image = Image(data, batch=batch)
        image.failed.add(first * 4 + 3)
        with opened(dll, image) as vol:
            assert vol.read(node, 0, BLOCK) == (IO, b"")
            image.failed.clear()
            assert vol.read(node, 0, BLOCK) == (OK, b"A" * BLOCK)
    print("PASS 16 KiB backup superblock, rejected geometry, last-quarter I/O error and retry.")


def test_plain_journals(dll, data, node):
    # Normal summaries reserve 2,048 entries, even with only 512 data slots.
    nat = 513 * BLOCK + 14336
    sit = 515 * BLOCK + 14336
    for offset, count in ((nat, 158), (sit, 27)):
        image = Image(data)
        image.mutate(offset, struct.pack("<H", count))
        with opened(dll, image, BAD):
            pass
    image = Image(data)
    rows = b"".join(struct.pack("<IBII", 100 + i, 1, 0, 0) for i in range(156))
    rows += struct.pack("<IBII", 4, 0, 4, node.block)
    image.mutate(nat, struct.pack("<H", 157) + rows)
    with opened(dll, image) as vol:
        assert vol.volume_info()[0][4] == 157 and vol.inode(4).block == node.block
    image.mutate(nat + 2 + 156 * 13, struct.pack("<I", 100))
    with opened(dll, image, BAD):
        pass
    image = Image(data)
    # Both layouts are supported, but their reverse maps are not interchangeable.
    for base in (0, BLOCK):
        image.mutate(base + 1024 + 2180, struct.pack("<I", PACKED))
    with opened(dll, image) as vol:
        assert vol.read(node, 0, BLOCK) == (BAD, b"")
    print("PASS 16 KiB ordinary SSA journal boundaries, late duplicate and incorrect packed flag.")


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    small = Image(fixture("sample"))
    rewrite_super(small, 2180, u32(small.data, 1024 + 2180) | PACKED)
    with opened(dll, small) as vol:
        lines = (FIXTURES / "expected.sha256").read_text(encoding="utf-8").splitlines()
        expected = next(line.split()[0] for line in lines if line.endswith("  folder/large.bin"))
        assert vol.digest(dict(walk(vol, vol.inode(3)))["folder/large.bin"]) == expected
    print("PASS synthetic 4 KiB packed feature with one summary per block.")
    del small
    data = fixture("packed-ssa")
    assert hashlib.sha256(data).hexdigest() == "467f529270419d0204e7afa279a108dcd25253817e8e0f66a65b592e15699753"
    node = test_files(dll, data)
    test_scattered(dll, data, node)
    test_owners(dll, data, node)
    test_compact(dll, data, node)
    test_geometry(dll, data, node)
    del data
    data = fixture("plain-ssa")
    assert hashlib.sha256(data).hexdigest() == "778dac9d86a49d27d3d5e326df0d9dc0f9a8f178972038e827c6c455d49e7dd0"
    node = test_files(dll, data, False)
    test_owners(dll, data, node, BLOCK)
    test_compact(dll, data, node, 2043)
    test_geometry(dll, data, node)
    test_plain_journals(dll, data, node)


if __name__ == "__main__":
    main()
