# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the external xattr records left by fsync on Linux 7.3.8 and 7.4."""

import ctypes as c
import hashlib
import lzma
import mmap
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (BAD, BLOCK_SIZE, FIXTURES, IO, NO_MEMORY, OK, UNSUPPORTED,
                       Image, Node, bind, opened, rewrite_inode, u32)
from test_orphans import replace_block
from test_xattr import USER, decode, entries, raw_attrs

CASES = {
    (4096, "7.3.8"): "eb4fdea65e0a791e0830a14b6fbde7fe87dd5ab3d360bb8f3f48db79e2cd26eb",
    (16384, "7.3.8"): "51917d4246f2a019746b28e4612d617b12ba3494b145ebe9902886470bb98ce6",
    (4096, "7.4"): "9cf9173472c3f7b2cde47873dc40143c514fe2edd33c3ef13b2a704ab6c70145",
    (16384, "7.4"): "e53b126a9300175471e5a5cfea311bc5ed9f5027e4a6a3436faee636af3bd0da",
}
START = 4620
BEFORE = {"add": 0, "update": 2, "remove": 4, "shrink": 5, "stable": 7, "drop": 0, "replace": 10}
AFTER = {"add": 1, "update": 3, "remove": 0, "shrink": 6, "stable": 7, "new": 8, "drop": 0, "replace": 11}


def check_file(vol, b, node, seed, changed):
    expected = {(USER, b"note"): b"keep"}
    if seed:
        length = 17 if seed == 6 else 3072
        expected[USER, b"span"] = bytes((seed + i * 29) & 255 for i in range(length))
    assert bool(node.xattr_nid) == (seed not in (0, 6))
    assert decode(raw_attrs(vol, node, 2 * b)) == expected, (node.ino, seed)
    assert vol.read(node, 0, 32) == (OK, b"after!\n" if changed else b"before\n")


def cut(raw, b, count):
    image = Image(raw)
    image.flip((START + count + 1) * b - 8)
    return image


def check_linux(dll, raw, b):
    for replay, expected in ((False, BEFORE), (True, AFTER)):
        image = Image(raw, batch=True) if replay else cut(raw, b, 0)
        with opened(dll, image) as vol:
            assert vol.volume_info()[1] == f"EA-{b}"
            assert dll.replay_count(vol.handle) == (19 if replay else 0)
            files = entries(vol)
            assert files.keys() == {name + ".txt" for name in expected}
            for name, seed in expected.items():
                check_file(vol, b, files[name + ".txt"], seed, replay)
            if replay:
                assert files["replace.txt"].xattr_nid == 20
                assert files["stable.txt"].xattr_nid == 12
                assert not raw_attrs(vol, files["add.txt"], 200, NO_MEMORY)
    print(f"PASS {b} bytes, Linux checkpoint and replay, 8 bodies, 14 EAs, deletion, shrink and reallocation.")


def check_cuts(dll, raw, b):
    # Every complete pair is readable. Stop at the earlier update, between
    # deletion and re-creation, and after a superseded xattr write.
    for count, ino, seed, changed in ((2, 4, 1, True), (4, 5, 9, False), (6, 5, 3, True),
                                      (7, 7, 0, True), (8, 9, 6, True), (9, 11, 7, True),
                                      (11, 17, 8, True), (13, 13, 12, False), (14, 13, 0, True),
                                      (16, 14, 12, False), (17, 14, 0, False)):
        with opened(dll, cut(raw, b, count)) as vol:
            assert dll.replay_count(vol.handle) == count
            check_file(vol, b, vol.inode(ino), seed, changed)
    # The inode of the last update is there without the other half of the
    # attributes. Show the state before that, never a mixture.
    for count in (1, 3, 5, 10, 12, 15, 18):
        with opened(dll, cut(raw, b, count)) as vol, opened(dll, cut(raw, b, count - 1)) as before:
            assert dll.replay_count(vol.handle) == count - 1
            assert dll.same_recovery(vol.handle, before.handle)
            assert entries(vol).keys() == entries(before).keys()
    # A later fsync on another inode cannot commit the second update.
    image = Image(raw)
    rewrite_inode(image, Node(block=4624), lambda p: p.__setitem__(-16, 1), b)
    image.mutate(4626 * b - 16, b"\xf9")
    with opened(dll, image) as vol:
        check_file(vol, b, vol.inode(5), 9, False)
        check_file(vol, b, vol.inode(14), 11, True)
    print(f"PASS {b} bytes, all 18 log cuts and independent fsync boundaries.")


