# SPDX-License-Identifier: GPL-3.0-only
"""Create and verify a fixed VHD for dense F2FS reads beyond 4 GiB."""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import re
import struct
import subprocess
import tempfile
from uuid import UUID
import zlib


MIB = 1 << 20
GIB = 1 << 30
PARTITION_LENGTH = 5 * GIB
VOLUME_LABEL = "F2FS-BULK"
FILE_SIZES = {"bulk.bin": 4 * GIB + 12345, "sidecar.bin": 16 * MIB}
DISK_ID = UUID("2473b92b-c350-4f76-a370-5c505382fecb")
PARTITION_ID = UUID("79747e59-ef95-4a63-9329-39e0aff0135b")
VHD_ID = UUID("d24a11c0-6cfd-4b16-9b32-39df23fb0f91")
FS_ID = UUID("73006087-3dc5-4a02-b1e9-f1f8c6b3aba7")


def disk_helpers():
    spec = importlib.util.spec_from_file_location("test_disk", Path(__file__).with_name("New-TestDisk.py"))
    disk = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(disk)
    # The shared GPT and fixed VHD routines use module-level geometry. Set it
    # on this private module instance to leave the small fixtures unchanged.
    disk.PARTITION_LENGTH = PARTITION_LENGTH
    disk.LAST_PARTITION = (disk.PARTITION_OFFSET + PARTITION_LENGTH) // disk.SECTOR - 1
    disk.HEADS, disk.SECTORS_PER_TRACK = 16, 63
    sectors_per_cylinder = disk.HEADS * disk.SECTORS_PER_TRACK
    min_sectors = (disk.PARTITION_OFFSET + PARTITION_LENGTH + MIB) // disk.SECTOR
    disk.CYLINDERS = (min_sectors + sectors_per_cylinder - 1) // sectors_per_cylinder
    disk.TOTAL_SECTORS = disk.CYLINDERS * sectors_per_cylinder
    disk.DISK_LENGTH = disk.TOTAL_SECTORS * disk.SECTOR
    disk.LAST_LBA = disk.TOTAL_SECTORS - 1
    disk.LAST_USABLE = disk.LAST_LBA - disk.TABLE_SECTORS - 1
    return disk


def layout_for(disk, partition_hash):
    fixture = disk.Fixture(None, partition_hash, VOLUME_LABEL)
    return disk.DiskLayout("bulk", fixture, DISK_ID, PARTITION_ID, VHD_ID,
                           disk.GPT_READ_ONLY | disk.GPT_NO_DRIVE_LETTER)


def write_inputs(source):
    files = {}
    for name, size in FILE_SIZES.items():
        chunks = []
        digest = hashlib.sha256()
        with (source / name).open("xb") as out:
            for offset in range(0, size, MIB):
                seed = f"F2FSwin dense fixture v1/{name}/{offset // MIB}".encode("ascii")
                data = hashlib.shake_256(seed).digest(min(MIB, size - offset))
                out.write(data)
                digest.update(data)
                chunks.append(hashlib.sha256(data).hexdigest())
        files[name] = {"size": size, "sha256": digest.hexdigest(), "chunks": chunks}
        print(f"{name}: {size} bytes, SHA-256 {files[name]['sha256']}", flush=True)
    return files


