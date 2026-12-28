# SPDX-License-Identifier: GPL-3.0-only
"""Create folders with default access control lists and files in them.

Linux 7.4 runs default_acls.c on a freshly formatted image. See
tests/fixtures/acls-7.4.txt.
"""

import argparse
import hashlib
import lzma
from pathlib import Path
import shutil
import stat
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_lz4_fixture import initramfs
from make_orphan_fixture import runtime_files

IMAGE_BYTES = 128 << 20


def generate(args):
    work = args.work.resolve()
    work.mkdir(parents=True)
    if args.base.stat().st_size != IMAGE_BYTES:
        raise ValueError("Expected a freshly formatted test image")
    image = work / "acls-4096-7.4.img"
    shutil.copyfile(args.base, image)
    kernel, files, setup = runtime_files(args.runtime.resolve(), work, False)
    files["acls"] = stat.S_IFREG | 0o755, args.helper.read_bytes()
    initramfs(work / "boot.gz", files, setup.replace("524288", str(IMAGE_BYTES // 512)) + """
$bb mount -t f2fs -o rw,background_gc=off /dev/vda /mnt/f2fs
cd /mnt/f2fs
/acls && $bb ls -lnR --color=never
cd /
$bb umount /mnt/f2fs && echo COMPLETE
$bb poweroff -f
""")
    log = work / "write.log"
    with log.open("xb") as out:
        subprocess.run([
            args.qemu.resolve(), "-L", args.share.resolve(), "-machine", "pc", "-cpu", "max", "-accel", "tcg",
            "-m", "1024", "-nodefaults", "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
            "-nic", "none", "-kernel", kernel, "-initrd", work / "boot.gz",
            "-append", "console=ttyS0 rdinit=/init panic=1 loglevel=5",
            "-drive", f"if=none,id=d,file={image},format=raw", "-device", "virtio-blk-pci,drive=d",
        ], stdout=out, stderr=subprocess.STDOUT, timeout=150, check=True)
    text = log.read_text(errors="replace")
    if "COMPLETE" not in text or " 7.4.0 " not in text or text.count("644 to 620") != 5:
        raise RuntimeError(f"Unexpected result in {log}")
    with image.open("rb") as src, lzma.open(f"{image}.xz", "xb", preset=9) as dst:
        shutil.copyfileobj(src, dst)
    with image.open("rb") as src:
        print(hashlib.file_digest(src, "sha256").hexdigest(), "", image.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("qemu", "share", "runtime", "helper", "base", "work"):
        parser.add_argument("--" + option, type=Path, required=True)
    generate(parser.parse_args())
