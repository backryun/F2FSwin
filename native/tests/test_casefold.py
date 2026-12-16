# SPDX-License-Identifier: GPL-3.0-only
"""Check Unicode 12.1 filename keys and casefold metadata on a Linux 7.3.8 image."""
import argparse
import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_casefold_fixture import ALIASES, FILES, LABEL, STEM, TARGETS
from test_core import (BAD, DIR, FILE, OK, UNSUPPORTED, Image, Node, bind,
                       fixture, opened, rewrite_inode, rewrite_super, u32, walk)
from test_links import readlink

RAW_SHA256 = "07bc05204c565451403b5160909950890e53c382ed6b0cd14cd04f09f2f9df80"
FEATURES = 2180
ENCODING = 2758
CASEFOLD_FEATURE = 0x1000
INODE_FLAGS = 80
CASEFOLD_FLAG = 0x40000000
KEY_SIZE = 255
GUARD = bytes([0xa7]) * 16
FOLDED_DIRS = {"folded", "folded/Nested"}
PLAIN_DIRS = {"", "plain"}


def key(dll, name):
    raw = name.encode("utf-16-le", errors="surrogatepass")
    source = (c.c_uint16 * (len(raw) // 2)).from_buffer_copy(raw)
    output = (c.c_uint8 * (KEY_SIZE + 2 * len(GUARD))).from_buffer_copy(
        GUARD + bytes([0xcd]) * KEY_SIZE + GUARD
    )
    pos = len(GUARD)
    pointer = c.cast(c.byref(output, pos), c.POINTER(c.c_uint8))
    length = dll.f2_fold_name(source, len(source), pointer)
    assert bytes(source) == raw, ("modified input", name)
    assert bytes(output[:pos]) == bytes(output[-pos:]) == GUARD, ("modified guard", name)
    assert -1 <= length < KEY_SIZE, (name, length)
    disk = name.encode("utf-8", errors="surrogatepass")
    actual = (c.c_uint8 * len(output)).from_buffer_copy(GUARD + bytes(KEY_SIZE) + GUARD)
    target = c.cast(c.byref(actual, pos), c.POINTER(c.c_uint8))
    assert dll.f2_fold_utf8(disk, len(disk), target) == length, repr(name)
    assert bytes(actual[:pos]) == bytes(actual[-pos:]) == GUARD
    if length >= 0:
        assert actual[pos:pos + length + 1] == output[pos:pos + length + 1], repr(name)
    if length <= 0:
        return length, b""
    assert output[pos + length] == 0, ("missing terminator", name)
    return length, bytes(output[pos:pos + length])


def check_keys(dll):
    for invalid in (b"\x80", b"\xc0\xaf", b"\xe0\x80\x80", b"\xed\xa0\x80", b"\xf0\x80\x80\x80",
                    b"\xf4\x90\x80\x80", b"\xf5\x80\x80\x80", b"\xe2\x82", b"\xc2A",
                    "ΐ".encode() * 43 + b"\xff"):
        assert dll.f2_fold_utf8(invalid, len(invalid), (c.c_uint8 * KEY_SIZE)()) == -1
    vectors = (
        ("Mixed.TXT", "mixed.txt"),
        ("Straße", "strasse"),
        ("CAFÉ", "cafe\u0301"),
        ("ΟΣ", "οσ"),
        ("ος", "οσ"),
        ("\u0130I\u0131", "i\u0307i\u0131"),
        ("\U00010400", "\U00010428"),
        ("\u212b", "a\u030a"),
        ("\ufb03", "ffi"),
        ("\u2460\U0001D400", "\u2460\U0001D400"),
        ("\U00010570", "\U00010570"),
        ("한글각", "\u1112\u1161\u11ab\u1100\u1173\u11af\u1100\u1161\u11a8"),
        ("A\u0315\u0301\u0327", "a\u0327\u0301\u0315"),
        ("A\u0301\u0300", "a\u0301\u0300"),
        ("A\u0300\u0301", "a\u0300\u0301"),
        ("Jo\u200dIn\u00adEr\uFE0F\U000E0100", "joiner"),
        ("A" * 254, "a" * 254),
        ("ΐ" * 42, "\u03b9\u0308\u0301" * 42),
    )
    for spelling, expected in vectors:
        wanted = expected.encode("utf-8")
        assert key(dll, spelling) == (len(wanted), wanted), spelling
    for opaque in ("\u200d\ufe0f", "A" * 255, "ΐ" * 43):
        assert key(dll, opaque) == (0, b""), opaque
    for invalid in ("", "a\0b", "\ud800", "\udc00", "\ud800a", "\udc00\ud800",
                    "A" * 256, "\u20ac" * 86):
        assert key(dll, invalid) == (-1, b""), repr(invalid)
    print(f"PASS Unicode 12.1 filename keys, {len(vectors)} vectors and invalid or opaque boundaries.")


def check_volume(dll, data):
    assert hashlib.sha256(data).hexdigest() == RAW_SHA256
    superblock = data[1024:1024 + 3072]
    assert u32(superblock, FEATURES) & CASEFOLD_FEATURE
    assert struct.unpack_from("<HH", superblock, ENCODING) == (1, 0)
    with opened(dll, Image(data)) as volume:
        assert volume.volume_info()[1] == LABEL
        root = volume.inode(3)
        entries = dict(walk(volume, root))
        entries[""] = root
        assert entries.keys() == FILES.keys() | TARGETS.keys() | FOLDED_DIRS | PLAIN_DIRS
        for path, node in entries.items():
            assert not node.unsupported, path
            assert node.casefold == (path in FOLDED_DIRS), path
            assert (node.kind == DIR) == (path in FOLDED_DIRS or path in PLAIN_DIRS), path
        assert entries["folded"].inline_data and not entries["folded/Nested"].inline_data
        for path, expected in FILES.items():
            node = entries[path]
            assert node.kind == FILE
            assert volume.digest(node) == hashlib.sha256(expected).hexdigest(), path
        for path, target in TARGETS.items():
            assert readlink(volume, entries[path]) == (OK, target.encode("utf-8")), path
        assert entries["plain/Base.txt"].ino != entries["plain/base.txt"].ino
        for alias, disk_path in ALIASES.items():
            parent = ""
            assert alias not in entries
            for requested, stored in zip(alias.split("/"), disk_path.split("/"), strict=True):
                if entries[parent].casefold:
                    left = key(dll, requested)
                    right = key(dll, stored)
                    assert left[0] > 0 and left == right, (requested, stored)
                else:
                    assert requested == stored
                parent = f"{parent}/{stored}" if parent else stored
    print(f"PASS Linux 7.3.8 casefold image, {len(FILES)} file hashes and {len(ALIASES)} folded spellings.")
    return entries


def check_metadata(dll, data, entries):
    # The version and flags occupy adjacent little-endian 16-bit fields.
    for encoding, flags in ((0, 0), (2, 0), (0xFFFF, 0), (1, 4), (1, 0x8000)):
        image = Image(data)
        rewrite_super(image, ENCODING, encoding | (flags << 16))
        with opened(dll, image, UNSUPPORTED):
            pass
    for flags in (1, 2, 3):
        image = Image(data)
        rewrite_super(image, ENCODING, 1 | (flags << 16))
        with opened(dll, image) as volume:
            assert volume.inode(entries["folded"].ino).casefold

    image = Image(data)
    rewrite_super(image, FEATURES, u32(data, 1024 + FEATURES) & ~CASEFOLD_FEATURE)
    with opened(dll, image) as volume:
        assert not volume.inode(entries["plain"].ino).casefold
        assert dll.f2_inode(volume.handle, entries["folded"].ino, c.byref(Node())) == BAD
        assert dll.f2_inode(volume.handle, entries["folded/Nested"].ino, c.byref(Node())) == BAD

    def flag_casefold(raw):
        struct.pack_into("<I", raw, INODE_FLAGS, u32(raw, INODE_FLAGS) | CASEFOLD_FLAG)

    for path in ("plain/control.txt", "plain/tofold"):
        image = Image(data)
        node = entries[path]
        rewrite_inode(image, node, flag_casefold)
        with opened(dll, image) as volume:
            assert dll.f2_inode(volume.handle, node.ino, c.byref(Node())) == BAD, path

    print("PASS casefold version, encoding flags and directory inode validation.")


def check_reference(dll, path):
    """Compare against digests from Linux 7.3.8 utf8_casefold, UTF8_NFDICF."""
    data = path.read_bytes()
    assert hashlib.sha256(data).hexdigest() == "8cabbd6293c88ca05f0b601ade0fd16978ac670a077c0e0f419986ddd33c6941"

    def digest(names, count):
        h = hashlib.sha256()
        seen = 0
        for name in names:
            length, folded = key(dll, name)
            assert length >= 0
            h.update(bytes([length]) + folded)
            seen += 1
        assert seen == count
        return h.hexdigest()

    def normalization_inputs():
        for line in data.decode("utf-8").splitlines():
            line = line.partition("#")[0].strip()
            if line and not line.startswith("@"):
                for column in line.split(";")[:5]:
                    yield "".join(chr(int(word, 16)) for word in column.split())

    scalars = (chr(cp) for cp in range(1, 0x110000) if not 0xd800 <= cp <= 0xdfff)
    assert digest(scalars, 1112063) == "95d3b8504bee2315eb2a1c4e88c1b3d0e3861f84919dd6afabf23cea027cdf60"
    # Compare each spelling independently. Folding U+0345 can affect ordering.
    assert digest(normalization_inputs(), 94100) == "df0d46182d3a0bccc1a414aada5f70f2205ab3c22131a42580b4832ebcdb57f3"
    print("PASS Linux 7.3.8 reference keys for 1,112,063 scalars and 94,100 normalization inputs.")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("test_dll", type=Path)
    cli.add_argument("--normalization-test", type=Path, help="Unicode 12.1.0 NormalizationTest.txt")
    args = cli.parse_args()
    dll = c.CDLL(str(args.test_dll.resolve()))
    bind(dll)
    dll.f2_fold_name.argtypes = [c.POINTER(c.c_uint16), c.c_uint32, c.POINTER(c.c_uint8)]
    dll.f2_fold_name.restype = c.c_int
    dll.f2_fold_utf8.argtypes = [c.c_char_p, c.c_uint32, c.POINTER(c.c_uint8)]
    dll.f2_fold_utf8.restype = c.c_int
    dll.f2_readlink.argtypes = [
        c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint8), c.c_uint32, c.POINTER(c.c_uint32),
    ]
    dll.f2_readlink.restype = c.c_int
    check_keys(dll)
    if args.normalization_test:
        check_reference(dll, args.normalization_test)
    data = fixture(STEM)
    entries = check_volume(dll, data)
    check_metadata(dll, data, entries)


if __name__ == "__main__":
    main()
