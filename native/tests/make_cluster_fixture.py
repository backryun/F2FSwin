# SPDX-License-Identifier: GPL-3.0-only
"""Create and verify a 128 MiB F2FS compression fixture with Alpine Linux 7.3.8.

Use the same QEMU, Alpine kernel and tool packages as make_lz4_fixture.py.
The work directory must be new. Linux mounts only the new image in that folder.
Use --zero-slots to reproduce the small direct-node edge-case fixture.
"""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
from typing import NamedTuple
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_lz4_fixture import IMAGE_BYTES, SETUP, TOOL_APKS, initramfs, kernel_files, tool_files


class Format(NamedTuple):
    codec: int
    log: int
    level: int
    checksum: bool


BLOCK_BYTES = 4096
COMPRESSED = 0xfffffffe
RESERVED = 0xffffffff
LABEL = "F2FS-CLUSTER"
MARK_WRITE = "LINUX 7.3.8 VARIABLE CLUSTER WRITE COMPLETE"
MARK_READ = "LINUX 7.3.8 VARIABLE CLUSTER READONLY COMPLETE"
FORMATS = {
    **{f"lz4-{log}.cmp": Format(1, log, 0, log != 4) for log in range(2, 9)},
    "lz4hc-3.cmp": Format(1, 2, 3, True),
    "lz4hc-9.cmp": Format(1, 5, 9, False),
    "lz4hc-12.cmp": Format(1, 8, 12, True),
    "lz4hc-16.cmp": Format(1, 8, 16, False),
    "deep.lz4": Format(1, 8, 0, True),
    "zstd-2.cmp": Format(2, 2, 1, True),
    "zstd-5.cmp": Format(2, 5, 6, False),
    "zstd-8.cmp": Format(2, 8, 9, True),
}
# Include one incompressible full cluster and a short final cluster.
MIXED = {"lz4-5.cmp", "lz4-8.cmp", "zstd-8.cmp"}
ZERO_SLOT_FILE = "zero-slots.cmp"
ZERO_SLOT_FORMATS = {ZERO_SLOT_FILE: Format(1, 8, 16, True)}


