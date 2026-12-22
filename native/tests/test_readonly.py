# SPDX-License-Identifier: GPL-3.0-only
"""Exercise Linux 7.3.8's SSA-less read-only disk layout in the driver parser."""

import ctypes as c
import hashlib
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (
    BAD, BLOCK_SIZE, BLOCKS_PER_SEGMENT, DIR, FILE, FIXTURES, IO, NO_MEMORY, OK,
    SIT_RECORD_SIZE, SUMMARY_JOURNAL, SUMMARY_JOURNAL_SIZE, UNSUPPORTED, Image, bind, checkpoint,
    fixture, opened, rewrite_checkpoint, rewrite_super, sit_location,
    sit_without_block, u32, walk,
)


STEM = "readonly-7.3.8"
GZIP_HASH = "14dae4e7d73ac29f4f8a4094555883bd42f38dcf4548c2d90602ecd0a5a536be"
RAW_HASH = "ebec20c45c911fd132423e1dab6414d7c26c1c4d23cbbc6a607d7ba388aeb5f2"
FILE_HASHES = {
    "bulk.bin": "5cf1dc0cfaf3f4164c1083617db376b4407184d132bd761036fbdb49f4277f29",
    "empty.bin": "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
    "short.txt": "8faecbd571df7ffd633acb16745fb790ac707500bf87adeefa350c79af71112f",
    "sub/nested.txt": "952db536778b29d28f6a4030e932ace8c65dc04bbc67e88a7b522e46a2fe971d",
}
FEATURES = 2180
READONLY = 0x4000
SUPER = 1024
MAIN = 3074
MAIN_SEGMENTS = 57
BULK_START = 3076
BULK_PAGES = 1025
BULK_BYTES = 1024 * BLOCK_SIZE + 137
NAT_RECORD_BYTES = 9
NAT_BULK = 4
NAT_SHORT = 6
NAT_DIRECT = 8
INODE_NIDS = 4052
NODE_FOOTER = 4072
CP_VALID_BLOCKS = 16
CP_CUR_NODE_SEG = 36
CP_CUR_NODE_OFF = 68
CP_CUR_DATA_SEG = 84
CP_CUR_DATA_OFF = 116
CP_SUMMARY = 140
CP_VALID_NODES = 144
CP_VALID_INODES = 148


class TracedImage(Image):
    def __init__(self, data, *, batch=False):
        self.batches = []
        super().__init__(data, batch=batch)

    def read_blocks(self, context, index, count, dest):
        self.batches.append((index, count))
        return super().read_blocks(context, index, count, dest)


def pattern():
    return b"".join(
        bytes([65 + index % 26]) * min(BLOCK_SIZE, BULK_BYTES - index * BLOCK_SIZE)
        for index in range(BULK_PAGES)
    )


def nat_record_offset(data, nid):
    nat = u32(data, SUPER + 84)
    assert nid < BLOCK_SIZE // NAT_RECORD_BYTES
    return nat * BLOCK_SIZE + nid * NAT_RECORD_BYTES


def nat_block(data, nid):
    return u32(data, nat_record_offset(data, nid) + 5)


def edit_checkpoint(image, fields):
    start, head = checkpoint(image.data)
    for offset, fmt, value in fields:
        struct.pack_into(fmt, head, offset, value)
    rewrite_checkpoint(image, start, head)


def reject(dll, image, reason, status=BAD):
    with opened(dll, image, OK, BAD, UNSUPPORTED, IO) as volume:
        assert volume.mount_status == status, (reason, volume.mount_status, status)


def file_tree(volume):
    info, label = volume.volume_info()
    assert label == "F2FS-READONLY" and info[0] == 128 * 1024**2 and info[1] == READONLY
    nodes = dict(walk(volume, volume.inode(info[5])))
    assert nodes["sub"].kind == DIR and not nodes["sub"].unsupported
    assert {name for name, node in nodes.items() if node.kind == FILE} == FILE_HASHES.keys()
    assert len(nodes) == 1 + len(FILE_HASHES)
    return nodes


