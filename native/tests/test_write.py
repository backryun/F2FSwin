# SPDX-License-Identifier: GPL-3.0-only
"""Write to copies of the Linux images and read them back.

Every write and flush is recorded, so a power cut can be simulated at any
point: the volume must then hold the old or the new checkpoint, complete.
"""

from concurrent.futures import ProcessPoolExecutor
import ctypes as c
from contextlib import contextmanager
import hashlib
import lzma
from pathlib import Path
import random
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import (
    BAD, BLOCK_SIZE, BLOCKS_PER_SEGMENT, DIR, END, FILE, FIXTURES, IO, OK, UNSUPPORTED,
    Image, Node, bind, checkpoint, fixture, opened, rewrite_checkpoint, rewrite_inode, rewrite_super, u32,
)

FULL = 11
WRITE = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint64, c.c_uint32, c.POINTER(c.c_uint8))
FLUSH = c.CFUNCTYPE(c.c_int, c.c_void_p)
NOW = 1_800_000_000
RESERVED, COMPRESSED = 0xFFFFFFFF, 0xFFFFFFFE  # Addresses without a block.
XATTR_NODE = 0x1FFFFFFF
ZERO = bytes(BLOCK_SIZE)
FIELD_NAMES = [name for name, _ in Node._fields_ if name != "block"]

# Clean images of both block sizes. The others need a replay or have no SSA.
CLEAN = [
    "sample", "modern", "journal", "zero-slots", "linux-7.3.8", "lookup-7.3.8", "names-7.3.8",
    "casefold-7.3.8", "links-7.3.8", "xattr-7.3.8", "verity-7.3.8", "lz4-7.3.8", "lzo-7.3.8",
    "plain-ssa", "packed-ssa", "combined-7.3.8", "combined4k-7.4", "wide-7.3.8", "wide-7.4",
    "sector-4096-512", "sector-16384-4096", "sizes-4096-7.4", "sizes-16384-7.4",
]
REFUSED = [
    "readonly-7.3.8", "readonly16-7.3.8", "replay-7.3.8", "recovery-7.3.8", "remount-7.3.8",
    "orphans-4096-7.3.8", "orphans-16384-7.3.8", "fsync-4096-7.3.8", "fsync-16384-7.3.8",
]


class Time(c.Structure):
    _fields_ = [("seconds", c.c_int64), ("nanoseconds", c.c_uint32)]


def bind_writer(dll):
    bind(dll)
    dll.open_writer.argtypes = [c.c_void_p, WRITE, FLUSH, c.POINTER(c.c_void_p)]
    dll.open_writer.restype = c.c_int
    dll.f2_writer_close.argtypes = [c.c_void_p]
    dll.f2_writer_close.restype = None
    dll.f2_write.argtypes = [c.c_void_p, c.c_uint32, c.c_uint64, c.c_char_p, c.c_uint32,
                             c.POINTER(Time), c.POINTER(c.c_uint32)]
    dll.f2_write.restype = c.c_int
    dll.f2_resize.argtypes = [c.c_void_p, c.c_uint32, c.c_uint64, c.POINTER(Time)]
    dll.f2_resize.restype = c.c_int
    dll.f2_extents.argtypes = [c.c_void_p, c.POINTER(Node), c.POINTER(c.c_uint64), c.c_void_p,
                               c.c_uint32, c.POINTER(c.c_uint32), c.POINTER(c.c_uint8)]
    dll.f2_extents.restype = c.c_int
    dll.f2_commit.argtypes = [c.c_void_p]
    dll.f2_commit.restype = c.c_int


def load(name):
    path = FIXTURES / f"{name}.img.gz"
    if path.exists():
        return fixture(name)
    with lzma.open(path.with_suffix(".xz"), "rb") as source:
        return source.read()


