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
    Image, Node, bind, fixture, opened, rewrite_inode, u32,
)

FULL = 11
WRITE = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_uint64, c.c_uint32, c.POINTER(c.c_uint8))
FLUSH = c.CFUNCTYPE(c.c_int, c.c_void_p)
NOW = 1_800_000_000
FIELD_NAMES = [name for name, _ in Node._fields_ if name != "block"]

# Clean images of both block sizes. The others need a replay or have no SSA.
CLEAN = [
    "sample", "modern", "journal", "zero-slots", "linux-7.3.8", "lookup-7.3.8", "names-7.3.8",
    "casefold-7.3.8", "links-7.3.8", "xattr-7.3.8", "verity-7.3.8", "lz4-7.3.8", "lzo-7.3.8",
    "plain-ssa", "packed-ssa", "combined-7.3.8", "combined4k-7.4", "wide-7.3.8", "wide-7.4",
    "sector-4096-512", "sector-16384-4096",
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
    dll.f2_overwrite.argtypes = [c.c_void_p, c.c_uint32, c.c_uint64, c.c_char_p, c.c_uint32,
                                 c.POINTER(Time), c.POINTER(c.c_uint32)]
    dll.f2_overwrite.restype = c.c_int
    dll.f2_commit.argtypes = [c.c_void_p]
    dll.f2_commit.restype = c.c_int


def load(name):
    path = FIXTURES / f"{name}.img.gz"
    if path.exists():
        return fixture(name)
    with lzma.open(path.with_suffix(".xz"), "rb") as source:
        return source.read()


class Disk(Image):
    """An image that takes writes. None in the log stands for a flush."""

    def __init__(self, data, modified=()):
        super().__init__(data, batch=True)
        self.modified = dict(modified)
        self.log = []
        self.fail_after = None
        self.live = set()
        self.misplaced = []
        self.write_callback = WRITE(self.write_blocks)
        self.flush_callback = FLUSH(self.flush)

    def failing(self):
        if self.fail_after is None:
            return False
        self.fail_after -= 1
        return self.fail_after < 0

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
            self.log.append((index + i, block))
        return OK

    def flush(self, _context):
        if self.failing():
            return IO
        self.log.append(None)
        return OK

    def copy(self):
        return Disk(self.data, self.modified)

    def bytes_at(self, offset, count):
        """Read across the changed blocks, for checks that bypass the parser."""
        first, last = offset // BLOCK_SIZE, (offset + count - 1) // BLOCK_SIZE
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


def overwrite(dll, writer, ino, offset, data, expected=OK, now=NOW):
    done = c.c_uint32(0xFFFFFFFF)
    status = dll.f2_overwrite(writer, ino, offset, bytes(data), len(data), c.byref(Time(now, 700)), c.byref(done))
    assert status == expected, ("overwrite", ino, offset, len(data), status)
    assert done.value == len(data) if status == OK else done.value <= len(data)
    return done.value


def digest(volume, node, pages=None):
    """Hash the allocated ranges. Some images hold sparse files of many GiB."""
    if node.size <= 16 << 20:
        return volume.digest(node)
    if pages is not None:
        parts = [volume.read(node, at * BLOCK_SIZE, min(BLOCK_SIZE, node.size - at * BLOCK_SIZE)) for at in pages]
        assert all(status == OK for status, _ in parts), node.ino
        return hashlib.sha256(b"".join(data for _, data in parts)).hexdigest()
    result, position, status = hashlib.sha256(), 0, END
    while status == END:
        ranges, used = ((c.c_uint64 * 2) * 64)(), c.c_uint32()
        status = volume.dll.f2_ranges(volume.handle, c.byref(node), position, node.size - position,
                                      ranges, len(ranges), c.byref(used), None)
        assert status in (OK, END) and used.value <= len(ranges), ("ranges", node.ino, status)
        for start, length in ranges[:used.value]:
            result.update(struct.pack("<QQ", start, length))
            for at in range(start, start + length, 1 << 20):
                count = min(1 << 20, start + length - at)
                code, data = volume.read(node, at, count)
                assert code == OK and len(data) == count, (node.ino, at, code)
                result.update(data)
            position = start + length
    assert position or node.sparse, ("nothing to compare", node.ino)
    return result.hexdigest()


def describe(volume, node, pages=None):
    """Everything a commit may not change, without the block of the inode."""
    fields = tuple(getattr(node, name) for name in FIELD_NAMES)
    if node.kind != FILE or node.unsupported:
        return fields, None
    if node.verity:
        return fields, "verity"
    return fields, digest(volume, node, pages)


def tree(volume, pages=None):
    """All entries by path. pages limits what is read of the large files."""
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
            result[path] = describe(volume, node, pages)
            if node.kind == DIR and not node.unsupported:
                pending.append((path + b"/", node))
    return result


def read_tree(dll, disk, pages=None):
    with opened(dll, disk.copy()) as volume:
        return volume.volume_info()[0][2], tree(volume, pages)


def newest_pack(disk):
    size, first = 1 << u32(disk.data, 1040), u32(disk.data, 1024 + 76)
    packs = {at: disk.bytes_at(at * size, size) for at in (first, first + BLOCKS_PER_SEGMENT)}
    return max(packs.items(), key=lambda item: struct.unpack_from("<Q", item[1])[0])


def check_segments(disk):
    """Compare SIT and checkpoint counts the way fsck does."""
    word = lambda at: u32(disk.data, 1024 + at)
    size = 1 << word(16)
    pack, head = newest_pack(disk)
    assert word(1664) == 0 and not u32(head, 132) & 0x400, "fixture with another bitmap layout"
    assert u32(head, 132) == 0x41, "a commit leaves a clean checkpoint"
    current = {u32(head, base + 4 * i) for base in (36, 84) for i in range(3)}
    assert len(current) == 6
    per_block, half = size // 74, u32(head, 156) * 8
    free, used, live, units = 0, [0, 0], set(), size // BLOCK_SIZE
    for segment in range(word(68)):
        index, slot = divmod(segment, per_block)
        second = bool(head[192 + index // 8] & (0x80 >> index % 8))
        at = (word(80) + index + (half if second else 0)) * size + slot * 74
        record = disk.bytes_at(at, 74)
        encoded = struct.unpack_from("<H", record)[0]
        valid, kind = encoded & 0x3FF, encoded >> 10
        assert valid == sum(byte.bit_count() for byte in record[2:66]), segment
        used[kind >= 3] += valid
        for bit in range(BLOCKS_PER_SEGMENT) if valid else ():
            if record[2 + bit // 8] & 0x80 >> bit % 8:
                first = (word(92) + segment * BLOCKS_PER_SEGMENT + bit) * units
                live.update(range(first, first + units))
        free += not valid and segment not in current
    assert free == u32(head, 32) and used[1] == u32(head, 144), (free, used)
    assert sum(used) <= struct.unpack_from("<Q", head, 16)[0]
    disk.live = live | set(range(pack * units, (pack + u32(head, 136)) * units))


def commit(dll, disk, writer):
    """Later writes must stay away from the blocks in use now. In an image
    from Linux some of them are in a journal, so tests commit once first."""
    assert dll.f2_commit(writer) == OK
    check_segments(disk)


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


class Model:
    """The expected contents, kept apart from the engine.

    Small files are compared as a whole, large ones by their changed pages.
    """

    def __init__(self, volume):
        self.tree = tree(volume)
        self.files, self.refused = {}, []
        seen = set()
        for path, (fields, _) in self.tree.items():
            node = volume.inode(dict(zip(FIELD_NAMES, fields))["ino"])
            if node.kind != FILE or not node.size or node.ino in seen:
                continue
            seen.add(node.ino)
            if node.unsupported or node.verity or node.cluster_pages:
                self.refused.append(node)
            else:
                whole = node.size <= 16 << 20
                data = bytearray(volume.read(node, 0, node.size)[1]) if whole else {}
                self.files[node.ino] = [node, data, None]

    def write(self, volume, ino, offset, data, now):
        node, known, _ = self.files[ino]
        self.files[ino][2] = now
        if not isinstance(known, dict):
            known[offset:offset + len(data)] = data
            return
        for at in range(offset // BLOCK_SIZE, (offset + len(data) - 1) // BLOCK_SIZE + 1):
            start = at * BLOCK_SIZE
            if at not in known:
                # A commit moves the inode, so do not use the first one here.
                status, before = volume.read(volume.inode(ino), start, min(BLOCK_SIZE, node.size - start))
                assert status == OK, (ino, at, status)
                known[at] = bytearray(before)
            first, last = max(offset, start), min(offset + len(data), start + len(known[at]))
            known[at][first - start:last - start] = data[first - offset:last - offset]

    def check(self, volume):
        for ino, (old, known, now) in self.files.items():
            node = volume.inode(ino)
            if now is not None:
                assert node.mtime == node.ctime == now * 10_000_000 + 7, (ino, node.mtime, now)
            if isinstance(known, dict):
                for at, data in known.items():
                    assert volume.read(node, at * BLOCK_SIZE, len(data)) == (OK, bytes(data)), (ino, at)
            else:
                assert volume.read(node, 0, node.size) == (OK, bytes(known)), ("contents", ino)
        after = tree(volume)
        assert after.keys() == self.tree.keys()
        for path, (fields, data) in self.tree.items():
            new_fields, new_data = after[path]
            old, new = dict(zip(FIELD_NAMES, fields)), dict(zip(FIELD_NAMES, new_fields))
            if self.files.get(old["ino"], (0, 0, None))[2] is None:
                assert (new_fields, new_data) == (fields, data), path
            else:
                ignored = {"mtime", "ctime", "sparse"}
                if old["birth"] == old["ctime"]:  # Shown when the inode has no creation time.
                    ignored.add("birth")
                assert [new[k] for k in new if k not in ignored] == [old[k] for k in old if k not in ignored], path
                assert new["sparse"] <= old["sparse"], path


def check_disk(dll, disk, model):
    check_segments(disk)
    size = 1 << u32(disk.data, 1040)
    with opened(dll, disk.copy()) as volume:
        model.check(volume)
        for ino, (_, _, changed) in model.files.items():
            node = volume.inode(ino)
            if changed is not None and not node.inline_data:
                # Linux reads through this hint without checking the addresses.
                assert not any(disk.bytes_at(node.block * size + 348, 12)), ("old extent", ino)


def random_writes(dll, writer, volume, model, rng, count, now):
    """Unaligned writes of up to a few blocks, some of them into holes."""
    accepted = 0
    for ino in (rng.choice(sorted(model.files)) for _ in range(count)):
        node = model.files[ino][0]
        length = min(rng.choice((1, 100, 4096, 9000, 40000)), node.size)
        offset = rng.randrange(node.size - length + 1)
        if rng.random() < 0.5:
            offset &= -BLOCK_SIZE
        data, done = rng.randbytes(length), c.c_uint32()
        status = dll.f2_overwrite(writer, ino, offset, data, length, c.byref(Time(now, 700)), c.byref(done))
        # Only a gap without address nodes is left out so far.
        assert status == OK and done.value == length or status == UNSUPPORTED and node.sparse, (ino, status)
        if done.value:
            model.write(volume, ino, offset, data[:done.value], now)
            accepted += 1
    return accepted


def test_overwrite(dll, name):
    disk, rng = Disk(load(name)), random.Random(name)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        for node in model.refused:
            overwrite(dll, writer, node.ino, 0, b"x", UNSUPPORTED)
        assert not disk.log, "a refused request wrote something"
        commit(dll, disk, writer)
        accepted = 0
        for step in range(4):
            if model.files:
                accepted += random_writes(dll, writer, volume, model, rng, 25, NOW + step)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
        assert accepted > 20 or not model.files, accepted


def largest(model):
    """A file in blocks and without holes, so every write succeeds."""
    dense = [n for n, _, _ in model.files.values() if not n.sparse and not n.inline_data]
    return max(dense, key=lambda n: n.size)


def test_segments(dll, name):
    """Cross segments, use up the free ones and take them back."""
    disk, rng = Disk(load(name)), random.Random(1)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        node = largest(model)
        size = min(node.size, 4 << 20)
        assert size >= 1 << 16, size
        commit(dll, disk, writer)
        full = rounds = 0
        for step in range(3):
            while True:
                data = rng.randbytes(size)
                done = c.c_uint32()
                status = dll.f2_overwrite(writer, node.ino, 0, data, size, c.byref(Time(NOW + step, 700)),
                                          c.byref(done))
                model.write(volume, node.ino, 0, data[:done.value], NOW + step)
                rounds += 1
                if status == FULL:
                    full += 1
                    break
                assert status == OK and done.value == size and not disk.misplaced
            # Blocks of the last checkpoint and of this one are both in use
            # until the commit, which must still have room for its nodes.
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
        assert full == 3 and rounds > 6, (full, rounds)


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
            overwrite(dll, writer, node.ino, 0, b"x", UNSUPPORTED)
            overwrite(dll, writer, 3, 0, b"x", UNSUPPORTED)
            commit(dll, disk, writer)
    disk = Disk(data)
    with writing(dll, disk) as (volume, writer):
        overwrite(dll, writer, node.ino, node.size, b"x", UNSUPPORTED)
        overwrite(dll, writer, node.ino, node.size - 1, b"xy", UNSUPPORTED)
        overwrite(dll, writer, node.ino, 1 << 63, b"x", UNSUPPORTED)
        overwrite(dll, writer, node.ino, node.size - 1, b"x")
        overwrite(dll, writer, node.ino, 0, b"")
        commit(dll, disk, writer)


def test_wrong_owner(dll, name):
    """Two files that share a block: neither may give it back."""
    disk = Disk(load(name))
    size = 1 << u32(disk.data, 1040)
    with opened(dll, disk) as volume:
        files = Model(volume).files.values()
        node, other = [n for n, _, _ in files if not n.inline_data and not n.sparse][:2]
    disk.mutate(node.block * size + node.data_start, disk.bytes_at(other.block * size + other.data_start, 4))
    for freed in (False, True):
        with writing(dll, disk) as (volume, writer):
            if freed:
                overwrite(dll, writer, other.ino, 0, b"x" * 10)
                commit(dll, disk, writer)
            disk.log.clear()
            overwrite(dll, writer, node.ino, 0, b"x" * 10, BAD)
            assert dll.f2_commit(writer) == IO and not disk.log


def test_holes(dll, name):
    """Fill gaps next to the data of a 5 GiB sparse file."""
    disk = Disk(load(name))
    size = 1 << u32(disk.data, 1040)
    counts = lambda node: (struct.unpack("<Q", disk.bytes_at(node.block * size + 24, 8))[0],
                           struct.unpack_from("<Q", newest_pack(disk)[1], 16)[0])
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        node = max((n for n, _, _ in model.files.values() if n.sparse), key=lambda n: n.size)
        blocks, valid = counts(node)
        for step, first in enumerate((3, (5 << 30) // size - 5, 5)):
            # Two bytes across a block boundary fill two blocks. The rest is zero.
            offset = (first + 1) * size - 1
            overwrite(dll, writer, node.ino, offset, b"ab", now=NOW + step)
            model.write(volume, node.ino, offset, b"ab", NOW + step)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
            node = volume.inode(node.ino)
            blocks, valid = blocks + 2, valid + 2
            assert counts(node) == (blocks, valid), step
            assert volume.read(node, first * size, 2 * size) == (OK, bytes(size - 1) + b"ab" + bytes(size - 1))
        overwrite(dll, writer, node.ino, 3 << 30, b"x", UNSUPPORTED)


def test_full_log(dll, name):
    """End a commit exactly on the last block of the data segment."""
    disk = Disk(load(name))
    size = 1 << u32(disk.data, 1040)
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        node = largest(model)
        for step in range(2):
            overwrite(dll, writer, node.ino, 0, b"x")
            commit(dll, disk, writer)
            segment, used = u32(newest_pack(disk)[1], 88), struct.unpack_from("<H", newest_pack(disk)[1], 118)[0]
            assert 0 < used < BLOCKS_PER_SEGMENT
            for i in range(BLOCKS_PER_SEGMENT - used):
                overwrite(dll, writer, node.ino, i % 8 * size, b"y", now=NOW + step)
                model.write(volume, node.ino, i % 8 * size, b"y", NOW + step)
            commit(dll, disk, writer)
            head = newest_pack(disk)[1]
            assert u32(head, 88) != segment and struct.unpack_from("<H", head, 118)[0] == 0
            check_disk(dll, disk, model)


def commits(dll, disk, steps=3, writes=8):
    """Several transactions. Returns the tree after each of them and the
    pages of the large file that ever changed."""
    rng, disks = random.Random(7), [disk.copy()]
    with writing(dll, disk) as (volume, writer):
        model = Model(volume)
        for step in range(steps):
            random_writes(dll, writer, volume, model, rng, writes, NOW + step)
            node = largest(model)
            data = rng.randbytes(min(node.size, 300 << 10))
            overwrite(dll, writer, node.ino, 0, data, now=NOW + step)
            model.write(volume, node.ino, 0, data, NOW + step)
            commit(dll, disk, writer)
            check_disk(dll, disk, model)
            disks.append(disk.copy())
    pages = sorted({at for _, known, _ in model.files.values() if isinstance(known, dict) for at in known})
    return [read_tree(dll, each, pages) for each in disks], pages


def test_power_cut(dll, name):
    base = load(name)
    disk = Disk(base)
    states, pages = commits(dll, disk)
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
            assert tree(volume, pages) == states[state][1], ("contents", state)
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
        random_writes(dll, writer, volume, model, rng, 10, NOW + 50)
        commit(dll, cut, writer)
        check_disk(dll, cut, model)
    return checked


def test_io_errors(dll, name):
    """Fail each write and flush in turn. The writer stops, the volume stays."""
    base = load(name)
    with opened(dll, Disk(base)) as volume:
        node = largest(Model(volume))
    pages = range(0, node.size // BLOCK_SIZE, 100)
    version, before = read_tree(dll, Disk(base), pages)
    data = random.Random(7).randbytes(min(node.size, 40 << 10))
    for fail in range(1000):
        disk, done = Disk(base), c.c_uint32()
        disk.fail_after = fail
        with writing(dll, disk) as (volume, writer):
            status = dll.f2_overwrite(writer, node.ino, 0, data, len(data), c.byref(Time(NOW, 700)), c.byref(done))
            if status == OK:
                status = dll.f2_commit(writer)
            if status == OK:
                break
            assert status == IO, status
            assert dll.f2_commit(writer) == IO
            overwrite(dll, writer, node.ino, 0, b"x", IO)
        now, after = read_tree(dll, disk, pages)
        # Only the flush after the last block may fail with it on the disk.
        assert (now, after) == (version, before) or now == version + 1 and disk.log.count(None) == 1
    assert fail > 10, fail
    return fail


def run(path, test, name):
    dll = c.CDLL(path)
    bind_writer(dll)
    return globals()[test](dll, name)


def main():
    large = ["sample", "sector-4096-512", "sector-16384-4096", "plain-ssa", "packed-ssa"]
    sealed = ["sector-4096-512", "sector-16384-4096"]  # Inodes with checksums.
    groups = [
        ("test_empty_commit", CLEAN, "new checkpoints keep every file"),
        ("test_refused", REFUSED, "volumes without SSA or with a pending replay are refused"),
        ("test_overwrite", CLEAN, "random overwrites match the model after each commit"),
        ("test_segments", large, "segments run out, commit and become free again"),
        ("test_full_log", large, "a commit can end on the last block of a segment"),
        ("test_holes", ["linux-7.3.8", "modern"], "filled holes are counted and otherwise zero"),
        ("test_refused_files", sealed, "pinned, protected and out of range writes are refused"),
        ("test_wrong_owner", ["sample"], "a block of another owner is not replaced"),
        ("test_power_cut", large, "a power cut leaves the old or the new checkpoint"),
        ("test_io_errors", large, "each failed write or flush leaves the old checkpoint"),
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
