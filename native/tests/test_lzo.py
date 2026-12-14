# SPDX-License-Identifier: GPL-3.0-only
"""Check LZO1X opcodes and Linux 7.3.8 F2FS LZO and LZO-RLE clusters."""

import argparse
import ctypes as c
import hashlib
from pathlib import Path
import random
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (BAD, BLOCK_SIZE, IO, OK, UNSUPPORTED, Image,
                       bind, crc32, fixture, opened, page, rewrite_inode, u32, walk)

END = b"\x11\x00\x00"
VERSION1 = b"\x11\x01"
CLUSTER_HEADER = 24
COMPRESSED = 0xfffffffe
MODES = {0: 8, 3: 16}
GUARD = bytes([0xd3]) * 16
RAW_SHA256 = "93e49bbd418684e89c9ef48c44df47cf04d935f1f323788d8000999237293400"


def extension(length):
    """Write the zero bytes and final nonzero byte of a length extension."""
    blocks, final = divmod(length - 1, 255)
    return bytes(blocks) + bytes([final + 1])


def literals(data):
    if len(data) <= 238:
        return bytes([17 + len(data)]) + data
    return b"\0" + extension(len(data) - 18) + data


def zero_run(length, after=b""):
    n = length - 4
    return bytes([0x18 | (n & 7), 0xfc | len(after), 0xff, n >> 3]) + after


def vectors():
    """Construct known streams from the Linux staging LZO format description."""
    yield "empty", END, b""
    yield "empty v0", b"\x11\x00" + END, b""
    yield "empty v1", VERSION1 + END, b""

    for length in (1, 2, 3, 4, 18, 238, 239, 273, 274, 529):
        data = bytes(i % 251 for i in range(length))
        yield f"{length}-byte literals", literals(data) + END, data

    # Short matches interpret the first byte according to the preceding run.
    yield "two-byte match after one literal", b"\x12A\x01\x00B" + END, b"AAAB"
    nearby = bytes(range(251)) * 9
    yield "three-byte match after long literals", literals(nearby) + b"\0\0" + END, nearby + nearby[-2049:-2046]
    for count in range(3, 9):
        match = bytes([(count - 1) << 5 | 2, 0]) + b"xy"
        yield f"{count}-byte overlapping match", b"\x12Z" + match + END, b"Z" * (count + 1) + b"xy"

    for count in (33, 34, 288, 289, 16383, 1048575):
        length = bytes([0x20 | (count - 2)]) if count < 34 else b"\x20" + extension(count - 33)
        yield f"{count}-byte long match", b"\x12Q" + length + b"\0\0" + END, b"Q" * (count + 1)

    # The highest distance is valid in version 0. Version 1 uses the same
    # three-byte token prefix for a run of zeroes instead.
    distant = (bytes(range(251)) * 196)[:49151]
    for distance, token in ((16385, b"\x11\x04\x00"), (49151, b"\x19\xfc\xff")):
        yield f"distance {distance}", literals(distant) + token + END, distant + distant[-distance:][:3]
    length = b"\x10" + extension(300 - 9)
    yield "extended distant match", literals(distant) + length + b"\x04\0" + END, distant + distant[-16385:][:300]

    for count, after in ((4, b""), (7, b"x"), (8, b"xy"), (2050, b"xyz"), (2051, b"")):
        data = VERSION1 + b"\x12Z" + zero_run(count, after) + END
        yield f"{count}-byte zero run, {len(after)} literals", data, b"Z" + bytes(count) + after

    repeat = zero_run(2051)
    for mib in (1, 2, 4):
        zeros = mib * 1024 * 1024 - 1
        whole, last = divmod(zeros, 2051)
        payload = VERSION1 + b"\x12Z" + repeat * whole + zero_run(last) + END
        yield f"versioned {mib} MiB output", payload, b"Z" + bytes(zeros)