class Disk(Image):
    """An image that takes writes. None in the log stands for a flush.

    The log keeps every version of a block, so tests that write a lot of
    data turn it off by setting it to None.
    """

    def __init__(self, data, modified=()):
        super().__init__(data, batch=True)
        self.modified = dict(modified)
        self.log = []
        self.fail_after = None  # Reads, writes and flushes until the first error.
        self.live = set()
        self.misplaced = []
        self.write_callback = WRITE(self.write_blocks)
        self.flush_callback = FLUSH(self.flush)

    def failing(self):
        if self.fail_after is None:
            return False
        self.fail_after -= 1
        return self.fail_after < 0

    def read_block(self, context, index, dest):
        return IO if self.failing() else super().read_block(context, index, dest)

    def read_blocks(self, context, index, count, dest):
        if self.failing():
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

    def flush(self, _context):
        if self.failing():
            return IO
        if self.log is not None:
            self.log.append(None)
        return OK

    def copy(self):
        return Disk(self.data, self.modified)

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
def writing(dll, disk, expected=OK):
    with opened(dll, disk) as volume:
        writer = c.c_void_p()
        status = dll.open_writer(volume.handle, disk.write_callback, disk.flush_callback, c.byref(writer))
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


def newest_pack(disk):
    size, first = 1 << u32(disk.data, 1040), u32(disk.data, 1024 + 76)
    packs = {at: disk.bytes_at(at * size, size) for at in (first, first + BLOCKS_PER_SEGMENT)}
    return max(packs.items(), key=lambda item: struct.unpack_from("<Q", item[1])[0])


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
        self.inline = bool(flags & 6)
        self.capacity = 4 * self.slots - 4  # Of contents inside the inode.


