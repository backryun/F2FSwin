# SPDX-License-Identifier: GPL-3.0-only
"""Create a volume whose files use every kind of address node.

Linux 7.4 writes the files and reads them again after a second boot. Use a
freshly formatted base image for each block size. See
tests/fixtures/sizes-7.4.txt.
"""

import argparse
import hashlib
import lzma
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_lz4_fixture import initramfs
from make_orphan_fixture import runtime_files, update

IMAGE_BYTES = {4096: 128 << 20, 16384: 256 << 20}
# One page in the inode, in each direct node and in several places below
# the two indirect nodes and the double-indirect one.
DEEP = {
    4096: (0, 1, 1500, 2500, 5000, 500_000, 1_500_000, 2_200_000, 3_500_000, 1_000_000_000),
    16384: (0, 1, 5000, 10_000, 20_000, 10_000_000, 20_000_000, 40_000_000, 100_000_000, 1_000_000_000),
}
RESERVED = {4096: 2500, 16384: 4200}  # Pages preallocated, past the slots of the inode.
WRITTEN = range(100, 104)
INLINE = {4096: 3452, 16384: 15740}  # The largest contents that fit into the inode.
DENSE = 40


def small_files(block):
    limit = INLINE[block]
    return {
        "empty.txt": b"",
        "inline.txt": b"Contents inside the inode\n",
        "full.txt": update(1, limit),
        "over.txt": update(2, limit + 1),
        "dense.bin": b"".join(update(i, block) for i in range(DENSE)) + b"end",
    }


def run(args, work, block, image, script, stage, readonly):
    wide = block == 16384
    kernel, files, setup = runtime_files(args.runtime.resolve(), work, wide)
    setup = setup.replace("524288", str(IMAGE_BYTES[block] // 512))
    regular = stat.S_IFREG | 0o644
    files |= {f"small/{name}": (regular, data) for name, data in small_files(block).items()}
    files |= {f"pages/{page}": (regular, update(page, block)[:block]) for page in (*DEEP[block], *WRITTEN)}
    initramfs(work / "boot.gz", files, setup + script + "\n$bb umount /mnt/f2fs\necho COMPLETE\n$bb poweroff -f\n")
    log = work / f"{stage}.log"
    with log.open("xb") as out:
        subprocess.run([
            args.qemu.resolve(), "-L", args.share.resolve(), "-machine", "virt" if wide else "pc",
            "-cpu", "max", "-accel", "tcg", "-m", "1024", "-nodefaults", "-display", "none",
            "-serial", "stdio", "-monitor", "none", "-no-reboot", "-nic", "none",
            "-kernel", kernel, "-initrd", work / "boot.gz", "-append",
            f"console={'ttyAMA0' if wide else 'ttyS0'} rdinit=/init panic=1 loglevel=5", "-drive",
            f"if=none,id=d,file={image},format=raw,readonly={'on' if readonly else 'off'}",
            "-device", f"{'virtio-blk-device' if wide else 'virtio-blk-pci'},drive=d",
        ], stdout=out, stderr=subprocess.STDOUT, timeout=150, check=True)
    text = log.read_text(errors="replace")
    if "COMPLETE" not in text or re.search(r"^7[.]4[.]0|Linux \S+ 7[.]4[.]0", text, re.M) is None:
        raise RuntimeError(f"Unexpected result in {log}")
    return text


def generate(args):
    work = args.work.resolve()
    work.mkdir(parents=True)
    with args.base.open("rb") as base:
        block = 1 << struct.unpack("<I", base.read(2048)[1040:1044])[0]
    if args.base.stat().st_size != IMAGE_BYTES.get(block):
        raise ValueError("Expected a freshly formatted test image")
    image = work / f"sizes-{block}-7.4.img"
    shutil.copyfile(args.base, image)
    copy = f"$bb dd bs={block} conv=notrunc 2>/dev/null"
    run(args, work, block, image, f"""
$bb mount -t f2fs -o rw,background_gc=off /dev/vda /mnt/f2fs
cd /mnt/f2fs
$bb cp /small/* .
for page in {' '.join(map(str, DEEP[block]))}; do {copy} if=/pages/$page of=deep.bin seek=$page; done
$bb fallocate -l {RESERVED[block] * block} reserved.bin
for page in {' '.join(map(str, WRITTEN))}; do {copy} if=/pages/$page of=reserved.bin seek=$page; done
cd /
""", "write", False)
    checks = [f"$bb cmp /small/{name} {name}" for name in small_files(block)]
    checks += [f"$bb dd if={name} bs={block} skip={page} count=1 2>/dev/null | $bb cmp - /pages/{page}"
               for name, pages in (("deep.bin", DEEP[block]), ("reserved.bin", WRITTEN)) for page in pages]
    listing = run(args, work, block, image, "\n$bb mount -t f2fs -o ro /dev/vda /mnt/f2fs\ncd /mnt/f2fs\n" +
                  "\n".join(checks) + "\n$bb stat -c '%n size=%s blocks=%b' *\ncd /\n", "read", True)
    print("\n".join(re.findall(r"^\S+ size=\d+ blocks=\d+", listing, re.M)))
    with image.open("rb") as src, lzma.open(f"{image}.xz", "xb", preset=9) as dst:
        shutil.copyfileobj(src, dst)
    with image.open("rb") as src:
        print(hashlib.file_digest(src, "sha256").hexdigest(), "", image.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("qemu", "share", "runtime", "base", "work"):
        parser.add_argument("--" + option, type=Path, required=True)
    generate(parser.parse_args())
