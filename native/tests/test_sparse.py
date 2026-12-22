# SPDX-License-Identifier: GPL-3.0-only
"""Logical byte ranges from Linux-written files, without reading file contents."""
import ctypes as c
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_replay_fixture import LARGE, NEW
from random_layout import external_hole
from test_core import (BAD, BLOCK_SIZE as B, CANCELLED, END, IO, OK, UNSUPPORTED,
                       Image, bind, fixture, opened, u32, walk)


def allocated(vol, node):
    size = c.c_uint64()
    assert vol.dll.f2_sparse_size(vol.handle, c.byref(node), c.byref(size), None) == OK
    return size.value


def ranges(vol, node, start=0, length=(1 << 63) - 1, *, capacity=8, rc=OK, cancel=None):
    # Exercise unaligned output and verify both guard bytes.
    data = (c.c_ubyte * (capacity * 16 + 2))()
    c.memset(data, 0xa5, len(data))
    used = c.c_uint32(0xffffffff)
    result = vol.dll.f2_ranges(vol.handle, c.byref(node), start, length, c.byref(data, 1),
                               capacity, c.byref(used), c.byref(cancel) if cancel is not None else None)
    assert data[0] == data[-1] == 0xa5
    assert result == rc and used.value <= capacity, (result, rc, used.value)
    assert rc in (OK, END) or not used.value
    return [struct.unpack_from("<QQ", data, 1 + 16 * n) for n in range(used.value)]


def linux(dll):
    raw = fixture("linux-7.3.8")
    with opened(dll, Image(raw, batch=True)) as vol:
        files = dict(walk(vol, vol.inode(3)))
        node = files["sparse.bin"]
        assert node.sparse and node.size == (5 << 30) + 154
        last = 5 << 30
        first_block = u32(raw, node.block * B + node.data_start)
        vol.image.failed.add(first_block)
        assert ranges(vol, node) == [(0, B), (last, 154)]
        assert allocated(vol, node) == 2 * B
        assert ranges(vol, node, 31, B) == [(31, B - 31)]
        assert ranges(vol, node, B, last - B) == []
        assert ranges(vol, node, 0xfffffffe, 8192) == []
        assert ranges(vol, node, last - 1, 11) == [(last, 10)]
        assert ranges(vol, node, last + 100, 900) == [(last + 100, 54)]
        assert ranges(vol, node, node.size) == ranges(vol, node, length=0) == []
        assert ranges(vol, node, capacity=0, rc=END) == []
        assert ranges(vol, node, capacity=1, rc=END) == [(0, B)]
        assert ranges(vol, node, B, capacity=1) == [(last, 154)]
        assert ranges(vol, node, cancel=c.c_uint8(1), rc=CANCELLED) == []
        assert ranges(vol, files["empty.txt"]) == []
        assert not files["tiny.txt"].sparse and ranges(vol, files["tiny.txt"]) == [(0, 19)]
        assert ranges(vol, vol.inode(3), rc=UNSUPPORTED) == []
        assert vol.read(node, 0, 1) == (IO, b"")
    print("PASS sparse 5 GiB, unaligned windows, partial output, continuation, cancellation and no payload I/O.")


def mixed(dll):
    raw = fixture("sample")
    with opened(dll, Image(raw)) as vol:
        entries = dict(walk(vol, vol.inode(3)))
        large = entries["folder/large.bin"]
        zeroes = entries["folder/zeroes.bin"]
        assert ranges(vol, zeroes) == [(0, zeroes.size)]
        assert not large.sparse and ranges(vol, large) == [(0, large.size)]
    pos = large.block * B + large.data_start
    for hole in (0, 0xffffffff):
        image = Image(raw)
        image.mutate(pos + 8, struct.pack("<I", hole))
        with opened(dll, image) as vol:
            node = vol.inode(large.ino)
            assert node.sparse
            assert ranges(vol, node, 1, 5 * B) == [(1, 2 * B - 1), (3 * B, 2 * B + 1)]
            assert ranges(vol, node, 0, 3 * B, capacity=1) == [(0, 2 * B)]
    image = Image(raw)
    image.mutate(pos + 4, raw[pos:pos + 4])  # owned by the preceding slot
    with opened(dll, image) as vol:
        assert ranges(vol, large, 0, 2 * B, rc=BAD) == []
    print("PASS dense, hole, unwritten reservation, wrong ownership and exact capacity.")


