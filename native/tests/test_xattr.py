# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the F2FS extended attribute stream used by the kernel build."""
import argparse
import ctypes as c
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import active_nodes
from test_core import (
    BAD, BLOCK_SIZE, DIR, IO, NO_MEMORY, OK, SIT_RECORD_SIZE, SUMMARY_JOURNAL_SIZE,
    Image, Node, bind, checkpoint, fixture, opened, rewrite_inode, sit_location,
    sit_without_block, u32, walk,
)

XATTR_MAX = 8192
INODE_XATTR_END = 4052
NODE_FOOTER = 4072
USER = 1
TRUSTED = 4
HEADER = struct.pack("<II16x", 0xF2F52011, 1)
GUARD = bytes([0xDD]) * 16


def entries(volume):
    info, _ = volume.volume_info()
    return dict(walk(volume, volume.inode(info[5])))


def raw_attrs(volume, node, capacity=XATTR_MAX, expected=OK):
    before = bytes(node)
    scratch = (c.c_uint8 * (capacity + 2 * len(GUARD))).from_buffer_copy(
        GUARD + bytes(capacity) + GUARD
    )
    out = c.cast(c.byref(scratch, len(GUARD)), c.POINTER(c.c_uint8))
    used = c.c_uint32(0xFFFFFFFF)
    status = volume.dll.f2_xattrs(volume.handle, c.byref(node), out, capacity, c.byref(used))
    assert bytes(node) == before
    assert bytes(scratch[:len(GUARD)]) == bytes(scratch[-len(GUARD):]) == GUARD
    assert status == expected, ("xattr status", node.ino, status, expected)
    assert used.value <= capacity
    if status != OK:
        assert used.value == 0
    return bytes(scratch[len(GUARD):len(GUARD) + used.value])


def encode(index, name, data):
    record = struct.pack("<BBH", index, len(name), len(data)) + name + data
    return record + bytes(-len(record) % 4)


def decode(raw):
    result = {}
    offset = 0
    while offset < len(raw):
        index, name_len, value_len = struct.unpack_from("<BBH", raw, offset)
        start = offset + 4
        value = start + name_len
        end = value + value_len
        key = (index, raw[start:value])
        assert key not in result and index
        result[key] = raw[value:end]
        offset = (end + 3) & ~3
    assert offset == len(raw)
    return result


def rewrite_inline(image, node, raw):
    size = node.xattr_words * 4
    assert len(raw) <= size and not node.xattr_nid

    def change(inode):
        inode[INODE_XATTR_END - size:INODE_XATTR_END] = raw.ljust(size, b"\0")

    rewrite_inode(image, node, change)


def test_inline_boundaries(dll):
    data = fixture("modern")
    with opened(dll, Image(data)) as volume:
        node = entries(volume)["tiny.txt"]
        assert node.xattr_words > 6 and not node.xattr_nid

    size = node.xattr_words * 4
    # An entry can end at the region boundary. Linux supplies an implicit
    # end marker in its in-memory copy when no bytes remain on disk.
    full = encode(USER, b"edge", bytes(range(size - len(HEADER) - 8)))
    assert len(HEADER + full) == size
    normal = encode(USER, b"note", b"\x00\xff")
    acl = encode(2, b"", bytes.fromhex("01000000"))
    unknown = encode(200, b"opaque-name", b"opaque")
    valid = (
        (b"", b""),
        (HEADER, b""),
        (HEADER + normal + acl + unknown, normal + acl + unknown),
        (HEADER + full, full),
    )
    for raw, expected in valid:
        image = Image(data)
        rewrite_inline(image, node, raw)
        with opened(dll, image) as volume:
            assert raw_attrs(volume, volume.inode(node.ino), capacity=size) == expected
            assert not raw_attrs(volume, volume.inode(node.ino), capacity=size - 1, expected=NO_MEMORY)

    invalid = (
        bytes([1]) + HEADER[1:] + normal,
        bytes(24) + normal,
        HEADER[:4] + bytes(20) + normal,
        HEADER[:4] + struct.pack("<I", 1025) + HEADER[8:] + normal,
        HEADER + normal + normal,
        HEADER + encode(USER, b"embedded\0nul", b""),
        HEADER + encode(0, b"zero-index", b"A"),
        HEADER + struct.pack("<BBH", USER, 1, 0xffff) + b"a",
    )
    for raw in invalid:
        image = Image(data)
        rewrite_inline(image, node, raw)
        with opened(dll, image) as volume:
            assert not raw_attrs(volume, volume.inode(node.ino), expected=BAD)
    print("PASS inline xattrs, implied terminator, binary/opaque values, malformed lists and buffer bounds.")


