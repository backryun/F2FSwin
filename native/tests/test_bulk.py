# SPDX-License-Identifier: GPL-3.0-only
"""Read the optional bulk VHD through the native parser without mounting it."""

import argparse
import ctypes
import hashlib
import json
import mmap
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import FILE, Image, OK, bind, opened

MIB = 1 << 20
BOUNDARY = 1 << 32
SIZES = {"bulk.bin": BOUNDARY + 12345, "sidecar.bin": 16 * MIB}


class CountingImage(Image):
    def reset_counts(self):
        self.single_reads = 0
        self.batch_reads = 0
        self.batched_blocks = 0
        self.largest_batch = 0

    def read_block(self, context, index, dest):
        self.single_reads += 1
        return super().read_block(context, index, dest)

    def read_blocks(self, context, index, count, dest):
        self.batch_reads += 1
        self.batched_blocks += count
        self.largest_batch = max(self.largest_batch, count)
        return super().read_blocks(context, index, count, dest)


def check_file(volume, name, node, reference):
    assert node.kind == FILE and node.size == SIZES[name] == reference["size"], name
    chunks = reference["chunks"]
    assert len(chunks) == (node.size + MIB - 1) // MIB
    digest = hashlib.sha256()
    buf = (ctypes.c_uint8 * MIB)()
    done = ctypes.c_uint32()
    tail = bytearray()
    source = volume.image
    source.reset_counts()
    for index, expected in enumerate(chunks):
        offset = index * MIB
        status = volume.dll.f2_read(volume.handle, ctypes.byref(node), offset, buf, MIB, ctypes.byref(done))
        assert status == OK and done.value == min(MIB, node.size - offset), (name, offset, status, done.value)
        data = memoryview(buf).cast("B")[:done.value]
        assert hashlib.sha256(data).hexdigest() == expected, (name, offset)
        digest.update(data)
        if offset >= BOUNDARY - MIB:
            tail.extend(data)
    assert digest.hexdigest() == reference["sha256"], name
    calls = source.single_reads + source.batch_reads
    blocks = source.single_reads + source.batched_blocks
    print(f"{name}: {calls:,} backing reads for {len(chunks):,} sequential requests "
          f"({source.single_reads:,} single, {source.batch_reads:,} batched, "
          f"{blocks:,} blocks, largest batch {source.largest_batch} blocks)")
    if source.batch_callback is not None:
        assert source.batch_reads and source.batched_blocks > source.batch_reads, name
    assert volume.read(node, node.size, 1) == (OK, b"")
    if name == "bulk.bin":
        # The low DWORD of 4 GiB - 2 also appears in FILE_USE_FILE_POINTER_POSITION.
        for offset in (BOUNDARY - MIB, BOUNDARY - 2, BOUNDARY, BOUNDARY + 7, node.size - 1):
            expected = tail[offset - (BOUNDARY - MIB):]
            assert volume.read(node, offset, len(expected) + 1) == (OK, expected), offset
    print(f"PASS {name} {node.size} bytes, {len(chunks)} chunks, SHA-256 {digest.hexdigest()}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path)
    parser.add_argument("directory", type=Path, help="Output directory from New-BulkDisk.py")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--single-block", action="store_true", help="Disable the optional batch callback.")
    mode.add_argument("--batch-kib", type=int, choices=(128, 256, 512, 1024),
                      help="Set and check the maximum contiguous payload read in KiB.")
    args = parser.parse_args()
    dll = ctypes.CDLL(str(args.dll.resolve()))
    bind(dll)
    manifest = json.loads((args.directory / "bulk.json").read_text(encoding="utf-8"))
    assert manifest["partition_offset"] == manifest["chunk_bytes"] == MIB
    assert manifest["partition_length"] == 5120 * MIB
    with (args.directory / "bulk.vhd").open("rb") as disk, mmap.mmap(
        disk.fileno(), manifest["partition_length"], access=mmap.ACCESS_READ, offset=MIB
    ) as partition:
        source = CountingImage(partition, batch=not args.single_block)
        source.reset_counts()
        with opened(dll, source) as volume:
            if args.batch_kib:
                dll.set_read_limit(volume.handle, args.batch_kib // 4)
            info, label = volume.volume_info()
            assert label == "F2FS-BULK", label
            files = dict(volume.directory(volume.inode(info[5])))
            assert files.keys() == SIZES.keys() == manifest["files"].keys(), files.keys()
            for name, node in files.items():
                check_file(volume, name, node, manifest["files"][name])
                if args.batch_kib:
                    assert source.largest_batch * 4 == args.batch_kib, (name, source.largest_batch)
    print("PASS reads across 4 GiB and short reads at EOF")


if __name__ == "__main__":
    main()