def check_layouts(dll, raw, b):
    # Move the complete stream to the logged xattr node of a new file.
    image = Image(raw)
    end = 4630 * b
    stream = raw[end - 244:end - 44] + raw[end:end + b - 224]
    replace_block(image, b, 4630, stream + raw[end + b - 24:end + b])

    def external_only(p):
        p[3] &= ~1
        struct.pack_into("<H", p, 362, 0)

    rewrite_inode(image, Node(block=4629), external_only, b)
    with opened(dll, image) as vol:
        node = vol.inode(17)
        assert not node.xattr_words
        check_file(vol, b, node, 8, True)

    # Only the last byte of the value changes. Reuse the checkpoint inode
    # and put just the modified external page in the log.
    image = cut(raw, b, 1)
    page = bytearray(raw[4610 * b:4611 * b])
    page[3072 - 156 - 1] ^= 1
    page[-24:] = raw[4626 * b - 24:4626 * b]
    struct.pack_into("<I", page, b - 4, START + 1)
    replace_block(image, b, START, page)
    with opened(dll, image) as vol:
        node = vol.inode(5)
        assert node.block == 4609 and node.xattr_nid == 6
        actual = decode(raw_attrs(vol, node, 2 * b))
        expected = bytearray((2 + 29 * i) & 255 for i in range(3072))
        expected[-1] ^= 1
        assert actual[USER, b"span"] == expected
        assert vol.read(node, 0, 32) == (OK, b"before\n")

    # A body-only write may reuse the previous logged external node.
    image = cut(raw, b, 5)
    prefix = raw[4623 * b - 244:4623 * b - 44]
    rewrite_inode(image, Node(block=4624), lambda p: p.__setitem__(slice(-244, -44), prefix), b)
    with opened(dll, image) as vol:
        check_file(vol, b, vol.inode(5), 9, True)
    print(f"PASS {b} bytes, external-only storage, xattr-only log and reuse after a body write.")


def check_errors(dll, raw, b):
    # At the end, another owner or number looks like an unfinished fsync.
    for field, value in ((-20, 11), (-24, 16)):
        image = Image(raw)
        image.mutate(4639 * b + field, struct.pack("<I", value))
        with opened(dll, image) as vol:
            assert dll.replay_count(vol.handle) == 17
    for address, field, value in ((4621, -16, 11), (4625, -16, 0xffffffff), (4616, -20, 4), (4612, -16, 3)):
        image = Image(raw)
        image.mutate((address + 1) * b + field, struct.pack("<I", value))
        with opened(dll, image, BAD):
            pass
    # Wrong owner, missing node, changed inline prefix and malformed length.
    for address, field, value in ((4620, 76, 12), (4620, 76, 0), (4628, 76, 99),
                                  (4628, b - 200, 0), (4624, b - 208, 0xffff0401),
                                  (4626, b - 244, 0)):
        image = Image(raw)
        rewrite_inode(image, Node(block=address), lambda p: struct.pack_into("<I", p, field, value), b)
        with opened(dll, image, BAD, UNSUPPORTED):
            pass
    # A second name in the external part duplicates user.note.
    image = Image(raw)
    image.mutate(4625 * b + 44 + 3072 - 200, b"\x01\x04\x00\x00note")
    with opened(dll, image, BAD):
        pass
    image = Image(raw)
    with opened(dll, image) as vol:
        node = vol.inode(5)
        check_file(vol, b, vol.inode(11), 7, True)
        image.failed.add(4625 * b // BLOCK_SIZE)
        assert not raw_attrs(vol, node, 2 * b, IO)
        image.failed.clear()
        check_file(vol, b, node, 3, True)
        check_file(vol, b, vol.inode(11), 7, True)
        image.flip(4625 * b)
        assert not raw_attrs(vol, node, 2 * b, BAD)
    changed = Image(raw)
    changed.flip(4632 * b)
    with opened(dll, Image(raw)) as vol, opened(dll, changed) as other:
        check_file(other, b, other.inode(13), 0, True)
        assert not dll.same_recovery(vol.handle, other.handle)
        changed.modified.clear()
        for address in (4612, 4616, 4621, 4638):
            changed.failed.add(address * b // BLOCK_SIZE)
            assert dll.mount_image(other.handle, changed.callback, len(raw)) == IO
            changed.failed.clear()
        assert dll.mount_image(other.handle, changed.callback, len(raw)) == OK
        assert dll.same_recovery(vol.handle, other.handle)
    print(f"PASS {b} bytes, xattr ownership, malformed streams, media verification, I/O and retry.")


def run(dll, b, linux):
    with mmap.mmap(-1, (256 if b == 4096 else 512) << 20) as raw:
        with lzma.open(FIXTURES / f"ea-{b}-{linux}.img.xz") as f:
            while chunk := f.read(1 << 20):
                raw.write(chunk)
        assert raw.tell() == len(raw) and hashlib.sha256(raw).hexdigest() == CASES[b, linux]
        assert u32(raw, (START + 2) * b - 16) == 0xfffffffb
        check_linux(dll, raw, b)
        check_cuts(dll, raw, b)
        check_layouts(dll, raw, b)
        check_errors(dll, raw, b)
    print(f"PASS Linux {linux} image with {b}-byte blocks.")


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    lib.replay_count.argtypes = [c.c_void_p]
    lib.same_recovery.argtypes = [c.c_void_p, c.c_void_p]
    lib.f2_xattrs.argtypes = [c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint8), c.c_uint32, c.POINTER(c.c_uint32)]
    for case in CASES:
        run(lib, *case)