def interleave_tail(path, scattered):
    """Interleave four closed segments at a time in the 128 MiB below 4 GiB."""
    block = 4096
    # This transformation uses the exact NAT and SSA layout of the pinned
    # f2fs-tools 1.17.0 image. Never apply it to a different allocation.
    with path.open("r+b") as image:
        if hashlib.file_digest(image, "sha256").hexdigest() != (
                "1ce80724050b3c717b9bd99496c250530da20dbcaf6b56b252a0a7cdf0d6ed0b"):
            raise ValueError("Unexpected source image for the fragmented bulk layout")

        def read(index, size=block):
            image.seek(index * block)
            data = image.read(size)
            if len(data) != size:
                raise ValueError("Short read in bulk layout")
            return bytearray(data)

        def write(index, data):
            image.seek(index * block)
            image.write(data)

        # Segment 2048 holds nodes. All other segments in this range
        # contain only data of bulk.bin. Keep every allocation bit intact.
        segments = [s for s in range(1994, 2059) if s != 2048]
        nat = read(2560 + 2)
        nodes = {}
        for start in range(0, len(segments), 4):
            group = segments[start:start + 4]
            first = [11264 + s * 512 for s in group]
            data = [read(b, 512 * block) for b in first]
            summaries = [read(8704 + s) for s in group]
            for lane, segment in enumerate(group):
                summary = bytearray(summaries[lane])
                payload = bytearray(512 * block)
                for j in range(512):
                    # Divide each lane into eight stripes. A 1 MiB file
                    # request takes one residue modulo eight in each lane,
                    # so none of its 256 blocks share a physical edge.
                    logical = (j % 8) * 64 + j // 8 if scattered else j
                    src, i = divmod(4 * logical + lane, 512)
                    entry = summaries[src][7 * i:7 * i + 7]
                    nid, version, slot = struct.unpack("<IBH", entry)
                    ver, owner, addr = struct.unpack_from("<BII", nat, (nid - 910) * 9)
                    if owner != 4 or version != ver or slot >= 1018:
                        raise ValueError("Unexpected summary owner")
                    if addr not in nodes:
                        nodes[addr] = read(addr)
                    if struct.unpack_from("<I", nodes[addr], 4 * slot)[0] != first[src] + i:
                        raise ValueError("Unexpected data pointer")
                    struct.pack_into("<I", nodes[addr], 4 * slot, first[lane] + j)
                    summary[7 * j:7 * j + 7] = entry
                    payload[j * block:(j + 1) * block] = data[src][i * block:(i + 1) * block]
                write(first[lane], payload)
                write(8704 + segment, summary)
        for addr, raw in nodes.items():
            write(addr, raw)
        # Drop the cached extent and refresh the inode checksum.
        inode = read(13312)
        inode[348:360] = bytes(12)
        inode[368:372] = bytes(4)
        seed = FS_ID.bytes + inode[-20:-16] + inode[68:72]
        struct.pack_into("<I", inode, 368, zlib.crc32(seed + inode) ^ 0xffffffff)
        write(13312, inode)


def prepare_image(distro, tool_dir, staging, fragmented, scattered):
    def wsl(*args, **kwargs):
        return subprocess.run(["wsl.exe", "--distribution", distro, "--exec", *args],
                              check=True, **kwargs)

    def tool(name):
        return str(PurePosixPath(tool_dir, name)) if tool_dir else name

    for name in ("mkfs.f2fs", "sload.f2fs", "fsck.f2fs"):
        wsl(tool(name), "-V")

    linux_work = wsl("mktemp", "-d", "/var/tmp/f2fswin-bulk.XXXXXXXX",
                     capture_output=True, text=True).stdout.strip()
    if not re.fullmatch(r"/var/tmp/f2fswin-bulk\.[A-Za-z0-9]{8}", linux_work):
        raise ValueError("Unexpected WSL temporary path")
    work = Path("\\\\wsl.localhost", distro, *linux_work.strip("/").split("/"))
    linux_image = linux_work + "/bulk.img"
    try:
        source = work / "source"
        source.mkdir()
        files = write_inputs(source)
        wsl("truncate", "-s", str(PARTITION_LENGTH), linux_image)
        # f2fs-tools 1.16.0 sload leaves inline_xattr_size unset with flex xattrs.
        features = "extra_attr,inode_checksum,sb_checksum,inode_crtime"
        wsl(tool("mkfs.f2fs"), "-t", "0", "-l", VOLUME_LABEL, "-U", str(FS_ID),
            "-r", "-T", "1700000000", "-O", features, linux_image)
        wsl(tool("sload.f2fs"), "-f", linux_work + "/source", "-T", "1700000000", linux_image)
        if fragmented or scattered:
            interleave_tail(work / "bulk.img", scattered)
        wsl(tool("fsck.f2fs"), "--dry-run", "-f", linux_image)
        print("Packing the verified partition into a fixed VHD", flush=True)
        return pack_image(work / "bulk.img", staging, files)
    finally:
        wsl("rm", "-r", "--", linux_work)