def decoder_tests(dll):
    decode = dll.f2_lzo_decode
    decode.argtypes = c.c_void_p, c.c_uint32, c.c_void_p, c.c_uint32
    decode.restype = c.c_int

    def check(label, stream, size, expected=None):
        source = c.create_string_buffer(stream, len(stream))
        output = c.create_string_buffer(GUARD + bytes(size) + GUARD)
        result = decode(source, len(stream), c.addressof(output) + len(GUARD), size)
        assert result == (expected is not None), label
        assert source.raw == stream, (label, "changed input")
        assert output[:len(GUARD)] == output[len(GUARD) + size:-1] == GUARD, (label, "changed guard")
        if expected is not None:
            assert output[len(GUARD):len(GUARD) + size] == expected, label

    count = rejects = 0
    for name, stream, expected in vectors():
        count += 1
        size = len(expected)
        check(name, stream, size, expected)
        check(f"{name} with trailing input", stream + b"\0", size)
        check(f"{name} with extra output space", stream, size + 1)
        rejects += 2
        if size:
            check(f"{name} with insufficient output", stream, size - 1)
            rejects += 1
        # Sweep every truncation of the short streams. On long runs, exercise
        # the significant boundaries without quadratic copying.
        prefixes = range(len(stream)) if len(stream) <= 64 else (0, 1, 2, 3, len(stream) - 3,
                                                                  len(stream) - 2, len(stream) - 1)
        for prefix in prefixes:
            check(f"{name} cut to {prefix}", stream[:prefix], size)
            rejects += 1

    bad = (
        ("missing literal extension terminator", b"\0" * 270, 256),
        ("literal run outside input", b"\x16AB" + END, 9),
        ("match before available history", b"\x12Z\x44\0" + END, 4),
        ("truncated distant match", b"\x12Z\x19\xfc", 4),
        ("truncated middle match", b"\x12Z\x21\0", 4),
        ("missing match extension terminator", b"\x12Z\x20\0\0", 4),
        ("invalid distant match extension", b"\x12Z\x18\0\0\0", 4),
        ("version 1 with missing run operand", VERSION1 + b"\x12Z\x1f\xfc\xff", 9),
        ("zero run without version 1", b"\x12Z" + zero_run(4) + END, 5),
        ("future version", b"\x11\x02\x12A" + END, 1),
        ("noncanonical end marker flags", b"\x12A\x11\x01\x00", 1),
        ("noncanonical end marker length", b"\x12A\x12\x00\x00", 1),
    )
    for name, stream, size in bad:
        check(name, stream, size)
    print(f"PASS LZO1X and LZO-RLE decoder. {count} valid vectors and {rejects + len(bad)} malformed inputs with guarded buffers.")
    return decode


def payload(raw, node):
    slots = struct.unpack_from(f"<{node.cluster_pages}I", page(raw, node.block), node.data_start)
    assert slots[0] == COMPRESSED
    addresses = tuple(n for n in slots[1:] if 0 < n < COMPRESSED)
    assert addresses and slots[1:1 + len(addresses)] == addresses
    data = b"".join(page(raw, n) for n in addresses)
    length = u32(data, 0)
    assert (len(addresses) - 1) * BLOCK_SIZE < CLUSTER_HEADER + length <= len(addresses) * BLOCK_SIZE
    return addresses, data[CLUSTER_HEADER:CLUSTER_HEADER + length]


