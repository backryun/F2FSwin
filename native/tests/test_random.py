# SPDX-License-Identifier: GPL-3.0-only
"""Count lower reads for identical seeks on two physical layouts."""

import argparse
from collections import Counter
import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from random_layout import BLOCK, COUNT, FILE_HASH, FIRST, FIRST_SUMMARY, START, fragment
from test_core import BAD, BATCH_IO, IO, Image, OK, bind, fixture, opened, page, sit_location, u32


def offsets(pages):
    # Same 32-bit xorshift sequence as Test-GuestRandom.ps1. Use high
    # product bits so unaligned run starts include all four segments.
    state = 0xF2F52010
    for _ in range(256):
        state ^= (state << 13) & 0xffffffff
        state ^= state >> 17
        state ^= (state << 5) & 0xffffffff
        yield (state * (COUNT - pages + 1)) >> 32


class Trace(Image):
    def __init__(self, data):
        super().__init__(data, batch=True)
        self.calls = Counter()

    def read_block(self, context, index, dest):
        region = ("data" if FIRST <= index < FIRST + COUNT else
                  "SSA" if FIRST_SUMMARY <= index < FIRST_SUMMARY + 4 else
                  "node" if index in (6901, 8192, 8193, 8194, 11264) else "other")
        self.calls[region] += 1
        return super().read_block(context, index, dest)

    def read_blocks(self, context, index, count, dest):
        self.calls["data" if FIRST <= index and index + count <= FIRST + COUNT else "other"] += 1
        return super().read_blocks(context, index, count, dest)


def profile(dll, data, label, reference, compare):
    with opened(dll, Image(data, batch=True)) as volume:
        node = volume.inode(249)
        assert node.size == 13 * (1 << 20) and volume.digest(node) == FILE_HASH
    for pages in (1, 2, 4, 8, 16):
        image = Trace(data)
        with opened(dll, image) as volume:
            node = volume.inode(249)
            image.calls.clear()
            for i in offsets(pages):
                rc, buf = volume.read(node, (START + i) * BLOCK, pages * BLOCK)
                assert rc == OK and buf == reference[i * BLOCK:(i + pages) * BLOCK], (label, pages, i, rc)
            if not compare:
                payload = 256 if label == "contiguous" else 256 * min(pages, 4)
                assert image.calls == {"node": 4, "SSA": 4, "data": payload}, image.calls
            print(f"PASS {label} {pages * 4:2} KiB {image.calls.total()} reads {dict(image.calls)}")


def test_summary_replacement(dll, sample):
    # Segments 6 and 10 have the same low address bits. Both should fit.
    first, other, collision = FIRST_SUMMARY - 3, FIRST_SUMMARY, FIRST_SUMMARY + 1
    image = Image(sample, batch=True)
    with opened(dll, image) as volume:
        node = volume.inode(249)
        for _ in range(2):
            assert volume.read(node, 0, BLOCK) == (OK, page(sample, 7168))
            assert volume.read(node, (START + 512) * BLOCK, BLOCK) == (OK, page(sample, FIRST + 512))
            image.failed.update((first, collision))

    # Fill all four slots before the failed refill. It must evict only
    # the oldest page, while the summary for segment 9 stays usable.
    image = Image(sample, batch=True)
    with opened(dll, image) as volume:
        node = volume.inode(249)
        assert volume.read(node, 0, BLOCK) == (OK, page(sample, 7168))
        assert volume.read(node, START * BLOCK, BLOCK) == (OK, page(sample, FIRST))
        for i in (1024, 1536):
            assert volume.read(node, (START + i) * BLOCK, BLOCK) == (OK, page(sample, FIRST + i))
        image.failed.update((first, other, collision))
        assert volume.read(node, (START + 512) * BLOCK, BLOCK) == (IO, b"")
        assert volume.read(node, 0, BLOCK) == (IO, b"")
        assert volume.read(node, (START + 1) * BLOCK, BLOCK) == (OK, page(sample, FIRST + 1))
        image.failed.clear()
        assert volume.read(node, (START + 512) * BLOCK, BLOCK) == (OK, page(sample, FIRST + 512))
        assert volume.read(node, 0, BLOCK) == (OK, page(sample, 7168))

    image = Image(sample, batch=True)
    image.flip(other * BLOCK + 7 + 4)  # Second data block has the wrong NAT version.
    with opened(dll, image) as volume:
        node = volume.inode(249)
        assert volume.read(node, START * BLOCK, BLOCK) == (OK, page(sample, FIRST))
        assert volume.read(node, (START + 512) * BLOCK, BLOCK) == (OK, page(sample, FIRST + 512))
        image.failed.add(other)
        assert volume.read(node, (START + 1) * BLOCK, BLOCK) == (BAD, b"")
    print("PASS summary collisions, failed replacement, independent slot and cached owner checks.")


