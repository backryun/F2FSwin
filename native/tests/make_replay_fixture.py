# SPDX-License-Identifier: GPL-3.0-only
"""Generate a segment switch, sparse indirect writes and name reuse on Linux 7.3.8."""

import argparse
import gzip
import hashlib
from pathlib import Path
import re
import shutil
import stat
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_recovery_fixture import IMAGE_BYTES, SETUP, digest, initramfs, kernel_files, run_vm, tool_files

STEM = "replay-7.3.8"
OLD = b"OLD DATA\n"
NEW = b"NEW DATA\n"
INPUTS = {"block": b"E" * 4096, "cold": b"C" * 65536, "changed": b"D" * 65536,
          "marker": NEW, "original": OLD}
LARGE = {"large.bin": (4100, 2300100), "fresh.bin": (3100, 2350100)}
# Approach the end of the current segment before fsync on a compressed
# file forces a checkpoint. Subsequent fsyncs switch data and node segments.
WRITE = """
/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-REPLAY -O extra_attr,inode_checksum,sb_checksum,inode_crtime,flexible_inline_xattr,compression /dev/vda
$bb mount -t f2fs -o rw,mode=lfs,background_gc=off,compress_algorithm=zstd,compress_log_size=2,compress_extension=zst,compress_chksum /dev/vda /mnt/f2fs
cd /mnt/f2fs
$bb mkdir sub
$bb cp /original sub/replace.txt
$bb cp /original sub/old.txt
$bb cp /cold packed.zst
$bb dd if=/original of=large.bin bs=4096 seek=4100
$bb dd if=/original of=large.bin bs=4096 seek=2300100 conv=notrunc
$bb sync
i=0
while test $i -lt 492; do
 $bb dd if=/block of=loop.bin bs=4096 conv=fsync,notrunc 2>/dev/null
 i=$((i+1))
done
$bb mv sub/old.txt sub/renamed.txt
$bb dd if=/changed of=packed.zst bs=4096 conv=fsync
$bb echo 'WROTE COMPRESSED'
i=0
while test $i -lt 145; do
 $bb dd if=/block of=loop.bin bs=4096 conv=fsync,notrunc 2>/dev/null
 i=$((i+1))
done
$bb rm sub/replace.txt
$bb dd if=/marker of=sub/replace.txt bs=4096 conv=fsync
$bb dd if=/marker of=sub/extra.txt bs=4096 conv=fsync
$bb dd if=/marker of=large.bin bs=4096 seek=4100 conv=notrunc,fsync
$bb dd if=/marker of=large.bin bs=4096 seek=2300100 conv=notrunc,fsync
$bb dd if=/marker of=fresh.bin bs=4096 seek=3100 conv=fsync
$bb dd if=/marker of=fresh.bin bs=4096 seek=2350100 conv=notrunc,fsync
$bb echo 'RESET NOW'
echo b >/proc/sysrq-trigger
"""

CHECK = """
for x in sub/* packed.zst loop.bin large.bin fresh.bin; do
    if test -f "$x"; then
        $bb stat -c 'FILE %n %s' "$x"
        case "$x" in
            large.bin|fresh.bin)
                for k in 3100 4100 2300100 2350100; do
                    printf '%s@%s ' "$x" "$k"
                    $bb dd if="$x" bs=4096 skip="$k" count=1 2>/dev/null | $bb sha256sum
                done ;;
            *) $bb sha256sum "$x" ;;
        esac
    fi
done
cd /
$bb umount /mnt/f2fs
$bb echo 'READ COMPLETE'
$bb poweroff -f
"""


