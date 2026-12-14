# SPDX-License-Identifier: GPL-3.0-only
"""Exercise Linux-written LZ4 files and isolated in-memory metadata changes."""
import ctypes as c
import hashlib
import json
from pathlib import Path
import random
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_lz4_fixture import CLUSTER, describe_layout, fixture_files
from test_core import (BAD, BLOCK_SIZE, CANCELLED, FIXTURES, IO, OK, UNSUPPORTED,
                       Image, Node, bind, crc32, fixture, opened, page, rewrite_inode,
                       rewrite_super, u32, walk)

RAW_SHA256 = "09621cbc5bd375a237e033d4cde850f52fa6bca1eb8f67561eb01cb0125072d2"
MARKER = 0xfffffffe
NEW = 0xffffffff


def check_files(dll, raw, expected):
    metadata = json.loads((FIXTURES / "lz4-7.3.8-expected.json").read_text(encoding="utf-8"))
    assert "cluster 3: LZ4" in describe_layout(raw, metadata)
    with opened(dll, Image(raw)) as vol:
        info, label = vol.volume_info()
        assert info[1] & 0x2000 and label == "F2FS-LZ4"
        entries = dict(walk(vol, vol.inode(3)))
        assert entries.keys() == metadata.keys() == expected.keys()
        for name, node in entries.items():
            assert node.size == metadata[name]["size"] == len(expected[name])
            assert vol.digest(node) == metadata[name]["sha256"] == hashlib.sha256(expected[name]).hexdigest()
        mixed = entries["mixed.lz4"]
        deep = entries["deep.lz4"]
        assert deep.compression == mixed.compression == 3
        assert entries["unchecked.lz4"].compression == 1 and entries["tiny.txt"].compression == 0
        # Cross inode-to-direct, both direct nodes, and the first indirect node.
        assert deep.addresses == 864
        for n in (864, 864 + 1016, 864 + 2 * 1016):
            pos = n * BLOCK_SIZE - 41
            assert vol.read(deep, pos, 123) == (OK, expected["deep.lz4"][pos:pos + 123])
        rng = random.Random(738)
        for i in range(160):
            name = ("mixed.lz4", "deep.lz4", "unchecked.lz4", "tiny.txt")[i % 4]
            node = entries[name]
            pos = rng.randrange(node.size + 2)
            length = rng.randrange(1, 50000)
            assert vol.read(node, pos, length) == (OK, expected[name][pos:pos + length])
        for pos in (0, 1, 4095, CLUSTER - 1, 2 * CLUSTER - 11, 4 * CLUSTER - 23, mixed.size - 1, mixed.size):
            assert vol.read(mixed, pos, 23001) == (OK, expected["mixed.lz4"][pos:pos + 23001])
    print("PASS Linux 7.3.8 LZ4: four file hashes, 160 interleaved ranges, direct/indirect and EOF.")
    return mixed, entries["unchecked.lz4"]


