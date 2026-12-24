# SPDX-License-Identifier: GPL-3.0-only
"""Populate a freshly formatted 16 KiB F2FS image in two isolated arm64 boots.

The runtime directory contains Debian 7.3.8+deb14-arm64-16k Image and the
uncompressed modules listed below, a static aarch64 BusyBox and the static
enable_verity.c helper named verity. Without the modules, it expects the
Linux 7.4 Image described in tests/fixtures/linux-7.4.txt. With --combined, start from the
published wide fixture and enable fs-verity on its compressed files.
See tests/fixtures/wide-7.3.8.txt and tests/fixtures/combined-7.3.8.txt.
"""

import argparse
import gzip
import hashlib
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_lz4_fixture import initramfs


STEM = "wide-7.3.8"
COMBINED_STEM = "combined-7.3.8"
BLOCK = 16384
MODULES = ("virtio_mmio", "virtio_blk", "lz4hc_compress", "f2fs")
FORMATS = {
    "lz4.cmp": ("lz4", 2),
    "lz4hc.cmp": ("lz4:9", 8),
    "lzo.cmp": ("lzo", 4),
    "lzorle.cmp": ("lzo-rle", 6),
    "zstd.cmp": ("zstd:3", 8),
}
VERITY = {f"v{size}.bin": (2 if size == BLOCK else 1, size)
          for size in (1024, 2048, 4096, 8192, BLOCK)}
COMBINED = {
    "lz4.cmp": (1, 1024),
    "lz4hc.cmp": (1, 8192),
    "lzo.cmp": (1, 2048),
    "lzorle.cmp": (2, 4096),
    "zstd.cmp": (2, 16384),
}


def linux_version(runtime):
    return "7.3.8" if (runtime / "f2fs.ko").is_file() else "7.4"


def contents():
    files = {"plain.txt": b"F2FS 16 KiB control\n"}
    for name, (_, log) in FORMATS.items():
        size = BLOCK << log
        entropy = 35 * 1024 if name in ("lz4.cmp", "zstd.cmp") else 4 * 1024
        prefix = hashlib.shake_256(name.encode("ascii")).digest(entropy)
        body = b"".join(bytes([65 + i % 26]) * BLOCK for i in range(1 << log))
        if name == "lzorle.cmp":
            body = bytes(size)
        files[name] = prefix + body[entropy:] + b"T" * 137
    for name, (_, size) in VERITY.items():
        count = 258 if size == BLOCK else 5
        files[name] = b"".join(bytes([97 + i % 26]) * BLOCK for i in range(count)) + b"Z" * 117
    return files


def commands(readonly, combined=False, modules=MODULES):
    script = [
        "#!/bin/busybox sh",
        "set -eu",
        "bb=/bin/busybox",
        "trap '$bb echo FAILED; $bb poweroff -f' EXIT",
        "$bb mount -t proc proc /proc",
        "$bb mount -t sysfs sys /sys",
        "$bb mount -t devtmpfs devtmpfs /dev",
        "$bb uname -r | $bb grep -E '^7[.](3[.]8|4[.]0)'",
        "$bb grep -m 1 '^KernelPageSize: *16 kB' /proc/self/smaps",
        "$bb mkdir /mnt",
        *(f"$bb insmod /mods/{name}.ko" for name in modules),
        f'test "$($bb cat /sys/class/block/vda/ro)" = {int(readonly)}',
    ]
    if combined and not readonly:
        script.extend(("$bb mount -t f2fs -o rw /dev/vda /mnt", "cd /mnt"))
        for name, (algorithm, size) in COMBINED.items():
            script.append(f"/verity enable {name} {algorithm} {size}")
        script.extend(("cd /", "$bb sync", "$bb umount /mnt"))
    elif not readonly:
        for name, (algorithm, log) in FORMATS.items():
            options = (f"rw,compress_algorithm={algorithm},compress_log_size={log},"
                       "compress_extension=cmp,compress_chksum")
            script.extend((
                f"$bb echo 'Compressing {name}'",
                f"$bb mount -t f2fs -o {options} /dev/vda /mnt",
                f"$bb cp /payload/{name} /mnt/",
                "$bb sync",
                "$bb umount /mnt",
            ))
        script.extend(("$bb mount -t f2fs -o rw /dev/vda /mnt", "cd /mnt", "$bb cp /payload/plain.txt ."))
        for name, (algorithm, size) in VERITY.items():
            script.extend((f"$bb cp /payload/{name} .", f"/verity enable {name} {algorithm} {size}"))
        script.extend(("cd /", "$bb sync", "$bb umount /mnt"))
    else:
        script.extend((
            "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt",
            "$bb grep '^/dev/vda /mnt f2fs ro,' /proc/mounts",
            "$bb grep supported /sys/fs/f2fs/vda/feature_list/packed_ssa",
            "cd /mnt",
            "$bb sha256sum -c /manifest",
        ))
        codecs = {"lzo": 0, "lz4": 1, "zstd": 2, "lzo-rle": 3}
        for name, (algorithm, log) in FORMATS.items():
            codec = codecs[algorithm.split(":")[0]]
            script.append(f"/verity compressed {name} {codec} {log}")
        protected = COMBINED if combined else VERITY
        for name, (algorithm, size) in protected.items():
            script.append(f"/verity measure {name} {algorithm} {size}")
        script.extend(("cd /", "$bb umount /mnt"))
    return "\n".join(script + ["$bb echo 'WIDE F2FS PASS'", "trap - EXIT", "$bb poweroff -f", ""])