def external(dll):
    raw = external_hole(fixture("sample"))
    for batch in (False, True):
        image = Image(raw, batch=batch)
        with opened(dll, image) as vol:
            # Metadata alone must distinguish a one-block deficit. Do not
            # read the two direct leaves or the leaf under the indirect node.
            image.failed.update((8192, 8193, 8194))
            node = vol.inode(249)
            assert node.sparse and node.addresses == 873 and node.size == 3328 * B
            assert ranges(vol, node, 3000 * B, B, rc=IO) == []
            image.failed.clear()
            assert ranges(vol, node) == [(0, 3000 * B), (3001 * B, 327 * B)]
            assert allocated(vol, node) == 3327 * B
            assert vol.read(node, 3000 * B, B) == (OK, bytes(B))
            assert vol.digest(node) == "ca234fe9b4adbd8ea90ed0ffc805beb367346af672df29953bbabea40e20d03d"
    print("PASS single hole in an indirect leaf, metadata-only detection, retry, size and file hash.")


def thresholds(dll):
    # Exercise the inode fields in isolation. No synthetic node IDs are
    # dereferenced. The last row covers the maximum logical file size.
    raw = fixture("sample")
    p = (B - 24) // 4
    offset = 6901 * B
    for extra, nodes in (
        (0, 0), (1, 1), (p, 1), (p + 1, 2), (2*p, 2),
        (2*p + 1, 4), (2*p + p**2, 3 + p), (2*p + p**2 + 1, 5 + p),
        (2*p + 2*p**2, 4 + 2*p), (2*p + 2*p**2 + 1, 7 + 2*p),
        (2*p + 2*p**2 + p**3, 5 + 3*p + p**2),
    ):
        pages = 873 + extra
        roots = sum(extra > n for n in (0, p, 2*p, 2*p + p**2, 2*p + 2*p**2))
        for xattr in (0, 257):
            for deficit in (0, 1):
                image = Image(raw)
                total = pages + 1 + nodes + bool(xattr) - deficit
                image.mutate(offset + 16, struct.pack("<QQ", (pages - 1) * B + 1, total))
                image.mutate(offset + 76, struct.pack("<I", xattr))
                ids = [253 + i if i < roots else 0 for i in range(5)]
                image.mutate(offset + B - 44, struct.pack("<5I", *ids))
                with opened(dll, image) as vol:
                    assert vol.inode(249).sparse == deficit, (extra, nodes, xattr, deficit)
        if roots:
            # A large block count cannot fill a missing tree root.
            image = Image(raw)
            image.mutate(offset + 16, struct.pack("<QQ", pages * B, pages + nodes + 42))
            image.mutate(offset + B - 44 + 4 * (roots - 1), bytes(4))
            with opened(dll, image) as vol:
                assert vol.inode(249).sparse
    print("PASS sparse thresholds at both direct, both indirect and double-indirect roots with and without xattrs.")


def replay(dll):
    with opened(dll, Image(fixture("replay-7.3.8"), batch=True)) as vol:
        files = dict(walk(vol, vol.inode(3)))
        for name, (first, last) in LARGE.items():
            node = files[name]
            assert node.sparse
            assert allocated(vol, node) == 2 * B
            assert ranges(vol, node) == [(first * B, B), (last * B, len(NEW))]
            assert ranges(vol, node, first * B + 1, 2 * B) == [(first * B + 1, B - 1)]
        packed = files["packed.zst"]
        assert not packed.sparse and ranges(vol, packed) == [(0, packed.size)]
    print("PASS recovered leaves under missing indirect and double-indirect nodes.")


def protected(dll):
    for stem, name in (("verity-7.3.8", "sparse.bin"), ("cluster-7.3.8", "lz4-8.cmp"),
                       ("combined-7.3.8", "zstd.cmp")):
        with opened(dll, Image(fixture(stem))) as vol:
            node = dict(walk(vol, vol.inode(3)))[name]
            assert (node.verity or node.cluster_pages) and not node.sparse
            assert ranges(vol, node, 12, node.size) == [(12, node.size - 12)]
    print("PASS verified and compressed streams retain complete logical coverage.")


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    linux(lib)
    mixed(lib)
    external(lib)
    thresholds(lib)
    replay(lib)
    protected(lib)
