# SPDX-License-Identifier: GPL-3.0-only
"""Read the optional bulk VHD through the native parser without mounting it."""

import argparse
from collections import Counter
import ctypes
import hashlib
import json
import mmap
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import BLOCK_SIZE, FILE, IO, Image, Node, OK, bind, opened, u32

MIB = 1 << 20
BOUNDARY = 1 << 32
SIZES = {"bulk.bin": BOUNDARY + 12345, "sidecar.bin": 16 * MIB}


class CountingImage(Image):
    regions = None

    def __init__(self, partition, *, batch):
        super().__init__(partition, batch=batch)
        self.boundaries = tuple(u32(partition, 1024 + i) for i in (80, 84, 88, 92))
        sit, nat, ssa, main = self.boundaries
        assert u32(partition, 1024 + 16) == 12 and sit < nat < ssa < main
        self.reset_counts()

    def reset_counts(self):
        self.single_reads = 0
        self.payload_singles = 0
        self.batch_reads = 0
        self.batched_blocks = 0
        self.summary_batches = 0
        self.summary_blocks = 0
        self.largest_batch = 0

    def read_block(self, context, index, dest):
        self.single_reads += 1
        if self.regions is not None:
            sit, nat, ssa, main = self.boundaries
            if self.fragmented:
                # The pinned test window spans 64 closed segments with
                # one intervening node segment, as in New-BulkDisk.py.
                segment = (index - main) // 512
                if 1994 <= segment <= 2058 and segment != 2048:
                    self.payload_singles += 1
                    return super().read_block(context, index, dest)
            region = ("checkpoint" if index < sit else "SIT" if index < nat else
                      "NAT" if index < ssa else "SSA" if index < main else "nodes")
            self.regions[region] += 1
        return super().read_block(context, index, dest)

    def read_blocks(self, context, index, count, dest):
        _, _, ssa, main = self.boundaries
        if index < main:
            if index < ssa or index % 4 or count != 4 or index + count > main:
                self.invalid_batch = (index, count)
                return IO
            self.summary_batches += 1
            self.summary_blocks += count
            if self.regions is not None:
                self.regions["SSA"] += 1
        else:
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
    calls = source.single_reads + source.batch_reads + source.summary_batches
    blocks = source.single_reads + source.batched_blocks + source.summary_blocks
    print(f"{name}: {calls:,} backing reads for {len(chunks):,} sequential requests "
          f"({source.single_reads:,} single, {source.batch_reads:,} payload batches, "
          f"{source.summary_batches:,} SSA batches, "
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


def check_scattered_layout(dll, partition, manifest):
    # Derive the expected windows from New-BulkDisk.py's segment permutation
    # independently of the on-disk extent cache or the parser's address walk.
    if manifest["partition_sha256"] != "6f6c78308bff4754f868ef3586b121c315c56ca04ba3cd89fc27a27bac98ee0e":
        raise ValueError("Use the --scattered layout for this check.")
    from test_extents import extents
    dll.f2_extents.argtypes = [ctypes.c_void_p, ctypes.POINTER(Node), ctypes.POINTER(ctypes.c_uint64),
                               ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32),
                               ctypes.POINTER(ctypes.c_uint8)]
    dll.f2_extents.restype = ctypes.c_int
    with opened(dll, Image(partition, batch=True)) as volume:
        node = dict(volume.directory(volume.inode(3)))["bulk.bin"]
        base, rows = extents(volume, node, capacity=32758)
        assert base == 0 and len(rows) == 32758 and rows[-1][0] == 1048580
        segments = [s for s in range(1994, 2059) if s != 2048]
        row = 0
        for j in range(32768):
            vcn = (BOUNDARY - 128 * MIB) // BLOCK_SIZE + j
            while rows[row][0] <= vcn:
                row += 1
            start = rows[row - 1][0] if row else 0
            segment = segments[4 * (j // 2048) + j % 4]
            slot = (j % 2048) // 4
            expected = 11264 + segment * 512 + (slot % 64) * 8 + slot // 64
            assert rows[row][1] + vcn - start == expected, (vcn, rows[row], expected)
        # Test-GuestCancel.ps1 -Extents compares the entire Windows response.
        digest = hashlib.sha256(struct.pack("<IIQ", len(rows), 0, base))
        for end, lcn in rows:
            digest.update(struct.pack("<Qq", end, lcn))
        assert digest.hexdigest() == "aeb85a1bd33469406120ea913ab47e1b21eadc820a5ad6f891b27fc365ab6330"
    print("PASS 32768 scattered data addresses, 32758 complete runs and Windows response digest.")


def profile_window(dll, partition, manifest):
    # Use the last 128 whole MiB below 4 GiB. Older readers fetch each
    # interleaved page separately. Keep those reads out of node counts.
    start = 4096 - 128
    hashes = manifest["files"]["bulk.bin"]["chunks"]
    for kib in (64, 128, 256, 512, 1024):
        source = CountingImage(partition, batch=True)
        with opened(dll, source) as volume:
            dll.set_read_limit(volume.handle, kib // 4)
            files = dict(volume.directory(volume.inode(3)))
            node = files["bulk.bin"]
            assert node.size == SIZES["bulk.bin"]
            source.reset_counts()
            scattered = manifest["partition_sha256"] == (
                "6f6c78308bff4754f868ef3586b121c315c56ca04ba3cd89fc27a27bac98ee0e")
            source.fragmented = scattered or manifest["partition_sha256"] == (
                "7b09445b4aafd65af65025974bfbd38f733b33089529c4f2f0fda4233c05f0d5")
            source.regions = Counter()
            buf = (ctypes.c_uint8 * MIB)()
            done = ctypes.c_uint32()
            step = kib * 1024
            for chunk in range(start, 4096):
                for pos in range(0, MIB, step):
                    out = ctypes.cast(ctypes.byref(buf, pos), ctypes.POINTER(ctypes.c_uint8))
                    rc = dll.f2_read(volume.handle, ctypes.byref(node), chunk * MIB + pos,
                                     out, step, ctypes.byref(done))
                    assert rc == OK and done.value == step, (chunk, pos, rc, done.value)
                assert hashlib.sha256(buf).hexdigest() == hashes[chunk], chunk
            assert (source.batched_blocks + source.payload_singles) * BLOCK_SIZE == 128 * MIB
            payload = source.payload_singles + source.batch_reads
            if scattered:
                assert source.payload_singles == 128 * MIB // BLOCK_SIZE and not source.batch_reads
            metadata = source.single_reads - source.payload_singles + source.summary_batches
            assert sum(source.regions.values()) == metadata
            print(f"PASS {kib} KiB, 128 MiB SHA-256, payload {payload}, "
                  f"metadata {metadata} {dict(source.regions)}, SSA batches {source.summary_batches}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path)
    parser.add_argument("directory", type=Path, help="Output directory from New-BulkDisk.py")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--profile", action="store_true", help="Compare 64 KiB to 1 MiB sequential requests.")
    mode.add_argument("--extents", action="store_true", help="Check the --scattered physical map.")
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
        if args.extents:
            check_scattered_layout(dll, partition, manifest)
            return
        if args.profile:
            profile_window(dll, partition, manifest)
            return
        source = CountingImage(partition, batch=not args.single_block)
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
