# SPDX-License-Identifier: GPL-3.0-only
"""Test the same C translation unit linked into the F2FS kernel driver."""

import ctypes as c
from contextlib import contextmanager
import gzip
import hashlib
import json
from pathlib import Path
import random
import struct
import sys
import zlib

BLOCK_SIZE = 4096
DEFAULT_READ_BLOCKS = 32
MAX_READ_BLOCKS = 256
BLOCKS_PER_SEGMENT = 512
SIT_RECORD_SIZE = 74
SIT_PER_BLOCK = BLOCK_SIZE // SIT_RECORD_SIZE
SUMMARY_JOURNAL = 7 * BLOCKS_PER_SEGMENT
SUMMARY_JOURNAL_SIZE = BLOCK_SIZE - SUMMARY_JOURNAL - 5
MAGIC = 0xF2F52010
OK, END, BAD, UNSUPPORTED, IO, NOT_F2FS, CANCELLED, NO_MEMORY, INTEGRITY = range(9)
BATCH_IO = 10
FILE, DIR = 1, 2
FIXTURES = Path(__file__).resolve().parents[2] / "tests" / "fixtures"
READ_BLOCK = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint64, c.POINTER(c.c_uint8))
READ_BLOCKS = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint64, c.c_uint32, c.POINTER(c.c_uint8))
READ_RUNS = c.CFUNCTYPE(c.c_int, c.c_void_p, c.POINTER(c.c_uint32 * 2), c.c_uint32, c.POINTER(c.c_uint8))


class Node(c.Structure):
    _fields_ = [
        ("size", c.c_uint64),
        ("atime", c.c_int64),
        ("mtime", c.c_int64),
        ("ctime", c.c_int64),
        ("birth", c.c_int64),
        ("ino", c.c_uint32),
        ("block", c.c_uint32),
        ("kind", c.c_uint32),
        ("links", c.c_uint32),
        ("data_start", c.c_uint32),
        ("addresses", c.c_uint32),
        ("compression", c.c_uint32),
        ("cluster_pages", c.c_uint32),
        ("xattr_words", c.c_uint32),
        ("xattr_nid", c.c_uint32),
        ("uid", c.c_uint32),
        ("gid", c.c_uint32),
        ("mode", c.c_uint16),
        ("unsupported", c.c_uint8),
        ("inline_data", c.c_uint8),
        ("verity", c.c_uint8),
        ("sparse", c.c_uint8),
        ("casefold", c.c_uint8),
    ]


class Entry(c.Structure):
    _fields_ = [
        ("ino", c.c_uint32),
        ("length", c.c_uint16),
        ("name", c.c_uint8 * 256),
        ("type", c.c_uint8),
    ]


def bind(dll):
    dll.new_volume.argtypes = []
    dll.new_volume.restype = c.c_void_p
    dll.workspace_limit.argtypes = [c.c_void_p, c.c_uint32]
    dll.workspace_limit.restype = None
    dll.workspace_bytes.argtypes = [c.c_void_p]
    dll.workspace_bytes.restype = c.c_uint32
    dll.set_read_blocks.argtypes = [c.c_void_p, READ_BLOCKS]
    dll.set_read_blocks.restype = None
    # test_bulk.py can also profile earlier drivers without this callback.
    if hasattr(dll, "set_read_runs"):
        dll.set_read_runs.argtypes = [c.c_void_p, READ_RUNS]
        dll.set_read_runs.restype = c.c_void_p
    dll.set_read_limit.argtypes = [c.c_void_p, c.c_uint32]
    dll.set_read_limit.restype = None
    dll.set_straight_limit.argtypes = [c.c_void_p, c.c_uint32]
    dll.set_straight_limit.restype = None
    dll.delete_volume.argtypes = [c.c_void_p]
    dll.delete_volume.restype = None
    dll.inspect_volume.argtypes = [c.c_void_p, c.POINTER(c.c_uint64), c.POINTER(c.c_uint16)]
    dll.inspect_volume.restype = None
    dll.free_blocks.argtypes = [c.c_void_p]
    dll.free_blocks.restype = c.c_uint64
    for object_type, exported in [(Node, dll.node_size), (Entry, dll.entry_size)]:
        exported.argtypes = []
        exported.restype = c.c_uint32
        assert c.sizeof(object_type) == exported(), object_type
    dll.mount_image.argtypes = [c.c_void_p, READ_BLOCK, c.c_uint64]
    dll.mount_image.restype = c.c_int
    dll.f2_inode.argtypes = [c.c_void_p, c.c_uint32, c.POINTER(Node)]
    dll.f2_inode.restype = c.c_int
    dll.f2_ranges.argtypes = [c.c_void_p, c.POINTER(Node), c.c_uint64, c.c_uint64, c.c_void_p,
                              c.c_uint32, c.POINTER(c.c_uint32), c.POINTER(c.c_uint8)]
    dll.f2_ranges.restype = c.c_int
    dll.f2_storage_size.argtypes = [c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint64), c.POINTER(c.c_uint8)]
    dll.f2_storage_size.restype = c.c_int
    dll.f2_read.argtypes = [
        c.c_void_p, c.POINTER(Node), c.c_uint64, c.POINTER(c.c_uint8), c.c_uint32,
        c.POINTER(c.c_uint32),
    ]
    dll.f2_read.restype = c.c_int
    dll.f2_read_cancellable.argtypes = [*dll.f2_read.argtypes, c.POINTER(c.c_uint8)]
    dll.f2_read_cancellable.restype = c.c_int
    dll.f2_next.argtypes = [c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint64), c.POINTER(Entry)]
    dll.f2_next.restype = c.c_int


class Image:
    def __init__(self, data, capacity=None, *, batch=False):
        self.data = data
        self.capacity = len(data) if capacity is None else capacity
        self.modified = {}
        self.failed = set()
        self.least = 2
        self.outside = None
        self.invalid_batch = None
        self.callback = READ_BLOCK(self.read_block)
        self.batch_callback = READ_BLOCKS(self.read_blocks) if batch else None

    def read_block(self, _context, index, dest):
        offset = index * BLOCK_SIZE
        if offset + BLOCK_SIZE > min(self.capacity, len(self.data)):
            self.outside = index
            return IO
        if index in self.failed:
            return IO
        block = self.modified.get(index)
        if block is None:
            block = self.data[offset:offset + BLOCK_SIZE]
        c.memmove(dest, block, BLOCK_SIZE)
        return OK

    def read_blocks(self, _context, index, count, dest):
        if not self.least <= count <= MAX_READ_BLOCKS:
            self.invalid_batch = (index, count)
            return IO
        start, end = index * BLOCK_SIZE, (index + count) * BLOCK_SIZE
        if end > min(self.capacity, len(self.data)):
            self.outside = (index, count)
            return IO
        if any(index <= block < index + count for block in self.failed):
            return IO
        data = self.data[start:end]
        if self.modified:
            patched = bytearray(data)
            for block, replacement in self.modified.items():
                if index <= block < index + count:
                    offset = (block - index) * BLOCK_SIZE
                    patched[offset:offset + BLOCK_SIZE] = replacement
            data = bytes(patched)
        c.memmove(dest, data, end - start)
        return OK

    def mutate(self, offset, value):
        block, start = divmod(offset, BLOCK_SIZE)
        previous = self.modified.get(block)
        if previous is None:
            previous = self.data[block * BLOCK_SIZE:(block + 1) * BLOCK_SIZE]
        assert len(previous) == BLOCK_SIZE and start + len(value) <= BLOCK_SIZE
        self.modified[block] = previous[:start] + value + previous[start + len(value):]

    def flip(self, offset):
        block, start = divmod(offset, BLOCK_SIZE)
        previous = self.modified.get(block)
        value = previous[start] if previous is not None else self.data[offset]
        self.mutate(offset, bytes([value ^ 1]))


