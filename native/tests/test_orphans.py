# SPDX-License-Identifier: GPL-3.0-only
"""Exercise multi-block orphan checkpoints from two Linux 7.3.8 reset images."""

import ctypes as c
import hashlib
import lzma
from pathlib import Path
import random
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_orphan_fixture import AFTER, KEEP
from test_core import (
    BAD, BLOCK_SIZE, FIXTURES, IO, NO_MEMORY, OK, Image, Node, bind, crc32, opened, u32, walk,
)

CASES = {
    4096: (2041, "cba97ab4a9eef98320b4288979b50be5ae23388eeb8e36583df7455e0c7e7fac"),
    16384: (4093, "344fbb410cfd48dd7687c63dfbc12c2962e5e51bf6191679edc88ef2b72f8363"),
}
FIRST = 1025


def layout(raw, block, count):
    slots = (block - 16) // 4
    blocks = (count + slots - 1) // slots
    ids = []
    for i in range(blocks):
        start = (FIRST + i) * block
        n = min(count - i * slots, slots)
        assert struct.unpack_from("<IHHII", raw, start + block - 16) == (0, i + 1, blocks, n, 0)
        ids.extend(struct.unpack_from(f"<{n}I", raw, start))
    assert ids == list(range(5, count + 5))
    return ids, slots, blocks