def redirect_block(image, target, version=0):
    # Move logical block 2561 of large.bin to the start of an unused segment.
    sample = image.data
    pointer = 8193 * BLOCK + 670 * 4
    assert u32(sample, pointer) == 10241
    segment, bit, _, table, _, record = sit_location(sample, target)
    assert bit == 0 and not (u32(sample, record) & 0x3ff)
    image.mutate(pointer, struct.pack("<I", target))
    image.mutate(record, struct.pack("<HB", 0x401, 0x80))
    summary = u32(sample, 1024 + 88) + segment
    image.mutate(summary * BLOCK, struct.pack("<IBH", 254, version, 670))
    image.mutate(target * BLOCK, page(sample, 10241))
    return table


def test_sit_replacement(dll, sample):
    # The final segment uses a different SIT page from the node and its
    # other data. A failed read must leave the original page usable.
    image = Image(sample, batch=True)
    other = redirect_block(image, 32256)
    first = sit_location(sample, 10240)[3]
    assert first != other
    with opened(dll, image) as volume:
        node = volume.inode(249)
        start = 2560 * BLOCK
        assert volume.read(node, start, BLOCK) == (OK, page(sample, 10240))
        image.failed.update((first, other))
        assert volume.read(node, start + BLOCK, BLOCK) == (IO, b"")
        assert volume.read(node, start, BLOCK) == (OK, page(sample, 10240))
        image.failed.remove(other)
        assert volume.read(node, start + BLOCK, BLOCK) == (OK, page(sample, 10241))
        image.failed.add(other)
        assert volume.read(node, start, BLOCK) == (OK, page(sample, 10240))
        assert volume.read(node, start + BLOCK, BLOCK) == (OK, page(sample, 10241))
    print("PASS separate SIT pages survive alternating reads and a failed refill.")


def test_summary_batch(dll, sample):
    # Logical block 2560 starts segment 12, the first page of an aligned SSA run.
    boundary = 2560 * BLOCK
    summary = FIRST_SUMMARY + 3
    first = 10240

    class Window(Image):
        def __init__(self, error=OK):
            super().__init__(sample, batch=True)
            self.error = error
            self.runs = []

        def read_blocks(self, context, index, count, dest):
            self.runs.append((index, count))
            if self.error:
                c.memset(dest, 0xa5, count * BLOCK)
                return self.error
            return super().read_blocks(context, index, count, dest)

    for error, fail_demand, expected in ((BATCH_IO, False, OK), (BATCH_IO, True, IO), (IO, False, IO)):
        image = Window(error)
        with opened(dll, image) as volume:
            node = volume.inode(249)
            assert volume.read(node, boundary - BLOCK, BLOCK) == (OK, page(sample, first - 1))
            if fail_demand:
                image.failed.add(summary)
            data = page(sample, first) if expected == OK else b""
            assert volume.read(node, boundary, BLOCK) == (expected, data)
            assert image.runs == [(summary, 4)]
            # The failed batch dirtied all slots, including the one just used.
            image.failed.add(summary - 1)
            assert volume.read(node, boundary - BLOCK, BLOCK) == (IO, b"")

    for sequential in (False, True):
        image = Window()
        with opened(dll, image) as volume:
            node = volume.inode(249)
            if sequential:
                dll.set_read_limit(volume.handle, 3)
                assert volume.read(node, boundary - BLOCK, BLOCK)[0] == OK
            assert volume.read(node, boundary, BLOCK) == (OK, page(sample, first))
            assert not image.runs

    # Point the following logical block into segment 13. Its summary must
    # be served from the preceding batch and checked only when referenced.
    for version in (0, 1):
        image = Window()
        redirect_block(image, first + 512, version)
        with opened(dll, image) as volume:
            node = volume.inode(249)
            assert volume.read(node, boundary - BLOCK, BLOCK)[0] == OK
            assert volume.read(node, boundary, BLOCK) == (OK, page(sample, first))
            assert image.runs == [(summary, 4)]
            image.failed.add(summary + 1)
            expected = (BAD, b"") if version else (OK, page(sample, first + 1))
            assert volume.read(node, boundary + BLOCK, BLOCK) == expected
    print("PASS bounded SSA reads, demand retry, failed batch eviction and prefetched ownership.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path)
    parser.add_argument("--compare", action="store_true", help="Measure an older build without cache assertions.")
    args = parser.parse_args()
    dll = c.CDLL(str(args.dll.resolve()))
    bind(dll)
    sample = fixture("sample")
    reference = sample[FIRST * BLOCK:(FIRST + COUNT) * BLOCK]
    assert hashlib.sha256(reference).hexdigest() == "4b3a603ddd9f16e9b801baacf5b63dc3424e31f1a297b515e017fa50055a7ef7"
    profile(dll, sample, "contiguous", reference, args.compare)
    profile(dll, fragment(sample), "fragmented", reference, args.compare)
    if not args.compare:
        test_summary_replacement(dll, sample)
        test_sit_replacement(dll, sample)
        test_summary_batch(dll, sample)


if __name__ == "__main__":
    main()