class Volume:
    def __init__(self, dll, image):
        self.dll = dll
        self.image = image
        self.handle = dll.new_volume()
        assert self.handle
        dll.workspace_limit(self.handle, 0xffffffff)
        self.mount_status = dll.mount_image(self.handle, image.callback, image.capacity)
        if self.mount_status == OK and image.batch_callback is not None:
            dll.set_read_blocks(self.handle, image.batch_callback)

    def volume_info(self):
        info = (c.c_uint64 * 6)()
        label = (c.c_uint16 * 32)()
        self.dll.inspect_volume(self.handle, info, label)
        return list(info), bytes(label).decode("utf-16-le").split("\0", 1)[0]

    def inode(self, number):
        node = Node()
        result = self.dll.f2_inode(self.handle, number, c.byref(node))
        assert result == OK, ("inode", number, result)
        return node

    def next_entry(self, node, cursor):
        entry = Entry()
        response = self.dll.f2_next(self.handle, c.byref(node), c.byref(cursor), c.byref(entry))
        return response, entry

    def directory(self, node):
        cursor = c.c_uint64(0)
        entries = set()
        while True:
            previous = cursor.value
            result, entry = self.next_entry(node, cursor)
            if result == END:
                return
            assert result == OK, ("directory", node.ino, result)
            assert cursor.value != previous, ("directory cursor stalled", node.ino, previous)
            assert 1 <= entry.length < len(entry.name) and entry.name[entry.length] == 0
            name = bytes(entry.name[:entry.length]).decode("utf-8")
            assert name not in {".", ".."} and name not in entries and "\0" not in name
            entries.add(name)
            assert len(entries) <= 1024, "Unexpected number of entries in test fixture"
            yield name, self.inode(entry.ino)

    def read(self, node, offset, count, buffer=None):
        if buffer is None:
            buffer = (c.c_uint8 * count)()
        done = c.c_uint32(0xFFFFFFFF)
        result = self.dll.f2_read(self.handle, c.byref(node), offset, buffer, count, c.byref(done))
        assert done.value <= count, ("read count", done.value, count)
        return result, bytes(buffer[:done.value])

    def digest(self, node):
        digest = hashlib.sha256()
        chunk = 65537
        buffer = (c.c_uint8 * chunk)()
        position = 0
        while position < node.size:
            result, data = self.read(node, position, chunk, buffer)
            assert result == OK and len(data) == min(chunk, node.size - position), (node.ino, result, position)
            digest.update(data)
            position += len(data)
        result, data = self.read(node, node.size, 1)
        assert result in (OK, END) and data == b"", ("eof", node.ino, result)
        return digest.hexdigest()


@contextmanager
def opened(dll, image, *status):
    volume = Volume(dll, image)
    try:
        assert volume.mount_status in (status or (OK,)), ("mount", volume.mount_status, status)
        yield volume
    finally:
        dll.delete_volume(volume.handle)
    assert image.outside is None, ("parser requested block beyond source", image.outside)
    assert image.invalid_batch is None, ("parser requested invalid batch", image.invalid_batch)


def walk(volume, node, prefix="", ancestors=frozenset()):
    assert node.kind == DIR and not node.unsupported and node.ino not in ancestors
    for name, child in volume.directory(node):
        path = prefix + name
        yield path, child
        if child.kind == DIR:
            yield from walk(volume, child, path + "/", ancestors | {node.ino})


def fixture(name):
    with gzip.open(FIXTURES / f"{name}.img.gz", "rb") as source:
        return source.read()


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def page(data, block):
    return data[block * BLOCK_SIZE:(block + 1) * BLOCK_SIZE]


def checkpoint(data):
    first = u32(data, 1024 + 76)
    starts = [first, first + BLOCKS_PER_SEGMENT]
    address = max(starts, key=lambda start: struct.unpack_from("<Q", data, start * BLOCK_SIZE)[0])
    return address, bytearray(page(data, address))


def crc32(data, seed=MAGIC):
    return zlib.crc32(data, seed ^ 0xFFFFFFFF) ^ 0xFFFFFFFF


def rewrite_checkpoint(image, address, head):
    crc_offset = u32(head, 164)
    check = crc32(head[crc_offset + 4:], crc32(head[:crc_offset]))
    struct.pack_into("<I", head, crc_offset, check)
    tail = address + u32(head, 136) - 1
    image.mutate(address * BLOCK_SIZE, bytes(head))
    image.mutate(tail * BLOCK_SIZE, bytes(head))


