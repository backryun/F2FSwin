# SPDX-License-Identifier: GPL-3.0-only
"""Make Linux 7.3.8 or 7.4 checkpoint fixtures from sparse mkfs.f2fs images on Windows."""

import argparse
import gzip
import hashlib
from pathlib import Path
import re
import stat
import struct
import subprocess
import sys
import tarfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import run_vm
from make_lz4_fixture import SETUP, initramfs, kernel_files, linux_version
from nat_fixture import BLOCK, BOUNDARY, SIZES
from test_core import crc32, u32

NAMES = ("before.bin", "after.bin")


def unpack(source, target, size):
    # Never expand a 320 GiB hole, including when the source archive is invalid.
    target.touch(exist_ok=False)
    subprocess.run(["fsutil.exe", "sparse", "setflag", str(target)], check=True)
    with tarfile.open(source, "r:gz") as tar, target.open("r+b") as output:
        member = tar.next()
        if (member is None or not member.isfile() or member.size != size or not member.sparse or
                sum(length for _, length in member.sparse) > 256 << 20):
            raise ValueError("Expected a sparse GNU tar member")
        # On Windows truncate() may explicitly zero every byte in the gap.
        output.seek(size - 1)
        output.write(b"\0")
        output.flush()
        if sum(length for _, length in ranges(target)) > 1 << 20:
            raise ValueError("Expected sparse output")
        with tar.extractfile(member) as stream:
            for start, length in member.sparse:
                if not 0 <= start <= start + length <= size or length > 32 << 20 or (start | length) % BLOCK:
                    raise ValueError("Unexpected sparse range")
                stream.seek(start)
                for offset in range(start, start + length, BLOCK):
                    data = stream.read(BLOCK)
                    if len(data) != BLOCK:
                        raise ValueError("Short input")
                    if data != bytes(BLOCK):
                        output.seek(offset)
                        output.write(data)


