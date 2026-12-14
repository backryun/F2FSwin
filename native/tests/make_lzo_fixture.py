# SPDX-License-Identifier: GPL-3.0-only
"""Generate and verify a Linux 7.3.8 F2FS image with LZO and LZO-RLE files.

Use the Alpine packages and QEMU layout documented in make_lz4_fixture.py.
The new work directory holds the image, boot logs and reference file hashes.
"""

import argparse
import gzip
import hashlib
import json
from pathlib import Path
import shutil
import stat
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import (
    BLOCK_BYTES, COMPRESSED, Format, active_nodes, describe_layout, patterned, run_vm, u32,
    verify_commands,
)
from make_lz4_fixture import IMAGE_BYTES, SETUP, initramfs, kernel_files, tool_files


STEM = "lzo-7.3.8"
LABEL = "F2FS-LZO"
MARK_WRITE = "LINUX 7.3.8 LZO WRITE COMPLETE"
MARK_READ = "LINUX 7.3.8 LZO READONLY COMPLETE"
FORMATS = {
    "lzo-2.cmp": Format(0, 2, 0, True),
    "lzo-8.cmp": Format(0, 8, 0, False),
    "lzorle-2.cmp": Format(3, 2, 0, False),
    "lzorle-8.cmp": Format(3, 8, 0, True),
    "rle-zero.cmp": Format(3, 2, 0, True),
}
MIXED = {"lzo-2.cmp", "lzorle-8.cmp"}


