# SPDX-License-Identifier: GPL-3.0-only
"""Logs with nodes and names that were gone again before the reset."""

import ctypes as c
import hashlib
import lzma
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_orphan_fixture import update
from make_reuse_fixture import PAGES, reuse_files
from test_core import (
    BAD, FIXTURES, UNSUPPORTED, Image, Node, bind, opened, rewrite_inode, u32, walk,
)

HASHES = {
    4096: "9418f6ea59bb87d3b6287bf6e03da785303eecfd2cd4e3c76e90e5d6b19abdc5",
    16384: "494ce8aa0d1648b509b27d2c11daa5af3a1ecf44f8a8ccb17c4a8a75f19ba24b",
}


def compare(vol, block, expected):
    files = dict(walk(vol, vol.inode(3)))
    assert files.keys() == expected.keys()
    for name, node in files.items():
        if isinstance(expected[name], bytes):
            assert vol.read(node, 0, 64)[1] == expected[name], name
            continue
        size, pages = expected[name]
        assert node.size == size, name
        # No page ever held anything elsewhere.
        found, places = {}, {near for page in (100, *PAGES[block]) for near in (page - 1, page, page + 1)}
        for number in sorted(place for place in places if 0 <= place < size // block):
            status, data = vol.read(node, number * block, block)
            assert status == 0, (name, number, status)
            if any(data):
                found[number] = data
        assert found.keys() == pages.keys(), (name, sorted(found), sorted(pages))
        assert all(found[at] == update(number, block)[:block] for at, number in pages.items()), name
    return files


def records(raw, block):
    """The blocks of the log with their node, inode and offset."""
    pack = max((struct.unpack_from("<Q", raw, at * block)[0], at) for at in (512, 1024) if any(raw[at * block:][:8]))[1]
    head = raw[pack * block:(pack + 1) * block]
    at = u32(raw, 1024 + 92) + u32(head, 40) * 512 + struct.unpack_from("<H", head, 70)[0]
    stamp, result = head[:4] + head[-4:], []
    while raw[(at + 1) * block - 12:(at + 1) * block - 4] == stamp:
        nid, ino, offset = struct.unpack_from("<III", raw, (at + 1) * block - 24)
        result.append((at, nid, ino, offset >> 3))
        at = u32(raw, (at + 1) * block - 4)
    return result


def run(dll, block):
    with lzma.open(FIXTURES / f"reuse-{block}-7.4.img.xz") as src:
        raw = src.read()
    assert hashlib.sha256(raw).hexdigest() == HASHES[block]
    for batch in (False, True):
        with opened(dll, Image(raw, batch=batch)) as vol:
            files = compare(vol, block, reuse_files(block))
    log = records(raw, block)
    image = Image(raw)
    image.flip((log[0][0] + 1) * block - 8)
    with opened(dll, image) as vol:
        before = compare(vol, block, reuse_files(block, False))
        numbers = {name: node.ino for name, node in before.items()}
    for name in ("old.txt", "twice.txt"):
        assert files[name].ino != numbers[name]
    # Every shorter log is a valid one, too, and shows some saved state.
    complete = False
    for count in range(1, len(log)):
        image = Image(raw)
        image.flip((log[count][0] + 1) * block - 8)
        with opened(dll, image) as vol:
            found = dict(walk(vol, vol.inode(3)))
            assert found.keys() == files.keys()
            # Its indirect node has no leaf, but this fsync was complete.
            if log[count - 1][2] == numbers["empty.bin"]:
                assert found["empty.bin"].size == files["empty.bin"].size
                complete = True
    assert complete
    # An inode names a new direct node that nobody has saved.
    ino = numbers["roots.bin"]
    inode = [at for at, nid, owner, _ in log if nid == owner == ino][-1]
    for value, status in ((u32(raw, (inode + 1) * block - 40) + 1, BAD), (3, BAD)):
        image = Image(raw)
        rewrite_inode(image, Node(block=inode), lambda p: struct.pack_into("<I", p, block - 40, value), block)
        with opened(dll, image, status, UNSUPPORTED):
            pass
    print(f"PASS {block} bytes, {len(log)} records, nodes that went away, leaves in their place and reused names.")


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    for size in HASHES:
        run(lib, size)
