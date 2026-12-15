# SPDX-License-Identifier: GPL-3.0-only
"""Create a large hashed directory and cross-directory hard links on Linux 7.3.8."""

import argparse
import gzip
import hashlib
from pathlib import Path
import shutil
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import run_vm
from make_lz4_fixture import IMAGE_BYTES, SETUP, initramfs, kernel_files, tool_files

STEM = "lookup-7.3.8"
WRITE = r"""
/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-LOOKUP -O extra_attr,inode_checksum,sb_checksum /dev/vda
$bb mount -t f2fs -o rw,inline_data,inline_dentry /dev/vda /mnt/f2fs
cd /mnt/f2fs
$bb mkdir many
i=10000
while test "$i" -lt 18192; do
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
test "$($bb ls -1 many | $bb wc -l)" -eq 8196
test "$($bb stat -c '%h' shared.bin)" = 3
for name in sub/alias.bin many/other.bin; do
    test "$($bb stat -c '%i' "$name")" = "$($bb stat -c '%i' shared.bin)"
done
test "$($bb cat many/한글-lookup.txt)" = original
$bb stat -c 'name=%n size=%s inode=%i links=%h' many shared.bin many/other.bin sub/alias.bin
i=10000
while test "$i" -lt 18192; do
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
    args = parser.parse_args()
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    runtime = args.runtime.resolve(strict=True)
    kernel, files = kernel_files(runtime)
    (work / "vmlinuz-virt").write_bytes(kernel)
    initramfs(work / "write.gz", files | tool_files(args.tools.resolve(strict=True)), SETUP + WRITE)
    initramfs(work / "verify.gz", files, SETUP + VERIFY)
    image = work / f"{STEM}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    run_vm(runtime, work, image.name, "write.gz", work / "write.log", "LOOKUP-WRITTEN")
    with image.open("rb") as f:
        digest = hashlib.file_digest(f, "sha256").hexdigest()
    run_vm(runtime, work, image.name, "verify.gz", work / "verify.log", "LOOKUP-VERIFIED", read_only=True)
    with image.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != digest:
            raise ValueError("Read-only verification changed the image")
    archive = work / f"{STEM}.img.gz"
    with image.open("rb") as source, archive.open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as stream:
            shutil.copyfileobj(source, stream)
    print("PASS Linux 7.3.8, 8,192 numbered files, case variants, Unicode and three hard links")
    print(digest, image.name)
    print(hashlib.sha256(archive.read_bytes()).hexdigest(), archive.name)


if __name__ == "__main__":
    main()
