# SPDX-License-Identifier: GPL-3.0-only
"""Cross-check the native parser against a volume updated by Alpine 7.3.8."""
import ctypes
import hashlib
import json
import struct
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_core import BAD, FIXTURES, Image, OK, FILE, bind, fixture, opened, rewrite_inode, walk

RAW_SHA256 = "362d3e621a077bacd2bd73de367ed1c71f90a508afa3fb304bc43cb544c98fb4"


def main():
    dll = ctypes.CDLL(str(Path(sys.argv[1]).resolve()))
    bind(dll)
    data = fixture("linux-7.3.8")
    assert hashlib.sha256(data).hexdigest() == RAW_SHA256
    manifest = json.loads((FIXTURES / "linux-7.3.8-expected.json").read_text(encoding="utf-8"))
    sparse = json.loads((FIXTURES / "modern-expected.json").read_text(encoding="utf-8"))["sparse.bin"]
    with opened(dll, Image(data)) as volume:
        info, _ = volume.volume_info()
        assert info[1] == 0x968 and info[3] & 1
        entries = dict(walk(volume, volume.inode(info[5])))
        assert {p for p, f in entries.items() if f.kind == FILE} == set(manifest) | {"sparse.bin"}
        for name, reference in manifest.items():
            node = entries[name]
            assert node.size == reference["size"] and volume.digest(node) == reference["sha256"], name
        assert entries["linux738/linux-7.3.8.txt"].ino == 16
        assert entries["linux738/한글 파일.txt"].ino == 15
        tiny = entries["tiny.txt"]
        assert (tiny.mode, tiny.uid, tiny.gid) == (0o100644, 0, 0)
        assert entries["linux738"].mode == 0o40755
        assert (tiny.birth, tiny.atime, tiny.mtime, tiny.ctime) == (
            17971408549801852, 17971408550221852, 17971408549811852, 17971408549811852)
        assert entries["linux738"].mtime == 17971499811140000
        node = entries["sparse.bin"]
        assert node.size == sparse["size"]
        for part in sparse["parts"]:
            chunk = bytes.fromhex(part["hex"])
            assert volume.read(node, part["offset"], len(chunk)) == (OK, chunk)
        # Do not confuse a valid positive file position with the 32-bit FILE_USE_FILE_POINTER_POSITION.
        assert volume.read(node, 0xfffffffe, 8) == (OK, bytes(8))
        print(f"PASS Linux 7.3.8-0-virt: checkpoint {info[2]}, flags {info[3]:#x}, "
              f"{len(manifest)} SHA-256 matches including Korean names, 5 GiB sparse ranges.")
    image = Image(data)
    def change_owner(page):
        struct.pack_into("<H", page, 0, 0o106751)
        struct.pack_into("<II", page, 4, 0x80000001, 0xfeed1234)
    rewrite_inode(image, tiny, change_owner)
    with opened(dll, image) as volume:
        updated = volume.inode(tiny.ino)
        assert (updated.mode, updated.uid, updated.gid) == (0o106751, 0x80000001, 0xfeed1234)
    image.flip(tiny.block * 4096 + 4)
    with opened(dll, image) as volume:
        assert dll.f2_inode(volume.handle, tiny.ino, ctypes.byref(updated)) == BAD
    assert hashlib.sha256(data).hexdigest() == RAW_SHA256


if __name__ == "__main__":
    main()