def boot(qemu, runtime, work, image, files, readonly, combined=False):
    mode = "verify" if readonly else "write"
    initrd = work / f"{mode}.gz"
    modules = MODULES if linux_version(runtime) == "7.3.8" else ()
    initramfs(initrd, files, commands(readonly, combined, modules))
    disk = f"if=none,id=d,file={image.name},format=raw" + (",readonly=on" if readonly else "")
    options = [
        str(qemu), "-machine", "virt", "-accel", "tcg", "-cpu", "max", "-smp", "1", "-m", "1024",
        "-nodefaults", "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
        "-nic", "none", "-kernel", str(runtime / "Image"), "-initrd", initrd.name,
        "-append", "console=ttyAMA0 earlycon=pl011,0x09000000 rdinit=/init panic=1 loglevel=5",
        "-drive", disk, "-device", "virtio-blk-device,drive=d",
    ]
    log_path = work / f"{mode}.log"
    with log_path.open("xb") as output:
        subprocess.run(options, cwd=work, stdout=output, stderr=subprocess.STDOUT, check=True, timeout=180)
    log = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
    if "WIDE F2FS PASS" not in log:
        raise RuntimeError(f"Failed {mode} boot. See {log_path}.")
    measurements = {line.split()[1]: line.split()[2] for line in log if line.startswith("MEASURE ")}
    if measurements.keys() != (COMBINED if combined else VERITY).keys():
        raise ValueError("Missing fs-verity measurements")
    return measurements


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--base", type=Path, help="Freshly formatted regular file for the wide fixture")
    source.add_argument("--combined", action="store_true", help="Enable fs-verity on the wide fixture's compressed files")
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--qemu", type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve()
    work = args.work.resolve()
    work.mkdir(parents=True)
    version = linux_version(runtime)
    image = work / f"{'combined' if args.combined else 'wide'}-{version}.img"
    if args.combined:
        archive = Path(__file__).resolve().parents[2] / "tests" / "fixtures" / f"{STEM}.img.gz"
        with gzip.open(archive, "rb") as packed, image.open("xb") as output:
            shutil.copyfileobj(packed, output)
        if digest(image) != "dcdbee3f80e87dbe08f0d541ecb2644fb13072452c118f06230c99cfafad7d33":
            raise ValueError("Unexpected source image. Check the published wide fixture.")
    else:
        if not args.base.is_file() or args.base.stat().st_size != 256 * 1024**2:
            raise ValueError("Expected a 256 MiB formatted regular file")
        shutil.copyfile(args.base, image)
    with image.open("rb") as source:
        source.seek(1024)
        sb = source.read(3072)
    if (struct.unpack_from("<I", sb, 0)[0] != 0xf2f52010 or
            struct.unpack_from("<II", sb, 16) != (14, 9) or
            struct.unpack_from("<I", sb, 2180)[0] != 0x12d68 or
            sb[124:144] != "F2FS-WIDE\0".encode("utf-16le")):
        raise ValueError("Unexpected format, features or label on the source image")
    payloads = contents()
    manifest = "".join(f"{hashlib.sha256(blob).hexdigest()}  {name}\n" for name, blob in payloads.items())
    (work / "manifest").write_text(manifest, encoding="ascii", newline="\n")
    files = {
        "bin/busybox": (stat.S_IFREG | 0o755, (runtime / "busybox").read_bytes()),
        "verity": (stat.S_IFREG | 0o755, (runtime / "verity").read_bytes()),
        "manifest": (stat.S_IFREG | 0o644, manifest.encode("ascii")),
    }
    for name in MODULES if version == "7.3.8" else ():
        files[f"mods/{name}.ko"] = (stat.S_IFREG | 0o644, (runtime / f"{name}.ko").read_bytes())
    write_files = files.copy()
    if not args.combined:
        write_files.update({f"payload/{name}": (stat.S_IFREG | 0o644, data) for name, data in payloads.items()})
    measurements = boot(args.qemu.resolve(), runtime, work, image, write_files, False, args.combined)
    before = digest(image)
    print(f"Linux write complete {before}", flush=True)
    verified = boot(args.qemu.resolve(), runtime, work, image, files, True, args.combined)
    if verified != measurements or digest(image) != before:
        raise ValueError("Read-only verification changed measurements or raw image")
    archive = work / f"{image.name}.gz"
    with image.open("rb") as source, archive.open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as packed:
            shutil.copyfileobj(source, packed)
    print(f"Verified {len(payloads)} Linux payloads and {len(verified)} measurements. Gzip {digest(archive)}")


if __name__ == "__main__":
    main()
