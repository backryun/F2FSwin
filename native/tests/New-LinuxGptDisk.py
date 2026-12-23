# SPDX-License-Identifier: GPL-3.0-only
"""Wrap a GPT written by Linux sfdisk in a fixed VHD. No block devices are used."""

import argparse
import gzip
import hashlib
import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
from uuid import UUID

spec = importlib.util.spec_from_file_location("test_disk", Path(__file__).with_name("New-TestDisk.py"))
disk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(disk)
disk.configure_geometry(144 * disk.MIB, 17)
TYPE = UUID("0fc63daf-8483-4772-8e79-3d69d8477de4")
EXT_ID = UUID("3646a4a5-5267-49f0-b4ac-5a0bf3e2d119")
LAYOUT = disk.DiskLayout("linux-gpt", disk.LINUX_738,
                         UUID("cb777021-49c7-4820-96fd-240308408b3d"),
                         UUID("48864cf5-2ce5-4073-a408-e67a41fec9a7"),
                         UUID("df286b6c-9341-4cc6-9847-374bdc66b9c9"), 0)
PARTS = [(EXT_ID, 1, 16, "Control"), (LAYOUT.partition_id, 17, 128, "Data")]


def check(path, fixture):
    disk.validate(path.stat().st_size == disk.DISK_LENGTH + 512, "VHD size")
    with path.open("rb") as f:
        disk.validate(disk.read_at(f, 450, 1) == b"\xee", "protective MBR")
        table = disk.validate_gpt(f, 1, disk.LAST_LBA, 2, LAYOUT)
        backup = disk.validate_gpt(f, disk.LAST_LBA, 1, disk.LAST_LBA - disk.TABLE_SECTORS, LAYOUT)
        disk.validate(table == backup and not any(table[2 * disk.ENTRY_SIZE:]), "GPT copies")
        for i, (uid, start, size, name) in enumerate(PARTS):
            entry = disk.GPT_ENTRY.unpack_from(table, i * disk.ENTRY_SIZE)
            disk.validate(entry[:5] == (TYPE.bytes_le, uid.bytes_le, start * 2048, (start + size) * 2048 - 1, 0)
                          and entry[5].decode("utf-16le").rstrip("\0") == name, "Linux GPT entry")
        disk.validate(disk.read_at(f, disk.MIB + 1080, 2) == b"\x53\xef", "ext4 signature")
        f.seek(17 * disk.MIB)
        digest = hashlib.sha256()
        for _ in range(128):
            digest.update(f.read(disk.MIB))
        disk.validate(digest.hexdigest() == fixture.sha256, "Linux 7.3.8 partition")
        disk.validate(disk.read_at(f, disk.DISK_LENGTH, 512) == disk.vhd_footer(LAYOUT), "VHD footer")
        f.seek(0)
        return hashlib.file_digest(f, "sha256").hexdigest()


def create(path, distro, fixture):
    def linux(*args, **kwargs):
        return subprocess.run(["wsl.exe", "-d", distro, "--exec", *args], check=True, **kwargs)

    with tempfile.TemporaryDirectory(dir=path.parent) as staging:
        work = Path(staging)
        base = linux("wslpath", "-u", str(work), text=True, capture_output=True).stdout.strip()
        raw = work / "disk.raw"
        raw_linux = base + "/disk.raw"
        with raw.open("xb") as f:
            f.truncate(disk.DISK_LENGTH)
        description = f"label: gpt\nlabel-id: {LAYOUT.disk_id}\nfirst-lba: 34\n\n"
        for uid, start, size, name in PARTS:
            description += f"start={start*2048},size={size*2048},type={TYPE},uuid={uid},name={name}\n"
        linux("sfdisk", "--no-reread", "--no-tell-kernel", raw_linux, input=description.encode())
        control = work / "control.ext4"
        with control.open("xb") as f:
            f.truncate(16 * disk.MIB)
        linux("mkfs.ext4", "-q", "-E", "nodiscard", base + "/control.ext4")
        with raw.open("r+b") as f, control.open("rb") as ext, gzip.open(fixture.path, "rb") as src:
            f.seek(disk.MIB)
            shutil.copyfileobj(ext, f)
            shutil.copyfileobj(src, f)
        linux("sfdisk", "--verify", raw_linux)
        for _, start, size, _ in PARTS:
            linux("blkid", "-p", "-O", str(start * disk.MIB), "-S", str(size * disk.MIB), raw_linux)
        with raw.open("ab") as f:
            f.write(disk.vhd_footer(LAYOUT))
        digest = check(raw, fixture)
        path.hardlink_to(raw)
        return digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--distro", default="Ubuntu-26.04")
    parser.add_argument("--verify-copy", type=Path)
    parser.add_argument("--recovery", action="store_true", help="Use the crash image in the same partition layout.")
    args = parser.parse_args()
    target = args.output_dir.resolve()
    target.mkdir(parents=True, exist_ok=True)
    fixture = disk.RECOVERY.fixture if args.recovery else LAYOUT.fixture
    stem = "linux-gpt-recovery" if args.recovery else "linux-gpt"
    vhd = target / (stem + ".vhd")
    manifest = target / (stem + ".sha256")
    if args.verify_copy:
        digest = manifest.read_text(encoding="ascii").strip()
        disk.validate(not args.verify_copy.samefile(vhd) and
                      check(vhd, fixture) == digest == check(args.verify_copy, fixture),
                      "detached VHD SHA-256")
        print("PASS Linux GPT, ext4, F2FS, VHD footer and SHA-256", digest)
    else:
        if vhd.exists() or manifest.exists():
            parser.error("Output already exists")
        digest = create(vhd, args.distro, fixture)
        with manifest.open("x", encoding="ascii") as f:
            f.write(digest + "\n")
        print("Linux GPT VHD", disk.DISK_LENGTH, digest)


if __name__ == "__main__":
    main()
