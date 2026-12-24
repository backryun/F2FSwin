# SPDX-License-Identifier: GPL-3.0-only
"""Create a 4 KiB F2FS volume with compressed, verified files in Alpine Linux or Linux 7.4."""

import argparse
import gzip
import hashlib
from pathlib import Path
import shutil
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_lz4_fixture import linux_version
from make_verity_fixture import (
    IMAGE_BYTES, SETUP, initramfs, kernel_files, run_vm, tool_files, verity_tools,
)

STEM = "combined4k-7.3.8"
SALT = "00112233445566778899aabbccddeeff"


def payload():
    # The tail, Merkle tree and descriptor live in the first direct node.
    return b"".join(bytes([65 + i % 26]) * 4096 for i in range(1024)) + b"Z" * 137


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runtime", "tools", "verity-tools", "workdir"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    files.update(tool_files(args.tools))
    files.update(verity_tools(args.verity_tools))
    (work / "vmlinuz-virt").write_bytes(kernel)
    data = payload()
    mode = stat.S_IFREG | 0o644
    manifest = f"{hashlib.sha256(data).hexdigest()}  deep.cmp\n"
    files["manifest"] = (mode, manifest.encode("ascii"))
    mount = "$bb mount -t f2fs -o"
    write = f"""
/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-BOTH -O extra_attr,inode_checksum,sb_checksum,inode_crtime,flexible_inline_xattr,compression,verity /dev/vda
{mount} rw,compress_algorithm=lz4,compress_log_size=2,compress_extension=cmp,compress_chksum /dev/vda /mnt/f2fs
$bb cp /input /mnt/f2fs/deep.cmp
$bb sync
$bb umount /mnt/f2fs
{mount} rw /dev/vda /mnt/f2fs
cd /mnt/f2fs
/usr/bin/fsverity enable --hash-alg=sha256 --block-size=4096 --salt={SALT} deep.cmp
"""
    verify = f"""
test "$($bb cat /sys/class/block/vda/ro)" = 1
{mount} ro,norecovery /dev/vda /mnt/f2fs
cd /mnt/f2fs
"""
    checks = """
$bb sha256sum -c /manifest
saved=$($f2io get_cblocks deep.cmp)
test "$saved" -gt 0
$bb echo "Saved $saved"
/usr/bin/fsverity measure deep.cmp
cd /
$bb umount /mnt/f2fs
$bb echo 'F2FS COMBINED PASS'
$bb poweroff -f
"""
    image = work / f"combined4k-{linux_version(runtime)}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    for stage, script in (("write", write), ("verify", verify)):
        readonly = stage == "verify"
        initrd = work / f"{stage}.gz"
        inputs = files if readonly else files | {"input": (mode, data)}
        initramfs(initrd, inputs, SETUP + script + checks)
        log = run_vm(runtime, work, image.name, initrd.name, work / f"{stage}.log",
                     "F2FS COMBINED PASS", read_only=readonly)
        with image.open("rb") as source:
            current = hashlib.file_digest(source, "sha256").hexdigest()
        summary = [s for s in log.splitlines() if s.startswith(("Saved ", "sha256:"))]
        if len(summary) != 2 or (readonly and (current, summary) != previous):
            raise ValueError("File measurement, compression savings or disk hash changed")
        previous = current, summary
        print(stage, current, summary)
    with image.open("rb") as source, (work / f"{image.name}.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as packed:
            shutil.copyfileobj(source, packed)


if __name__ == "__main__":
    main()