def pack_image(image, staging, files):
    disk = disk_helpers()
    disk.validate(image.stat().st_size == PARTITION_LENGTH, "F2FS image size")
    staged_vhd = staging / "bulk.vhd"
    partition_hash = hashlib.sha256()
    layout = layout_for(disk, "")
    table = disk.partition_table(layout)
    crc = zlib.crc32(table)
    with staged_vhd.open("xb") as out, image.open("rb") as source:
        out.write(disk.protective_mbr())
        out.write(disk.gpt_header(1, disk.LAST_LBA, 2, crc, layout))
        out.write(table)
        out.write(bytes(disk.PARTITION_OFFSET - out.tell()))
        while data := source.read(4 * MIB):
            partition_hash.update(data)
            out.write(data)
        disk.validate(out.tell() == disk.PARTITION_OFFSET + PARTITION_LENGTH, "partition length")
        backup_table = disk.LAST_LBA - disk.TABLE_SECTORS
        out.write(bytes(backup_table * disk.SECTOR - out.tell()))
        out.write(table)
        out.write(disk.gpt_header(disk.LAST_LBA, 1, backup_table, crc, layout))
        out.write(disk.vhd_footer(layout))
    digest = partition_hash.hexdigest()
    vhd_hash = disk.validate_disk(staged_vhd, layout_for(disk, digest))
    return {
        "vhd": staged_vhd.name,
        "vhd_sha256": vhd_hash,
        "virtual_disk_bytes": disk.DISK_LENGTH,
        "sector_bytes": disk.SECTOR,
        "disk_guid": str(DISK_ID),
        "partition_guid": str(PARTITION_ID),
        "partition_type_guid": str(disk.PARTITION_TYPE),
        "partition_name": VOLUME_LABEL,
        "partition_attributes": f"0x{layout.attributes:016x}",
        "partition_offset": disk.PARTITION_OFFSET,
        "partition_length": PARTITION_LENGTH,
        "partition_sha256": digest,
        "chunk_bytes": MIB,
        "files": files,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--distro", default="Ubuntu-26.04", help="WSL distribution to run f2fs-tools.")
    parser.add_argument("--wsl-tools", help="Absolute Linux directory containing extracted f2fs-tools.")
    layout = parser.add_mutually_exclusive_group()
    layout.add_argument("--fragmented", action="store_true",
                        help="Interleave the last 128 MiB below 4 GiB on the pinned 1.17.0 layout.")
    layout.add_argument("--scattered", action="store_true",
                        help="Separate every block within each aligned MiB of the same 128 MiB window.")
    parser.add_argument("--verify-copy", type=Path, metavar="VHD",
                        help="Compare a detached copy with the original without mounting either.")
    args = parser.parse_args()
    output = args.output_dir.resolve()
    vhd = output / "bulk.vhd"
    manifest_path = output / "bulk.json"
    try:
        if args.verify_copy is not None:
            disk = disk_helpers()
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            disk.validate(isinstance(manifest, dict), "fixture manifest")
            digest = manifest.get("partition_sha256")
            disk.validate(isinstance(digest, str) and re.fullmatch(r"[a-f0-9]{64}", digest),
                          "partition SHA-256")
            disk.verify_copy(vhd, manifest_path, args.verify_copy, layout_for(disk, digest))
            return
        if os.name != "nt":
            parser.error("creation requires Windows with WSL")
        if not re.fullmatch(r"[A-Za-z0-9._-]+", args.distro):
            parser.error("use a WSL distribution name containing only letters, digits, dots, underscores or hyphens")
        if args.wsl_tools and not PurePosixPath(args.wsl_tools).is_absolute():
            parser.error("--wsl-tools must be an absolute Linux path")
        output.mkdir(parents=True, exist_ok=True)
        if any(os.path.lexists(path) for path in (vhd, manifest_path)):
            parser.error("the VHD or manifest already exists")
        with tempfile.TemporaryDirectory(dir=output) as temp:
            staging = Path(temp)
            manifest = prepare_image(args.distro, args.wsl_tools, staging, args.fragmented, args.scattered)
            staged_manifest = staging / manifest_path.name
            staged_manifest.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
            staged_vhd = staging / vhd.name
            os.link(staged_vhd, vhd)
            try:
                os.link(staged_manifest, manifest_path)
            except OSError:
                if vhd.exists() and os.path.samefile(staged_vhd, vhd):
                    vhd.unlink()
                raise
        print(f"{vhd}: SHA-256 {manifest['vhd_sha256']}\nManifest: {manifest_path}")
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
