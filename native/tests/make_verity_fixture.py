# SPDX-License-Identifier: GPL-3.0-only
"""Create and verify an fs-verity F2FS image on Alpine Linux 7.3.8."""

import argparse
import gzip
import hashlib
import json
from pathlib import Path
import re
import shutil
import stat
import struct
import sys
import tarfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import BLOCK_BYTES, active_nodes, run_vm
from make_lz4_fixture import IMAGE_BYTES, SETUP, archive_data, initramfs, kernel_files, tool_files


STEM = "verity-7.3.8"
LABEL = "F2FS-VERITY"
MARK_WRITE = "LINUX 7.3.8 VERITY WRITE COMPLETE"
MARK_READ = "LINUX 7.3.8 VERITY READONLY COMPLETE"
VERITY_APKS = {
    "fsverity-utils-1.6-r0.apk": (
        "f3cd4df16cbeeb46051ec9e049f4425f953ea86227c71929e3f675a076a667f7",
        ("usr/bin/fsverity", "usr/lib/libfsverity.so.0"),
    ),
    "libcrypto3-3.5.10-r0.apk": (
        "e36330f81a5177dcb9d77d14ea8a19563269a45d5bf7e8f8b6f4d54d4a51f86f",
        ("usr/lib/libcrypto.so.3",),
    ),
}
VERITY_FILES = {
    "empty.bin": ("sha256", ""),
    "short.txt": ("sha256", ""),
    "sha256.bin": ("sha256", "00112233445566778899aabbccddeeff"),
    "sha512.bin": ("sha512", "0123456789abcdeffedcba9876543210"),
    "sparse.bin": ("sha256", ""),
}


def patterned(base_byte, blocks, tail):
    return b"".join(bytes([base_byte + i % 26]) * BLOCK_BYTES for i in range(blocks)) + (
        bytes([base_byte + blocks % 26]) * tail
    )


def contents():
    return {
        "empty.bin": b"",
        "short.txt": b"F2FS verity short\n",
        "sha256.bin": patterned(65, 140, 123),
        "sha512.bin": patterned(97, 70, 117),
        "sparse.bin": b"S" * BLOCK_BYTES + bytes(19 * BLOCK_BYTES) + b"Z" * 91,
        "plain.txt": b"F2FS verity control\n",
    }