def expected(replay):
    small = {"sub/renamed.txt": OLD, "sub/replace.txt": NEW if replay else OLD,
             "loop.bin": INPUTS["block"], "packed.zst": INPUTS["changed"]}
    if replay:
        small["sub/extra.txt"] = NEW
    sizes = {name: len(data) for name, data in small.items()}
    samples = dict(small)
    for name, (first, last) in LARGE.items():
        if not replay and name == "fresh.bin":
            continue
        sizes[name] = last * 4096 + len(NEW)
        for index in (3100, 4100, 2300100, 2350100):
            data = (NEW if replay else OLD) if index in (first, last) else b""
            samples[f"{name}@{index}"] = data.ljust(min(4096, max(0, sizes[name] - index * 4096)), b"\0")
    return sizes, samples


def log_blocks(raw):
    cp = struct.unpack_from("<I", raw, 1024 + 76)[0]
    base = max((cp, cp + 512), key=lambda b: struct.unpack_from("<Q", raw, b * 4096)[0]) * 4096
    segment = struct.unpack_from("<I", raw, base + 40)[0]
    main = struct.unpack_from("<I", raw, 1024 + 92)[0]
    block = main + segment * 512 + struct.unpack_from("<H", raw, base + 70)[0]
    stamp = raw[base:base + 4] + raw[base + 4092:base + 4096]
    chain = []
    seen = set()
    while True:
        if block in seen or not main <= block < len(raw) // 4096:
            raise ValueError("Unexpected fsync chain")
        if raw[block * 4096 + 4084:block * 4096 + 4092] != stamp:
            break
        seen.add(block)
        chain.append(block)
        block = struct.unpack_from("<I", raw, block * 4096 + 4092)[0]
    if len(chain) <= 128 or len({(b - main) // 512 for b in chain}) < 2:
        raise ValueError("The guest did not produce a multi-segment log")
    return chain


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runtime", "tools", "workdir"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    files.update(tool_files(args.tools))
    (work / "vmlinuz-virt").write_bytes(kernel)
    image = work / f"{STEM}.img"
    with image.open("xb") as disk:
        disk.truncate(IMAGE_BYTES)
    initramfs(work / "write.gz", files | {n: (stat.S_IFREG | 0o644, p) for n, p in INPUTS.items()},
              SETUP + WRITE)
    log = run_vm(runtime, work, image.name, "write.gz", work / "write.log", "RESET NOW")
    if "sysrq: Resetting" not in log:
        raise RuntimeError("Missing guest reset")
    original = digest(image)
    blocks = log_blocks(image.read_bytes())
    print("Warm log", len(blocks), blocks[0], blocks[-1])
    for stage, readonly in (("checkpoint", True), ("replay", False)):
        disk = image if readonly else work / "linux-replayed.img"
        if not readonly:
            shutil.copyfile(image, disk)
        opts = "ro,norecovery" if readonly else "rw"
        initramfs(work / f"{stage}.gz", files, SETUP + f"""
test "$($bb cat /sys/class/block/vda/ro)" = {int(readonly)}
$bb mount -t f2fs -o {opts} /dev/vda /mnt/f2fs
cd /mnt/f2fs
""" + CHECK)
        log = run_vm(runtime, work, disk.name, f"{stage}.gz", work / f"{stage}.log",
                     "READ COMPLETE", read_only=readonly)
        sizes, samples = expected(not readonly)
        actual = {k: int(n) for k, n in re.findall(r"^FILE (\S+) (\d+)$", log, re.M)}
        hashes = {n: h for h, n in re.findall(r"^([0-9a-f]{64})  (\S+)$", log, re.M)}
        hashes.update(re.findall(r"^(\S+@\d+) ([0-9a-f]{64})  -$", log, re.M))
        if sizes != actual or hashes != {n: hashlib.sha256(d).hexdigest() for n, d in samples.items()}:
            raise ValueError(f"Linux {stage} mismatch: {actual} {hashes}")
        if digest(image) != original:
            raise ValueError("Crash image changed")
        print(stage, len(sizes), "files,", len(hashes), "hashes")
    with image.open("rb") as source, (work / f"{STEM}.img.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as packed:
            shutil.copyfileobj(source, packed)
    print(STEM, original)


if __name__ == "__main__":
    main()
