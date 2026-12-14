# SPDX-License-Identifier: GPL-3.0-only
"""Make and independently verify a Linux 7.3.8 F2FS_FEATURE_RO image."""

import argparse
import gzip
import hashlib
from pathlib import Path
import re
import shutil
import stat
import struct
import sys
import tarfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import BLOCK_BYTES, crc32_f2fs, run_vm
from make_lz4_fixture import IMAGE_BYTES, SETUP, archive_data, initramfs, kernel_files, tool_files


STEM = "readonly-7.3.8"
LABEL = "F2FS-READONLY"
BLOCKS_PER_SEGMENT = 512
READONLY_FEATURE = 0x4000
MARK_WRITE = "LINUX 7.3.8 READONLY IMAGE CREATED"
MARK_READ = "LINUX 7.3.8 READONLY IMAGE VERIFIED"
FILE_MODE = stat.S_IFREG | 0o644


def contents():
    bulk = b"".join(bytes([65 + i % 26]) * BLOCK_BYTES for i in range(1024))
    return {
        "bulk.bin": bulk + bytes([65 + 1024 % 26]) * 137,
        "empty.bin": b"",
        "short.txt": b"F2FS read-only layout\n",
        "sub/nested.txt": b"Nested read-only file\n",
    }


def sload_tools(tools):
    with tarfile.open(tools / "f2fs-tools-1.16.0-r4.apk", "r:gz", ignore_zeros=True) as apk:
        alias = apk.getmember("usr/sbin/sload.f2fs")
        if not alias.issym() or alias.linkname != "fsck.f2fs":
            raise ValueError("Unexpected Alpine sload.f2fs executable")
        return {
            "usr/sbin/fsck.f2fs": (stat.S_IFREG | 0o755, archive_data(apk, "usr/sbin/fsck.f2fs")),
            alias.name: (stat.S_IFLNK | 0o777, alias.linkname.encode("ascii")),
        }


WRITE = f"""
test "$($bb cat /sys/class/block/vda/ro)" = 0
/usr/sbin/mkfs.f2fs -f -t 0 -T 1700000000 -l {LABEL} -O ro /dev/vda
/usr/sbin/sload.f2fs -f /payload /dev/vda
$bb sync
$bb echo '{MARK_WRITE}'
$bb poweroff -f
"""

