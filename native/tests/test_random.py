# SPDX-License-Identifier: GPL-3.0-only
"""Count lower reads for identical seeks on two physical layouts."""

import argparse
from collections import Counter
import ctypes as c
import hashlib
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from random_layout import BLOCK, COUNT, FILE_HASH, FIRST, FIRST_SUMMARY, START, fragment
from test_core import BAD, IO, Image, OK, bind, fixture, opened, page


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
                payload = 256 if label == "contiguous" else 256 * pages
                assert image.calls == {"node": 4, "SSA": 4, "data": payload}, image.calls
            print(f"PASS {label} {pages * 4:2} KiB {image.calls.total()} reads {dict(image.calls)}")


def test_summary_replacement(dll, sample):
    # Segments 6 and 10 share a slot. A failed refill must evict its
    # previous occupant, while the summary for segment 9 stays usable.
    image = Image(sample, batch=True)
    first, other, collision = FIRST_SUMMARY - 3, FIRST_SUMMARY, FIRST_SUMMARY + 1
    with opened(dll, image) as volume:
        node = volume.inode(249)
        assert volume.read(node, 0, BLOCK) == (OK, page(sample, 7168))
        assert volume.read(node, START * BLOCK, BLOCK) == (OK, page(sample, FIRST))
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


if __name__ == "__main__":
    main()
