# SPDX-License-Identifier: GPL-3.0-only
"""Physical data runs in filesystem blocks, including sparse holes."""
import ctypes as c
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from random_layout import fragment, scatter_packed
from test_core import (BAD, BLOCK_SIZE as B, CANCELLED, END, IO, OK, UNSUPPORTED,
                       Image, Node, bind, fixture, opened, walk)


def extents(vol, node, start=0, *, capacity=8, rc=OK, cancel=None):
    raw = (c.c_ubyte * (capacity * 16 + 2))()
    c.memset(raw, 0xa5, len(raw))
    used = c.c_uint32(0xffffffff)
    vcn = c.c_uint64(start)
    result = vol.dll.f2_extents(vol.handle, c.byref(node), c.byref(vcn), c.byref(raw, 1),
                                capacity, c.byref(used), c.byref(cancel) if cancel is not None else None)
    assert raw[0] == raw[-1] == 0xa5
    assert result == rc and used.value <= capacity, (result, rc, used.value)
    assert rc in (OK, END) or not used.value
    return vcn.value, [struct.unpack_from("<Qq", raw, 1 + 16 * i) for i in range(used.value)]


def count_runs(vol, node, start, expected, rc=OK, cancel=None):
    used, vcn = c.c_uint32(0xffffffff), c.c_uint64(start)
    result = vol.dll.f2_extents(vol.handle, c.byref(node), c.byref(vcn), None, 0,
                                c.byref(used), c.byref(cancel) if cancel is not None else None)
    assert (result, vcn.value, used.value) == (rc, start, expected)


def physical_runs(dll):
    raw = fixture("sample")
    with opened(dll, Image(raw, batch=True)) as vol:
        node = vol.inode(249)
        vol.image.failed.update((7168, 8704, 11776))
        runs = [(1024, 7168), (3072, 8704), (3328, 11776)]
        count_runs(vol, node, 0, 3)
        count_runs(vol, node, 3071, 2)
        count_runs(vol, node, 3072, 1)
        count_runs(vol, node, 3328, 0)
        count_runs(vol, node, 0, 0, CANCELLED, c.c_uint8(1))
        assert extents(vol, node, 0) == (0, runs)
        assert extents(vol, node, 3071, capacity=1, rc=END) == (1024, runs[1:2])
        assert extents(vol, node, 3072, capacity=1) == (3072, runs[2:])
        assert extents(vol, node, 3328) == (3328, [])
        assert extents(vol, node, capacity=0, rc=END) == (0, [])
        assert extents(vol, node, cancel=c.c_uint8(1), rc=CANCELLED) == (0, [])
        assert extents(vol, vol.inode(3), rc=UNSUPPORTED) == (0, [])
    with opened(dll, Image(fragment(raw), batch=True)) as vol:
        node = vol.inode(249)
        at = 0
        expected = [(1024, 7168)] + [(1025 + i, 8704 + (i % 4) * 512 + i // 4)
                                    for i in range(2048)] + [(3328, 11776)]
        for i in range(0, len(expected), 31):
            base, rows = extents(vol, node, at, capacity=31, rc=END if i + 31 < len(expected) else OK)
            assert base == at and rows == expected[i:i + 31]
            at = rows[-1][0]
        assert at == 3328
        count_runs(vol, node, 0, len(expected))
    image = Image(raw)
    image.flip((3584 + 9) * B + 7 * 20 + 4)
    with opened(dll, image) as vol:
        node = vol.inode(249)
        for start in (0, 1044, 1124):
            count_runs(vol, node, start, 0, BAD)
            assert not extents(vol, node, start, rc=BAD)[1]
    image = Image(raw)
    image.failed.add(8193)
    with opened(dll, image) as vol:
        node = vol.inode(249)
        assert not extents(vol, node, 3071, rc=IO)[1]
        image.failed.clear()
        assert extents(vol, node, 3071) == (1024, runs[1:])
    raw = scatter_packed(fixture("packed-ssa"))
    pages = struct.unpack_from("<2177I", raw, 6144 * 16384 + 360)
    expected = []
    start = 0
    for i, address in enumerate(pages):
        if i == len(pages) - 1 or pages[i + 1] != address + 1:
            expected.append((i + 1, pages[start]))
            start = i + 1
    with opened(dll, Image(raw, batch=True)) as vol:
        node = vol.inode(4)
        assert len(expected) == 2046
        count_runs(vol, node, 0, len(expected))
        count_runs(vol, node, 512, len(expected) - 511)
        assert extents(vol, node, capacity=2046) == (0, expected)
        assert extents(vol, node, 512, capacity=1, rc=END) == (511, [(513, 8191)])
        assert extents(vol, node, 0, capacity=4, rc=END) == (0, [(i + 1, 7680 + 8 * i) for i in range(4)])
        assert extents(vol, node, 2176) == (2048, [(2177, 10240)])
    print("PASS file extents, 2050 runs, continuation, 16 KiB units, backward owner checks and retry.")


def linux(dll):
    with opened(dll, Image(fixture("linux-7.3.8"), batch=True)) as vol:
        files = dict(walk(vol, vol.inode(3)))
        node = files["sparse.bin"]
        vol.image.failed.update((5633, 5635))
        last = (5 << 30) // B
        layout = [(1, 5633), (last, -1), (last + 1, 5635)]
        assert extents(vol, node) == (0, layout)
        for pos in (1, 1000, 1 << 20, last - 1):
            count_runs(vol, node, pos, 2)
            assert extents(vol, node, pos, capacity=1, rc=END) == (1, layout[1:2])
        assert extents(vol, node, last) == (last, layout[2:])
        assert extents(vol, files["tiny.txt"]) == extents(vol, files["empty.txt"]) == (0, [])
    for stem, name in (("verity-7.3.8", "sparse.bin"), ("cluster-7.3.8", "lz4-8.cmp")):
        with opened(dll, Image(fixture(stem))) as vol:
            node = dict(walk(vol, vol.inode(3)))[name]
            count_runs(vol, node, 0, 0, UNSUPPORTED)
            assert extents(vol, node, rc=UNSUPPORTED) == (0, [])
    print("PASS backward walks through 5 GiB holes, hidden, packed and resident data, no payload I/O.")


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    lib.f2_extents.argtypes = [c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint64),
                               c.c_void_p, c.c_uint32, c.POINTER(c.c_uint32), c.POINTER(c.c_uint8)]
    lib.f2_extents.restype = c.c_int
    physical_runs(lib)
    linux(lib)
