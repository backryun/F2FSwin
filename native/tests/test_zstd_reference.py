# SPDX-License-Identifier: GPL-3.0-only
"""Optional release-to-release compatibility checks with Zstd v1.6.0 x64."""
import argparse
import ctypes as c
import hashlib
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_zstd160_fixture import zstd_codec


def reader(path):
    lib = c.CDLL(str(path.resolve()))
    lib.f2_zstd_workspace_size.argtypes = []
    lib.f2_zstd_workspace_size.restype = c.c_uint32
    size = lib.f2_zstd_workspace_size()
    assert 0 < size <= 128 * 1024
    workspace = (c.c_uint64 * ((size + 7) // 8 + 1))()
    decode = lib.f2_zstd_decode
    decode.argtypes = [c.c_void_p, c.c_uint32, c.c_void_p, c.c_uint32, c.c_void_p, c.c_uint32]
    decode.restype = c.c_int

    def check(frame, raw, success):
        work = c.addressof(workspace)
        c.memset(work + size, 0x67, 8)
        buf = c.create_string_buffer(len(raw) + 2)
        buf[0], buf[-1] = b'\xFA', b'\xFB'
        ok = decode(frame, len(frame), c.addressof(buf) + 1, len(raw), work, size)
        assert ok == int(success), (len(raw), len(frame), success)
        assert buf[0] == b'\xFA' and buf[-1] == b'\xFB'
        assert c.string_at(work + size, 8) == b'\x67' * 8
        if success:
            assert buf[1:-1] == raw

    return check, size


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("test_dll", type=Path)
    parser.add_argument("reference_dll", type=Path)
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    reference, encode = zstd_codec(args.reference_dll)
    readers = [reader(args.test_dll)]
    if args.previous:
        readers.append(reader(args.previous))

    cases = errors = 0
    for log in range(14, 21):
        length = 1 << log
        seed = hashlib.shake_256(f"zstd-{log}".encode()).digest(4079)
        data = (seed * (length // len(seed) + 1))[:length]
        for level in (1, 6, 15, 22):
            for known in (False, True):
                for checksum in (False, True):
                    frame = encode(data, level, known, checksum)
                    assert len(frame) < length and reference(frame, length) == data
                    descriptor = frame[4]
                    assert bool(descriptor & 0x04) == checksum
                    assert bool(descriptor & 0xe0) == known
                    invalid = [frame[:-1], frame + b'\0', frame + frame]
                    if checksum:
                        invalid.append(frame[:-1] + bytes([frame[-1] ^ 1]))
                    for check, _ in readers:
                        for bad in invalid:
                            check(bad, data, False)
                        check(frame, data, True)
                    cases += 1
                    errors += len(invalid)
    print(f"PASS Zstd 1.6.0 encoder: {cases} frames, 16 KiB to 1 MiB, levels 1/6/15/22, "
          "explicit and omitted content sizes, frame checksums on and off.")
    print(f"PASS {errors} rejected inputs per reader, exact bytes on retry, guard bytes intact.")
    print("Workspace bytes, new then optional previous:", [size for _, size in readers])


if __name__ == "__main__":
    main()
