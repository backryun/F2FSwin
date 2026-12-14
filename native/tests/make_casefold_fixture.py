# SPDX-License-Identifier: GPL-3.0-only
"""Create and verify a 128 MiB Linux 7.3.8 F2FS casefold volume."""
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


STEM = "casefold-7.3.8"
LABEL = "F2FS-CASEFOLD"
MARK_WRITE = "LINUX 7.3.8 CASEFOLD WRITE COMPLETE"
MARK_READ = "LINUX 7.3.8 CASEFOLD READONLY COMPLETE"
FILES = {
    path: b"F2FS casefold 7.3.8: " + path.encode("utf-8") + b"\n"
    for path in (
        "folded/Straße.txt",
        "folded/CAFÉ.txt",
        "folded/한글.txt",
        "folded/ΟΣ.txt",
        "folded/𐐀.txt",
        "folded/join\u200der.txt",
        "folded/Å\u0323.txt",
        "folded/Nested/dot.txt",
        "plain/Base.txt",
        "plain/base.txt",
        "plain/control.txt",
        "plain/Straße.txt",
    )
}
ALIASES = {
    "folded/STRASSE.TXT": "folded/Straße.txt",
    "folded/cafe\u0301.txt": "folded/CAFÉ.txt",
    "folded/한글.txt": "folded/한글.txt",
    "folded/ος.txt": "folded/ΟΣ.txt",
    "folded/𐐨.txt": "folded/𐐀.txt",
    "folded/joiner.txt": "folded/join\u200der.txt",
    "folded/A\u0323\u030a.TXT": "folded/Å\u0323.txt",
    "folded/NESTED/DOT.TXT": "folded/Nested/dot.txt",
}
TARGETS = {"plain/tofold": "../folded/STRASSE.TXT", "folded/current": "NESTED/DOT.TXT"}
LINK_DESTINATIONS = {"plain/tofold": "folded/Straße.txt", "folded/current": "folded/Nested/dot.txt"}
LINUX_MISSING = ("plain/BASE.txt", "plain/STRASSE.TXT")


def write_commands():
    commands = [
        f"/usr/sbin/mkfs.f2fs -f -t 0 -l {LABEL} "
        "-O extra_attr,inode_checksum,sb_checksum,inode_crtime,flexible_inline_xattr,casefold "
        "-C utf8 /dev/vda",
        "$bb mount -t f2fs -o rw,inline_dentry /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "$bb mkdir folded plain",
        "$f2io setflags casefold folded",
        "cd /",
        "$bb umount /mnt/f2fs",
        "$bb mount -t f2fs -o rw,noinline_dentry /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "$bb mkdir folded/Nested",
    ]
    for index, path in enumerate(FILES):
        commands.append(f"$bb cp /casefold-payload/{index} {quote(path)}")
    for path, target in TARGETS.items():
        commands.append(f"$bb ln -s {quote(target)} {quote(path)}")
    commands.extend(("cd /", "$bb umount /mnt/f2fs", "$bb sync",
                     f"$bb echo '{MARK_WRITE}'", "$bb poweroff -f"))
    return "\n".join(commands) + "\n"


def verify_commands():
    commands = [
        "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "$bb grep '/mnt/f2fs ' /proc/mounts",
        "$bb sha256sum -c /fixture-hashes",
    ]
    for path in ("folded", "folded/Nested"):
        commands.append(f'$f2io getflags {quote(path)} | $bb grep -E "flags=casefold"')
    for path in (".", "plain"):
        commands.extend((f"flags=$($f2io getflags {quote(path)})",
                         'printf "%s\\n" "$flags"',
                         'case "$flags" in *casefold*) exit 1 ;; esac'))
    for path in ("folded", "folded/Nested", "plain"):
        commands.append(f"$bb stat -c 'name=%n inode=%i' {quote(path)}")
    for alias, stored in ALIASES.items():
        commands.append(f'test "$($bb stat -c %i {quote(alias)})" = "$($bb stat -c %i {quote(stored)})"')
    for path, target in TARGETS.items():
        commands.append(f'test "$($bb readlink {quote(path)})" = {quote(target)}')
    for path in LINUX_MISSING:
        commands.append(f"test ! -e {quote(path)}")
    commands += [
        "$bb find folded plain -type f | $bb sort > /actual-names",
        "$bb sort /fixture-names > /expected-names",
        "$bb cmp /actual-names /expected-names",
        "cd /",
        "$bb umount /mnt/f2fs",
        f"$bb echo '{MARK_READ}'",
        "$bb poweroff -f",
    ]
    return "\n".join(commands) + "\n"


