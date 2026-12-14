# SPDX-License-Identifier: GPL-3.0-only
"""Compare two independent Linux boots after a reset without unmount."""

import argparse
import gzip
import hashlib
from pathlib import Path
import re
import shutil
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_lz4_fixture import IMAGE_BYTES, SETUP, initramfs, kernel_files, tool_files
from make_cluster_fixture import run_vm


STEM = "recovery-7.3.8"
INPUTS = {
    "before": b"A" * 8192,
    "after": b"B" * 12345,
    "again": b"Z" * 12345,
    "keep": b"checkpoint data\n",
    "lost": b"deleted while open\n",
    "new": b"F2FS recovery\n",
    "end": b"end of fsynced sparse file\n",
}
CHECKPOINT = {"edited.bin": INPUTS["before"], "keep.txt": INPUTS["keep"]}
RECOVERED = {
    "edited.bin": INPUTS["again"],
    "keep.txt": INPUTS["keep"],
    "added.txt": INPUTS["new"],
    "sparse.bin": bytes(1031 * 4096) + INPUTS["end"],
}
MOUNT = "$bb mount -t f2fs -o rw,mode=lfs,background_gc=off /dev/vda /mnt/f2fs\ncd /mnt/f2fs\n"


def crash(clean_base):
    base = """
/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-RECOVER -O extra_attr,inode_checksum,sb_checksum,inode_crtime,flexible_inline_xattr /dev/vda
""" + MOUNT + """
$bb cp /before edited.bin
$bb cp /keep keep.txt
$bb cp /lost removed.txt
$bb sync
"""
    if clean_base:
        base += "$bb rm removed.txt\ncd /\n$bb umount /mnt/f2fs\n" + MOUNT
    else:
        base += "exec 9<removed.txt\n$bb rm removed.txt\n$bb sync\n"
    return base + """
$bb dd if=/after of=edited.bin bs=4096 conv=fsync
$bb dd if=/again of=edited.bin bs=4096 conv=fsync
$bb dd if=/new of=added.txt bs=4096 conv=fsync
$bb dd if=/end of=sparse.bin bs=4096 seek=1031 conv=fsync
$bb echo 'RESET NOW'
echo b >/proc/sysrq-trigger
"""


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runtime", "tools", "workdir"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--clean-base", action="store_true", help="Remount before fsync, retaining the UMOUNT flag")
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    files.update(tool_files(args.tools))
    (work / "vmlinuz-virt").write_bytes(kernel)
    stem = "remount-7.3.8" if args.clean_base else STEM
    image = work / f"{stem}.img"
    with image.open("xb") as disk:
        disk.truncate(IMAGE_BYTES)
    initramfs(work / "write.gz", files | {n: (stat.S_IFREG | 0o644, p) for n, p in INPUTS.items()},
              SETUP + crash(args.clean_base))
    log = run_vm(runtime, work, image.name, "write.gz", work / "write.log", "RESET NOW")
    if "sysrq: Resetting" not in log:
        raise RuntimeError("The guest did not reset")
    original = digest(image)
    for stage, expected, readonly in (("checkpoint", CHECKPOINT, True), ("replay", RECOVERED, False)):
        disk = image if readonly else work / "linux-replayed.img"
        if not readonly:
            shutil.copyfile(image, disk)
        opts = "ro,norecovery" if readonly else "rw"
        initramfs(work / f"{stage}.gz", files, SETUP + f"""
test "$($bb cat /sys/class/block/vda/ro)" = {int(readonly)}
$bb mount -t f2fs -o {opts} /dev/vda /mnt/f2fs
cd /mnt/f2fs
$bb sha256sum *
cd /
$bb umount /mnt/f2fs
$bb echo 'READ COMPLETE'
$bb poweroff -f
""")
        log = run_vm(runtime, work, disk.name, f"{stage}.gz", work / f"{stage}.log",
                     "READ COMPLETE", read_only=readonly)
        hashes = {name: value for value, name in re.findall(r"^([a-f0-9]{64})  (.+)$", log, re.M)}
        if hashes != {name: hashlib.sha256(data).hexdigest() for name, data in expected.items()}:
            raise ValueError(f"{stage} file mismatch: {hashes}")
        if digest(image) != original:
            raise ValueError("Crash image changed")
        print(stage, hashes)
    with image.open("rb") as source, (work / f"{stem}.img.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as packed:
            shutil.copyfileobj(source, packed)
    print(stem, original)


if __name__ == "__main__":
    main()
