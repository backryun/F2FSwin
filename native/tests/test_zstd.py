# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the kernel-linked decoder with Python's independent call path."""

import ctypes as c
import hashlib
from pathlib import Path
import sys
from compression import zstd


def run_tests(dll_path):
    dll = c.CDLL(str(Path(dll_path).resolve()))
    dll.f2_zstd_workspace_size.argtypes = []
    dll.f2_zstd_workspace_size.restype = c.c_uint32
    decode = dll.f2_zstd_decode
    decode.argtypes = [c.c_void_p, c.c_uint32, c.c_void_p, c.c_uint32, c.c_void_p, c.c_uint32]
    decode.restype = c.c_int
    workspace_size = dll.f2_zstd_workspace_size()
    assert 0 < workspace_size <= 128 * 1024
    storage = (c.c_uint8 * (workspace_size + 16))()
    workspace = (c.addressof(storage) + 7) & ~7
    start = workspace - c.addressof(storage)
    storage[start + workspace_size] = 0xF2

    def check(data, expected, out_size=None, success=True):
        out_size = len(expected) if out_size is None else out_size
        src = c.create_string_buffer(data, len(data))
        output = (c.c_uint8 * (out_size + 2))()
        output[0], output[-1] = 0xF2, 0xF5
        code = decode(src, len(data), c.addressof(output) + 1, out_size, workspace, workspace_size)
        assert bool(code) == success, (code, len(data), out_size, data[:16].hex())
        assert output[0] == 0xF2 and output[-1] == 0xF5
        assert storage[start + workspace_size] == 0xF2
        if success:
            assert c.string_at(c.addressof(output) + 1, out_size) == expected

    # Incremental compression without the content size produces the format
    # Linux F2FS uses. Exercise explicit content size and frame checksum too.
    param = zstd.CompressionParameter
    sample = None
    for log in range(14, 23):
        size = 1 << log
        for level in (1, 3, 7, 15):
            pattern = hashlib.shake_256(f"{size}:{level}".encode()).digest(2007)
            motif = pattern + bytes(range(256))
            expected = (motif * (1 + size // len(motif)))[:size]
            frame = zstd.compress(expected, level=level)
            assert zstd.decompress(frame) == expected
            check(frame, expected)
            compressor = zstd.ZstdCompressor(options={
                param.compression_level: level,
                param.window_log: size.bit_length() - 1,
                param.content_size_flag: 0,
                param.checksum_flag: 1,
            })
            frame = compressor.compress(expected[:size // 3]) + compressor.compress(
                expected[size // 3:]) + compressor.flush()
            assert frame[4] & 0x20 == 0 and zstd.decompress(frame) == expected
            check(frame, expected)
            if sample is None:
                sample = frame, expected

    frame, expected = sample
    for length in range(len(frame)):
        check(frame[:length], expected, success=False)
    checksum_flip = frame[:-1] + bytes([frame[-1] ^ 1])
    wrong_window = frame[:5] + b"\x30" + frame[6:]   # 64 KiB instead of <= 16 KiB.
    dict_id = frame[:4] + bytes([frame[4] | 1]) + frame[5:6] + b"\x01" + frame[6:]
    skippable = b"\x50\x2a\x4d\x18\x01\x00\x00\x00x"
    for invalid in (checksum_flip, wrong_window, dict_id, skippable, frame + frame,
                    skippable + frame, frame + skippable, frame + b"\x00"):
        check(invalid, expected, success=False)
    check(frame, expected, out_size=len(expected) - 1, success=False)
    check(frame, expected, out_size=len(expected) + 1, success=False)
    check(frame, expected, out_size=4 * 1024 * 1024 + 1, success=False)
    check(zstd.compress(expected), expected, out_size=len(expected) + 1, success=False)
    # Test re-use of a workspace after a decoding error.
    check(frame, expected)
    packed = c.create_string_buffer(frame)
    plain = c.create_string_buffer(len(expected))
    for address, length in ((None, workspace_size), (workspace + 1, workspace_size),
                            (workspace, workspace_size - 1)):
        assert decode(packed, len(frame), plain, len(expected), address, length) == 0
    assert decode(None, len(frame), plain, len(expected), workspace, workspace_size) == 0
    assert decode(packed, len(frame), None, len(expected), workspace, workspace_size) == 0
    check(frame, expected)
    print(f"PASS Zstd: 72 frames across 16 KiB–4 MiB, full truncation sweep, "
          f"CRC, window, dictionary, frame count, output and {workspace_size}-byte workspace.")


if __name__ == "__main__":
    run_tests(sys.argv[1])
