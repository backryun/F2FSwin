# SPDX-License-Identifier: GPL-3.0-only
"""Compare long, interleaved recovery chains with Linux and check the log index boundary."""

import ctypes as c
import hashlib
import lzma
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_orphan_fixture import fsync_files, update
from test_core import (
    BAD, BLOCK_SIZE, FIXTURES, IO, NO_MEMORY, OK, UNSUPPORTED,
    Image, Node, bind, crc32, opened, page, rewrite_inode, u32, walk,
)

CASES = {
    4096: ("9c3f6af10135d2c45bd3bb31aa5aef641000b942120cd0d3479ae3f8bcc4f2f6", 6656, 7680),
    16384: ("c0053e4732e7cdee06eead7fff929896ea4eb434da51afd753aff6a22b6a04de", 6144, 7168),
}


def compare(vol, expected, count):
    assert vol.dll.replay_count(vol.handle) == count
    for _ in range(2):
        files = dict(walk(vol, vol.inode(3)))
        assert files.keys() == expected.keys()
    for name, data in expected.items():
        assert files[name].size == len(data)
        assert vol.digest(files[name]) == hashlib.sha256(data).hexdigest(), name
        assert vol.read(files[name], 4085, 32) == (OK, data[4085:])


def check_chain(dll, raw, b, second, third):
    chain = list(range(4610, 5120)) + list(range(second, second + 512)) + list(range(third, third + 30))
    cp = 1024 * b
    stamp = raw[cp:cp + 4] + raw[cp + b - 4:cp + b]
    for i, n in enumerate(chain):
        end = (n + 1) * b
        assert raw[end - 12:end - 4] == stamp
        assert u32(raw, end - 4) == (chain[i + 1] if i + 1 < len(chain) else n + 1)
        assert u32(raw, end - 20) == (6 if i >= 1050 else 5 if i % 3 == 2 else 4)
    assert u32(raw, (chain[-2] + 1) * b - 16) & 4
    assert not u32(raw, (chain[-1] + 1) * b - 16) & 4
    with opened(dll, Image(raw, batch=True)) as vol:
        assert vol.volume_info()[1] == f"FSYNC-{b}"
        compare(vol, fsync_files(True), 1052)
        with opened(dll, Image(raw)) as candidate:
            assert dll.same_recovery(vol.handle, candidate.handle)
            image = candidate.image
            for limit in (0, 1024, 32768, 65536):
                dll.workspace_limit(candidate.handle, limit)
                assert dll.mount_image(candidate.handle, image.callback, len(raw)) == NO_MEMORY
                assert dll.replay_count(candidate.handle) == 0
            dll.workspace_limit(candidate.handle, 0xffffffff)
            image.failed.add((chain[-1] + 1) * b // BLOCK_SIZE - 1)
            assert dll.mount_image(candidate.handle, image.callback, len(raw)) == IO
            image.failed.clear()
            assert dll.mount_image(candidate.handle, image.callback, len(raw)) == OK
            assert dll.same_recovery(vol.handle, candidate.handle)
            compare(vol, fsync_files(True), 1052)

    # Truncate on either side of the former cap, at growth boundaries,
    # and between the new inode's name and content updates.
    for n in (0, 16, 17, 510, 768, 769, 1022, 1024, 1025, 1051):
        image = Image(raw)
        image.flip((chain[n] + 1) * b - 8)
        if not n:
            expected = fsync_files(False)
        elif n == 1051:
            expected = fsync_files(True) | {"added.bin": update(1051)}
        else:
            expected = {"first.bin": update(n if n % 3 else n - 1), "second.bin": update(n - n % 3)}
        with opened(dll, image) as vol:
            compare(vol, expected, n)

    for n in (768, 1024, 1051):
        image = Image(raw)
        image.flip(chain[n] * b + 368)
        with opened(dll, image, BAD):
            pass
    image = Image(raw)
    image.failed.add((chain[-1] + 2) * b // BLOCK_SIZE - 1)
    with opened(dll, image, IO):
        pass
    print(f"PASS {b} bytes, 1052 fsync records, three Linux hashes, prefix cuts, growth failures, CRC and I/O.")
    if b == 4096:
        check_identity(dll, raw, chain)


def check_identity(dll, raw, chain):
    image = Image(raw)
    # An earlier superseded record changes, with the same final file data.
    rewrite_inode(image, Node(block=chain[800]), lambda p: p.__setitem__(16, p[16] ^ 1))
    with opened(dll, Image(raw)) as a, opened(dll, image) as b:
        compare(b, fsync_files(True), 1052)
        assert not dll.same_recovery(a.handle, b.handle)
    # A later fsync for a different file cannot commit an unmarked write.
    image = Image(raw)
    rewrite_inode(image, Node(block=chain[1048]), lambda p: p.__setitem__(4080, 1))
    with opened(dll, image) as vol:
        compare(vol, fsync_files(True) | {"first.bin": update(1048)}, 1052)
    # The new name came from a different log page. Both pages must agree.
    image = Image(raw)
    rewrite_inode(image, Node(block=chain[-2]), lambda p: p.__setitem__(92, ord("x")))
    with opened(dll, image, BAD):
        pass
    print("PASS replay identity, per-file fsync boundaries and inherited name consistency.")


class LongChain:
    """Synthesize inode pages on demand. The last record owns a real data block."""

    def __init__(self, raw, count):
        self.raw, self.count = raw, count
        self.superblocks = []
        for index in (0, 1):
            sb = bytearray(page(raw, index))
            for offset, value in ((36, len(self) // BLOCK_SIZE), (44, 144), (48, 151), (68, 144)):
                struct.pack_into("<I", sb, 1024 + offset, value)
            struct.pack_into("<I", sb, 4092, crc32(sb[1024:4092]))
            self.superblocks.append(bytes(sb))
        self.segments = [1] + [i for i in range(8, 144) if i not in (29, 59)]
        self.base = {s: i * 512 - 2 for i, s in enumerate(self.segments)}
        self.template = page(raw, 4610)
        seed = crc32(raw[1132:1148], 0xffffffff)
        seed = crc32(self.template[4076:4080], seed)
        seed = crc32(self.template[68:72], seed)
        self.prefix = crc32(self.template[:368] + bytes(4) + self.template[372:4092], seed)

    def __len__(self):
        return (4096 + 144 * 512) * BLOCK_SIZE

    def __getitem__(self, key):
        assert key.start % BLOCK_SIZE == 0 and key.stop == key.start + BLOCK_SIZE
        n = key.start // BLOCK_SIZE
        if n < 2:
            return self.superblocks[n]
        seg, slot = divmod(n - 4096, 512)
        if seg not in self.base or n < 4610:
            return self.raw[key]
        i = self.base[seg] + slot
        if i >= self.count:
            return bytes(BLOCK_SIZE)
        following = n + 1 if slot < 511 else 4096 + self.segments[(i + 3) // 512] * 512
        tail = struct.pack("<I", following)
        return self.template[:368] + struct.pack("<I", crc32(tail, self.prefix)) + self.template[372:4092] + tail


def check_limit(dll, raw):
    with opened(dll, Image(LongChain(raw, 65535))) as vol:
        compare(vol, {"first.bin": update(1), "second.bin": update(0)}, 65535)
    with opened(dll, Image(LongChain(raw, 65536)), UNSUPPORTED):
        pass
    print("PASS last representable 16-bit claim at 65535, fail closed at 65536.")


def run(dll, b):
    digest, second, third = CASES[b]
    with lzma.open(FIXTURES / f"fsync-{b}-7.3.8.img.xz") as f:
        raw = f.read()
    assert len(raw) == 256 << 20 and hashlib.sha256(raw).hexdigest() == digest
    check_chain(dll, raw, b, second, third)
    if b == 4096:
        check_limit(dll, raw)


if __name__ == "__main__":
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.replay_count.argtypes = [c.c_void_p]
    dll.same_recovery.argtypes = [c.c_void_p, c.c_void_p]
    for size in CASES:
        run(dll, size)
