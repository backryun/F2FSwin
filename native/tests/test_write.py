# SPDX-License-Identifier: GPL-3.0-only
"""Change copies of the Linux images and read them back.

Every write and flush is recorded, so a power cut can be simulated at any
point: the volume must then hold the old or the new checkpoint, complete.
"""

from collections import Counter
from concurrent.futures import ProcessPoolExecutor
import ctypes as c
from contextlib import contextmanager
from copy import copy
import hashlib
import lzma
from pathlib import Path
import random
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (
    BAD, BLOCK_SIZE, BLOCKS_PER_SEGMENT, DIR, END, FILE, FIXTURES, IO, OK, UNSUPPORTED,
    Image, Node, bind, checkpoint, crc32, fixture, opened, rewrite_checkpoint, rewrite_inode, rewrite_super, u32,
)
from test_reuse import records

FULL, EXISTS, NOT_EMPTY = 11, 12, 13
WRITE = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint64, c.c_uint32, c.POINTER(c.c_uint8))
FLUSH = c.CFUNCTYPE(c.c_int, c.c_void_p)
NOW = 1_800_000_000
SYMLINK = 4
RESERVED, COMPRESSED = 0xFFFFFFFF, 0xFFFFFFFE  # Addresses without a block.
XATTR_NODE = 0x1FFFFFFF
ZERO = bytes(BLOCK_SIZE)
DISCARDED = b"\xdb" * BLOCK_SIZE
FIELD_NAMES = [name for name, _ in Node._fields_ if name != "block"]

# Clean images of both block sizes. The others need a replay or have no SSA.
CLEAN = [
    "sample", "modern", "journal", "zero-slots", "linux-7.3.8", "lookup-7.3.8", "names-7.3.8",
    "casefold-7.3.8", "links-7.3.8", "xattr-7.3.8", "verity-7.3.8", "lz4-7.3.8", "lzo-7.3.8",
    "plain-ssa", "packed-ssa", "combined-7.3.8", "combined4k-7.4", "wide-7.3.8", "wide-7.4",
    "sector-4096-512", "sector-16384-4096", "sizes-4096-7.4", "sizes-16384-7.4", "quota-4096-7.4", "quota-16384-7.4",
    "acls-4096-7.4",
]
# sload.f2fs left few free segments here and every log in slack reuse mode.
SMALL = ["plain-ssa", "packed-ssa"]
# Linux was reset here. The first ones are small enough for many power cuts.
RESET = [
    "replay-7.3.8", "recovery-7.3.8", "remount-7.3.8", "noic-4096-7.3.8", "ea-4096-7.4", "fsync-4096-7.3.8",
    "synced recovery-7.3.8", "synced fsync-4096-7.3.8",
    "reuse-4096-7.4", "reuse-16384-7.4", "noic-16384-7.3.8", "ea-16384-7.4", "fsync-16384-7.3.8",
    "orphans-4096-7.3.8", "orphans-16384-7.3.8", "ea-4096-7.3.8", "ea-16384-7.3.8", "claims-4096-7.3.8", "claims-16384-7.3.8", "fold-4096-7.3.8",
    "fold-16384-7.3.8", "dirs-4096-7.3.8", "dirs-16384-7.3.8", "quota-log-4096-7.4", "quota-log-16384-7.4",
]
REFUSED = [
    "readonly-7.3.8", "readonly16-7.3.8", "replay-7.3.8", "recovery-7.3.8", "remount-7.3.8",
    "orphans-4096-7.3.8", "orphans-16384-7.3.8", "fsync-4096-7.3.8", "fsync-16384-7.3.8",
]


class Time(c.Structure):
    _fields_ = [("seconds", c.c_int64), ("nanoseconds", c.c_uint32)]


class Owner(c.Structure):
    _fields_ = [("uid", c.c_uint32), ("gid", c.c_uint32), ("mode", c.c_uint32)]


class Status(c.Structure):
    _fields_ = [(name, c.POINTER(Time)) for name in ("accessed", "modified", "changed", "created")] + \
               [("permissions", c.POINTER(c.c_uint32))]


def fold(name):
    """The key of a name in a casefolded directory, set by bind_writer."""
    raise NotImplementedError


def bind_writer(dll):
    global fold, library
    library = dll
    bind(dll)
    dll.f2_fold_utf8.argtypes = [c.c_char_p, c.c_uint32, c.c_char_p]
    dll.f2_fold_utf8.restype = c.c_int

    def fold(name):
        key = c.create_string_buffer(255)
        length = dll.f2_fold_utf8(name, len(name), key)
        return key.raw[:length] if length > 0 else name

    names = [c.c_uint32, c.c_char_p, c.c_uint32]
    dll.f2_create.argtypes = [c.c_void_p, *names, c.POINTER(Owner), c.c_char_p, c.c_uint32, c.POINTER(Time),
                              c.POINTER(c.c_uint32)]
    dll.f2_create.restype = c.c_int
    dll.f2_link.argtypes = [c.c_void_p, c.c_uint32, c.c_uint32, c.c_char_p, c.c_uint32, c.POINTER(Time)]
    dll.f2_link.restype = c.c_int
    dll.f2_make_symlink.argtypes = [c.c_void_p, c.c_uint32, c.c_char_p, c.c_uint32, c.c_char_p, c.c_uint32, c.POINTER(Time)]
    dll.f2_make_symlink.restype = c.c_int
    dll.f2_readlink.argtypes = [c.c_void_p, c.POINTER(Node), c.c_void_p, c.c_uint32, c.POINTER(c.c_uint32)]
    dll.f2_readlink.restype = c.c_int
    dll.f2_remove.argtypes = [c.c_void_p, *names, c.POINTER(Time)]
    dll.f2_remove.restype = c.c_int
    dll.f2_rename.argtypes = [c.c_void_p, *names, *names, c.c_int, c.POINTER(Time)]
    dll.f2_rename.restype = c.c_int
    dll.open_writer.argtypes = [c.c_void_p, WRITE, WRITE, FLUSH, c.POINTER(Time), c.POINTER(c.c_void_p)]
    dll.open_writer.restype = c.c_int
    dll.f2_writer_close.argtypes = [c.c_void_p]
    dll.f2_writer_close.restype = c.c_int
    dll.f2_set_status.argtypes = [c.c_void_p, c.c_uint32, c.POINTER(Status)]
    dll.f2_set_status.restype = c.c_int
    dll.f2_is_changed.argtypes = [c.c_void_p, c.c_uint32]
    dll.f2_is_changed.restype = c.c_int
    dll.root_node.argtypes = [c.c_void_p, c.POINTER(Node)]
    dll.root_node.restype = None
    dll.f2_free_blocks.argtypes = [c.c_void_p]
    dll.f2_free_blocks.restype = c.c_uint64
    dll.f2_missing_blocks.argtypes = [c.c_void_p, c.c_uint32, c.c_uint64, c.POINTER(c.c_uint64)]
    dll.f2_missing_blocks.restype = c.c_int
    dll.f2_promise.argtypes = [c.c_void_p, c.c_uint64]
    dll.f2_promise.restype = None
    dll.f2_used_blocks.argtypes = [c.c_void_p]
    dll.f2_used_blocks.restype = c.c_uint64
    dll.f2_write.argtypes = [c.c_void_p, c.c_uint32, c.c_uint64, c.c_char_p, c.c_uint32,
                             c.POINTER(Time), c.POINTER(c.c_uint32)]
    dll.f2_write.restype = c.c_int
    dll.f2_replace.argtypes = [c.c_void_p, c.c_uint32, c.c_uint64, c.c_char_p, c.c_uint32, c.POINTER(Time)]
    dll.f2_replace.restype = c.c_int
    dll.f2_resize.argtypes = [c.c_void_p, c.c_uint32, c.c_uint64, c.POINTER(Time)]
    dll.f2_resize.restype = c.c_int
    dll.f2_extents.argtypes = [c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint64), c.c_void_p,
                               c.c_uint32, c.POINTER(c.c_uint32), c.POINTER(c.c_uint8)]
    dll.f2_extents.restype = c.c_int
    dll.f2_clean.argtypes = [c.c_void_p, c.c_uint32]
    dll.f2_clean.restype = c.c_int
    dll.f2_take_stale.argtypes = [c.c_void_p, c.c_uint32, c.POINTER(c.c_uint64)]
    dll.f2_take_stale.restype = c.c_uint32
    dll.f2_set_label.argtypes = [c.c_void_p, c.c_char_p, c.c_uint32]
    dll.f2_set_label.restype = c.c_int
    dll.f2_xattrs.argtypes = [c.c_void_p, c.POINTER(Node), c.c_void_p, c.c_uint32, c.POINTER(c.c_uint32)]
    dll.f2_xattrs.restype = c.c_int
    dll.f2_set_xattrs.argtypes = [c.c_void_p, c.c_uint32, c.c_char_p, c.c_uint32, c.POINTER(Time)]
    dll.f2_set_xattrs.restype = c.c_int
    dll.f2_mark_stale.argtypes, dll.f2_mark_stale.restype = [c.c_void_p], None
    dll.f2_volume_dirty.argtypes, dll.f2_volume_dirty.restype = [c.c_void_p], c.c_int
    for name in ("f2_is_worn", "f2_is_spent", "f2_needs_commit"):
        getattr(dll, name).argtypes = [c.c_void_p]
        getattr(dll, name).restype = c.c_int
    dll.f2_commit.argtypes = [c.c_void_p]
    dll.f2_commit.restype = c.c_int


def load(name):
    if name.startswith("worn "):
        return worn(name.removeprefix("worn "))
    if name.startswith("plus "):
        return plus(name.removeprefix("plus "))
    if name.startswith("synced "):
        return synced(name.removeprefix("synced "))
    path = FIXTURES / f"{name}.img.gz"
    if path.exists():
        return fixture(name)
    with lzma.open(path.with_suffix(".xz"), "rb") as source:
        return source.read()


class Replaced(bytes):
    """New contents for a block that the last checkpoint uses."""


class Disk(Image):
    """An image that takes writes. None in the log stands for a flush.

    The log keeps every version of a block, so tests that write a lot of
    data turn it off by setting it to None.
    """

    def __init__(self, data, modified=(), mixed=False):
        super().__init__(data, batch=True)
        self.modified = dict(modified)
        self.mixed = mixed  # Whether segments of one kind of node may hold another.
        self.lost = False  # Whether the checkpoint must say that the quotas are wrong.
        self.log = []
        self.fail_after = None  # Reads, writes and flushes until the first error.
        self.live = set()
        self.misplaced = []
        self.filled = None, set()  # Segments in use at the last commit of a writer.
        self.write_callback = WRITE(self.write_blocks)
        self.replace_callback = WRITE(self.replace_blocks)
        self.flush_callback = FLUSH(self.flush)

    def failing(self):
        if self.fail_after is None:
            return False
        self.fail_after -= 1
        return self.fail_after < 0

    def read_block(self, context, index, dest):
        return IO if self.failing() else super().read_block(context, index, dest)

    def read_blocks(self, context, index, count, dest):
        if self.failing() or not self.failed.isdisjoint(range(index, index + count)):
            return IO
        assert 2 <= count <= 256
        c.memmove(dest, self.bytes_at(index * BLOCK_SIZE, count * BLOCK_SIZE), count * BLOCK_SIZE)
        return OK

    def write_blocks(self, _context, index, count, data):
        # An assertion in a callback would only be printed. Report it at the end.
        if not count or (index + count) * BLOCK_SIZE > len(self.data):
            self.misplaced.append((index, count))
            return IO
        if self.failing():
            return IO
        # Whatever the last checkpoint uses must survive until the next one.
        self.misplaced += self.live.intersection(range(index, index + count))
        raw = c.string_at(data, count * BLOCK_SIZE)
        for i in range(count):
            block = raw[i * BLOCK_SIZE:(i + 1) * BLOCK_SIZE]
            self.modified[index + i] = block
            if self.log is not None:
                self.log.append((index + i, block))
        return OK

    def replace_blocks(self, _context, index, count, data):
        if self.failing():
            return IO
        self.misplaced += set(range(index, index + count)) - self.live
        raw = c.string_at(data, count * BLOCK_SIZE)
        for i in range(count):
            self.modified[index + i] = Replaced(raw[i * BLOCK_SIZE:(i + 1) * BLOCK_SIZE])
            if self.log is not None:
                self.log.append((index + i, self.modified[index + i]))
        return OK

    def flush(self, _context):
        if self.failing():
            return IO
        if self.log is not None:
            self.log.append(None)
        return OK

    def copy(self):
        return Disk(self.data, self.modified, self.mixed)

    def flat(self):
        """The same contents for the helpers that change the original."""
        data = bytearray(self.data)
        for block, raw in self.modified.items():
            data[block * BLOCK_SIZE:(block + 1) * BLOCK_SIZE] = raw
        return Disk(bytes(data), mixed=self.mixed)

    def bytes_at(self, offset, count):
        """Read across the changed blocks, for checks that bypass the parser."""
        first, last = offset // BLOCK_SIZE, (offset + count - 1) // BLOCK_SIZE
        if self.modified.keys().isdisjoint(range(first, last + 1)):
            return self.data[offset:offset + count]
        raw = b"".join(
            self.modified.get(i) or self.data[i * BLOCK_SIZE:(i + 1) * BLOCK_SIZE]
            for i in range(first, last + 1)
        )
        start = offset - first * BLOCK_SIZE
        return raw[start:start + count]


@contextmanager
def writing(dll, disk, expected=OK, redo=None):
    with opened(dll, disk) as volume:
        writer = c.c_void_p()
        status = dll.open_writer(volume.handle, disk.write_callback, disk.replace_callback, disk.flush_callback,
                                 c.byref(Time(redo, 700)) if redo else None, c.byref(writer))
        assert status == expected and bool(writer) == (status == OK), ("open writer", status, expected)
        try:
            yield volume, writer
        finally:
            dll.f2_writer_close(writer)
    assert not disk.misplaced, ("wrote to blocks in use", disk.misplaced[:4])


def write(dll, writer, ino, offset, data, expected=OK, now=NOW):
    done = c.c_uint32(0xFFFFFFFF)
    status = dll.f2_write(writer, ino, offset, bytes(data), len(data), c.byref(Time(now, 700)), c.byref(done))
    assert status == expected, ("write", ino, offset, len(data), status)
    assert done.value == len(data) if status == OK else done.value <= len(data)
    return done.value


def resize(dll, writer, ino, size, expected=OK, now=NOW):
    status = dll.f2_resize(writer, ino, size, c.byref(Time(now, 700)))
    assert status == expected, ("resize", ino, size, status)


def create(dll, writer, parent, name, mode=0o100644, expected=OK, now=NOW, uid=1000, gid=100, entries=b""):
    ino = c.c_uint32(0xFFFFFFFF)
    status = dll.f2_create(writer, parent, name, len(name), c.byref(Owner(uid, gid, mode)), entries, len(entries),
                           c.byref(Time(now, 700)), c.byref(ino))
    assert status == expected and bool(ino.value) == (status == OK), ("create", parent, name, status, expected)
    return ino.value


def remove(dll, writer, parent, name, expected=OK, now=NOW):
    status = dll.f2_remove(writer, parent, name, len(name), c.byref(Time(now, 700)))
    assert status == expected, ("remove", parent, name, status, expected)


def link(dll, writer, ino, parent, name, expected=OK, now=NOW):
    status = dll.f2_link(writer, ino, parent, name, len(name), c.byref(Time(now, 700)))
    assert status == expected, ("link", ino, parent, name, status, expected)


def symlink(dll, writer, parent, name, target, expected=OK, now=NOW):
    status = dll.f2_make_symlink(writer, parent, name, len(name), target, len(target), c.byref(Time(now, 700)))
    assert status == expected, ("symlink", parent, name, len(target), status, expected)


def rename(dll, writer, parent, name, new_parent, new_name, replace=False, expected=OK, now=NOW):
    status = dll.f2_rename(writer, parent, name, len(name), new_parent, new_name, len(new_name), replace,
                           c.byref(Time(now, 700)))
    assert status == expected, ("rename", parent, name, new_parent, new_name, replace, status, expected)


def allocated(volume, node):
    """What is not a hole, in parts of up to 1 MiB. Some files span many GiB."""
    position, status = 0, END if node.size else OK
    buffer, done = (c.c_uint8 * min(node.size, 1 << 20))(), c.c_uint32()
    while status == END:
        ranges, used = ((c.c_uint64 * 2) * 64)(), c.c_uint32()
        status = volume.dll.f2_ranges(volume.handle, c.byref(node), position, node.size - position,
                                      ranges, len(ranges), c.byref(used), None)
        assert status in (OK, END) and used.value <= len(ranges), ("ranges", node.ino, status)
        for start, length in ranges[:used.value]:
            for at in range(start, start + length, 1 << 20):
                count = min(1 << 20, start + length - at)
                code = volume.dll.f2_read(volume.handle, c.byref(node), at, buffer, count, c.byref(done))
                assert code == OK and done.value == count, (node.ino, at, code)
                yield at, c.string_at(buffer, count)
            position = start + length


def digest(volume, node):
    result = hashlib.sha256(struct.pack("<Q", node.size))
    for at, data in allocated(volume, node):
        # Filling a hole with zeros does not change what the file holds.
        for i in range(0, len(data), BLOCK_SIZE):
            page = data[i:i + BLOCK_SIZE]
            if page != ZERO[:len(page)]:
                result.update(struct.pack("<Q", at + i) + page)
    return result.hexdigest()


def describe(volume, node):
    """Everything a commit may not change, without the block of the inode."""
    fields = tuple(getattr(node, name) for name in FIELD_NAMES)
    if node.kind != FILE or node.unsupported:
        return fields, None
    if node.verity:
        return fields, "verity"
    return fields, digest(volume, node)


def tree(volume):
    """All entries by path."""
    root = Node()
    volume.dll.root_node(volume.handle, c.byref(root))
    assert bytes(root) == bytes(volume.inode(3)), "copy of the root"
    result = {b"/": describe(volume, volume.inode(3))}
    pending = [(b"", volume.inode(3))]
    while pending:
        prefix, parent = pending.pop()
        cursor = c.c_uint64(0)
        while True:
            status, entry = volume.next_entry(parent, cursor)
            if status == END:
                break
            assert status == OK, ("directory", prefix, status)
            path = prefix + bytes(entry.name[:entry.length])
            assert path not in result
            node = volume.inode(entry.ino)
            result[path] = describe(volume, node)
            if node.kind == DIR and not node.unsupported:
                pending.append((path + b"/", node))
    return result


def read_tree(dll, disk):
    with opened(dll, disk.copy()) as volume:
        return volume.volume_info()[0][2], tree(volume)


def newest_pack(disk, version=None):
    """After a power cut the newest one may not be complete. Name another."""
    size, first = 1 << u32(disk.data, 1040), u32(disk.data, 1024 + 76)
    packs = {struct.unpack_from("<Q", head)[0]: (at, head) for at in (first, first + BLOCKS_PER_SEGMENT)
             for head in (disk.bytes_at(at * size, size),)}
    return packs[max(packs) if version is None else version]


class Geometry:
    """Where an inode keeps its addresses, read from the image alone."""

    def __init__(self, raw, features):
        self.nids = len(raw) - 44
        flags, words = raw[3], 0
        extra = struct.unpack_from("<H", raw, 360)[0] if flags & 0x20 else 0
        if features & 0x40:
            words = struct.unpack_from("<H", raw, 362)[0]
        elif flags & 5:
            words = 50
        self.start = 360 + extra
        self.slots = (self.nids - self.start) // 4 - words
        # Compressed files keep the pages of a cluster in one node.
        self.cluster = 1 << raw[393] if raw[1] & 0xF0 == 0x80 and u32(raw, 80) & 4 else 1
        self.slots -= self.slots % self.cluster
        self.direct = (len(raw) - 24) // 4
        self.direct -= self.direct % self.cluster
        self.inline = bool(flags & 6)
        self.capacity = 4 * self.slots - 4  # Of contents inside the inode.


def geometry(disk, node):
    """The same for a node that may be too new to be on the disk."""
    size, features = 1 << u32(disk.data, 1040), u32(disk.data, 1024 + 2180)
    raw = bytearray(disk.bytes_at(node.block * size, size) if node else size)
    if not node:
        raw[3] = 1 | (0x20 if features & 8 else 0)
        struct.pack_into("<HH", raw, 360, 36 if features & 8 else 0, 50 if features & 8 else 0)
    return Geometry(raw, features)


def name_hash(name):
    """TEA over 16 bytes at a time, as Linux does it for ext4 as well."""
    a, b = 0x67452301, 0xEFCDAB89
    for at in range(0, len(name), 16):
        left, part = (len(name) - at) & 0xFF, name[at:at + 16]
        # Each word starts with four copies of the length and shifts in its bytes.
        words = [int.from_bytes(bytes([left] * 4) + part[i:i + 4], "big") & 0xFFFFFFFF for i in range(0, 16, 4)]
        x, y, total = a, b, 0
        for _ in range(16):
            total = (total + 0x9E3779B9) & 0xFFFFFFFF
            x = (x + (((y << 4) + words[0]) ^ (y + total) ^ ((y >> 5) + words[1]))) & 0xFFFFFFFF
            y = (y + (((x << 4) + words[2]) ^ (x + total) ^ ((x >> 5) + words[3]))) & 0xFFFFFFFF
        a, b = (a + x) & 0xFFFFFFFF, (b + y) & 0xFFFFFFFF
    return a