def test_linux_reads(dll, data):
    expected = pattern()
    for batch in (False, True):
        image = TracedImage(data, batch=batch)
        with opened(dll, image) as volume:
            nodes = file_tree(volume)
            assert {name: volume.digest(nodes[name]) for name in FILE_HASHES} == FILE_HASHES
            bulk = nodes["bulk.bin"]
            assert bulk.ino == NAT_BULK and bulk.size == BULK_BYTES and not bulk.inline_data
            assert nat_block(data, bulk.ino) == bulk.block
            assert u32(data, bulk.block * BLOCK_SIZE + INODE_NIDS) == NAT_DIRECT
            assert u32(data, bulk.block * BLOCK_SIZE + bulk.data_start) == BULK_START
            assert nodes["short.txt"].inline_data and nodes["sub/nested.txt"].inline_data

            start_offset = (BULK_START - MAIN) % BLOCKS_PER_SEGMENT
            boundaries = (
                BLOCK_SIZE,
                (BLOCKS_PER_SEGMENT - start_offset) * BLOCK_SIZE,
                (2 * BLOCKS_PER_SEGMENT - start_offset) * BLOCK_SIZE,
                bulk.addresses * BLOCK_SIZE,
                bulk.size,
            )
            for boundary in boundaries:
                at = boundary - 37
                assert volume.read(bulk, at, 209) == (OK, expected[at:at + 209])
            assert volume.read(bulk, bulk.size + 4096, 512) == (OK, b"")
            for boundary in boundaries[1:4]:
                # Leave more than one aligned page on each side of each transition.
                at = boundary - 2 * BLOCK_SIZE
                length = 4 * BLOCK_SIZE
                image.batches.clear()
                assert volume.read(bulk, at, length) == (OK, expected[at:at + length])
                assert bool(image.batches) == batch
    print("PASS Linux RO fixture hashes and single/batch reads across closed, current and direct node boundaries.")


def test_superblock_and_checkpoint(dll, data):
    assert u32(data, SUPER + FEATURES) == READONLY
    assert u32(data, SUPER + 64) == 0 and u32(data, SUPER + 88) == u32(data, SUPER + 92) == MAIN
    changed = Image(data)
    rewrite_super(changed, FEATURES, 0)
    reject(dll, changed, "ordinary image without SSA")
    for flag in (0x2, 0x80000000):  # Zoned and unknown feature bits.
        changed = Image(data)
        rewrite_super(changed, FEATURES, READONLY | flag)
        reject(dll, changed, "unsupported special geometry", UNSUPPORTED)

    changed = Image(data)
    rewrite_super(changed, 64, 1)
    rewrite_super(changed, 68, MAIN_SEGMENTS - 1)
    rewrite_super(changed, 44, MAIN_SEGMENTS - 1)
    rewrite_super(changed, 92, MAIN + BLOCKS_PER_SEGMENT)
    reject(dll, changed, "RO bit must not bypass ordinary SSA checks", UNSUPPORTED)

    start, active = checkpoint(data)
    inactive = (start + BLOCKS_PER_SEGMENT) * BLOCK_SIZE
    assert bytes(active[:8]) == data[inactive:inactive + 8]
    assert u32(active, CP_SUMMARY) == 1 and not u32(active, 132) & 4
    assert struct.unpack_from("<3I", active, CP_CUR_NODE_SEG) == (56, 0, 0)
    assert struct.unpack_from("<3I", active, CP_CUR_DATA_SEG) == (2, 0, 0)
    repeats = Image(data)
    edit_checkpoint(repeats, (
        (CP_CUR_NODE_SEG + 4, "<I", 56), (CP_CUR_NODE_SEG + 8, "<I", 56),
        (CP_CUR_DATA_SEG + 4, "<I", 2), (CP_CUR_DATA_SEG + 8, "<I", 2),
    ))
    with opened(dll, repeats) as volume:
        assert volume.digest(volume.inode(NAT_BULK)) == FILE_HASHES["bulk.bin"]

    for entry in (
        (CP_CUR_NODE_SEG, "<I", MAIN_SEGMENTS),
        (CP_CUR_DATA_SEG, "<I", MAIN_SEGMENTS),
        (CP_CUR_NODE_SEG + 8, "<I", MAIN_SEGMENTS),
        (CP_CUR_DATA_SEG + 8, "<I", MAIN_SEGMENTS),
        (CP_CUR_NODE_OFF, "<H", BLOCKS_PER_SEGMENT),
        (CP_CUR_DATA_OFF, "<H", BLOCKS_PER_SEGMENT),
        (CP_CUR_NODE_OFF + 4, "<H", BLOCKS_PER_SEGMENT),
        (CP_CUR_DATA_OFF + 4, "<H", BLOCKS_PER_SEGMENT),
        (CP_CUR_DATA_OFF, "<H", 2),    # SSR cursor on a live block
        (CP_CUR_NODE_OFF, "<H", 506),
        (179, "<B", 0),               # LFS with live nodes after the cursor
        (179, "<B", 2),               # unknown node allocation mode
        (CP_CUR_NODE_SEG, "<I", 2),   # hot node and hot data alias
        (CP_SUMMARY, "<I", 2),
    ):
        changed = Image(data)
        edit_checkpoint(changed, (entry,))
        reject(dll, changed, ("invalid checkpoint geometry", entry))
    print("PASS RO feature and SSA gating, duplicate unused logs, range checks and full summary pack geometry.")


