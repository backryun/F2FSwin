# SPDX-License-Identifier: GPL-3.0-only
"""Create a large hashed directory and cross-directory hard links on Linux 7.3.8."""

import argparse
import gzip
import hashlib
from pathlib import Path
import shutil
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import run_vm
from make_lz4_fixture import IMAGE_BYTES, SETUP, initramfs, kernel_files, tool_files

STEM = "lookup-7.3.8"
SMALL_SIZES = (64, 512, 2048, 8192)


def small_files():
    files = {}
    hashes = []
    for i in range(4096):
        name = f"small/item-{i:04d}.bin"
        data = hashlib.shake_256(name.encode("ascii")).digest(SMALL_SIZES[i % len(SMALL_SIZES)])
        files["input/" + name] = (stat.S_IFREG | 0o644, data)
        hashes.append(hashlib.sha256(data).hexdigest() + "  " + name + "\n")
    return files, "".join(hashes).encode("ascii")


WRITE_SMALL = r"""
/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-SMALL -O extra_attr,inode_checksum,sb_checksum /dev/vda
$bb mount -t f2fs -o rw,inline_data,inline_dentry /dev/vda /mnt/f2fs
cd /mnt/f2fs
$bb mkdir small
for file in /input/small/*; do
    $bb cp "$file" small/
done
cd /
$bb umount /mnt/f2fs
$bb sync
echo LOOKUP-WRITTEN
$bb poweroff -f
"""

VERIFY_SMALL = r"""
$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs
cd /mnt/f2fs
test "$($bb ls -1 small | $bb wc -l)" -eq 4096
$bb sha256sum -c /small.sha256 >/dev/null
cd /
$bb umount /mnt/f2fs
echo LOOKUP-VERIFIED
$bb poweroff -f
"""


WRITE = r"""
/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-LOOKUP -O extra_attr,inode_checksum,sb_checksum /dev/vda
$bb mount -t f2fs -o rw,inline_data,inline_dentry /dev/vda /mnt/f2fs
cd /mnt/f2fs
$bb mkdir many
i=10000
while test "$i" -lt @END@; do
    echo "$i" >"many/document-$i.txt"
    i=$((i+1))
done
echo upper > many/ReadMe.txt
echo lower > many/README.txt
echo original > many/한글-lookup.txt
$bb mkdir sub
echo shared > shared.bin
$bb ln shared.bin sub/alias.bin
$bb ln shared.bin many/other.bin
cd /
$bb umount /mnt/f2fs
$bb sync
echo LOOKUP-WRITTEN
$bb poweroff -f
"""
VERIFY = r"""
$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs
cd /mnt/f2fs
test "$($bb ls -1 many | $bb wc -l)" -eq @COUNT@
test "$($bb stat -c '%h' shared.bin)" = 3
for name in sub/alias.bin many/other.bin; do
    test "$($bb stat -c '%i' "$name")" = "$($bb stat -c '%i' shared.bin)"
done
test "$($bb cat many/한글-lookup.txt)" = original
$bb stat -c 'name=%n size=%s inode=%i links=%h' many shared.bin many/other.bin sub/alias.bin
i=10000
while test "$i" -lt @END@; do
    read contents < "many/document-$i.txt"
    test "$contents" = "$i"
    i=$((i+1))
done
cd /
$bb umount /mnt/f2fs
echo LOOKUP-VERIFIED
$bb poweroff -f
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    cases = parser.add_mutually_exclusive_group()
    cases.add_argument("--many", action="store_true", help="Build the optional 24,580-entry benchmark image.")
    cases.add_argument("--small", action="store_true", help="Build 4,096 small files for the NTFS copy test.")
    args = parser.parse_args()
    count = 24576 if args.many else 8192
    length = 2 * IMAGE_BYTES if args.many else IMAGE_BYTES
    stem = "many-7.3.8" if args.many else STEM
    setup = SETUP.replace("262144", str(length // 512))
    write = WRITE.replace("@END@", str(10000 + count))
    if args.many:
        write = write.replace("F2FS-LOOKUP", "F2FS-MANY")
    verify = VERIFY.replace("@END@", str(10000 + count)).replace("@COUNT@", str(count + 4))
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    runtime = args.runtime.resolve(strict=True)
    kernel, files = kernel_files(runtime)
    (work / "vmlinuz-virt").write_bytes(kernel)
    inputs, checks = {}, {}
    if args.small:
        stem, write, verify = "small-7.3.8", WRITE_SMALL, VERIFY_SMALL
        inputs, manifest = small_files()
        checks["small.sha256"] = (stat.S_IFREG | 0o644, manifest)
        (work / "small.sha256").write_bytes(manifest)
    initramfs(work / "write.gz", files | tool_files(args.tools.resolve(strict=True)) | inputs, setup + write)
    initramfs(work / "verify.gz", files | checks, setup + verify)
    image = work / f"{stem}.img"
    with image.open("xb") as output:
        output.truncate(length)
    run_vm(runtime, work, image.name, "write.gz", work / "write.log", "LOOKUP-WRITTEN")
    with image.open("rb") as f:
        digest = hashlib.file_digest(f, "sha256").hexdigest()
    run_vm(runtime, work, image.name, "verify.gz", work / "verify.log", "LOOKUP-VERIFIED", read_only=True)
    with image.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != digest:
            raise ValueError("Read-only verification changed the image")
    archive = work / f"{stem}.img.gz"
    with image.open("rb") as source, archive.open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as stream:
            shutil.copyfileobj(source, stream)
    if args.many or args.small:
        (work / f"{stem}.sha256").write_text(digest + "\n", encoding="ascii")
    if args.small:
        print("PASS Linux 7.3.8, 4,096 small files verified against SHA-256")
    else:
        print(f"PASS Linux 7.3.8, {count:,} numbered files, case variants, Unicode and three hard links")
    print(digest, image.name)
    print(hashlib.sha256(archive.read_bytes()).hexdigest(), archive.name)


if __name__ == "__main__":
    main()