class Usage:
    """Follow every address of the newest checkpoint and compare it with NAT,
    SIT, SSA and all counters, the way fsck does."""

    def __init__(self, disk):
        self.disk = disk
        word = lambda at: u32(disk.data, 1024 + at)
        self.size, self.main, self.features = 1 << word(16), word(92), word(2180)
        self.units, self.pointers = self.size // BLOCK_SIZE, (self.size - 24) // 4
        self.pack, self.head = pack, head = newest_pack(disk)
        assert word(1664) == 0 and not u32(head, 132) & 0x400, "fixture with another bitmap layout"
        assert u32(head, 132) == 0x41, "a commit leaves a clean checkpoint"
        self.current = {u32(head, base + 4 * i): 3 * node + i for node, base in enumerate((84, 36)) for i in range(3)}
        assert len(self.current) == 6
        self.summaries = {}
        self.read_sit(word(80), word(68))
        self.ssa = word(88)
        for log in (0, 2):  # The NAT and SIT journals.
            assert not any(self.summary_block(log)[self.summary_size() // 8 * 7:-5]), "journal"
        self.read_nat(word(84))
        self.blocks, self.data, self.reserved, self.compressed = {}, {}, 0, False
        for nid, (_, ino, _) in sorted(self.nat.items()):
            if nid == ino:
                self.blocks[ino] = self.follow_inode(ino)
        assert not self.unseen, ("nodes without a parent", sorted(self.unseen)[:5])
        assert not self.unused, ("blocks without an owner", sorted(self.unused)[:5])
        self.valid = struct.unpack_from("<Q", head, 16)[0]
        total = len(self.nat) + self.data_blocks + self.reserved
        assert total == self.valid or self.compressed and total <= self.valid, (total, self.valid)
        live = {at * self.units + i for at in self.live for i in range(self.units)}
        disk.live = live | set(range(pack * self.units, (pack + u32(head, 136)) * self.units))

    def read_block(self, at):
        return self.disk.bytes_at(at * self.size, self.size)

    def read_sit(self, table, segments):
        head, per_block, free = self.head, self.size // 74, 0
        half, self.live, self.unused, nodes = u32(head, 156) * 8, set(), set(), 0
        self.kinds = {}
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
            free += not valid and segment not in self.current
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
        assert any(raw[self.size - 12:self.size - 4]) or kind == self.kinds[segment], ("node log", nid, kind)
        return raw

    def count_data(self, raw, start, count, nid, ino):
        """Returns how many blocks these addresses count for."""
        result = 0
        for slot, at in enumerate(struct.unpack_from(f"<{count}I", raw, start)):
            if not at or at == COMPRESSED:
                continue
            result += 1
            if at == RESERVED:
                self.reserved += 1
                continue
            assert at in self.unused, ("data block", nid, slot, at)
            self.unused.remove(at)
            self.data[ino] += 1
            segment, bit = divmod(at - self.main, BLOCKS_PER_SEGMENT)
            entry = struct.unpack_from("<IBH", self.summary(segment), bit * 7)
            assert entry == (nid, self.nat[nid][0], slot) and self.summary(segment)[-5] == 0, ("reverse mapping", at)
        return result

    def follow(self, nid, ino, offset, level):
        raw = self.node(nid, ino, offset, 5 if level else None)
        assert raw[self.size - 16] & 1 == self.cold, ("node of a directory", nid)
        if not level:
            return 1 + self.count_data(raw, 0, self.pointers, nid, ino)
        width = self.pointers + 1 if level == 2 else 1
        return 1 + sum(self.follow(child, ino, offset + 1 + i * width, level - 1)
                       for i, child in enumerate(struct.unpack_from(f"<{self.pointers}I", raw)) if child)

    def follow_inode(self, ino):
        raw = self.node(ino, ino, 0)
        place, blocks = Geometry(raw, self.features), 1
        self.data[ino], self.cold = 0, raw[self.size - 16] & 1
        assert self.cold == (raw[1] & 0xF0 != 0x40), ("inode in the wrong log", ino)
        if struct.unpack_from("<H", raw)[0] & 0xF000 not in (0x4000, 0x8000, 0xA000):
            return blocks  # A device number, not addresses.
        if not place.inline:
            blocks += self.count_data(raw, place.start, place.slots, ino, ino)
        n = self.pointers
        for i, (offset, level) in enumerate(((1, 0), (2, 0), (3, 1), (4 + n, 1), (5 + 2 * n, 2))):
            child = u32(raw, place.nids + 4 * i)
            blocks += self.follow(child, ino, offset, level) if child else 0
        if u32(raw, 76):
            self.node(u32(raw, 76), ino, XATTR_NODE)
            blocks += 1
        compressed = bool(u32(raw, 80) & 4)
        self.compressed |= compressed
        assert compressed or struct.unpack_from("<Q", raw, 24)[0] == blocks, ("i_blocks", ino, blocks)
        return blocks


def commit(dll, disk, writer):
    """Later writes must stay away from the blocks in use now. In an image
    from Linux some of them are in a journal, so tests commit once first."""
    assert dll.f2_commit(writer) == OK
    return Usage(disk)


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


def test_refused(dll, name):
    """No SSA to update, or a pending replay that Linux has to finish."""
    disk = Disk(load(name))
    with writing(dll, disk, UNSUPPORTED):
        pass
    assert not disk.log


class Contents:
    """The expected contents of one file: 4 KiB pages, missing ones are zero."""

    def __init__(self, volume, node):
        self.size, self.pages, self.inline = node.size, {}, bool(node.inline_data)
        for at, data in allocated(volume, node):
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
        seen = set()
        for fields, _ in self.tree.values():
            node = volume.inode(dict(zip(FIELD_NAMES, fields))["ino"])
            if node.kind != FILE or node.ino in seen:
                continue
            seen.add(node.ino)
            if node.unsupported or node.verity or node.cluster_pages:
                self.refused.append(node)
            else:
                self.files[node.ino] = [node, Contents(volume, node), None]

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
            if now is None:
                assert (new_fields, new_data) == (fields, data), path
                continue
            contents.check(volume, volume.inode(old["ino"]))
            assert new["mtime"] == new["ctime"] == now * 10_000_000 + 7, (path, new["mtime"], now)
            changing = {"size", "mtime", "ctime", "sparse"}
            if not new["inline_data"]:  # The addresses start one word earlier.
                changing |= {"inline_data", "data_start", "addresses"}
            if old["birth"] == old["ctime"]:  # Shown when the inode has no creation time.
                changing.add("birth")
            assert all(new[k] == old[k] for k in new if k not in changing), path
            assert new["inline_data"] <= old["inline_data"], path


def end_of_file(volume, node, size):
    """What the last block holds past the end of the file."""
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
            assert not trimmed or blocks <= usage.data[ino] <= blocks + contents.inline, ("blocks past the end", ino)
    return usage


def largest_size(size):
    """Linux does not count the slots of the inode and stops at 16 TiB."""
    n = (size - 24) // 4
    return min(size * n * (2 + 2 * n + n * n), 1 << 44)


def edges(disk, node):
    """Sizes where the next byte needs another kind of node or the inode
    has no room for the contents."""
    size = 1 << u32(disk.data, 1040)
    raw, n = disk.bytes_at(node.block * size, size), (size - 24) // 4
    place = Geometry(raw, u32(disk.data, 1024 + 2180))
    pages = [0, 1, n, 2 * n, 3 * n, n * n + 2 * n, n * n + 4 * n, 2 * n * n + 2 * n, 2 * n * n + 3 * n,
             3 * n * n + 2 * n]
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
        if rng.random() < 0.3:
            resize(dll, writer, ino, at, now=now)
            model.resize(ino, at, now)
        else:
            data = rng.randbytes(rng.choice((1, 100, 4096, 9000, 40000)))
            write(dll, writer, ino, at, data, now=now)
            model.write(ino, at, data, now)


def test_changes(dll, name):
    disk, rng = Disk(load(name)), random.Random(name)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        for node in model.refused:
            write(dll, writer, node.ino, 0, b"x", UNSUPPORTED)
            resize(dll, writer, node.ino, 0, UNSUPPORTED)
        assert not disk.log, "a refused request wrote something"
        commit(dll, disk, writer)
        for step in range(5):
            random_changes(dll, writer, disk, model, rng, 25, NOW + step)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)


def largest(model):
    """A file in blocks and without holes."""
    dense = [n for n, _, _ in model.files.values() if n.size and not n.sparse and not n.inline_data]
    return max(dense, key=lambda n: n.size)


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
    """Stop at the user's share of the blocks, and do not touch quotas."""
    data = load(name)
    size = 1 << u32(data, 1040)
    with opened(dll, Disk(data)) as volume:
        node = largest(Model(volume))
    if size == BLOCK_SIZE:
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

    disk = Disk(data)
    rewrite_super(disk, 2180, u32(data, 1024 + 2180) | 0x80, size)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        write(dll, writer, node.ino, 0, b"no new block")
        model.write(node.ino, 0, b"no new block")
        for change in ((write, -(-node.size // size) * size, b"x"), (write, node.size + 1, b"x"),
                       (resize, 0), (resize, node.size + 1)):
            change[0](dll, writer, node.ino, *change[1:], UNSUPPORTED)
        commit(dll, disk, writer)
        check_disk(dll, disk, model)


def keep_inline(dll, writer, disk, model, node, other, big):
    """Without room for a block of their own, contents stay in the inode.

    The request must fail after the inode counts as changed: the node log has
    room for the inode and two more blocks, and nothing is free but the reserve.
    """
    end = model.files[big.ino][1].size
    length, disk.live = 1, set()
    for _ in range(3000):
        head = checkpoint_head(disk)
        # A log that sload.f2fs left in slack reuse mode needs a new segment.
        free, reserve = u32(head, 32), u32(head, 24) + (head[181] == 1)
        data, nodes = (struct.unpack_from("<H", head, at)[0] for at in (118, 70))
        if free == reserve and nodes == 509 and data < 500:
            break
        if free < reserve:
            end -= 1 << 20
            resize(dll, writer, big.ino, end, now=NOW + 6)
        elif free > reserve or data >= 500:
            raw, done = bytes(1 << 20), c.c_uint32()
            dll.f2_write(writer, big.ino, 0, raw, len(raw), c.byref(Time(NOW + 6, 700)), c.byref(done))
            model.write(big.ino, 0, raw[:done.value], NOW + 6)
        else:
            length = length % 20 + 1
            resize(dll, writer, other.ino, length, now=NOW + 6)
            model.resize(other.ino, length, NOW + 6)
        assert dll.f2_commit(writer) == OK
    else:
        raise AssertionError("no such state")
    model.resize(big.ino, end, NOW + 6)
    with writing(dll, disk.copy()) as (_, probe):  # The inode alone would still fit.
        write(dll, probe, node.ino, 0, b"x")
    write(dll, writer, node.ino, 4 * node.addresses, b"x", FULL)
    commit(dll, disk, writer)
    check_disk(dll, disk, model)


def test_segments(dll, name):
    """Cross segments, use up the free ones and take them back."""
    disk, rng = Disk(load(name)), random.Random(1)
    disk.log = None
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        node = largest(model)
        size = min(node.size, 4 << 20)
        assert size >= 1 << 16, size
        if b"reserved.bin" in model.tree:
            # Otherwise the user's share of the blocks ends before the segments.
            ino = model.tree[b"reserved.bin"][0][FIELD_NAMES.index("ino")]
            resize(dll, writer, ino, 0)
            model.resize(ino, 0)
        commit(dll, disk, writer)

        def fill(offset, now):
            """Returns how much of it found a place."""
            done, data = c.c_uint32(), rng.randbytes(size)
            status = dll.f2_write(writer, node.ino, offset, data, size, c.byref(Time(now, 700)), c.byref(done))
            assert status == (OK if done.value == size else FULL) and not disk.misplaced, status
            model.write(node.ino, offset, data[:done.value], now)
            return done.value

        rounds = 0
        for step in range(3):
            while fill(0, NOW + step) == size:
                rounds += 1
                assert rounds < 5000, "the volume never fills up"
            # Blocks of the last checkpoint and of this one are both in use
            # until the commit, which must still have room for its nodes.
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
        assert rounds > 3, rounds

        # Grow until a commit does not bring any segment back either.
        full = commit(dll, disk, writer)
        while fill(model.files[node.ino][1].size, NOW + 5):
            full = commit(dll, disk, writer)
        write(dll, writer, node.ino, 0, b"x", FULL)
        reserve = u32(checkpoint_head(disk), 24)
        # The file can still give its blocks back, in many small steps. What
        # they write needs more than a segment, which the reserve provides.
        end = model.files[node.ino][1].size
        disk.live = set()
        for i in range(600):
            end -= 1
            resize(dll, writer, node.ino, end, now=NOW + 6)
            assert dll.f2_commit(writer) == OK
        model.resize(node.ino, end, NOW + 6)
        usage = check_disk(dll, disk, model)
        assert usage.free <= reserve <= full.free, (usage.free, reserve, full.free)
        inside = [n for n, _, _ in model.files.values() if n.inline_data]
        if inside:
            keep_inline(dll, writer, disk, model, inside[0], inside[1], node)
        resize(dll, writer, node.ino, 5000, now=NOW + 7)
        model.resize(node.ino, 5000, NOW + 7)
        assert commit(dll, disk, writer).free > reserve
        assert fill(0, NOW + 8) == size
        commit(dll, disk, writer)
        check_disk(dll, disk, model)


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


def test_full_log(dll, name):
    """End a commit exactly on the last block of the data segment."""
    disk = Disk(load(name))
    size = 1 << u32(disk.data, 1040)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        node = largest(model)
        for step in range(2):
            write(dll, writer, node.ino, 0, b"x")
            model.write(node.ino, 0, b"x")
            commit(dll, disk, writer)
            head = checkpoint_head(disk)
            segment, used = u32(head, 88), struct.unpack_from("<H", head, 118)[0]
            assert 0 < used < BLOCKS_PER_SEGMENT
            for i in range(BLOCKS_PER_SEGMENT - used):
                write(dll, writer, node.ino, i % 8 * size, b"y", now=NOW + step)
                model.write(node.ino, i % 8 * size, b"y", NOW + step)
            commit(dll, disk, writer)
            head = checkpoint_head(disk)
            assert u32(head, 88) != segment and struct.unpack_from("<H", head, 118)[0] == 0
            check_disk(dll, disk, model)


def commits(dll, disk, steps=3, changes=8):
    """Several transactions. Returns the tree after each of them."""
    rng, disks = random.Random(7), [disk.copy()]
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        node = largest(model)
        for step in range(steps):
            random_changes(dll, writer, disk, model, rng, changes, NOW + step)
            data, far = rng.randbytes(300 << 10), edges(disk, node)[-1]
            # Growing twice and shrinking in between frees many nodes and
            # takes their numbers again in the next transaction.
            for offset, raw in ((0, data), (far, b"far")) if step % 2 == 0 else ((0, data),):
                write(dll, writer, node.ino, offset, raw, now=NOW + step)
                model.write(node.ino, offset, raw, NOW + step)
            if step % 2:
                resize(dll, writer, node.ino, 5000, now=NOW + step)
                model.resize(node.ino, 5000, NOW + step)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
            disks.append(disk.copy())
    return [read_tree(dll, each) for each in disks]


def test_power_cut(dll, name):
    base = load(name)
    disk = Disk(base)
    states = commits(dll, disk)
    log, rng, checked = disk.log, random.Random(3), 0
    cuts_per_epoch = 2 if name == "sample" else 12
    assert log.count(None) == 2 * (len(states) - 1)

    def check(modified, allowed):
        nonlocal checked
        checked += 1
        cut = Disk(base, modified)
        with opened(dll, cut) as volume:
            version = volume.volume_info()[0][2]
            state = next(i for i, known in enumerate(states) if known[0] == version)
            assert state in allowed, ("checkpoint", state, allowed)
            assert tree(volume) == states[state][1], ("contents", state)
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
    assert not epoch

    # Go on after a cut in the middle of the last commit.
    end = len(log) - 1 - log[::-1].index(None, 1)
    cut, state = check(dict(item for item in log[:end] if item), {len(states) - 2})
    with writing(dll, cut) as (volume, writer):
        model = Model(volume)
        random_changes(dll, writer, cut, model, rng, 10, NOW + 50)
        commit(dll, cut, writer)
        check_disk(dll, cut, model)
    return checked


def test_io_errors(dll, name):
    """Fail each read, write and flush in turn. The writer stops, the volume stays."""
    base = load(name)
    with opened(dll, Disk(base)) as volume:
        model = Model(volume)
        node = largest(model)
        far = edges(Disk(base), node)[-1]
        inside = [n.ino for n, _, _ in model.files.values() if n.inline_data][:1]
    version, before = read_tree(dll, Disk(base))
    when, done = c.byref(Time(NOW, 700)), c.c_uint32()
    data = random.Random(7).randbytes(40 << 10)
    for fail in range(1000):
        disk = Disk(base)
        with writing(dll, disk) as (volume, writer):
            disk.fail_after = fail
            requests = [lambda: dll.f2_write(writer, node.ino, 10, data, len(data), when, c.byref(done)),
                        lambda: dll.f2_write(writer, node.ino, far, data, len(data), when, c.byref(done))]
            requests += [lambda ino=ino: dll.f2_write(writer, ino, 0, data, len(data), when, c.byref(done)) for ino in inside]
            requests += [lambda: dll.f2_resize(writer, node.ino, 5000, when), lambda: dll.f2_commit(writer)]
            status = next((s for s in (request() for request in requests) if s != OK), OK)
            if status == OK:
                break
            assert status == IO, status
            assert dll.f2_commit(writer) == IO
            write(dll, writer, node.ino, 0, b"x", IO)
            resize(dll, writer, node.ino, 0, IO)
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
    sizes = ["sizes-4096-7.4", "sizes-16384-7.4"]
    groups = [
        ("test_empty_commit", CLEAN, "new checkpoints keep every file"),
        ("test_refused", REFUSED, "volumes without SSA or with a pending replay are refused"),
        ("test_changes", CLEAN, "random writes and sizes match the model after each commit"),
        ("test_edges", ["linux-7.3.8", "xattr-7.3.8", "packed-ssa", *sizes],
         "files grow to the largest size and shrink to nothing"),
        ("test_inline", ["linux-7.3.8", "modern", *sizes], "contents leave the inode when they no longer fit"),
        ("test_past_end", sizes, "old data past the end reads as zero after growing"),
        ("test_node_numbers", [*sizes, "sector-4096-512"], "node numbers are taken, freed and taken again"),
        ("test_limits", ["sizes-4096-7.4", "sample", "sector-16384-4096"],
         "the user's blocks run out and quota volumes keep their usage"),
        ("test_segments", [*large, *sizes], "segments run out, commit and become free again"),
        ("test_full_log", large, "a commit can end on the last block of a segment"),
        ("test_refused_files", sealed, "protected files and sizes out of range are refused"),
        ("test_wrong_owner", ["sample"], "a block of another owner is not replaced or freed"),
        ("test_power_cut", [*large, *sizes], "a power cut leaves the old or the new checkpoint"),
        ("test_io_errors", [*large, *sizes], "each failed read, write or flush leaves the old checkpoint"),
    ]
    with ProcessPoolExecutor(6) as pool:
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