def verity_tools(directory):
    files = {}
    for name, (expected_hash, entries) in VERITY_APKS.items():
        path = directory / name
        with path.open("rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() != expected_hash:
                raise ValueError(f"Unexpected SHA-256 for {name}")
        with tarfile.open(path, "r:gz", ignore_zeros=True) as archive:
            for entry in entries:
                mode = 0o755 if entry.startswith("usr/bin/") else 0o644
                files[entry] = (stat.S_IFREG | mode, archive_data(archive, entry))
    return files


def digest_options(algorithm, salt):
    options = f"--hash-alg={algorithm} --block-size={BLOCK_BYTES}"
    return options + (f" --salt={salt}" if salt else "")


def write_commands(data):
    commands = [
        f"/usr/sbin/mkfs.f2fs -f -t 0 -l {LABEL} "
        "-O extra_attr,inode_checksum,sb_checksum,inode_crtime,flexible_inline_xattr,verity /dev/vda",
        "$bb mount -t f2fs -o rw /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "verity=/usr/bin/fsverity",
    ]
    for name in data:
        if name == "sparse.bin":
            commands += [
                "$bb dd if=/payload/sparse-head of=sparse.bin bs=4096 count=1",
                "$bb dd if=/payload/sparse-tail of=sparse.bin bs=4096 seek=20 conv=notrunc",
            ]
        else:
            commands.append(f"$bb cp /payload/{name} {name}")
        if name in VERITY_FILES:
            commands.append(f"$verity enable {digest_options(*VERITY_FILES[name])} {name}")
    commands += ["cd /", "$bb umount /mnt/f2fs", "$bb sync", f"$bb echo '{MARK_WRITE}'",
                 "$bb poweroff -f"]
    return "\n".join(commands) + "\n"


def verify_commands():
    commands = [
        'test "$($bb cat /sys/class/block/vda/ro)" = 1',
        "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "$bb grep '^/dev/vda /mnt/f2fs f2fs ro[, ]' /proc/mounts",
        "$bb sha256sum -c /fixture-hashes",
        "verity=/usr/bin/fsverity",
        "if $verity measure plain.txt; then exit 1; fi",
    ]
    for name, (algorithm, salt) in VERITY_FILES.items():
        commands += [
            f"$bb stat -c 'name=%n inode=%i' {name}",
            f"measured=$($verity measure {name})",
            f"computed=$($verity digest {digest_options(algorithm, salt)} {name})",
            'test "$measured" = "$computed"',
            f"$verity dump_metadata descriptor {name} > /descriptor",
            'test "$($bb wc -c < /descriptor)" -eq 256',
            f"$verity dump_metadata merkle_tree {name} > /merkle",
            f"printf '%s\\n' \"measure $measured\"",
            f"$bb {algorithm}sum /descriptor | $bb sed 's|  /descriptor| {name}|' | $bb sed 's/^/descriptor /'",
            f"$bb sha256sum /merkle | $bb sed 's|  /merkle| {name}|' | $bb sed 's/^/tree /'",
        ]
    commands += ["cd /", "$bb umount /mnt/f2fs", f"$bb echo '{MARK_READ}'", "$bb poweroff -f"]
    return "\n".join(commands) + "\n"


def descriptor_location(inode):
    inline_words, = struct.unpack_from("<H", inode, 362)
    base = 4052 - inline_words * 4
    if not (inode[3] & 1) or struct.unpack_from("<II", inode, base) != (0xf2f52011, 1):
        raise ValueError("Expected valid inline xattr area")
    offset = base + 24
    while offset + 4 <= 4052:
        namespace, name_size, value_size = struct.unpack_from("<BBH", inode, offset)
        name = inode[offset + 4:offset + 4 + name_size]
        value = offset + 4 + name_size
        if namespace == 11 and name == b"v" and value_size == 16 and value + 16 <= 4052:
            version, size, position = struct.unpack_from("<IIQ", inode, value)
            if version == 1 and size == 256:
                return value, position
        if not namespace:
            break
        offset = (value + value_size + 3) & ~3
    raise ValueError("Missing version 1 fs-verity descriptor location")


def verify_layout(raw, linux_log, files):
    """Map this fixture's short files and metadata through direct inode addresses."""
    nodes = active_nodes(raw)
    main, = struct.unpack_from("<I", raw, 1024 + 92)
    feature, = struct.unpack_from("<I", raw, 1024 + 2180)
    if not feature & 0x0400:
        raise ValueError("Missing verity feature bit")

    def read_block(index):
        if not main <= index < len(raw) // BLOCK_BYTES:
            raise ValueError(f"Unexpected physical block {index}")
        return raw[index * BLOCK_BYTES:(index + 1) * BLOCK_BYTES]

    result = {}
    for name, (algorithm, salt) in VERITY_FILES.items():
        stat_row = re.search(rf"^name={re.escape(name)} inode=(\d+)$", linux_log, re.MULTILINE)
        if stat_row is None:
            raise ValueError(f"Missing Linux inode for {name}")
        nid = int(stat_row[1])
        owner, block = nodes[nid]
        inode = read_block(block)
        if owner != nid or struct.unpack_from("<II", inode, 4072) != (nid, nid):
            raise ValueError(f"Unexpected inode footer for {name}")
        if not (inode[2] & 0x40) or inode[3] & 2 or struct.unpack_from("<Q", inode, 16)[0] != len(files[name]):
            raise ValueError(f"Unexpected inode recorded for {name}")
        xattr_offset, descriptor_pos = descriptor_location(inode)
        tree_pos = (len(files[name]) + 65535) // 65536 * 65536
        if not tree_pos <= descriptor_pos or descriptor_pos % BLOCK_BYTES:
            raise ValueError(f"Unexpected placement of descriptor for {name}")
        extra, inline_words = struct.unpack_from("<HH", inode, 360)
        data_base = 360 + extra
        nblocks = (len(files[name]) + BLOCK_BYTES - 1) // BLOCK_BYTES

        def mapping(logical):
            offset = data_base + logical * 4
            if offset + 4 > 4052 - inline_words * 4:
                raise ValueError(f"Logical block {logical} exceeds {name}'s direct inode slots")
            return struct.unpack_from("<I", inode, offset)[0]

        data_blocks = [mapping(i) for i in range(nblocks)]
        raw_contents = b"".join(read_block(index) if index else bytes(BLOCK_BYTES) for index in data_blocks)
        if raw_contents[:len(files[name])] != files[name]:
            raise ValueError(f"Raw file bytes disagree with Linux for {name}")
        if name == "sparse.bin" and data_blocks[1:20] != [0] * 19:
            raise ValueError("Sparse file is missing its 19-block hole")
        tree_blocks = [mapping(i) for i in range(tree_pos // BLOCK_BYTES, descriptor_pos // BLOCK_BYTES)]
        tree = b"".join(map(read_block, tree_blocks))
        descriptor_block = mapping(descriptor_pos // BLOCK_BYTES)
        descriptor = read_block(descriptor_block)[:256]
        salt_bytes = bytes.fromhex(salt)
        if (struct.unpack_from("<BBBBIQ", descriptor) !=
                (1, 1 if algorithm == "sha256" else 2, 12, len(salt_bytes), 0, len(files[name])) or
                descriptor[80:80 + len(salt_bytes)] != salt_bytes):
            raise ValueError(f"Unexpected verity descriptor fields for {name}")
        descriptor_digest = hashlib.new(algorithm, descriptor).hexdigest()
        tree_digest = hashlib.sha256(tree).hexdigest()
        if (f"measure {algorithm}:{descriptor_digest} {name}" not in linux_log.splitlines() or
                f"descriptor {descriptor_digest} {name}" not in linux_log.splitlines() or
                f"tree {tree_digest} {name}" not in linux_log.splitlines()):
            raise ValueError(f"Raw descriptor or tree disagrees with Linux metadata for {name}")
        result[name] = {
            "file_sha256": hashlib.sha256(files[name]).hexdigest(),
            "measurement": f"{algorithm}:{descriptor_digest}",
            "inode": nid,
            "inode_physical_block": block,
            "descriptor_xattr_image_offset": block * BLOCK_BYTES + xattr_offset,
            "descriptor_logical_offset": descriptor_pos,
            "descriptor_physical_block": descriptor_block,
            "tree_logical_offset": tree_pos,
            "tree_physical_blocks": tree_blocks,
            "data_physical_blocks": data_blocks,
        }
        print(f"{name}: inode {nid}, descriptor block {descriptor_block}, tree blocks {tree_blocks}, "
              f"{algorithm}:{descriptor_digest}")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--verity-tools", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    files.update(tool_files(args.tools.resolve(strict=True)))
    files.update(verity_tools(args.verity_tools.resolve(strict=True)))
    (work / "vmlinuz-virt").write_bytes(kernel)

    data = contents()
    mode = stat.S_IFREG | 0o644
    payload = {f"payload/{name}": (mode, body) for name, body in data.items() if name != "sparse.bin"}
    payload["payload/sparse-head"] = (mode, data["sparse.bin"][:BLOCK_BYTES])
    payload["payload/sparse-tail"] = (mode, data["sparse.bin"][20 * BLOCK_BYTES:])
    hashes = "".join(f"{hashlib.sha256(body).hexdigest()}  {name}\n" for name, body in data.items())
    initramfs(work / "write-initrd.gz", files | payload, SETUP + write_commands(data))
    initramfs(work / "verify-initrd.gz", files | {"fixture-hashes": (mode, hashes.encode("ascii"))},
              SETUP + verify_commands())
    image = work / f"{STEM}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    run_vm(runtime, work, image.name, "write-initrd.gz", work / "write.log", MARK_WRITE)
    with image.open("rb") as source:
        before = hashlib.file_digest(source, "sha256").hexdigest()
    log = run_vm(runtime, work, image.name, "verify-initrd.gz", work / "verify.log", MARK_READ, read_only=True)
    raw = image.read_bytes()
    if hashlib.sha256(raw).hexdigest() != before:
        raise ValueError("Image changed during read-only boot")
    mapping = verify_layout(raw, log, data)
    with image.open("rb") as source, (work / f"{STEM}.img.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as archive:
            shutil.copyfileobj(source, archive)
    (work / "fixture-hashes.txt").write_text(hashes, encoding="ascii", newline="\n")
    (work / "layout.json").write_text(json.dumps(mapping, indent=2) + "\n", encoding="ascii", newline="\n")
    print(f"PASS Linux 7.3.8 checked {len(data)} file hashes, {len(mapping)} verity measurements "
          f"and unchanged raw SHA-256 {before}")


if __name__ == "__main__":
    main()