def test_summaries_and_journals(dll, data):
    start, head = checkpoint(data)
    sums = start + u32(head, CP_SUMMARY)
    nat_journal = sums * BLOCK_SIZE + SUMMARY_JOURNAL
    sit_journal = (sums + 2) * BLOCK_SIZE + SUMMARY_JOURNAL
    assert data[nat_journal:nat_journal + 2] == data[sit_journal:sit_journal + 2] == bytes(2)
    assert data[sums * BLOCK_SIZE:sums * BLOCK_SIZE + 64] == b"A" * 64

    # The record arrays carry no reverse mapping for this layout. The same
    # pages still hold the NAT and SIT journals at their usual offsets.
    absent = Image(data)
    for index in range(6):
        absent.mutate((sums + index) * BLOCK_SIZE, bytes(SUMMARY_JOURNAL))
    with opened(dll, absent) as volume:
        assert volume.digest(volume.inode(NAT_BULK)) == FILE_HASHES["bulk.bin"]
    poisoned = Image(data)
    for index in range(6):
        poisoned.mutate((sums + index) * BLOCK_SIZE, b"\xff" * SUMMARY_JOURNAL)
    with opened(dll, poisoned) as volume:
        assert volume.digest(volume.inode(NAT_BULK)) == FILE_HASHES["bulk.bin"]

    record_at = nat_record_offset(data, NAT_BULK)
    nat_entry = struct.pack("<I", NAT_BULK) + data[record_at:record_at + NAT_RECORD_BYTES]
    seg, _, _, _, _, sit_at = sit_location(data, BULK_START)
    sit_entry = struct.pack("<I", seg) + data[sit_at:sit_at + SIT_RECORD_SIZE]
    restored = Image(data)
    restored.mutate(record_at, bytes(NAT_RECORD_BYTES))
    restored.mutate(sit_at, bytes(SIT_RECORD_SIZE))
    restored.mutate(nat_journal, struct.pack("<H", 1) + nat_entry)
    restored.mutate(sit_journal, struct.pack("<H", 1) + sit_entry)
    with opened(dll, restored) as volume:
        assert volume.volume_info()[0][4] == 1
        assert volume.digest(volume.inode(NAT_BULK)) == FILE_HASHES["bulk.bin"]

    # Put the same journals in a newer compact pack in the other CP slot.
    # Its hot data log now describes a three-page LFS prefix.
    second = start + BLOCKS_PER_SEGMENT
    compact = bytearray(head)
    struct.pack_into("<Q", compact, 0, struct.unpack_from("<Q", head)[0] + 1)
    struct.pack_into("<II", compact, 132, u32(head, 132) | 4, 6)
    compact[176] = 0
    rewrite_checkpoint(restored, second, compact)
    packed = (second + 1) * BLOCK_SIZE
    restored.mutate(packed, bytes(BLOCK_SIZE))
    restored.mutate(packed, struct.pack("<H", 1) + nat_entry)
    restored.mutate(packed + SUMMARY_JOURNAL_SIZE, struct.pack("<H", 1) + sit_entry)
    with opened(dll, restored) as volume:
        assert volume.volume_info()[0][3] & 4
        assert volume.digest(volume.inode(NAT_BULK)) == FILE_HASHES["bulk.bin"]

    for offset, raw in (
        (nat_journal, struct.pack("<H", 39)),
        (sit_journal, struct.pack("<H", 7)),
        (nat_journal, struct.pack("<H", 2) + nat_entry * 2),
        (sit_journal, struct.pack("<H", 2) + sit_entry * 2),
        (sit_journal, struct.pack("<HI", 1, MAIN_SEGMENTS) + sit_entry[4:]),
    ):
        changed = Image(data)
        changed.mutate(offset, raw)
        reject(dll, changed, ("invalid journal", offset, raw[:2]))
    print("PASS obsolete RO summary entries are ignored while NAT and SIT journals override and validate.")


