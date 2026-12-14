# SPDX-License-Identifier: GPL-3.0-only
"""Read Linux 7.3.8 clusters via the real parser, exercising cache and failures."""
import ctypes as c
import hashlib
import json
from pathlib import Path
import random
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import FORMATS, describe_layout, fixture_files
from test_core import (BAD, BLOCK_SIZE, CANCELLED, FIXTURES, IO, NO_MEMORY, OK, UNSUPPORTED,
                       Image, bind, fixture, opened, page, rewrite_inode, u32, walk)

RAW_HASH = "529fb6d624fb28e7b162aa42cb3a93a90d12593b9b35fecb96b5a17b9c3c0297"
ZERO_HASH = "17dfcf3c585b8fe41f151ed925adf662cccd4bb9fa54077308a61bd690b26d81"


def manifest(name):
    return json.loads((FIXTURES / f"{name}-expected.json").read_text(encoding="utf-8"))


def sample_reads(dll, raw, contents):
    info = manifest("cluster-7.3.8")
    describe_layout(raw, info)
    with opened(dll, Image(raw)) as vol:
        root = vol.inode(3)
        entries = dict(walk(vol, root))
        assert vol.volume_info()[1] == "F2FS-CLUSTER"
        assert entries.keys() == contents.keys() == info.keys()
        assert dll.workspace_bytes(vol.handle) == 0
        for name, node in entries.items():
            fmt = FORMATS.get(name)
            if fmt:
                pages = 1 << fmt.log
                assert node.cluster_pages == pages
                assert node.addresses == 864 // pages * pages
                assert node.compression == (1 if fmt.codec == 1 else 4) | (2 if fmt.checksum else 0)
            expected = contents[name]
            assert node.size == len(expected) == info[name]["size"]
            assert vol.digest(node) == info[name]["sha256"] == hashlib.sha256(expected).hexdigest()
        rng = random.Random(0x738)
        for i in range(256):
            name = sorted(entries)[i % len(entries)]
            node = entries[name]
            start = rng.randrange(node.size + 1)
            length = rng.randrange(1, 65537)
            assert vol.read(node, start, length) == (OK, contents[name][start:start + length])
        # At log 8, 768 address slots fit per data node. NID fanout remains 1018.
        for n in (768, 1536, 2304, 3072):
            start = n * BLOCK_SIZE - 9
            assert vol.read(entries["deep.lz4"], start, 56) == (OK, contents["deep.lz4"][start:start + 56])
        high = dll.workspace_bytes(vol.handle)
        assert 1024 * 1024 < high <= 2304 * 1024
        print(f"PASS 16 file hashes, 256 seeks, log 2-8, LZ4HC 3/9/12/16, Zstd 1/6/9, peak {high} bytes.")

    # Linux only aligns regular files. Compression policy on a directory
    # never rounds down its address array or changes inline dentry capacity.
    inherited = Image(raw)
    def inherit(p):
        struct.pack_into("<I", p, 80, u32(p, 80) | 4)
        struct.pack_into("<BBH", p, 392, 1, 8, 16 << 8)
    rewrite_inode(inherited, root, inherit)
    with opened(dll, inherited) as vol:
        directory = vol.inode(3)
        assert directory.addresses == root.addresses and not directory.cluster_pages
        assert dict(walk(vol, directory)).keys() == entries.keys()
    return entries


def payloads(raw, node):
    inode = page(raw, node.block)
    slots = struct.unpack_from(f"<{node.cluster_pages}I", inode, node.data_start)
    assert slots[0] == 0xfffffffe
    return tuple(n for n in slots[1:] if 0 < n < 0xfffffffe)


