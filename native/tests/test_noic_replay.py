# SPDX-License-Identifier: GPL-3.0-only
"""Compare Linux reset images with and without the extra inode fields."""

import ctypes as c
import hashlib
import lzma
import mmap
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (BAD, BLOCK_SIZE, FIXTURES, IO, NO_MEMORY, OK, UNSUPPORTED,
                       Image, Node, bind, crc32, opened, u32)
from test_orphans import set_checkpoint

CASES = {
    4096: "74018bd26bb6f666c0238b72c6879fa5cce3724dec032139624160b956618af2",
    16384: "755a44dfaf60c5201a997ebfd1c6fa2390e9eae23d517e99ad10185ffa97b135",
}
START = 4610


def check_linux(dll, raw, b):
    assert u32(raw, 1024 + 2180) == (0 if b == 4096 else 0x948)
    if b == 4096:  # The word at the optional CRC offset is a block address.
        assert u32(raw, (START + 1) * b + 368) == 5635
    cp = 1024 * b
    assert u32(raw, cp + 132) == 0x44
    stamp = raw[cp:cp + 4] + raw[cp + b - 4:cp + b]
    for i in range(4):
        end = (START + i + 1) * b
        assert raw[end - 12:end - 4] == stamp
    for count in range(5):
        image = Image(raw, batch=True)
        if count < 4:
            image.flip((START + count + 1) * b - 8)
        if count == 3:  # new.bin requires the next direct node.
            with opened(dll, image, BAD):
                pass
            continue
        with opened(dll, image) as vol:
            assert vol.volume_info()[1] == f"NOIC-{b}" and dll.replay_count(vol.handle) == count
            files = dict(vol.directory(vol.inode(3)))
            assert files.keys() == ({"tiny.txt", "grow.bin", "new.bin"} if count == 4 else {"tiny.txt", "grow.bin"})
            assert vol.read(files["tiny.txt"], 0, 16) == (OK, b"after!\n" if count else b"before\n")
            grow = files["grow.bin"]
            expected = b"start\n" + (bytes(b * 2 - 6) + b"end\n" if count >= 2 else b"")
            assert bool(grow.inline_data) == (count < 2)
            assert vol.read(grow, 0, len(expected) + 1) == (OK, expected)
            if count == 4:
                new = files["new.bin"]
                assert new.size == (b // 4 + 1) * b + 4
                sha = hashlib.sha256()
                for _ in range(b // 4 + 1):
                    sha.update(bytes(b))
                sha.update(b"new\n")
                assert vol.digest(new) == sha.hexdigest()
    print(f"PASS {b} bytes, Linux checkpoint, inline conversion, sparse direct node and interrupted log.")


def check_consistency(dll, raw, b):
    start = START * b
    addr = 360 if b == 4096 else 396
    # Mismatched generation, parent, name, reservation, owner and block count.
    for off in (68, 84, 92, 3, 24, b + 68, b + 24, 2 * b + 92, 4 * b - 20):
        image = Image(raw)
        if off == 2 * b + 92:
            image.mutate(start + off, b"/")
        else:
            image.flip(start + off)
        with opened(dll, image, BAD):
            pass
    for off, value in ((addr, START), (addr + 8, 0), (addr + 8, u32(raw, start + b + addr)),
                       (b - 4, START), (24, 0xffffffff)):
        image = Image(raw)
        image.mutate(start + b + off, struct.pack("<I", value))
        with opened(dll, image, BAD):
            pass
    if b == 16384:
        for off, value in ((360, 32), (362, 49)):
            image = Image(raw)
            image.mutate(start + off, struct.pack("<H", value))
            with opened(dll, image, BAD):
                pass
    for flags in (4, 0x204, 0x244):
        image = Image(raw)
        set_checkpoint(image, b, {132: flags})
        with opened(dll, image, UNSUPPORTED):
            pass
    # Reseal the backup so the disagreement itself, not a CRC failure, is tested.
    for field in (108, 16, 2180):
        image = Image(raw)
        sb = bytearray(raw[b + 1024:b + BLOCK_SIZE])
        sb[field] ^= 32 if field == 2180 else 1
        if b == 16384:
            struct.pack_into("<I", sb, 3068, crc32(sb[:3068]))
        image.mutate(b + 1024, bytes(sb))
        with opened(dll, image, BAD):
            pass
    for off in (1024, b + 1024):
        image = Image(raw)
        image.flip(off)
        with opened(dll, image, BAD):
            pass
        # Without a log, one working superblock is sufficient.
        image.flip(start + b - 8)
        with opened(dll, image):
            pass
    print(f"PASS {b} bytes, inode identity, block ownership, checkpoint CRC policy and both superblocks.")


def check_media(dll, raw, b):
    image = Image(raw)
    with opened(dll, image) as vol:
        for index in (0, b // BLOCK_SIZE, (START - 1) * b // BLOCK_SIZE, (START + 4) * b // BLOCK_SIZE - 1):
            image.failed.add(index)
            assert dll.mount_image(vol.handle, image.callback, len(raw)) == IO
            assert not dll.replay_count(vol.handle)
            image.failed.clear()
        dll.workspace_limit(vol.handle, 0)
        assert dll.mount_image(vol.handle, image.callback, len(raw)) == NO_MEMORY
        dll.workspace_limit(vol.handle, 0xffffffff)
        assert dll.mount_image(vol.handle, image.callback, len(raw)) == OK
        tiny = vol.inode(4)
        vol.inode(5)
        # A changed inline byte has no on-disk CRC. Detect a changed page
        # after eviction and distinguish a freshly mounted candidate.
        image.flip(tiny.block * b + tiny.data_start)
        assert dll.f2_inode(vol.handle, 4, c.byref(Node())) == BAD
        with opened(dll, image) as other:
            assert not dll.same_recovery(vol.handle, other.handle)
        image.modified.clear()
        with opened(dll, image) as other:
            assert dll.same_recovery(vol.handle, other.handle)
    print(f"PASS {b} bytes, I/O and allocation failures, retry, changed page and remount.")


def run(dll, b):
    with mmap.mmap(-1, (256 if b == 4096 else 512) << 20) as raw:
        with lzma.open(FIXTURES / f"noic-{b}-7.3.8.img.xz") as src:
            while chunk := src.read(1 << 20):
                raw.write(chunk)
        assert raw.tell() == len(raw) and hashlib.sha256(raw).hexdigest() == CASES[b]
        check_linux(dll, raw, b)
        check_consistency(dll, raw, b)
        check_media(dll, raw, b)


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    lib.replay_count.argtypes = [c.c_void_p]
    lib.same_recovery.argtypes = [c.c_void_p, c.c_void_p]
    for size in CASES:
        run(lib, size)