def fixture_files():
    files = {"tiny.txt": b"Uncompressed control on the F2FS LZO fixture.\n"}
    for name, fmt in FORMATS.items():
        cluster = BLOCK_BYTES << fmt.log
        if name == "rle-zero.cmp":
            files[name] = bytes(cluster)
            continue
        if fmt.codec == 3:
            # Store both literals and long zero runs. The large cluster
            # spans several payload pages despite compressing most input.
            prefix = hashlib.shake_256(name.encode("ascii")).digest(cluster // 32)
            contents = prefix + bytes(cluster - len(prefix))
        else:
            contents = patterned(name, cluster, cluster // 8)
        if name in MIXED:
            contents += hashlib.shake_256(f"{name}-raw".encode("ascii")).digest(cluster)
            contents += patterned(f"{name}-second", cluster, cluster // 32)
            contents += patterned(f"{name}-tail", 803)
        files[name] = contents
    return files


def write_commands():
    commands = [
        "set -x",
        f"/usr/sbin/mkfs.f2fs -f -t 0 -l {LABEL} -O extra_attr,inode_checksum,"
        "sb_checksum,inode_crtime,flexible_inline_xattr,compression /dev/vda",
    ]
    for index, (name, fmt) in enumerate(FORMATS.items()):
        algorithm = "lzo" if fmt.codec == 0 else "lzo-rle"
        options = f"rw,compress_algorithm={algorithm},compress_log_size={fmt.log},compress_extension=cmp"
        if fmt.checksum:
            options += ",compress_chksum"
        commands.extend((
            f"$bb mount -t f2fs -o {options} /dev/vda /mnt/f2fs",
            f"$bb cp /payload/{name} /mnt/f2fs/",
        ))
        if index == 0:
            commands.append("$bb cp /payload/tiny.txt /mnt/f2fs/")
        commands.extend(("$bb sync", "$bb umount /mnt/f2fs"))
    commands.extend((f"$bb echo '{MARK_WRITE}'", "$bb poweroff -f", ""))
    return "\n".join(commands)


def first_streams(image):
    """Verify the compressor's stream version in each file's first cluster."""
    main = u32(image, 1024 + 92)
    found = {}
    for nid, (owner, block) in active_nodes(image).items():
        if owner != nid or not main <= block < len(image) // BLOCK_BYTES:
            continue
        inode = memoryview(image)[block * BLOCK_BYTES:(block + 1) * BLOCK_BYTES]
        if u32(inode, 4080) >> 3 or not stat.S_ISREG(struct.unpack_from("<H", inode)[0]):
            continue
        name_length = u32(inode, 88)
        name = bytes(inode[92:92 + name_length]).decode("ascii")
        if name not in FORMATS:
            continue
        offset = 360 + struct.unpack_from("<H", inode, 360)[0]
        marker, address = struct.unpack_from("<II", inode, offset)
        if marker != COMPRESSED or not main <= address < len(image) // BLOCK_BYTES:
            raise ValueError(f"Missing first compressed cluster in {name}")
        start = address * BLOCK_BYTES
        length = u32(image, start)
        if length < 3:
            raise ValueError(f"Invalid LZO stream length in {name}")
        # For long streams only the first page is needed to verify the version.
        data = image[start + 24:start + min(24 + length, BLOCK_BYTES)]
        version = 1 if FORMATS[name].codec == 3 else 0
        if (data[:2] == b"\x11\x01") != bool(version) or (not version and data[0] == 17):
            raise ValueError(f"Unexpected LZO bitstream version in {name}")
        found[name] = data
    if found.keys() != FORMATS.keys():
        raise ValueError("Missing LZO payloads")
    return found


def first_zero_run(stream):
    """Read a zero-run instruction after this fixture's initial zero literals."""
    # Linux's LZO stream format documents the initial short literal string
    # and the v1 run of zeros. Other files only need a version check.
    if not 1 <= stream[2] <= 15:
        raise ValueError("Expected a short initial literal run in rle-zero.cmp")
    offset = 3 + 3 + stream[2]
    if offset + 4 > len(stream) or any(stream[3:offset]):
        raise ValueError("Expected initial zero literals in rle-zero.cmp")
    opcode, distance, length = struct.unpack_from("<BHB", stream, offset)
    if opcode & 0xf8 != 0x18 or distance & 0xfffc != 0xfffc:
        raise ValueError("Expected a version 1 zero run in rle-zero.cmp")
    return ((length << 3) | (opcode & 7)) + 4


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    tools = args.tools.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)

    kernel, files = kernel_files(runtime)
    tools_initramfs = files | tool_files(tools)
    (work / "vmlinuz-virt").write_bytes(kernel)
    payloads = fixture_files()
    expected = {
        name: {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        for name, data in payloads.items()
    }
    file_hashes = "".join(f"{row['sha256']}  {name}\n" for name, row in expected.items())
    write_files = tools_initramfs | {
        f"payload/{name}": (stat.S_IFREG | 0o644, data) for name, data in payloads.items()
    }
    read_files = tools_initramfs | {"fixture-hashes": (stat.S_IFREG | 0o644, file_hashes.encode("ascii"))}
    initramfs(work / "write-initrd.gz", write_files, SETUP + write_commands())
    initramfs(work / "verify-initrd.gz", read_files, SETUP +
              "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs\n" + verify_commands(FORMATS) +
              f"$bb echo '{MARK_READ}'\n$bb poweroff -f\n")
    image = work / f"{STEM}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    run_vm(runtime, work, image.name, "write-initrd.gz", work / "write.log", MARK_WRITE)
    raw = image.read_bytes()
    before = hashlib.sha256(raw).hexdigest()
    layout = describe_layout(raw, expected, FORMATS, MIXED)
    streams = first_streams(raw)
    zero_run = first_zero_run(streams["rle-zero.cmp"])
    (work / "layout.log").write_text(
        layout + f"rle-zero.cmp first zero run {zero_run} bytes\n",
        encoding="utf-8", newline="\n",
    )
    del raw
    run_vm(runtime, work, image.name, "verify-initrd.gz", work / "verify.log", MARK_READ, read_only=True)
    with image.open("rb") as source:
        after = hashlib.file_digest(source, "sha256").hexdigest()
    if before != after:
        raise ValueError("Raw image changed during read-only boot")
    with image.open("rb") as source, (work / f"{image.name}.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as archive:
            shutil.copyfileobj(source, archive)
    (work / f"{STEM}-expected.json").write_text(json.dumps(expected, indent=2) + "\n",
                                               encoding="utf-8", newline="\n")
    print(f"PASS Linux 7.3.8 wrote and verified {len(expected)} files. Raw SHA-256 {after}")


if __name__ == "__main__":
    main()