def check_cache(dll, raw, entries, contents):
    a, b = entries["lz4-8.cmp"], entries["zstd-8.cmp"]
    src = payloads(raw, a)
    dst = payloads(raw, b)
    assert len(src) == 233 and len(dst) == 231
    first, second = contents["lz4-8.cmp"], contents["zstd-8.cmp"]
    backing = Image(raw)
    with opened(dll, backing) as vol:
        assert vol.read(entries["tiny.txt"], 0, 8) == (OK, contents["tiny.txt"][:8])
        assert dll.workspace_bytes(vol.handle) == 0
        dll.workspace_limit(vol.handle, 1024)
        assert vol.read(a, 0, 64) == (NO_MEMORY, b"")
        assert dll.workspace_bytes(vol.handle) == 0
        dll.workspace_limit(vol.handle, 0xffffffff)
        assert vol.read(a, 0, 64) == (OK, first[:64])
        backing.failed.add(src[0])
        assert vol.read(a, 19998, 53) == (OK, first[19998:20051])
        assert vol.read(b, 0, 64) == (OK, second[:64])
        # Displaced data must be fetched again. Failed re-use of the workspace
        # must not leave either cache key live.
        assert vol.read(a, 0, 16) == (IO, b"")
        backing.failed.add(dst[-1])
        assert vol.read(b, 0, 16) == (IO, b"")
        backing.failed.clear()
        assert vol.read(a, 0, 64) == (OK, first[:64])
        # A successful remount resets the key and both callbacks.
        backing.failed.add(src[0])
        assert dll.f2_mount(vol.handle, backing.callback, vol.handle, len(raw)) == OK
        dll.workspace_limit(vol.handle, 0xffffffff)
        assert vol.read(vol.inode(a.ino), 0, 64) == (IO, b"")
        assert vol.read(vol.inode(b.ino), 0, 64) == (OK, second[:64])

    for target in (dst[0], dst[116], dst[-1]):
        flag = c.c_uint8(0)
        seen = []
        class Cancel(Image):
            def read_block(self, context, index, dest):
                result = super().read_block(context, index, dest)
                if index in dst:
                    seen.append(index)
                    if index == target:
                        flag.value = 1
                return result
        with opened(dll, Cancel(raw)) as vol:
            done = c.c_uint32(123)
            buf = (c.c_uint8 * 4096)()
            rc = dll.f2_read_cancellable(vol.handle, c.byref(b), 0, buf, len(buf), c.byref(done), c.byref(flag))
            assert rc == CANCELLED and done.value == 0 and seen[-1] == target
            seen.clear()
            assert vol.read(b, 0, 4096) == (OK, second[:4096])
            assert tuple(seen) == dst
    print("PASS lazy workspace, allocation refusal, cache hit/eviction, remount, I/O failure and cancellation.")


def check_bad(dll, raw, entries, contents):
    node = entries["zstd-8.cmp"]
    for level in (0, 22, 23, 255):
        image = Image(raw)
        rewrite_inode(image, node, lambda p: p.__setitem__(395, level))
        with opened(dll, image) as vol:
            f = vol.inode(node.ino)
            assert vol.read(f, 0, 44) == ((OK, contents["zstd-8.cmp"][:44]) if level <= 22 else (UNSUPPORTED, b""))
    for name, offset in (("lz4hc-12.cmp", 4), ("zstd-5.cmp", 24), ("zstd-8.cmp", 0)):
        node = entries[name]
        address = payloads(raw, node)[0] * BLOCK_SIZE
        image = Image(raw)
        if offset:
            image.flip(address + offset)
        else:
            image.mutate(address, b"\xff" * 4)
        with opened(dll, image) as vol:
            assert vol.read(node, 3011, 128) == (BAD, b"")
            assert vol.read(entries["zstd-2.cmp"], 0, 33) == (OK, contents["zstd-2.cmp"][:33])
            assert vol.read(node, 1, 32) == (BAD, b"")
    print("PASS Zstd level bounds, bad CRC, invalid frame, oversized length, retry after other valid file.")


def zero_slots(dll):
    raw = fixture("zero-slots")
    assert hashlib.sha256(raw).hexdigest() == ZERO_HASH
    info = manifest("zero-slots")
    with opened(dll, Image(raw)) as vol:
        files = dict(walk(vol, vol.inode(3)))
        assert files.keys() == info.keys()
        node = files["zero-slots.cmp"]
        assert node.addresses == 0 and node.cluster_pages == 256
        for name, node in files.items():
            assert node.size == info[name]["size"] and vol.digest(node) == info[name]["sha256"]
    print("PASS zero inode data slots, 900 inline xattr words, first cluster mapped by a direct node.")


if __name__ == "__main__":
    lib = c.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(lib)
    source = fixture("cluster-7.3.8")
    assert hashlib.sha256(source).hexdigest() == RAW_HASH
    original = fixture_files()
    files = sample_reads(lib, source, original)
    check_cache(lib, source, files, original)
    check_bad(lib, source, files, original)
    zero_slots(lib)
