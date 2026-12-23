# SPDX-License-Identifier: GPL-3.0-only
"""Compare the driver's fs-verity reader with Linux 7.3.8 disk images."""
import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (
    BAD, BLOCK_SIZE, CANCELLED, INTEGRITY, IO, NO_MEMORY, OK, UNSUPPORTED,
    Image, Node, bind, fixture, opened, rewrite_inode, rewrite_super, u32,
)
from test_xattr import INODE_XATTR_END, entries

FEATURES = 2180
VERITY_FEATURE = 0x400
ADVISE = 2
VERITY_FLAG = 0x40
ENCRYPT_FLAG = 0x04
DESCRIPTOR_SIZE = 256
METADATA_ALIGNMENT = 65536
ALGORITHMS = {1: hashlib.sha256, 2: hashlib.sha512}
LABEL = "F2FS-VERITY"
FILL = 0xDB
GUARD = bytes([FILL]) * 16
VERITY_CONTEXT = c.c_uint64 * 64


def repeated_blocks(count, base):
    return b"".join(
        bytes([base + offset // BLOCK_SIZE % 26]) * min(BLOCK_SIZE, count - offset)
        for offset in range(0, count, BLOCK_SIZE)
    )


def padded(blob, size):
    return blob + bytes(-len(blob) % size)


def reference(payload, algorithm, blocksize, salt):
    """Merkle metadata of a file as written from root level to leaf level."""
    hash_algorithm = ALGORITHMS[algorithm]
    prefix = padded(salt, hash_algorithm().block_size)
    digests = [
        hash_algorithm(prefix + padded(payload[i:i + blocksize], blocksize)).digest()
        for i in range(0, len(payload), blocksize)
    ]
    levels = []
    while len(digests) > 1:
        level = padded(b"".join(digests), blocksize)
        levels.append(level)
        digests = [
            hash_algorithm(prefix + level[i:i + blocksize]).digest()
            for i in range(0, len(level), blocksize)
        ]
    root = digests[0] if digests else b""
    descriptor = struct.pack(
        "<BBBB4xQ64s32s144x", 1, algorithm, blocksize.bit_length() - 1,
        len(salt), len(payload), root, salt,
    )
    measurement = hash_algorithm(descriptor).digest().ljust(64, b"\0")
    return b"".join(reversed(levels)), descriptor, measurement


PAYLOADS = {
    "empty.bin": b"",
    "short.txt": b"F2FS verity short\n",
    "sha256.bin": repeated_blocks(140 * BLOCK_SIZE + 123, 65),
    "sha512.bin": repeated_blocks(70 * BLOCK_SIZE + 117, 97),
    "sparse.bin": b"S" * BLOCK_SIZE + bytes(19 * BLOCK_SIZE) + b"Z" * 91,
    "plain.txt": b"F2FS verity control\n",
}
FORMATS = {
    "empty.bin": (1, b""),
    "short.txt": (1, b""),
    "sha256.bin": (1, bytes.fromhex("00112233445566778899aabbccddeeff")),
    "sha512.bin": (2, bytes.fromhex("0123456789abcdeffedcba9876543210")),
    "sparse.bin": (1, b""),
}


def metadata_start(node):
    return (node.size + METADATA_ALIGNMENT - 1) & ~(METADATA_ALIGNMENT - 1)


def physical(data, node, logical):
    """The small fixture keeps all of its data and metadata slots in the inode."""
    index, remainder = divmod(logical, BLOCK_SIZE)
    assert not node.inline_data and index < node.addresses
    address = u32(data, node.block * BLOCK_SIZE + node.data_start + 4 * index)
    if not address:
        return None
    assert u32(data, 1024 + 92) <= address < len(data) // BLOCK_SIZE
    return address * BLOCK_SIZE + remainder


def disk_bytes(data, node, logical, size):
    result = bytearray()
    while size:
        count = min(size, BLOCK_SIZE - logical % BLOCK_SIZE)
        start = physical(data, node, logical)
        result += bytes(count) if start is None else data[start:start + count]
        logical += count
        size -= count
    return bytes(result)


def location_offset(data, node):
    """Find the descriptor-location value inside the fixture's inline xattrs."""
    assert not node.xattr_nid and node.xattr_words
    start = node.block * BLOCK_SIZE
    limit = start + INODE_XATTR_END
    header = limit - node.xattr_words * 4
    assert u32(data, header) == 0xF2F52011
    pos = header + 24
    while pos + 4 <= limit and u32(data, pos):
        index, n, length = struct.unpack_from("<BBH", data, pos)
        value = pos + 4 + n
        assert value + length <= limit
        if index == 11 and data[pos + 4:value] == b"v":
            assert length == 16
            return value - start
        pos = (value + length + 3) & ~3
    raise AssertionError(("Missing physical verity xattr", node.ino))


def write_metadata(image, node, logical, blob):
    for i in range(0, len(blob), BLOCK_SIZE):
        assert logical % BLOCK_SIZE == 0
        target = physical(image.data, node, logical + i)
        assert target is not None
        image.mutate(target, blob[i:i + BLOCK_SIZE])


def open_verity(volume, node, expected=OK):
    context = VERITY_CONTEXT()
    rc = volume.dll.f2_open_verity(volume.handle, c.byref(node), context)
    assert rc == expected, ("open verity", node.ino, rc, expected)
    return context


def checked_read(volume, node, offset, count, expected=OK, *, cancel=None, context=None):
    scratch = (c.c_uint8 * (count + 2 * len(GUARD))).from_buffer_copy(
        GUARD + bytes([FILL]) * count + GUARD
    )
    out = c.cast(c.byref(scratch, len(GUARD)), c.POINTER(c.c_uint8))
    done = c.c_uint32(0xffffffff)
    args = volume.handle, c.byref(node)
    tail = offset, out, count, c.byref(done)
    flag = c.byref(cancel) if cancel is not None else None
    if context is not None:
        rc = volume.dll.f2_read_verified(*args, context, *tail, flag)
    elif flag is not None:
        rc = volume.dll.f2_read_cancellable(*args, *tail, flag)
    else:
        rc = volume.dll.f2_read(*args, *tail)
    assert rc == expected, ("read verity", node.ino, offset, count, rc, expected)
    assert bytes(scratch[:len(GUARD)]) == bytes(scratch[-len(GUARD):]) == GUARD
    assert done.value <= count
    if rc != OK:
        assert done.value == 0
    region = bytes(scratch[len(GUARD):len(GUARD) + count])
    return region[:done.value], region


def test_linux_image(dll, data):
    with opened(dll, Image(data)) as volume:
        info, label = volume.volume_info()
        assert label == LABEL and info[1] & VERITY_FEATURE
        nodes = entries(volume)
        assert nodes.keys() >= PAYLOADS.keys(), nodes
        for name, payload in PAYLOADS.items():
            node = nodes[name]
            assert node.size == len(payload) and not node.unsupported
            assert node.verity == (name in FORMATS)
            assert volume.digest(node) == hashlib.sha256(payload).hexdigest(), name
            if name not in FORMATS:
                continue
            algorithm, salt = FORMATS[name]
            tree, descriptor, measurement = reference(payload, algorithm, BLOCK_SIZE, salt)
            metadata = metadata_start(node)
            dloc = node.block * BLOCK_SIZE + location_offset(data, node)
            assert struct.unpack_from("<IIQ", data, dloc) == (
                1, DESCRIPTOR_SIZE, metadata + len(tree),
            ), name
            assert disk_bytes(data, node, metadata, len(tree) + DESCRIPTOR_SIZE) == tree + descriptor, name

            pinned = open_verity(volume, node)
            assert bytes(pinned)[:64] == measurement, name
            # First and final block, unaligned cross-block reads, and the
            # boundary between two digest blocks in larger fixtures.
            boundaries = (0, 1, 4093, 4096, 63 * 4096 - 7, 64 * 4096 - 7,
                          128 * 4096 - 7, max(len(payload) - 13, 0), len(payload), len(payload) + 1)
            for i in boundaries:
                got, _ = checked_read(volume, node, i, 71, context=pinned)
                assert got == payload[i:i + 71], (name, i)

        sparse = nodes["sparse.bin"]
        assert physical(data, sparse, 0) and physical(data, sparse, 20 * BLOCK_SIZE)
        assert all(physical(data, sparse, n * BLOCK_SIZE) is None for n in range(1, 20))
        assert checked_read(volume, sparse, BLOCK_SIZE - 8, 24)[0] == b"S" * 8 + bytes(16)
        assert checked_read(volume, sparse, 20 * BLOCK_SIZE - 8, 24)[0] == bytes(8) + b"Z" * 16
    print("PASS Linux fs-verity data, sparse holes, EOF, SHA-256/SHA-512 Merkle trees and measurement digests.")
    return nodes


def test_corruption(dll, data, nodes):
    node = nodes["sha256.bin"]
    start = metadata_start(node)
    # This file covers both leaf blocks, and has one root block.
    desc_position = start + 3 * BLOCK_SIZE
    descriptor = physical(data, node, desc_position)
    assert descriptor is not None
    data0 = physical(data, node, 0)
    data1 = physical(data, node, BLOCK_SIZE)
    root = physical(data, node, start)
    first_leaf = physical(data, node, start + BLOCK_SIZE)
    second_leaf = physical(data, node, start + 2 * BLOCK_SIZE)
    assert all(p is not None for p in (data0, data1, root, first_leaf, second_leaf))

    for block, file_offset in (
        (data0 + BLOCK_SIZE - 2, 0),  # Outside the requested prefix.
        (root + 5, 0),
        (first_leaf + 19, 0),
        (second_leaf + 77, 130 * BLOCK_SIZE),
        (descriptor + 19, 0),  # The root digest field.
    ):
        image = Image(data)
        image.flip(block)
        with opened(dll, image) as volume:
            current = volume.inode(node.ino)
            _, region = checked_read(volume, current, file_offset, 37, INTEGRITY)
            assert region == bytes([FILL]) * 37
            # Control fetch remains independent of the protected inode.
            plain = volume.inode(nodes["plain.txt"].ino)
            assert volume.read(plain, 0, 40) == (OK, PAYLOADS["plain.txt"])

    changed = Image(data)
    with opened(dll, changed) as volume:
        current = volume.inode(node.ino)
        pinned = open_verity(volume, current)
        changed.flip(data1 + 210)
        _, region = checked_read(volume, current, 0, 2 * BLOCK_SIZE, INTEGRITY, context=pinned)
        assert region[:BLOCK_SIZE] in (bytes([FILL]) * BLOCK_SIZE, PAYLOADS["sha256.bin"][:BLOCK_SIZE])
        assert region[BLOCK_SIZE:] == bytes([FILL]) * BLOCK_SIZE

    # A corrupt hash block outside the requested path only affects its
    # descendants. Its siblings can still be checked against the root.
    changed = Image(data)
    changed.flip(second_leaf + 77)
    with opened(dll, changed) as volume:
        current = volume.inode(node.ino)
        assert volume.read(current, 0, 17) == (OK, PAYLOADS["sha256.bin"][:17])

    # Raw disk bytes beyond the logical EOF never participate in the hash.
    tail = node.size % BLOCK_SIZE
    end = physical(data, node, node.size)
    assert end is not None and tail
    after_eof = Image(data)
    after_eof.flip(end + 3)
    with opened(dll, after_eof) as volume:
        current = volume.inode(node.ino)
        assert volume.read(current, node.size - 7, 20) == (OK, PAYLOADS["sha256.bin"][-7:])

    for block in (data0, root, first_leaf, descriptor):
        image = Image(data)
        image.failed.add(block // BLOCK_SIZE)
        with opened(dll, image) as volume:
            _, region = checked_read(volume, volume.inode(node.ino), 0, 37, IO)
            assert region == bytes([FILL]) * 37
    print("PASS data and Merkle corruption, guarded output, selective path checks, EOF padding and storage errors.")


def test_invalid_metadata(dll, data, nodes):
    node = nodes["sha256.bin"]
    location = location_offset(data, node)
    metadata = metadata_start(node)
    desc_position = metadata + 3 * BLOCK_SIZE
    descriptor = physical(data, node, desc_position)

    values = (
        (location, "<I", 2, UNSUPPORTED),
        (location + 4, "<I", DESCRIPTOR_SIZE - 1, BAD),
        (location + 8, "<Q", metadata - 1, BAD),
        (location + 8, "<Q", (1 << 64) - 1, BAD),
        (location + 8, "<Q", desc_position + 32, BAD),
        (location - 5, "<B", 1, BAD),  # Missing namespace 11.
    )
    for offset, layout, value, status in values:
        image = Image(data)
        rewrite_inode(image, node, lambda raw: struct.pack_into(layout, raw, offset, value))
        with opened(dll, image) as volume:
            current = volume.inode(node.ino)
            open_verity(volume, current, status)
            assert volume.read(current, 0, 17) == (status, b"")

    for logical in (metadata, desc_position):
        image = Image(data)
        pointer = node.data_start + 4 * (logical // BLOCK_SIZE)
        rewrite_inode(image, node, lambda raw: struct.pack_into("<I", raw, pointer, 0))
        with opened(dll, image) as volume:
            assert volume.read(volume.inode(node.ino), 0, 17) == (BAD, b"")

    values = (
        (0, "<B", 2, UNSUPPORTED),  # Descriptor version.
        (1, "<B", 127, UNSUPPORTED),  # Hash algorithm.
        (3, "<B", 33, BAD),  # Salt size.
        (8, "<Q", node.size - 1, BAD),
        (112, "<B", 1, BAD),  # Reserved field.
    )
    for offset, layout, value, status in values:
        image = Image(data)
        image.mutate(descriptor + offset, struct.pack(layout, value))
        with opened(dll, image) as volume:
            current = volume.inode(node.ino)
            open_verity(volume, current, status)
            assert volume.read(current, 0, 17) == (status, b"")

    signed = Image(data)
    rewrite_inode(signed, node, lambda raw: struct.pack_into("<I", raw, location + 4, DESCRIPTOR_SIZE + 1))
    signed.mutate(descriptor + 4, struct.pack("<I", 1))
    signed.mutate(descriptor + DESCRIPTOR_SIZE, b"x")
    with opened(dll, signed) as volume:
        current = volume.inode(node.ino)
        open_verity(volume, current, UNSUPPORTED)
        assert volume.read(current, 0, 17) == (UNSUPPORTED, b"")

    empty = nodes["empty.bin"]
    empty_descriptor = physical(data, empty, metadata_start(empty))
    corrupt_empty = Image(data)
    corrupt_empty.flip(empty_descriptor + 16)
    with opened(dll, corrupt_empty) as volume:
        open_verity(volume, volume.inode(empty.ino), BAD)

    for offset, flags in ((ADVISE, ENCRYPT_FLAG), (3, 2)):
        image = Image(data)
        short = nodes["short.txt"]
        rewrite_inode(image, short, lambda raw: raw.__setitem__(offset, raw[offset] | flags))
        with opened(dll, image) as volume:
            current = volume.inode(short.ino)
            assert current.verity and current.unsupported
            open_verity(volume, current, UNSUPPORTED)
            assert volume.read(current, 0, 17) == (UNSUPPORTED, b"")

    compressed = fixture("cluster-7.3.8")
    with opened(dll, Image(compressed)) as volume:
        original = next(n for n in entries(volume).values() if n.compression and n.kind == 1)
    image = Image(compressed)
    rewrite_super(image, FEATURES, u32(compressed, 1024 + FEATURES) | VERITY_FEATURE)
    rewrite_inode(image, original, lambda raw: raw.__setitem__(ADVISE, raw[ADVISE] | VERITY_FLAG))
    with opened(dll, image) as volume:
        current = volume.inode(original.ino)
        assert current.verity and current.cluster_pages and not current.unsupported
        # A forged flag must never allow a fallback to unverified decompression.
        open_verity(volume, current, BAD)
        assert volume.read(current, 0, 17) == (BAD, b"")
    print("PASS invalid descriptors, unsupported signatures, encrypted/inline files and missing verity metadata.")


def test_packed_blocks(dll, data, node):
    payload = PAYLOADS["sparse.bin"]
    location = location_offset(data, node)
    metadata = metadata_start(node)
    for blocksize, algorithm in ((1024, 1), (2048, 2)):
        salt = bytes.fromhex("0102030405")
        tree, descriptor, measurement = reference(payload, algorithm, blocksize, salt)
        assert len(tree) > blocksize and len(tree + descriptor) <= 2 * BLOCK_SIZE
        changed = Image(data)
        rewrite_inode(changed, node, lambda raw: struct.pack_into("<Q", raw, location + 8, metadata + len(tree)))
        write_metadata(changed, node, metadata, tree + descriptor)
        with opened(dll, changed) as volume:
            current = volume.inode(node.ino)
            pinned = open_verity(volume, current)
            assert bytes(pinned)[:64] == measurement
            assert volume.digest(current) == hashlib.sha256(payload).hexdigest()
            assert checked_read(volume, current, blocksize - 7, 20, context=pinned)[0] == b"S" * 20
            assert checked_read(volume, current, 20 * BLOCK_SIZE - 7, 20, context=pinned)[0] == bytes(7) + b"Z" * 13
    print("PASS independent 1 KiB SHA-256 and 2 KiB SHA-512 packed Merkle blocks.")


def test_pinned_state(dll, data, nodes):
    node = nodes["short.txt"]
    original = PAYLOADS["short.txt"]
    replacement = b"X" + original[1:]
    _, descriptor, measurement = reference(replacement, 1, BLOCK_SIZE, b"")
    image = Image(data)
    with opened(dll, image) as volume:
        current = volume.inode(node.ino)
        pinned = open_verity(volume, current)
        unrelated = volume.inode(nodes["sha256.bin"].ino)
        _, region = checked_read(volume, unrelated, 0, 12, BAD, context=pinned)
        assert region == bytes([FILL]) * 12

        # Simulate a subsequent media revision with a new unsigned digest.
        # The open stream keeps the descriptor read at its original open.
        image.mutate(physical(data, node, 0), replacement)
        image.mutate(physical(data, node, metadata_start(node)), descriptor)
        _, region = checked_read(volume, current, 0, len(original), INTEGRITY, context=pinned)
        assert region == bytes([FILL]) * len(original)

        reopened = open_verity(volume, current)
        assert bytes(reopened)[:64] == measurement
        assert checked_read(volume, current, 0, len(original), context=reopened)[0] == replacement
    print("PASS stream proofs are tied to their inode and retain the descriptor chosen at open.")


def test_cancel_and_workspace(dll, data, nodes):
    node = nodes["sha256.bin"]
    logical = [metadata_start(node), 0, BLOCK_SIZE]
    targets = [physical(data, node, offset) // BLOCK_SIZE for offset in logical]
    for target in (None, *targets):
        flag = c.c_uint8()

        class CancellingImage(Image):
            def read_block(self, context, index, dest):
                status = super().read_block(context, index, dest)
                if index == target:
                    flag.value = 1
                return status

        image = CancellingImage(data)
        with opened(dll, image) as volume:
            current = volume.inode(node.ino)
            flag.value = int(target is None)
            _, region = checked_read(volume, current, 0, 2 * BLOCK_SIZE, CANCELLED, cancel=flag)
            assert region[-BLOCK_SIZE:] == bytes([FILL]) * BLOCK_SIZE
            assert volume.read(current, 0, 21) == (OK, PAYLOADS["sha256.bin"][:21])

    with opened(dll, Image(data)) as volume:
        current = volume.inode(node.ino)
        dll.workspace_limit(volume.handle, 0)
        assert volume.read(current, 0, 16) == (NO_MEMORY, b"")
        plain = volume.inode(nodes["plain.txt"].ino)
        assert volume.read(plain, 0, 40) == (OK, PAYLOADS["plain.txt"])
        dll.workspace_limit(volume.handle, 0xffffffff)
        assert volume.read(current, 0, 21) == (OK, PAYLOADS["sha256.bin"][:21])
    print("PASS cancellable verification without copying the cancelled block, workspace refusal and retry.")


def test_verified_batches(dll, data, nodes):
    node = nodes["sha256.bin"]
    payload = PAYLOADS["sha256.bin"]
    first = physical(data, node, 0) // BLOCK_SIZE
    runs = []
    flag = c.c_uint8()

    class TracedImage(Image):
        cancel = False

        def read_blocks(self, context, index, count, dest):
            status = super().read_blocks(context, index, count, dest)
            if index == first:
                runs.append(count)
                if self.cancel:
                    flag.value = 1
            return status

    image = TracedImage(data, batch=True)
    with opened(dll, image) as volume:
        pinned = open_verity(volume, node)
        start, size = 37, 39 * BLOCK_SIZE
        expected = payload[start:start + size]
        dll.workspace_limit(volume.handle, 4 * BLOCK_SIZE + 128)
        assert checked_read(volume, node, start, size, context=pinned)[0] == expected
        assert not runs
        dll.workspace_limit(volume.handle, 0xffffffff)
        for limit, want in ((7, 7), (256, 32)):
            dll.set_read_limit(volume.handle, limit)
            assert checked_read(volume, node, start, size, context=pinned)[0] == expected
            assert runs.pop() == want
        assert checked_read(volume, node, 1, BLOCK_SIZE, context=pinned)[0] == payload[1:1 + BLOCK_SIZE]
        assert runs.pop() == 2

        for name in ("sha256.bin", "sha512.bin", "sparse.bin"):
            original = PAYLOADS[name]
            got, region = checked_read(volume, nodes[name], 9, len(original) + 23)
            assert got == original[9:] and region[len(got):] == bytes([FILL]) * 32

        image.failed.add(first + 5)
        _, region = checked_read(volume, node, start, size, IO, context=pinned)
        assert region == bytes([FILL]) * size
        image.failed.clear()
        image.cancel = True
        _, region = checked_read(volume, node, start, size, CANCELLED, context=pinned, cancel=flag)
        assert flag.value and region == bytes([FILL]) * size
        image.cancel = False
        bad = 5 * BLOCK_SIZE
        address = physical(data, node, bad) + 37
        image.flip(address)
        _, region = checked_read(volume, node, start, size, INTEGRITY, context=pinned)
        assert region[:bad - start] == payload[start:bad]
        assert region[bad - start:] == bytes([FILL]) * (size - bad + start)
        image.flip(address)
        assert checked_read(volume, node, start, size, context=pinned)[0] == expected
    print("PASS verified runs respect transfer and memory limits, EOF, holes, CRC, cancellation and I/O errors.")


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    dll.f2_open_verity.argtypes = [c.c_void_p, c.POINTER(Node), c.c_void_p]
    dll.f2_open_verity.restype = c.c_int
    dll.f2_read_verified.argtypes = [
        *dll.f2_read_cancellable.argtypes[:2], c.c_void_p, *dll.f2_read_cancellable.argtypes[2:],
    ]
    dll.f2_read_verified.restype = c.c_int
    data = fixture("verity-7.3.8")
    nodes = test_linux_image(dll, data)
    test_corruption(dll, data, nodes)
    test_invalid_metadata(dll, data, nodes)
    test_packed_blocks(dll, data, nodes["sparse.bin"])
    test_pinned_state(dll, data, nodes)
    test_cancel_and_workspace(dll, data, nodes)
    test_verified_batches(dll, data, nodes)


if __name__ == "__main__":
    main()