class Usage:
    """Follow every address of the newest checkpoint and compare it with NAT,
    SIT, SSA and all counters, the way fsck does."""

    def __init__(self, disk, version=None):
        self.disk = disk
        word = lambda at: u32(disk.data, 1024 + at)
        self.size, self.main, self.features = 1 << word(16), word(92), word(2180)
        self.units, self.pointers = self.size // BLOCK_SIZE, (self.size - 24) // 4
        self.pack, self.head = pack, head = newest_pack(disk, version)
        assert word(1664) == 0 and not u32(head, 132) & 0x400, "fixture with another bitmap layout"
        assert u32(head, 132) == (0x841 if disk.lost else 0x41), ("flags", hex(u32(head, 132)))
        self.quota_files = [word(2745 + 4 * i) if self.features & 0x80 else 0 for i in range(3)]
        self.quota_pages, self.quota_places = {ino: {} for ino in self.quota_files if ino}, {}
        self.current = {u32(head, base + 4 * i): 3 * node + i for node, base in enumerate((84, 36)) for i in range(3)}
        assert len(self.current) == 6
        self.summaries = {}
        self.read_sit(word(80), word(68))
        self.ssa = word(88)
        for log in (0, 2):  # The NAT and SIT journals.
            assert not any(self.summary_block(log)[self.summary_size() // 8 * 7:-5]), "journal"
        self.read_nat(word(84))
        self.blocks, self.data, self.reserved, self.marks = {}, {}, 0, 0
        self.owners = {}  # The file and the page of each data block.
        self.inodes, self.names, self.folders = {}, {}, {}
        for nid, (_, ino, _) in sorted(self.nat.items()):
            if nid == ino:
                self.blocks[ino] = self.follow_inode(ino)
        assert len(self.inodes) == u32(head, 148), "number of inodes"
        self.check_links()
        assert not self.unseen, ("nodes without a parent", sorted(self.unseen)[:5])
        assert not self.unused, ("blocks without an owner", sorted(self.unused)[:5])
        self.valid = struct.unpack_from("<Q", head, 16)[0]
        total = len(self.nat) + self.data_blocks + self.reserved + self.marks
        assert total == self.valid, (total, self.valid)
        self.quotas = [self.read_quotas(kind, ino) if ino else {} for kind, ino in enumerate(self.quota_files)]
        live = {at * self.units + i for at in self.live for i in range(self.units)}
        disk.live = live | set(range(pack * self.units, (pack + u32(head, 136)) * self.units))

    def read_block(self, at):
        return self.disk.bytes_at(at * self.size, self.size)

    def read_sit(self, table, segments):
        head, per_block, free = self.head, self.size // 74, 0
        half, self.live, self.unused, nodes = u32(head, 156) * 8, set(), set(), 0
        self.kinds, self.empty = {}, set()
        for segment in range(segments):
            index, slot = divmod(segment, per_block)
            second = bool(head[192 + index // 8] & 0x80 >> index % 8)
            record = self.disk.bytes_at((table + index + (half if second else 0)) * self.size + slot * 74, 74)
            encoded = struct.unpack_from("<H", record)[0]
            valid, kind = encoded & 0x3FF, encoded >> 10
            self.kinds[segment] = kind
            assert valid == sum(byte.bit_count() for byte in record[2:66]), segment
            used = {self.main + segment * BLOCKS_PER_SEGMENT + bit for bit in range(BLOCKS_PER_SEGMENT if valid else 0)
                    if record[2 + bit // 8] & 0x80 >> bit % 8}
            self.live |= used
            if kind < 3:
                self.unused |= used
            nodes += valid * (kind >= 3)
            assert not valid or self.current.get(segment, kind) == kind, segment
            if not valid and segment not in self.current:
                self.empty.add(segment)
                free += 1
        self.data_blocks = len(self.unused)
        assert free == u32(head, 32) and nodes == u32(head, 144), (free, nodes)
        self.free = free

    def summary_size(self):
        return BLOCK_SIZE if self.features & 0x10000 else self.size

    def summary_block(self, log):
        return self.read_block(self.pack + 1 + log)[:self.summary_size()]

    def summary(self, segment):
        if segment not in self.summaries:
            if segment in self.current:
                raw = self.summary_block(self.current[segment])
            else:
                count = self.size // self.summary_size()
                at = (self.ssa + segment // count) * self.size + segment % count * self.summary_size()
                raw = self.disk.bytes_at(at, self.summary_size())
            self.summaries[segment] = raw
        return self.summaries[segment]

    def read_nat(self, table):
        head, per_block, self.nat, self.versions = self.head, self.size // 9, {}, {}
        start = 192 + u32(head, 156)
        for index in range(u32(head, 160) * 8):
            second = bool(head[start + index // 8] & 0x80 >> index % 8)
            raw = self.read_block(table + index // 512 * 1024 + index % 512 + (512 if second else 0))
            if not raw.strip(b"\0"):
                continue
            for i in range(per_block):
                version, ino, at = struct.unpack_from("<BII", raw, i * 9)
                nid = index * per_block + i
                self.versions[nid] = version  # It outlives the node.
                if at > 1 and nid > 2:  # test_node_numbers fills the table with ones.
                    self.nat[nid] = version, ino, at
        assert len(self.nat) == u32(head, 144)
        self.unseen = set(self.nat)

    def node(self, nid, ino, offset, kind=None):
        version, owner, at = self.nat[nid]
        self.unseen.remove(nid)
        raw = self.read_block(at)
        assert at in self.live and at not in self.unused, ("node block", nid)
        assert owner == ino and struct.unpack_from("<II", raw, self.size - 24) == (nid, ino), ("owner", nid)
        assert u32(raw, self.size - 16) >> 3 == offset, ("node offset", nid)
        segment, slot = divmod(at - self.main, BLOCKS_PER_SEGMENT)
        assert self.summary(segment)[-5] == 1 and u32(self.summary(segment), slot * 7) == nid
        # Hot for directories, warm for files, cold for nodes that point to
        # nodes. sload.f2fs does not follow this. Only the engine leaves the
        # checkpoint version of a node at zero.
        kind = kind or 3 + (raw[self.size - 16] & 1)
        assert any(raw[self.size - 12:self.size - 4]) or self.disk.mixed or kind == self.kinds[segment], \
            ("node log", nid, kind)
        return raw

    def count_data(self, raw, start, count, nid, ino, page):
        """Returns how many blocks these addresses count for."""
        result = 0
        cluster, saved = self.place.cluster, u32(self.inodes[ino], 384)
        for slot, at in enumerate(struct.unpack_from(f"<{count}I", raw, start)):
            if slot % cluster == 0:
                packed = at == COMPRESSED
            if not at:
                continue
            if at == COMPRESSED:
                assert cluster > 1 and slot % cluster == 0, ("marker", nid, slot)
                self.saved += cluster
                # Linux can give the saved blocks back. The marker goes with them.
                self.marks += bool(saved)
                result += bool(saved)
                continue
            result += 1
            self.saved -= packed and at != RESERVED
            if at == RESERVED:
                self.reserved += 1
                continue
            assert at in self.unused, ("data block", nid, slot, at)
            first, start, count = self.hint
            if at in range(start, start + count) or page + slot in range(first, first + count):
                assert at - start == page + slot - first, ("largest mapping", ino, page + slot, at, self.hint)
            self.unused.remove(at)
            self.data[ino] += 1
            self.owners[at] = ino, page + slot
            if ino in self.quota_pages:
                self.quota_pages[ino][page + slot] = at
            if not self.cold:
                self.read_folder(ino, page + slot, self.read_block(at))
            segment, bit = divmod(at - self.main, BLOCKS_PER_SEGMENT)
            entry = struct.unpack_from("<IBH", self.summary(segment), bit * 7)
            assert entry == (nid, self.nat[nid][0], slot) and self.summary(segment)[-5] == 0, ("reverse mapping", at)
        return result

    def follow(self, nid, ino, offset, level, page):
        raw = self.node(nid, ino, offset, 5 if level else None)
        assert raw[self.size - 16] & 1 == self.cold, ("node of a directory", nid)
        if not level:
            return 1 + self.count_data(raw, 0, self.pointers, nid, ino, page)
        width, pages = self.pointers + 1 if level == 2 else 1, self.place.direct * self.pointers ** (level - 1)
        return 1 + sum(self.follow(child, ino, offset + 1 + i * width, level - 1, page + i * pages)
                       for i, child in enumerate(struct.unpack_from(f"<{self.pointers}I", raw)) if child)

    def follow_inode(self, ino):
        raw = self.node(ino, ino, 0)
        place, blocks = Geometry(raw, self.features), 1
        self.place, self.saved = place, 0
        # The quota files of mkfs.f2fs and fsck.f2fs are not marked as files.
        self.data[ino], self.cold = 0, raw[self.size - 16] & 1 or ino in self.quota_pages
        self.hint = struct.unpack_from("<III", raw, 348)
        assert self.cold == (raw[1] & 0xF0 != 0x40), ("inode in the wrong log", ino)
        self.inodes[ino] = raw
        if not self.cold:
            self.folders[ino] = {}
            if place.inline:
                self.read_folder(ino, 0, raw[place.start + 4:place.start + 4 + place.capacity])
        if struct.unpack_from("<H", raw)[0] & 0xF000 not in (0x4000, 0x8000, 0xA000):
            return blocks  # A device number, not addresses.
        if not place.inline:
            blocks += self.count_data(raw, place.start, place.slots, ino, ino, 0)
        n, page = self.pointers, place.slots
        for i, (offset, level) in enumerate(((1, 0), (2, 0), (3, 1), (4 + n, 1), (5 + 2 * n, 2))):
            child = u32(raw, place.nids + 4 * i)
            blocks += self.follow(child, ino, offset, level, page) if child else 0
            page += place.direct * n ** level
        if u32(raw, 76):
            self.node(u32(raw, 76), ino, XATTR_NODE)
            blocks += 1
        assert struct.unpack_from("<Q", raw, 24)[0] == blocks, ("i_blocks", ino, blocks)
        assert place.cluster == 1 or struct.unpack_from("<Q", raw, 384)[0] in (0, self.saved), ("saved blocks", ino)
        return blocks

    def read_folder(self, ino, page, raw):
        """Every name must be where its hash says and stand for an inode."""
        inode, folder = self.inodes[ino], self.folders[ino]
        inside = len(raw) != self.size
        slots = len(raw) * 8 // (19 * 8 + 1)
        names = len(raw) - 8 * slots
        records, depth, bias = names - 11 * slots, u32(inode, 72), inode[347]
        assert inside or (page + 1) * self.size <= struct.unpack_from("<Q", inode, 16)[0], ("folder size", ino)
        level = first = 0
        while not inside:
            buckets = 1 << min(level + bias, 30)
            width = (2 if level < 31 else 4) * buckets
            if page < first + width:
                break
            first, level = first + width, level + 1
        assert inside or level < depth, ("folder depth", ino, page, depth)
        used = [bool(raw[i // 8] >> i % 8 & 1) for i in range(slots)]
        slot = count = 0
        while slot < slots:
            if not used[slot]:
                slot += 1
                continue
            code, child, length, kind = struct.unpack_from("<IIHB", raw, records + 11 * slot)
            name = raw[names + 8 * slot:names + 8 * slot + length]
            last = slot + (length + 7) // 8
            assert 0 < length < 256 and last <= slots and all(used[slot:last]), ("slots", ino, page, slot)
            assert name not in folder, ("two names", ino, name)
            folder[name] = child, kind
            if name in (b".", b".."):
                assert code == 0 and page == 0 and slot == len(name) - 1, ("dots", ino)
            else:
                assert code == name_hash(fold(name) if u32(inode, 80) & 0x40000000 else name), ("hash", ino, name)
                assert inside or (page - first) // (2 if level < 31 else 4) == code % buckets, ("bucket", ino, name)
                self.names.setdefault(child, []).append((ino, name))
            slot, count = last, count + 1
        assert inside or count, ("empty block", ino, page)

    def check_links(self):
        kinds = {0x1: 5, 0x2: 3, 0x4: 2, 0x6: 4, 0x8: 1, 0xA: 7, 0xC: 6}
        for ino, raw in self.inodes.items():
            links, places = u32(raw, 12), self.names.pop(ino, [])
            if ino in self.quota_pages:
                assert links == 1 and not places, ("a hidden file", ino)
                continue
            for parent, name in places:
                assert self.folders[parent][name][1] == kinds[raw[1] >> 4], ("type", ino, name)
            assert places or ino == 3, ("no name, and no list of orphans", ino)
            if ino in self.folders:
                assert len(places) == (ino != 3), ("names of a folder", ino, places)
                folder = self.folders[ino]
                below = sum(kind == 2 for name, (_, kind) in folder.items() if name not in (b".", b".."))
                parent = places[0][0] if places else ino
                assert folder[b"."] == (ino, 2) and folder[b".."] == (parent, 2), ("dots", ino)
                assert links == 2 + below, ("links of a folder", ino, links, below)
            assert len(places) == links or ino in self.folders, ("links", ino, links, places)
            # The way back, which Linux needs when it recovers an fsync.
            if places and (len(places) == 1 and not raw[2] & 2 or ino in self.folders):
                parent, name = places[0]
                assert u32(raw, 84) == parent, ("parent", ino, name)
                assert raw[2] & 2 or raw[92:92 + u32(raw, 88)] == name, ("own name", ino, name)
        assert not self.names, ("names without an inode", list(self.names.items())[:3])

    def read_quotas(self, kind, ino):
        """All entries by number, with their eight values: a hard and a soft
        limit and the number of inodes, the same for space, and two times."""
        length = struct.unpack_from("<Q", self.inodes[ino], 16)[0]
        raw = b"".join(self.read_block(self.quota_pages[ino][page]) if page in self.quota_pages[ino] else bytes(self.size)
                       for page in range(-(-length // self.size)))[:length]
        magic, version, _, _, _, blocks = struct.unpack_from("<6I", raw)
        entries, below, at = {}, [(1, 0, 0)], lambda place: self.quota_pages[ino][place // self.size] * self.size + place % self.size
        if self.disk.lost:  # Nobody knows what is in it.
            return entries
        assert (magic, version) == ((0xD9C01F11, 0xD9C01927, 0xD9C03F14)[kind], 1) and blocks * 1024 == length
        while below:
            block, level, prefix = below.pop()
            assert 0 < block < blocks, ("quota block", kind, block)
            if level < 4:
                below += [(child, level + 1, prefix << 8 | i)
                          for i, child in enumerate(struct.unpack_from("<256I", raw, block * 1024)) if child]
                continue
            places = [block * 1024 + 16 + 72 * i for i in range(14)]
            place = [p for p in places if any(raw[p:p + 72]) and u32(raw, p) == prefix]
            assert len(place) == 1, ("quota entry", kind, prefix)
            entries[prefix] = list(struct.unpack_from("<8Q", raw, place[0] + 8))
            self.quota_places[kind, prefix] = at(place[0])
        inodes, space = Counter(), Counter()
        for number, inode in self.inodes.items():
            if number not in self.quota_pages:
                project = u32(inode, 364) if inode[3] & 0x20 and struct.unpack_from("<H", inode, 360)[0] >= 8 else 0
                owner = (u32(inode, 4), u32(inode, 8), project)[kind]
                inodes[owner] += 1
                space[owner] += (struct.unpack_from("<Q", inode, 24)[0] - 1) * self.size
        used = {number: (inodes[number], space[number]) for number in inodes}
        stored = {number: (values[2], values[5]) for number, values in entries.items()}
        assert used.items() <= stored.items(), ("quotas", kind, used.items() - stored.items())
        assert not any(any(stored[number]) for number in stored.keys() - used.keys()), ("quotas of nobody", kind)
        return entries

    def room(self, log):
        """What a log can still take without another segment."""
        segment = next(s for s, i in self.current.items() if i == log)
        head, first = self.head, self.main + segment * BLOCKS_PER_SEGMENT
        start = struct.unpack_from("<H", head, (116 if log < 3 else 68) + log % 3 * 2)[0]
        assert first + start not in self.live and start < BLOCKS_PER_SEGMENT, ("next block", log)
        return sum(at not in self.live for at in range(first + start, first + BLOCKS_PER_SEGMENT))

    def slack(self, nodes):
        """Free blocks between those in use, away from the logs."""
        used = Counter((at - self.main) // BLOCKS_PER_SEGMENT for at in self.live)
        return sum(BLOCKS_PER_SEGMENT - count for segment, count in used.items()
                   if segment not in self.current and (self.kinds[segment] >= 3) == nodes)


def commit(dll, disk, writer):
    """Later writes must stay away from the blocks in use now. In an image
    from Linux some of them are in a journal, so tests commit once first."""
    assert dll.f2_commit(writer) == OK
    usage = Usage(disk)
    discard(dll, disk, writer, usage)
    return usage


def discard(dll, disk, writer, usage):
    """Nothing may depend on the segments that the disk is told to forget.
    They include all that the last commit still used, but no more."""
    units, base = BLOCKS_PER_SEGMENT * usage.units, usage.main * usage.units
    first, freed, most = c.c_uint64(), set(), (1, 3, 1000)[usage.valid % 3]
    while count := dll.f2_take_stale(writer, most * units + 5, c.byref(first)):
        start, rest = divmod(first.value - base, units)
        assert not rest and not count % units and count <= most * units, (first.value, count)
        segments = set(range(start, start + count // units))
        assert not segments & freed and segments <= usage.empty, ("not free", start, count)
        freed |= segments
        disk.modified |= dict.fromkeys(range(first.value, first.value + count), DISCARDED)
        if disk.log is not None:  # A few of them are enough for the power cuts.
            disk.log += [(block, DISCARDED) for block in range(first.value, first.value + count, 61)]
    known, filled = disk.filled
    assert known != writer.value or usage.empty & filled <= freed, "a free segment that nobody named"
    disk.filled = writer.value, set(usage.kinds) - usage.empty
    return freed


def claim_reserve(disk, change, share=None):
    """The same volume with another number of reserved segments, and maybe
    more blocks for the user."""
    def claim(head, size):
        struct.pack_into("<I", head, 24, change(u32(head, 32), size))  # From the free ones.
        if share:
            struct.pack_into("<Q", head, 8, share)
    return change_checkpoint(disk, claim)


def change_checkpoint(disk, change):
    data = bytearray(disk.flat().data)
    size, (pack, head) = 1 << u32(data, 1040), newest_pack(disk)
    head, end = bytearray(head), u32(head, 164)
    change(head, size)
    struct.pack_into("<I", head, end, crc32(head[end + 4:], crc32(head[:end])))
    for at in (pack, pack + u32(head, 136) - 1):
        data[at * size:(at + 1) * size] = head
    return bytes(data)


def worn(name):
    """An image after a lot of use. There are free blocks between used ones
    everywhere, but no free segments above the reserve. For that, the
    checkpoint claims that the reserve is larger. Volumes with large blocks
    have few segments with nodes, so the logs for them get two more."""
    disk, rng = Disk(load(name)), random.Random(name)
    disk.log, names = None, []
    with writing(library, disk) as (volume, writer):
        if b"reserved.bin" in tree(volume):  # It takes most of the user's blocks.
            remove(library, writer, 3, b"reserved.bin")
        folder = create(library, writer, 3, b"worn", 0o40755)
        for step in range(8):
            for i in range(250):
                names.append(b"%d-%d" % (step, i))
                ino = create(library, writer, folder, names[-1])
                write(library, writer, ino, 0, rng.randbytes(rng.choice((20, 3000, 5000, 20000, 60000))))
            assert library.f2_commit(writer) == OK
            rng.shuffle(names)
            while len(names) > 20 * (step + 1):
                remove(library, writer, folder, names.pop())
            assert library.f2_commit(writer) == OK
    return claim_reserve(disk, lambda free, size: free - 2 * (size > BLOCK_SIZE))


def plus(name):
    """An image that has no plain file of many blocks gets one."""
    disk = Disk(load(name))
    with writing(library, disk) as (_, writer):
        write(library, writer, create(library, writer, 3, b"plain"), 0, random.Random(name).randbytes(300 << 10))
        assert library.f2_commit(writer) == OK
    return disk.flat().data


def synced(name):
    """The same volume without what Linux saved after its last checkpoint."""
    disk = Disk(load(name))
    size, head = 1 << u32(disk.data, 1040), newest_pack(disk)[1]
    block = u32(disk.data, 1024 + 92) + u32(head, 40) * BLOCKS_PER_SEGMENT + struct.unpack_from("<H", head, 70)[0]
    data = bytearray(disk.data)
    data[block * size:(block + 1) * size] = bytes(size)
    return bytes(data)


def test_empty_commit(dll, name):
    """A new checkpoint without a change, twice, so both packs are used."""
    disk = Disk(load(name))
    version, before = read_tree(dll, disk)
    with writing(dll, disk) as (volume, writer):
        for step in (1, 2):
            commit(dll, disk, writer)
            assert read_tree(dll, disk) == (version + step, before)
        assert volume.volume_info()[0][2] == version + 2 and tree(volume) == before
    assert disk.log.count(None) == 4 and disk.log[-1] is None


def saved(volume):
    """What a mount shows of a volume, with all attributes. Folders that get
    their new names now have another time and maybe another size."""
    result = {}
    for path, (fields, data) in tree(volume).items():
        info = dict(zip(FIELD_NAMES, fields))
        info.pop("sparse")  # Not known for sure before the levels in between exist.
        if info["kind"] == DIR:
            for field in ("mtime", "ctime", "size", "inline_data", "data_start", "addresses"):
                info.pop(field)
            if not volume.volume_info()[0][1] & 0x100:  # No creation times, so this is another ctime.
                info.pop("birth")
        known = info["kind"] in (DIR, FILE) and not info["unsupported"]
        result[path] = info, data, attributes(volume, info["ino"]) if known else None
    return result


def check_redo(dll, disk, before):
    """The volume is clean and takes changes, for one that Linux left behind."""
    with opened(dll, disk.copy()) as volume:
        assert not dll.f2_volume_dirty(volume.handle) and saved(volume) == before
    usage = Usage(disk)
    with writing(dll, disk) as (volume, writer):
        model, rng = Tree(volume), random.Random(5)
        commit(dll, disk, writer)
        for step in range(2):
            random_names(dll, writer, model, rng, 30, NOW + step)
            random_changes(dll, writer, disk, model, rng, 10, NOW + step)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
    return usage


def test_redo(dll, name):
    """What Linux had saved before it stopped becomes a checkpoint."""
    disk = Disk(load(name), mixed=True)
    with opened(dll, disk) as volume:
        before, version = saved(volume), volume.volume_info()[0][2]
        assert dll.f2_volume_dirty(volume.handle)
    with writing(dll, disk, UNSUPPORTED):
        assert not disk.log
    with writing(dll, disk, redo=NOW) as (volume, writer):
        assert not dll.f2_volume_dirty(volume.handle) and not dll.f2_is_changed(writer, 0)
        assert saved(volume) == before and volume.volume_info()[0][2] == version + 1
    check_redo(dll, disk, before)
    return len(before)


def test_redo_cut(dll, name):
    """A power cut in between leaves the volume as Linux did, or finished."""
    base, rng, checked = load(name), random.Random(name), 0
    disk = Disk(base, mixed=True)
    with writing(dll, disk, redo=NOW) as (volume, _):
        before, version = saved(volume), volume.volume_info()[0][2]
    assert disk.log[-1] is None and disk.log.count(None) == 2
    first = disk.log.index(None)
    epochs = disk.log[:first], disk.log[first + 1:-1]

    def check(modified, again=False):
        nonlocal checked
        checked += 1
        cut = Disk(base, modified, True)
        with opened(dll, cut) as volume:
            now = volume.volume_info()[0][2]
            assert saved(volume) == before and now in (version - 1, version), now
            assert bool(dll.f2_volume_dirty(volume.handle)) == (now < version)
        if now < version and again:
            with writing(dll, cut, redo=NOW) as (volume, _):
                assert saved(volume) == before
            Usage(cut)
        return now

    seen = set()
    for number, epoch in enumerate(epochs):
        done = dict(epochs[0]) if number else {}
        for count in {0, len(epoch), *(rng.randrange(len(epoch) + 1) for _ in range(12))}:
            seen.add(check(done | dict(epoch[:count]), count % 3 == 0))
        for i in range(12):
            chance = rng.choice((0.2, 0.5, 0.9))
            seen.add(check(done | dict(item for item in epoch if rng.random() < chance), i % 3 == 0))
    assert seen == {version - 1, version}
    return checked


def test_redo_refused(dll, name):
    """Something is wrong with the log that reading does not show."""
    base, latest = load(name), {}
    size = 1 << u32(base, 1040)
    log = records(base, size)
    for at, nid, ino, _ in log:
        if nid == ino:
            latest[ino] = at
    first, last = log[0][2], log[-1][2]
    assert first != last

    def check(disk, status, change=lambda: None):
        with opened(dll, disk) as volume:
            before, writer = saved(volume), c.c_void_p()
            change()
            assert dll.open_writer(volume.handle, disk.write_callback, disk.replace_callback, disk.flush_callback, c.byref(Time(NOW, 0)),
                                   c.byref(writer)) == status
            assert bool(writer) == (status == OK) and (status == OK or None not in disk.log)
            dll.f2_writer_close(writer)
            change()
            assert saved(volume) == before

    # The inode counts other blocks than the log shows. Only the last fsync can
    # be unfinished and miss some.
    for ino, more, status in ((first, 1, UNSUPPORTED), (first, -1, UNSUPPORTED), (last, -1, UNSUPPORTED), (last, 1, OK)):
        disk, blocks = Disk(base, mixed=True), struct.unpack_from("<Q", base, latest[ino] * size + 24)[0] + more
        if not blocks:
            continue  # The mount refuses that already.
        rewrite_inode(disk, Node(block=latest[ino]), lambda raw: struct.pack_into("<Q", raw, 24, blocks), size)
        check(disk, status)
        if status == OK:
            Usage(disk)
    # A node of the log is another one than at the mount.
    disk = Disk(base, mixed=True)
    leaf = [at for at, nid, ino, _ in log if nid != ino][-1]
    check(disk, BAD, lambda: disk.flip((leaf + 1) * size - 4))


def test_redo_errors(dll, name):
    """After a failed request, the volume still shows the same for reading."""
    base = load(name)
    with opened(dll, Disk(base)) as volume:
        before = saved(volume)
    fail, failed = 0, 0
    while True:
        disk = Disk(base, mixed=True)
        with opened(dll, disk) as volume:
            writer = c.c_void_p()
            disk.fail_after = fail
            status = dll.open_writer(volume.handle, disk.write_callback, disk.replace_callback, disk.flush_callback, c.byref(Time(NOW, 0)),
                                     c.byref(writer))
            disk.fail_after = None
            assert status in (OK, IO) and bool(writer) == (status == OK), status
            assert saved(volume) == before
            dll.f2_writer_close(writer)
        if status == OK:
            break
        failed += 1
        with writing(dll, disk, redo=NOW) as (volume, _):
            assert saved(volume) == before
        fail += 1 + fail // 40
    assert failed > 20, failed
    return failed


def test_refused(dll, name):
    """No SSA to update, or a pending replay that nobody has allowed."""
    disk = Disk(load(name))
    with writing(dll, disk, UNSUPPORTED):
        pass
    assert not disk.log


class Contents:
    """The expected contents of one file: 4 KiB pages, missing ones are zero."""

    def __init__(self, volume=None, node=None):
        """Without a node, the contents of a new file."""
        self.size, self.pages, self.inline = node.size if node else 0, {}, bool(not node or node.inline_data)
        for at, data in allocated(volume, node) if node else ():
            for i in range(0, len(data), BLOCK_SIZE):
                self.pages[(at + i) // BLOCK_SIZE] = data[i:i + BLOCK_SIZE].ljust(BLOCK_SIZE, b"\0")

    def write(self, offset, data):
        end = offset + len(data)
        for at in range(offset // BLOCK_SIZE, (end - 1) // BLOCK_SIZE + 1):
            start, page = at * BLOCK_SIZE, bytearray(self.pages.get(at, ZERO))
            first, last = max(offset, start), min(end, start + BLOCK_SIZE)
            page[first - start:last - start] = data[first - offset:last - offset]
            self.pages[at] = bytes(page)
        self.size = max(self.size, end)

    def resize(self, size):
        last, rest = divmod(size, BLOCK_SIZE)
        if size < self.size:
            self.pages = {at: page for at, page in self.pages.items() if at < last or at == last and rest}
            if last in self.pages:
                self.pages[last] = self.pages[last][:rest].ljust(BLOCK_SIZE, b"\0")
        self.size = size

    def check(self, volume, node):
        assert node.size == self.size, ("size", node.ino, node.size, self.size)
        left = dict(self.pages)
        for at, data in allocated(volume, node):
            count = -(-len(data) // BLOCK_SIZE)
            expected = b"".join(left.pop(at // BLOCK_SIZE + i, ZERO) for i in range(count))
            assert data == expected[:len(data)], ("contents", node.ino, at)
        assert all(page == ZERO for page in left.values()), ("missing", node.ino)


class Model:
    """The expected files, kept apart from the engine."""

    def __init__(self, volume):
        self.tree = tree(volume)
        self.files, self.refused = {}, []
        self.replaced = set()  # These have new contents, but all else is as it was.
        seen = set()
        for fields, _ in self.tree.values():
            node = volume.inode(dict(zip(FIELD_NAMES, fields))["ino"])
            if node.kind != FILE or node.ino in seen:
                continue
            seen.add(node.ino)
            # The engine leaves those alone whose saved blocks were released.
            if node.unsupported or node.verity or node.cluster_pages and self.released(volume.image, node):
                self.refused.append(node)
            else:
                self.files[node.ino] = [node, Contents(volume, node), None]

    @staticmethod
    def released(disk, node):
        size = 1 << u32(disk.data, 1040)
        return disk.bytes_at(node.block * size, size)[3] & 0x80

    def write(self, ino, offset, data, now=NOW):
        if data:
            self.files[ino][1].write(offset, data)
            self.files[ino][2] = now

    def resize(self, ino, size, now=NOW):
        self.files[ino][1].resize(size)
        self.files[ino][2] = now

    def check(self, volume):
        after = tree(volume)
        assert after.keys() == self.tree.keys()
        for path, (fields, data) in self.tree.items():
            new_fields, new_data = after[path]
            old, new = dict(zip(FIELD_NAMES, fields)), dict(zip(FIELD_NAMES, new_fields))
            _, contents, now = self.files.get(old["ino"], (None, None, None))
            if now is None and old["ino"] not in self.replaced:
                assert (new_fields, new_data) == (fields, data), path
                continue
            contents.check(volume, volume.inode(old["ino"]))
            if now is None:
                assert new_fields == fields, path
                continue
            assert new["mtime"] == new["ctime"] == now * 10_000_000 + 7, (path, new["mtime"], now)
            changing = {"size", "mtime", "ctime", "sparse"}
            if not new["inline_data"]:  # The addresses start one word earlier.
                changing |= {"inline_data", "data_start", "addresses"}
            if old["birth"] == old["ctime"]:  # Shown when the inode has no creation time.
                changing.add("birth")
            assert all(new[k] == old[k] for k in new if k not in changing), path
            assert new["inline_data"] <= old["inline_data"], path


class Tree(Model):
    """The same with names that come, go and move."""

    def __init__(self, volume):
        super().__init__(volume)
        self.creation_times = bool(volume.volume_info()[0][1] & 0x100)
        self.info, self.loose, self.digests = {}, {}, {}
        self.folders, self.targets, self.attributes = {3: {}}, {}, {}
        self.projects, paths = {}, {b"": 3}
        for path, (fields, data) in sorted(self.tree.items(), key=lambda item: item[0].count(b"/")):
            info = dict(zip(FIELD_NAMES, fields))
            ino = info["ino"]
            self.info[ino], self.digests[ino] = info, data
            self.loose[ino] = set()
            raw = volume.image.bytes_at(volume.inode(ino).block * (1 << u32(volume.image.data, 1040)), 384)
            self.projects[ino] = (u32(raw, 364), bool(u32(raw, 80) & 0x20000000)) if raw[3] & 0x20 else (0, False)
            if path == b"/":
                continue
            parent, _, name = path.rpartition(b"/")
            self.folders[paths[parent]][name] = ino
            if info["kind"] == DIR:
                paths[path] = ino
                self.folders[ino] = {}

    def lookup(self, parent, name):
        """The name as it is stored, or None."""
        if not self.info[parent]["casefold"]:
            return name if name in self.folders[parent] else None
        return next((n for n in self.folders[parent] if fold(n) == fold(name)), None)

    def foreign(self, folder, ino):
        """Some folders only take what belongs to their project."""
        project, only = self.projects[folder]
        return only and self.projects[ino][0] != project

    def touch(self, ino, now, fields=("mtime", "ctime")):
        for field in fields:
            self.info[ino][field] = now * 10_000_000 + 7
        if ino in self.folders:
            self.loose[ino] |= {"size", "inline_data", "data_start", "addresses"}
        if not self.creation_times:
            self.loose[ino].add("birth")  # The time of the last change is shown instead.

    def write(self, ino, offset, data, now=NOW):
        super().write(ino, offset, data, now)
        if data:
            self.touch(ino, now)

    def resize(self, ino, size, now=NOW):
        super().resize(ino, size, now)
        self.touch(ino, now)

    def create(self, parent, name, ino, mode, now, uid=1000, gid=100, entries=b""):
        above = self.info[parent]
        if above["mode"] & 0o2000:
            gid = above["gid"]
            mode |= 0o2000 if mode & 0xF000 == 0x4000 else 0
        folder = mode & 0xF000 == 0x4000
        self.info[ino] = dict(ino=ino, kind=DIR if folder else FILE, mode=mode, uid=uid, gid=gid, xattr_nid=0,
                              xattr_words=50, atime=now * 10_000_000 + 7, birth=now * 10_000_000 + 7,
                              casefold=above["casefold"] if folder else 0, unsupported=0, verity=0, cluster_pages=0)
        self.loose[ino], self.attributes[ino] = {"xattr_nid"}, entries
        project, passed_on = self.projects[parent]
        self.projects[ino] = (project, folder) if passed_on else (0, False)
        self.touch(ino, now)
        self.touch(parent, now)
        self.folders[parent][name] = ino
        if folder:
            self.folders[ino] = {}
        else:
            self.files[ino] = [None, Contents(), now]

    def names(self, ino):
        return sum(ino == child for folder in self.folders.values() for child in folder.values())

    def forget(self, ino, now):
        """One name less."""
        if self.names(ino):
            self.touch(ino, now, ("ctime",))
            return
        for known in (self.info, self.folders, self.files, self.targets, self.attributes, self.projects):
            known.pop(ino, None)

    def remove(self, parent, name, now=NOW):
        ino = self.folders[parent].pop(self.lookup(parent, name))
        self.touch(parent, now)
        self.forget(ino, now)

    def below(self, ino, top):
        """Whether a folder is another one or somewhere in it."""
        while ino not in (top, 3):
            ino = next(parent for parent, folder in self.folders.items() if ino in folder.values())
        return ino == top

    def removable(self, ino):
        if ino in self.folders:
            return NOT_EMPTY if self.folders[ino] else OK
        return OK

    def link(self, ino, parent, name, now=NOW):
        """Returns the expected status and changes the tree if it is OK."""
        if ino in self.folders or self.foreign(parent, ino):
            return UNSUPPORTED
        if self.lookup(parent, name) is not None:
            return EXISTS
        self.folders[parent][name] = ino
        self.touch(parent, now)
        self.touch(ino, now, ("ctime",))
        return OK

    def symlink(self, parent, name, target, now=NOW):
        """An empty file or folder becomes a link."""
        ino = self.folders[parent][name]
        self.folders.pop(ino, None)
        self.files.pop(ino, None)
        self.info[ino].update(kind=SYMLINK, mode=0o120777, casefold=0)
        self.targets[ino] = target
        self.touch(parent, now)
        self.touch(ino, now)
        self.loose[ino] |= {"size", "inline_data", "data_start", "addresses"}

    def rename(self, parent, name, new_parent, new_name, replace, now=NOW):
        """Returns the expected status and changes the tree if it is OK."""
        old = self.lookup(parent, name)
        if old is None:
            return END
        ino, there = self.folders[parent][old], self.lookup(new_parent, new_name)
        if ino in self.folders and self.below(new_parent, ino) or self.foreign(new_parent, ino):
            return UNSUPPORTED
        taken = self.folders[new_parent].get(there)
        if there is not None and taken == ino and (parent, old) != (new_parent, there) or \
                (parent, old) == (new_parent, new_name):
            return OK  # Two names of one file, or no change.
        if there is not None and taken != ino:
            if not replace or (taken in self.folders) != (ino in self.folders):
                return EXISTS
            if (status := self.removable(taken)) != OK:
                return status
            new_name = there
        del self.folders[parent][old]
        self.folders[new_parent][new_name] = ino
        if taken not in (None, ino):
            self.forget(taken, now)
        self.touch(parent, now)
        self.touch(new_parent, now)
        self.touch(ino, now, ("ctime",))
        return OK

    def check(self, volume):
        root = Node()
        volume.dll.root_node(volume.handle, c.byref(root))
        assert bytes(root) == bytes(volume.inode(3)), "copy of the root"
        pending, seen = [3], set()
        while pending:
            parent = pending.pop()
            cursor, found = c.c_uint64(0), {}
            folder = volume.inode(parent)
            while True:
                status, entry = volume.next_entry(folder, cursor)
                if status == END:
                    break
                assert status == OK, ("folder", parent, status)
                found[bytes(entry.name[:entry.length])] = entry.ino
            assert found == self.folders[parent], ("names", parent)
            pending += [ino for ino in found.values() if ino in self.folders]
            for ino in {parent, *found.values()} - seen:
                seen.add(ino)
                node, info = volume.inode(ino), self.info[ino]
                links = self.names(ino)
                if ino in self.folders:
                    links = 2 + sum(child in self.folders for child in self.folders[ino].values())
                assert node.links == links, ("links", ino, node.links, links)
                skip = self.loose[ino] | {"links", "sparse"}
                if ino in self.targets:
                    raw, got = c.create_string_buffer(4096), c.c_uint32()
                    assert volume.dll.f2_readlink(volume.handle, c.byref(node), raw, 4096, c.byref(got)) == OK
                    assert raw.raw[:got.value] == self.targets[ino], ("target", ino)
                if ino in self.attributes:
                    entries = self.attributes[ino]
                    assert attributes(volume, ino) == entries, ("attributes", ino)
                    assert bool(node.xattr_nid) == (len(entries) > INODE_ENTRIES), ("node of attributes", ino)
                if ino in self.files:
                    self.files[ino][1].check(volume, node)
                    skip |= {"size", "inline_data", "data_start", "addresses"}
                elif ino not in self.folders and info["kind"] == FILE and self.digests.get(ino) != "verity":
                    assert digest(volume, node) == self.digests[ino], ("contents", ino)
                for field, value in info.items():
                    assert field in skip or getattr(node, field) == value, (field, ino, getattr(node, field), value)
        assert seen == self.info.keys(), ("inodes", sorted(seen ^ self.info.keys())[:5])


def end_of_file(volume, node, size):
    """What the last block holds past the end of the file."""
    if node.cluster_pages:
        return b""  # The parser does not tell places in these files.
    page, start, used = (c.c_int64 * 2)(), c.c_uint64(node.size // size), c.c_uint32()
    status = volume.dll.f2_extents(volume.handle, c.byref(node), c.byref(start), page, 1, c.byref(used), None)
    assert status in (OK, END) and used.value == 1, status
    if page[1] < 0:
        return b""
    at = page[1] + node.size // size - start.value
    return volume.image.bytes_at(at * size, size)[node.size % size:]


def check_disk(dll, disk, model, trimmed=True, tail=True):
    usage = Usage(disk)
    size = usage.size
    with opened(dll, disk.copy()) as volume:
        model.check(volume)
        for ino, (_, contents, changed) in model.files.items():
            node = volume.inode(ino)
            if changed is None or node.inline_data:
                continue
            # Linux reads through this hint without checking the addresses.
            assert not any(disk.bytes_at(node.block * size + 348, 12)), ("old extent", ino)
            # It also takes these bytes for zeros when it grows the file.
            if tail and node.size % size:
                assert not any(end_of_file(volume, node, size)), ("data past the end", ino)
            # Contents that leave the inode get a block even if they are zero.
            blocks = len({at // usage.units for at in contents.pages})
            if node.cluster_pages:
                assert usage.data[ino] <= blocks, ("blocks past the end", ino)
                continue
            assert not trimmed or blocks <= usage.data[ino] <= blocks + contents.inline, ("blocks past the end", ino)
    return usage


def largest_size(size, node=None):
    """Linux does not count the slots of the inode and stops at 16 TiB."""
    n = (size - 24) // 4
    direct = n - n % (node.cluster_pages or 1) if node else n
    return min(size * direct * (2 + 2 * n + n * n), 1 << 44)


def edges(disk, node):
    """Sizes where the next byte needs another kind of node or the inode
    has no room for the contents."""
    size, place = 1 << u32(disk.data, 1040), geometry(disk, node)
    n, m = (size - 24) // 4, place.direct
    pages = [0, 1, m, 2 * m, 3 * m, n * m + 2 * m, n * m + 4 * m, 2 * n * m + 2 * m, 2 * n * m + 3 * m,
             3 * n * m + 2 * m]
    return sorted({0, place.capacity, size, *((place.slots + p) * size for p in pages)})


def random_changes(dll, writer, disk, model, rng, count, now):
    """Writes of up to a few blocks and new sizes, many of them at an edge."""
    size = 1 << u32(disk.data, 1040)
    for ino in (rng.choice(sorted(model.files)) for _ in range(count if model.files else 0)):
        node, contents, _ = model.files[ino]
        at = rng.choice([contents.size, rng.randrange(contents.size + 1), rng.choice(edges(disk, node))])
        if rng.random() < 0.5:
            at = at // size * size
        at = max(0, at + rng.choice((0, 0, -1, 1, -size, size, rng.randrange(-20000, 20000))))
        # The parser does not show holes in compressed files, so keep them small.
        at = min(at, largest_size(size, node) - 40000, 16 << 20 if node and node.cluster_pages else 1 << 44)
        if rng.random() < 0.3:
            resize(dll, writer, ino, at, now=now)
            model.resize(ino, at, now)
        else:
            data = rng.randbytes(rng.choice((1, 100, 4096, 9000, 40000)))
            write(dll, writer, ino, at, data, now=now)
            model.write(ino, at, data, now)


def test_changes(dll, name):
    disk, rng = Disk(load(name), mixed=name.startswith("worn")), random.Random(name)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        for node in model.refused:
            write(dll, writer, node.ino, 0, b"x", UNSUPPORTED)
            resize(dll, writer, node.ino, 0, UNSUPPORTED)
        assert not disk.log, "a refused request wrote something"
        commit(dll, disk, writer)
        for step in range(5):
            random_changes(dll, writer, disk, model, rng, 25, NOW + step)
            model.check(volume)  # Changes are visible before the commit.
            commit(dll, disk, writer)
            model.check(volume)
            check_disk(dll, disk, model)


def largest(model):
    """A file in blocks and without holes."""
    dense = [n for n, _, _ in model.files.values()
             if n and n.size and not n.sparse and not n.inline_data and not n.cluster_pages]
    return max(dense, key=lambda n: n.size)


INODE_ENTRIES = 4 * 50 - 24 - 4  # Without the header and the zeros at the end.


def one_attribute(length):
    return struct.pack("<BBH", 1, 1, length - 5) + b"x" + bytes([length % 251]) * (length - 5)


WORDS = ["a", "readme", "Übung", "straße", "한글이름", "ｆｕｌｌ", "x" * 40, "Quarterly Report", "éè", "ÅNGSTRÖM", "ß",
         "i̇", "файл"]


def random_name(rng):
    """Names of 1 to 255 bytes, some of which only differ in case."""
    end = rng.choice(["", ".txt", f"-{rng.randrange(400)}", f" ({rng.randrange(30)})"])
    text = rng.choice(WORDS) + end * rng.randrange(3)
    text = rng.choice([text, text.upper(), text.lower(), text * 5])
    raw = text.encode()[:rng.choice((20, 100, 255))]
    return raw.decode(errors="ignore").encode()


def random_names(dll, writer, model, rng, count, now):
    """Create, write, remove and rename. The model says what must happen,
    but any of it may find the volume full and then changes nothing."""
    results, when, done = {}, c.byref(Time(now, 700)), c.c_uint32()
    for _ in range(count):
        folders = sorted(i for i in model.folders if not model.info[i]["unsupported"])
        parent, other = rng.choice(folders), rng.choice(folders)
        known = sorted(model.folders[parent])
        name = rng.choice(known) if known and rng.random() < 0.8 else random_name(rng)
        action = rng.choice(("create", "create", "folder", "write", "remove", "rename", "rename", "replace", "link"))
        if action in ("create", "folder"):
            name = name if rng.random() < 0.1 else random_name(rng)
            mode = rng.choice((0o100644, 0o100755)) if action == "create" else rng.choice((0o40755, 0o42770))
            status = EXISTS if model.lookup(parent, name) is not None else OK
            number = c.c_uint32()
            entries = one_attribute(4 * rng.randrange(2, 900)) if rng.random() < 0.2 else b""
            result = dll.f2_create(writer, parent, name, len(name), c.byref(Owner(1000, 100, mode)), entries,
                                   len(entries), when, c.byref(number))
            assert result in (status, FULL), ("create", parent, name, result, status)
            ino, status = number.value, result
            if status == OK:
                assert ino not in model.info
                model.create(parent, name, ino, mode, now, entries=entries)
                if not entries and rng.random() < 0.2:
                    target = b"../" * rng.randrange(3) + rng.choice((b"x", b"folder/" * rng.randrange(1, 580) + b"y"))
                    result = dll.f2_make_symlink(writer, parent, name, len(name), target, len(target), when)
                    assert result in (OK, FULL), ("symlink", parent, name, result)
                    if result == OK:
                        model.symlink(parent, name, target, now)
                    action, status = "symlink", result
                elif action == "create" and rng.random() < 0.5:
                    data = rng.randbytes(rng.choice((10, 3000, 9000, 50000)))
                    assert dll.f2_write(writer, ino, 0, data, len(data), when, c.byref(done)) in (OK, FULL)
                    model.write(ino, 0, data[:done.value], now)
        elif action == "remove":
            stored = model.lookup(parent, name)
            status = END if stored is None else model.removable(model.folders[parent][stored])
            remove(dll, writer, parent, name, status, now)
            if status == OK:
                model.remove(parent, name, now)
        elif action == "write":
            ino = model.folders[parent].get(name)
            status = OK
            if ino in model.files:
                at, data = rng.randrange(model.files[ino][1].size + 5000), rng.randbytes(rng.choice((5, 5000)))
                assert dll.f2_write(writer, ino, at, data, len(data), when, c.byref(done)) in (OK, FULL)
                model.write(ino, at, data[:done.value], now)
        else:
            there = sorted(model.folders[other])
            new_name = rng.choice(there) if there and rng.random() < 0.3 else random_name(rng)
            if rng.random() < 0.1:
                new_name = name.decode().swapcase().encode()[:255].decode(errors="ignore").encode()
            if action == "link":
                ino = model.folders[parent].get(name)
                if ino is None or model.info[ino]["unsupported"]:
                    continue
                result = dll.f2_link(writer, ino, other, new_name, len(new_name), when)
                status = FULL if result == FULL else model.link(ino, other, new_name, now)
                assert result == status, ("link", ino, other, new_name, result, status)
                results[action, status] = results.get((action, status), 0) + 1
                continue
            replace = action == "replace"
            result = dll.f2_rename(writer, parent, name, len(name), other, new_name, len(new_name), replace, when)
            status = FULL if result == FULL else model.rename(parent, name, other, new_name, replace, now)
            assert result == status, ("rename", parent, name, other, new_name, action, result, status)
        results[action, status] = results.get((action, status), 0) + 1
    return results


def test_names(dll, name):
    disk, rng = Disk(load(name), mixed=name.startswith("worn")), random.Random(name)
    results = {}
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        commit(dll, disk, writer)
        for step in range(8):
            for what, count in random_names(dll, writer, model, rng, 60, NOW + step).items():
                results[what] = results.get(what, 0) + count
            model.check(volume)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
    expected = {(action, OK) for action in ("create", "folder", "write", "remove", "rename", "replace", "link", "symlink")}
    assert results.keys() >= expected, expected - results.keys()


def test_many_names(dll, name):
    """A folder that leaves its inode, gets more levels and becomes empty."""
    disk, rng = Disk(load(name)), random.Random(4)
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        if b"reserved.bin" in model.folders[3]:  # It takes most of the user's blocks.
            remove(dll, writer, 3, b"reserved.bin")
            model.remove(3, b"reserved.bin")
        before = commit(dll, disk, writer)
        large = before.units > 1
        folder = create(dll, writer, 3, b"many", 0o40755)
        model.create(3, b"many", folder, 0o40755, NOW)
        for step, count in enumerate((30, 700, 700, 100) if large else (30, 200, 1500, 1500)):
            for i in range(count):
                text = f"file {step} {i} {'n' * rng.randrange(60)}".encode()
                ino = create(dll, writer, folder, text, now=NOW + step)
                model.create(folder, text, ino, 0o100644, NOW + step)
            model.check(volume)
            usage = commit(dll, disk, writer)
            check_disk(dll, disk, model)
            # A block of names changes in place until the commit.
            written = {block // usage.units for block, _ in filter(None, disk.log)}
            assert len(written) < count + 150, ("blocks for names", len(written), count)
            disk.log.clear()
            assert bool(volume.inode(folder).inline_data) == (step == 0)
            assert u32(usage.inodes[folder], 72) >= ((1, 2, 3, 3) if large else (1, 1, 4, 5))[step]
        names = sorted(model.folders[folder])
        # A rename inside and one out of the folder keep working at this size.
        for text in rng.sample(names, 40):
            assert model.rename(folder, text, folder, b"new " + text, False, NOW + 9) == OK
            rename(dll, writer, folder, text, folder, b"new " + text, now=NOW + 9)
        remove(dll, writer, 3, b"many", NOT_EMPTY)
        rest = sorted(model.folders[folder])
        rng.shuffle(rest)
        for step, part in enumerate((rest[:1000], rest[1000:])):
            for text in part:
                remove(dll, writer, folder, text, now=NOW + 20 + step)
                model.folders[folder].pop(text)
            for ino in set(model.info) - {3, folder} - {i for f in model.folders.values() for i in f.values()}:
                del model.info[ino], model.files[ino]
            model.touch(folder, NOW + 20 + step)
            usage = commit(dll, disk, writer)
            check_disk(dll, disk, model)
        assert usage.data[folder] == 1, "empty blocks of names stay"
        remove(dll, writer, 3, b"many", now=NOW + 30)
        model.remove(3, b"many", NOW + 30)
        usage = commit(dll, disk, writer)
        check_disk(dll, disk, model)
        assert usage.valid == before.valid + (usage.blocks[3] - before.blocks[3]) and len(usage.nat) == len(before.nat)


def test_status(dll, name):
    """Times and permissions, and what a closed writer leaves behind."""
    disk = Disk(load(name))
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        commit(dll, disk, writer)
        ino = create(dll, writer, 3, b"new folder", 0o40755)
        model.create(3, b"new folder", ino, 0o40755, NOW)
        for step, ino in enumerate(sorted(model.info)):
            info, fields = model.info[ino], {}
            for bit, field in enumerate(("accessed", "modified", "changed", "created")):
                if step + 1 >> bit & 1:
                    fields[field] = Time(NOW + 10 * step + bit, 300)
            mode = c.c_uint32(0o7000 + step % 0o777)
            status = Status(*(c.pointer(fields[f]) if f in fields else None for f, _ in Status._fields_[:4]),
                            c.pointer(mode) if step % 3 else None)
            result = dll.f2_set_status(writer, ino, c.byref(status))
            assert result == OK, (ino, result)
            for field, shown in (("accessed", "atime"), ("modified", "mtime"), ("changed", "ctime"), ("created", "birth")):
                if field in fields and (field != "created" or model.creation_times):
                    info[shown] = fields[field].seconds * 10_000_000 + 3
            if not model.creation_times:
                model.loose[ino].add("birth")
            if step % 3:
                info["mode"] = info["mode"] & 0xF000 | mode.value
        assert dll.f2_is_changed(writer, 3) and dll.f2_is_changed(writer, 0)
        model.check(volume)
        commit(dll, disk, writer)
        assert not dll.f2_is_changed(writer, 0)
        check_disk(dll, disk, model)
        # A block of names that was just listed changes in place.
        folder = create(dll, writer, 3, b"listed", 0o40755)
        model.create(3, b"listed", folder, 0o40755, NOW)
        if b"reserved.bin" in model.folders[3]:  # It takes most of the user's blocks.
            remove(dll, writer, 3, b"reserved.bin")
            model.remove(3, b"reserved.bin")
        count = 830 if disk.bytes_at(1040, 1)[0] == 14 else 200
        for i in range(count):
            model.create(folder, b"%d" % i, create(dll, writer, folder, b"%d" % i), 0o100644, NOW)
            if i % 40 == 0 or i > count - 15:
                node, cursor, names = volume.inode(folder), c.c_uint64(0), set()
                while (entry := volume.next_entry(node, cursor))[0] == OK:
                    names.add(bytes(entry[1].name[:entry[1].length]))
                assert names == model.folders[folder].keys(), i
        assert not volume.inode(folder).inline_data
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
        # The space that programs may count on goes down and comes back.
        free, before = dll.f2_free_blocks(writer), tree(volume)
        data = bytes(1 << 20)
        ino = create(dll, writer, 3, b"space", now=NOW + 999)
        write(dll, writer, ino, 0, data)
        assert 0 < dll.f2_free_blocks(writer) <= free - len(data) // (1 << u32(disk.data, 1040))
        assert volume.inode(3).block and b"space" in tree(volume)
        # Without a commit, the volume shows the last one again.
        assert dll.f2_writer_close(writer) == OK
        writer.value = None
        assert tree(volume) == before
    assert read_tree(dll, disk)[1] == before


def test_remove_all(dll, name):
    """Every kind of file that Linux made, name by name."""
    disk = Disk(load(name))
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        commit(dll, disk, writer)
        while True:
            names = [(parent, text) for parent, folder in model.folders.items() for text, ino in folder.items()
                     if model.removable(ino) == OK]
            if not names:
                break
            for parent, text in names:
                if model.removable(model.folders[parent][text]) == OK:
                    remove(dll, writer, parent, text)
                    model.remove(parent, text)
            usage = commit(dll, disk, writer)
            check_disk(dll, disk, model)
        left = {3, *usage.quota_pages}
        assert set(model.info) == {3} and usage.blocks.keys() == left and usage.valid == sum(usage.blocks.values())
        assert usage.quota_pages or len(usage.nat) == 1


def inode_field(disk, volume, ino, at, form="<I"):
    size = 1 << u32(disk.data, 1040)
    return struct.unpack(form, disk.bytes_at(volume.inode(ino).block * size + at, struct.calcsize(form)))[0]


def test_name_rules(dll, name):
    """What new inodes take over, and what is refused without a change."""
    data = load(name)
    size, features = 1 << u32(data, 1040), u32(data, 1024 + 2180)
    with opened(dll, Disk(data)) as volume:
        root = volume.inode(3)
        node = largest(Model(volume))
        stored = next(path for path, (fields, _) in tree(volume).items() if fields[FIELD_NAMES.index("ino")] == node.ino)

    disk = Disk(data)
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        for bad in (b"", b".", b"..", b"a/b", b"a\0b", b"x" * 256):
            create(dll, writer, 3, bad, expected=UNSUPPORTED)
            remove(dll, writer, 3, bad, UNSUPPORTED)
            rename(dll, writer, 3, stored, 3, bad, expected=UNSUPPORTED)
            link(dll, writer, node.ino, 3, bad, UNSUPPORTED)
        for mode in (0o644, 0o120777, 0o020600, 0o010600, 0o140600, 0o060600):  # No type, a link and so on.
            create(dll, writer, 3, b"other", mode, UNSUPPORTED)
        create(dll, writer, node.ino, b"in a file", expected=UNSUPPORTED)
        remove(dll, writer, node.ino, b"in a file", UNSUPPORTED)
        rename(dll, writer, 3, stored, node.ino, b"in a file", expected=UNSUPPORTED)
        link(dll, writer, node.ino, node.ino, b"in a file", UNSUPPORTED)
        link(dll, writer, 3, 3, b"the root", UNSUPPORTED)
        link(dll, writer, node.ino, 3, stored, EXISTS)
        remove(dll, writer, 3, b"missing", END)
        rename(dll, writer, 3, b"missing", 3, b"new", expected=END)
        assert not disk.log
        commit(dll, disk, writer)
        check_disk(dll, disk, model)

        def make(parent, text, mode, now=NOW, **owner):
            ino = create(dll, writer, parent, text, mode, now=now, **owner)
            model.create(parent, text, ino, mode, now, **owner)
            return ino

        def move(*args, replace=False, now=NOW):
            status = model.rename(*args, replace, now)
            rename(dll, writer, *args, replace, status, now)
            return status

        # The group of a folder with the setgid bit goes to everything in it.
        shared = make(3, b"shared", 0o42775, uid=5, gid=77)
        inner = make(shared, b"inner", 0o40700, uid=6, gid=8)
        file = make(inner, "\u00fcber.txt".encode(), 0o100600, uid=9, gid=10)
        assert model.info[file]["gid"] == 77 and model.info[inner]["mode"] == 0o42700
        # The longest name, and a folder that moves with everything in it.
        make(inner, b"n" * 255, 0o100644)
        plain = make(3, b"plain", 0o40755)
        assert move(3, b"shared", plain, b"moved") == OK
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
        assert inode_field(disk, volume, shared, 84) == plain
        # Not below itself, and not over a folder with names or a file.
        assert move(3, b"plain", inner, b"loop") == move(3, b"plain", plain, b"loop") == UNSUPPORTED
        empty = make(3, b"empty", 0o40755)
        assert move(3, b"empty", 3, b"plain", replace=True) == NOT_EMPTY
        assert move(3, b"empty", inner, b"n" * 255, replace=True) == EXISTS
        assert move(plain, b"moved", 3, b"empty") == EXISTS
        assert move(plain, b"moved", 3, b"empty", replace=True) == OK and empty not in model.info
        assert move(3, b"empty", 3, b"empty", replace=True) == OK
        # A file over another one, whose blocks come back.
        over = make(3, b"over", 0o100644)
        write(dll, writer, over, 0, b"o" * 100000)
        model.write(over, 0, b"o" * 100000)
        assert move(inner, b"n" * 255, 3, b"over", replace=True, now=NOW + 1) == OK
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
        assert volume.inode(3).mtime == (NOW + 1) * 10_000_000 + 7

    def flagged(change, action, status=UNSUPPORTED, ino=3):
        disk = Disk(data)
        rewrite_inode(disk, root if ino == 3 else node, change, size)
        with writing(dll, disk) as (volume, writer):
            model = Tree(volume)
            commit(dll, disk, writer)
            result = action(writer, status)
            commit(dll, disk, writer)
            if status != OK:
                check_disk(dll, disk, model)
            return disk, result

    actions = [lambda w, s: create(dll, w, 3, b"new", expected=s), lambda w, s: remove(dll, w, 3, stored, s),
               lambda w, s: rename(dll, w, 3, stored, 3, b"new", expected=s),
               lambda w, s: link(dll, w, node.ino, 3, b"new", s)]
    for action in actions:
        flagged(lambda raw: raw.__setitem__(80, raw[80] | 0x10), action)  # Immutable folder.
        flagged(lambda raw: raw.__setitem__(80, raw[80] | 0x20), action)  # Append only.
    for flag in ((80, 0x10), (80, 0x20), (83, 0x80)):  # The same for the file, or a device alias.
        for action in actions[1:]:
            flagged(lambda raw: raw.__setitem__(flag[0], raw[flag[0]] | flag[1]), action, ino=node.ino)

    def access_list(raw, kind):
        raw[3] |= 1  # The folder from mkfs.f2fs has no room for attributes yet.
        if features & 0x40:
            struct.pack_into("<H", raw, 362, 50)
        at = size - 44 - 200
        struct.pack_into("<IIIIII", raw, at, 0xF2F52011, 1, 0, 0, 0, 0)
        struct.pack_into("<BBH4sI", raw, at + 24, kind, 0, 4, b"\1\0\0\0", 0)

    for action in actions:
        flagged(lambda raw: access_list(raw, 2), action, OK)
    flagged(lambda raw: access_list(raw, 3), actions[0])  # A default list for new files.
    for action in actions[1:]:
        flagged(lambda raw: access_list(raw, 3), action, OK)

    # Flags for new files, and those that only folders pass on.
    def inherit(raw):
        struct.pack_into("<I", raw, 80, u32(raw, 80) | 0x200100C8)
        struct.pack_into("<I", raw, 364, 4321)

    for mode, flags in ((0o100644, 0xC8), (0o40755, 0x200110C8)):
        disk, ino = flagged(inherit, lambda w, s: create(dll, w, 3, b"new", mode, s), OK)
        with opened(dll, disk.copy()) as volume:
            assert inode_field(disk, volume, ino, 80) == flags
            assert inode_field(disk, volume, ino, 364) == 4321
    for action in actions[2:]:
        flagged(inherit, action)  # The file has another project than the folder.

    def save(writer, status):  # As many programs do, with a new file that takes the old name.
        ino = create(dll, writer, 3, b"temporary", expected=status)
        rename(dll, writer, 3, b"temporary", 3, b"other")
        return ino

    flagged(inherit, save, OK)
    # With more buckets on the first level, the names could not stay where they
    # are when they leave the inode.
    for bias in (0, 2):
        disk = Disk(data)
        with writing(dll, disk) as (volume, writer):
            folder = create(dll, writer, 3, b"folder", 0o40755)
            assert dll.f2_commit(writer) == OK
            node = volume.inode(folder)
        disk = disk.flat()

        def change(raw):
            raw[347] = bias
            access_list(raw, 2)

        attributes = lambda: disk.bytes_at((volume.inode(folder).block + 1) * size - 244, 200)
        rewrite_inode(disk, node, change, size)
        with writing(dll, disk) as (volume, writer):
            model = Tree(volume)
            before = attributes()
            for i in range(300):
                text, ino, used = b"%0200d" % i, c.c_uint32(), dll.f2_used_blocks(writer)
                entries = one_attribute(8 + 4 * i)
                status = dll.f2_create(writer, folder, text, 200, c.byref(Owner(1000, 100, 0o100644)), entries,
                                       len(entries), c.byref(Time(NOW, 700)), c.byref(ino))
                if status != OK:
                    assert dll.f2_used_blocks(writer) == used and 8 + 4 * i <= INODE_ENTRIES
                    create(dll, writer, folder, text, expected=status, entries=one_attribute(1000))
                    assert dll.f2_used_blocks(writer) == used
                    break
                model.create(folder, text, ino.value, 0o100644, NOW, entries=entries)
            assert status == (UNSUPPORTED if bias else OK) and i > 5, (bias, status, i)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
            assert any(before) and attributes() == before
    # A device has its number where other files have the address of a block.
    disk = Disk(data)
    with writing(dll, disk) as (volume, writer):
        clean = commit(dll, disk, writer)
        ino = create(dll, writer, 3, b"device")
        commit(dll, disk, writer)
        node = volume.inode(ino)

    def device(raw):
        struct.pack_into("<H", raw, 0, 0o020600)
        raw[3] &= ~2
        struct.pack_into("<I", raw, node.data_start - 4, 0x0103)

    disk = disk.flat()
    rewrite_inode(disk, node, device, size)
    with writing(dll, disk) as (volume, writer):
        remove(dll, writer, 3, b"device")
        assert commit(dll, disk, writer).valid == clean.valid


def test_links(dll, name):
    """The contents stay until the last name goes."""
    disk, data = Disk(load(name), mixed=name.startswith("worn")), random.Random(3).randbytes(50000)
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        before = commit(dll, disk, writer)
        folder = create(dll, writer, 3, b"with links", 0o40755)
        model.create(3, b"with links", folder, 0o40755, NOW)
        ino = create(dll, writer, folder, b"first")
        model.create(folder, b"first", ino, 0o100644, NOW)
        write(dll, writer, ino, 0, data)
        model.write(ino, 0, data)
        places = [(folder, b"first"), (folder, b"second"), (3, b"third"), (3, "\u00e9 fourth".encode())]
        for place in places[1:]:
            assert model.link(ino, *place, NOW + 1) == OK
            link(dll, writer, ino, *place, now=NOW + 1)
            link(dll, writer, ino, *place, EXISTS)
        many = [b"%0200d" % i for i in range(300)]  # The folder needs blocks of its own.
        for text in many:
            assert model.link(ino, folder, text, NOW + 1) == OK
            link(dll, writer, ino, folder, text, now=NOW + 1)
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
        assert volume.inode(ino).links == 304 and inode_field(disk, volume, ino, 0) >> 16 & 2
        for place in [(folder, text) for text in many] + places:
            check = place in places
            remove(dll, writer, *place, now=NOW + 2)
            model.remove(*place, NOW + 2)
            if check:
                commit(dll, disk, writer)
                check_disk(dll, disk, model)
        remove(dll, writer, 3, b"with links")
        after = commit(dll, disk, writer)
        assert ino not in after.nat and after.valid == before.valid, (after.valid, before.valid)


def test_symlinks(dll, name):
    """Empty files and folders become links with short and long targets."""
    disk = Disk(load(name), mixed=name.startswith("worn"))
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        before = commit(dll, disk, writer)
        top = create(dll, writer, 3, b"with targets", 0o42755)
        model.create(3, b"with targets", top, 0o42755, NOW)
        capacity = 4 * volume.inode(create(dll, writer, top, b"probe")).addresses
        remove(dll, writer, top, b"probe")
        lengths = [n for n in (1, 2, 200, capacity - 1, capacity, capacity + 1, 4095) if n < 4096]
        made = []
        for mode in (0o100644, 0o40755):
            for length in lengths:
                text, target = b"%o %d" % (mode, length), (b"../a" * 1024)[:length]
                ino = create(dll, writer, top, text, mode)
                model.create(top, text, ino, mode, NOW)
                if length % 2:  # With and without a checkpoint in between.
                    commit(dll, disk, writer)
                for bad in (b"", b"a\0b", b"x" * 4096):
                    symlink(dll, writer, top, text, bad, UNSUPPORTED)
                symlink(dll, writer, top, text, target, now=NOW + 1)
                model.symlink(top, text, target, NOW + 1)
                symlink(dll, writer, top, text, target, UNSUPPORTED)
                write(dll, writer, ino, 0, b"x", UNSUPPORTED)
                resize(dll, writer, ino, 0, UNSUPPORTED)
                made.append(text)
            model.check(volume)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
        # Only what is still empty.
        full, sub = create(dll, writer, top, b"full"), create(dll, writer, top, b"sub", 0o40755)
        write(dll, writer, full, 0, b"x")
        create(dll, writer, sub, b"below")
        symlink(dll, writer, top, b"full", b"target", NOT_EMPTY)
        symlink(dll, writer, top, b"sub", b"target", NOT_EMPTY)
        symlink(dll, writer, top, b"missing", b"target", END)
        remove(dll, writer, sub, b"below")
        for text in (b"full", b"sub", *made):
            remove(dll, writer, top, text)
        remove(dll, writer, 3, b"with targets")
        after = commit(dll, disk, writer)
        assert after.valid == before.valid and len(after.nat) == len(before.nat), (after.valid, before.valid)


def test_spelling(dll, name):
    """Folders that ignore case, with every combination of names."""
    for flags in (0, 1, 2) if name == "casefold-7.3.8" else (0,):
        disk = Disk(load(name))
        rewrite_super(disk, 2760, u32(disk.data, 1024 + 2760) & ~0xFFFF | flags, 1 << u32(disk.data, 1040))
        spelling(dll, disk, bool(flags & 1))


def spelling(dll, disk, strict):
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        parent = next(ino for ino in model.folders if model.info[ino]["casefold"])
        inner = create(dll, writer, parent, b"Folder", 0o40755)
        model.create(parent, b"Folder", inner, 0o40755, NOW)
        assert model.info[inner]["casefold"]
        for count in (0, 400):  # In the inode, and in blocks.
            for i in range(count):
                text = b"Filler %d" % i
                model.create(inner, text, create(dll, writer, inner, text), 0o100644, NOW)
            big, small, sharp = "\u00c4PFEL.TXT".encode(), "\u00e4pfel.txt".encode(), "STRASSE".encode()
            for text in (big, "Stra\u00dfe".encode()):
                model.create(inner, text, create(dll, writer, inner, text), 0o100644, NOW)
            create(dll, writer, inner, small, expected=EXISTS)
            create(dll, writer, inner, sharp, expected=EXISTS)
            for args in ((inner, small, inner, small, False), (inner, small, inner, big, False),
                         (inner, sharp, inner, big, False), (inner, sharp, inner, small, True),
                         (inner, big, inner, sharp, False)):
                status = model.rename(*args)
                rename(dll, writer, *args, status)
                commit(dll, disk, writer)
                check_disk(dll, disk, model)
            remove(dll, writer, inner, b"strasse")
            model.remove(inner, b"strasse")
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
            create(dll, writer, inner, b"\xff\xfe", expected=UNSUPPORTED if strict else OK)
            if not strict:
                remove(dll, writer, inner, b"\xff\xfe")
                model.touch(inner, NOW)


def test_edges(dll, name):
    """Take files up to the largest size and back, one kind of node after the other."""
    disk, rng = Disk(load(name)), random.Random(5)
    size = 1 << u32(disk.data, 1040)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        first = commit(dll, disk, writer)
        for ino, (node, contents, _) in sorted(model.files.items())[:6]:
            marks = edges(disk, volume.inode(ino))
            start = len(Usage(disk).nat)
            for step, mark in enumerate(marks):
                # Two bytes across the edge, and more after it without a gap.
                at = max(0, mark - 1)
                for data in (b"ab", rng.randbytes(size + 5)):
                    write(dll, writer, ino, at, data, now=NOW + step)
                    model.write(ino, at, data, NOW + step)
                    at += len(data)
                model.check(volume)
                if step % 3 == 2:
                    commit(dll, disk, writer)
                    check_disk(dll, disk, model)
            end = largest_size(size)
            write(dll, writer, ino, end - 3, b"end", now=NOW + 50)
            model.write(ino, end - 3, b"end", NOW + 50)
            write(dll, writer, ino, end - 3, b"more", UNSUPPORTED)
            write(dll, writer, ino, end, b"x", UNSUPPORTED)
            resize(dll, writer, ino, end + 1, UNSUPPORTED)
            commit(dll, disk, writer)
            usage = check_disk(dll, disk, model)
            assert len(usage.nat) > start and volume.inode(ino).size == end
            for step, mark in enumerate(reversed(marks)):
                for at in (mark + 1, mark, max(0, mark - 1)):
                    resize(dll, writer, ino, at, now=NOW + 100 + step)
                    model.resize(ino, at, NOW + 100 + step)
                model.check(volume)
                if step % 3 == 1:
                    commit(dll, disk, writer)
                    check_disk(dll, disk, model)
            usage = commit(dll, disk, writer)
            check_disk(dll, disk, model)
            assert usage.blocks[ino] == 1 + bool(node.xattr_nid), "an empty file keeps blocks"
        assert usage.valid == first.valid - sum(first.blocks[i] - usage.blocks[i] for i in usage.blocks)
        assert len(usage.nat) <= len(first.nat)


def test_inline(dll, name):
    """Contents stay in the inode as long as Linux would keep them there."""
    disk = Disk(load(name))
    size = 1 << u32(disk.data, 1040)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        commit(dll, disk, writer)
        inside = [n for n, _, _ in model.files.values() if n.inline_data]
        capacity = Geometry(disk.bytes_at(volume.inode(inside[0].ino).block * size, size),
                            u32(disk.data, 1024 + 2180)).capacity
        # full.txt from Linux has the largest size, over.txt one byte more.
        if name.startswith("sizes"):
            assert max(n.size for n in inside) == capacity
            assert min(n.size for n, _, _ in model.files.values() if n.size and not n.inline_data) == capacity + 1
        for step, node in enumerate(inside[:4]):
            def both(change, *args, inline):
                change(dll, writer, node.ino, *args, now=NOW + step)
                getattr(model, change.__name__)(node.ino, *args, NOW + step)
                model.check(volume)
                usage = commit(dll, disk, writer)
                check_disk(dll, disk, model)
                assert bool(volume.inode(node.ino).inline_data) == inline
                assert usage.blocks[node.ino] == (1 if inline else 2) + bool(node.xattr_nid)

            both(resize, 5, inline=True)
            both(write, capacity - 3, b"end", inline=True)
            both(resize, 2, inline=True)
            both(resize, capacity, inline=True)
            both(write, 1, b"x" * 30, inline=True)
            if step % 2:
                both(resize, capacity + 1, inline=False)
            else:
                both(write, capacity, b"y", inline=False)
            both(resize, 1, inline=False)


def test_past_end(dll, name):
    """Old bytes and blocks past the end must not become part of the file."""
    data = load(name)
    size = 1 << u32(data, 1040)
    with opened(dll, Disk(data)) as volume:
        entries = {path: volume.inode(dict(zip(FIELD_NAMES, fields))["ino"])
                   for path, (fields, _) in tree(volume).items()}
    for path, short in ((b"dense.bin", 3 * size + 100), (b"dense.bin", 2 * size), (b"reserved.bin", 101 * size + 7)):
        node = entries[path]
        for change in ((write, short, b"more"), (write, short, b"m" * (size + 10)), (write, short + 50, b"gap"),
                       (write, short + 5 * size, b"far"), (write, 5, b"front"),
                       (resize, short + 20), (resize, node.size), (resize, short), (resize, short - 30)):
            disk = Disk(data)
            rewrite_inode(disk, node, lambda raw: struct.pack_into("<Q", raw, 16, short), size)
            with writing(dll, disk) as (volume, writer):
                model = Model(volume)
                assert model.files[node.ino][1].size == short
                change[0](dll, writer, node.ino, *change[1:])
                getattr(model, change[0].__name__)(node.ino, *change[1:])
                commit(dll, disk, writer)
                # A write without a gap leaves the blocks after it alone.
                check_disk(dll, disk, model, trimmed=change[0] is resize or change[1] > short,
                           tail=change[0] is resize or change[1] >= short)


def test_node_numbers(dll, name):
    """Numbers come back with the commit that freed them, never earlier."""
    disk = Disk(load(name))
    size = 1 << u32(disk.data, 1040)
    last = u32(checkpoint_head(disk), 160) * 8 * (size // 9) - 1
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        node = largest(model)
        far = edges(disk, node)[-1]

        def grow(expected=OK):
            write(dll, writer, node.ino, far, b"far", expected)
            if expected == OK:
                model.write(node.ino, far, b"far")

        def shrink():
            resize(dll, writer, node.ino, 10)
            model.resize(node.ino, 10)

        shrink()
        before = commit(dll, disk, writer)
        grow()
        with_nodes = commit(dll, disk, writer)
        added = with_nodes.nat.keys() - before.nat.keys()
        assert len(added) == 3 and u32(checkpoint_head(disk), 152) == max(added)
        shrink()
        grow()  # In the same transaction the old numbers are still taken.
        usage = commit(dll, disk, writer)
        assert not added & usage.nat.keys()
        # The next node with this number must not own the old one's blocks.
        assert all(usage.versions[nid] == with_nodes.versions[nid] + 1 for nid in added)
        check_disk(dll, disk, model)
        shrink()
        shrink()
        commit(dll, disk, writer)
        # Nodes that come and go in one transaction need no room in the end.
        disk.log = None
        for _ in range(1500 if size > BLOCK_SIZE else 0):
            grow()
            shrink()
        commit(dll, disk, writer)
        check_disk(dll, disk, model)

    # No free number except the ones that this file gives back.
    pack = newest_pack(disk)[0]
    table = u32(disk.data, 1024 + 84)
    head = bytearray(newest_pack(disk)[1])
    start, per_block = 192 + u32(head, 156), size // 9
    with writing(dll, disk) as (volume, writer):
        grow()
        usage = commit(dll, disk, writer)
        head = newest_pack(disk)[1]
        for index in range((last + 1) // per_block):
            second = bool(head[start + index // 8] & 0x80 >> index % 8)
            at = table + index // 512 * 1024 + index % 512 + (512 if second else 0)
            raw = bytearray(disk.bytes_at(at * size, size))
            for i in range(per_block):
                if not u32(raw, i * 9 + 5):
                    raw[i * 9 + 5] = 1
            for i in range(0, size, BLOCK_SIZE):
                disk.modified[at * size // BLOCK_SIZE + i // BLOCK_SIZE] = bytes(raw[i:i + BLOCK_SIZE])
    disk.live = set()
    with writing(dll, disk) as (volume, writer):
        shrink()
        grow(FULL)
        commit(dll, disk, writer)
        grow()
        write(dll, writer, node.ino, far // 2, b"x", FULL)  # All of them are taken now.
        shrink()
        commit(dll, disk, writer)
        # Two nodes on another way leave one number. It becomes a node
        # without any below it, which counts but does no harm.
        write(dll, writer, node.ino, far // 2, b"x")
        model.write(node.ino, far // 2, b"x")
        write(dll, writer, node.ino, far, b"x", FULL)
        assert len(commit(dll, disk, writer).nat) == len(usage.nat)
        check_disk(dll, disk, model)
        resize(dll, writer, node.ino, 0)
        model.resize(node.ino, 0)
        assert len(commit(dll, disk, writer).nat) == len(usage.nat) - 3
        check_disk(dll, disk, model)


def test_limits(dll, name):
    """Stop at the user's share of the blocks."""
    data = load(name)
    size = 1 << u32(data, 1040)
    with opened(dll, Disk(data)) as volume:
        node = largest(Model(volume))
    for spare in range(4):
        disk = Disk(data)
        address, head = checkpoint(data)
        struct.pack_into("<Q", head, 8, struct.unpack_from("<Q", head, 16)[0] + spare)
        rewrite_checkpoint(disk, address, head)
        with writing(dll, disk) as (volume, writer):
            model = Model(volume)
            far = edges(disk, node)[-1]
            # Three nodes and the data itself need four blocks.
            write(dll, writer, node.ino, far, b"x", FULL)
            create(dll, writer, 3, b"new", expected=FULL)
            write(dll, writer, node.ino, 0, b"y")
            model.write(node.ino, 0, b"y")
            end = -(-node.size // size) * size
            for i in range(spare):
                write(dll, writer, node.ino, end + i * size, b"z")
                model.write(node.ino, end + i * size, b"z")
            write(dll, writer, node.ino, end + spare * size, b"z", FULL)
            resize(dll, writer, node.ino, 0)
            model.resize(node.ino, 0)
            write(dll, writer, node.ino, far, b"x")
            model.write(node.ino, far, b"x")
            commit(dll, disk, writer)
            check_disk(dll, disk, model)


def test_inline_full(dll, name):
    """Without room for a block of their own, contents stay in the inode."""
    disk = Disk(load(name), mixed=True)
    owner, when, new = c.byref(Owner(0, 0, 0o100644)), c.byref(Time(NOW, 700)), c.c_uint32()
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        folder = create(dll, writer, 3, b"small", 0o40755)
        model.create(3, b"small", folder, 0o40755, NOW)
        files = []
        for i in range(commit(dll, disk, writer).slack(True) // 2):
            text = b"%d" % i
            files.append(create(dll, writer, folder, text))
            model.create(folder, text, files[-1], 0o100644, NOW)
            write(dll, writer, files[-1], 0, b"inside " + text)
            model.write(files[-1], 0, b"inside " + text)
        usage = commit(dll, disk, writer)
        end = Geometry(disk.bytes_at(volume.inode(files[0]).block * usage.size, usage.size), usage.features).capacity
        # Each new file needs a node. Names keep more room than contents.
        for i in range(9000):
            text = b"more %d" % i
            status = dll.f2_create(writer, folder, text, len(text), owner, None, 0, when, c.byref(new))
            if status != OK:
                break
            model.create(folder, text, new.value, 0o100644, NOW, 0, 0)
        assert status == FULL, status
        # Every file that leaves its inode takes the room of one more node. So
        # the first one that fails has changed its inode already.
        for ino in files:
            status = dll.f2_write(writer, ino, end, b"x", 1, when, c.byref(new))
            if status != OK:
                break
            model.write(ino, end, b"x")
        assert status == FULL and dll.f2_is_changed(writer, ino) and volume.inode(ino).inline_data, status
        commit(dll, disk, writer)
        check_disk(dll, disk, model)


def test_slack(dll, name):
    """Without free segments, changes go between the blocks in use."""
    disk, rng = Disk(load(name), mixed=True), random.Random(8)
    model, modes = None, set()
    for turn in range(2):  # Logs in this mode also continue after a new mount.
        with writing(dll, disk) as (volume, writer):
            if not model:
                model = Tree(volume)
                old = model.folders[3][b"worn"]
                # Write a block to each log until they all need another segment.
                far, folder = create(dll, writer, 3, b"far away"), create(dll, writer, 3, b"long names", 0o40755)
                model.create(3, b"far away", far, 0o100644, NOW)
                model.create(3, b"long names", folder, 0o40755, NOW)
                while volume.inode(folder).inline_data:
                    text = b"%0200d" % len(model.folders[folder])
                    model.create(folder, text, create(dll, writer, folder, text), 0o100644, NOW)
                at, segments = largest_size(1 << u32(disk.data, 1040)) - 1, None
                for i in range(2 * BLOCKS_PER_SEGMENT + 1):
                    resize(dll, writer, far, 0)
                    write(dll, writer, far, at, b"x")
                    if i % 2:
                        remove(dll, writer, folder, b"x")
                    else:
                        ino = create(dll, writer, folder, b"x")
                    assert dll.f2_commit(writer) == OK
                    disk.live, head = set(), checkpoint_head(disk)
                    if segments != (segments := head[36:48] + head[84:96]):
                        Usage(disk)  # A log has moved, maybe without a block for it yet.
                model.create(folder, b"x", ino, 0o100644, NOW)
                model.write(far, at, b"x")
            usage = commit(dll, disk, writer)
            reserve = u32(usage.head, 24)
            for step in range(4):
                now = NOW + 10 * turn + step
                random_names(dll, writer, model, rng, 60, now)
                random_changes(dll, writer, disk, model, rng, 30, now)
                model.check(volume)
                usage = commit(dll, disk, writer)
                check_disk(dll, disk, model)
                modes |= {log for log in range(6) if usage.head[176 + log]}
                assert usage.free >= reserve, (usage.free, reserve)
    assert modes >= {0, 1, 4, 5} and (3 in modes or usage.units > 1), modes
    # Contents can fill every single free block between the others, also what
    # became free in front of a log.
    with writing(dll, disk) as (volume, writer):
        commit(dll, disk, writer)
        for text in sorted(model.folders[old])[::2]:
            if model.removable(model.folders[old][text]) == OK:
                remove(dll, writer, old, text, now=NOW + 80)
                model.remove(old, text, NOW + 80)
        usage = commit(dll, disk, writer)
        # The log ends on a free block.
        most = usage.room(1) + usage.slack(False) + (usage.free - reserve) * BLOCKS_PER_SEGMENT - 1
        share = struct.unpack_from("<Q", usage.head, 8)[0] - usage.valid
        assert most > 1000 and usage.slack(True) > 100, (most, share)
        ino = create(dll, writer, 3, b"filler", now=NOW + 90)
        model.create(3, b"filler", ino, 0o100644, NOW + 90)
        # This commit changes the quotas of all these files, and those of four
        # more could follow.
        owners = {(kind, owner) for i in (3, *model.files) for kind, owner in enumerate(
            (model.info[i]["uid"], model.info[i]["gid"], model.projects[i][0]))}
        if usage.quota_pages:
            for i in sorted(model.files):
                resize(dll, writer, i, model.files[i][1].size, now=NOW + 90)
                model.resize(i, model.files[i][1].size, NOW + 90)
            most -= 12 + len({usage.quota_places[key] // usage.size for key in owners})
        block, done = rng.randbytes(usage.size), c.c_uint32()
        for i in range(most + 1):
            data = struct.pack("<I", i) + block[4:]
            status = dll.f2_write(writer, ino, i * usage.size, data, len(data), c.byref(Time(NOW + 90, 700)), c.byref(done))
            if status != OK:
                break
            model.write(ino, i * usage.size, data, NOW + 90)
        assert status == FULL and (i == most or share - 20 < i <= share), (status, i, most, share)
        after = commit(dll, disk, writer)
        check_disk(dll, disk, model)
        # What the log had passed when it became free counts from now on.
        first = usage.main + u32(usage.head, 88) * BLOCKS_PER_SEGMENT
        passed = sum(at not in usage.live for at in range(first, first + BLOCKS_PER_SEGMENT)) - usage.room(1)
        assert after.free >= reserve and (i < most or after.slack(False) < passed + 10), (after.slack(False), passed)


def test_slack_for_names(dll, name):
    """Several logs share the last free blocks. A commit does not need the reserve."""
    disk, when, new = Disk(load(name), mixed=True), c.byref(Time(NOW, 700)), c.c_uint32()
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        reserve = u32(commit(dll, disk, writer).head, 24)
        for step in range(3):
            top = create(dll, writer, 3, b"top %d" % step, 0o40755)
            model.create(3, b"top %d" % step, top, 0o40755, NOW)
            for i in range(9000):
                # The nodes of files and of folders go to different logs.
                text, mode = b"%d" % i, 0o100644 if i % 3 else 0o40755
                status = dll.f2_create(writer, top, text, len(text), c.byref(Owner(0, 0, mode)), None, 0, when,
                                       c.byref(new))
                if status != OK:
                    break
                model.create(top, text, new.value, mode, NOW, 0, 0)
            assert status == FULL and i > 10, (status, i)
            assert commit(dll, disk, writer).free >= reserve
            check_disk(dll, disk, model)
            for text in sorted(model.folders[top])[step::2]:
                remove(dll, writer, top, text)
                model.remove(top, text)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)


def clean_all(dll, disk, writer, blocks=1024):
    """Returns the last checkpoint and the number of rounds."""
    usage = commit(dll, disk, writer)
    reserve = u32(usage.head, 24)
    for rounds in range(1000):
        before, status = usage, dll.f2_clean(writer, blocks)
        assert status in (OK, FULL), status
        usage = commit(dll, disk, writer)
        assert len(usage.nat) == len(before.nat) and usage.valid == before.valid
        assert usage.free >= min(before.free, reserve // 2), (before.free, usage.free)
        if status == FULL:
            return usage, rounds
        # Something is empty now, and the blocks did not just take new segments.
        old, new = ({(at - u.main) // BLOCKS_PER_SEGMENT for at in u.live} for u in (before, usage))
        assert old - new and len(new) <= len(old), (len(old), len(old - new), len(new - old))
    raise AssertionError("cleaning does not end")


def make_room(dll, disk, writer, tries):
    """What the driver does when a request ends with F2_FULL."""
    if tries and dll.f2_clean(writer, 1024) != OK:
        return False
    commit(dll, disk, writer)
    return True


def test_cleaning(dll, name):
    """The free blocks of a worn volume become whole segments again."""
    disk, rng, total = Disk(load(name), mixed=True), random.Random(9), 0
    disk.log = None
    # Linux leaves the largest mapping in the inode and reads through it.
    size = 1 << u32(disk.data, 1040)
    with opened(dll, disk) as volume:
        for node, _, _ in Model(volume).files.values():
            first = 0 if node.inline_data or not node.addresses else u32(disk.bytes_at(node.block * size, size), node.data_start)
            if first and first != RESERVED:
                rewrite_inode(disk, node, lambda raw: struct.pack_into("<III", raw, 348, 0, first, 1), size)
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        for step in range(6):
            first = commit(dll, disk, writer)
            before = tree(volume)
            usage, rounds = clean_all(dll, disk, writer, (1, 1024, 100000)[step % 3])
            assert tree(volume) == before == read_tree(dll, disk)[1]
            check_disk(dll, disk, model)
            # What is left would not fill a segment, apart from what each log
            # may leave behind.
            assert usage.slack(False) <= 3 * BLOCKS_PER_SEGMENT, usage.slack(False)
            assert usage.slack(True) <= 3 * BLOCKS_PER_SEGMENT, usage.slack(True)
            holes = (first.slack(False) + first.slack(True)) // BLOCKS_PER_SEGMENT
            assert usage.free >= first.free + max(0, holes - 6), (step, first.free, usage.free, holes)
            total += rounds
            # Most of these are only a node.
            folder = create(dll, writer, 3, b"nodes %d" % step, 0o40755, now=NOW + step)
            model.create(3, b"nodes %d" % step, folder, 0o40755, NOW + step)
            for i in range(1500 if usage.units == 1 else 300):
                ino = create(dll, writer, folder, b"%d" % i, now=NOW + step)
                model.create(folder, b"%d" % i, ino, 0o100644, NOW + step)
            commit(dll, disk, writer)
            random_names(dll, writer, model, rng, 200, NOW + step)
            random_changes(dll, writer, disk, model, rng, 60, NOW + step)
            names = [(folder, text) for folder, all in model.folders.items() for text in all]
            for folder, text in rng.sample(names, len(names) * 3 // 4):
                if folder in model.folders and text in model.folders[folder] and \
                        model.removable(model.folders[folder][text]) == OK:
                    remove(dll, writer, folder, text, now=NOW + step)
                    model.remove(folder, text, NOW + step)
            # Also with changes that have no checkpoint yet.
            total += step % 2 and dll.f2_clean(writer, 200) == OK
            model.check(volume)
    assert total > 2, total


def pieces(volume, node, size):
    """In how many places the blocks of a file are."""
    page, start, used, count, last = (c.c_int64 * 2)(), c.c_uint64(0), c.c_uint32(), 0, None
    while start.value * size < node.size:
        status = volume.dll.f2_extents(volume.handle, c.byref(node), c.byref(start), page, 1, c.byref(used), None)
        assert status in (OK, END) and used.value == 1 and page[0] > start.value, status
        count += page[1] != last
        last = page[1] + page[0] - start.value
        start.value = page[0]
    return count


def test_tidying(dll, name):
    """What the driver does in quiet moments: whole segments become free, one
    at a time, until there are enough. Then a large file stays in one piece."""
    parts = []
    for tidy in (False, True):
        disk = Disk(load(name), mixed=True)
        disk.log = None
        with writing(dll, disk) as (volume, writer):
            model, usage, rounds = Tree(volume), commit(dll, disk, writer), 0
            size, reserve, segments = usage.size, u32(usage.head, 24), u32(disk.data, 1024 + 68)
            enough = reserve + 6 + min(segments // 8, 512)
            contents = tree(volume)
            while tidy and dll.f2_is_worn(writer):
                before, rounds = usage, rounds + 1
                assert before.free < enough and rounds < segments, (before.free, enough, rounds)
                assert dll.f2_clean(writer, 1) == OK
                usage = commit(dll, disk, writer)
                assert usage.valid == before.valid and len(usage.nat) == len(before.nat)
                # A victim is at most half full, so this moves no more than it frees.
                old, new = (Counter((at - u.main) // BLOCKS_PER_SEGMENT for at in u.live) for u in (before, usage))
                gone = [count for segment, count in old.items() if segment not in new]
                assert gone and min(gone) <= BLOCKS_PER_SEGMENT // 2, gone
                assert len(usage.data.keys() - before.data.keys()) <= BLOCKS_PER_SEGMENT // 2
            if tidy:
                assert tree(volume) == contents == read_tree(dll, disk)[1]
                check_disk(dll, disk, model)
                left = Counter((at - usage.main) // BLOCKS_PER_SEGMENT for at in usage.live)
                small = [segment for segment, count in left.items()
                         if count <= BLOCKS_PER_SEGMENT // 2 and segment not in usage.current]
                assert usage.free >= enough or len(small) <= 6, (usage.free, enough, len(small))
            pages = min(dll.f2_free_blocks(writer) // 2, 3000)
            ino = create(dll, writer, 3, b"large")
            for at in range(0, pages, 256):
                write(dll, writer, ino, at * size, random.Random(at).randbytes(min(pages - at, 256) * size))
            commit(dll, disk, writer)
            parts.append(pieces(volume, volume.inode(ino), size))
    # A new volume has nothing to tidy.
    if name.startswith("worn "):
        assert rounds and parts[1] <= pages // BLOCKS_PER_SEGMENT + 2, (rounds, pages, parts)
        assert pages < 1000 or parts[1] < parts[0], (rounds, pages, parts)
    else:
        assert not rounds and parts[0] == parts[1] <= pages // BLOCKS_PER_SEGMENT + 2, (rounds, pages, parts)
    return rounds


def test_stale(dll, name):
    """Segments wait until somebody asks for them. Those that a change takes
    in the meantime are not named, and the others are not forgotten."""
    disk, rng, kept, reused = Disk(load(name), mixed=True), random.Random(name), 0, 0
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        commit(dll, disk, writer)
        units = BLOCKS_PER_SEGMENT * ((1 << u32(disk.data, 1040)) // BLOCK_SIZE)
        base, first = u32(disk.data, 1024 + 92) * units // BLOCKS_PER_SEGMENT, c.c_uint64()

        def put(text, now, count):
            ino, data = create(dll, writer, 3, text, now=now), rng.randbytes(count * units * BLOCK_SIZE // 2)
            model.create(3, text, ino, 0o100644, now)
            write(dll, writer, ino, 0, data, now=now)
            model.write(ino, 0, data, now)

        # Most of the free space, so that the logs come back to it later.
        part = dll.f2_free_blocks(writer) * 2 // BLOCKS_PER_SEGMENT // 4
        for step in range(2):
            for i in range(3):
                put(b"stale %d %d" % (step, i), NOW + step, part)
            assert dll.f2_commit(writer) == OK
            used = Usage(disk)
            for i in range(3):
                remove(dll, writer, 3, b"stale %d %d" % (step, i), now=NOW + step)
                model.remove(3, b"stale %d %d" % (step, i), NOW + step)
            assert dll.f2_commit(writer) == OK
            usage = Usage(disk)
            waiting = usage.empty - used.empty
            assert waiting
            # Another commit, and then changes that nobody has committed.
            put(b"stays %d" % step, NOW + step, 1)
            assert dll.f2_commit(writer) == OK
            waiting &= Usage(disk).empty
            start, taken, named, new = len(disk.log), set(), set(), 0
            while not taken & waiting and dll.f2_free_blocks(writer) > BLOCKS_PER_SEGMENT:
                put(b"new %d" % new, NOW + step, 1)
                new += 1
                taken = {(entry[0] - base) // units for entry in disk.log[start:] if entry and entry[0] >= base}
            reused += len(taken & waiting)
            while count := dll.f2_take_stale(writer, units, c.byref(first)):
                assert count == units and not (first.value - base) % units
                named.add((first.value - base) // units)
                disk.modified |= dict.fromkeys(range(first.value, first.value + count), DISCARDED)
            assert not named & taken and waiting - taken <= named, (named & taken, waiting - taken - named)
            kept += len(waiting - taken)
            disk.filled = None, set()  # Not every commit here went through commit().
            model.check(volume)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
            for i in range(new):
                remove(dll, writer, 3, b"new %d" % i, now=NOW + step)
                model.remove(3, b"new %d" % i, NOW + step)
            commit(dll, disk, writer)
    assert kept and reused, (kept, reused)
    return kept


def test_trim(dll, name):
    """The disk can hear about all free segments at any time. What the last
    commit or a later change uses is not among them."""
    disk, rng, total = Disk(load(name), mixed=True), random.Random(name), 0
    units = BLOCKS_PER_SEGMENT * ((1 << u32(disk.data, 1040)) // BLOCK_SIZE)
    base, first = u32(disk.data, 1024 + 92) * units // BLOCKS_PER_SEGMENT, c.c_uint64()

    def trim(writer):
        named, most = set(), rng.choice((1, 7, 1000))
        dll.f2_mark_stale(writer)
        while count := dll.f2_take_stale(writer, most * units, c.byref(first)):
            start, rest = divmod(first.value - base, units)
            found = set(range(start, start + count // units))
            assert not rest and len(found) <= most and not found & named, (first.value, count)
            named |= found
            disk.modified |= dict.fromkeys(range(first.value, first.value + count), DISCARDED)
        return named

    with writing(dll, disk) as (volume, writer):
        model, named = Tree(volume), trim(writer)
        model.check(volume)
        assert commit(dll, disk, writer).empty <= named
        for step in range(4):
            free, start = commit(dll, disk, writer).empty, len(disk.log)
            check_disk(dll, disk, model)
            random_changes(dll, writer, disk, model, rng, 20, NOW + step)
            random_names(dll, writer, model, rng, 20, NOW + step)
            taken = {(entry[0] - base) // units for entry in disk.log[start:] if entry and entry[0] >= base}
            named = trim(writer)
            assert named == free - taken, (sorted(named ^ (free - taken))[:9], sorted(taken)[:9])
            total += len(named)
            model.check(volume)
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
    return total


def test_access_lists(dll, name):
    """The same files as Linux made, below the same default access lists."""
    disk = Disk(load(name))
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        commit(dll, disk, writer)
        lists = lambda ino: (volume.inode(ino).mode, attributes(volume, ino))

        def chmod(ino, mode, status=OK):
            before, mode = volume.inode(ino).ctime, c.c_uint32(mode)
            assert dll.f2_set_status(writer, ino, c.byref(Status(permissions=c.pointer(mode)))) == status
            assert volume.inode(ino).ctime == before

        for i in range(5):
            folder = model.folders[3][b"list%d" % i]
            linux = dict(model.folders[folder])
            for text, mode, later in ((b"644", 0o100644, None), (b"444", 0o100444, None), (b"folder", 0o40755, None),
                                      (b"644 to 444", 0o100644, 0o444), (b"644 to 755", 0o100644, 0o755),
                                      (b"644 to 620", 0o100644, 0o620)):
                for extra in (b"", one_attribute(100)):
                    ino = create(dll, writer, folder, b"ours " + text + extra[:1], mode, entries=extra)
                    if later:
                        chmod(ino, later)
                    expected = lists(linux[text])
                    assert lists(ino) == (expected[0], expected[1] + extra), (i, text, lists(ino), expected)
            # Links have no lists, whether they were a file or a folder before.
            for mode in (0o100644, 0o40755):
                for size in (0, 100, 1000):
                    text = b"link %o %d" % (mode, size)
                    ino = create(dll, writer, folder, text, mode, entries=one_attribute(size) if size else b"")
                    symlink(dll, writer, folder, text, b"644", NOT_EMPTY if size == 1000 else OK)
                    if size < 1000:
                        assert lists(ino) == (0o120777, one_attribute(size) if size else b"")
                        assert not volume.inode(ino).xattr_nid
        commit(dll, disk, writer)
        # Attributes that do not fit next to the lists leave nothing behind.
        folder, used = model.folders[3][b"list4"], dll.f2_used_blocks(writer)
        most = 4 * 50 + (1 << u32(disk.data, 1040)) - 24 - 24 - 4
        create(dll, writer, 3, b"alone", entries=one_attribute(most))
        create(dll, writer, folder, b"with a list", entries=one_attribute(most), expected=UNSUPPORTED)
        remove(dll, writer, 3, b"alone")
        assert dll.f2_used_blocks(writer) == used
        # Lists that make no sense. New files are refused, and a change of the
        # permissions leaves the list alone.
        entry = lambda tag, value, *number: struct.pack("<HH" + "I" * len(number), tag, value, *number)
        owner, group, mask, other = entry(1, 7), entry(4, 5), entry(16, 7), entry(32, 5)
        whole, version = owner + group + mask + other, struct.pack("<I", 1)
        for value in (b"", version, struct.pack("<I", 2) + whole, version + owner + group, version + owner + other,
                      version + group + other, version + whole + other, version + owner + group + other + entry(2, 7, 5),
                      version + whole + entry(3, 7, 5), version + whole + entry(8, 7), version + whole + b"\x02\0"):
            raw = pack_attributes({(3, b""): value, (2, b""): value})
            folder = create(dll, writer, 3, b"broken", 0o40755, entries=raw)
            assert lists(folder)[1] == raw
            create(dll, writer, folder, b"new", expected=UNSUPPORTED)
            chmod(folder, 0o711)
            assert lists(folder) == (0o40711, raw)
            remove(dll, writer, 3, b"broken")
        commit(dll, disk, writer)


def test_label(dll, name):
    """Both superblocks get the new name and stay as they are otherwise. One
    of them is good at any time."""
    base = load(name)
    size = 1 << u32(base, 1040)
    checked = u32(base, 1024 + 2180) & 0x800
    before, tests = read_tree(dll, Disk(base)), 0

    def mounted(disk):
        with opened(dll, disk) as volume:
            return volume.volume_info()[1]

    def supers(disk):
        return [disk.bytes_at(at, size) for at in (0, size)]

    def plain(raw):
        assert not checked or u32(raw, 1024 + 3068) == crc32(raw[1024:1024 + 3068])
        return raw[:1024 + 124] + raw[1024 + 1148:1024 + 3068] + raw[1024 + 3072:]

    disk = Disk(base)
    old, original = mounted(disk), supers(disk)
    with writing(dll, disk) as (volume, writer):
        def rename_to(raw, expected=OK, units=None):
            raw = raw.encode("utf-16-le") if type(raw) is str else raw
            status = dll.f2_set_label(writer, raw, len(raw) // 2 if units is None else units)
            assert status == expected, (raw, status)

        for bad in ("x" * 33, "a\nb", "a\0b", "del\x7f", b"\0\xd8", b"a\0\0\xdc", b"\0\xd8a\0"):
            rename_to(bad, UNSUPPORTED)
        assert not disk.log and mounted(disk) == old, "a refused name changed something"
        for label in ("backup", "내 디스크 1", "\U0001f4be" * 16, "", "x" * 32, "a"):
            start = len(disk.log)
            rename_to(label)
            assert volume.volume_info()[1] == label
            epochs, current = disk.log[start:], []
            assert [epochs.index(None), len(epochs)] == [size // BLOCK_SIZE, 2 * size // BLOCK_SIZE + 2]
            stored = supers(disk)
            assert stored[0] == stored[1] or original[0] != original[1]
            for raw, first in zip(stored, original):
                assert plain(raw) == plain(first)
                assert raw[1148:2172].decode("utf-16-le").split("\0", 1)[0] == label
            assert mounted(disk) == label and read_tree(dll, disk) == before
            tests += 1

    # A power cut anywhere, also within the sectors of a block.
    disk = Disk(base)
    with writing(dll, disk) as (volume, writer):
        assert dll.f2_set_label(writer, "after".encode("utf-16-le"), 5) == OK
    done = {}
    for entry in disk.log:
        if entry is None:
            continue
        block, raw = entry
        for cut in range(0, BLOCK_SIZE + 1, 512):
            was = done.get(block, base[block * BLOCK_SIZE:(block + 1) * BLOCK_SIZE])
            torn = Disk(base, done | {block: raw[:cut] + was[cut:]})
            label = mounted(torn)
            assert label in (old, "after") or not checked and set(label) <= set(old + "after"), label
            assert read_tree(dll, torn) == before
            tests += 1
        done[block] = raw

    # A damaged copy is left alone.
    for bad in (0, 1):
        data = bytearray(base)
        data[bad * size + 1024] ^= 1
        disk = Disk(bytes(data))
        with writing(dll, disk) as (volume, writer):
            assert dll.f2_set_label(writer, "one".encode("utf-16-le"), 3) == OK
        assert mounted(disk) == "one" and disk.bytes_at(bad * size, size) == bytes(data[bad * size:(bad + 1) * size])

    for fail in range(100):
        disk = Disk(base)
        with writing(dll, disk) as (volume, writer):
            disk.fail_after = fail
            status = dll.f2_set_label(writer, "after".encode("utf-16-le"), 5)
            assert status in (OK, IO)
            assert dll.f2_set_label(writer, b"", 0) == status or status == OK
        disk.fail_after = None
        assert mounted(disk) in (old, "after") and read_tree(dll, disk) == before
        if status == OK:
            break
    assert 5 < fail < 99, fail
    return tests


def test_compressed(dll, name):
    """A change turns its cluster into plain pages. The others stay packed."""
    disk, rng, opened_clusters = Disk(load(name)), random.Random(name), 0
    size = 1 << u32(disk.data, 1040)
    with writing(dll, disk) as (volume, writer):
        model, usage, now = Tree(volume), commit(dll, disk, writer), NOW
        packed = [node for node, _, _ in model.files.values() if node.cluster_pages]
        assert packed

        def step(action, ino, *arguments):
            nonlocal usage, now
            now += 1
            {"write": write, "resize": resize}[action](dll, writer, ino, *arguments, now=now)
            getattr(model, action)(ino, *arguments, now)
            model.files[ino][1].check(volume, volume.inode(ino))
            before, usage = usage, commit(dll, disk, writer)
            check_disk(dll, disk, model)
            return before, usage

        def marks(usage, ino):
            """Clusters of this file that are still compressed."""
            raw = usage.inodes[ino]
            place, found, todo = Geometry(raw, usage.features), 0, []
            found += struct.unpack_from(f"<{place.slots}I", raw, place.start).count(COMPRESSED)
            for i, level in enumerate((0, 0, 1, 1, 2)):
                todo.append((u32(raw, place.nids + 4 * i), level))
            while todo:
                nid, level = todo.pop()
                if nid:
                    below = struct.unpack_from(f"<{usage.pointers}I", usage.read_block(usage.nat[nid][2]))
                    found += below.count(COMPRESSED) if not level else 0
                    todo += [(child, level - 1) for child in below] if level else []
            return found

        for node in packed:
            ino, cluster, end = node.ino, node.cluster_pages * size, model.files[node.ino][1].size
            count = marks(usage, ino)
            # One byte opens one cluster at most, and another one there none.
            at = rng.randrange(end)
            before, after = step("write", ino, at, b"!")
            assert 0 <= count - marks(after, ino) <= 1
            opened_clusters += count - marks(after, ino)
            count = marks(after, ino)
            step("write", ino, at // cluster * cluster, rng.randbytes(10))
            assert marks(usage, ino) == count
            # Across two clusters, past the end, and with a gap.
            step("write", ino, max(0, end // cluster * cluster - 5), rng.randbytes(2 * size))
            step("write", ino, model.files[ino][1].size, rng.randbytes(3 * size + 1))
            step("write", ino, model.files[ino][1].size + 2 * cluster + 7, b"far")
            # Cut within a cluster, at its start, and all of it.
            end = model.files[ino][1].size
            for new in (end // 2 + 1, max(0, end // 2 - cluster) // cluster * cluster, 1, 0):
                step("resize", ino, new)
            assert not marks(usage, ino) and usage.blocks[ino] == 1 + bool(node.xattr_nid)
            step("write", ino, 0, rng.randbytes(cluster + 5))
            last = largest_size(size, node)
            write(dll, writer, ino, last - 5, b"large", now=now)
            write(dll, writer, ino, last - 4, b"large", UNSUPPORTED)
            data, done, big = (c.c_uint8 * 5)(), c.c_uint32(), volume.inode(ino)
            assert big.size == last
            assert dll.f2_read(volume.handle, c.byref(big), last - 5, data, 5, c.byref(done)) == OK
            assert bytes(data) == b"large"
            model.files[ino][1].size = last
            step("resize", ino, cluster + 5)
            blocks = c.c_uint64()
            assert dll.f2_missing_blocks(writer, ino, 4 * cluster, c.byref(blocks)) == OK
            place, pages = geometry(disk, node), 4 * node.cluster_pages
            nodes = max(0, pages - place.slots + place.direct - 1) // place.direct
            assert blocks.value == pages + nodes - (cluster + 5 + size - 1) // size
    # Without a place for the plain pages, nothing changes.
    disk = Disk(claim_reserve(Disk(load(name)), lambda free, size: free))
    with writing(dll, disk) as (volume, writer):
        ino, done, when, data = create(dll, writer, 3, b"filler"), c.c_uint32(), c.byref(Time(NOW, 0)), bytes(size)
        at = status = 0
        while status == OK:
            status = dll.f2_write(writer, ino, at, data, size, when, c.byref(done))
            at += done.value
        assert status == FULL and at
        model = Tree(volume)
        for node in packed:
            before = tree(volume)
            write(dll, writer, node.ino, 0, b"x", FULL)
            assert tree(volume) == before
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
    # Linux can give back the blocks that compression saves. It does not write
    # to such a file any more, and the engine only deletes it.
    disk = Disk(load(name))
    node = next(n for n in packed if n.size <= n.addresses * size)
    place, saved = geometry(disk, node), u32(disk.bytes_at(node.block * size, size), 384)

    def release(raw):
        for at in range(place.start, place.start + 4 * place.slots, 4):
            if u32(raw, at) == RESERVED:
                struct.pack_into("<I", raw, at, 0)
        struct.pack_into("<Q", raw, 24, u32(raw, 24) - saved)
        struct.pack_into("<Q", raw, 384, 0)
        raw[3] |= 0x80

    rewrite_inode(disk, node, release, size)
    fewer = lambda head, _: struct.pack_into("<Q", head, 16, u32(head, 16) - saved)
    disk = Disk(change_checkpoint(disk, fewer))
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        assert saved and node.ino in [n.ino for n in model.refused] and node.ino not in model.files
        write(dll, writer, node.ino, 0, b"x", UNSUPPORTED)
        resize(dll, writer, node.ino, 0, UNSUPPORTED)
        commit(dll, disk, writer)
        model.check(volume)
        parent, text = next((i, n) for i, f in model.folders.items() for n, child in f.items() if child == node.ino)
        remove(dll, writer, parent, text)
        model.remove(parent, text)
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
    return opened_clusters


def attributes(volume, ino, expected=OK):
    raw, used, node = (c.c_uint8 * 32768)(), c.c_uint32(), volume.inode(ino)
    status = volume.dll.f2_xattrs(volume.handle, c.byref(node), raw, len(raw), c.byref(used))
    assert status == expected, ("attributes", ino, status)
    return bytes(raw[:used.value])


def pack_attributes(entries):
    raw = b""
    for (space, name), value in entries.items():
        entry = struct.pack("<BBH", space, len(name), len(value)) + name + value
        raw += entry + bytes(-len(entry) % 4)
    return raw


def test_attributes(dll, name):
    """Attributes move between the inode and a node of their own. All others
    of the file, also those that Windows does not see, stay as they are."""
    disk, rng, moves = Disk(load(name), mixed=True), random.Random(name), 0
    size = 1 << u32(disk.data, 1040)
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        usage = commit(dll, disk, writer)
        inos = [ino for ino, info in model.info.items() if info["kind"] in (DIR, FILE) and not info["unsupported"]]
        first = {ino: attributes(volume, ino) for ino in inos}
        chosen = [ino for ino in inos if first[ino]][:6] + rng.sample(inos, min(6, len(inos)))
        expected, own = dict(first), {ino: {} for ino in chosen}

        def put(ino, now, status=OK):
            raw = first[ino] + pack_attributes(own[ino])
            code = dll.f2_set_xattrs(writer, ino, raw, len(raw), c.byref(Time(now, 700)))
            assert code == status, ("set attributes", ino, len(raw), code)
            if status == OK:
                expected[ino] = raw
                model.touch(ino, now, ("ctime",))
                model.info[ino]["xattr_nid"] = volume.inode(ino).xattr_nid  # Checked below.

        for step in range(12):
            now = NOW + step
            for ino in chosen:
                node = volume.inode(ino)
                room = 4 * node.xattr_words + size - 24 - 24 - 4
                key = 1, b"key %d" % rng.randrange(9)
                own[ino].pop(key, None)
                left = room - len(first[ino]) - len(pack_attributes(own[ino])) - 4 - len(key[1]) - 3
                if rng.random() < 0.7 and left > 0:
                    own[ino][key] = rng.randbytes(rng.choice((0, 1, 40, 200, left, rng.randrange(left + 1))) % (left + 1))
                put(ino, now)
                # Exactly full is fine, one word more is not.
                if step == 6:
                    saved, own[ino] = own[ino], {}
                    rest = room - len(first[ino]) - 4 - 1
                    own[ino][1, b"x"] = bytes([7]) * (rest - (rest + 1) % 4 + 4)
                    put(ino, now, UNSUPPORTED)
                    own[ino] = saved
            assert {ino: attributes(volume, ino) for ino in inos} == expected
            before, usage = usage, commit(dll, disk, writer)
            check_disk(dll, disk, model)
            with opened(dll, disk.copy()) as again:
                assert {ino: attributes(again, ino) for ino in inos} == expected
                for ino in chosen:
                    node = again.inode(ino)
                    needed = 24 + len(expected[ino]) + 4 if expected[ino] else 0
                    assert bool(node.xattr_nid) == (needed > 4 * node.xattr_words) or not own[ino] and step == 0
                    moves += bool(u32(before.inodes[ino], 76)) != bool(node.xattr_nid)
        # Names go twice, entries without a space, and lengths past the end.
        for bad in (pack_attributes({(1, b"a"): b"1"}) * 2, b"\0\1\0\0abcd", b"\1\1\xff\0a", b"\1\2\0\0a\0\0\0",
                    pack_attributes({(1, b"a"): b"1"}) + bytes(4)):
            assert dll.f2_set_xattrs(writer, chosen[0], bad, len(bad), c.byref(Time(NOW, 0))) == UNSUPPORTED
        links = [ino for ino, info in model.info.items() if info["kind"] == SYMLINK]
        for ino in links[:1]:
            assert dll.f2_set_xattrs(writer, ino, b"", 0, c.byref(Time(NOW, 0))) == UNSUPPORTED
        for ino in chosen:
            first[ino], own[ino] = b"", {}
            put(ino, NOW + 20)
        assert not any(attributes(volume, ino) for ino in chosen)
        usage = commit(dll, disk, writer)
        check_disk(dll, disk, model)
        assert not any(u32(usage.inodes[ino], 76) for ino in chosen)
    assert moves > 1, moves
    return moves


def test_new_attributes(dll, name):
    """A new file has all its attributes, or there is no new file."""
    data, bad = load(name), pack_attributes({(1, b"a"): b"1"})
    size = 1 << u32(data, 1040)
    room = 200 + size - 24 - 24 - 4
    disk = Disk(data, mixed=name.startswith("worn"))
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        top = create(dll, writer, 3, b"new attributes", 0o40755)
        model.create(3, b"new attributes", top, 0o40755, NOW)
        for i, length in enumerate((0, 8, INODE_ENTRIES, INODE_ENTRIES + 4, room, room + 4) * 2):
            text, mode = b"%d" % i, 0o100644 if i < 6 else 0o40755
            entries, used = one_attribute(length) if length else b"", dll.f2_used_blocks(writer)
            ino = create(dll, writer, top, text, mode, OK if length <= room else UNSUPPORTED, entries=entries)
            assert dll.f2_used_blocks(writer) - used == (1 + (length > INODE_ENTRIES) if ino else 0), length
            if ino:
                model.create(top, text, ino, mode, NOW, entries=entries)
            if ino and i % 2 and i < 6:
                write(dll, writer, ino, 0, text * 3000)
                model.write(ino, 0, text * 3000)
        for wrong in (bad * 2, b"\0\1\0\0abcd", b"\1\1\xff\0a", bad + bytes(4)):
            create(dll, writer, top, b"wrong", expected=UNSUPPORTED, entries=wrong)
        create(dll, writer, top, b"1", expected=EXISTS, entries=bad)
        model.check(volume)
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
        for text, ino in sorted(model.folders[top].items()):
            used, kept = dll.f2_used_blocks(writer), len(model.attributes[ino]) > INODE_ENTRIES
            remove(dll, writer, top, text)
            assert used - dll.f2_used_blocks(writer) >= 1 + kept
            model.remove(top, text)
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
    last = disk
    # A name must find eight blocks. With its attributes, a file needs the
    # room for them on top, and that shows only after the inode is there.
    undone = 0
    for spare in range(7, 12):
        share = lambda head, _: struct.pack_into("<Q", head, 8, struct.unpack_from("<Q", head, 16)[0] + spare)
        disk = Disk(change_checkpoint(last, share), mixed=name.startswith("worn"))
        with writing(dll, disk) as (volume, writer):
            model, used = Tree(volume), dll.f2_used_blocks(writer)
            for text, entries, least in (b"many", one_attribute(1000), 9), (b"few", bad, 8), (b"none", b"", 8):
                free = spare - (dll.f2_used_blocks(writer) - used)
                before = dll.f2_used_blocks(writer)
                status = OK if free >= least else FULL
                ino = create(dll, writer, 3, text, expected=status, entries=entries)
                if ino:
                    model.create(3, text, ino, 0o100644, NOW, entries=entries)
                else:
                    assert dll.f2_used_blocks(writer) == before
                    undone += free == 8
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
    assert undone, undone
    return undone


def test_cleaning_at_the_limit(dll, name):
    """Without a free segment to spare, only as much moves as has a place."""
    disk, rng, total = Disk(load(name), mixed=True), random.Random(5), 0
    for step in range(4):
        disk.log = None
        with writing(dll, disk) as (volume, writer):
            model = Tree(volume)
            usage = commit(dll, disk, writer)
            if step:
                # Small files, so that a block of data takes a node along.
                folder = create(dll, writer, 3, b"small %d" % step, 0o40755)
                model.create(3, b"small %d" % step, folder, 0o40755, NOW)
                count = min(3000, dll.f2_free_blocks(writer) // 4)
                for i in range(count):
                    ino = create(dll, writer, folder, b"%d" % i)
                    model.create(folder, b"%d" % i, ino, 0o100644, NOW)
                    data = rng.randbytes(usage.size)
                    write(dll, writer, ino, 0, data)
                    model.write(ino, 0, data)
                commit(dll, disk, writer)
                for i in rng.sample(range(count), count // 2):
                    remove(dll, writer, folder, b"%d" % i)
                    model.remove(folder, b"%d" % i)
                usage = commit(dll, disk, writer)
        disk = Disk(claim_reserve(disk, lambda free, size: 2 * free), mixed=True)
        disk.log = None
        with writing(dll, disk) as (volume, writer):
            free = commit(dll, disk, writer).free
            for _ in range(200):
                status = dll.f2_clean(writer, 1 << 20)
                assert status in (OK, FULL), status
                after = commit(dll, disk, writer)
                assert after.free >= free, (step, free, after.free)
                if status == FULL:
                    break
                free, total = after.free, total + 1
            check_disk(dll, disk, model)
        disk = Disk(claim_reserve(disk, lambda free, size: free // 2), mixed=True)
    assert total, total


def test_cleaning_without_room(dll, name):
    """Hardly a free segment is left, and each block of data takes a node along
    when it moves. Cleaning has to stop before the commit runs out of room."""
    disk, now, done = Disk(load(name), mixed=True), c.byref(Time(NOW, 700)), c.c_uint32()
    segments, rounds = u32(disk.data, 1024 + 68), 0
    disk = Disk(claim_reserve(disk, lambda free, size: 2, (segments - 6) * BLOCKS_PER_SEGMENT), mixed=True)
    disk.log = None
    with writing(dll, disk) as (volume, writer):
        model, rng = Tree(volume), random.Random(2)
        size = commit(dll, disk, writer).size
        folder, big = create(dll, writer, 3, b"all small", 0o40755), create(dll, writer, 3, b"in between")
        model.create(3, b"all small", folder, 0o40755, NOW)
        disk.live = set()
        for i in range(1 << 20):
            text, ino = b"%d" % i, c.c_uint32()
            status = dll.f2_create(writer, folder, text, len(text), c.byref(Owner(0, 0, 0o100644)), None, 0, now,
                                   c.byref(ino))
            if status != OK:
                break
            model.create(folder, text, ino.value, 0o100644, NOW, 0, 0)
            data = rng.randbytes(size)
            status = dll.f2_write(writer, ino, 0, data, size, now, c.byref(done))
            model.write(ino.value, 0, data[:done.value])
            if status == OK:
                status = dll.f2_write(writer, big, i * size, data, size, now, c.byref(done))
            if status != OK:
                break
            if i % 500 == 0:
                assert dll.f2_commit(writer) == OK
        assert status == FULL, status
        commit(dll, disk, writer)
        remove(dll, writer, 3, b"in between")
        usage = commit(dll, disk, writer)
        assert usage.free < 8 and usage.slack(False) > 4 * BLOCKS_PER_SEGMENT, (usage.free, usage.slack(False))
        while (status := dll.f2_clean(writer, 1 << 20)) == OK:
            rounds += 1
            usage = commit(dll, disk, writer)
        assert status == FULL and rounds, (status, rounds)
        usage = commit(dll, disk, writer)
        assert usage.slack(False) <= 3 * BLOCKS_PER_SEGMENT, (usage.free, usage.slack(False), usage.slack(True))
        check_disk(dll, disk, model)
    return rounds


def test_cleaning_when_full(dll, name):
    """With cleaning, a worn volume takes what it promises."""
    disk, done, now = Disk(load(name), mixed=True), c.c_uint32(), c.byref(Time(NOW, 700))
    disk.log = None
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        size, reserve = 1 << u32(disk.data, 1040), u32(commit(dll, disk, writer).head, 24)
        promised, cleaned, wrote = dll.f2_free_blocks(writer), 0, 0
        ino = create(dll, writer, 3, b"filler")
        model.create(3, b"filler", ino, 0o100644, NOW)
        for i in range(1 << 20):
            data = struct.pack("<I", i) * (size // 4)
            for tries in range(20):
                status = dll.f2_write(writer, ino, i * size, data, size, now, c.byref(done))
                if status != FULL or not make_room(dll, disk, writer, tries):
                    break
                cleaned += tries > 0
            if status != OK:
                break
            model.write(ino, i * size, data, NOW)
            wrote += 1
        assert status == FULL and not disk.misplaced, status
        usage = commit(dll, disk, writer)
        check_disk(dll, disk, model)
        assert promised - promised // 100 - 8 <= wrote <= promised + 10 * BLOCKS_PER_SEGMENT, (wrote, promised)
        assert usage.free >= reserve // 2 and dll.f2_free_blocks(writer) <= BLOCKS_PER_SEGMENT, usage.free
        # Files can change all the same, and nothing is lost.
        rng = random.Random(4)
        for i in range(400):
            at, data = rng.randrange(wrote) * size, rng.randbytes(size)
            for tries in range(20):
                status = dll.f2_write(writer, ino, at, data, size, now, c.byref(done))
                if status != FULL or not make_room(dll, disk, writer, tries):
                    break
            assert status == OK, (i, status)
            model.write(ino, at, data, NOW)
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
    return wrote


def test_promise(dll, name):
    """Holes that a mapping may fill later get their blocks, whatever other
    files want. The driver asks for them before it allows the mapping."""
    disk, done, now = Disk(load(name), mixed=True), c.c_uint32(), c.byref(Time(NOW, 700))
    disk.log, missing = None, c.c_uint64()
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        if b"reserved.bin" in model.folders[3]:
            remove(dll, writer, 3, b"reserved.bin")
            model.remove(3, b"reserved.bin")
        size = commit(dll, disk, writer).size
        free, addresses = dll.f2_free_blocks(writer), volume.inode(3).addresses
        assert free > 40, free
        # Contents in the inode, one block, the first nodes and many of them.
        for pages in (0, 1, 5, 930, 930 + 1018, 930 + 2 * 1018 + 1, free // 3):
            if pages > free // 2:
                continue
            ino = create(dll, writer, 3, b"holes")
            resize(dll, writer, ino, pages * size)
            assert dll.f2_missing_blocks(writer, ino, pages * size, c.byref(missing)) == OK
            before = dll.f2_used_blocks(writer)
            for page in range(pages):
                write(dll, writer, ino, page * size, b"x")
            assert dll.f2_used_blocks(writer) - before == missing.value, (pages, missing.value)
            assert dll.f2_missing_blocks(writer, ino, pages * size, c.byref(missing)) == OK and not missing.value
            assert dll.f2_missing_blocks(writer, ino, pages * size + 1, c.byref(missing)) == OK
            assert missing.value <= 5 and (pages or not missing.value), (pages, missing.value)
            remove(dll, writer, 3, b"holes")
            commit(dll, disk, writer)
        assert dll.f2_missing_blocks(writer, 3, 0, c.byref(missing)) == UNSUPPORTED

        pages = dll.f2_free_blocks(writer) // 3
        ino = create(dll, writer, 3, b"mapped")
        model.create(3, b"mapped", ino, 0o100644, NOW)
        resize(dll, writer, ino, pages * size)
        model.resize(ino, pages * size)
        write(dll, writer, ino, 7 * size, b"y" * size)
        model.write(ino, 7 * size, b"y" * size)
        assert dll.f2_missing_blocks(writer, ino, pages * size, c.byref(missing)) == OK
        free = dll.f2_free_blocks(writer)
        dll.f2_promise(writer, missing.value)
        assert dll.f2_free_blocks(writer) == free - missing.value
        # Contents and names stop where the promise begins.
        filler, taken = create(dll, writer, 3, b"filler"), 0
        model.create(3, b"filler", filler, 0o100644, NOW)
        for tries in range(40):
            while (status := dll.f2_write(writer, filler, taken * size, b"f" * size, size, now, c.byref(done))) == OK:
                model.write(filler, taken * size, b"f" * size)
                taken += 1
            if status != FULL or not make_room(dll, disk, writer, tries):
                break
        assert status == FULL and dll.f2_free_blocks(writer) == 0, (status, dll.f2_free_blocks(writer))
        assert taken > (free - missing.value) * 9 // 10 - 20, (taken, free, missing.value)
        create(dll, writer, 3, b"one more", expected=FULL)
        # Every page of the mapping still finds a place, in any order.
        left, order = missing.value, list(range(pages))
        random.Random(name).shuffle(order)
        for i, page in enumerate(order):
            before, data = dll.f2_used_blocks(writer), struct.pack("<I", page) * (size // 4)
            dll.f2_promise(writer, 0)
            for tries in range(20):
                status = dll.f2_write(writer, ino, page * size, data, size, now, c.byref(done))
                if status != FULL or not make_room(dll, disk, writer, tries):
                    break
            assert status == OK, (i, page, status)
            model.write(ino, page * size, data)
            left -= dll.f2_used_blocks(writer) - before
            dll.f2_promise(writer, max(left, 0))
        assert left == 0, left
        commit(dll, disk, writer)
        check_disk(dll, disk, model)
    return pages


def test_not_movable(dll, name):
    """Pinned files stay where they are, and so do blocks with a wrong owner."""
    base = Disk(load(name), mixed=True)
    size = 1 << u32(base.data, 1040)
    with opened(dll, base) as volume:
        model, usage = Model(volume), Usage(base)
    others = {(at - usage.main) // BLOCKS_PER_SEGMENT for at in usage.live} - usage.current.keys()
    place = lambda node: u32(base.bytes_at(node.block * size, size), node.data_start)
    files = [n for n, _, _ in model.files.values() if n.size and not n.inline_data and not n.sparse and
             n.addresses and place(n) and (place(n) - usage.main) // BLOCKS_PER_SEGMENT in others]
    assert len(files) > 10, len(files)
    for damage in ("pinned", "version", "kind"):
        disk, fixed = base.copy(), set()
        for node in files[::4]:
            segment, bit = divmod(place(node) - usage.main, BLOCKS_PER_SEGMENT)
            if damage != "pinned":
                count = usage.size // usage.summary_size()
                at = (usage.ssa + segment // count) * size + segment % count * usage.summary_size()
                at += bit * 7 + 4 if damage == "version" else usage.summary_size() - 5
                block = bytearray(disk.bytes_at(at // BLOCK_SIZE * BLOCK_SIZE, BLOCK_SIZE))
                block[at % BLOCK_SIZE] = usage.summary(segment)[bit * 7 + 4] ^ 0x55 if damage == "version" else 1
                disk.modified[at // BLOCK_SIZE] = bytes(block)
            else:
                rewrite_inode(disk, node, lambda raw: raw.__setitem__(3, raw[3] | 0x40), size)
            fixed.add((node.ino, place(node)))
        with writing(dll, disk) as (volume, writer):
            for _ in range(100):
                status = dll.f2_clean(writer, 1024)
                assert status in (OK, FULL) and dll.f2_commit(writer) == OK, status
                if status == FULL:
                    break
            # The same segments are not tried again and again.
            assert status == FULL == dll.f2_clean(writer, 1024) and not dll.f2_is_changed(writer, 0)
            for ino, at in fixed:
                node = volume.inode(ino)
                assert u32(disk.bytes_at(node.block * size, size), node.data_start) == at, ino
            if damage == "pinned":
                model.check(volume)
                Usage(disk)


def test_segments(dll, name):
    """Cross segments, fill the volume, keep changing it and take the space back."""
    disk, rng = Disk(load(name), mixed=True), random.Random(1)
    disk.log = None
    done = c.c_uint32()
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        node = largest(model)
        size = min(node.size, 4 << 20)
        assert size >= 1 << 16, size
        if b"reserved.bin" in model.tree:
            ino = model.tree[b"reserved.bin"][0][FIELD_NAMES.index("ino")]
            resize(dll, writer, ino, 0)
            model.resize(ino, 0)
        first = commit(dll, disk, writer)
        reserve, share = u32(first.head, 24), struct.unpack_from("<Q", first.head, 8)[0]

        def fill(offset, now, size=size):
            """Returns how much of it found a place."""
            data = rng.randbytes(size)
            status = dll.f2_write(writer, node.ino, offset, data, size, c.byref(Time(now, 700)), c.byref(done))
            assert status == (OK if done.value == size else FULL) and not disk.misplaced, status
            model.write(node.ino, offset, data[:done.value], now)
            return done.value

        for step in range(3):
            # Blocks of the last checkpoint and of this one are both in use
            # until the commit, which must still have room for its nodes.
            rounds = 0
            while fill(rounds * size, NOW + step) == size:
                rounds += 1
                assert rounds < 5000, "the volume never fills up"
            assert rounds > 1, rounds
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
            resize(dll, writer, node.ino, size, now=NOW + step)
            model.resize(node.ino, size, NOW + step)
            commit(dll, disk, writer)

        # Grow until a commit does not bring any space back either. Only what
        # the logs keep for themselves may be left of the user's share.
        full = commit(dll, disk, writer)
        promised, start = dll.f2_free_blocks(writer), model.files[node.ino][1].size
        while fill(model.files[node.ino][1].size, NOW + 5):
            full = commit(dll, disk, writer)
        full = commit(dll, disk, writer)
        check_disk(dll, disk, model)
        grown = (model.files[node.ino][1].size - start) // full.size
        assert promised - promised // 400 - 8 <= grown <= promised + 12 * BLOCKS_PER_SEGMENT, (promised, grown)
        assert full.free >= min(reserve, first.free), (full.free, reserve)
        assert share - full.valid < 6 * BLOCKS_PER_SEGMENT, (share, full.valid, full.free)
        assert dll.f2_free_blocks(writer) <= 1

        # Files can change all the same. Their old blocks come back.
        disk.live, full_twice = set(), 0
        end = model.files[node.ino][1].size
        for i in range(300):
            at, count = rng.randrange(end - 9000), rng.choice((1, 100, 9000))
            wrote = fill(at, NOW + 5, count)
            if wrote < count:
                assert dll.f2_commit(writer) == OK
                assert fill(at + wrote, NOW + 5, count - wrote) == count - wrote
                full_twice += 1
            if i % 100 == 99:
                usage = commit(dll, disk, writer)
                check_disk(dll, disk, model)
                assert usage.free >= reserve // 2, (usage.free, reserve)
                disk.live = set()

        # Names fit until they find no room either. The commit still works.
        owner, when, names = c.byref(Owner(0, 0, 0o100644)), c.byref(Time(NOW + 5, 700)), []
        for i in range(4000):
            text, ino = b"full %d" % i, c.c_uint32()
            status = dll.f2_create(writer, 3, text, len(text), owner, None, 0, when, c.byref(ino))
            if status != OK:
                break
            names.append(text)
            model.create(3, text, ino.value, 0o100644, NOW + 5, 0, 0)
        assert status == FULL, status
        full = commit(dll, disk, writer)
        check_disk(dll, disk, model)
        assert full.free >= reserve // 2, (full.free, reserve)
        # Removing them one by one is possible then, too.
        disk.live = set()
        for text in names[:300]:
            remove(dll, writer, 3, text, now=NOW + 5)
            model.remove(3, text, NOW + 5)
            assert dll.f2_commit(writer) == OK
        full = commit(dll, disk, writer)
        check_disk(dll, disk, model)
        # The file can still give its blocks back, in many small steps.
        end = model.files[node.ino][1].size
        disk.live = set()
        for i in range(600):
            end -= 1
            resize(dll, writer, node.ino, end, now=NOW + 6)
            assert dll.f2_commit(writer) == OK
        model.resize(node.ino, end, NOW + 6)
        usage = check_disk(dll, disk, model)
        assert usage.free >= reserve // 2, (usage.free, reserve)
        resize(dll, writer, node.ino, 5000, now=NOW + 7)
        model.resize(node.ino, 5000, NOW + 7)
        assert commit(dll, disk, writer).free > reserve
        ino = create(dll, writer, 3, b"new")
        model.create(3, b"new", ino, 0o100644, NOW)
        remove(dll, writer, 3, b"new")
        model.remove(3, b"new")
        # With enough free segments, new ones are filled in order again.
        assert ino and dll.f2_commit(writer) == OK
        disk.live = set()
        for i in range(-(-(BLOCKS_PER_SEGMENT + 1) * first.size // size)):
            assert fill(0, NOW + 8) == size and dll.f2_commit(writer) == OK
        usage = commit(dll, disk, writer)
        check_disk(dll, disk, model)
        assert not usage.head[177], usage.head[176:182]


def checkpoint_head(disk):
    return newest_pack(disk)[1]


def test_refused_files(dll, name):
    data = load(name)
    size = 1 << u32(data, 1040)
    changes = {
        "pinned": lambda raw: raw.__setitem__(3, raw[3] | 0x40),
        "immutable": lambda raw: raw.__setitem__(80, raw[80] | 0x10),
        "append only": lambda raw: raw.__setitem__(80, raw[80] | 0x20),
        "device alias": lambda raw: raw.__setitem__(83, raw[83] | 0x80),
    }
    for change in changes.values():
        disk = Disk(data)
        with opened(dll, disk) as volume:
            node = largest(Model(volume))
        rewrite_inode(disk, node, change, size)
        with writing(dll, disk) as (volume, writer):
            for ino in (node.ino, 3):
                write(dll, writer, ino, 0, b"x", UNSUPPORTED)
                resize(dll, writer, ino, 0, UNSUPPORTED)
            commit(dll, disk, writer)
    disk = Disk(data)
    with writing(dll, disk) as (volume, writer):
        write(dll, writer, node.ino, 1 << 63, b"x", UNSUPPORTED)
        write(dll, writer, node.ino, (1 << 64) - 1, b"xy", UNSUPPORTED)
        resize(dll, writer, node.ino, (1 << 64) - 1, UNSUPPORTED)
        write(dll, writer, node.ino, node.size, b"")
        commit(dll, disk, writer)
        assert volume.inode(node.ino).size == node.size


def test_quotas(dll, name):
    """Limits and times, and entries that are not as expected."""
    base = Disk(load(name))
    with writing(dll, base) as (volume, writer):
        model = Tree(volume)
        usage = commit(dll, base, writer)
    base, size = base.flat(), usage.size
    alice, inodes, space = model.folders[3][b"alice"], *(usage.quotas[0][1000][i] for i in (2, 5))
    plain, inline = (model.folders[alice][text] for text in (b"plain.bin", b"inline.txt"))

    def edit(kind, number, values):
        data = bytearray(base.data)
        for i, value in values.items():
            struct.pack_into("<Q", data, usage.quota_places[kind, number] + 8 + 8 * i, value)
        return Disk(bytes(data))

    # Nobody stops at a limit here, like root on Linux. The time above a soft
    # limit is Linux's business until it is over.
    soft = (space - 2 * size) // 1024
    disk = edit(0, 1000, {0: 1, 1: inodes - 1, 3: 1, 4: soft, 6: 111, 7: 222})
    with writing(dll, disk) as (volume, writer):
        entry = lambda: commit(dll, disk, writer).quotas[0][1000]
        write(dll, writer, plain, space, b"x")
        create(dll, writer, alice, b"one more")
        assert entry() == [1, inodes - 1, inodes + 1, 1, soft, space + size, 111, 222]
        resize(dll, writer, plain, soft * 1024 + 1)
        remove(dll, writer, alice, b"one more")
        assert entry() == [1, inodes - 1, inodes, 1, soft, space - size, 111, 222]
        resize(dll, writer, plain, soft * 1024)
        remove(dll, writer, alice, b"inline.txt")
        assert entry() == [1, inodes - 1, inodes - 1, 1, soft, space - 2 * size, 0, 0]

    # Nothing belongs to user 0 any more. An entry of zeros would be a free one.
    with opened(dll, base.copy()) as volume:
        root = volume.inode(3)
    disk, (_, _, count, _, _, used, _, _) = edit(0, 1000, {2: inodes + 1, 5: space + size}), usage.quotas[0][0]
    struct.pack_into("<Q", data := bytearray(disk.data), usage.quota_places[0, 0] + 24, count - 1)
    struct.pack_into("<Q", data, usage.quota_places[0, 0] + 48, used - size)
    rewrite_inode(disk := Disk(bytes(data)), root, lambda raw: struct.pack_into("<I", raw, 4, 1000), size)
    with writing(dll, disk) as (volume, writer):
        names = Tree(volume)
        commit(dll, disk, writer)
        while any(info["uid"] == 0 for info in names.info.values()):
            for parent, text in [(p, t) for p, folder in names.folders.items() for t in folder]:
                if names.removable(names.folders[parent][text]) == OK:
                    remove(dll, writer, parent, text)
                    names.remove(parent, text)
        assert commit(dll, disk, writer).quotas[0][0] == [0] * 7 + [1]
        create(dll, writer, 3, b"back", uid=0, gid=0)
        assert commit(dll, disk, writer).quotas[0][0][:6] == [0, 0, 1, 0, 0, 0]

    # The free places in a block of entries look like number 0 at first.
    data, at = bytearray(base.data), usage.quota_places[2, 0]
    assert not any(data[at + 360:at + 432])
    data[at:at + 432] = bytes(72) + data[at + 72:at + 360] + data[at:at + 72]
    disk = Disk(bytes(data))
    with writing(dll, disk) as (volume, writer):
        create(dll, writer, alice, b"one more")
        commit(dll, disk, writer)

    # Without an entry, or with a wrong one, the checkpoint asks for fsck. The
    # files are not affected, and nobody looks at the quotas from then on.
    def patch(at, value):
        return Disk(base.data[:at] + struct.pack("<I", value) + base.data[at + 4:])

    def pointer(value):
        rewrite_super(disk := Disk(base.data), 2745, value, size)
        return disk

    first = usage.quota_pages[usage.quota_files[0]][0] * size
    flagged = change_checkpoint(base, lambda head, _: struct.pack_into("<I", head, 132, u32(head, 132) | 0x800))
    wrong = {
        "new owner": Disk(base.data), "flag": Disk(flagged), "magic": patch(first, 1), "version": patch(first + 4, 0),
        "other entry": patch(usage.quota_places[0, 1000], 1001),
        "no space": edit(0, 1000, {5: size}), "too many inodes": edit(0, 1000, {2: (1 << 64) - 1}),
        "far away": patch(first + 1024, 1 << 30), "no branch": patch(first + 1024, 0), "loop": patch(first + 1024, 1),
        **{f"file {ino}": pointer(ino) for ino in (3, inline, plain, 1 << 31, 1000)},
    }
    units = size // BLOCK_SIZE
    page, inode = (at * units for at in (usage.quota_pages[usage.quota_files[0]][0], usage.nat[usage.quota_files[0]][2]))
    for what, first in (("unreadable", page), ("unreadable inode", inode)):
        wrong[what] = Disk(base.data)
        wrong[what].failed |= set(range(first, first + units))
    for what, disk in wrong.items():
        with opened(dll, disk) as volume:
            files = Tree(volume)
        disk.lost = True
        for turn in range(2):
            with writing(dll, disk) as (volume, writer):
                ino = create(dll, writer, 3, b"new %d" % turn, uid=4242 if what == "new owner" else 1000)
                files.create(3, b"new %d" % turn, ino, 0o100644, NOW, uid=4242 if what == "new owner" else 1000)
                for target, at in ((ino, 5000), (inline, 9000)):
                    write(dll, writer, target, at, b"data" * 1000)
                    files.write(target, at, b"data" * 1000)
                resize(dll, writer, plain, 5000)
                files.resize(plain, 5000)
                if turn:
                    remove(dll, writer, 3, b"new 0")
                    files.remove(3, b"new 0")
                assert dll.f2_commit(writer) == OK
                files.check(volume)
            assert u32(newest_pack(disk)[1], 132) == 0x841, what
            if not what.startswith("file"):
                check_disk(dll, disk, files)
    return len(wrong)


def test_quota_redo(dll, name):
    """A file of a user who had nothing at the last checkpoint."""
    base = load(name)
    size = 1 << u32(base, 1040)
    log = [(at, ino) for at, nid, ino, _ in records(base, size) if nid == ino]
    last = {ino: at for at, ino in log}[log[0][1]]
    disk = Disk(base, mixed=True)
    rewrite_inode(disk, Node(block=last), lambda raw: struct.pack_into("<I", raw, 4, 4242), size)
    disk.lost = True
    with writing(dll, disk, redo=NOW) as (volume, _):
        assert volume.inode(log[0][1]).uid == 4242
        before = saved(volume)
    check_redo(dll, disk, before)


def test_wrong_owner(dll, name):
    """Two files that share a block: neither may give it back."""
    disk = Disk(load(name))
    size = 1 << u32(disk.data, 1040)
    with opened(dll, disk) as volume:
        files = Model(volume).files.values()
        node, other = [n for n, _, _ in files if n.size and not n.inline_data and not n.sparse][:2]
    disk.mutate(node.block * size + node.data_start, disk.bytes_at(other.block * size + other.data_start, 4))
    for freed in (False, True):
        for change in ((write, 0, b"x" * 10), (resize, 0)):
            tried = disk.copy()
            with writing(dll, tried) as (volume, writer):
                if freed:
                    write(dll, writer, other.ino, 0, b"x" * 10)
                    assert dll.f2_commit(writer) == OK
                tried.log.clear()
                change[0](dll, writer, node.ino, *change[1:], BAD)
                assert dll.f2_commit(writer) == IO and not tried.log


def test_wrong_summary(dll, name):
    """A segment whose summary is for the other kind of block takes nothing."""
    disk = Disk(load(name), mixed=True)
    with writing(dll, disk) as (_, writer):
        usage = commit(dll, disk, writer)
        segments = {(at - usage.main) // BLOCKS_PER_SEGMENT for at in usage.live} - usage.current.keys()
        count, size = usage.size // usage.summary_size(), usage.summary_size()
        for segment in segments:
            if usage.kinds[segment] < 3:
                at = (usage.ssa + segment // count) * usage.size + segment % count * size
                block = bytearray(disk.bytes_at(at // BLOCK_SIZE * BLOCK_SIZE, BLOCK_SIZE))
                if size == usage.size and usage.units > 1:
                    at += (usage.units - 1) * BLOCK_SIZE
                    block = bytearray(disk.bytes_at(at, BLOCK_SIZE))
                assert block[-5] == 0
                block[-5] = 1
                disk.modified[at // BLOCK_SIZE] = bytes(block)
        ino = create(dll, writer, 3, b"new")
        write(dll, writer, ino, 0, bytes(2 * BLOCKS_PER_SEGMENT * usage.size), BAD)
        assert dll.f2_commit(writer) == IO


def test_full_log(dll, name):
    """End a commit exactly on the last free block of the data segment."""
    disk = Disk(load(name), mixed=name.startswith("worn"))
    size = 1 << u32(disk.data, 1040)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        node = largest(model)
        for step in range(3):
            write(dll, writer, node.ino, 0, b"x")
            model.write(node.ino, 0, b"x")
            usage = commit(dll, disk, writer)
            segment = u32(usage.head, 88)
            end = -(-model.files[node.ino][1].size // size) * size
            for i in range(usage.room(1)):
                write(dll, writer, node.ino, end + i * size, b"y", now=NOW + step)
                model.write(node.ino, end + i * size, b"y", NOW + step)
            usage = commit(dll, disk, writer)
            assert u32(usage.head, 88) != segment and usage.room(1)
            check_disk(dll, disk, model)


def test_rewriting(dll, name):
    """What changes again before the commit goes to the end of the log, where the
    disk gets it in large requests. That must neither use up the volume nor
    happen to blocks that the driver may still have in memory."""
    disk, rng = Disk(load(name), mixed=name.startswith("worn")), random.Random(name)
    with writing(dll, disk) as (volume, writer):
        model, usage = Tree(volume), commit(dll, disk, writer)
        size, units, segments = usage.size, usage.units, u32(disk.data, 1024 + 68)
        near, plenty = (1 << 20) // size, u32(usage.head, 24) + 6 + min(segments // 8, 512)
        pages = min(dll.f2_free_blocks(writer) // 4, 1500)
        ino = create(dll, writer, 3, b"rewritten")
        model.create(3, b"rewritten", ino, 0o100644, NOW)

        def put(at, data):
            write(dll, writer, ino, at, data)
            model.write(ino, at, data)

        def changes(places, bytes_each=size):
            """Returns how many blocks were added, moved and changed in place.
            Without a commit when it would help, as the driver does it."""
            usage, seen, known, end = commit(dll, disk, writer), set(), set(), None
            tight, moved, kept = usage.free <= plenty + 2, 0, 0
            before, log = disk.copy(), len(disk.log)
            for at in places:
                new = at // size not in known
                put(at, rng.randbytes(bytes_each))
                known.add(at // size)
                block = disk.log[-1][0] // units  # A full segment gets its summary before that.
                assert [i for i, _ in disk.log[-units:]] == list(range(block * units, (block + 1) * units))
                if block in seen:
                    assert not new
                    close = block < end and end - block <= near
                    added = len(seen) - moved
                    # One more segment can be in use than at the last commit.
                    assert tight or close or moved == added or usage.free - len(seen) // 512 - 8 <= plenty, (block, end, moved, added)
                    kept += 1
                    continue
                moved += not new
                seen.add(block)
                end = block + 1
            model.check(volume)
            spent = dll.f2_is_spent(writer)
            assert not spent or moved == len(known) >= 4 * near, (spent, moved, len(known))
            assert spent or tight or moved < len(known) or moved < 4 * near or not room, (moved, len(known))
            assert not moved or usage.free > plenty, (moved, usage.free, plenty)
            after = commit(dll, disk, writer)
            assert not dll.f2_is_spent(writer)
            assert after.data[ino] == pages and len(seen) == len(known) + moved
            # If the power fails, nothing of it has happened.
            epoch, old = disk.log[log:disk.log.index(None, log)], read_tree(dll, before)
            for share in (0.3, 0.8, 1):
                cut = Disk(before.data, before.modified | dict(item for item in epoch if rng.random() < share), disk.mixed)
                assert read_tree(dll, cut) == old
                Usage(cut, old[0])
            return len(known), moved, kept

        for at in range(0, pages * size, 64 * size):
            put(at, rng.randbytes(min(64 * size, pages * size - at)))
        room = commit(dll, disk, writer).free > plenty + 2 * pages // BLOCKS_PER_SEGMENT + 10
        # Anywhere, until every block has changed several times.
        added, moved, kept = changes(rng.randrange(pages) * size for _ in range(4 * pages))
        assert moved <= added and (moved == added or not room), (added, moved, kept)
        # Each block about once. Nearly all requests are in order.
        added, moved, kept = changes(rng.randrange(pages) * size for _ in range(pages))
        assert not room or kept < pages // 4 and moved > pages // 8 or pages < 4 * near, (added, moved, kept)
        # For a long time, with a commit whenever it helps. No block that the disk
        # has already changes in place then, unless free segments get rare.
        usage, seen, commits = commit(dll, disk, writer), set(), 0
        for _ in range(8 * pages if room and pages > 4 * near else 0):
            put(rng.randrange(pages) * size, rng.randbytes(size))
            block = disk.log[-1][0] // units
            assert block not in seen or block < end and end - block <= near or usage.free <= plenty + 10, (block, end, commits)
            end = end if block in seen else block + 1
            seen.add(block)
            if dll.f2_is_spent(writer):
                usage, seen, commits = commit(dll, disk, writer), set(), commits + 1
        assert not room or commits > 1 or pages <= 4 * near, commits
        # Names stay in the blocks of their folder.
        names = set()
        for i in range(pages // 4):
            put(rng.randrange(pages) * size, rng.randbytes(size))
            start, text = len(disk.log), b"name %d" % i
            child = create(dll, writer, 3, text)
            model.create(3, text, child, 0o100644, NOW)
            names |= {block // units for block, _ in disk.log[start:]}
        assert len(names) < max(8, pages // 10), (len(names), pages)
        # The same few blocks, and small pieces in order.
        added, moved, kept = changes(rng.choice((0, pages // 2, pages - 1)) * size for _ in range(300))
        assert (added, moved) == (3, 0), (added, moved, kept)
        few = min(pages, 200)
        added, moved, kept = changes(range(0, few * size, size // 8), size // 8)
        assert (added, moved, kept) == (few, 0, 7 * few), (added, moved, kept)
        check_disk(dll, disk, model)
    return pages if room else 0


def test_replacing(dll, name):
    """Contents can change where the last checkpoint has them, so that a flush
    makes them durable. Nothing else may change that way. Whenever the power
    fails, the disk holds the last checkpoint with the new contents that it got."""
    disk, rng = Disk(load(name), mixed=name.startswith("worn")), random.Random(name)
    now, replaced, refused, cuts = c.byref(Time(NOW + 9, 700)), 0, 0, 0

    def replace(ino, offset, data):
        return dll.f2_replace(writer, ino, offset, data, len(data), now)

    def clone(model):
        other = copy(model)
        other.replaced = set(model.replaced)
        other.files = {ino: [node, copy(contents), when] for ino, (node, contents, when) in model.files.items()}
        for _, contents, _ in other.files.values():
            contents.pages = dict(contents.pages)
        return other

    def put(model, entries):
        for block, raw in entries:
            if isinstance(raw, Replaced):
                ino, page = usage.owners[block // usage.units]
                contents, at = model.files[ino][1], page * usage.size + block % usage.units * BLOCK_SIZE
                contents.write(at, raw[:max(0, contents.size - at)])
                model.replaced.add(ino)

    def cut(entries, kept):
        """Lose some of what came after the last flush."""
        nonlocal cuts
        last = len(entries) - entries[::-1].index(None) if None in entries else 0
        part = [item for item in entries[:last] if item]
        part += [item for item in entries[last:] if item and rng.random() < kept]
        after, expected = Disk(before.data, before.modified | dict(part), disk.mixed), clone(old)
        put(expected, part)
        with opened(dll, after) as volume:
            expected.check(volume)
            assert volume.volume_info()[0][2] == version
        if cuts % 5 == 0:
            Usage(after, version)
        cuts += 1

    with writing(dll, disk) as (volume, writer):
        model, usage = Model(volume), commit(dll, disk, writer)
        size, units = usage.size, usage.units
        for node in model.refused:
            assert replace(node.ino, 0, b"x") == UNSUPPORTED
        assert replace(3, 0, b"x") == UNSUPPORTED
        plain = [ino for ino, (node, contents, _) in model.files.items()
                 if contents.size and not node.inline_data and not node.cluster_pages]
        for step in range(8):
            before, old, start = disk.copy(), clone(model), len(disk.log)
            version = volume.volume_info()[0][2]
            touched, resized, shortest = set(), set(), {}  # Since the last commit.
            assert not dll.f2_is_changed(writer, 0) and not dll.f2_needs_commit(writer)
            for _ in range(60):
                ino = rng.choice(plain if plain and rng.random() < 0.9 else sorted(model.files))
                node, contents, _ = model.files[ino]
                # Often at blocks that exist, as these files can be very sparse.
                pages = sorted(contents.pages) or [0]
                at = max(0, rng.choice(pages) * BLOCK_SIZE + rng.choice((0, 0, 0, 1, 100, -1, -700)))
                data = rng.randbytes(rng.choice((1, 512, 4096, 4096, 5000, 16384, 70000)))
                action = rng.random()
                if action < 0.1 and step % 2:
                    write(dll, writer, ino, at, data, now=NOW + 9)
                    model.write(ino, at, data, NOW + 9)
                    touched |= {(ino, page) for page in range(at // size, (at + len(data) - 1) // size + 1)}
                    if contents.size != old.files[ino][1].size:
                        resized.add(ino)
                    assert dll.f2_needs_commit(writer)
                    continue
                if action < 0.14 and step % 4 == 3:
                    to = rng.choice((contents.size // 2, contents.size + 5000, old.files[ino][1].size))
                    resize(dll, writer, ino, to, now=NOW + 9)
                    model.resize(ino, to, NOW + 9)
                    shortest[ino] = min(to, shortest.get(ino, to))  # The rest of its last block is new, too.
                    (resized.add if to != old.files[ino][1].size else resized.discard)(ino)
                    continue
                if action < 0.2:
                    disk.flush(None)
                    continue
                if rng.random() < 0.95:
                    data = data[:max(1, contents.size - at)]
                log, changed, serious = len(disk.log), dll.f2_is_changed(writer, ino), dll.f2_needs_commit(writer)
                mine = {(ino, page) for page in range(at // size, (at + len(data) - 1) // size + 1)}
                places = {owner: block for block, owner in usage.owners.items() if owner in mine}
                status = replace(ino, at, data)
                assert dll.f2_needs_commit(writer) == serious
                if status == OK:
                    replaced += 1
                    assert ino not in resized and places.keys() == mine and at + len(data) <= contents.size
                    model.write(ino, at, data, NOW + 9)
                    expected = [places[ino, unit // units] * units + unit % units
                                for unit in range(at // BLOCK_SIZE, (at + len(data) - 1) // BLOCK_SIZE + 1)]
                    assert [block for block, _ in disk.log[log:]] == expected, (ino, at, len(data))
                    assert dll.f2_is_changed(writer, ino)
                else:
                    refused += 1
                    assert status == UNSUPPORTED and len(disk.log) == log and dll.f2_is_changed(writer, ino) == changed
                    assert node.inline_data or node.cluster_pages or at + len(data) > contents.size or ino in resized or \
                        mine & touched or places.keys() != mine or max(mine)[1] * size + size > shortest.get(ino, 1 << 64), (ino, at, len(data), contents.size)
            model.check(volume)
            for kept in (0, 0.5, 1):
                cut(disk.log[start:], kept)
            end = rng.randrange(start, len(disk.log) + 1)
            cut(disk.log[start:end], 0.5)
            if step == 6:
                # Cleaning takes blocks to other places, and their contents with them.
                assert dll.f2_clean(writer, 200) in (OK, FULL)
                for ino in plain[:20]:
                    _, contents, _ = model.files[ino]
                    at = rng.choice(sorted(contents.pages) or [0]) * BLOCK_SIZE
                    data = rng.randbytes(4096)[:contents.size - at]
                    if data and replace(ino, at, data) == OK:
                        model.write(ino, at, data, NOW + 9)
                model.check(volume)
                cut(disk.log[start:], 0.5)
            only = not touched and not shortest and step != 6
            assert bool(dll.f2_needs_commit(writer)) != only or step == 6
            if step == 7:
                break
            count = len(disk.log)
            usage_now = commit(dll, disk, writer)
            # Before its last block is there, a commit changes nothing.
            stop = [i for i in range(count, len(disk.log)) if disk.log[i] is None]
            for kept in (0, 0.5, 1):
                cut(disk.log[start:stop[0]], kept)
            usage = usage_now
            model.check(volume)
        # Without another commit, only the new contents remain.
        left = [item for item in disk.log[start:] if item]
    files = old.files
    put(old, left)
    with opened(dll, disk.copy()) as volume:
        old.check(volume)
    Usage(disk)
    if not plain:
        return cuts
    # A failed write ends it. Each block has the old or the new contents.
    ino = max(plain, key=lambda ino: len(files[ino][1].pages))
    contents = files[ino][1]
    first = next(at for at in sorted(contents.pages) if (at + 1) * BLOCK_SIZE <= contents.size)
    for fail in range(40):
        with writing(dll, disk) as (volume, writer):
            usage = commit(dll, disk, writer)
            disk.fail_after = fail
            status = replace(ino, first * BLOCK_SIZE, bytes([fail]) * BLOCK_SIZE)
            if status != OK:
                assert status == IO and dll.f2_commit(writer) == IO and replace(ino, 0, b"x") == IO
            disk.fail_after = None
        if status == OK:
            break
        with opened(dll, disk.copy()) as volume:
            old.check(volume)
    assert status == OK and fail, fail
    assert replaced > 100 and refused > 20, (replaced, refused)
    return cuts


def commits(dll, disk, names, steps=3, changes=8):
    """Several transactions. Returns the tree after each of them."""
    rng, disks = random.Random(7), [disk.copy()]
    with writing(dll, disk) as (volume, writer):
        model = Tree(volume)
        ino = largest(model).ino
        for step in range(steps):
            if names:
                random_names(dll, writer, model, rng, 4 * changes, NOW + step)
            random_changes(dll, writer, disk, model, rng, changes, NOW + step)
            if ino not in model.files:
                text = b"again %d" % step
                ino = create(dll, writer, 3, text, now=NOW + step)
                model.create(3, text, ino, 0o100644, NOW + step)
            data, far = rng.randbytes(300 << 10), edges(disk, model.files[ino][0])[-1]
            # Growing twice and shrinking in between frees many nodes and
            # takes their numbers again in the next transaction.
            for offset, raw in ((0, data), (far, b"far")) if step % 2 == 0 else ((0, data),):
                write(dll, writer, ino, offset, raw, now=NOW + step)
                model.write(ino, offset, raw, NOW + step)
            if step % 2:
                resize(dll, writer, ino, 5000, now=NOW + step)
                model.resize(ino, 5000, NOW + step)
            if disk.mixed:
                assert dll.f2_clean(writer, 200) in (OK, FULL)
            model.check(volume)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
            disks.append(disk.copy())
    return [read_tree(dll, each) for each in disks]


def test_power_cut(dll, name):
    base, mixed = load(name), name.startswith("worn")
    disk = Disk(base, mixed=mixed)
    states = commits(dll, disk, name not in SMALL)
    end = len(disk.log) - disk.log[::-1].index(None)
    log, late, rng, checked = disk.log[:end], disk.log[end:], random.Random(3), 0
    cuts_per_epoch = 2 if name == "sample" else 12
    assert log.count(None) == 2 * (len(states) - 1)

    def check(modified, allowed):
        nonlocal checked
        checked += 1
        cut = Disk(base, modified, mixed)
        with opened(dll, cut) as volume:
            version = volume.volume_info()[0][2]
            state = next(i for i, known in enumerate(states) if known[0] == version)
            assert state in allowed, ("checkpoint", state, allowed)
            assert tree(volume) == states[state][1], ("contents", state)
        # Segments that get more blocks change their summary in place.
        if (state or mixed) and checked % 10 == 0:
            Usage(cut, version)
        return cut, state

    def complete(durable, epoch, part):
        """A missing block does not matter if the disk has the same bytes."""
        stored = {block for block, _ in part}
        return all(block in stored or raw == (
            durable.get(block) or base[block * BLOCK_SIZE:(block + 1) * BLOCK_SIZE]) for block, raw in epoch)

    durable, epoch, flushes = {}, [], 0
    for entry in log:
        if entry is not None:
            epoch.append(entry)
            continue
        old, last = flushes // 2, flushes % 2
        # In order. Only the epoch with the last block can move on.
        cuts = range(len(epoch) + 1) if last else sorted(rng.sample(range(len(epoch) + 1), min(cuts_per_epoch, len(epoch) + 1)))
        for count in cuts:
            check(durable | dict(epoch[:count]), {old + 1} if last and complete(durable, epoch, epoch[:count]) else {old})
        # The disk may also store any part of it first.
        for _ in range(cuts_per_epoch):
            part = [item for item in epoch if rng.random() < rng.choice((0.2, 0.5, 0.9))]
            check(durable | dict(part), {old + 1} if last and complete(durable, epoch, part) else {old})
        if last:
            # A torn sector in the last block. Equal bytes are not torn.
            for block, raw in epoch:
                before = durable.get(block, base[block * BLOCK_SIZE:(block + 1) * BLOCK_SIZE])
                for size in range(512, BLOCK_SIZE, 2048 if name == "sample" else 512):
                    torn = raw[:size] + before[size:]
                    if torn != raw:
                        check(durable | dict(epoch) | {block: torn}, {old})
        durable |= dict(epoch)
        epoch, flushes = [], flushes + 1
    # What the disk discards after the last commit is not part of it.
    assert all(raw is DISCARDED for _, raw in late)
    for count in {0, len(late) // 2, len(late)}:
        check(durable | dict(late[:count]), {len(states) - 1})

    # Go on after a cut in the middle of the last commit.
    end = len(log) - 1 - log[::-1].index(None, 1)
    cut, state = check(dict(item for item in log[:end] if item), {len(states) - 2})
    with writing(dll, cut) as (volume, writer):
        model = Tree(volume)
        if name not in SMALL:
            random_names(dll, writer, model, rng, 20, NOW + 50)
        random_changes(dll, writer, cut, model, rng, 10, NOW + 50)
        commit(dll, cut, writer)
        check_disk(dll, cut, model)
    return checked


def test_io_errors(dll, name):
    """Fail each read, write and flush in turn. The writer stops, the volume stays."""
    base = load(name)
    with opened(dll, Disk(base)) as volume:
        model = Tree(volume)
        node = largest(model)
        far = edges(Disk(base), node)[-1]
        inside = [n.ino for n, _, _ in model.files.values() if n.inline_data][:1]
        inside += [n.ino for n, _, _ in model.files.values() if n.cluster_pages][:1]
        parent, stored = next((i, n) for i, f in model.folders.items() for n, child in f.items() if child == node.ino)
    version, before = read_tree(dll, Disk(base))
    when, done = c.byref(Time(NOW, 700)), c.c_uint32()
    data = random.Random(7).randbytes(40 << 10)
    for fail in range(1000):
        disk = Disk(base)
        with writing(dll, disk) as (volume, writer):
            disk.fail_after = fail
            requests = [lambda: dll.f2_write(writer, node.ino, 10, data, len(data), when, c.byref(done)),
                        lambda: dll.f2_write(writer, node.ino, far, data, len(data), when, c.byref(done))]
            requests += [lambda ino=ino: dll.f2_write(writer, ino, 0, data, len(data), when, c.byref(done))
                         for ino in inside]
            owner, folder, entries = c.byref(Owner(0, 0, 0o40755)), c.c_uint32(), one_attribute(1000)
            requests += [lambda: dll.f2_resize(writer, node.ino, 5000, when)]
            requests += [] if name in SMALL else [
                lambda: dll.f2_create(writer, 3, b"io file", 7, c.byref(Owner(0, 0, 0o100644)), entries, 1000, when,
                                      c.byref(done)),
                lambda: dll.f2_create(writer, 3, b"io folder", 9, owner, None, 0, when, c.byref(folder)),
                lambda: dll.f2_rename(writer, parent, stored, len(stored), folder, b"moved", 5, 0, when),
                lambda: dll.f2_rename(writer, 3, b"io folder", 9, 3, b"new name", 8, 0, when),
                lambda: dll.f2_link(writer, done, folder, b"second", 6, when),
                lambda: dll.f2_remove(writer, 3, b"io file", 7, when),
            ]
            requests += [lambda: (status := dll.f2_clean(writer, 50)) != FULL and status or OK]
            requests += [lambda: dll.f2_commit(writer)]
            status = next((s for s in (request() for request in requests) if s != OK), OK)
            if status == OK:
                break
            assert status == IO, status
            assert dll.f2_commit(writer) == IO
            write(dll, writer, node.ino, 0, b"x", IO)
            resize(dll, writer, node.ino, 0, IO)
            create(dll, writer, 3, b"x", expected=IO)
            remove(dll, writer, parent, stored, IO)
            rename(dll, writer, parent, stored, 3, b"x", expected=IO)
        disk.fail_after = None
        now, after = read_tree(dll, disk)
        # Once the last block is on the disk, only its flush and the reads
        # that check the new checkpoint can fail.
        assert (now, after) == (version, before) or now == version + 1 and disk.log.count(None) >= 1
    assert fail > 10, fail
    return fail


def run(path, test, name):
    dll = c.CDLL(path)
    bind_writer(dll)
    return globals()[test](dll, name)


def main():
    large = ["sample", "sector-4096-512", "sector-16384-4096", "plain-ssa", "packed-ssa"]
    sealed = ["sector-4096-512", "sector-16384-4096"]  # Inodes with checksums.
    sizes, quotas = ["sizes-4096-7.4", "sizes-16384-7.4"], ["quota-4096-7.4", "quota-16384-7.4"]
    used = ["worn linux-7.3.8", "worn casefold-7.3.8", "worn combined-7.3.8", *(f"worn {name}" for name in sizes + quotas)]
    groups = [
        ("test_empty_commit", CLEAN, "new checkpoints keep every file"),
        ("test_refused", REFUSED, "volumes without SSA or with a pending replay are refused"),
        ("test_redo", RESET, "what Linux saved before a reset becomes a clean checkpoint"),
        ("test_redo_cut", [*RESET[:9], "quota-log-4096-7.4"], "a power cut while that happens changes nothing"),
        ("test_redo_refused", ["recovery-7.3.8", "reuse-4096-7.4", "reuse-16384-7.4", "quota-log-4096-7.4"], "a log that does not add up is refused"),
        ("test_redo_errors", [*RESET[:5], "reuse-4096-7.4", "quota-log-4096-7.4"], "neither does a failed read, write or flush"),
        ("test_changes", CLEAN + used, "random writes and sizes match the model after each commit"),
        ("test_names", [n for n in CLEAN if n not in ("lookup-7.3.8", "acls-4096-7.4")] + used,
         "names are created, moved and removed like in the model"),
        ("test_many_names", ["linux-7.3.8", "casefold-7.3.8", "sector-16384-4096", "sizes-16384-7.4"],
         "a folder grows over several levels and empties again"),
        ("test_status", ["links-7.3.8", "xattr-7.3.8", *sizes, *sealed],
         "times and permissions change, and a closed writer leaves nothing"),
        ("test_remove_all", [n for n in CLEAN if n not in SMALL], "every kind of file can go"),
        ("test_name_rules", [*sizes, *sealed], "new inodes take over the right settings, and the rest is refused"),
        ("test_links", [*sizes, "links-7.3.8", "casefold-7.3.8", "worn combined-7.3.8"],
         "a file has several names and goes with the last one"),
        ("test_symlinks", [*sizes, "links-7.3.8", "casefold-7.3.8", "sector-4096-512", "worn combined-7.3.8"],
         "empty files and folders become symbolic links"),
        ("test_spelling", ["casefold-7.3.8", "names-7.3.8"], "folders that ignore case keep one name per key"),
        ("test_edges", ["linux-7.3.8", "xattr-7.3.8", "packed-ssa", *sizes],
         "files grow to the largest size and shrink to nothing"),
        ("test_inline", ["linux-7.3.8", "modern", *sizes], "contents leave the inode when they no longer fit"),
        ("test_past_end", sizes, "old data past the end reads as zero after growing"),
        ("test_node_numbers", [*sizes, "sector-4096-512"], "node numbers are taken, freed and taken again"),
        ("test_limits", ["sizes-4096-7.4", "sample"], "the user's blocks run out"),
        ("test_quotas", quotas, "users, groups and projects are counted, or the checkpoint says that they are not"),
        ("test_quota_redo", ["quota-log-4096-7.4", "quota-log-16384-7.4"], "a recovered file of a new user makes no trouble"),
        ("test_slack", used, "a volume without free segments takes changes between the blocks in use"),
        ("test_slack_for_names", ["worn linux-7.3.8", "worn sizes-4096-7.4", "worn sizes-16384-7.4"],
         "new names stop before the logs of a commit run out of blocks"),
        ("test_cleaning", used + ["worn xattr-7.3.8"], "cleaning turns the free blocks between others into free segments"),
        ("test_tidying", used + sizes, "a quiet volume gets whole free segments, and large files stay in one piece"),
        ("test_compressed", ["lz4-7.3.8", "lzo-7.3.8", "wide-7.3.8", "wide-7.4"],
         "a change of a compressed file stores its cluster as plain pages"),
        ("test_attributes", ["xattr-7.3.8", *sizes, "links-7.3.8", "casefold-7.3.8", "sector-4096-512", "worn xattr-7.3.8"],
         "extended attributes fill the inode and one more node"),
        ("test_access_lists", ["acls-4096-7.4"], "new files and changed permissions have the access lists of Linux"),
        ("test_new_attributes", [*sizes, "links-7.3.8", "casefold-7.3.8", "worn xattr-7.3.8"],
         "new files get all their attributes or do not appear"),
        ("test_stale", ["sector-4096-512", "casefold-7.3.8", "links-7.3.8"],
         "segments that wait to be discarded are neither forgotten nor in use"),
        ("test_trim", [*sizes, "casefold-7.3.8", "links-7.3.8", "worn sizes-4096-7.4", "worn combined-7.3.8"],
         "all free segments and no others can be discarded at any time"),
        ("test_label", [*large, *sizes, "casefold-7.3.8"], "both superblocks take a new name, and one is always good"),
        ("test_cleaning_at_the_limit", used, "cleaning does not take segments from the reserve"),
        ("test_cleaning_without_room", used, "cleaning leaves room for the nodes that move along"),
        ("test_cleaning_when_full", used, "a worn volume takes as much as it promises"),
        ("test_promise", [*sizes, "sector-4096-512", *used], "blocks that a mapping was promised are there later"),
        ("test_not_movable", ["worn linux-7.3.8", "worn sizes-4096-7.4"],
         "cleaning leaves pinned files and damaged segments alone"),
        ("test_inline_full", ["worn sizes-4096-7.4", "worn combined-7.3.8"],
         "contents stay in the inode if there is no room for a block"),
        ("test_segments", [*large, *sizes, *quotas], "a volume fills up to the user's share, can still change and empties again"),
        ("test_full_log", large + used, "a commit can end on the last block of a segment"),
        ("test_rewriting", [*large, *sizes, *quotas, *used], "what changes twice before a commit keeps the requests to the disk large"),
        ("test_replacing", [*large, *sizes, *quotas, *used, "lz4-7.3.8"], "contents that change in place are there after a flush, and nothing else is"),
        ("test_refused_files", sealed, "protected files and sizes out of range are refused"),
        ("test_wrong_owner", ["sample"], "a block of another owner is not replaced or freed"),
        ("test_wrong_summary", ["worn sizes-4096-7.4", "worn sizes-16384-7.4"],
         "a segment with a wrong summary is not used"),
        ("test_power_cut", [*large, *sizes, *quotas, *used[2:], "plus lz4-7.3.8", "plus lzo-7.3.8"], "a power cut leaves the old or the new checkpoint"),
        ("test_io_errors", [*large, *sizes, *quotas, *used[2:], "plus lz4-7.3.8", "plus lzo-7.3.8"], "each failed read, write or flush leaves the old checkpoint"),
    ]
    with ProcessPoolExecutor(6, max_tasks_per_child=8) as pool:  # Python keeps the memory of large images.
        jobs = [(test, name, pool.submit(run, sys.argv[1], test, name)) for test, names, _ in groups for name in names]
        failed, results = [], {}
        for test, name, job in jobs:
            try:
                results[test, name] = job.result()
            except Exception as error:
                failed.append(f"FAIL  {test} on {name}: {error!r}")
    for test, names, text in groups:
        if not any(f" {test} " in line for line in failed):
            counts = [results[test, name] for name in names if type(results[test, name]) is int]
            print(f"PASS {text}: {len(names)} images" + (f", {sum(counts)} cases." if counts else "."))
    if failed:
        raise SystemExit("\n".join(failed))


if __name__ == "__main__":
    main()