def fixture_tests(dll):
    from make_lzo_fixture import FORMATS, LABEL, MIXED, fixture_files

    raw = fixture("lzo-7.3.8")
    assert hashlib.sha256(raw).hexdigest() == RAW_SHA256
    expected = fixture_files()
    with opened(dll, Image(raw)) as vol:
        entries = dict(walk(vol, vol.inode(3)))
        assert vol.volume_info()[1] == LABEL
        assert entries.keys() == expected.keys()
        for name, node in entries.items():
            if name in FORMATS:
                fmt = FORMATS[name]
                assert not node.unsupported and node.cluster_pages == 1 << fmt.log
                assert node.compression == MODES[fmt.codec] | (2 if fmt.checksum else 0)
                addresses, compressed = payload(raw, node)
                header = page(raw, addresses[0])
                assert u32(header, 4) == (crc32(compressed) if fmt.checksum else 0)
                if fmt.codec == 3:
                    assert compressed.startswith(VERSION1)
                else:
                    assert not compressed.startswith(VERSION1)
            else:
                assert not node.compression
            assert node.size == len(expected[name])
            assert vol.digest(node) == hashlib.sha256(expected[name]).hexdigest()

        rng = random.Random(738)
        names = sorted(entries)
        for i in range(256):
            name = names[i % len(names)]
            node = entries[name]
            start = rng.randrange(node.size + 1)
            length = rng.randrange(1, 65537)
            assert vol.read(node, start, length) == (OK, expected[name][start:start + length])
        for name in MIXED:
            node = entries[name]
            size = node.cluster_pages * BLOCK_SIZE
            for start in range(size - 23, node.size, size):
                assert vol.read(node, start, 1024) == (OK, expected[name][start:start + 1024])

    print(f"PASS Linux 7.3.8 LZO and LZO-RLE. {len(entries)} file hashes, 256 seeks, and mixed-cluster boundaries.")
    return raw, entries, expected, FORMATS


def invalid_clusters(dll, raw, entries, expected, formats):
    for name, fmt in formats.items():
        node = entries[name]
        addresses, compressed = payload(raw, node)
        first = addresses[0] * BLOCK_SIZE
        other = next(key for key, other in formats.items() if other.codec != fmt.codec)

        def failure(image, status=BAD):
            with opened(dll, image) as vol:
                # Prime the cache with a working file, fail on the tested
                # cluster, then ensure neither stale nor invalid data survives.
                assert vol.read(entries[other], 80, 90) == (OK, expected[other][80:170])
                assert vol.read(node, 7, 31) == (status, b"")
                assert vol.read(entries[other], 5, 12) == (OK, expected[other][5:17])
                assert vol.read(node, 7, 31) == (status, b"")

        wrong_crc = Image(raw)
        wrong_crc.flip(first + 4)
        failure(wrong_crc)

        wrong_size = Image(raw)
        wrong_size.mutate(first, struct.pack("<I", len(addresses) * BLOCK_SIZE - CLUSTER_HEADER + 1))
        failure(wrong_size)

        corrupt = Image(raw)
        prefix = b"\x11\x02" if fmt.codec == 3 else b"\x10"
        corrupt.mutate(first + CLUSTER_HEADER, prefix)
        if fmt.checksum:
            corrupt.mutate(first + 4, struct.pack("<I", crc32(prefix + compressed[len(prefix):])))
        failure(corrupt)

        backing = Image(raw)
        bad_block = addresses[-1]
        backing.failed.add(bad_block)
        failure(backing, IO)
        with opened(dll, backing) as vol:
            assert vol.read(node, 0, 57) == (IO, b"")
            backing.failed.remove(bad_block)
            assert vol.read(node, 0, 57) == (OK, expected[name][:57])

        for offset in (394, 395):
            bad_option = Image(raw)
            rewrite_inode(bad_option, node, lambda p: p.__setitem__(offset, 2))
            with opened(dll, bad_option) as vol:
                flagged = vol.inode(node.ino)
                assert flagged.unsupported and vol.read(flagged, 0, 8) == (UNSUPPORTED, b"")

    print("PASS LZO cluster checksum and length errors, bad stream with valid checksum, invalid options, I/O and retry.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("test_dll", type=Path)
    cli.add_argument("--decoder-only", action="store_true")
    args = cli.parse_args()
    dll = c.CDLL(str(args.test_dll.resolve()))
    decoder_tests(dll)
    if not args.decoder_only:
        bind(dll)
        invalid_clusters(dll, *fixture_tests(dll))