def patterned(name, length, entropy_bytes=0):
    tag = name.encode("ascii")
    motif = b"F2FS variable cluster " + tag + bytes(range(93))
    prefix = hashlib.shake_256(tag).digest(entropy_bytes)
    return prefix + (motif * (1 + length // len(motif)))[:length - entropy_bytes]


def fixture_files(formats=FORMATS, mixed=MIXED):
    files = {"tiny.txt": b"Uncompressed control on a variable F2FS cluster fixture.\n"}
    for name, fmt in formats.items():
        cluster = BLOCK_BYTES << fmt.log
        if name == "deep.lz4":
            files[name] = b"".join(patterned(f"{name}-{i}", cluster, i * 57) for i in range(13))
            continue
        # Include large stored payloads and enough trailing repetition to compress.
        entropy = min(cluster * 9 // 10, 950000) if fmt.log >= 5 else cluster // 3
        contents = patterned(name, cluster, entropy)
        if name in mixed:
            raw = hashlib.shake_256(f"{name}-raw".encode("ascii")).digest(cluster)
            contents += raw + patterned(f"{name}-second", cluster, cluster // 4)
            contents += patterned(f"{name}-tail", 803)
        files[name] = contents
    return files


def verify_commands(formats):
    commands = [
        "cd /mnt/f2fs",
        "$bb grep '/mnt/f2fs ' /proc/mounts",
        "$bb sha256sum -c /fixture-hashes",
    ]
    for name, fmt in formats.items():
        commands.extend((
            f"option=$($f2io get_coption {name})",
            f"printf '%s\\n' \"$option\" | $bb grep -Eq '^compression algorithm: *{fmt.codec}$'",
            f"printf '%s\\n' \"$option\" | $bb grep -Eq '^compression cluster log size: *{fmt.log}$'",
            f"saved=$($f2io get_cblocks {name})",
            'test "$saved" -gt 0',
            f"printf '%s\\n' \"{name} codec={fmt.codec} log={fmt.log} saved=$saved\"",
        ))
    return "\n".join(commands + ["cd /", "$bb umount /mnt/f2fs", ""])


def write_commands(check, formats):
    commands = [
        "set -x",
        f"/usr/sbin/mkfs.f2fs -f -t 0 -l {LABEL} -O extra_attr,inode_checksum,"
        "sb_checksum,inode_crtime,flexible_inline_xattr,compression /dev/vda",
    ]
    for index, (name, fmt) in enumerate(formats.items()):
        algorithm = "lz4" if fmt.codec == 1 else "zstd"
        if fmt.level:
            algorithm += f":{fmt.level}"
        options = f"rw,compress_algorithm={algorithm},compress_log_size={fmt.log},compress_extension={name.split('.')[-1]}"
        if fmt.checksum:
            options += ",compress_chksum"
        if name == ZERO_SLOT_FILE:
            options += ",inline_xattr,inline_xattr_size=900"
        commands.extend((
            f"$bb mount -t f2fs -o {options} /dev/vda /mnt/f2fs",
            f"$bb cp /payload/{name} /mnt/f2fs/",
        ))
        if index == 0:
            commands.append("$bb cp /payload/tiny.txt /mnt/f2fs/")
        commands.extend(("$bb sync", "$bb umount /mnt/f2fs"))
    commands.extend(("$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs", "set +x"))
    return "\n".join(commands) + "\n" + check + f"$bb echo '{MARK_WRITE}'\n$bb poweroff -f\n"


def run_vm(runtime, work, image_name, overlay, log_path, marker, read_only=False, timeout=180):
    qemu = runtime / "qemu"
    drive = f"file={image_name},format=raw,if=virtio"
    if read_only:
        drive += ",readonly=on"
    options = [
        str(qemu / "qemu-system-x86_64.exe"), "-L", str(qemu / "share"),
        "-machine", "pc", "-accel", "tcg", "-cpu", "max", "-m", "512",
        "-nodefaults", "-display", "none", "-serial", "stdio", "-monitor", "none",
        "-no-reboot", "-nic", "none", "-kernel", "vmlinuz-virt", "-initrd", overlay,
        "-append", "console=ttyS0 rdinit=/init panic=1 loglevel=4", "-drive", drive,
    ]
    with log_path.open("xb") as log:
        subprocess.run(options, cwd=work, stdout=log, stderr=subprocess.STDOUT, timeout=timeout, check=True)
    log = log_path.read_bytes().replace(b"\r", b"").decode("utf-8", errors="replace")
    if marker not in log.splitlines():
        raise RuntimeError(f"QEMU did not reach {marker}. See {log_path}.")
    return log


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def crc32_f2fs(data):
    return zlib.crc32(data, 0xf2f52010 ^ 0xffffffff) ^ 0xffffffff


def active_nodes(image):
    """Read the active first NAT page and its journal from this small fixture."""
    cp_base, _, nat_base = struct.unpack_from("<III", image, 1024 + 76)
    offsets = (cp_base * BLOCK_BYTES, (cp_base + 512) * BLOCK_BYTES)
    head = max(offsets, key=lambda p: struct.unpack_from("<Q", image, p)[0])
    flags, count, summary = struct.unpack_from("<III", image, head + 132)
    payload = u32(image, 1024 + 1664)
    if not flags & 1 or flags & 0x402 or payload or not 1 < count < 512 or not 1 <= summary < count - 1:
        raise ValueError("Unexpected clean fixture checkpoint layout")
    tail = head + (count - 1) * BLOCK_BYTES
    if image[head:head + 8] != image[tail:tail + 8]:
        raise ValueError("Incomplete checkpoint")
    if image[head + 192 + u32(image, head + 156)] & 0x80:
        nat_base += 512
    nat = nat_base * BLOCK_BYTES
    nodes = {
        nid: struct.unpack_from("<II", image, nat + nid * 9 + 1)
        for nid in range(4, BLOCK_BYTES // 9)
    }
    journal = head + summary * BLOCK_BYTES + (0 if flags & 4 else 512 * 7)
    records = struct.unpack_from("<H", image, journal)[0]
    if records > 38:
        raise ValueError("Invalid NAT journal length")
    for i in range(records):
        nid, owner, address = struct.unpack_from("<IxII", image, journal + 2 + 13 * i)
        if nid in nodes:
            nodes[nid] = (owner, address)
    return nodes


def describe_layout(image, expected, formats=FORMATS, mixed=MIXED):
    main = u32(image, 1024 + 92)
    block_count = len(image) // BLOCK_BYTES
    nodes = active_nodes(image)
    found = {}

    def node(nid, owner):
        nat_owner, block = nodes[nid]
        if nat_owner != owner or not main <= block < block_count:
            raise ValueError(f"Invalid NAT entry for NID {nid}")
        offset = block * BLOCK_BYTES
        page = memoryview(image)[offset:offset + BLOCK_BYTES]
        if struct.unpack_from("<II", page, 4072) != (nid, owner):
            raise ValueError(f"Mismatched node footer for NID {nid}")
        return block, page

    for nid, (owner, block) in nodes.items():
        if owner != nid or not main <= block < block_count:
            continue
        _, inode = node(nid, nid)
        if u32(inode, 4080) >> 3 or struct.unpack_from("<H", inode)[0] & 0xf000 != stat.S_IFREG:
            continue
        size = struct.unpack_from("<Q", inode, 16)[0]
        name_size = u32(inode, 88)
        if not 1 <= name_size <= 255:
            raise ValueError(f"Unexpected file name length for NID {nid}")
        name = bytes(inode[92:92 + name_size]).decode("ascii")
        if name not in expected or name in found or size != expected[name]["size"]:
            raise ValueError(f"Unexpected active inode {name}")
        found[name] = (nid, block, inode)
    if found.keys() != expected.keys():
        raise ValueError("Could not find all active fixture inodes")

    lines = ["Active NAT/inode and compressed payload inspection"]
    for name, fmt in formats.items():
        nid, block, inode = found[name]
        flags = u32(inode, 80)
        saved, codec, log, comp = struct.unpack_from("<QBBH", inode, 384)
        if not flags & 4 or not saved or (codec, log, comp) != (
            fmt.codec, fmt.log, (fmt.level << 8) | int(fmt.checksum)
        ):
            raise ValueError(f"Unexpected compression metadata in {name}")
        inode_extra, inline_xattr = struct.unpack_from("<HH", inode, 360)
        cap = 1 << fmt.log
        slots = ((4052 - 360 - inode_extra) // 4 - inline_xattr) // cap * cap
        direct_cap = 1018 // cap * cap
        nids = struct.unpack_from("<5I", inode, 4052)
        if name == "deep.lz4" and (not all(nids[:3]) or any(nids[3:])):
            raise ValueError("13 MiB fixture must reach its first indirect node")
        if name == ZERO_SLOT_FILE and (inline_xattr != 900 or slots != 0 or not nids[0]):
            raise ValueError("First compressed cluster must be stored in the first direct node")
        max_payload = saved_count = raw_count = compressed_count = 0
        for first in range(0, (expected[name]["size"] + BLOCK_BYTES - 1) // BLOCK_BYTES, cap):
            if first < slots:
                addresses = struct.unpack_from(f"<{cap}I", inode, 360 + inode_extra + first * 4)
            else:
                direct_index, offset = divmod(first - slots, direct_cap)
                if direct_index < 2:
                    child = nids[direct_index]
                else:
                    _, indirect = node(nids[2], nid)
                    child = u32(indirect, (direct_index - 2) * 4)
                _, direct = node(child, nid)
                addresses = struct.unpack_from(f"<{cap}I", direct, offset * 4)
            if addresses[0] != COMPRESSED:
                raw_count += 1
                if any(addr not in (0, RESERVED) and not main <= addr < block_count for addr in addresses):
                    raise ValueError(f"Bad ordinary data block in {name} cluster {first // cap}")
                continue

            payload = [addr for addr in addresses[1:] if main <= addr < block_count]
            count = len(payload)
            if not count or list(addresses[1:1 + count]) != payload or any(
                addr != RESERVED for addr in addresses[1 + count:]
            ):
                raise ValueError(f"Bad compressed data block sequence in {name} cluster {first // cap}")
            data = b"".join(image[addr * BLOCK_BYTES:(addr + 1) * BLOCK_BYTES] for addr in payload)
            length, checksum = struct.unpack_from("<II", data)
            if not (count - 1) * BLOCK_BYTES < 24 + length <= count * BLOCK_BYTES or any(data[8:24]):
                raise ValueError(f"Bad compressed header in {name} cluster {first // cap}")
            wanted = crc32_f2fs(data[24:24 + length]) if fmt.checksum else 0
            if checksum != wanted:
                raise ValueError(f"Bad compressed checksum in {name} cluster {first // cap}")
            if fmt.codec == 2 and data[24:28] != b"\x28\xb5\x2f\xfd":
                raise ValueError(f"Expected a Zstd frame in {name}")
            max_payload = max(max_payload, count)
            saved_count += cap - count
            compressed_count += 1
        if saved != saved_count or not compressed_count or (fmt.log >= 5 and name != "deep.lz4" and max_payload < 4):
            raise ValueError(f"Unexpected compressed cluster distribution in {name}")
        if name in mixed and (raw_count, compressed_count) != (2, 2):
            raise ValueError(f"Expected two compressed and two raw clusters in {name}")
        lines.append(f"{name} inode_block={block} codec={codec} log={log} level={fmt.level} "
                     f"checksum={int(fmt.checksum)} saved={saved} compressed={compressed_count} "
                     f"raw={raw_count} largest_payload={max_payload} inode_slots={slots} "
                     f"direct_nids={nids[:2]} indirect_nid={nids[2]}")
    if u32(found["tiny.txt"][2], 80) & 4:
        raise ValueError("Expected the uncompressed control file")
    return "\n".join(lines) + "\n"


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--runtime", type=Path, required=True)
    cli.add_argument("--tools", type=Path, required=True)
    cli.add_argument("--workdir", type=Path, required=True)
    cli.add_argument("--zero-slots", action="store_true", help="Generate the separate first-direct-node fixture")
    args = cli.parse_args()
    if args.zero_slots:
        formats, mixed = ZERO_SLOT_FORMATS, ()
        stem, evidence = "zero-slots", "zero-slots-linux.log"
    else:
        formats, mixed = FORMATS, MIXED
        stem, evidence = "cluster-7.3.8", "cluster-linux.log"
    runtime = args.runtime.resolve(strict=True)
    tools = args.tools.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    files.update(tool_files(tools))
    (work / "vmlinuz-virt").write_bytes(kernel)
    payloads = fixture_files(formats, mixed)
    expected = {
        name: {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        for name, data in payloads.items()
    }
    files["fixture-hashes"] = (stat.S_IFREG | 0o644, "".join(
        f"{row['sha256']}  {name}\n" for name, row in expected.items()
    ).encode("ascii"))
    write_files = files | {f"payload/{name}": (stat.S_IFREG | 0o644, data) for name, data in payloads.items()}
    check = verify_commands(formats)
    initramfs(work / "write-initrd.gz", write_files, SETUP + write_commands(check, formats))
    initramfs(work / "verify-initrd.gz", files, SETUP + "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs\n"
              + check + f"$bb echo '{MARK_READ}'\n$bb poweroff -f\n")
    image = work / f"{stem}.img"
    with image.open("xb") as out:
        out.truncate(IMAGE_BYTES)
    write_log = run_vm(runtime, work, image.name, "write-initrd.gz", work / "write.log", MARK_WRITE)
    raw = image.read_bytes()
    before = hashlib.sha256(raw).hexdigest()
    layout = describe_layout(raw, expected, formats, mixed)
    del raw
    verify_log = run_vm(runtime, work, image.name, "verify-initrd.gz", work / "verify.log", MARK_READ, read_only=True)
    after = hashlib.sha256(image.read_bytes()).hexdigest()
    if before != after:
        raise ValueError("Raw image changed during read-only boot")
    with image.open("rb") as src, (work / f"{image.name}.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as compressed:
            shutil.copyfileobj(src, compressed)
    (work / f"{stem}-expected.json").write_text(
        json.dumps(expected, indent=2) + "\n", encoding="utf-8", newline="\n",
    )
    provenance = f"Linux kernel SHA-256 {hashlib.sha256(kernel).hexdigest()}\n"
    for package in TOOL_APKS:
        with (tools / package).open("rb") as source:
            provenance += f"{package} SHA-256 {hashlib.file_digest(source, 'sha256').hexdigest()}\n"
    (work / evidence).write_text(
        provenance + f"\nRaw image before read-only boot SHA-256 {before}\n"
        + f"Raw image after read-only boot SHA-256  {after}\n\n"
        + write_log + "\n" + verify_log + "\n" + layout, encoding="utf-8", newline="\n",
    )
    print(f"PASS Linux 7.3.8 wrote, remounted and hashed {len(expected)} files. Raw SHA-256 {after}")


if __name__ == "__main__":
    main()