def test_linux_xattrs(dll):
    data = fixture("xattr-7.3.8")
    span = bytes((37 * i + 11) & 255 for i in range(3072))
    expected = {
        "external.txt": {(USER, b"note"): b"external note"},
        "inline.txt": {
            (USER, b"note"): b"inline note",
            (USER, b"empty"): b"",
            (USER, b"binary"): b"\x41\x00\xff\x7f",
            (TRUSTED, b"note"): b"trusted note",
        },
        "mixed.txt": {
            (USER, b"tiny"): b"first",
            (USER, b"span"): span,
            (USER, b"tail"): b"after external value",
            (USER, b"Case"): b"uppercase",
            (USER, b"case"): b"lowercase",
            (USER, b"n" * 250): b"long name",
            (USER, b"m" * 249): b"long visible",
        },
        "folder": {(USER, b"note"): b"directory note"},
        "plain.txt": {},
    }
    with opened(dll, Image(data)) as volume:
        _, label = volume.volume_info()
        assert label == "F2FS-XATTR"
        nodes = entries(volume)
        for name, attrs in expected.items():
            node = nodes[name]
            assert decode(raw_attrs(volume, node)) == attrs, name
            if node.kind != DIR:
                content = f"F2FS xattr 7.3.8: {name}\n".encode("ascii")
                assert volume.read(node, 0, len(content) + 1) == (OK, content)
        assert nodes["inline.txt"].xattr_words and not nodes["inline.txt"].xattr_nid
        assert not nodes["external.txt"].xattr_words and nodes["external.txt"].xattr_nid
        node = nodes["mixed.txt"]
        first_value = len(HEADER) + len(encode(USER, b"tiny", b"first")) + 4 + len(b"span")
        assert node.xattr_nid and first_value < node.xattr_words * 4 < first_value + len(span)

    owner, xnode = active_nodes(data)[node.xattr_nid]
    assert owner == node.ino
    base = xnode * BLOCK_SIZE
    for offset in (NODE_FOOTER, NODE_FOOTER + 4, NODE_FOOTER + 8):
        image = Image(data)
        image.mutate(base + offset, bytes(4))
        with opened(dll, image) as volume:
            assert not raw_attrs(volume, volume.inode(node.ino), expected=BAD)

    image = Image(data)
    image.failed.add(xnode)
    with opened(dll, image) as volume:
        assert not raw_attrs(volume, volume.inode(node.ino), expected=IO)

    # This image uses compact summaries. Mutate its active records while
    # leaving the inode and xnode footers intact.
    cp, head = checkpoint(data)
    assert u32(head, 132) & 4
    nat = (cp + u32(head, 140)) * BLOCK_SIZE
    nat_count = struct.unpack_from("<H", data, nat)[0]
    nat_entry = next(nat + 2 + i * 13 for i in range(nat_count)
                     if u32(data, nat + 2 + i * 13) == node.xattr_nid)
    wrong_owner = Image(data)
    wrong_owner.mutate(nat_entry + 5, struct.pack("<I", nodes["inline.txt"].ino))
    wrong_owner.failed.add(xnode)
    with opened(dll, wrong_owner) as volume:
        assert not raw_attrs(volume, volume.inode(node.ino), expected=BAD)

    sit = nat + SUMMARY_JOURNAL_SIZE
    sit_count = struct.unpack_from("<H", data, sit)[0]
    segment, bit, *_ = sit_location(data, xnode)
    sit_entry = next(sit + 2 + i * (4 + SIT_RECORD_SIZE) for i in range(sit_count)
                     if u32(data, sit + 2 + i * (4 + SIT_RECORD_SIZE)) == segment)
    record = data[sit_entry + 4:sit_entry + 4 + SIT_RECORD_SIZE]
    unallocated = Image(data)
    unallocated.mutate(sit_entry + 4, sit_without_block(record, bit))
    unallocated.failed.add(xnode)
    with opened(dll, unallocated) as volume:
        assert not raw_attrs(volume, volume.inode(node.ino), expected=BAD)

    print("PASS Linux 7.3.8 xattrs in all three layouts, including a value spanning both nodes.")
    print("PASS xattr node footer, NAT owner, SIT live block and read failure checks.")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("test_dll", type=Path)
    cli.add_argument("--synthetic-only", action="store_true")
    args = cli.parse_args()
    dll = c.CDLL(str(args.test_dll.resolve()))
    bind(dll)
    dll.f2_xattrs.argtypes = [
        c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint8), c.c_uint32, c.POINTER(c.c_uint32),
    ]
    dll.f2_xattrs.restype = c.c_int
    test_inline_boundaries(dll)
    if not args.synthetic_only:
        test_linux_xattrs(dll)


if __name__ == "__main__":
    main()
