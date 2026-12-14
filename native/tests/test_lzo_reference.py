# SPDX-License-Identifier: GPL-3.0-only
"""Generate LZO1X blocks with independent liblzo2, then replay them on Windows."""
import argparse
import ctypes as c
import gzip
import hashlib
import json
from pathlib import Path
import random

ENCODERS = ("lzo1x_1_compress", "lzo1x_1_15_compress", "lzo1x_999_compress")
SIZES = (1, 3, 238, 239, *(4096 << log for log in range(2, 9)))


def samples():
    rng = random.Random(0x738)
    for method in ENCODERS:
        for size in SIZES:
            repeat = (b"\x23\x00\x11\xfc\xff\x04" * (size // 6 + 1))[:size]
            yield method, "random", rng.randbytes(size)
            yield method, "repeat", repeat
            yield method, "zero", bytes(size)
            yield method, "sparse", repeat[:size // 9] + bytes(size - size // 9)


def generate(path):
    lib = c.CDLL("liblzo2.so.2")
    lib.lzo_version.restype = c.c_uint
    assert lib.lzo_version() == 0x20a0 and c.sizeof(c.c_size_t) == 8
    for name in (*ENCODERS, "lzo1x_decompress_safe"):
        fn = getattr(lib, name)
        fn.argtypes = c.c_void_p, c.c_size_t, c.c_void_p, c.POINTER(c.c_size_t), c.c_void_p
        fn.restype = c.c_int
    work = c.create_string_buffer(2 * 1024 * 1024)
    with gzip.open(path, "xt", encoding="ascii", compresslevel=1) as out:
        for method, label, source in samples():
            n = len(source)
            buf = c.create_string_buffer(n + n // 16 + 67)
            size = c.c_size_t(len(buf))
            assert getattr(lib, method)(source, n, buf, c.byref(size), work) == 0
            check = c.create_string_buffer(n)
            written = c.c_size_t(n)
            assert lib.lzo1x_decompress_safe(buf, size.value, check, c.byref(written), None) == 0
            assert written.value == n and check.raw == source
            row = (method, label, n, buf[:size.value].hex(), hashlib.sha256(source).hexdigest())
            print(json.dumps(row), file=out)
    print(f"PASS liblzo2 2.10 reference blocks written to {path}")


def replay(path, dll):
    decode = c.CDLL(str(dll.resolve())).f2_lzo_decode
    decode.argtypes = c.c_void_p, c.c_uint32, c.c_void_p, c.c_uint32
    decode.restype = c.c_int
    count = 0
    with gzip.open(path, "rt", encoding="ascii") as rows:
        for row, (method, label, source) in zip(rows, samples(), strict=True):
            enc, pattern, n, data, digest = json.loads(row)
            assert (enc, pattern, n) == (method, label, len(source))
            assert hashlib.sha256(source).hexdigest() == digest
            stream = bytes.fromhex(data)
            out = c.create_string_buffer(n + 1)
            for block in (stream, b"\x11\0" + stream):
                c.memset(out, 0xcc, n + 1)
                assert decode(block, len(block), out, n) == 1, (method, n, label)
                assert out.raw == source + b"\xcc"
            for bad, capacity in ((stream[:-1], n), (stream + b"\0", n),
                                  (stream, n - 1), (stream, n + 1)):
                assert decode(bad, len(bad), out, capacity) == 0, (method, n, label)
            count += 1
    print(f"PASS {count} LZO1X blocks, {count} explicit version 0 blocks and {count * 4} length errors.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("archive", type=Path)
    mode = cli.add_mutually_exclusive_group(required=True)
    mode.add_argument("--generate", action="store_true", help="Run on 64-bit Linux with liblzo2 2.10.")
    mode.add_argument("--replay", type=Path, metavar="TEST_DLL", help="Run with the Windows parser test DLL.")
    args = cli.parse_args()
    if args.generate:
        generate(args.archive)
    else:
        replay(args.archive, args.replay)
