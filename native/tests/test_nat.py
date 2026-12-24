# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the last NAT bit in a checkpoint and the first bit in its payload."""

import ctypes as c
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from nat_fixture import BLOCK, BOUNDARY, LINUX_74, SIZES, load_blocks
from test_core import BAD, FILE, IO, Image, Node, bind, opened, rewrite_checkpoint, rewrite_super, u32

FILES = (
    ("before.bin", 8193, "4575817eff51c4196aaaa437716f557e85a9f8468a9b5bf801743bfbc1ddfe04"),
    ("after.bin", 8293, "f680463c69a98f076363fdacd702f172d5033c163f029bd9fbb600d38726285c"),
)


class SparsePages:
    """Single-block reads for the common Image callback and mutation helpers."""

    def __init__(self, name):
        self.size = SIZES[name.removesuffix("-7.4")]
        self.pages = load_blocks(name)

    def __len__(self):
        return self.size

    def __getitem__(self, key):
        if isinstance(key, int):
            return self.pages.get(key // BLOCK, bytes(BLOCK))[key % BLOCK]
        assert key.start % BLOCK == 0 and key.stop == key.start + BLOCK
        return self.pages.get(key.start // BLOCK, bytes(BLOCK))


def test_files(dll, name, data):
    sb = data.pages[0][1024:]
    first = u32(sb, 76)
    cp = max((first, first + 512), key=lambda addr: struct.unpack_from("<Q", data.pages[addr])[0])
    head = data.pages[cp]
    large = name == "large"
    extended = name != "ordinary"
    assert u32(sb, 1664) == int(large)
    assert u32(head, 164) == (192 if extended else 4092)
    assert bool(u32(head, 132) & 0x400) == extended
    assert (u32(head, 156), u32(head, 160)) == ((384, 4608) if large else (64, 64))
    image = Image(data)
    if large:
        assert BOUNDARY == 14196000
        assert head[-1] & 1 == 0 and data.pages[cp + 1][0] & 0x80
        # The compact journal contains only the root. Poison both inactive
        # copies so reads cannot accidentally use them, even speculatively.
        assert u32(head, 132) & 4
        assert struct.unpack_from("<HI", data.pages[cp + u32(head, 140)]) == (1, 3)
        image.failed.update([70111, 69600])
    with opened(dll, image) as volume:
        info, label = volume.volume_info()
        assert (info[0], label) == (len(data), "F2FS-NAT")
        assert info[2] == struct.unpack_from("<Q", head)[0]
        entries = dict(volume.directory(volume.inode(3)))
        assert set(entries) == {f"pad-{i}" for i in range(502)} | {f[0] for f in FILES}
        for i, (filename, size, sha) in enumerate(FILES):
            node = entries[filename]
            assert node.kind == FILE and node.size == size and volume.digest(node) == sha
            assert node.ino == (BOUNDARY - 1 if large else 458) + i
            if large:
                # These are independent on-disk addresses from the Linux fixture.
                assert node.block == (247742, 247792)[i]
    return cp


def test_boundary(dll, data, cp):
    head = data.pages[cp]
    payload = (cp + 1) * BLOCK
    # Select the stale NAT page for just one file. Its old inode is no
    # longer live in the SIT. The adjacent file must still be readable.
    for side in (0, 1):
        image = Image(data)
        if side == 0:
            changed = bytearray(head)
            changed[-1] ^= 1
            rewrite_checkpoint(image, cp, changed)
        else:
            image.mutate(payload, bytes([data[payload] ^ 0x80]))
        with opened(dll, image) as volume:
            assert dll.f2_inode(volume.handle, BOUNDARY - 1 + side, c.byref(Node())) == BAD
            neighbor = volume.inode(BOUNDARY - side)
            assert volume.digest(neighbor) == FILES[1 - side][2]

    for offset in (156, 160):
        image = Image(data)
        changed = bytearray(head)
        struct.pack_into("<I", changed, offset, u32(head, offset) - 1)
        rewrite_checkpoint(image, cp, changed)
        with opened(dll, image, BAD):
            pass
    image = Image(data)
    rewrite_super(image, 1664, 0)
    with opened(dll, image, BAD):
        pass
    image = Image(data)
    # SIT follows the 708 remaining NAT bytes in the payload.
    assert data[payload + 708] & 0x80
    image.mutate(payload + 708, b"\0")
    with opened(dll, image, BAD):
        pass

    image = Image(data)
    image.failed.add(cp + 1)
    with opened(dll, image, IO):
        pass
    image = Image(data)
    image.failed.add(70112)
    with opened(dll, image) as volume:
        assert dll.f2_inode(volume.handle, BOUNDARY, c.byref(Node())) == IO
        image.failed.clear()
        assert volume.digest(volume.inode(BOUNDARY)) == FILES[1][2]

    image = Image(data)
    image.flip(cp * BLOCK + 192)
    older = u32(data.pages[0], 1024 + 76)
    assert older != cp
    with opened(dll, image) as volume:
        assert volume.volume_info()[0][2] == struct.unpack_from("<Q", data.pages[older])[0]
        assert volume.digest(volume.inode(BOUNDARY)) == FILES[1][2]
    image.flip(older * BLOCK + 192)
    with opened(dll, image, BAD):
        pass


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    for stem in (*SIZES, LINUX_74):
        name = stem.removesuffix("-7.4")
        data = SparsePages(stem)
        cp = test_files(dll, name, data)
        if name == "large":
            test_boundary(dll, data, cp)
    print("PASS Linux 7.3.8 and 7.4 NAT: ordinary, extended, 320 GiB boundary, stale copies, CRC fallback and I/O faults.")


if __name__ == "__main__":
    main()
