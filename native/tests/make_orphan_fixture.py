# SPDX-License-Identifier: GPL-3.0-only
"""Create a Linux 7.3.8 or 7.4 crash image and compare two independent boots.

Use a fresh base image and a static Linux helper for each guest.
See tests/fixtures/{orphans,fsync,claims,dirs,fold,ea,noic}-7.3.8.txt and
tests/fixtures/linux-7.4.txt.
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
import make_lz4_fixture
import make_wide_fixture
from make_lz4_fixture import SETUP, initramfs, kernel_files
from make_recovery_fixture import digest
from make_wide_fixture import MODULES

KEEP = b"F2FS checkpoint survivor\n"
AFTER = b"Recovered after orphan checkpoint\n"
REGULAR = stat.S_IFREG | 0o644
EXEC = stat.S_IFREG | 0o755


def runtime_files(runtime, work, wide):
    if not wide:
        kernel, files = kernel_files(runtime)
        path = work / "vmlinuz"
        path.write_bytes(kernel)
        return path, files, SETUP.replace("262144", "524288")
    files = {"bin/busybox": (EXEC, (runtime / "busybox").read_bytes())}
    modules = MODULES if make_wide_fixture.linux_version(runtime) == "7.3.8" else ()
    for name in modules:
        files[f"mods/{name}.ko"] = (REGULAR, (runtime / f"{name}.ko").read_bytes())
    setup = """#!/bin/busybox sh
set -eu
bb=/bin/busybox
$bb mount -t proc proc /proc
$bb mount -t sysfs sys /sys
$bb mount -t devtmpfs devtmpfs /dev
$bb uname -r | $bb grep -E '^7[.](3[.]8|4[.]0)'
$bb grep -m 1 '^KernelPageSize: *16 kB' /proc/self/smaps
$bb mkdir -p /mnt/f2fs
""" + "".join(f"$bb insmod /mods/{name}.ko\n" for name in modules)
    return runtime / "Image", files, setup


def update(step, size=4096):
    return f"{step:08d}".encode() + b"\0" + bytes([65 + step % 26]) * (size - 9)


def claims_hashes(block, replayed):
    files = {"keep.bin": (9000, 2), "bulk.bin": (8000, 1)}
    if replayed:
        files.update({"bulk.bin": (0, 6145), "tail.bin": (7000, 2)})
    hashes = {}
    for name, (first, count) in files.items():
        sha = hashlib.sha256()
        for step in range(first, first + count):
            sha.update(update(step, block))
        hashes[name] = sha.hexdigest()
    return hashes


def fsync_files(replayed):
    if not replayed:
        return {"first.bin": update(0), "second.bin": update(0)}
    return {"first.bin": update(1049), "second.bin": update(1050), "added.bin": update(1052)}


def generate(args):
    work = args.work.resolve()
    work.mkdir(parents=True)
    with args.base.open("rb") as base:
        base.seek(1024)
        sb = base.read(3072)
    bits = struct.unpack_from("<I", sb, 16)[0]
    if bits not in (12, 14):
        raise ValueError("Unexpected F2FS block size")
    block = 1 << bits
    wide = block == 16384
    staged = args.dirs or args.fold or args.ea or args.noic
    label = ("NOIC" if args.noic else "EA" if args.ea else "FOLD" if args.fold else "DIRS" if args.dirs
             else "CLAIMS" if args.claims else "FSYNC" if args.long_fsync else "ORPHAN")
    size = (512 if (args.claims or staged) and wide else 256) << 20
    if (args.base.stat().st_size != size or
            not sb[124:188].startswith(f"{label}-{block}\0".encode("utf-16le"))):
        raise ValueError("Expected a freshly formatted test image")
    version = (make_wide_fixture if wide else make_lz4_fixture).linux_version(args.runtime)
    stem = f"{label.lower() if label != 'ORPHAN' else 'orphans'}-{block}-{version}"
    image = work / f"{stem}.img"
    shutil.copyfile(args.base, image)
    kernel, files, setup = runtime_files(args.runtime.resolve(), work, wide)
    console = "ttyAMA0 earlycon=pl011,0x09000000" if wide else "ttyS0"
    device = "virtio-blk-device" if wide else "virtio-blk-pci"

    def boot(stage, disk, script, readonly=False, extra=None):
        initramfs(work / "boot.gz", files | (extra or {}), setup + f"""
