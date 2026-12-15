# SPDX-License-Identifier: GPL-3.0-only
"""Data ownership after the checkpoint, compared with Linux recovery."""

import ctypes as c
import hashlib
import lzma
import mmap
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_orphan_fixture import claims_hashes, update
from test_core import (
    BAD, BLOCK_SIZE, FIXTURES, IO, NO_MEMORY, OK, UNSUPPORTED,
    Image, Node, bind, opened, page, rewrite_inode, rewrite_super, u32, walk,
)

CASES = {
    4096: (256, "225f556364ca3905401c52b435ebbb74d03e370545a03c4583535a3e875c04e4", 864, 9),
    16384: (512, "1a46554b49f4a70a4b5011982f86e8c8211c3f84da5b785e03a1a6c694c270de", 3936, 5),
}


def check_linux(dll, raw, b, slots, runs):
    stride = b // 4 - 6
    for replayed in (False, True):
        image = Image(raw, batch=True)
        if not replayed:
            image.flip(4611 * b - 8)
        with opened(dll, image) as vol:
            assert vol.volume_info()[1] == f"CLAIMS-{b}"
            assert dll.replay_runs(vol.handle) == (runs if replayed else 0)
            files = dict(walk(vol, vol.inode(3)))
            assert {n: vol.digest(t) for n, t in files.items()} == claims_hashes(b, replayed)
            if replayed:
                for k in [*range(512, 6145, 512), *range(slots, 6145, stride)]:
                    want = update(k - 1, b)[-17:] + update(k, b)[:17]
                    assert vol.read(files["bulk.bin"], k * b - 17, 34) == (OK, want)
    print(f"PASS {b} bytes, checkpoint and Linux replay hashes, 6147 blocks in 14 segments, {runs} runs.")


def check_claims(dll, raw, b, slots, runs):
    first = u32(raw, 4610 * b + 396)
    leaf, slot = divmod(6144 - slots, b // 4 - 6)
    end = (4611 + leaf) * b + slot * 4
    # Hit both endpoints, a nested interval, a partial overlap, a node
    # segment, an active prefix and data owned by keep.bin.
    for values in ((first,), (first + 127,), (first + 511,), (first + 127, first + 128),
                   (first - 1, first), (first + 511, first + 512), (4608,), (5632,), (5633,)):
        image = Image(raw)
        image.mutate(end + 4 - len(values) * 4, struct.pack(f"<{len(values)}I", *values))
        with opened(dll, image, BAD):
            pass

    image = Image(raw)
    spare = 4096 + 20 * 512
    image.mutate(4611 * b + 20, struct.pack("<III", spare, 0, spare + 1))
    image.mutate(spare * b, b"left")
    image.mutate((spare + 1) * b, b"next")
    with opened(dll, image) as vol:
        assert dll.replay_runs(vol.handle) == runs + 3
        node = vol.inode(5)
        start = (slots + 5) * b
        assert vol.read(node, start, 4) == (OK, b"left")
        assert vol.read(node, start + b, b) == (OK, bytes(b))
        image.failed.add((spare + 1) * b // BLOCK_SIZE)
        assert vol.read(node, start + 2 * b, 4) == (IO, b"")
        image.failed.clear()
        assert vol.read(node, start + 2 * b, 4) == (OK, b"next")

    image = Image(raw)
    addresses = struct.unpack_from("<128I", raw, 4611 * b)
    image.mutate(4611 * b, struct.pack("<128I", *reversed(addresses)))
    with opened(dll, Image(raw)) as original, opened(dll, image) as vol:
        assert not dll.same_recovery(original.handle, vol.handle)
        assert dll.replay_runs(vol.handle) == runs + 128
        dll.workspace_limit(vol.handle, 1024)
        assert dll.mount_image(vol.handle, image.callback, len(raw)) == NO_MEMORY
        assert dll.replay_runs(vol.handle) == 0
        dll.workspace_limit(vol.handle, 0xffffffff)
        assert dll.mount_image(vol.handle, image.callback, len(raw)) == OK
        with opened(dll, image) as other:
            assert dll.same_recovery(vol.handle, other.handle)
        node = vol.inode(5)
        for i in range(128):
            assert vol.read(node, (slots + i) * b, 9) == (OK, update(slots + 127 - i, b)[:9])
    print(f"PASS {b} bytes, overlaps, holes, reversed addresses, I/O and allocation retries.")


def fragmented(raw, count):
    """Expand metadata only. Descending physical addresses force one run per slot."""
    capacity = 4608 + 640 * 512
    image = Image(raw, capacity=capacity * BLOCK_SIZE)
    for offset, value in ((36, capacity), (44, 640), (48, 648), (64, 2), (68, 640), (92, 4608)):
        rewrite_super(image, offset, value)
    # One extra SSA segment moves the main area and the three checkpoint nodes.
    for i, block in enumerate((4098, 4608, 4609)):
        image.mutate((block + 512) * BLOCK_SIZE, page(raw, block))
        pos = 1025 * BLOCK_SIZE + 2 + 13 * i + 9
        assert u32(raw, pos) == block
        image.mutate(pos, struct.pack("<I", block + 512))

    low = 4608 + 64 * 512
    image.mutate(low * BLOCK_SIZE, b"last")
    high = low + count - 1
    leaves = (count - 864 + 1017) // 1018

    def extend(p):
        struct.pack_into("<QQ", p, 16, count * BLOCK_SIZE, count + leaves + 2)
        struct.pack_into("<864I", p, 396, *range(high, high - 864, -1))
        struct.pack_into("<I", p, 4092, 5123)

    source = Image(raw)
    rewrite_inode(source, Node(block=4610), extend)
    image.modified[5122] = source.modified[4610]
    stamp = struct.unpack_from("<Q", image.modified[5122], 4084)[0]
    for i in range(leaves):
        address = 5123 + i
        offset = i + 1 if i < 2 else i + 2  # skip the indirect node
        p = bytearray(BLOCK_SIZE)
        base = 864 + 1018 * i
        n = min(1018, count - base)
        struct.pack_into(f"<{n}I", p, 0, *range(high - base, high - base - n, -1))
        struct.pack_into("<IIIQI", p, 4072, 5 + offset, 5, offset * 8 + 3, stamp, address + 1)
        image.modified[address] = bytes(p)
    image.modified[5123 + leaves] = bytes(BLOCK_SIZE)
    return image


def run(dll, b):
    size, sha, slots, runs = CASES[b]
    with mmap.mmap(-1, size << 20) as raw:
        with lzma.open(FIXTURES / f"claims-{b}-7.3.8.img.xz") as f:
            while chunk := f.read(1 << 20):
                raw.write(chunk)
        assert raw.tell() == len(raw) and hashlib.sha256(raw).hexdigest() == sha
        check_linux(dll, raw, b, slots, runs)
        check_claims(dll, raw, b, slots, runs)
        if b == 4096:
            with opened(dll, fragmented(raw, 262144)) as vol:
                assert dll.replay_runs(vol.handle) == 262144
                assert vol.read(vol.inode(5), 262143 * b, 4) == (OK, b"last")
            with opened(dll, fragmented(raw, 262145), UNSUPPORTED):
                pass
            print("PASS 262144 distinct data runs, refuse 262145.")


if __name__ == "__main__":
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.replay_runs.argtypes = [c.c_void_p]
    dll.same_recovery.argtypes = [c.c_void_p, c.c_void_p]
    for size in CASES:
        run(dll, size)
