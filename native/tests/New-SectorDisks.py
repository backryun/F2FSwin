# SPDX-License-Identifier: GPL-3.0-only
"""Create six disposable, read-only GPT partitions in new dynamic VHDX files."""

import argparse
import hashlib
import importlib.util
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from uuid import UUID
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sector_fixture import SIZE, load

MIB = 1 << 20
FORMATS = (("512n", 512, 512), ("512e", 512, 4096), ("4Kn", 4096, 4096))
METADATA = UUID("8b7ca206-4790-4b9a-b8fe-575f050f886e")
LOGICAL = UUID("8141bf1d-a96f-4709-ba47-f233a8faab5f")
PHYSICAL = UUID("cda348c7-445d-4471-9cc9-e9885251c556")


def write_raw(path, number, block, logical):
    spec = importlib.util.spec_from_file_location("disk", Path(__file__).with_name("New-TestDisk.py"))
    disk = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(disk)
    disk.configure_geometry(SIZE, MIB // (disk.HEADS * logical), sector_size=logical)
    layout = disk.DiskLayout(path.stem, disk.Fixture(None, "", "F2FS Sector"),
                             UUID(f"af7ea0b2-34ec-4d99-897c-1534afa3210{number}"),
                             UUID(f"f682eea8-8115-4f39-bce4-22db174d651{number}"), None,
                             disk.GPT_READ_ONLY | disk.GPT_NO_DRIVE_LETTER)
    table = disk.partition_table(layout)
    crc = zlib.crc32(table)
    last = disk.LAST_LBA
    backup = last - disk.TABLE_SECTORS
    with path.open("x+b") as raw:
        raw.write(disk.protective_mbr())
        raw.write(disk.gpt_header(1, last, 2, crc, layout))
        raw.write(table)
        raw.seek(MIB)
        raw.write(load(block, logical))
        raw.seek(backup * logical)
        raw.write(table)
        raw.write(disk.gpt_header(last, 1, backup, crc, layout))
        if (raw.tell() != SIZE + 2 * MIB or
                disk.validate_gpt(raw, 1, last, 2, layout) != table or
                disk.validate_gpt(raw, last, 1, backup, layout) != table):
            raise ValueError("Unexpected GPT layout")


def set_sectors(path, logical, physical):
    # qemu-img writes 512-byte logical sectors. Only edit our own newly
    # converted image. At 258 MiB with 1 MiB blocks there is one BAT chunk
    # for either sector size, so payload block indices do not change.
    with path.open("r+b") as vhd:
        vhd.seek(192 * 1024)
        region = vhd.read(65536)
        if region[:4] != b"regi" or region != vhd.read(65536):
            raise ValueError("Unexpected VHDX region tables")
        count, = struct.unpack_from("<I", region, 8)
        entries = struct.iter_unpack("<16sQII", region[16:16 + count * 32])
        (base, length), = [(off, size) for guid, off, size, _ in entries if guid == METADATA.bytes_le]
        vhd.seek(base)
        meta = vhd.read(32768)
        if meta[:8] != b"metadata":
            raise ValueError("Missing VHDX metadata")
        count, = struct.unpack_from("<H", meta, 10)
        sizes = {LOGICAL.bytes_le: logical, PHYSICAL.bytes_le: physical}
        for guid, offset, size in struct.iter_unpack("<16sII8x", meta[32:32 + count * 32]):
            if guid in sizes:
                if size != 4 or not len(meta) <= offset <= length - size:
                    raise ValueError("Unexpected VHDX sector metadata")
                vhd.seek(base + offset)
                vhd.write(struct.pack("<I", sizes.pop(guid)))
        if sizes:
            raise ValueError("Missing VHDX sector sizes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True, help="Directory containing qemu-img")
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    tool = args.qemu.resolve() / "qemu-img"
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    for group, block in enumerate((4096, 16384)):
        for index, (name, logical, physical) in enumerate(FORMATS, start=1):
            number = group * len(FORMATS) + index
            target = output / f"sector-{number}-{block}-{name}.vhdx"
            with tempfile.TemporaryDirectory(dir=output) as tmp:
                raw, vhd = Path(tmp) / "disk.raw", Path(tmp) / "disk.vhdx"
                write_raw(raw, number, block, logical)
                subprocess.run([tool, "convert", "-f", "raw", "-O", "vhdx", "-o",
                                "subformat=dynamic,block_size=1048576", raw, vhd], check=True, timeout=60)
                subprocess.run([tool, "compare", "-q", "-f", "raw", "-F", "vhdx", raw, vhd],
                               check=True, timeout=60)
                set_sectors(vhd, logical, physical)
                with vhd.open("rb") as source, target.open("xb") as dest:
                    shutil.copyfileobj(source, dest)
            with target.open("rb") as f:
                print(hashlib.file_digest(f, "sha256").hexdigest(), target.name)


if __name__ == "__main__":
    main()