def check_view(vol, ids, block):
    info, label = vol.volume_info()
    assert info[3] == 0x46 and label == f"ORPHAN-{block}"
    count = c.c_uint32()
    index = vol.dll.orphan_index(vol.handle, c.byref(count))
    assert count.value == len(ids) and index[:count.value] == ids
    for _ in range(2):
        files = dict(walk(vol, vol.inode(3)))
        assert files.keys() == {"keep.txt", "added.txt"}
        for name, ino, data in (("keep.txt", 4, KEEP), ("added.txt", ids[-1] + 1, AFTER)):
            node = files[name]
            assert (node.ino, node.size) == (ino, len(data))
            assert vol.digest(node) == hashlib.sha256(data).hexdigest()
    # Every deleted ID must be denied before going back to disk.
    vol.image.failed = range(vol.image.capacity // BLOCK_SIZE)
    for ino in ids:
        assert vol.dll.f2_inode(vol.handle, ino, c.byref(Node())) == BAD, ino
    vol.image.failed = set()
    return index


def check_index(dll, raw, block, ids, slots):
    shuffled = ids.copy()
    random.Random(738).shuffle(shuffled)
    image = Image(raw)
    for i, ino in enumerate(shuffled):
        offset = (FIRST + i // slots) * block + i % slots * 4
        image.mutate(offset, struct.pack("<I", ino))
    with opened(dll, Image(raw, batch=True)) as a, opened(dll, image) as b:
        original = check_view(a, ids, block)
        candidate = check_view(b, ids, block)
        assert dll.same_recovery(a.handle, b.handle)
        candidate[len(ids) - 1] += 1
        assert not dll.same_recovery(a.handle, b.handle)
        assert original[len(ids) - 1] == ids[-1]

        # Candidate allocation failure and I/O failure must permit a fresh retry.
        dll.workspace_limit(b.handle, len(ids) * 4 - 1)
        assert dll.mount_image(b.handle, image.callback, len(raw)) == NO_MEMORY
        dll.workspace_limit(b.handle, len(ids) * 4)
        image.failed.add(FIRST * block // BLOCK_SIZE)
        assert dll.mount_image(b.handle, image.callback, len(raw)) == IO
        check_view(a, ids, block)
        image.failed.clear()
        assert dll.mount_image(b.handle, image.callback, len(raw)) == OK
        assert dll.same_recovery(a.handle, b.handle)
    print(f"PASS {block} bytes, {len(ids)} orphan IDs, Linux replay hashes, shuffle, identity and retry.")


def replace_block(image, block, address, data):
    assert len(data) == block
    for offset in range(0, block, BLOCK_SIZE):
        image.mutate(address * block + offset, bytes(data[offset:offset + BLOCK_SIZE]))


def set_checkpoint(image, block, fields):
    start = (FIRST - 1) * block
    head = bytearray(image.data[start:start + block])
    assert u32(head, 164) == block - 4
    for offset, value in fields.items():
        struct.pack_into("<I", head, offset, value)
    struct.pack_into("<I", head, block - 4, crc32(head[:-4]))
    for address in (FIRST - 1, FIRST - 2 + u32(head, 136)):
        replace_block(image, block, address, head)


def check_full(dll, raw, block, ids, blocks):
    # Drop the one-entry tail, slide the compact summary back a block
    # and reseal both ends. The new CP CRC makes the old fsync log stale.
    image = Image(raw)
    summary = FIRST + blocks
    replace_block(image, block, summary - 1, raw[summary * block:(summary + 1) * block])
    for address in range(FIRST, summary - 1):
        image.mutate((address + 1) * block - 10, struct.pack("<H", blocks - 1))
    set_checkpoint(image, block, {136: blocks + 2, 140: blocks})
    with opened(dll, image) as vol:
        count = c.c_uint32()
        index = dll.orphan_index(vol.handle, c.byref(count))
        assert count.value == len(ids) - 1 and index[:count.value] == ids[:-1]
        assert list(dict(walk(vol, vol.inode(3)))) == ["keep.txt"]
    print(f"PASS {block} bytes, exactly full last block with {count.value} IDs in the index.")


def check_invalid(dll, raw, block, ids, slots, blocks):
    first = FIRST * block
    last = first + (blocks - 1) * block
    for i in range(blocks):
        start = first + i * block
        tail = start + block - 16
        image = Image(raw)
        image.failed.add(tail // BLOCK_SIZE)
        with opened(dll, image, IO):
            pass
        for off, fmt, value in ((0, "I", 1), (4, "H", i), (6, "H", blocks + 1),
                                (8, "I", 0), (8, "I", slots + 1), (12, "I", 1)):
            image = Image(raw)
            image.mutate(tail + off, struct.pack("<" + fmt, value))
            with opened(dll, image, BAD):
                pass
    for off, value in ((last - 8, slots - 1), (last, ids[0]), (last, ids[-2]),
                       (last, 0), (last, 3), (last, 4), (last, 0xffffffff),
                       (last, ids[-1] + 2), (last + 4, ids[0]), (last + block - 8, slots)):
        image = Image(raw)
        image.mutate(off, struct.pack("<I", value))
        with opened(dll, image, BAD):
            pass
    for field in (144, 148):
        image = Image(raw)
        set_checkpoint(image, block, {field: len(ids)})
        with opened(dll, image, BAD):
            pass
    # Both reset images put the final orphan in the second NAT copy.
    page, slot = divmod(ids[-1], block // 9)
    record = (3072 + page) * block + slot * 9
    assert u32(raw, record + 1) == ids[-1]
    inode = u32(raw, record + 5) * block
    assert u32(raw, inode + block - 24) == ids[-1]
    image = Image(raw)
    image.flip(inode + 368)  # inode checksum
    with opened(dll, image, BAD):
        pass
    image = Image(raw)
    image.failed.add((inode + block - 1) // BLOCK_SIZE)
    with opened(dll, image, IO):
        pass
    print(f"PASS {blocks} orphan blocks, bad trailers, CP counts, padding, duplicates, inode checks and I/O.")


def run(dll, block, count, digest):
    with lzma.open(FIXTURES / f"orphans-{block}-7.3.8.img.xz") as f:
        raw = f.read()
    assert len(raw) == 256 << 20 and hashlib.sha256(raw).hexdigest() == digest
    ids, slots, blocks = layout(raw, block, count)
    check_index(dll, raw, block, ids, slots)
    check_full(dll, raw, block, ids, blocks)
    check_invalid(dll, raw, block, ids, slots, blocks)


if __name__ == "__main__":
    dll = c.CDLL(sys.argv[1])
    bind(dll)
    dll.orphan_index.argtypes = [c.c_void_p, c.POINTER(c.c_uint32)]
    dll.orphan_index.restype = c.POINTER(c.c_uint32)
    dll.same_recovery.argtypes = [c.c_void_p, c.c_void_p]
    dll.same_recovery.restype = c.c_int
    for block, (count, digest) in CASES.items():
        run(dll, block, count, digest)
