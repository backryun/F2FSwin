# SPDX-License-Identifier: GPL-3.0-only
"""Check a read-only recovery view against independent Linux replay."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_recovery_fixture import CHECKPOINT, INPUTS, RECOVERED, STEM
from test_core import (
    BAD, BLOCK_SIZE, END, IO, OK, UNSUPPORTED, Image, Node, bind, checkpoint,
    fixture, opened, page, rewrite_checkpoint, rewrite_inode, u32, walk,
)


HASHES = {
    STEM: "c9b866f714ce8eeaacc3681b1d20dfe59d9ab3dbf21876d8fc4795ae63142b8b",
    "remount-7.3.8": "77b9abb2e2798932a9f7e46ac87d7afb748c1f66afef203586cbc087b554a674",
}
FOOTER = BLOCK_SIZE - 24


def warm_start(raw):
    _, head = checkpoint(raw)
    first = u32(raw, 1024 + 92) + u32(head, 40) * 512 + struct.unpack_from("<H", head, 70)[0]
    for index in range(5):
        node = page(raw, first + index)
        assert node[FOOTER + 12:FOOTER + 20] == head[:4] + head[-4:]
        assert u32(node, FOOTER + 20) == first + index + 1
    return first


def compare(vol, expected):
    root = vol.inode(3)
    files = dict(walk(vol, root))
    assert files.keys() == expected.keys()
    assert set(dict(walk(vol, root))) == files.keys()
    for name, node in files.items():
        data = expected[name]
        assert node.size == len(data) and vol.digest(node) == hashlib.sha256(data).hexdigest(), name
        assert vol.read(node, len(data) - 5, 23) == (OK, data[-5:])
    assert vol.next_entry(root, c.c_uint64(0xffffffffffffffff))[0] == END
    return files


def check_linux(dll, raw, orphan):
    for batch in (False, True):
        with opened(dll, Image(raw, batch=batch)) as vol:
            info, label = vol.volume_info()
            assert label == "F2FS-RECOVER" and info[3] == (0x46 if orphan else 0x45)
            assert dll.f2_volume_dirty(vol.handle) == 1
            files = compare(vol, RECOVERED)
            assert dll.f2_volume_dirty(vol.handle) == 1
            assert files["added.txt"].inline_data
            assert vol.read(files["sparse.bin"], 1031 * BLOCK_SIZE - 13, 17) == (OK, bytes(13) + b"end ")
            if orphan:
                assert dll.f2_inode(vol.handle, 6, c.byref(Node())) == BAD
    print("PASS Linux replay, two fsyncs, inline creation, sparse direct node, EOF and repeat listing.", hex(info[3]))


def check_prefix(dll, raw, first):
    # The first page with a different checkpoint stamp ends the log.
    for count, expected in ((0, CHECKPOINT), (1, CHECKPOINT | {"edited.bin": INPUTS["after"]}),
                            (2, CHECKPOINT | {"edited.bin": INPUTS["again"]})):
        image = Image(raw)
        image.flip((first + count) * BLOCK_SIZE + FOOTER + 16)
        with opened(dll, image) as vol:
            assert dll.f2_volume_dirty(vol.handle) == 1
            compare(vol, expected)
    # An uncommitted update to inode 4 must not be committed by inode 7.
    image = Image(raw)
    rewrite_inode(image, Node(block=first + 1), lambda n: n.__setitem__(FOOTER + 8, 1))
    with opened(dll, image) as vol:
        compare(vol, RECOVERED | {"edited.bin": INPUTS["after"]})
    print("PASS checkpoint-only view, old log terminator and per-inode fsync boundary.")


def check_dirty(dll, raw, first):
    # All three fixtures have CP_UMOUNT. Only the remount has a valid
    # post-checkpoint log. A stale first entry restores the clean view.
    for name in ("sample", "linux-7.3.8"):
        with opened(dll, Image(fixture(name))) as vol:
            assert dll.f2_volume_dirty(vol.handle) == 0
    image = Image(raw)
    image.flip(first * BLOCK_SIZE + FOOTER + 16)
    with opened(dll, image) as vol:
        assert vol.volume_info()[0][3] & 1
        assert dll.f2_volume_dirty(vol.handle) == 0
    print("PASS clean checkpoint, matching remount log, stale terminator and pending orphans.")


def check_invalid(dll, raw, first):
    cp, head = checkpoint(raw)
    orphan = (cp + 1) * BLOCK_SIZE
    for offset, value in ((0, 3), (0, 5), (BLOCK_SIZE - 12, 0), (BLOCK_SIZE - 8, 0),
                          (BLOCK_SIZE - 8, 1021), (BLOCK_SIZE - 4, 1)):
        image = Image(raw)
        image.mutate(orphan + offset, struct.pack("<I", value))
        with opened(dll, image, BAD):
            pass
    duplicate = Image(raw)
    duplicate.mutate(orphan + 4, struct.pack("<I", 6))
    duplicate.mutate(orphan + BLOCK_SIZE - 8, struct.pack("<I", 2))
    with opened(dll, duplicate, BAD):
        pass
    for flag in (8, 16, 0x1000, 0x2000, 0x4000, 0x8000):
        image = Image(raw)
        copy = head.copy()
        struct.pack_into("<I", copy, 132, u32(head, 132) | flag)
        rewrite_checkpoint(image, cp, copy)
        with opened(dll, image, BAD):
            pass
    for field, value in ((40, 0xffffffff), (70, 512)):
        image = Image(raw)
        copy = head.copy()
        struct.pack_into("<I" if field == 40 else "<H", copy, field, value)
        rewrite_checkpoint(image, cp, copy)
        with opened(dll, image, BAD):
            pass
    # Only the quotas are wrong. That does not matter for reading.
    image = Image(raw)
    copy = head.copy()
    struct.pack_into("<I", copy, 132, u32(head, 132) | 0x800)
    rewrite_checkpoint(image, cp, copy)
    with opened(dll, image) as vol:
        compare(vol, CHECKPOINT)  # The log belongs to a checkpoint with another CRC.
    print("PASS orphan identity, duplicate, count, index, error flags and warm cursor checks.")

    def reject(index, modify):
        image = Image(raw)
        rewrite_inode(image, Node(block=first + index), modify)
        with opened(dll, image, BAD, UNSUPPORTED):
            pass

    for block in (first, first - 1, len(raw) // BLOCK_SIZE, 0):
        reject(1, lambda n: struct.pack_into("<I", n, FOOTER + 20, block))
    reject(1, lambda n: struct.pack_into("<I", n, 400, u32(n, 396)))
    reject(1, lambda n: struct.pack_into("<I", n, 396, first))
    reject(2, lambda n: struct.pack_into("<I", n, 84, 7))
    reject(2, lambda n: struct.pack_into("<I", n, 88, 256))
    reject(2, lambda n: n.__setitem__(92, ord("/")))
    # A file can go after its last fsync, and a new one can take the name. In
    # the log, the last one is right, and nothing of the others is shown.
    for name, ino in ((b"edited.bin", 4), (b"sparse.bin", None)):
        image = Image(raw)
        rewrite_inode(image, Node(block=first + 2),
                      lambda n: struct.pack_into(f"<I{len(name)}s", n, 88, len(name), name))
        with opened(dll, image) as vol:
            expected = dict(RECOVERED)
            added = expected.pop("added.txt")
            if ino:
                expected[name.decode()] = added
            files = compare(vol, expected)
            assert files[name.decode()].ino == (7 if ino else 8)
            assert dll.f2_inode(vol.handle, ino or 7, c.byref(Node())) == BAD
    replacement = Image(raw)
    rewrite_inode(replacement, Node(block=first + 2),
                  lambda n: struct.pack_into("<I8s", n, 88, 8, b"keep.txt"))
    with opened(dll, replacement) as vol:
        expected = dict(RECOVERED)
        expected["keep.txt"] = expected.pop("added.txt")
        compare(vol, expected)
        assert dll.f2_inode(vol.handle, 5, c.byref(Node())) == BAD
    reject(2, lambda n: n.__setitem__(FOOTER + 8, 3))
    # The leaf at the end could belong to an fsync that never ended.
    image = Image(raw)
    rewrite_inode(image, Node(block=first + 3), lambda n: struct.pack_into("<I", n, 4052, 0))
    with opened(dll, image) as vol:
        assert dll.replay_count(vol.handle) == 4
        compare(vol, RECOVERED | {"sparse.bin": bytes(len(RECOVERED["sparse.bin"]))})
    for offset in (368, 396, FOOTER + 4):
        image = Image(raw)
        image.flip((first + 1) * BLOCK_SIZE + offset)
        with opened(dll, image, BAD):
            pass
    # The superblock requires a CRC. Neither a missing extra area nor
    # an extra area ending just before the CRC may disable that check.
    assert u32(raw, 1024 + 2180) & 0x20
    for field, value in ((3, bytes([raw[first * BLOCK_SIZE + 3] & ~0x20])),
                         (360, struct.pack("<H", 8))):
        image = Image(raw)
        image.mutate(first * BLOCK_SIZE + field, value)
        with opened(dll, image, UNSUPPORTED):
            pass
    bad_leaf = Image(raw)
    bad_leaf.mutate((first + 4) * BLOCK_SIZE + 167 * 4, struct.pack("<I", u32(page(raw, first + 1), 396)))
    with opened(dll, bad_leaf, BAD):
        pass
    print("PASS broken chains, inode CRC, duplicate claims, bad parent, name collisions and missing nodes.")


def check_io(dll, raw, first):
    cp, _ = checkpoint(raw)
    for block in (cp + 1, first, first + 3, first + 4, first + 5):
        failed = Image(raw)
        failed.failed.add(block)
        with opened(dll, failed, IO):
            pass
    image = Image(raw, batch=True)
    with opened(dll, image) as vol:
        files = dict(walk(vol, vol.inode(3)))
        node = files["edited.bin"]
        block = u32(page(raw, node.block), node.data_start)
        image.failed.add(block)
        assert vol.read(node, 0, 8192) == (IO, b"")
        image.failed.clear()
        assert vol.read(node, 0, 8192) == (OK, INPUTS["again"][:8192])
        # A changed record must not reuse a validated ownership claim.
        vol.inode(3)
        image.flip(node.block * BLOCK_SIZE + 396)
        assert vol.read(node, 0, 1) == (BAD, b"")
    print("PASS metadata I/O errors, failed data read, retry and changed log after mount.")


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    lib.f2_volume_dirty.argtypes = [c.c_void_p]
    lib.f2_volume_dirty.restype = c.c_int
    lib.replay_count.argtypes, lib.replay_count.restype = [c.c_void_p], c.c_uint32
    for stem, digest in HASHES.items():
        data = fixture(stem)
        assert hashlib.sha256(data).hexdigest() == digest
        check_linux(lib, data, stem == STEM)
        if stem == STEM:
            start = warm_start(data)
            check_prefix(lib, data, start)
            check_invalid(lib, data, start)
            check_io(lib, data, start)
        else:
            check_dirty(lib, data, warm_start(data))
        assert hashlib.sha256(data).hexdigest() == digest
        del data
