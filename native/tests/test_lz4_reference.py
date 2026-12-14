# SPDX-License-Identifier: GPL-3.0-only
"""Compare the F2FS wrapper against a separate user-mode build of liblz4."""
import argparse
import ctypes as c
from pathlib import Path
import random


def bind(dll, name, *args):
    func = getattr(dll, name)
    func.argtypes = args
    func.restype = c.c_int
    return func


def run():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test_dll", type=Path)
    parser.add_argument("upstream_dll", type=Path)
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    lib = c.CDLL(str(args.upstream_dll.resolve()))
    assert bind(lib, "LZ4_versionNumber")() == 11101
    ptr, size = c.c_void_p, c.c_int
    bound = bind(lib, "LZ4_compressBound", size)
    standard = bind(lib, "LZ4_compress_default", ptr, ptr, size, size)
    fast = bind(lib, "LZ4_compress_fast", ptr, ptr, size, size, size)
    high = bind(lib, "LZ4_compress_HC", ptr, ptr, size, size, size)
    upstream = bind(lib, "LZ4_decompress_safe", ptr, ptr, size, size)

    def wrapper(path):
        return bind(c.CDLL(str(path.resolve())), "f2_lz4_decode", ptr, c.c_uint32, ptr, c.c_uint32)

    decode = wrapper(args.test_dll)
    old = wrapper(args.previous) if args.previous else None
    limit = 1024 ** 2
    decoded = c.create_string_buffer(limit)
    reference = c.create_string_buffer(limit)
    compressed = c.create_string_buffer(bound(limit))
    rng = random.Random(738111)

    def check(data, n, expected=None):
        ok = decode(data, len(data), decoded, n)
        assert ok in (0, 1)
        if old:
            assert old(data, len(data), reference, n) == ok, (len(data), n)
            if ok:
                assert decoded[:n] == reference[:n]
        if expected is not None:
            assert ok and decoded[:n] == expected
        if ok:
            assert upstream(data, reference, len(data), n) == n
            assert decoded[:n] == reference[:n]
        return ok

    valid = 0
    for log in range(2, 9):
        n = 4096 << log
        phrase = rng.randbytes(251)
        repeat = (phrase * (n // len(phrase) + 1))[:n]
        for raw in (bytes(n), repeat, rng.randbytes(n), repeat[:n // 2] + rng.randbytes(n // 2)):
            for fn, options in ((standard, ()), (fast, (8,)), (high, (3,)), (high, (9,)), (high, (12,))):
                length = fn(raw, compressed, n, bound(n), *options)
                assert length > 0
                data = compressed[:length]
                check(data, n, raw)
                assert not check(data[:-1], n)
                assert not check(data + b'\0', n)
                valid += 1
    print(f"PASS upstream 1.11.1 encoders: {valid} blocks, {valid * 2} length errors, 16 KiB to 1 MiB.")

    # These inputs exercise the driver's stricter policy on Linux F2FS blocks.
    for data, n in ((b"\x13A\x00\x00\x50hello", 13), (b"\x31ABC", 3)):
        assert upstream(data, reference, len(data), n) == n
        assert not check(data, n)
    print("PASS F2FS-specific zero-offset and final-nibble checks.")

    trials, accepted = 12000, 0
    for i in range(trials):
        n = rng.choice((13, 32, 4096, 16384))
        if i % 3 == 0:
            data = rng.randbytes(rng.randrange(100))
        else:
            phrase = rng.randbytes(rng.randrange(1, 97))
            raw = (phrase * (n // len(phrase) + 1))[:n]
            length = standard(raw, compressed, n, bound(n))
            assert length > 0
            at = rng.randrange(length)
            data = compressed[:at]
            if i % 3 == 1:
                data += bytes([compressed[at][0] ^ (1 << rng.randrange(8))]) + compressed[at+1:length]
        accepted += check(data, n)
    print(f"PASS {trials} random, truncated or mutated inputs, {accepted} decodable. Previous build compared: {bool(old)}.")


if __name__ == "__main__":
    run()
