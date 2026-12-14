# SPDX-License-Identifier: GPL-3.0-only
"""Generate a disposable F2FS fixture containing a frame written by Zstd 1.6.0."""
import argparse
import ctypes
import gzip
import hashlib
from pathlib import Path
import struct

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "tests" / "fixtures" / "cluster-7.3.8.img.gz"
SOURCE_SHA256 = "529fb6d624fb28e7b162aa42cb3a93a90d12593b9b35fecb96b5a17b9c3c0297"
DLL_SHA256 = "b6b5dde0f586616b7962ea53e47473e90f22ec800c991b23357593e9410059e0"
FILE_SHA256 = "c0206613fd7f83438263d3556109c9871afa5f7da582530fb2d042d5f79a79cf"
BLOCK_SIZE = 4096
CLUSTER_SIZE = 32 * BLOCK_SIZE
HEADER_SIZE = 24
FIRST_BLOCK = 6971
BLOCK_COUNT = 30


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def zstd_codec(path):
    require(sha256(path.read_bytes()) == DLL_SHA256, "Expected the official 1.6.0 x64 DLL")
    dll = ctypes.CDLL(str(path.resolve()))
    pointer, size, integer = ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int

    def bind(name, result, *args):
        fn = getattr(dll, f"ZSTD_{name}")
        fn.restype = result
        fn.argtypes = args
        return fn

    require(bind("versionNumber", ctypes.c_uint)() == 10600, "Unexpected Zstd version")
    create = bind("createCCtx", pointer)
    free = bind("freeCCtx", size, pointer)
    set_parameter = bind("CCtx_setParameter", size, pointer, integer, integer)
    compress = bind("compress2", size, pointer, pointer, size, pointer, size)
    decompress = bind("decompress", size, pointer, size, pointer, size)
    bound = bind("compressBound", size, size)
    is_error = bind("isError", ctypes.c_uint, size)

    def decode(frame, expected_size=CLUSTER_SIZE):
        out = ctypes.create_string_buffer(expected_size)
        require(decompress(out, len(out), frame, len(frame)) == expected_size, "Unexpected decode size")
        return out.raw

    def encode(data, level=6, content_size=False, checksum=True):
        require(16384 <= len(data) <= 1048576 and len(data).bit_count() == 1, "Unexpected cluster size")
        ctx = create()
        require(ctx, "Could not create upstream encoder context")
        try:
            # ZSTD_c_compressionLevel, windowLog, contentSizeFlag and checksumFlag.
            for parameter, value in ((100, level), (101, len(data).bit_length() - 1),
                                     (200, int(content_size)), (201, int(checksum))):
                require(not is_error(set_parameter(ctx, parameter, value)), "Encoder setting failed")
            out = ctypes.create_string_buffer(bound(len(data)))
            length = compress(ctx, out, len(out), data, len(data))
            require(not is_error(length), "Encoding failed")
            return out.raw[:length]
        finally:
            free(ctx)

    return decode, encode


def make_fixture(dll_path, out):
    image = bytearray(gzip.decompress(SOURCE.read_bytes()))
    require(sha256(image) == SOURCE_SHA256, "Unexpected F2FS source image")
    decode, encode = zstd_codec(dll_path)

    # The pinned image stores zstd-5.cmp in one compressed cluster, with its
    # compression marker and contiguous payload locations in the inode.
    inode = 4646 * BLOCK_SIZE
    name = b"zstd-5.cmp"
    extra = struct.unpack_from("<H", image, inode + 360)[0]
    blocks = struct.unpack_from("<32I", image, inode + 360 + extra)
    require(image[inode + 92:inode + 92 + len(name)] == name
            and struct.unpack_from("<QBBH", image, inode + 384) == (2, 2, 5, 6 << 8)
            and blocks == (0xfffffffe, *range(FIRST_BLOCK, FIRST_BLOCK + BLOCK_COUNT), 0xffffffff),
            "Unexpected inode or compressed block layout")
    first = FIRST_BLOCK * BLOCK_SIZE
    capacity = BLOCK_COUNT * BLOCK_SIZE
    old_length = struct.unpack_from("<I", image, first)[0]
    require(old_length == 119864 and not any(image[first + 4:first + HEADER_SIZE]),
            "Unexpected F2FS compressed header")
    old_frame = bytes(image[first + HEADER_SIZE:first + HEADER_SIZE + old_length])
    data = decode(old_frame)
    require(sha256(data) == FILE_SHA256, "Unexpected original file hash")

    frame = encode(data)
    length = len(frame)
    require((BLOCK_COUNT - 1) * BLOCK_SIZE < HEADER_SIZE + length <= capacity,
            "Frame must occupy the same number of physical blocks")
    require(frame != old_frame and frame[:4] == b"\x28\xb5\x2f\xfd"
            and frame[4] & 0x24 == 0x04 and decode(frame) == data,
            "Replacement must omit content size, carry a frame checksum and preserve file data")

    header = struct.pack("<I20x", length)
    image[first:first + capacity] = (header + frame).ljust(capacity, b"\0")
    require(sha256(image) == "cd6675e18b6930724efd2a2b8d99fdce43067973031d0e0cce6abcd6608defa8",
            "Rebuilt image differs from the tested Zstd 1.6.0 image")
    with gzip.open(ROOT / "tests" / "fixtures" / "zstd-1.6.0-blocks.gz", "rb") as patch:
        require(patch.read(2 * BLOCK_SIZE + 1) == image[first:first + BLOCK_SIZE] +
                image[first + capacity - BLOCK_SIZE:first + capacity], "Fixture block mismatch")
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("xb") as file:
        file.write(gzip.compress(image, compresslevel=9, mtime=0))
    print(f"Blocks {FIRST_BLOCK}..{FIRST_BLOCK + BLOCK_COUNT - 1}, frame {old_length} -> {length} bytes")
    print(f"Original and replacement file SHA-256 {sha256(data)}")
    print(f"Replacement span SHA-256 {sha256(image[first:first + capacity])}")
    print(f"Output image SHA-256 {sha256(image)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    make_fixture(args.dll, args.output)


if __name__ == "__main__":
    main()
