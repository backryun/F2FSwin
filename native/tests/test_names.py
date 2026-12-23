# SPDX-License-Identifier: GPL-3.0-only
"""Read names that Windows cannot represent from the Linux 7.3.8 fixture."""

import ctypes as c
import hashlib
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_name_fixture import FILES, FOLD_ALIASES, FOLDED, FOLDED_MANY, LABEL, LINKS, MANY, STEM, contents
from test_core import END, OK, Entry, Image, Node, bind, fixture, opened
from test_links import readlink
from test_lookup import probe


def listing(volume, node):
    cursor, found = c.c_uint64(), {}
    while True:
        rc, entry = volume.next_entry(node, cursor)
        if rc == END:
            return found
        name = bytes(entry.name[:entry.length])
        assert rc == OK and name not in found, name
        found[name] = entry.ino


def fold(dll, name):
    key = (c.c_uint8 * 255)()
    length = dll.f2_fold_utf8(name, len(name), key)
    # Linux hashes the raw bytes of a name it cannot fold.
    return bytes(key[:length]) if length > 0 else name


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.f2_readlink.argtypes = [
        c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint8), c.c_uint32, c.POINTER(c.c_uint32),
    ]
    dll.f2_lookup_exact.argtypes = [c.c_void_p, c.POINTER(Node), c.c_char_p, c.c_uint32,
                                    c.c_char_p, c.c_uint32, c.POINTER(Entry)]
    dll.f2_fold_utf8.argtypes = [c.c_char_p, c.c_uint32, c.POINTER(c.c_uint8)]
    with opened(dll, Image(fixture(STEM))) as volume:
        assert volume.volume_info()[1] == LABEL
        root = listing(volume, volume.inode(3))
        assert root.keys() == {b"odd", b"many", b"folded"} | LINKS.keys()
        odd, many, folded = (volume.inode(root[name]) for name in (b"odd", b"many", b"folded"))
        rows = listing(volume, odd)
        assert rows.keys() == set(FILES) | {b"sub:dir."}
        for name in FILES:
            node = volume.inode(rows[name])
            assert volume.digest(node) == hashlib.sha256(contents(name)).hexdigest(), name
        for link, target in LINKS.items():
            assert readlink(volume, volume.inode(root[link])) == (OK, target), link

        numbered = listing(volume, many)
        assert len(numbered) == MANY + 1 and numbered[b"hard?link"] == rows[b"12:30:00.log"]
        for i in range(MANY):
            name = b"2026-12-23 12:%d.log" % i
            assert probe(volume, many, name) == numbered[name]

        names = listing(volume, folded)
        assert folded.casefold and len(names) == FOLDED_MANY + len(FOLDED)
        for name in names:
            assert probe(volume, folded, name, fold(dll, name)) == names[name]
        for alias, name in FOLD_ALIASES.items():
            assert fold(dll, alias) == fold(dll, name)
    print(f"PASS Linux 7.3.8 names, {len(FILES)} contents, {len(LINKS)} link targets and "
          f"{MANY + len(names)} hashed probes.")


if __name__ == "__main__":
    main()