VERIFY = f"""
test "$($bb cat /sys/class/block/vda/ro)" = 1
$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs
$bb grep -E '^/dev/vda /mnt/f2fs f2fs ro,.*[, ]norecovery,.*[, ]active_logs=2([, ]|$)' /proc/mounts
cd /mnt/f2fs
$bb sha256sum -c /fixture-hashes
$bb stat -c 'inode=%i size=%s blocks=%b mode=%a name=%n' . bulk.bin empty.bin short.txt sub sub/nested.txt
$f2io fiemap 0 1025 bulk.bin
cd /
$bb umount /mnt/f2fs
$bb echo '{MARK_READ}'
$bb poweroff -f
"""


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def inspect_layout(path, linux_log, bulk):
    def u32(data, offset):
        return struct.unpack_from("<I", data, offset)[0]

    def u64(data, offset):
        return struct.unpack_from("<Q", data, offset)[0]

    with path.open("rb") as image:
        def block(number):
            image.seek(number * BLOCK_BYTES)
            data = image.read(BLOCK_BYTES)
            if len(data) != BLOCK_BYTES:
                raise ValueError(f"Truncated block {number}")
            return data

        superblock = block(0)[1024:]
        if (block(1)[1024:] != superblock or u32(superblock, 0) != 0xf2f52010 or
                u32(superblock, 16) != 12 or u32(superblock, 20) != 9 or
                u32(superblock, 64) != 0 or u32(superblock, 2180) != READONLY_FEATURE):
            raise ValueError("Expected identical superblocks for an SSA-less 4 KiB RO image")
        cp, sit, nat, ssa, main = struct.unpack_from("<5I", superblock, 76)
        if ssa != main:
            raise ValueError("Expected empty SSA extent")

        packs = (cp, cp + BLOCKS_PER_SEGMENT)
        candidates = []
        for head in packs:
            page = block(head)
            count = u32(page, 136)
            if not 2 <= count < BLOCKS_PER_SEGMENT:
                raise ValueError("Invalid checkpoint length")
            tail = block(head + count - 1)
            for end in (page, tail):
                offset = u32(end, 164)
                if not 192 <= offset <= BLOCK_BYTES - 4 or u32(end, offset) != crc32_f2fs(end[:offset]):
                    raise ValueError("Invalid checkpoint checksum")
            if u64(page, 0) != u64(tail, 0):
                raise ValueError("Invalid checkpoint pair")
            candidates.append(page)

        # Both images are produced together and have equal checkpoint versions.
        # Linux chooses pack 1 on a tie.
        first, second = candidates
        if u64(first, 0) != u64(second, 0) or u64(first, 16) <= u64(second, 16):
            raise ValueError("Expected pack 1 to describe the loaded image and pack 2 to describe mkfs")
        if u32(first, 24) or not u32(first, 132) & 1:
            raise ValueError("Expected an unmounted RO image without GC reserve")

        extent = re.search(r"^0\s+([0-9a-f]{16}) ([0-9a-f]{16}) ([0-9a-f]{16}) [0-9a-f]{8}$",
                           linux_log, re.MULTILINE)
        if extent is None:
            raise ValueError("Expected a contiguous Linux FIEMAP extent for bulk.bin")
        logical, physical, size = (int(field, 16) for field in extent.groups())
        if logical or physical % BLOCK_BYTES or size != (len(bulk) + BLOCK_BYTES - 1) // BLOCK_BYTES * BLOCK_BYTES:
            raise ValueError("Unexpected FIEMAP extent bounds")
        image.seek(physical)
        if image.read(len(bulk)) != bulk:
            raise ValueError("Raw extent disagrees with the file bytes read by Linux")
        start = (physical // BLOCK_BYTES - main) // BLOCKS_PER_SEGMENT
        stop = ((physical + size - 1) // BLOCK_BYTES - main) // BLOCKS_PER_SEGMENT
        hot_data = u32(first, 84)
        if not 0 <= start < stop == hot_data:
            raise ValueError("The bulk file must span at least one closed segment and the current data segment")
        print(f"PASS layout CP/SIT/NAT/main={cp}/{sit}/{nat}/{main}, SSA empty, "
              f"bulk physical block {physical // BLOCK_BYTES} spans segments {start}–{stop}, "
              f"current node segment {u32(first, 36)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True,
                        help="Directory containing the Alpine kernel and BusyBox APKs and QEMU")
    parser.add_argument("--tools", type=Path, required=True,
                        help="Directory containing the Alpine x86-64 tool APKs used by make_lz4_fixture.py")
    parser.add_argument("--workdir", type=Path, required=True, help="New directory for generated outputs")
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    tools = args.tools.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    files.update(tool_files(tools))
    (work / "vmlinuz-virt").write_bytes(kernel)

    data = contents()
    payload = {f"payload/{name}": (FILE_MODE, body) for name, body in data.items()}
    hashes = "".join(f"{hashlib.sha256(body).hexdigest()}  {name}\n" for name, body in data.items())
    initramfs(work / "write-initrd.gz", files | payload | sload_tools(tools), SETUP + WRITE)
    initramfs(work / "verify-initrd.gz", files | {"fixture-hashes": (FILE_MODE, hashes.encode("ascii"))},
              SETUP + VERIFY)
    image = work / f"{STEM}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    run_vm(runtime, work, image.name, "write-initrd.gz", work / "write.log", MARK_WRITE)
    before = digest(image)
    linux_log = run_vm(runtime, work, image.name, "verify-initrd.gz", work / "verify.log", MARK_READ, read_only=True)
    if digest(image) != before:
        raise ValueError("Image changed during read-only boot")
    inspect_layout(image, linux_log, data["bulk.bin"])
    compressed = work / f"{STEM}.img.gz"
    with image.open("rb") as source, compressed.open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as archive:
            shutil.copyfileobj(source, archive)
    (work / "fixture-hashes.txt").write_text(hashes, encoding="ascii", newline="\n")
    print(f"PASS Linux 7.3.8 verified {len(data)} file hashes and unchanged raw SHA-256 {before}")
    print(f"Compressed SHA-256 {digest(compressed)}")


if __name__ == "__main__":
    main()
