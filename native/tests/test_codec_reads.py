# SPDX-License-Identifier: GPL-3.0-only
"""Trace packed and plain runs on Linux-written 1 MiB clusters."""
import argparse
import ctypes as c
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import fixture_files as cluster_files
from make_lzo_fixture import fixture_files as lzo_files
from test_core import (BAD, BLOCK_SIZE, CANCELLED, IO, OK, Image, bind, fixture,
                       opened, page, rewrite_inode, u32, walk)

MIB = 1 << 20


class Trace(Image):
    def __init__(self, data):
        super().__init__(data, batch=True)
        self.reads = []
        self.cancel = None

    def read_block(self, context, index, dest):
        self.reads.append((index, 1))
        return super().read_block(context, index, dest)

    def read_blocks(self, context, index, count, dest):
        self.reads.append((index, count))
        status = super().read_blocks(context, index, count, dest)
        if self.cancel is not None:
            self.cancel.value = 1
        return status


def layout(data, node):
    assert node.cluster_pages == 256
    clusters = []
    for n in range(node.size // MIB):
        slots = struct.unpack_from("<256I", data, node.block * BLOCK_SIZE + node.data_start + n * 1024)
        assert (slots[0] == 0xfffffffe) == (n != 1)
        clusters.append(tuple(p for p in slots if 0 < p < 0xfffffffe))
    return clusters


def reads(image, clusters):
    # Each successful decode must fetch its entire packed input exactly
    # once. Count the first physical block even if it is part of a run.
    blocks = {block for cluster in clusters for block in cluster}
    runs = [(p, n) for p, n in image.reads if p in blocks]
    assert all(n <= 32 and all(b in blocks for b in range(p, p + n)) for p, n in runs)
    packed = [cluster for i, cluster in enumerate(clusters) if i != 1]
    decodes = sum(p <= cluster[0] < p + n for p, n in runs for cluster in packed)
    return len(runs), decodes


def profile(dll, raw, name, expected, compare):
    image = Trace(raw)
    with opened(dll, image) as volume:
        node = dict(walk(volume, volume.inode(3)))[name]
        clusters = layout(raw, node)
        assert node.size == len(expected)
        image.reads.clear()
        for start in range(0, node.size, 65536):
            assert volume.read(node, start, 65536) == (OK, expected[start:start + 65536])
        seq = reads(image, clusters)
        # The separate 803-byte ordinary tail is outside the measured clusters.
        actual = [p + i for p, n in image.reads for i in range(n)]
        payload = [p for cluster in clusters for p in cluster]
        live = set(payload)
        assert [p for p in actual if p in live] == payload
        image.reads.clear()
        state = 0xF2F52010
        for i in range(32):
            state ^= (state << 13) & 0xffffffff
            state ^= state >> 17
            state ^= (state << 5) & 0xffffffff
            offset = (state & 255) * BLOCK_SIZE
            if i % 2 and len(clusters) > 1:
                offset += 2 * MIB
            assert volume.read(node, offset, BLOCK_SIZE) == (OK, expected[offset:offset + BLOCK_SIZE])
        random = reads(image, clusters)
        if not compare:
            assert seq == {"lz4-8.cmp": (28, 2), "zstd-8.cmp": (27, 2),
                           "lzo-8.cmp": (2, 1), "lzorle-8.cmp": (18, 2)}[name], seq
            assert random == ((0, 0) if len(clusters) == 1 else ((len(clusters[0]) + 31) // 32, 1)), random
        print(f"PASS {name} (payload calls, packed inputs) sequential {seq}, random {random}, "
              f"workspace {dll.workspace_bytes(volume.handle)}")


def faults(dll, raw, data):
    image = Trace(raw)
    with opened(dll, image) as volume:
        node = dict(walk(volume, volume.inode(3)))["lz4-8.cmp"]
        first, _, last = layout(raw, node)
        dll.set_read_limit(volume.handle, 7)
        image.reads.clear()
        image.failed.add(first[10])
        assert volume.read(node, 0, 64) == (IO, b"")
        assert (first[7], 7) in image.reads and (first[14], 7) not in image.reads
        image.failed.clear()
        image.cancel = c.c_uint8(0)
        done = c.c_uint32(1)
        buf = (c.c_uint8 * 64)()
        rc = dll.f2_read_cancellable(volume.handle, c.byref(node), 0, buf, 64, c.byref(done), c.byref(image.cancel))
        assert (rc, done.value, image.cancel.value) == (CANCELLED, 0, 1)
        image.cancel = None
        image.reads.clear()
        assert volume.read(node, 0, 64) == (OK, data[:64])
        assert max(n for _, n in image.reads) == 7
        assert volume.read(node, MIB - 5, MIB + 15) == (OK, data[MIB - 5:2 * MIB + 10])
        # Failed refills must leave neither of the previous results live.
        image.failed.add(first[-1])
        assert volume.read(node, 0, 1) == (IO, b"")
        image.failed.add(last[0])
        assert volume.read(node, 2 * MIB, 1) == (IO, b"")
        image.failed.clear()
        assert volume.read(node, 2 * MIB, 19) == (OK, data[2 * MIB:2 * MIB + 19])
        assert volume.read(node, 0, 1) == (OK, data[:1])
        image.failed.update((first[0], last[0]))
        assert volume.read(node, 2 * MIB, 19) == (OK, data[2 * MIB:2 * MIB + 19])
        assert volume.read(node, 0, 1) == (OK, data[:1])
        assert dll.mount_image(volume.handle, image.callback, len(raw)) == OK
        dll.set_read_blocks(volume.handle, image.batch_callback)
        assert volume.read(node, 2 * MIB, 1) == (IO, b"")

    # A cold read of the smaller input can afford an optional copy but
    # growing the main workspace must be able to reclaim those bytes.
    for budget in (MIB + len(first) * BLOCK_SIZE, 2 * MIB + len(last) * BLOCK_SIZE):
        with opened(dll, Trace(raw)) as volume:
            dll.workspace_limit(volume.handle, budget)
            assert volume.read(node, 2 * MIB, 1) == (OK, data[2 * MIB:2 * MIB + 1])
            assert volume.read(node, 0, 1) == (OK, data[:1])
            assert dll.workspace_bytes(volume.handle) == MIB + len(first) * BLOCK_SIZE

    # Move two packed pages along with their ownership records. A single
    # read spanning the gap, even if in bounds, would reorder the stream.
    image = Trace(raw)
    a, b = first[3:5]
    assert b == a + 1
    rewrite_inode(image, node, lambda block: struct.pack_into("<II", block, node.data_start + 16, b, a))

    def summary(addr):
        segment, index = divmod(addr - u32(raw, 1024 + 92), 512)
        return (u32(raw, 1024 + 88) + segment) * BLOCK_SIZE + index * 7

    for src, dst in ((a, b), (b, a)):
        image.mutate(dst * BLOCK_SIZE, page(raw, src))
        image.mutate(summary(dst), raw[summary(src):summary(src) + 7])
    with opened(dll, image) as volume:
        assert volume.read(node, 0, MIB) == (OK, data[:MIB])
        assert [(p, n) for p, n in image.reads if p in first][:4] == [
            (first[0], 3), (b, 1), (a, 1), (first[5], 32)]

    # A wrong summary on the last block must reject the entire input
    # before the first payload request is submitted.
    image = Trace(raw)
    image.flip(summary(first[-1]) + 4)
    with opened(dll, image) as volume:
        assert volume.read(node, 0, 1) == (BAD, b"")
        assert not any(p in first for p, _ in image.reads)
    print("PASS packed I/O limits, cancellation, retry, fragmentation, mixed boundaries, remount, budget and ownership.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path)
    parser.add_argument("--compare", action="store_true", help="Report counts for a previous build.")
    args = parser.parse_args()
    dll = c.CDLL(str(args.dll.resolve()))
    bind(dll)
    for stem, names, generator in (("cluster", ("lz4-8.cmp", "zstd-8.cmp"), cluster_files),
                                   ("lzo", ("lzo-8.cmp", "lzorle-8.cmp"), lzo_files)):
        raw = fixture(stem + "-7.3.8")
        contents = generator()
        for name in names:
            profile(dll, raw, name, contents[name], args.compare)
        if stem == "cluster" and not args.compare:
            faults(dll, raw, contents["lz4-8.cmp"])


if __name__ == "__main__":
    main()