def seed_allocator(image):
    # Linux starts its free-NID scan at the beginning of a NAT block.
    # Only change the scan hint and checksums on the empty, private mkfs copy.
    with image.open("r+b") as disk:
        disk.seek(1024)
        sb = disk.read(3072)
        cp = u32(sb, 76)
        disk.seek(cp * BLOCK)
        head = bytearray(disk.read(BLOCK))
        if (u32(sb, 1664), u32(head, 160), u32(head, 164), u32(head, 152)) != (1, 4608, 192, 4):
            raise ValueError("Not the expected empty large-NAT layout")
        if u32(head, 192) != crc32(head[196:], crc32(head[:192])):
            raise ValueError("Bad checkpoint CRC")
        struct.pack_into("<I", head, 152, BOUNDARY - BLOCK // 9)
        checksum = crc32(head[196:], crc32(head[:192]))
        struct.pack_into("<I", head, 192, checksum)
        for page in (cp, cp + u32(head, 136) - 1):
            disk.seek(page * BLOCK)
            disk.write(head)
        if u32(head, 132) & 0x80:
            # The optional free/full cache also stores the checkpoint CRC.
            pages = (2 * u32(head, 160) + 8 + BLOCK - 1) // BLOCK
            disk.seek((cp + 512 - pages) * BLOCK + 4)
            disk.write(struct.pack("<I", checksum))


WRITE = """
$bb mount -t f2fs -o rw,nodiscard /dev/vda /mnt/f2fs
cd /mnt/f2fs
i=0
while test "$i" -lt 454; do
    : > "pad-$i"
    i=$((i+1))
done
$bb cp /before.bin before.bin
$bb cp /after.bin after.bin
while test "$i" -lt 502; do
    : > "pad-$i"
    i=$((i+1))
done
# Flush deferred data writes, then dirty more entries per NAT block than
# the checkpoint journal can hold. Both target lookups must use the bitmap.
$bb sync
$bb chmod 600 pad-* before.bin after.bin
$bb sync
# Rewrite only the group on the far side of the boundary one more time.
$bb chmod 640 after.bin pad-45[4-9] pad-4[6-9]? pad-50?
$bb stat -c 'name=%n inode=%i' pad-0 before.bin after.bin pad-501
cd /
$bb umount /mnt/f2fs
$bb sync
echo NAT-WRITTEN
$bb poweroff -f
"""
VERIFY = """
$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs
cd /mnt/f2fs
$bb stat -c 'name=%n inode=%i size=%s' before.bin after.bin
$bb sha256sum before.bin after.bin
test "$($bb ls -1 | $bb wc -l)" = 504
cd /
$bb umount /mnt/f2fs
echo NAT-VERIFIED
$bb poweroff -f
"""


def ranges(image):
    result = subprocess.check_output(["fsutil.exe", "sparse", "queryrange", str(image)])
    spans = []
    for line in result.splitlines():
        if not line.strip():
            continue
        start, length = (int(value, 16) for value in re.findall(rb"0x[0-9A-Fa-f]+", line))
        if (start | length) % BLOCK or start + length > image.stat().st_size:
            raise ValueError("Unexpected NTFS range")
        spans.append((start, length))
    if not spans or sum(length for _, length in spans) > 32 << 20:
        raise ValueError("Unexpected NTFS allocation")
    return spans


def blocks(image):
    with image.open("rb") as disk:
        for start, length in ranges(image):
            disk.seek(start)
            for offset in range(start, start + length, BLOCK):
                data = disk.read(BLOCK)
                if len(data) != BLOCK:
                    raise ValueError("Short NTFS extent")
                if data != bytes(BLOCK):
                    yield offset // BLOCK, data


def digest(image, archive=None):
    sha = hashlib.sha256()
    for number, page in blocks(image):
        record = struct.pack("<Q", number) + page
        sha.update(record)
        if archive is not None:
            archive.write(record)
    return sha.hexdigest()


def check_boundary(image):
    # A journal hit would bypass the NAT page even for the correct inode ID.
    with image.open("rb") as disk:
        def page(index):
            disk.seek(index * BLOCK)
            return disk.read(BLOCK)

        first = u32(page(0), 1024 + 76)
        cp = max((first, first + 512), key=lambda n: struct.unpack_from("<Q", page(n))[0])
        head = page(cp)
        journal = page(cp + u32(head, 140))
        if (u32(head, 132) & 0x405 != 0x405 or head[-1] & 1 or not page(cp + 1)[0] & 0x80 or
                struct.unpack_from("<HI", journal) != (1, 3)):
            raise ValueError("Expected opposite NAT copies and only the root in the journal")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    (work / "vmlinuz-virt").write_bytes(kernel)
    for name, size in SIZES.items():
        target = work / f"{name}.img"
        unpack(args.input / f"{name}.img.tar.gz", target, size)
        if name == "large":
            seed_allocator(target)
        setup = SETUP.replace("262144", str(size // 512))
        payload = {n: hashlib.shake_256(n.encode()).digest(8193 + i * 100)
                   for i, n in enumerate(NAMES)}
        inputs = {n: (stat.S_IFREG | 0o644, data) for n, data in payload.items()}
        initramfs(work / "write.gz", files | inputs, setup + WRITE)
        initramfs(work / "verify.gz", files, setup + VERIFY)
        run_vm(runtime, work, target.name, "write.gz", work / f"{name}-write.log", "NAT-WRITTEN")
        before = digest(target)
        log = run_vm(runtime, work, target.name, "verify.gz", work / f"{name}-verify.log",
                     "NAT-VERIFIED", read_only=True)
        if name == "large":
            check_boundary(target)
        first = BOUNDARY - 1 if name == "large" else 458
        for i, (n, data) in enumerate(payload.items()):
            if (f"name={n} inode={first + i} size={len(data)}" not in log.splitlines() or
                    f"{hashlib.sha256(data).hexdigest()}  {n}" not in log.splitlines()):
                raise ValueError("Linux data mismatch")
        suffix = "-7.4" if linux_version(runtime) == "7.4" else ""
        with (work / f"nat-{name}{suffix}.blocks.gz").open("xb") as output:
            with gzip.GzipFile(filename="", fileobj=output, mode="wb", mtime=0) as archive:
                if digest(target, archive) != before:
                    raise ValueError("Read-only remount changed the disk")
        print(name, before, log, flush=True)


if __name__ == "__main__":
    main()
