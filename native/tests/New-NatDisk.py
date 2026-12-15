# SPDX-License-Identifier: GPL-3.0-only
"""Build a dynamic GPT VHDX without expanding the 320 GiB NAT fixture."""

import argparse
import hashlib
import importlib.util
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from uuid import UUID
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
from nat_fixture import BLOCK, SIZES, load_blocks

MIB = 1 << 20
SIZE = SIZES["large"] + 2 * MIB


def extents():
    spec = importlib.util.spec_from_file_location("disk", Path(__file__).with_name("New-TestDisk.py"))
    disk = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(disk)
    # One MiB on either side of the partition. VHDX has no cylinder padding.
    disk.configure_geometry(SIZES["large"], 128)
    if disk.DISK_LENGTH != SIZE:
        raise ValueError("Unexpected GPT geometry")
    layout = disk.DiskLayout("nat-large", disk.Fixture(None, "", "F2FS NAT"),
                             UUID("5e075314-abda-430e-a5e8-a83ea4939224"),
                             UUID("66d9a4ae-003d-4170-a163-3a9d4b899361"), None,
                             disk.GPT_READ_ONLY | disk.GPT_NO_DRIVE_LETTER)
    table = disk.partition_table(layout)
    crc = zlib.crc32(table)
    last = disk.LAST_LBA
    yield 0, disk.protective_mbr() + disk.gpt_header(1, last, 2, crc, layout) + table
    offset, data = 0, bytearray()
    for index, page in load_blocks("large").items():
        position = MIB + index * BLOCK
        if position != offset + len(data):
            if data:
                yield offset, data
            offset, data = position, bytearray()
        data.extend(page)
    yield offset, data
    yield SIZE - len(table) - 512, table + disk.gpt_header(last, 1, last - disk.TABLE_SECTORS, crc, layout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True, help="Directory containing qemu-img")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    target = args.output.resolve()
    if target.suffix.lower() != ".vhdx" or target.exists():
        raise ValueError("Choose a new .vhdx file")
    img = args.qemu.resolve() / "qemu-img"
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        work = Path(tmp)
        disk = work / "nat.vhdx"

        def run(tool, *options):
            subprocess.run([tool, *options], cwd=work, check=True, timeout=30)

        run(img, "create", "-q", "-f", "vhdx", "-o", "subformat=dynamic,block_size=1048576",
            disk.name, str(SIZE))
        for offset, data in extents():
            (work / "range.bin").write_bytes(data)
            run(img, "convert", "-n", "-f", "raw", "--target-image-opts", "range.bin",
                f"driver=raw,offset={offset},size={len(data)},file.driver=vhdx,"
                f"file.file.driver=file,file.file.filename={disk.name}")
            # qemu-img dd counts sectors from the start of the input, including skip.
            run(img, "dd", "-f", "vhdx", "-O", "raw", f"if={disk.name}", "of=readback.bin",
                "bs=512", f"skip={offset // 512}", f"count={(offset + len(data)) // 512}")
            if (work / "readback.bin").read_bytes() != data:
                raise ValueError(f"Readback mismatch at {offset}")
        # Publish a normal NTFS file, not a sparse host file. The VHDX itself is dynamic.
        with disk.open("rb") as source, target.open("xb") as output:
            shutil.copyfileobj(source, output)
    with target.open("rb") as source:
        print(hashlib.file_digest(source, "sha256").hexdigest(), target)


if __name__ == "__main__":
    main()
