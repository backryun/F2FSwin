# SPDX-License-Identifier: GPL-3.0-only
"""Create a reset volume whose log also holds what was replaced again.

Files are cut and grow again, and deleted names come back, each time with an
fsync in between. Linux 7.4 writes the files and is reset. Use a freshly
formatted base image for each block size. See tests/fixtures/reuse-7.4.txt.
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
# Pages in the inode, in both direct nodes, in two leaves below the first
# indirect node, again in the last one of them, and in both leaves after that.
PAGES = {4096: (0, 1500, 2500, 5000, 6500, 6600, 8000, 9000),
         16384: (0, 5000, 10_000, 22_000, 26_000, 26_100, 30_000, 35_000)}
CUT = {4096: 5100, 16384: 22_500}  # Between the two leaves.
WHOLE = "roots.bin", "leaf.bin", "below.bin", "again.bin", "late.bin", "tail.bin"
SHORT = "log.bin", "direct.bin", "swap.bin", "empty.bin"


def reuse_files(block, replay=True):
    """The expected files: their size, and the number in each page that is not zero."""
    inode, one, two, three, four, again, far, last = PAGES[block]
    if not replay:
        whole = {page: page for page in (inode, one, two, three, four)}
        return {name: ((four + 1) * block, whole) for name in WHOLE} | {
            name: (block, {inode: inode}) for name in SHORT} | {"old.txt": b"old\n", "twice.txt": b"1\n"}
    return {
        "roots.bin": ((three + 1) * block, {one: 1, three: 1}),
        "leaf.bin": ((again + 1) * block, {inode: inode, one: one, two: two, three: three, again: 2}),
        "below.bin": ((far + 1) * block, {inode: inode, one: one, two: two, three: three, far: 3}),
        "again.bin": ((again + 1) * block, {inode: inode, one: one, two: two, three: three, again: 2}),
        "late.bin": ((far + 1) * block, {far: 5}),
        "tail.bin": ((last + 1) * block, {inode: inode, one: one, two: two, three: three, last: 5}),
        "log.bin": (101 * block, {100: 5}),
        "direct.bin": ((one + 1) * block, {one: 5}),
        "swap.bin": ((far + 1) * block, {far: 5}),
        "empty.bin": (CUT[block] * block, {inode: inode}),
        "old.txt": b"new\n",
        "twice.txt": b"3\n",
    }


def script(block):
    inode, one, two, three, four, again, far, last = PAGES[block]

    def put(name, page, number, sync=True):
        return (f"$bb dd if=/pages/{number} of={name} seek={page} bs={block} "
                f"conv=notrunc{',fsync' if sync else ''} 2>/dev/null")

    # No checkpoint on its own and no replaced page in place, without any log.
    lines = ["echo 6000 > /sys/fs/f2fs/vda/cp_interval; echo 0 > /sys/fs/f2fs/vda/ipu_policy"]
    lines += [put(name, page, page, False) for name in WHOLE for page in (inode, one, two, three, four)]
    lines += [put(name, inode, inode, False) for name in SHORT]
    # Linux stops looking for the largest extent of a file with small pieces when
    # one is replaced. Until then, it would save the inode each time.
    lines += ["$bb sync", put("late.bin", four, four, False)]
    lines += ["echo old > old.txt", "echo 1 > twice.txt", "$bb sync"]
    # Other nodes at the top, which leave out some of the old ones.
    lines += [": > roots.bin", put("roots.bin", one, 1), put("roots.bin", three, 1)]
    # The same indirect node with another leaf in the place of an old one.
    lines += [f"$bb truncate -s {CUT[block] * block} leaf.bin", "$bb fsync leaf.bin", put("leaf.bin", again, 2)]
    # The old leaf is only gone.
    lines += [f"$bb truncate -s {CUT[block] * block} below.bin", "$bb fsync below.bin", put("below.bin", far, 3)]
    # A leaf that only the log knows, and that is gone as well.
    lines += [put("log.bin", one, 4), ": > log.bin", put("log.bin", 100, 5)]
    # As leaf.bin and roots.bin, but no fsync has seen the smaller size. The
    # second one saves an old leaf before that, but not the inode.
    lines += [f"$bb truncate -s {CUT[block] * block} again.bin", put("again.bin", again, 2)]
    lines += [put("late.bin", four, 4, False), "$bb fsync -d late.bin", ": > late.bin", put("late.bin", far, 5)]
    # Leaves that only the log knows. The first one is past a size that was
    # saved, the others are below nodes that the inode no longer names.
    lines += [put("tail.bin", far, 4), f"$bb truncate -s {CUT[block] * block} tail.bin", "$bb fsync tail.bin",
              put("tail.bin", last, 5)]
    lines += [put("direct.bin", one, 4), ": > direct.bin", put("direct.bin", one, 5)]
    lines += [put("swap.bin", three, 4), ": > swap.bin", put("swap.bin", far, 5)]
    # A new indirect node that lost its only leaf before anybody saved it.
    lines += [put("empty.bin", four, 4, False), f"$bb truncate -s {CUT[block] * block} empty.bin", "$bb fsync empty.bin"]
    save = "echo {0} > {1}; $bb fsync {1}"
    lines += [save.format("saved", "old.txt"), "$bb rm old.txt", save.format("new", "old.txt")]
    lines += ["$bb rm twice.txt", save.format(2, "twice.txt"), "$bb rm twice.txt", save.format(3, "twice.txt")]
    return "\n".join(lines)


def run(args, work, block, image, body, stage, end):
    wide = block == 16384
    kernel, files, setup = runtime_files(args.runtime.resolve(), work, wide)
    setup = setup.replace("524288", str(IMAGE_BYTES[block] // 512))
    regular = stat.S_IFREG | 0o644
    files |= {f"pages/{number}": (regular, update(number, block)[:block]) for number in (*PAGES[block], *range(6))}
    initramfs(work / "boot.gz", files, setup + body + "\ncd /\n" + end)
    log = work / f"{stage}.log"
    with log.open("xb") as out:
        subprocess.run([
            args.qemu.resolve(), "-L", args.share.resolve(), "-machine", "virt" if wide else "pc",
            "-cpu", "max", "-accel", "tcg", "-m", "1024", "-nodefaults", "-display", "none",
            "-serial", "stdio", "-monitor", "none", "-no-reboot", "-nic", "none",
            "-kernel", kernel, "-initrd", work / "boot.gz", "-append",
            f"console={'ttyAMA0' if wide else 'ttyS0'} rdinit=/init panic=1 loglevel=5", "-drive",
            f"if=none,id=d,file={image},format=raw",
            "-device", f"{'virtio-blk-device' if wide else 'virtio-blk-pci'},drive=d",
        ], stdout=out, stderr=subprocess.STDOUT, timeout=150, check=True)
    text = log.read_text(errors="replace")
    if "COMPLETE" not in text or re.search(r"^7[.]4[.]0|Linux \S+ 7[.]4[.]0", text, re.M) is None:
        raise RuntimeError(f"Unexpected result in {log}")
    return "\n".join(re.findall(r"^[0-9a-f]{64}  \S+", text, re.M))


def generate(args):
    work = args.work.resolve()
    work.mkdir(parents=True)
    with args.base.open("rb") as base:
        block = 1 << struct.unpack("<I", base.read(2048)[1040:1044])[0]
    if args.base.stat().st_size != IMAGE_BYTES.get(block):
        raise ValueError("Expected a freshly formatted test image")
    image, copy = work / f"reuse-{block}-7.4.img", work / "linux.img"
    shutil.copyfile(args.base, image)
    mount = "\n$bb mount -t f2fs -o rw,background_gc=off /dev/vda /mnt/f2fs\ncd /mnt/f2fs\n"
    names = " ".join(reuse_files(block))
    print("before the reset", run(args, work, block, image, f"{mount}{script(block)}\n$bb sha256sum {names}", "write",
                                  "echo COMPLETE\n$bb sleep 1\necho b > /proc/sysrq-trigger\n$bb sleep 9\n"), sep="\n")
    with image.open("rb") as src, lzma.open(f"{image}.xz", "xb", preset=9) as dst:
        shutil.copyfileobj(src, dst)
    with image.open("rb") as src:
        print(hashlib.file_digest(src, "sha256").hexdigest(), "", image.name)
    shutil.copyfile(image, copy)
    print("after the recovery of Linux", run(args, work, block, copy, f"{mount}$bb sha256sum {names}", "read",
                                             "$bb umount /mnt/f2fs\necho COMPLETE\n$bb poweroff -f\n"), sep="\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("qemu", "share", "runtime", "base", "work"):
        parser.add_argument("--" + option, type=Path, required=True)
    generate(parser.parse_args())
