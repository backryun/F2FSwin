"""Wrap a verified F2FS fixture in a fixed GPT VHD for Hyper-V."""

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import struct
import tempfile
from typing import NamedTuple
from uuid import UUID
import zlib


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "tests" / "fixtures"
SECTOR = 512
MIB = 1024**2
PARTITION_OFFSET = MIB
PARTITION_LENGTH = 128 * MIB
COUNT = 128
ENTRY_SIZE = 128
TABLE_SECTORS = COUNT * ENTRY_SIZE // SECTOR
PARTITION_TYPE = UUID("ebd0a0a2-b9e5-4433-87c0-68b6b72699c7")
# MS-FSCC basic data attributes. Bits 60 and 63 are read-only and no drive letter.
GPT_READ_ONLY = 1 << 60
GPT_NO_DRIVE_LETTER = 1 << 63
GPT_HEADER = struct.Struct("<8sIIIIQQQQ16sQIII")
GPT_ENTRY = struct.Struct("<16s16sQQQ72s")
VHD_FOOTER = struct.Struct(">8sIIQI4sI4sQQHBBII16sB")
FIRST_PARTITION = PARTITION_OFFSET // SECTOR
LAST_PARTITION = (PARTITION_OFFSET + PARTITION_LENGTH) // SECTOR - 1
# The VHD geometry algorithm gives 16 heads and 17 sectors per track at this size.
# Round up to a whole cylinder so geometry-based readers see the backup GPT too.
HEADS, SECTORS_PER_TRACK = 16, 17
CYLINDER_SECTORS = HEADS * SECTORS_PER_TRACK
MIN_SECTORS = (PARTITION_OFFSET + PARTITION_LENGTH + MIB) // SECTOR
CYLINDERS = (MIN_SECTORS + CYLINDER_SECTORS - 1) // CYLINDER_SECTORS
TOTAL_SECTORS = CYLINDERS * CYLINDER_SECTORS
DISK_LENGTH = TOTAL_SECTORS * SECTOR
LAST_LBA = TOTAL_SECTORS - 1
FIRST_USABLE = 2 + TABLE_SECTORS
LAST_USABLE = LAST_LBA - TABLE_SECTORS - 1


class Fixture(NamedTuple):
    path: Path
    sha256: str
    partition_name: str


class DiskLayout(NamedTuple):
    stem: str
    fixture: Fixture
    disk_id: UUID
    partition_id: UUID
    vhd_id: UUID
    attributes: int


LINUX_738 = Fixture(
    FIXTURES / "linux-7.3.8.img.gz",
    "362d3e621a077bacd2bd73de367ed1c71f90a508afa3fb304bc43cb544c98fb4",
    "F2FS Linux 7.3.8",
)
SAMPLE = Fixture(
    FIXTURES / "sample.img.gz",
    "4e30f9a73c0719be93c35721d5fc0f739b24451b67742dda4e1b19f56aa7b6da",
    "F2FS Sample",
)