def rewrite_super(image, offset, value, block_size=BLOCK_SIZE):
    for block in (0, block_size // BLOCK_SIZE):
        sb = bytearray(image.modified.get(block, page(image.data, block))[1024:])
        struct.pack_into("<I", sb, offset, value)
        if u32(sb, 2180) & 0x800:
            struct.pack_into("<I", sb, 3068, crc32(sb[:3068]))
        image.mutate(block * BLOCK_SIZE + 1024, bytes(sb))


def rewrite_inode(image, node, change, block_size=BLOCK_SIZE):
    base = node.block * block_size
    raw = bytearray(image.data[base:base + block_size])
    uuid = image.data[1024 + 108:1024 + 124]
    seed = crc32(uuid, 0xFFFFFFFF)
    seed = crc32(raw[-20:-16], seed)
    seed = crc32(raw[68:72], seed)
    assert crc32(raw[:368] + bytes(4) + raw[372:], seed) == u32(raw, 368)
    change(raw)
    struct.pack_into("<I", raw, 368, crc32(raw[:368] + bytes(4) + raw[372:], seed))
    assert len(raw) == block_size
    for offset in range(0, block_size, BLOCK_SIZE):
        image.mutate(base + offset, bytes(raw[offset:offset + BLOCK_SIZE]))


def sit_location(data, block):
    address, head = checkpoint(data)
    assert u32(data, 1024 + 1664) == 0 and not u32(head, 132) & 0x400
    main = u32(data, 1024 + 92)
    segment, bit = divmod(block - main, BLOCKS_PER_SEGMENT)
    index, slot = divmod(segment, SIT_PER_BLOCK)
    sit_base = u32(data, 1024 + 80)
    half_size = u32(head, 156) * 8
    second = bool(head[192 + index // 8] & (0x80 >> (index % 8)))
    table = sit_base + index + (half_size if second else 0)
    inactive = sit_base + index + (0 if second else half_size)
    return segment, bit, index, table, inactive, table * BLOCK_SIZE + slot * SIT_RECORD_SIZE


def sit_without_block(record, bit):
    updated = bytearray(record)
    map_byte, mask = 2 + bit // 8, 0x80 >> (bit % 8)
    assert updated[map_byte] & mask
    updated[map_byte] &= ~mask
    encoded = struct.unpack_from("<H", updated)[0]
    struct.pack_into("<H", updated, 0, encoded - 1)
    return bytes(updated)


def test_free_blocks(dll):
    for name, free in (("linux-7.3.8", 21999), ("wide-7.3.8", 4215),
                       ("recovery-7.3.8", 22009), ("remount-7.3.8", 22010)):
        with opened(dll, Image(fixture(name))) as vol:
            assert dll.free_blocks(vol.handle) == free
    data = fixture("sample")
    address, original = checkpoint(data)
    users, valid = struct.unpack_from("<QQ", original, 8)
    for budget, used in ((0, 0), (users, 0), (valid-1, valid), (28673, valid),
                         (1 << 32, valid), (users, (1 << 64) - 1)):
        image = Image(data)
        head = original.copy()
        struct.pack_into("<QQ", head, 8, budget, used)
        rewrite_checkpoint(image, address, head)
        with opened(dll, image, BAD):
            pass
    for used in (users, users - 1, valid):
        image = Image(data)
        head = original.copy()
        struct.pack_into("<Q", head, 16, used)
        rewrite_checkpoint(image, address, head)
        with opened(dll, image) as vol:
            assert dll.free_blocks(vol.handle) == users - used
    print("PASS free block counts on clean and recovered 4/16 KiB volumes, full and invalid checkpoints.")


def test_checkpoint_layouts(dll, data):
    address, original = checkpoint(data)
    for flag in (2, 0x8000, 0x80000000):
        changed = Image(data)
        head = original.copy()
        struct.pack_into("<I", head, 132, u32(head, 132) | flag)
        rewrite_checkpoint(changed, address, head)
        with opened(dll, changed, BAD):
            pass
    print("PASS rejected missing orphan list and unknown checkpoint flags with valid CRC.")
    old_summary = u32(original, 140)
    old_count = u32(original, 136)
    assert not u32(original, 132) & 4 and old_count - old_summary == 7
    wrong_summary = Image(data)
    head = original.copy()
    struct.pack_into("<I", head, 140, old_summary + 1)
    rewrite_checkpoint(wrong_summary, address, head)
    with opened(dll, wrong_summary, BAD):
        pass

    wrong_payload = Image(data)
    rewrite_super(wrong_payload, 1664, old_summary)
    with opened(dll, wrong_payload, BAD):
        pass

    sit_length, nat_length = struct.unpack_from("<II", original, 156)
    sit = original[192:192 + sit_length]
    nat = original[192 + sit_length:192 + sit_length + nat_length]
    payload = Image(data)
    rewrite_super(payload, 1664, 1)
    head = original.copy()
    head[192:4092] = bytes(4092 - 192)
    head[192:192 + nat_length] = nat
    struct.pack_into("<II", head, 136, old_count + 1, old_summary + 1)
    payload.mutate((address + 1) * BLOCK_SIZE, bytes(sit).ljust(BLOCK_SIZE, b"\0"))
    for index in range(old_summary, old_count - 1):
        payload.mutate((address + index + 1) * BLOCK_SIZE, page(data, address + index))
    rewrite_checkpoint(payload, address, head)
    with opened(dll, payload) as volume:
        assert volume.inode(3).kind == DIR

    # Grow the SIT in the advertised geometry while keeping the one-block
    # payload. Only superblocks and the checkpoint are backed by this overlay.
    # A correct parser rejects the impossible bitmap before further disk I/O.
    sit_segments = u32(data, 1024 + 56)
    oversized_sit = 130
    delta_segments = oversized_sit - sit_segments
    delta_blocks = delta_segments * BLOCKS_PER_SEGMENT
    truncated_payload = Image(data, len(data) + delta_blocks * BLOCK_SIZE)
    truncated_payload.modified.update(payload.modified)
    rewrite_super(truncated_payload, 56, oversized_sit)
    rewrite_super(truncated_payload, 48, u32(data, 1024 + 48) + delta_segments)
    for offset in (36, 84, 88, 92):
        rewrite_super(truncated_payload, offset, u32(data, 1024 + offset) + delta_blocks)
    struct.pack_into("<I", head, 156, oversized_sit * BLOCKS_PER_SEGMENT // 16)
    rewrite_checkpoint(truncated_payload, address, head)
    with opened(dll, truncated_payload, BAD):
        pass

    large_nat = Image(data)
    head = original.copy()
    head[192:4092] = bytes(4092 - 192)
    struct.pack_into("<I", head, 132, u32(head, 132) | 0x400)
    struct.pack_into("<I", head, 164, 192)
    head[196:196 + nat_length + sit_length] = nat + sit
    rewrite_checkpoint(large_nat, address, head)
    with opened(dll, large_nat) as volume:
        assert volume.inode(3).kind == DIR

    assert u32(original, 132) & 0x80
    overlapping_nat_bits = Image(data)
    head = original.copy()
    final_summary = BLOCKS_PER_SEGMENT - 7
    struct.pack_into("<II", head, 136, BLOCKS_PER_SEGMENT, final_summary)
    for i in range(6):
        overlapping_nat_bits.mutate(
            (address + final_summary + i) * BLOCK_SIZE, page(data, address + old_summary + i)
        )
    rewrite_checkpoint(overlapping_nat_bits, address, head)
    with opened(dll, overlapping_nat_bits, BAD):
        pass
    print("PASS checkpoint geometry: exact noncompact summary, payload bounds and ordinary/large NAT bitmaps.")


def test_sit_table(dll, data, root, file):
    cp, head = checkpoint(data)
    assert not u32(head, 132) & 4
    segment, bit, index, table, inactive, offset = sit_location(data, root.block)
    record = data[offset:offset + SIT_RECORD_SIZE]
    removed = Image(data)
    removed.mutate(offset, sit_without_block(record, bit))
    removed.failed.add(root.block)
    with opened(dll, removed, BAD):
        pass

    second_copy = Image(data)
    second_copy.mutate(inactive * BLOCK_SIZE, page(data, table))
    second_copy.mutate(table * BLOCK_SIZE, bytes(BLOCK_SIZE))
    head[192 + index // 8] ^= 0x80 >> (index % 8)
    rewrite_checkpoint(second_copy, cp, head)
    with opened(dll, second_copy) as volume:
        assert volume.inode(3).block == root.block
        assert volume.read(volume.inode(file.ino), 0, 16)[0] == OK

    # The cold-data summary comes third in the noncompact checkpoint. Its
    # entries override any matching segment in the active SIT copy.
    overridden = Image(data)
    normal_journal = (cp + u32(head, 140) + 2) * BLOCK_SIZE + SUMMARY_JOURNAL
    overridden.mutate(normal_journal, struct.pack("<HI", 1, segment) + record)
    overridden.mutate(offset, bytes(SIT_RECORD_SIZE))
    with opened(dll, overridden) as volume:
        assert volume.inode(3).block == root.block

    block = u32(data, file.block * BLOCK_SIZE + file.data_start)
    _, bit, _, _, _, offset = sit_location(data, block)
    record = data[offset:offset + SIT_RECORD_SIZE]
    wrong_kind = bytearray(record)
    encoded = struct.unpack_from("<H", record)[0]
    struct.pack_into("<H", wrong_kind, 0, (3 << 10) | (encoded & 0x3ff))
    wrong_count = bytearray(record)
    struct.pack_into("<H", wrong_count, 0, encoded ^ 1)
    for bad_record in (sit_without_block(record, bit), wrong_kind, wrong_count):
        invalid = Image(data)
        invalid.mutate(offset, bad_record)
        invalid.failed.add(block)
        with opened(dll, invalid) as volume:
            assert volume.read(volume.inode(file.ino), 0, 16) == (BAD, b"")
    print("PASS SIT table: copy selection, noncompact journal override, and invalid node/data addresses.")


def test_compact_sit(dll, data, root):
    cp, head = checkpoint(data)
    assert u32(head, 132) & 4
    journal = (cp + u32(head, 140)) * BLOCK_SIZE + SUMMARY_JOURNAL_SIZE
    count = struct.unpack_from("<H", data, journal)[0]
    segment, bit, _, _, _, table_offset = sit_location(data, root.block)
    positions = [journal + 2 + index * (4 + SIT_RECORD_SIZE) for index in range(count)]
    record_offset = next(position + 4 for position in positions if u32(data, position) == segment)
    record = data[record_offset:record_offset + SIT_RECORD_SIZE]
    active_zero = Image(data)
    active_zero.mutate(table_offset, bytes(SIT_RECORD_SIZE))
    with opened(dll, active_zero) as volume:
        assert volume.inode(3).block == root.block

    removed = Image(data)
    removed.mutate(record_offset, sit_without_block(record, bit))
    removed.failed.add(root.block)
    with opened(dll, removed, BAD):
        pass

    for offset, change in (
        (journal, struct.pack("<H", 7)),
        (positions[0], struct.pack("<I", 0xffffffff)),
        (positions[1], struct.pack("<I", u32(data, positions[0]))),
    ):
        bad_journal = Image(data)
        bad_journal.mutate(offset, change)
        with opened(dll, bad_journal, BAD):
            pass
    print("PASS compact SIT journal: override precedence and invalid count, segment, duplicate and live bit.")


def test_inode_validation(dll, data, root, file):
    # Linux stores signed whole seconds and unsigned fractional nanoseconds.
    # Retain full ticks, including 100 ns before the Unix epoch.
    for seconds, nanos, expected in (
        (-11644473600, 0, -116444736000000000),
        (-11644473601, 999999999, 0),
        (-1, 999999999, -1),
        (0, 99, 0),
        (0, 100, 1),
        (1, 1000000000, 10000000),
        (1, 0xffffffff, 10000000),
        (253402300799, 999999999, 2534023007999999999),
        (253402300800, 101, 0),
        (-(1 << 63), 100, 0),
        ((1 << 63) - 1, 100, 0),
    ):
        image = Image(data)

        def set_times(raw):
            struct.pack_into("<qqqIII", raw, 32, seconds, 2, 3, nanos, 100, 299)
            struct.pack_into("<qI", raw, 372, 4, 399)

        rewrite_inode(image, root, set_times)
        with opened(dll, image) as volume:
            node = volume.inode(root.ino)
            assert (node.atime, node.ctime, node.mtime, node.birth) == (
                expected, 20000001, 30000002, 40000003)
    print("PASS subsecond inode times, pre-1970 dates, invalid fractions and signed time limits.")

    missing_extra_feature = Image(data)
    rewrite_super(missing_extra_feature, 2180, u32(data, 1024 + 2180) & ~8)
    with opened(dll, missing_extra_feature, BAD):
        pass

    for offset, layout, value in (
        (12, "<I", 1),                 # Single link on a directory.
        (24, "<Q", 0),                 # No inode block.
        (76, "<I", root.ino),          # Self-referential xattr node.
        (76, "<I", 0xffffffff),        # Out-of-range xattr node.
        (360, "<H", 0),                # Extra attribute flag with no bytes.
        (362, "<H", 904),              # Beyond the Linux maximum.
    ):
        invalid = Image(data)
        rewrite_inode(invalid, root, lambda raw: struct.pack_into(layout, raw, offset, value))
        with opened(dll, invalid, BAD):
            pass

    missing_extra = Image(data)
    rewrite_inode(missing_extra, root, lambda raw: raw.__setitem__(3, raw[3] & ~0x20))
    with opened(dll, missing_extra, BAD):
        pass

    def short_xattr(raw):
        raw[3] |= 1
        struct.pack_into("<H", raw, 362, 5)

    invalid = Image(data)
    rewrite_inode(invalid, root, short_xattr)
    with opened(dll, invalid, BAD):
        pass

    def mark_verity(raw):
        raw[2] |= 0x40

    unadvertised = Image(data)
    rewrite_inode(unadvertised, file, mark_verity)
    with opened(dll, unadvertised) as volume:
        inode = volume.inode(file.ino)
        assert inode.unsupported and volume.read(inode, 0, 16) == (UNSUPPORTED, b"")

    verity = Image(data)
    rewrite_super(verity, 2180, u32(data, 1024 + 2180) | 0x400)
    rewrite_inode(verity, file, mark_verity)
    with opened(dll, verity) as volume:
        inode = volume.inode(file.ino)
        assert inode.verity and not inode.unsupported
        assert volume.read(inode, 0, 16) == (BAD, b""), "Missing verity descriptor location"

    invalid_dir = Image(data)
    rewrite_super(invalid_dir, 2180, u32(data, 1024 + 2180) | 0x400)
    rewrite_inode(invalid_dir, root, mark_verity)
    with opened(dll, invalid_dir, UNSUPPORTED):
        pass
    print("PASS inode layout, link counts, feature dependencies and verity flag gating.")


def test_data_owner(dll, data, large, other):
    cp, head = checkpoint(data)
    start = large.block * BLOCK_SIZE + large.data_start
    alternate = other.block * BLOCK_SIZE + other.data_start
    main = u32(data, 1024 + 92)
    segment, slot = divmod(u32(data, start) - main, BLOCKS_PER_SEGMENT)
    currents = struct.unpack_from("<III", head, 84)
    assert segment not in currents
    ssa = (u32(data, 1024 + 88) + segment) * BLOCK_SIZE
    assert u32(data, ssa + 7 * slot) == large.ino
    current, index = divmod(u32(data, alternate) - main, BLOCKS_PER_SEGMENT)
    ordinal = currents.index(current)
    assert head[176 + ordinal] == 1 and not u32(head, 132) & 4
    current_page = (cp + u32(head, 140) + ordinal) * BLOCK_SIZE
    assert u32(data, current_page + index * 7) == other.ino
    for target in (start + 4, alternate):
        changed = Image(data)
        changed.mutate(start, data[target:target + 4])
        with opened(dll, changed) as volume:
            assert volume.read(volume.inode(large.ino), 0, 16) == (BAD, b"")
    for node, base, which in ((large, ssa, slot), (other, current_page, index)):
        for byte in (7 * which, 7 * which + 4, 7 * which + 5, BLOCK_SIZE - 5):
            changed = Image(data)
            changed.flip(base + byte)
            with opened(dll, changed) as volume:
                assert volume.read(volume.inode(node.ino), 0, 16) == (BAD, b"")
    print("PASS SSA and current SSR: parent NID, version, node offset, footer and live block ownership.")


def test_node_path(dll, data, large):
    footer = BLOCK_SIZE - 24
    first_nid = large.block * BLOCK_SIZE + footer - 5 * 4
    nid = u32(data, first_nid)
    # Locate the sample's first direct node independently of the parser.
    leaf, = (b for b in range(len(data) // BLOCK_SIZE)
             if struct.unpack_from("<II", data, b * BLOCK_SIZE + footer) == (nid, large.ino))
    first, second = struct.unpack_from("<II", data, leaf * BLOCK_SIZE)
    segment, slot = divmod(second - u32(data, 1024 + 92), BLOCKS_PER_SEGMENT)
    assert segment not in struct.unpack_from("<III", checkpoint(data)[1], 84)
    summary = (u32(data, 1024 + 88) + segment) * BLOCK_SIZE + 7 * slot
    assert struct.unpack_from("<IBH", data, summary) == (nid, 0, 1)
    start = large.addresses * BLOCK_SIZE
    # A hit on the same leaf must still validate the next payload's owner.
    for field in (0, 4, 5):
        image = Image(data, batch=True)
        image.flip(summary + field)
        with opened(dll, image) as volume:
            assert volume.read(large, start, BLOCK_SIZE) == (OK, page(data, first))
            assert volume.read(large, start + BLOCK_SIZE, BLOCK_SIZE) == (BAD, b"")
            assert volume.read(large, start, 2 * BLOCK_SIZE) == (BAD, b"")

    # Move the direct node to a different NAT page from the inode. A
    # second request must use its nonzero version without rereading either.
    nat = u32(data, 1024 + 84)
    moved = BLOCK_SIZE // 9
    assert large.ino < moved and second == first + 1 and slot > 0
    assert struct.unpack_from("<BII", data, (nat + 1) * BLOCK_SIZE) == (0, 0, 0)
    image = Image(data, batch=True)
    image.mutate(first_nid, struct.pack("<I", moved))
    image.mutate(nat * BLOCK_SIZE + nid * 9, bytes(9))
    image.mutate((nat + 1) * BLOCK_SIZE, struct.pack("<BII", 37, large.ino, leaf))
    image.mutate(leaf * BLOCK_SIZE + footer, struct.pack("<I", moved))
    for entry in (summary - 7, summary):
        image.mutate(entry, struct.pack("<IB", moved, 37))
    with opened(dll, image) as volume:
        assert volume.read(large, start, BLOCK_SIZE) == (OK, page(data, first))
        image.failed.update((nat, nat + 1))
        assert volume.read(large, start + BLOCK_SIZE, BLOCK_SIZE) == (OK, page(data, second))
        image.failed.clear()

    # An identical nid at the next logical node offset must not hit the cache.
    alias = Image(data, batch=True)
    alias.mutate(first_nid + 4, struct.pack("<I", nid))
    boundary = start + (footer // 4) * BLOCK_SIZE
    with opened(dll, alias) as volume:
        assert volume.read(large, boundary - 1, 1)[0] == OK
        assert volume.read(large, boundary, 1) == (BAD, b"")
        assert volume.read(large, boundary - 1, 2) == (BAD, b"")

    # Make the two direct nodes compete for the same cache slot.
    # Even a failed replacement retires the old slot before the I/O.
    next_nid = u32(data, first_nid + 4)
    next_leaf = u32(data, nat * BLOCK_SIZE + next_nid * 9 + 5)
    assert u32(data, next_leaf * BLOCK_SIZE + footer) == next_nid
    image = Image(data, batch=True)
    collision = nid + 4
    entry = nat * BLOCK_SIZE + collision * 9
    assert collision < moved and data[entry:entry + 9] == bytes(9)
    image.mutate(first_nid + 4, struct.pack("<I", collision))
    image.mutate(nat * BLOCK_SIZE + next_nid * 9, bytes(9))
    image.mutate(entry, struct.pack("<BII", 0, large.ino, next_leaf))
    image.mutate(next_leaf * BLOCK_SIZE + footer, struct.pack("<I", collision))
    next_data = u32(data, next_leaf * BLOCK_SIZE)
    seg, pos = divmod(next_data - u32(data, 1024 + 92), BLOCKS_PER_SEGMENT)
    image.mutate((u32(data, 1024 + 88) + seg) * BLOCK_SIZE + pos * 7, struct.pack("<I", collision))
    with opened(dll, image) as volume:
        assert volume.read(large, start, BLOCK_SIZE) == (OK, page(data, first))
        image.failed.update((leaf, next_leaf))
        assert volume.read(large, boundary, 1) == (IO, b"")
        assert volume.read(large, start, 1) == (IO, b"")
        image.failed.clear()
        assert volume.read(large, start, BLOCK_SIZE) == (OK, page(data, first))
        assert volume.read(large, boundary, 1) == (OK, page(data, next_data)[:1])

    image = Image(data)
    image.failed.add(second)
    with opened(dll, image) as volume:
        assert volume.read(large, start, 2 * BLOCK_SIZE) == (IO, b"")
        image.failed.clear()
        assert volume.read(large, start, 2 * BLOCK_SIZE) == (OK, page(data, first) + page(data, second))
    print("PASS direct node reuse: per-block ownership, aliased node offset and retry after failed I/O.")


def test_batched_reads(dll, data, node, first_pointer):
    pages = struct.unpack_from(f"<{MAX_READ_BLOCKS + 4}I", data, first_pointer)
    first = pages[0]
    assert pages == tuple(range(first, first + len(pages)))
    contents = b"".join(page(data, block) for block in pages)
    flag = c.c_uint8(0)

    class RecordingImage(Image):
        def __init__(self):
            super().__init__(data, batch=True)
            self.payload = []
            self.copied = 0
            self.cancel = False

        def read_block(self, context, index, dest):
            if index in pages:
                self.payload.append((index, 1))
                self.copied += 1
            return super().read_block(context, index, dest)

        def read_blocks(self, context, index, count, dest):
            self.payload.append((index, count))
            result = super().read_blocks(context, index, count, dest)
            if self.cancel:
                flag.value = 1
            return result

    for requested in (None, 64, 128, MAX_READ_BLOCKS, 0xffffffff):
        source = RecordingImage()
        limit = min(requested or DEFAULT_READ_BLOCKS, MAX_READ_BLOCKS)
        length = (limit + 3) * BLOCK_SIZE
        with opened(dll, source) as volume:
            if requested is not None:
                dll.set_read_limit(volume.handle, requested)
            assert volume.read(node, 1, length) == (OK, contents[1:length + 1])
            assert source.payload == [(first, limit), (first + limit, 4)]

    # Whole blocks can go to the output in longer runs. What is left at either
    # end still has to fit into the transfer buffer.
    for start, length, runs in (
            (0, (MAX_READ_BLOCKS + 3) * BLOCK_SIZE, [(0, MAX_READ_BLOCKS), (MAX_READ_BLOCKS, 3)]),
            (0, 40 * BLOCK_SIZE + 7, [(0, 40), (40, 1)]),
            (1, 40 * BLOCK_SIZE, [(0, DEFAULT_READ_BLOCKS), (DEFAULT_READ_BLOCKS, 9)]),
            (0, 9 * BLOCK_SIZE + 7, [(0, 10)]),
            (0, 7 * BLOCK_SIZE, [(0, 7)]),
            (0, BLOCK_SIZE, [(0, 1)])):
        source = RecordingImage()
        with opened(dll, source) as volume:
            dll.set_straight_limit(volume.handle, 0xffffffff)
            source.least = 1 # A single block goes through read_blocks only on its way to the output.
            assert volume.read(node, start, length) == (OK, contents[start:start + length])
            assert source.payload == [(first + at, count) for at, count in runs], (start, length, source.payload)
            assert source.copied == (length % BLOCK_SIZE != 0 and runs[-1][1] == 1), (start, length, source.copied)

    def guarded_read(volume, start, end, expected, status=OK):
        guard = bytes([0xd9]) * 17
        size = end - start
        raw = (c.c_uint8 * (size + 34)).from_buffer_copy(guard + bytes(size) + guard)
        out = c.cast(c.byref(raw, len(guard)), c.POINTER(c.c_uint8))
        done = c.c_uint32(0xffffffff)
        result = dll.f2_read_cancellable(volume.handle, c.byref(node), start, out, size,
                                         c.byref(done), c.byref(flag))
        assert (result, done.value) == (status, size if status == OK else 0)
        assert bytes(raw[:17]) == bytes(raw[-17:]) == guard
        if status == OK:
            assert bytes(raw[17:-17]) == expected[start:end]

    source = RecordingImage()
    with opened(dll, source) as volume:
        for start, end in ((0, BLOCK_SIZE + 1), (1, 2 * BLOCK_SIZE),
                           (BLOCK_SIZE - 1, BLOCK_SIZE + 1), (39, 9 * BLOCK_SIZE - 6)):
            source.payload.clear()
            guarded_read(volume, start, end, contents)
            assert source.payload == [(first, 1 + (end - 1) // BLOCK_SIZE)]
        source.cancel = True
        guarded_read(volume, 31, BLOCK_SIZE + 37, contents, CANCELLED)
        flag.value = 0
        source.cancel = False
        source.failed.add(first + 1)
        guarded_read(volume, 13, BLOCK_SIZE + 1, contents, IO)
        source.failed.clear()
        guarded_read(volume, 13, BLOCK_SIZE + 1, contents)

    main = u32(data, 1024 + 92)
    ssa = u32(data, 1024 + 88)

    def summary_entry(block):
        segment, slot = divmod(block - main, BLOCKS_PER_SEGMENT)
        assert segment not in struct.unpack_from("<III", checkpoint(data)[1], 84)
        return (ssa + segment) * BLOCK_SIZE + 7 * slot

    def reordered(order):
        image = RecordingImage()
        image.mutate(first_pointer, struct.pack(f"<{len(order)}I", *(pages[i] for i in order)))
        for logical, original in enumerate(order):
            record = summary_entry(pages[original])
            assert struct.unpack_from("<IBH", data, record) == (node.ino, 0, original)
            image.mutate(record + 5, struct.pack("<H", logical))
        return image, b"".join(page(data, pages[i]) for i in order)

    # Include both ends of the byte-sized index range. All mappings must
    # be checked before submitting the first physical run of the window.
    shuffled = list(range(MAX_READ_BLOCKS))
    random.Random(917).shuffle(shuffled)
    for order in ((0, 1, 5, 6, 4, 2, 3), list(reversed(range(MAX_READ_BLOCKS))), shuffled):
        fragment, expected = reordered(order)
        with opened(dll, fragment) as volume:
            dll.set_read_limit(volume.handle, MAX_READ_BLOCKS)
            assert volume.read(node, 0, len(expected)) == (OK, expected)
            assert fragment.payload == [(first, len(order))]
        fragment.payload.clear()
        fragment.flip(summary_entry(pages[order[-1]]) + 4)
        with opened(dll, fragment) as volume:
            dll.set_read_limit(volume.handle, MAX_READ_BLOCKS)
            assert volume.read(node, 0, len(expected)) == (BAD, b"")
            assert not fragment.payload

    # Never bridge the two unrequested blocks, even when the device
    # would fail a read of either one. Abort on an error in the second run.
    fragment, expected = reordered((6, 0, 5, 1, 7, 2))
    fragment.failed.update((first + 3, first + 4, first + 6))
    with opened(dll, fragment) as volume:
        assert volume.read(node, 0, len(expected)) == (IO, b"")
        assert fragment.payload == [(first, 3), (first + 5, 3)]
        fragment.failed.remove(first + 6)
        fragment.payload.clear()
        fragment.cancel = True
        buffer = (c.c_uint8 * len(expected))()
        done = c.c_uint32(0xffffffff)
        result = dll.f2_read_cancellable(volume.handle, c.byref(node), 0, buffer, len(expected),
                                         c.byref(done), c.byref(flag))
        assert (result, done.value, fragment.payload) == (CANCELLED, 0, [(first, 3)])
        fragment.cancel = False
        flag.value = 0
        assert volume.read(node, 0, len(expected)) == (OK, expected)

    fragment, expected = reordered((2, 0, 1, 3, 6, 4, 5, 7))
    with opened(dll, fragment) as volume:
        dll.set_read_limit(volume.handle, 4)
        assert volume.read(node, 0, len(expected)) == (OK, expected)
        assert fragment.payload == [(first, 4), (first + 4, 4)]
    fragment.mutate(first_pointer + 3 * 4, bytes(4))
    fragment.failed.add(first + 3)
    fragment.payload.clear()
    with opened(dll, fragment) as volume:
        expected = expected[:3 * BLOCK_SIZE] + bytes(BLOCK_SIZE) + expected[4 * BLOCK_SIZE:]
        assert volume.read(node, 0, len(expected)) == (OK, expected)
        assert fragment.payload == [(first, 3), (first + 4, 4)]
    print("PASS reordered reads, bounds, gaps, holes, corrupt owner, I/O error, cancellation and retry.")

    # Complete each physical group in reverse order. A later group reuses
    # the very same bytes. No group may consume gaps or span a hole.
    groups = []

    @READ_RUNS
    def read_runs(context, runs, count, cancel):
        group = [tuple(runs[i]) for i in range(count)]
        groups.append(group)
        total = sum(n for _, n in group)
        if not 2 <= count <= 8 or not count <= total <= limit:
            return BAD
        if len(groups) == fail_at:
            return failure
        for start, n in reversed(group):
            total -= n
            for j in range(n):
                if fragment.read_block(context, start + j, transfer + (total + j) * BLOCK_SIZE):
                    return IO
        if cancel and fragment.cancel:
            cancel[0] = 1
        return OK

    order = list(range(0, 256, 2))
    random.Random(771).shuffle(order)
    fragment, expected = reordered(order)
    fragment.failed.update(range(first + 1, first + 256, 2))
    limit = 128
    with opened(dll, fragment) as volume:
        transfer = dll.set_read_runs(volume.handle, read_runs)
        assert transfer
        dll.set_read_limit(volume.handle, limit)
        for fail_at, failure in ((0, OK), (2, IO), (16, CANCELLED), (3, NO_MEMORY)):
            groups.clear()
            fragment.payload.clear()
            rc, result = volume.read(node, 0, len(expected))
            assert len(groups) == (fail_at or 16)
            if failure in (IO, CANCELLED):
                assert (rc, result) == (failure, b"")
                assert len(fragment.payload) == (fail_at - 1) * 8
            else:
                assert (rc, result) == (OK, expected)
                assert sorted(fragment.payload) == [(first + i, 1) for i in range(0, 256, 2)]
        fail_at = 0
        groups.clear()
        fragment.cancel = True
        buffer = (c.c_uint8 * len(expected))()
        result = dll.f2_read_cancellable(volume.handle, c.byref(node), 0, buffer, len(expected),
                                         c.byref(done), c.byref(flag))
        assert (result, done.value, len(groups)) == (CANCELLED, 0, 1)
        flag.value = 0
        fragment.cancel = False
        assert volume.read(node, 0, len(expected)) == (OK, expected)
        for pages_in_read in (1, 2, 3, 4, 8):
            size = pages_in_read * BLOCK_SIZE
            groups.clear()
            fragment.payload.clear()
            assert volume.read(node, 0, size) == (OK, expected[:size])
            runs = [(first + i, 1) for i in sorted(order[:pages_in_read])]
            assert sorted(fragment.payload) == runs
            assert groups == ([runs] if pages_in_read > 1 else [])
        for failure in (NO_MEMORY, IO, CANCELLED):
            groups.clear()
            fail_at = 1
            result = volume.read(node, 0, 2 * BLOCK_SIZE)
            assert len(groups) == 1
            assert result == ((OK, expected[:2 * BLOCK_SIZE]) if failure == NO_MEMORY else (failure, b""))
        fail_at = 0
        groups.clear()
        assert volume.read(node, 1, 2 * BLOCK_SIZE) == (OK, expected[1:1 + 2 * BLOCK_SIZE])
        assert groups == [[(first + i, 1) for i in sorted(order[:3])]]
        groups.clear()
        assert volume.read(node, 1, 3 * BLOCK_SIZE - 1) == (OK, expected[1:3 * BLOCK_SIZE])
        assert groups == [[(first + i, 1) for i in sorted(order[:3])]]
        for limit in (2, 7, 32, 128):
            dll.set_read_limit(volume.handle, limit)
            for start, end in ((7, 2 * BLOCK_SIZE), (BLOCK_SIZE - 1, BLOCK_SIZE + 1),
                               (0, 23 * BLOCK_SIZE + 7), (17, len(expected) - 23)):
                groups.clear()
                guarded_read(volume, start, end, expected)
                assert groups
        for failure in (NO_MEMORY, IO, CANCELLED):
            groups.clear()
            fail_at = 1
            guarded_read(volume, 17, len(expected) - 23, expected, OK if failure == NO_MEMORY else failure)
            assert len(groups) == 1
        fail_at = 0
        guarded_read(volume, 17, len(expected) - 23, expected)
    groups.clear()
    fragment.flip(summary_entry(pages[order[-1]]) + 4)
    with opened(dll, fragment) as volume:
        transfer = dll.set_read_runs(volume.handle, read_runs)
        dll.set_read_limit(volume.handle, limit)
        assert volume.read(node, 0, len(expected)) == (BAD, b"")
        assert not groups

    order = (8, 0, 9, 1, 2, 5, 3, 12, 14, 11, 15)
    fragment, expected = reordered(order)
    fragment.mutate(first_pointer + 6 * 4, bytes(4))
    fragment.failed.update(first + i for i in (3, 4, 6, 7, 10, 13))
    with opened(dll, fragment) as volume:
        transfer = dll.set_read_runs(volume.handle, read_runs)
        expected = expected[:6 * BLOCK_SIZE] + bytes(BLOCK_SIZE) + expected[7 * BLOCK_SIZE:]
        assert volume.read(node, 0, len(expected)) == (OK, expected)
        assert groups == [[(first, 3), (first + 5, 1), (first + 8, 2)],
                          [(first + 11, 2), (first + 14, 2)]]
        guarded_read(volume, 19, len(expected) - 3, expected)
        guarded_read(volume, 13, 6 * BLOCK_SIZE + 5, expected)
        guarded_read(volume, 6 * BLOCK_SIZE + 12, len(expected) - 8, expected)
    print("PASS partial first and last blocks, guarded output, holes, split runs, cancellation and fallback.")
    print("PASS grouped runs: reverse completion, ownership, gaps, holes, decline, error, cancel and retry.")

    sparse = RecordingImage()
    sparse.mutate(first_pointer + 2 * 4, bytes(4))
    with opened(dll, sparse) as volume:
        expected = contents[:2 * BLOCK_SIZE] + bytes(BLOCK_SIZE) + contents[3 * BLOCK_SIZE:5 * BLOCK_SIZE]
        assert volume.read(node, 0, len(expected)) == (OK, expected)
        assert sparse.payload == [(first, 2), (first + 3, 2)]

    # Invalid ownership or bounds on the second page forbid submitting the run.
    wrong_owner = RecordingImage()
    wrong_owner.flip(summary_entry(first + 1))
    outside = RecordingImage()
    outside.mutate(first_pointer + 4, struct.pack("<I", len(data) // BLOCK_SIZE))
    for image in (wrong_owner, outside):
        with opened(dll, image) as volume:
            assert volume.read(node, 0, 2 * BLOCK_SIZE) == (BAD, b"")
            guarded_read(volume, BLOCK_SIZE - 1, BLOCK_SIZE + 1, contents, BAD)
            assert image.payload == []

    # Validate even the last page of a 1 MiB run before submitting any payload.
    last_owner = RecordingImage()
    last_owner.flip(summary_entry(pages[MAX_READ_BLOCKS - 1]))
    with opened(dll, last_owner) as volume:
        dll.set_read_limit(volume.handle, MAX_READ_BLOCKS)
        assert volume.read(node, 0, MAX_READ_BLOCKS * BLOCK_SIZE) == (BAD, b"")
        assert last_owner.payload == []

    error = RecordingImage()
    error.failed.add(first + 1)
    with opened(dll, error) as volume:
        assert volume.read(node, 0, 2 * BLOCK_SIZE) == (IO, b"")
        assert error.payload == [(first, 2)]
        error.failed.clear()
        assert volume.read(node, 0, 2 * BLOCK_SIZE) == (OK, contents[:2 * BLOCK_SIZE])

    # Cancellation of the final or an intermediate transfer discards the whole read.
    for blocks in (2, MAX_READ_BLOCKS, MAX_READ_BLOCKS + 2):
        cancel = RecordingImage()
        cancel.cancel = True
        size = blocks * BLOCK_SIZE
        with opened(dll, cancel) as volume:
            dll.set_read_limit(volume.handle, MAX_READ_BLOCKS)
            buffer = (c.c_uint8 * size)()
            done = c.c_uint32(0xffffffff)
            flag.value = 0
            result = dll.f2_read_cancellable(volume.handle, c.byref(node), 0, buffer, size,
                                              c.byref(done), c.byref(flag))
            assert (result, done.value) == (CANCELLED, 0)
            assert cancel.payload == [(first, min(blocks, MAX_READ_BLOCKS))]
            cancel.cancel = False
            assert volume.read(node, 0, size) == (OK, contents[:size])
    print("PASS batched reads: unaligned ends, size limit, fragmentation, holes, invalid metadata, I/O and cancellation.")


def test_cancel(dll, data, node, first_pointer):
    # Trigger cancellation deterministically while the backing read is in
    # progress. Test both the middle and the final payload block.
    pages = struct.unpack_from("<III", data, first_pointer)
    assert len(set(pages)) == 3 and min(pages) > 0
    for target in (None, pages[1], pages[2]):
        flag = c.c_uint8(0)
        observed = []

        class CancellingImage(Image):
            def read_block(self, context, index, dest):
                status = super().read_block(context, index, dest)
                if index in pages:
                    observed.append(index)
                    if index == target:
                        flag.value = 1
                return status

        with opened(dll, CancellingImage(data)) as vol:
            size = 3 * BLOCK_SIZE
            buf = (c.c_uint8 * size)()
            done = c.c_uint32(0xffffffff)
            flag.value = int(target is None)
            status = dll.f2_read_cancellable(vol.handle, c.byref(node), 0, buf, size,
                                             c.byref(done), c.byref(flag))
            assert (status, done.value) == (CANCELLED, 0)
            assert tuple(observed) == (() if target is None else pages[:pages.index(target)+1])
            # A subsequent request must be able to reuse the same cache.
            flag.value = 0
            assert vol.read(node, 0, size) == (OK, b"".join(page(data, p) for p in pages))
    print("PASS cancelled before read, during second and final blocks, zero count and clean retry.")


def test_baseline(dll):
    data = fixture("sample")
    legacy = Image(data)
    legacy.mutate(4096 * BLOCK_SIZE + 60, struct.pack("<I", 987654321))
    with opened(dll, legacy) as volume:
        node = volume.inode(3)
        assert node.block == 4096 and node.birth == node.ctime == 17971407239876543
    with opened(dll, Image(data)) as volume:
        info, label = volume.volume_info()
        assert label == "F2FS-RO" and info[0] == len(data) and info[3] & 1 and info[5] == 3
        manifest = {}
        for line in (FIXTURES / "expected.sha256").read_text(encoding="utf-8").splitlines():
            digest, path = line.split("  ", 1)
            manifest[path] = digest
        entries = dict(walk(volume, volume.inode(info[5])))
        assert len(list(volume.directory(entries["crowded"]))) == 240
        files = {path: node for path, node in entries.items() if node.kind == FILE}
        assert len(files) == len(manifest) == 247 and files.keys() == manifest.keys()
        for path, digest in manifest.items():
            assert volume.digest(files[path]) == digest, path
        node = files["folder/large.bin"]
        assert node.size == 13 * 1024 * 1024 and not node.inline_data
        first_pointer = BLOCK_SIZE * node.block + node.data_start
        folder = entries["crowded"]
        assert not folder.inline_data
        first_directory_data = struct.unpack_from(
            "<I", data, BLOCK_SIZE * folder.block + folder.data_start
        )[0] * BLOCK_SIZE
        for nid in (0, 1, 2, 0xFFFFFFFF):
            result = dll.f2_inode(volume.handle, nid, c.byref(Node()))
            assert result != OK, ("invalid nid was accepted", nid)
        root = volume.inode(3)
    # Range validation must run before the lower I/O callback.
    invalid = Image(data)
    invalid.mutate(first_pointer, struct.pack("<I", len(data) // BLOCK_SIZE))
    with opened(dll, invalid) as volume:
        result, contents = volume.read(volume.inode(node.ino), 0, 16)
        assert result != OK and not contents, ("out-of-range file pointer", result)
    malformed = Image(data)
    slots = (BLOCK_SIZE * 8) // (19 * 8 + 1)
    dentry_area = BLOCK_SIZE - slots * 19
    first_slot = next(
        index for index in range(slots)
        if data[first_directory_data + index // 8] & (1 << (index % 8))
    )
    malformed.mutate(
        first_directory_data + dentry_area + first_slot * 11 + 8, struct.pack("<H", 256)
    )
    with opened(dll, malformed) as volume:
        cursor = c.c_uint64(0)
        result, _entry = volume.next_entry(volume.inode(folder.ino), cursor)
        assert result not in (OK, END) and cursor.value == 0, ("dentry bounds", result)
    test_cancel(dll, data, node, first_pointer)
    test_checkpoint_layouts(dll, data)
    test_data_owner(dll, data, node, files["folder/zeroes.bin"])
    test_node_path(dll, data, node)
    test_batched_reads(dll, data, node, first_pointer)
    test_sit_table(dll, data, root, node)
    print("PASS sample.img: 247 SHA-256 matches, 240-entry directory, UTF-8 and large-file reads.")


def test_two_summary_pages(dll, data, sparse):
    # Place the four compact entries of modern.img after an SSR segment.
    cp, head = checkpoint(data)
    first = cp + u32(head, 140)
    total = u32(head, 136)
    assert u32(head, 132) & 4 and total == 6
    assert struct.unpack_from("<HHH", head, 116) == (4, 0, 0)
    previous, empty = struct.unpack_from("<II", head, 84)
    struct.pack_into("<II", head, 84, empty, previous)
    struct.pack_into("<HH", head, 116, 0, 4)
    head[176] = 1
    struct.pack_into("<I", head, 136, total + 1)
    journals = 2 * SUMMARY_JOURNAL_SIZE
    first_count = (BLOCK_SIZE - 5 - journals) // 7
    original = page(data, first)
    second = bytearray(BLOCK_SIZE)
    start = (BLOCKS_PER_SEGMENT - first_count) * 7
    second[start:start + 28] = original[journals:journals + 28]
    assert u32(second, start + 7) == sparse.ino
    shifted = Image(data)
    shifted.mutate(first * BLOCK_SIZE, original[:journals].ljust(BLOCK_SIZE, b"\0"))
    shifted.mutate((first + 1) * BLOCK_SIZE, bytes(second))
    for offset in range(1, 4):
        shifted.mutate((first + 1 + offset) * BLOCK_SIZE, page(data, first + offset))
    rewrite_checkpoint(shifted, cp, head)
    with opened(dll, shifted) as volume:
        assert volume.read(volume.inode(sparse.ino), 0, 4) == (OK, b"F2FS")
    shifted.flip((first + 1) * BLOCK_SIZE + start + 7)
    with opened(dll, shifted) as volume:
        assert volume.read(volume.inode(sparse.ino), 0, 4) == (BAD, b"")
    print("PASS compact summaries across two pages with SSR prefix and owner check.")


def test_modern(dll):
    data = fixture("modern")
    manifest = json.loads((FIXTURES / "modern-expected.json").read_text(encoding="utf-8"))
    with opened(dll, Image(data)) as volume:
        info, _label = volume.volume_info()
        assert info[1] == 0x968 and info[3] & 1
        root = volume.inode(info[5])
        entries = dict(walk(volume, root))
        assert entries["folder"].inline_data and entries["tiny.txt"].inline_data
        for path, file in manifest["files"].items():
            assert entries[path].size == file["size"] and volume.digest(entries[path]) == file["sha256"], path
        sparse = entries["sparse.bin"]
        assert sparse.size == manifest["sparse.bin"]["size"]
        for part in manifest["sparse.bin"]["parts"]:
            contents = bytes.fromhex(part["hex"])
            assert volume.read(sparse, part["offset"], len(contents)) == (OK, contents)
        tail = manifest["sparse.bin"]["parts"][-1]["offset"]
        for offset in (2055, 4 * 1024 * 1024, 204800003, tail - 16384):
            assert volume.read(sparse, offset, 8193) == (OK, b"\0" * 8193)
        assert volume.read(sparse, sparse.size - 1, 32) == (OK, b"\n")
        assert volume.read(sparse, sparse.size + 1, 32) in ((OK, b""), (END, b""))
    print("PASS modern.img: 5 SHA-256 matches, inline directory/data and 5 GiB sparse ranges.")
    test_inode_validation(dll, data, root, sparse)
    test_compact_sit(dll, data, root)
    test_two_summary_pages(dll, data, sparse)
    return data, root.block, info


def test_journal(dll):
    with opened(dll, Image(fixture("journal"))) as volume:
        info, _label = volume.volume_info()
        assert info[4] == 2
        entries = dict(walk(volume, volume.inode(info[5])))
        assert volume.digest(entries["journal-added.txt"]) == (
            "b5cb382597b20477532991dd78e57c2f430b746c1e07f370ef2e77aa8febf54f"
        )
    print("PASS journal.img: two checkpoint overrides, including root and journal-added.txt.")


def test_errors(dll, data, root_block, info):
    all_failures = (BAD, UNSUPPORTED, IO, NOT_F2FS)
    for capacity in (0, BLOCK_SIZE, 2 * BLOCK_SIZE, len(data) - 1):
        with opened(dll, Image(data, capacity), *all_failures):
            pass

    fallback = Image(data)
    fallback.flip(1024 + 150)
    with opened(dll, fallback) as volume:
        assert volume.volume_info()[0] == info

    corrupt = Image(data)
    corrupt.flip(1024 + 150)
    corrupt.flip(BLOCK_SIZE + 1024 + 150)
    with opened(dll, corrupt, *all_failures):
        pass

    corrupt = Image(data)
    corrupt.flip(root_block * BLOCK_SIZE + 40)
    with opened(dll, corrupt, *all_failures):
        pass

    cp_addr = struct.unpack_from("<I", data, 1024 + 76)[0]
    pack_starts = (cp_addr, cp_addr + 512)
    fallback = Image(data)
    latest = next(
        address for address in pack_starts
        if struct.unpack_from("<Q", data, address * BLOCK_SIZE)[0] == info[2]
    )
    fallback.flip(latest * BLOCK_SIZE + 100)
    with opened(dll, fallback) as volume:
        assert volume.volume_info()[0][2] != info[2], "did not fall back to older checkpoint"

    corrupt = Image(data)
    dirty = Image(data)
    for address in pack_starts:
        offset = address * BLOCK_SIZE
        count = struct.unpack_from("<I", data, offset + 136)[0]
        corrupt.flip((address + count - 1) * BLOCK_SIZE + 100)
        for block in (address, address + count - 1):
            start = block * BLOCK_SIZE
            copy = bytearray(data[start:start + BLOCK_SIZE])
            flags = struct.unpack_from("<I", copy, 132)[0]
            crc_offset = struct.unpack_from("<I", copy, 164)[0]
            crc = zlib.crc32(copy[:crc_offset], MAGIC ^ 0xFFFFFFFF)
            crc = zlib.crc32(copy[crc_offset + 4:], crc) ^ 0xFFFFFFFF
            assert crc == struct.unpack_from("<I", copy, crc_offset)[0]
            struct.pack_into("<I", copy, 132, flags & ~1)
            crc = zlib.crc32(copy[:crc_offset], MAGIC ^ 0xFFFFFFFF)
            crc = zlib.crc32(copy[crc_offset + 4:], crc) ^ 0xFFFFFFFF
            struct.pack_into("<I", copy, crc_offset, crc)
            dirty.mutate(start, bytes(copy))

    with opened(dll, corrupt, *all_failures):
        pass
    with opened(dll, dirty, *all_failures):
        pass

    failed = Image(data)
    failed.failed = {root_block}
    with opened(dll, failed, *all_failures):
        pass

    rng = random.Random(0xF2F52010)
    for index in range(32):
        raw = bytearray(rng.randbytes(2 * BLOCK_SIZE))
        if index % 2 == 0:
            struct.pack_into("<I", raw, 1024, MAGIC)
        with opened(dll, Image(bytes(raw)), *all_failures):
            pass
    print("PASS rejected truncated/random input, bad checkpoint/inode CRC, inconsistent node summaries and I/O failure.")


def main():
    dll = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    test_free_blocks(dll)
    test_baseline(dll)
    test_errors(dll, *test_modern(dll))
    test_journal(dll)
    print("PASS native C parser regression tests.")


if __name__ == "__main__":
    main()