def check_clusters(dll, raw, node, unchecked, expected):
    buf = page(raw, node.block)
    slots = struct.unpack_from("<20I", buf, node.data_start)
    assert slots[0] == slots[8] == slots[12] == MARKER
    assert slots[2:4] == (NEW, NEW) and slots[11] == NEW and all(0 < p < MARKER for p in slots[4:8])
    for start, count in ((0, 1), (8, 2), (12, 3)):
        body = b"".join(page(raw, addr) for addr in slots[start + 1:start + 1 + count])
        length = u32(body, 0)
        assert (count - 1) * BLOCK_SIZE < length + 24 <= count * BLOCK_SIZE
        assert u32(body, 4) == crc32(body[24:24 + length])

    def expect_failure(image, offset=0, status=BAD, file=node, size=31):
        with opened(dll, image) as vol:
            result, data = vol.read(vol.inode(file.ino), offset, size)
            assert (result, data) == (status, b""), (result, status, offset)

    def changed_slot(i, address):
        image = Image(raw)
        rewrite_inode(image, node, lambda p: struct.pack_into("<I", p, node.data_start + 4 * i, address))
        return image

    # Missing payload, duplicate markers, gaps, invalid main-area address,
    # and live blocks belonging to the wrong slot.
    for i, value, pos in ((1, NEW, 0), (1, MARKER, 0), (5, MARKER, 5 * BLOCK_SIZE),
                          (9, 0, 2 * CLUSTER), (1, 8, 0), (1, slots[4], 0), (10, slots[9], 2 * CLUSTER)):
        expect_failure(changed_slot(i, value), pos)
    # A plain cluster with a sparse first page must not hide its following pages.
    sparse = changed_slot(4, 0)
    with opened(dll, sparse) as vol:
        assert vol.read(vol.inode(node.ino), CLUSTER, CLUSTER) == (
            OK, bytes(BLOCK_SIZE) + expected[CLUSTER + BLOCK_SIZE:2 * CLUSTER])
    released = Image(raw)

    def release(p):
        p[3] |= 0x80
        struct.pack_into("<Q", p, 384, 0)
        for i in (2, 3, 11):
            struct.pack_into("<I", p, node.data_start + 4 * i, 0)

    rewrite_inode(released, node, release)
    with opened(dll, released) as vol:
        assert vol.read(vol.inode(node.ino), 0, node.size) == (OK, expected)

    for i, value in ((1, 0), (1, 0xffffffff), (1, BLOCK_SIZE - 23), (9, 100)):
        image = Image(raw)
        image.mutate(slots[i] * BLOCK_SIZE, struct.pack("<I", value))
        expect_failure(image, (i // 4) * CLUSTER)
    for delta in (4, 24, 43):
        image = Image(raw)
        image.flip(slots[1] * BLOCK_SIZE + delta)
        expect_failure(image, 10000)
    image = Image(raw)
    image.flip(slots[1] * BLOCK_SIZE + 8)
    expect_failure(image, status=UNSUPPORTED)
    # Without a checksum, a zero-distance match still has to fail in the codec.
    image = Image(raw)
    pos = u32(page(raw, unchecked.block), unchecked.data_start + 4) * BLOCK_SIZE
    image.mutate(pos + 24, b"\x00\x00\x00")
    expect_failure(image, file=unchecked)
    for i in (13, 14, 15):
        image = Image(raw)
        image.failed.add(slots[i])
        expect_failure(image, 3 * CLUSTER - 19, IO, size=90)
    for i in (13, 14, 15):
        cancel = c.c_uint8(0)

        class CancelRead(Image):
            def read_block(self, context, index, dst):
                result = super().read_block(context, index, dst)
                if index == slots[i]:
                    cancel.value = 1
                return result

        with opened(dll, CancelRead(raw)) as vol:
            output = (c.c_uint8 * 90)()
            done = c.c_uint32(999)
            start = 3 * CLUSTER - 19
            status = dll.f2_read_cancellable(vol.handle, c.byref(node), start, output, len(output),
                                             c.byref(done), c.byref(cancel))
            assert status == CANCELLED and done.value == 0
            assert vol.read(node, start, 90) == (OK, expected[start:start + 90])
    print("PASS mixed raw/sparse and 1-3 payload blocks, CRC, reservations, malformed clusters, I/O and cancel.")


def check_inode(dll, raw, node):
    for offset, fmt, value in ((392, "B", 0), (392, "B", 3), (392, "B", 255),
                               (395, "B", 1), (395, "B", 2), (395, "B", 17),
                               (394, "B", 3), (395, "B", 255), (2, "B", 4), (2, "B", 64)):
        image = Image(raw)
        rewrite_inode(image, node, lambda p: struct.pack_into("<" + fmt, p, offset, value))
        with opened(dll, image) as vol:
            f = vol.inode(node.ino)
            assert f.unsupported and vol.read(f, 0, 1) == (UNSUPPORTED, b"")
    # i_blocks also counts the inode block. Linux allows savings up to i_blocks - 1.
    blocks = struct.unpack_from("<Q", page(raw, node.block), 24)[0]
    for offset, fmt, value in ((360, "H", 32), (393, "B", 1), (393, "B", 9), (384, "Q", blocks),
                               (80, "I", 0x404), (3, "B", 35), (None, None, None)):
        image = Image(raw)
        if offset is None:
            rewrite_super(image, 2180, u32(raw, 1024 + 2180) & ~0x2000)
        else:
            rewrite_inode(image, node, lambda p: struct.pack_into("<" + fmt, p, offset, value))
        with opened(dll, image) as vol:
            assert dll.f2_inode(vol.handle, node.ino, c.byref(Node())) == BAD, (offset, value)
    print("PASS compressed inode: feature, flags, extra fields, cluster size, savings and unsupported formats.")


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    source = fixture("lz4-7.3.8")
    assert hashlib.sha256(source).hexdigest() == RAW_SHA256
    files = fixture_files()
    mixed, plain_crc = check_files(lib, source, files)
    check_clusters(lib, source, mixed, plain_crc, files["mixed.lz4"])
    check_inode(lib, source, mixed)
    assert hashlib.sha256(source).hexdigest() == RAW_SHA256