def test_allocation(dll, data):
    bulk_inode = nat_block(data, NAT_BULK)
    direct_node = nat_block(data, NAT_DIRECT)
    with opened(dll, Image(data)) as volume:
        bulk = volume.inode(NAT_BULK)
        root = volume.inode(3)
    bulk_slot = bulk_inode * BLOCK_SIZE + bulk.data_start
    root_slot = root.block * BLOCK_SIZE + root.data_start
    assert u32(data, bulk_slot) == BULK_START
    first_external = u32(data, direct_node * BLOCK_SIZE)
    assert first_external == BULK_START + bulk.addresses
    free_data = MAIN + 2 * BLOCKS_PER_SEGMENT + 3

    for reason, offset, value in (
        ("duplicate data address inside an inode", bulk_slot + 4, BULK_START),
        ("duplicate data address across inodes", root_slot, BULK_START),
        ("unallocated data address", bulk_slot + 4, free_data),
        ("metadata address in data array", bulk_slot + 4, MAIN - 1),
        ("node address in data array", bulk_slot + 4, bulk_inode),
        ("duplicate address through a direct node", direct_node * BLOCK_SIZE, BULK_START),
        ("missing data address leaves a live SIT bit", direct_node * BLOCK_SIZE, 0),
        ("unallocated direct NID", bulk_inode * BLOCK_SIZE + INODE_NIDS, 10),
        ("direct-node offset does not match parent slot", direct_node * BLOCK_SIZE + NODE_FOOTER + 8,
         (u32(data, direct_node * BLOCK_SIZE + NODE_FOOTER + 8) & 7) | (2 << 3)),
        ("NAT node address alias", nat_record_offset(data, NAT_SHORT) + 5, bulk_inode),
        ("NAT node address absent", nat_record_offset(data, NAT_SHORT) + 5, 0),
        ("NAT owner mismatch", nat_record_offset(data, NAT_DIRECT) + 1, NAT_SHORT),
    ):
        changed = Image(data)
        changed.mutate(offset, struct.pack("<I", value))
        reject(dll, changed, reason)

    # Test both a completely full closed segment and a partially used hot
    # segment. Count-correct missing bits must still invalidate the allocation.
    for block in (BULK_START, first_external, BULK_START + BULK_PAGES - 1, bulk_inode):
        _, bit, _, _, _, offset = sit_location(data, block)
        record = data[offset:offset + SIT_RECORD_SIZE]
        changed = Image(data)
        changed.mutate(offset, sit_without_block(record, bit))
        reject(dll, changed, ("SIT missing a referenced block", block))

    _, bit, _, _, _, offset = sit_location(data, free_data + 7)
    extra = bytearray(data[offset:offset + SIT_RECORD_SIZE])
    assert not extra[2 + bit // 8] & (0x80 >> bit % 8)
    extra[2 + bit // 8] |= 0x80 >> bit % 8
    valid = struct.unpack_from("<H", extra)[0]
    changed = Image(data)
    changed.mutate(offset, extra)
    reject(dll, changed, "SIT count disagrees with the live bitset")
    struct.pack_into("<H", extra, 0, valid + 1)
    changed.mutate(offset, extra)
    _, head = checkpoint(data)
    edit_checkpoint(changed, ((CP_VALID_BLOCKS, "<Q", struct.unpack_from("<Q", head, CP_VALID_BLOCKS)[0] + 1),))
    reject(dll, changed, "unclaimed SIT data bit even with matching checkpoint and SIT counts")

    for offset in (CP_VALID_BLOCKS, CP_VALID_NODES, CP_VALID_INODES):
        changed = Image(data)
        fmt = "<Q" if offset == CP_VALID_BLOCKS else "<I"
        edit_checkpoint(changed, ((offset, fmt, struct.unpack_from(fmt, head, offset)[0] - 1),))
        reject(dll, changed, ("incorrect checkpoint valid count", offset))
    print("PASS RO allocation rejects duplicate, unallocated, foreign and unclaimed blocks, offsets and counts.")


def test_io_failures(dll, data):
    cp, head = checkpoint(data)
    sums = cp + u32(head, CP_SUMMARY)
    _, _, _, table, _, _ = sit_location(data, BULK_START)
    for block in (
        sums, sums + 2, table, u32(data, SUPER + 84), nat_block(data, NAT_BULK), nat_block(data, NAT_DIRECT),
    ):
        changed = Image(data)
        changed.failed.add(block)
        reject(dll, changed, ("unreadable RO mount metadata", block), IO)

    for batch in (False, True):
        image = TracedImage(data, batch=batch)
        image.failed.add(BULK_START + 1)
        with opened(dll, image) as volume:
            bulk = volume.inode(NAT_BULK)
            assert volume.read(bulk, 0, 4 * BLOCK_SIZE) == (IO, b"")
            assert bool(image.batches) == batch
            image.failed.clear()
            assert volume.read(bulk, 0, 4 * BLOCK_SIZE) == (OK, pattern()[:4 * BLOCK_SIZE])
    print("PASS RO metadata I/O rejects mount and payload I/O fails cleanly in each read path.")


def test_mount_memory(dll, data):
    image = Image(data)
    handle = dll.new_volume()
    assert handle
    try:
        needed = MAIN_SEGMENTS * 64
        dll.workspace_limit(handle, needed - 1)
        assert dll.mount_image(handle, image.callback, len(data)) == NO_MEMORY
        dll.workspace_limit(handle, needed)
        assert dll.mount_image(handle, image.callback, len(data)) == OK
        assert dll.workspace_bytes(handle) == needed
    finally:
        dll.delete_volume(handle)

    # A virtual device one segment over 72 GiB must fail before any main
    # area reads or allocation. The extra SIT copy space covers this size.
    segments = 72 * 512 + 1
    blocks = MAIN + 2 * BLOCKS_PER_SEGMENT + segments * BLOCKS_PER_SEGMENT
    oversized = Image(data, capacity=blocks * BLOCK_SIZE)
    for field, value in (
        (36, blocks), (44, segments), (48, segments + 8), (56, 4), (68, segments),
        (84, 3074), (88, 4098), (92, 4098),
    ):
        rewrite_super(oversized, field, value)
    edit_checkpoint(oversized, ((156, "<I", 128),))
    reject(dll, oversized, "main area exceeds the allocation bitmap limit", UNSUPPORTED)
    print("PASS RO allocation map size limit, memory refusal and retry with one bit per main block.")


def test_sparse_trees(dll, data):
    from test_sparse import allocated, ranges
    # Move the original direct node to the last leaf of each deeper tree.
    # The intervening logical pages are holes and consume no disk space.
    pointers = NODE_FOOTER // 4
    inode = nat_block(data, NAT_BULK) * BLOCK_SIZE
    direct = nat_block(data, NAT_DIRECT) * BLOCK_SIZE
    for depth in (1, 2):
        image = Image(data)
        inode_slot = 2 * depth
        root_offset = 3 if depth == 1 else 5 + 2 * pointers
        logical = 873 + 2 * pointers + (2 * pointers**2 if depth == 2 else 0)
        logical += (pointers**depth - 1) * pointers
        image.mutate(inode + INODE_NIDS, bytes(20))
        image.mutate(inode + INODE_NIDS + inode_slot * 4, struct.pack("<I", 10))
        size = (logical + 151) * BLOCK_SIZE + 137
        image.mutate(inode + 16, struct.pack("<QQ", size, BULK_PAGES + 2 + depth))
        offset = root_offset
        for level in range(depth):
            nid = 10 + level
            physical = nat_block(data, 9) - 1 - level
            child = NAT_DIRECT if level + 1 == depth else nid + 1
            raw = bytearray(BLOCK_SIZE)
            struct.pack_into("<I", raw, NODE_FOOTER - 4, child)
            struct.pack_into("<III", raw, NODE_FOOTER, nid, NAT_BULK, offset << 3)
            image.mutate(physical * BLOCK_SIZE, raw)
            image.mutate(nat_record_offset(data, nid), struct.pack("<BII", 0, NAT_BULK, physical))
            _, bit, _, _, _, pos = sit_location(data, physical)
            if not level:
                sit = bytearray(data[pos:pos + SIT_RECORD_SIZE])
                struct.pack_into("<H", sit, 0, (3 << 10) + 7 + depth)
            sit[2 + bit // 8] |= 128 >> (bit % 8)
            offset += 1 + (pointers - 1) * (1 if child == NAT_DIRECT else pointers + 1)
        image.mutate(pos, sit)
        image.mutate(direct + NODE_FOOTER + 8, struct.pack("<I", offset << 3))
        edit_checkpoint(image, (
            (CP_VALID_BLOCKS, "<Q", 1034 + depth), (CP_VALID_NODES, "<I", 7 + depth),
            (CP_CUR_NODE_OFF, "<H", 505 - depth),
        ))
        with opened(dll, image) as volume:
            bulk = volume.inode(NAT_BULK)
            assert bulk.sparse and allocated(volume, bulk) == BULK_PAGES * BLOCK_SIZE
            assert ranges(volume, bulk) == [(0, 873 * BLOCK_SIZE), (logical * BLOCK_SIZE, 151 * BLOCK_SIZE + 137)]
            assert volume.read(bulk, logical * BLOCK_SIZE - 4, 8) == (OK, bytes(4) + b"P" * 4)
            assert volume.read(bulk, size - 17, 35) == (OK, b"K" * 17)
        image.flip(direct + NODE_FOOTER + 9)
        reject(dll, image, "incorrect logical offset in a sparse tree")
    print("PASS RO indirect and double-indirect sparse trees and invalid leaf offsets.")


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    with (FIXTURES / f"{STEM}.img.gz").open("rb") as source:
        assert hashlib.file_digest(source, "sha256").hexdigest() == GZIP_HASH
    data = fixture(STEM)
    assert len(data) == 128 * 1024**2 and hashlib.sha256(data).hexdigest() == RAW_HASH
    test_linux_reads(dll, data)
    test_superblock_and_checkpoint(dll, data)
    test_summaries_and_journals(dll, data)
    test_allocation(dll, data)
    test_io_failures(dll, data)
    test_mount_memory(dll, data)
    test_sparse_trees(dll, data)


if __name__ == "__main__":
    main()
