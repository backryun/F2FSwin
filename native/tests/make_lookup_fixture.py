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

# 64 trees of 512 directories with 20 names each. Only the first tree has
# file inodes of its own, the others are hard links to them. The last
# directory is reached at the end of a walk from the root.
WRITE_WALK = r"""
/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-WALK -O extra_attr,inode_checksum,sb_checksum /dev/vda
$bb mount -t f2fs -o rw,inline_data,inline_dentry /dev/vda /mnt/f2fs
cd /mnt/f2fs
echo shared > shared.bin
$bb mkdir base
i=10000
while test "$i" -lt 20240; do
    dir=base/part-$((1000+(i-10000)/20))
    test "$((i%20))" -ne 0 || $bb mkdir "$dir"
    echo "$i" >"$dir/document-$i.txt"
    i=$((i+1))
done
copy=101
while test "$copy" -lt 164; do
    $bb cp -al base "copy-$copy"
    copy=$((copy+1))
done
$bb mkdir last
$bb ln shared.bin last/alias.bin
echo only > last/only.txt
cd /
$bb umount /mnt/f2fs
$bb sync
echo LOOKUP-WRITTEN
$bb poweroff -f
"""
VERIFY_WALK = r"""
$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs
cd /mnt/f2fs
test "$($bb find . -mindepth 1 | $bb wc -l)" -eq 688196
test "$($bb find . -type d | $bb wc -l)" -eq 32834
test "$($bb find . -name 'document-*.txt' -links 64 | $bb wc -l)" -eq 655360
test "$($bb stat -c '%h %i' shared.bin)" = "2 $($bb stat -c '%i' last/alias.bin)"
for i in 10000 14321 20239; do
    name=part-$((1000+(i-10000)/20))/document-$i.txt
    test "$($bb cat "base/$name")" = "$i"
    test "$($bb stat -c '%i' "base/$name")" = "$($bb stat -c '%i' "copy-163/$name")"
done
$bb stat -c 'name=%n size=%s inode=%i links=%h' shared.bin last/only.txt base/part-1000/document-10000.txt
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
    cases.add_argument("--walk", action="store_true", help="Build 688,196 names for the volume walk tests.")
    args = parser.parse_args()
    count = 24576 if args.many else 8192
    length = 2 * IMAGE_BYTES if args.many or args.walk else IMAGE_BYTES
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
    if args.walk:
        stem, write, verify = "walk-7.3.8", WRITE_WALK, VERIFY_WALK
    timeout = 1800 if args.walk else 180
    initramfs(work / "write.gz", files | tool_files(args.tools.resolve(strict=True)) | inputs, setup + write)
    initramfs(work / "verify.gz", files | checks, setup + verify)
    image = work / f"{stem}.img"
    with image.open("xb") as output:
        output.truncate(length)
    run_vm(runtime, work, image.name, "write.gz", work / "write.log", "LOOKUP-WRITTEN", timeout=timeout)
    with image.open("rb") as f:
        digest = hashlib.file_digest(f, "sha256").hexdigest()
    run_vm(runtime, work, image.name, "verify.gz", work / "verify.log", "LOOKUP-VERIFIED",
           read_only=True, timeout=timeout)
    with image.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != digest:
            raise ValueError("Read-only verification changed the image")
    archive = work / f"{stem}.img.gz"
    with image.open("rb") as source, archive.open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as stream:
            shutil.copyfileobj(source, stream)
    if args.many or args.small or args.walk:
        (work / f"{stem}.sha256").write_text(digest + "\n", encoding="ascii")
    if args.small:
        print("PASS Linux 7.3.8, 4,096 small files verified against SHA-256")
    elif args.walk:
        print("PASS Linux 7.3.8, 688,196 names, 32,834 directories and files with 64 links")
    else:
        print(f"PASS Linux 7.3.8, {count:,} numbered files, case variants, Unicode and three hard links")
    print(digest, image.name)
    print(hashlib.sha256(archive.read_bytes()).hexdigest(), archive.name)


if __name__ == "__main__":
    main()
