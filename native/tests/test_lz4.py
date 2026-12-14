# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the kernel decoder through the user-mode native test DLL."""
import ctypes
import sys
from pathlib import Path


def run_tests(dll_path):
    dll = ctypes.CDLL(str(Path(dll_path).resolve()))
    decode = dll.f2_lz4_decode
    decode.argtypes = ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32
    decode.restype = ctypes.c_int

    guard = bytes([0xD3]) * 16

    def check(label, payload, size, expected=None):
        source = ctypes.create_string_buffer(payload, len(payload))
        output = ctypes.create_string_buffer(guard + bytes(size) + guard)
        result = decode(source, len(payload), ctypes.addressof(output) + len(guard), size)
        assert result == (expected is not None), label
        assert source.raw == payload, f"{label}: decoder changed input"
        assert output.raw[:len(guard)] == guard, f"{label}: output underflow"
        assert output.raw[len(guard) + size:-1] == guard, f"{label}: output overflow"
        if expected is not None:
            assert output.raw[len(guard):len(guard) + size] == expected, label

    long_literal = b"A" * 270
    literal15 = b"abcdefghijklmno"
    boundary = b"\x13A\x01\x00\x50hello"
    two_matches = b"\x20AB\x02\x00\x03\x03\x00\x50end!!"
    cluster = b"\x1fQ\x01\x00" + b"\xff" * 64 + b"\x27\x50final"
    max_distance_literals = bytes(range(256)) * 255 + bytes(range(255))
    match_65535 = b"\xf3" + b"\xff" * 256 + b"\xf0" + max_distance_literals + b"\xff\xff\x50tail!"

    cases = (
        ("empty block", b"\x00", b""),
        ("only literals", b"\x30ABC", b"ABC"),
        ("zero literal length extension", b"\xf0\x00" + literal15, literal15),
        ("repeated literal length extension", b"\xf0\xff\x00" + long_literal, long_literal),
        ("minimum final match distance", boundary, b"A" * 8 + b"hello"),
        ("zero match length extension", b"\x1fA\x01\x00\x00\x50hello", b"A" * 20 + b"hello"),
        ("overlapping matches", two_matches, b"ABABABBABBABBend!!"),
        ("16 KiB overlapping match", cluster, b"Q" * 16379 + b"final"),
        ("maximum match offset", match_65535, max_distance_literals + bytes(range(7)) + b"tail!"),
    )
    for label, payload, expected in cases:
        size = len(expected)
        check(label, payload, size, expected)
        check(f"{label}: too short input", payload[:-1], size)
        check(f"{label}: extra input", payload + b"\0", size)
        check(f"{label}: output too long", payload, size + 1)
        if size:
            check(f"{label}: output too short", payload, size - 1)

    malformed = (
        ("no token", b"", 0),
        ("unfinished literal length", b"\xf0\xff", 8192),
        ("literal length beyond output", b"\xf0\xff\xff\x00", 512),
        ("literal length beyond input", b"\x50abcd", 5),
        ("truncated offset", b"\x10A\x01", 16),
        ("zero offset", b"\x13A\x00\x00\x50hello", 13),
        ("offset before beginning", b"\x13A\x02\x00\x50hello", 13),
        ("match length extension unfinished", b"\x1fA\x01\x00\xff", 8192),
        ("match length beyond output", b"\x1fA\x01\x00\xff\xff\x00\x50hello", 512),
        ("early final sequence", b"\x13A\x01\x00\x50hello", 14),
        ("match starts too close to output end", b"\x12A\x01\x00\x50hello", 12),
        ("match touches final literal area", b"\x14A\x01\x00\x40last", 13),
        ("missing final sequence", b"\x18A\x01\x00", 13),
        ("fake empty final sequence", b"\x18A\x01\x00\x00", 13),
        ("nonzero final match nibble", b"\x31ABC", 3),
    )
    for label, payload, size in malformed:
        check(label, payload, size)

    # Short tokens and much longer buffers exercise the decoder's fast loop.
    # Match distances cover both sides of the decoder's offset < 8 test.
    literals = bytes(range(32))
    group = b"\x4cABCD\x04\x00" + b"\x4cWXYZ\x08\x00" + b"\xf0\x11" + literals + b"\x20\x00"
    group_output = b"ABCD" * 5 + b"WXYZ" + b"ABCDWXYZ" * 2 + literals + literals[:4]
    offset_positions = (5, 12)
    for log in range(2, 11):
        size = 4096 << log
        label = f"{size // 1024} KiB"
        count, rest = divmod(size - 12, len(group_output))
        tail = bytes(range(rest + 12))
        final_token = bytes([min(len(tail), 15) << 4])
        final_extension = bytes([len(tail) - 15]) if len(tail) >= 15 else b""
        prefix = group * count
        suffix = final_extension + tail
        payload = prefix + final_token + suffix
        check(label, payload, size, group_output * count + tail)
        for index, position in enumerate(offset_positions, 1):
            offset = len(group) * (count // 2) + position
            invalid = payload[:offset] + b"\x00\x00" + payload[offset + 2:]
            check(f"{label}: zero offset in middle match {index}", invalid, size)
        invalid = prefix + bytes([final_token[0] | 1]) + suffix
        check(f"{label}: nonzero final match nibble", invalid, size)
        check(f"{label}: missing final literal", payload[:-1], size)
        check(f"{label}: extra input", payload + b"\0", size)

    block = ctypes.create_string_buffer(b"\0")
    assert decode(None, 1, block, 0) == 0
    assert decode(block, 1, None, 0) == 0
    print("PASS LZ4 blocks: exact sizes, length extensions, overlap and malformed bounds.")
    print("PASS LZ4 16 KiB to 4 MiB: exact output, malformed offsets and final sequence.")


if __name__ == "__main__":
    run_tests(sys.argv[1])