def verify_layout(raw, read_log):
    """Verify the superblock encoding and both directory layouts in the raw image."""
    sb = 1024
    feature, = struct.unpack_from("<I", raw, sb + 2180)
    encoding, flags = struct.unpack_from("<HH", raw, sb + 2758)
    if not feature & 0x1000 or (encoding, flags) != (1, 0):
        raise ValueError(f"Unexpected F2FS encoding {encoding}, flags {flags}, feature {feature:#x}")
    nodes = active_nodes(raw)
    main, = struct.unpack_from("<I", raw, sb + 92)
    for path, folded, inline in (("folded", True, True), ("folded/Nested", True, False),
                                 ("plain", False, True)):
        match = re.search(rf"^name={re.escape(path)} inode=(\d+)$", read_log, re.MULTILINE)
        if not match:
            raise ValueError(f"Missing Linux inode number for {path}")
        ino = int(match[1])
        owner, block = nodes[ino]
        if owner != ino or not main <= block < len(raw) // BLOCK_BYTES:
            raise ValueError(f"Invalid inode block for {path}")
        inode = memoryview(raw)[block * BLOCK_BYTES:(block + 1) * BLOCK_BYTES]
        mode, = struct.unpack_from("<H", inode)
        inode_flags, = struct.unpack_from("<I", inode, 80)
        if not stat.S_ISDIR(mode) or bool(inode_flags & 0x40000000) != folded or bool(inode[3] & 4) != inline:
            raise ValueError(f"Unexpected directory flags for {path}: {inode_flags:#x}, inline={inode[3]:#x}")
        print(f"{path}: inode {ino}, casefold={folded}, inline dentry={inline}")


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
    files.update(tool_files(tools))
    (work / "vmlinuz-virt").write_bytes(kernel)

    payloads = {f"casefold-payload/{i}": (stat.S_IFREG | 0o644, data) for i, data in enumerate(FILES.values())}
    expected = {**{path: path for path in FILES}, **ALIASES, **LINK_DESTINATIONS}
    hashes = "".join(f"{hashlib.sha256(FILES[stored]).hexdigest()}  {path}\n"
                     for path, stored in expected.items()).encode("utf-8")
    names = "".join(f"{path}\n" for path in FILES).encode("utf-8")
    initramfs(work / "write-initrd.gz", files | payloads, SETUP + write_commands())
    initramfs(work / "verify-initrd.gz", files | {
        "fixture-hashes": (stat.S_IFREG | 0o644, hashes),
        "fixture-names": (stat.S_IFREG | 0o644, names),
    }, SETUP + verify_commands())
    image = work / f"{STEM}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    run_vm(runtime, work, image.name, "write-initrd.gz", work / "write.log", MARK_WRITE)
    with image.open("rb") as source:
        before = hashlib.file_digest(source, "sha256").hexdigest()
    log = run_vm(runtime, work, image.name, "verify-initrd.gz", work / "verify.log", MARK_READ, read_only=True)
    raw = image.read_bytes()
    if hashlib.sha256(raw).hexdigest() != before:
        raise ValueError("Image changed during the read-only verification boot")
    verify_layout(raw, log)
    with image.open("rb") as source, (work / f"{STEM}.img.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as archive:
            shutil.copyfileobj(source, archive)
    (work / "fixture-hashes.txt").write_bytes(hashes)
    print(f"PASS Linux 7.3.8 verified {len(expected)} file opens and unchanged image SHA-256 {before}")


if __name__ == "__main__":
    main()