READ_ONLY = DiskLayout(
    "linux-7.3.8",
    LINUX_738,
    UUID("28b3f4d5-fc78-4d7a-8a5f-7c4283f90de5"),
    UUID("cb075c11-9f57-44bb-8f53-c0aa7f6c204c"),
    UUID("f488fa0a-a479-44a0-a154-c2a2812a559a"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
WRITABLE_BACKING = DiskLayout(
    "linux-7.3.8-writable-backing",
    LINUX_738,
    UUID("09f9339e-0e98-49c0-af3d-ff80e7fce1bb"),
    UUID("96c310cc-2cfb-401c-85b4-e953d30ffe08"),
    UUID("beb966ce-f805-4634-b1b6-c7827913a072"),
    GPT_NO_DRIVE_LETTER,
)
LZ4_READ_ONLY = DiskLayout(
    "lz4-7.3.8",
    Fixture(FIXTURES / "lz4-7.3.8.img.gz",
            "09621cbc5bd375a237e033d4cde850f52fa6bca1eb8f67561eb01cb0125072d2",
            "F2FS LZ4"),
    UUID("f44a63bd-26ab-4918-be54-0d84fe36d7dc"),
    UUID("4d00cbf4-529f-4a8c-a3ca-63190b48d317"),
    UUID("0d6dd4fc-4caa-4ff5-ae3e-a380c5dc190d"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
LZ4_BAD_HEADERS = DiskLayout(
    "lz4-bad-headers",
    Fixture(LZ4_READ_ONLY.fixture.path,
            "b69f5b9619391f88d64769b11b98eefe7b3f937a74ee3dab5b32dbe0433db260",
            "F2FS LZ4 Bad Headers"),
    UUID("7922b212-8a72-4fba-8562-025d9a705997"),
    UUID("3ef882da-55da-4dc5-9ccc-c05565ea30f5"),
    UUID("c5024176-928f-4f57-aba3-675f5f707166"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
SAMPLE_READ_ONLY = DiskLayout(
    "sample",
    SAMPLE,
    UUID("3efb2aea-86ba-4dfa-8d96-79820e817e64"),
    UUID("f71410c5-68c4-4ef2-b301-d3334604176c"),
    UUID("97be445b-25db-487b-87ca-9ef0ff71b25c"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)


def validate(condition, description):
    if not condition:
        raise ValueError(f"Invalid {description}")


def protective_mbr():
    mbr = bytearray(SECTOR)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\x00\x02\x00", 0xEE,
                     b"\xff\xff\xff", 1, LAST_LBA)
    mbr[510:] = b"\x55\xaa"
    return mbr


def partition_table(layout):
    entry = GPT_ENTRY.pack(PARTITION_TYPE.bytes_le, layout.partition_id.bytes_le,
                           FIRST_PARTITION, LAST_PARTITION, layout.attributes,
                           layout.fixture.partition_name.encode("utf-16-le"))
    return entry.ljust(COUNT * ENTRY_SIZE, b"\0")


def gpt_header(lba, other_lba, table_lba, table_crc, layout):
    header = bytearray(SECTOR)
    GPT_HEADER.pack_into(header, 0, b"EFI PART", 0x00010000, GPT_HEADER.size, 0, 0,
                         lba, other_lba, FIRST_USABLE, LAST_USABLE, layout.disk_id.bytes_le,
                         table_lba, COUNT, ENTRY_SIZE, table_crc)
    struct.pack_into("<I", header, 16, zlib.crc32(header[:GPT_HEADER.size]))
    return header


def vhd_footer(layout):
    footer = bytearray(SECTOR)
    VHD_FOOTER.pack_into(footer, 0, b"conectix", 2, 0x00010000, 0xffffffffffffffff,
                         0, b"f2ro", 0x00010000, b"Wi2k", DISK_LENGTH, DISK_LENGTH,
                         CYLINDERS, HEADS, SECTORS_PER_TRACK, 2, 0, layout.vhd_id.bytes, 0)
    struct.pack_into(">I", footer, 64, ~sum(footer) & 0xffffffff)
    return footer


def write_disk(path, layout=READ_ONLY):
    table = partition_table(layout)
    crc = zlib.crc32(table)
    with path.open("xb") as disk:
        disk.write(protective_mbr())
        disk.write(gpt_header(1, LAST_LBA, 2, crc, layout))
        disk.write(table)
        disk.seek(PARTITION_OFFSET)
        with gzip.open(layout.fixture.path, "rb") as source:
            remaining = PARTITION_LENGTH
            original = hashlib.sha256()
            while remaining:
                block = source.read(min(remaining, MIB))
                validate(block, "fixture length")
                original.update(block)
                disk.write(block)
                remaining -= len(block)
            validate(not source.read(1), "fixture length")
        if layout == LZ4_BAD_HEADERS:
            # Only the new, unpublished disk receives these changes. The
            # physical offsets are specific to the exact pinned fixture.
            validate(original.hexdigest() == LZ4_READ_ONLY.fixture.sha256, "LZ4 source SHA-256")
            disk.seek(PARTITION_OFFSET + 10752 * 4096 + 4)
            disk.write(struct.pack("<I", 0xfaf8d9cc ^ 1))  # mixed.lz4 cluster 0 CRC
            disk.seek(PARTITION_OFFSET + 10757 * 4096)
            disk.write(struct.pack("<I", 8192))  # cluster 2 has only 8192 - 24 payload bytes
        disk.seek((LAST_LBA - TABLE_SECTORS) * SECTOR)
        disk.write(table)
        disk.write(gpt_header(LAST_LBA, 1, LAST_LBA - TABLE_SECTORS, crc, layout))
        disk.write(vhd_footer(layout))


def read_at(disk, offset, length):
    disk.seek(offset)
    data = disk.read(length)
    validate(len(data) == length, "disk length")
    return data


def validate_gpt(disk, lba, other_lba, table_lba, layout):
    header = bytearray(read_at(disk, lba * SECTOR, SECTOR))
    (signature, revision, header_size, header_crc, reserved, current, alternate,
     first, last, disk_id, entries_lba, entries, entry_size, table_crc) = GPT_HEADER.unpack_from(header)
    validate((signature, revision, header_size, reserved) == (b"EFI PART", 0x10000, 92, 0),
             f"GPT header at LBA {lba}")
    struct.pack_into("<I", header, 16, 0)
    validate(zlib.crc32(header[:header_size]) == header_crc, f"GPT header CRC at LBA {lba}")
    validate((current, alternate, first, last, entries_lba, entries, entry_size)
             == (lba, other_lba, FIRST_USABLE, LAST_USABLE, table_lba, COUNT, ENTRY_SIZE),
             f"GPT layout at LBA {lba}")
    validate(disk_id == layout.disk_id.bytes_le, f"GPT disk GUID at LBA {lba}")
    table = read_at(disk, entries_lba * SECTOR, entries * entry_size)
    validate(zlib.crc32(table) == table_crc, f"GPT table CRC at LBA {entries_lba}")
    return table


def validate_disk(path, layout=READ_ONLY):
    validate(path.stat().st_size == DISK_LENGTH + SECTOR, "fixed VHD file size")
    with path.open("rb") as disk:
        mbr = read_at(disk, 0, SECTOR)
        validate(mbr[510:] == b"\x55\xaa" and mbr[450] == 0xee
                 and struct.unpack_from("<II", mbr, 454) == (1, LAST_LBA)
                 and not any(mbr[462:510]), "protective MBR")
        primary = validate_gpt(disk, 1, LAST_LBA, 2, layout)
        backup = validate_gpt(disk, LAST_LBA, 1, LAST_LBA - TABLE_SECTORS, layout)
        validate(primary == backup and not any(primary[ENTRY_SIZE:]), "partition table copies")
        p_type, p_id, first, last, attrs, name = GPT_ENTRY.unpack_from(primary)
        validate((p_type, p_id, attrs) == (PARTITION_TYPE.bytes_le, layout.partition_id.bytes_le, layout.attributes)
                 and name.decode("utf-16-le").rstrip("\0") == layout.fixture.partition_name,
                 "partition identity")
        validate((first, last) == (FIRST_PARTITION, LAST_PARTITION) and FIRST_USABLE <= first <= last <= LAST_USABLE,
                 "partition range")
        disk.seek(first * SECTOR)
        digest = hashlib.sha256()
        for _ in range(PARTITION_LENGTH // MIB):
            data = disk.read(MIB)
            validate(len(data) == MIB, "partition length")
            digest.update(data)
        validate(digest.hexdigest() == layout.fixture.sha256, "F2FS partition SHA-256")
        footer = bytearray(read_at(disk, DISK_LENGTH, SECTOR))
        (cookie, features, version, offset, _, _, _, _, original, current, cylinders,
         heads, track, disk_type, checksum, unique_id, saved) = VHD_FOOTER.unpack_from(footer)
        struct.pack_into(">I", footer, 64, 0)
        validate(checksum == (~sum(footer) & 0xffffffff), "VHD footer checksum")
        validate((cookie, features, version, offset, disk_type, unique_id, saved)
                 == (b"conectix", 2, 0x00010000, 0xffffffffffffffff, 2, layout.vhd_id.bytes, 0)
                 and not any(footer[VHD_FOOTER.size:]), "fixed VHD footer")
        validate(original == current == DISK_LENGTH == cylinders * heads * track * SECTOR,
                 "VHD geometry and capacities")
        disk.seek(0)
        return hashlib.file_digest(disk, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, default=ROOT / ".lab" / "hyperv" / "disks")
    options = parser.add_mutually_exclusive_group()
    options.add_argument("--writable-backing", dest="layout", action="store_const", const=WRITABLE_BACKING,
                         help="Create a separate Linux 7.3.8 test image without the GPT read-only attribute.")
    options.add_argument("--sample", dest="layout", action="store_const", const=SAMPLE_READ_ONLY,
                         help="Create a read-only VHD with the 247-file F2FS sample.")
    options.add_argument("--lz4", dest="layout", action="store_const", const=LZ4_READ_ONLY,
                         help="Create a read-only Linux 7.3.8 LZ4 test disk.")
    options.add_argument("--lz4-bad-headers", dest="layout", action="store_const", const=LZ4_BAD_HEADERS,
                         help="Dedicated negative test with bad cluster CRC and length on a new disk.")
    parser.set_defaults(layout=READ_ONLY)
    args = parser.parse_args()
    layout = args.layout
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    vhd_path = output / f"{layout.stem}.vhd"
    manifest_path = output / f"{layout.stem}.json"
    if any(os.path.lexists(path) for path in (vhd_path, manifest_path)):
        parser.error("the VHD or manifest already exists")
    # Publish only complete files. Hard links hold the no-overwrite guarantee if
    # two invocations race after the existence check.
    with tempfile.TemporaryDirectory(dir=output) as staging:
        staged_vhd = Path(staging) / vhd_path.name
        staged_manifest = Path(staging) / manifest_path.name
        write_disk(staged_vhd, layout)
        vhd_sha256 = validate_disk(staged_vhd, layout)
        manifest = {
            "vhd": vhd_path.name,
            "vhd_sha256": vhd_sha256,
            "virtual_disk_bytes": DISK_LENGTH,
            "sector_bytes": SECTOR,
            "disk_guid": str(layout.disk_id),
            "partition_guid": str(layout.partition_id),
            "partition_type_guid": str(PARTITION_TYPE),
            "partition_name": layout.fixture.partition_name,
            "partition_attributes": f"0x{layout.attributes:016x}",
            "partition_offset": PARTITION_OFFSET,
            "partition_length": PARTITION_LENGTH,
            "partition_sha256": layout.fixture.sha256,
        }
        metadata = json.dumps(manifest, indent=2) + "\n"
        staged_manifest.write_text(metadata, encoding="utf-8")
        os.link(staged_vhd, vhd_path)
        try:
            os.link(staged_manifest, manifest_path)
        except OSError:
            if vhd_path.exists() and os.path.samefile(staged_vhd, vhd_path):
                vhd_path.unlink()
            raise
    print(metadata, end="")


if __name__ == "__main__":
    main()
