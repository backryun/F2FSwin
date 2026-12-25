# SPDX-License-Identifier: GPL-3.0-only
"""Put an F2FS image on a GPT disk that the test VM may write to, or take it
back out for fsck.f2fs, Linux and test_write.py. No block devices are used."""

import argparse
import gzip
import importlib.util
import lzma
from pathlib import Path
import struct
from uuid import UUID
import zlib

spec = importlib.util.spec_from_file_location("test_disk", Path(__file__).with_name("New-TestDisk.py"))
disk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(disk)


def read_image(source):
    path = Path(source)
    if not path.exists():
        path = next(disk.FIXTURES / f"{source}.img{end}" for end in (".gz", ".xz")
                    if (disk.FIXTURES / f"{source}.img{end}").exists())
    openers = {".gz": gzip.open, ".xz": lzma.open}
    with openers.get(path.suffix, open)(path, "rb") as image:
        return image.read()


def create(source, target, number):
    data = read_image(source)
    disk.validate(struct.unpack_from("<I", data, 1024)[0] == 0xF2F52010 and len(data) % disk.MIB == 0, "F2FS image")
    disk.configure_geometry(len(data), 63)
    ids = [UUID(f"6f1d2c30-5b4e-4f7a-8a11-{number:010x}{kind:02x}") for kind in range(3)]
    fixture = disk.Fixture(Path(source), "", f"F2FS write {number}")
    layout = disk.DiskLayout("write", fixture, *ids, 0)  # No read-only attribute.
    table = disk.partition_table(layout)
    crc = zlib.crc32(table)
    with Path(target).open("xb") as out:
        out.write(disk.protective_mbr())
        out.write(disk.gpt_header(1, disk.LAST_LBA, 2, crc, layout))
        out.write(table)
        out.seek(disk.PARTITION_OFFSET)
        out.write(data)
        out.seek((disk.LAST_USABLE + 1) * disk.SECTOR)
        out.write(table)
        out.write(disk.gpt_header(disk.LAST_LBA, 1, disk.LAST_USABLE + 1, crc, layout))
        out.write(disk.vhd_footer(layout))
    disk.validate(Path(target).stat().st_size == disk.DISK_LENGTH + 512, "VHD size")
    print(Path(target).name, "volume", UUID(bytes=data[1024 + 108:1024 + 124]))


def extract(source, target):
    with Path(source).open("rb") as raw:
        raw.seek(disk.PARTITION_OFFSET + 1024)
        head = raw.read(64)
        disk.validate(struct.unpack_from("<I", head)[0] == 0xF2F52010, "F2FS volume")
        size = struct.unpack_from("<Q", head, 36)[0] << struct.unpack_from("<I", head, 16)[0]
        raw.seek(disk.PARTITION_OFFSET)
        with Path(target).open("xb") as out:
            while size:
                block = raw.read(min(size, disk.MIB))
                disk.validate(block, "volume length")
                out.write(block)
                size -= len(block)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    make = commands.add_parser("create")
    make.add_argument("image", help="an F2FS image or the name of a fixture")
    make.add_argument("vhd")
    make.add_argument("number", type=int, help="a different one for each disk of a VM")
    take = commands.add_parser("extract")
    take.add_argument("vhd")
    take.add_argument("image")
    args = parser.parse_args()
    if args.command == "create":
        create(args.image, args.vhd, args.number)
    else:
        extract(args.vhd, args.image)