test "$($bb cat /sys/class/block/vda/size)" = {size // 512}
test "$($bb cat /sys/class/block/vda/ro)" = {int(readonly)}
test ! -e /dev/vdb
""" + script)
        log = work / f"{stage}.log"
        with log.open("xb") as out:
            subprocess.run([
                args.qemu.resolve(), "-L", args.share.resolve(), "-machine", "virt" if wide else "pc",
                "-cpu", "max", "-accel", "tcg", "-m", "1024", "-nodefaults", "-display", "none",
                "-serial", "stdio", "-monitor", "none", "-no-reboot", "-nic", "none",
                "-kernel", kernel, "-initrd", "boot.gz", "-append",
                f"console={console} rdinit=/init panic=1 loglevel=5", "-drive",
                f"if=none,id=d,file={disk.name},format=raw,readonly={'on' if readonly else 'off'}",
                "-device", f"{device},drive=d",
            ], cwd=work, stdout=out, stderr=subprocess.STDOUT, timeout=150, check=True)
        return log.read_text(errors="replace")

    after = b"""set -eu
$bb dd if=/after of=added.txt bs=4096 conv=fsync
$bb echo 'RESET NOW'
echo b >/proc/sysrq-trigger
"""
    prepare = """
$bb mount -t f2fs -o rw,mode=lfs,background_gc=off /dev/vda /mnt/f2fs
cd /mnt/f2fs
"""
    if args.long_fsync or args.claims or staged:
        log = boot("write", image, prepare + f"""
/long {"create" if staged else ""} || $bb poweroff -f
echo 'RESET NOW'
$bb usleep 100000
echo b >/proc/sysrq-trigger
""", extra={"long": (EXEC, args.helper.read_bytes())})
    else:
        log = boot("write", image, prepare + """
$bb cp /keep keep.txt
export bb
/hold "$bb" || $bb poweroff -f
""", extra={"hold": (EXEC, args.helper.read_bytes()), "after-sync": (REGULAR, after),
            "keep": (REGULAR, KEEP), "after": (REGULAR, AFTER)})
    if "RESET NOW" not in log or "sysrq: Resetting" not in log:
        raise RuntimeError(f"Missing guest reset in {work / 'write.log'}")
    original = digest(image)
    for stage, readonly in (("checkpoint", True), ("replay", False)):
        disk = image if readonly else work / "recovered.img"
        if not readonly:
            shutil.copyfile(image, disk)
        opts = "ro,norecovery" if readonly else "rw"
        checks = f"/long {stage} || $bb poweroff -f" if staged else "$bb ls -lai\n$bb sha256sum *"
        log = boot(stage, disk, f"""
$bb mount -t f2fs -o {opts} /dev/vda /mnt/f2fs
cd /mnt/f2fs
test ! -e unlinked.tmp
{checks}
cd /
$bb umount /mnt/f2fs
echo READ-COMPLETE
$bb poweroff -f
""", readonly, {"long": (EXEC, args.helper.read_bytes())} if staged else None)
        if staged:
            marker = (f"Verified {stage} noic files" if args.noic else
                      f"Verified {stage} xattrs" if args.ea else "Verified folded names"
                      if args.fold else f"Verified {10002 if readonly else 10005} files")
            if "READ-COMPLETE" not in log or digest(image) != original or marker not in log:
                raise RuntimeError(f"Unexpected {stage} result in {work}")
            print(block, stage, marker, flush=True)
            continue
        if args.claims:
            expected = claims_hashes(block, not readonly)
        else:
            files_at_boot = fsync_files(not readonly) if args.long_fsync else {"keep.txt": KEEP}
            if not readonly and not args.long_fsync:
                files_at_boot["added.txt"] = AFTER
            expected = {name: hashlib.sha256(data).hexdigest() for name, data in files_at_boot.items()}
        hashes = {name: sha for sha, name in re.findall(r"^([a-f0-9]{64})  (.+)$", log, re.M)}
        if "READ-COMPLETE" not in log or digest(image) != original or hashes != expected:
            raise RuntimeError(f"Unexpected {stage} result in {work}")
        print(block, stage, hashes, flush=True)
    with image.open("rb") as src, lzma.open(work / f"{stem}.img.xz", "xb", preset=1) as dst:
        shutil.copyfileobj(src, dst)
    print(stem, original, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--long-fsync", action="store_true", help="Use the long_fsync.c helper")
    mode.add_argument("--claims", action="store_true", help="Use the claim_data.c helper")
    mode.add_argument("--dirs", action="store_true", help="Use the dir_replay.c helper")
    mode.add_argument("--fold", action="store_true", help="Use the fold_replay.c helper")
    mode.add_argument("--ea", action="store_true", help="Use the ea_replay.c helper")
    mode.add_argument("--noic", action="store_true", help="Use the noic_replay.c helper")
    for option in ("qemu", "share", "runtime", "base", "helper", "work"):
        parser.add_argument("--" + option, type=Path, required=True)
    generate(parser.parse_args())
