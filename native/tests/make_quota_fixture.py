# SPDX-License-Identifier: GPL-3.0-only
"""Create a volume that counts blocks and inodes of many users, groups and
projects, and the same volume after a reset with changes in the log.

Linux 7.4 writes the files. Use a freshly formatted base image for each block
size. See tests/fixtures/quota-7.4.txt.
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
# One page in the inode, in each direct node and below all indirect nodes.
DEEP = {4096: (0, 1500, 2500, 5000, 1_500_000, 3_500_000), 16384: (0, 5000, 10_000, 20_000, 20_000_000, 100_000_000)}
OWNERS = 40  # Far apart, so that each needs its own way through the tree.


def owner(i):
    return i * 104_729_001 & 0x7FFFFFFF


def files_script(block):
    copy = f"$bb dd bs={block} conv=notrunc 2>/dev/null"
    lines = ["$bb mkdir alice bob project owned", "echo 'Contents inside the inode' > alice/inline.txt"]
    lines += [f"{copy} if=/pages/{i} of=alice/plain.bin seek={i}" for i in range(30)]
    lines += [f"{copy} if=/pages/{page} of=bob/deep.bin seek={page}" for page in DEEP[block]]
    lines += [f"$bb fallocate -l {60 * block} bob/reserved.bin", f"{copy} if=/pages/7 of=bob/reserved.bin seek=20"]
    lines += ["$bb chown -R 1000:100 alice", "$bb chown -R 1001:100 bob", "$bb ln alice/plain.bin bob/second.bin"]
    lines += ["$bb ln -s ../alice/inline.txt bob/link"]
    # What appears in this folder belongs to its project.
    lines += ["$bb chattr -p 7 project", "$bb chattr +P project", "$bb mkdir project/below"]
    lines += [f"{copy} if=/pages/{i} of=project/below/file.bin seek={i}" for i in range(9)]
    lines += ["echo one > project/one.txt", "$bb chown 1001:5 project/one.txt"]
    lines += [f"echo {i} > owned/{i}; $bb chown {owner(i)}:{owner(i + 1)} owned/{i}" for i in range(1, OWNERS)]
    return "\n".join(lines)


def log_script(block):
    copy = f"$bb dd bs={block} conv=notrunc,fsync 2>/dev/null"
    return "\n".join([
        "echo 6000 > /sys/fs/f2fs/vda/cp_interval",
        "$bb sync",
        # Files that grow and shrink, below the hard link limit of the log.
        *(f"{copy} if=/pages/{i} of=project/below/file.bin seek={i + 100}" for i in range(4)),
        "$bb truncate -s 5000 bob/reserved.bin", "$bb fsync bob/reserved.bin",
        # New files, one of them in the project and one instead of another.
        f"{copy} if=/pages/3 of=alice/new.bin seek=2000",
        "echo new > project/new.txt", "$bb fsync project/new.txt",
        "$bb rm owned/3", "echo again > owned/3", "$bb fsync owned/3",
        # Other owners for a new file and for two old ones.
        "echo mine > bob/given.txt", "$bb chown 1000:5 bob/given.txt", "$bb fsync bob/given.txt",
        "$bb chown 1001:100 owned/5", "$bb fsync owned/5",
        f"$bb chown {owner(2)}:100 bob/deep.bin", "$bb fsync bob/deep.bin",
    ])


LISTING = """$bb find . -type f | $bb sort | while read -r f; do
echo "FILE $($bb stat -c '%u:%g %s %b' $f) $($bb head -c 200000 $f | $bb sha256sum | $bb cut -c1-16) $f"; done"""


def run(args, work, block, image, body, stage, end):
    wide = block == 16384
    kernel, files, setup = runtime_files(args.runtime.resolve(), work, wide)
    setup = setup.replace("524288", str(IMAGE_BYTES[block] // 512))
    regular = stat.S_IFREG | 0o644
    files |= {f"pages/{page}": (regular, update(page, block)[:block]) for page in {*DEEP[block], *range(30)}}
    script = f"{setup}\n$bb mount -t f2fs -o rw,background_gc=off /dev/vda /mnt/f2fs\ncd /mnt/f2fs\n{body}\n{LISTING}\n"
    initramfs(work / "boot.gz", files, script + "$bb dmesg | $bb grep -i quota\ncd /\n" + end)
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
    if "COMPLETE" not in text or re.search(r"^7[.]4[.]0|Linux \S+ 7[.]4[.]0", text, re.M) is None or \
            "uota error" in text or "Disk quotas" not in text:
        raise RuntimeError(f"Unexpected result in {log}")
    return re.findall(r"^FILE (.*?)\r?$", text, re.M)


def pack(image):
    with image.open("rb") as src, lzma.open(f"{image}.xz", "xb", preset=9) as dst:
        shutil.copyfileobj(src, dst)
    with image.open("rb") as src:
        print(hashlib.file_digest(src, "sha256").hexdigest(), "", image.name)


def generate(args):
    work = args.work.resolve()
    work.mkdir(parents=True)
    with args.base.open("rb") as base:
        block = 1 << struct.unpack("<I", base.read(2048)[1040:1044])[0]
    if args.base.stat().st_size != IMAGE_BYTES.get(block):
        raise ValueError("Expected a freshly formatted test image")
    image, reset, copy = (work / name for name in (f"quota-{block}-7.4.img", f"quota-log-{block}-7.4.img", "linux.img"))
    unmount = "$bb umount /mnt/f2fs\necho COMPLETE\n$bb poweroff -f\n"
    shutil.copyfile(args.base, image)
    print(*run(args, work, block, image, files_script(block), "write", unmount), sep="\n")
    pack(image)
    shutil.copyfile(image, reset)
    before = run(args, work, block, reset, log_script(block), "log",
                 "echo COMPLETE\n$bb sleep 1\necho b > /proc/sysrq-trigger\n$bb sleep 9\n")
    print("before the reset", *before, sep="\n")
    pack(reset)
    shutil.copyfile(reset, copy)
    after = run(args, work, block, copy, "", "read", unmount)
    print("Linux recovers", "the same" if after == before else after)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("qemu", "share", "runtime", "base", "work"):
        parser.add_argument("--" + option, type=Path, required=True)
    generate(parser.parse_args())
