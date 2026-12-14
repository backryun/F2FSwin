# SPDX-License-Identifier: GPL-3.0-only
"""Create and verify the Linux 7.3.8 hard-link and symbolic-link fixture.

Use the QEMU runtime and Alpine packages accepted by make_lz4_fixture.py.
The work directory must be new. Only its disposable image is attached.
"""
import argparse
import gzip
import hashlib
from pathlib import Path
import re
from shlex import quote
import shutil
import stat
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import BLOCK_BYTES, active_nodes, run_vm
from make_lz4_fixture import IMAGE_BYTES, SETUP, initramfs, kernel_files, tool_files


STEM = "links-7.3.8"
CONTENT = b"F2FSwin links\n"
TARGETS = {
    "rel": "data.bin",
    "abs": "/data.bin",
    "chain": "rel",
    "sub/up": "../data.bin",
    "dirlink": "sub",
    "dangling": "missing",
    "loop1": "loop2",
    "loop2": "loop1",
    "escape": "../data.bin",
    "winpath": r"C:\outside",
    "badcase": "DATA.BIN",
    "sub/한글": "../data.bin",
    "long": "./" * 1950 + "data.bin",
    "selfdir": ".",
}
MARK_WRITE = "LINUX 7.3.8 LINK WRITE COMPLETE"
MARK_READ = "LINUX 7.3.8 LINK READONLY COMPLETE"
MOUNT = "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs\n"


def write_commands():
    commands = [
        "/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-LINKS "
        "-O extra_attr,inode_checksum,sb_checksum,inode_crtime,flexible_inline_xattr /dev/vda",
        "$bb mount -t f2fs -o rw,inline_data,inline_dentry,inline_xattr /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "$bb cp /payload data.bin",
        "$bb mkdir sub",
        "$bb ln data.bin alias.bin",
        "$bb ln data.bin sub/hard.bin",
    ]
    commands.extend(f"$bb ln -s {quote(target)} {quote(path)}" for path, target in TARGETS.items())
    commands.extend(("cd /", "$bb umount /mnt/f2fs", "$bb sync", f"$bb echo '{MARK_WRITE}'", "$bb poweroff -f"))
    return "\n".join(commands) + "\n"


def verify_commands():
    commands = [
        "cd /mnt/f2fs",
        "$bb grep '/mnt/f2fs ' /proc/mounts",
        "$bb sha256sum -c /fixture-hashes",
        "hard=$($bb stat -c '%i %h' data.bin)",
        'test "${hard##* }" = 3',
        'test "$($bb stat -c \'%i %h\' alias.bin)" = "$hard"',
        'test "$($bb stat -c \'%i %h\' sub/hard.bin)" = "$hard"',
        "$bb stat -c 'name=%n inode=%i links=%h size=%s blocks=%b' data.bin alias.bin sub/hard.bin",
    ]
    for path, target in TARGETS.items():
        commands.extend((
            f"test \"$($bb readlink {quote(path)})\" = {quote(target)}",
            f"$bb stat -c 'name=%n inode=%i links=%h size=%s blocks=%b' {quote(path)}",
        ))
    commands.extend((
        "test -d dirlink", "test -d selfdir", "test ! -e dangling", "test ! -e badcase",
        "cd /", "$bb umount /mnt/f2fs", f"$bb echo '{MARK_READ}'", "$bb poweroff -f",
    ))
    return "\n".join(commands) + "\n"


def verify_storage(raw, linux_log):
    """Check the inline and external representations using the live NAT entries."""
    nodes = active_nodes(raw)
    main = struct.unpack_from("<I", raw, 1024 + 92)[0]
    for path, inline in (("rel", True), ("long", False)):
        match = re.search(rf"^name={path} inode=(\d+) ", linux_log, re.MULTILINE)
        if not match:
            raise ValueError(f"Missing Linux stat for {path}")
        nid = int(match[1])
        owner, address = nodes[nid]
        if owner != nid or not main <= address < len(raw) // BLOCK_BYTES:
            raise ValueError(f"Invalid inode address for {path}")
        inode = memoryview(raw)[address * BLOCK_BYTES:(address + 1) * BLOCK_BYTES]
        mode = struct.unpack_from("<H", inode)[0]
        size = struct.unpack_from("<Q", inode, 16)[0]
        target = TARGETS[path].encode()
        if not stat.S_ISLNK(mode) or bool(inode[3] & 2) != inline or size != len(target):
            raise ValueError(f"Unexpected inode format for {path}")
        offset = 360 + struct.unpack_from("<H", inode, 360)[0]
        if inline:
            contents = inode[offset + 4:offset + 4 + size]
        else:
            block = struct.unpack_from("<I", inode, offset)[0]
            if not main <= block < len(raw) // BLOCK_BYTES:
                raise ValueError(f"Invalid target block for {path}")
            contents = raw[block * BLOCK_BYTES:block * BLOCK_BYTES + size]
        if contents != target:
            raise ValueError(f"Raw link target mismatch for {path}")
        print(f"{path}: inode {nid}, {size} bytes, {'inline' if inline else 'external block'}")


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
    (work / "vmlinuz-virt").write_bytes(kernel)

    matches = ("data.bin", "alias.bin", "sub/hard.bin", "rel", "chain", "sub/up",
               "dirlink/hard.bin", "sub/한글", "long", "selfdir/data.bin")
    digest = hashlib.sha256(CONTENT).hexdigest()
    hashes = "".join(f"{digest}  {name}\n" for name in matches).encode()
    initramfs(work / "write-initrd.gz",
              files | tool_files(tools) | {"payload": (stat.S_IFREG | 0o644, CONTENT)},
              SETUP + write_commands())
    initramfs(work / "verify-initrd.gz", files | {"fixture-hashes": (stat.S_IFREG | 0o644, hashes)},
              SETUP + MOUNT + verify_commands())
    image = work / f"{STEM}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    run_vm(runtime, work, image.name, "write-initrd.gz", work / "write.log", MARK_WRITE)
    with image.open("rb") as source:
        before = hashlib.file_digest(source, "sha256").hexdigest()
    read_log = run_vm(runtime, work, image.name, "verify-initrd.gz", work / "verify.log", MARK_READ, read_only=True)
    raw = image.read_bytes()
    if hashlib.sha256(raw).hexdigest() != before:
        raise ValueError("Raw image changed during read-only boot")
    verify_storage(raw, read_log)
    with image.open("rb") as source, (work / f"{STEM}.img.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as archive:
            shutil.copyfileobj(source, archive)
    print(f"PASS Linux 7.3.8 created and verified the fixture. Raw SHA-256 {before}")


if __name__ == "__main__":
    main()
