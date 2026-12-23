# SPDX-License-Identifier: GPL-3.0-only
"""Create a Linux 7.3.8 volume with names that Windows cannot represent.

Use the QEMU runtime and Alpine packages accepted by make_lz4_fixture.py.
"""

import argparse
import gzip
import hashlib
from pathlib import Path
import re
import shutil
import stat
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import BLOCK_BYTES, active_nodes, run_vm
from make_lz4_fixture import IMAGE_BYTES, SETUP, initramfs, kernel_files, tool_files

STEM = "names-7.3.8"
LABEL = "F2FS-NAMES"
MANY = 2000
FOLDED_MANY = 600
MARK_WRITE = "NAMES-WRITTEN"
MARK_READ = "NAMES-VERIFIED"

# Raw names in the directory odd. Each file holds its own name and a newline.
FILES = (
    b"12:30:00.log", b"why?.txt", b"a<b>c|d.txt", b'say "hi".txt', b"star*.txt", b"back\\slash.txt",
    b"tab\there.txt", b"line\nbreak.txt", b"\x01\x1f.txt",
    b"dot.", b"dots...", b"space ", b"con", b"CON", b"nul.txt", b"com1.log", b"aux.tar.gz",
    "가격: 5000원?.txt".encode(), "가격.txt".encode("euc-kr"), b"half\xf0\x9f", b"\xff",
    "🙂:🙂".encode(), b"same:name", "same\uf03aname".encode(), b"Case:a", b"case:A", b"plain.txt",
    b":" * 255, "한".encode() * 84 + b"::?",
)
FOLDED = ("CAFÉ: Menu?.txt".encode(), "Straße*.txt".encode(), "Über: 한글.txt".encode(), b"RAW\xff.txt")
FOLD_ALIASES = {"cafe\u0301: menu?.TXT".encode(): FOLDED[0], b"STRASSE*.txt": FOLDED[1]}
LINKS = {
    b"to-colon": b"odd/12:30:00.log",
    b"to-dir": b"odd/sub:dir./",
    b"back:link": b"/odd/sub:dir./in?ner",
    b"win-path": b"C:\\Windows\\win.ini",
}


def shell(raw):
    """Quote raw bytes for BusyBox ash without depending on its locale."""
    return "$'" + "".join(f"\\x{value:02x}" for value in raw) + "'"


def contents(raw):
    return raw + b"\n"


def files():
    """Return every file as (path parts, contents), except the numbered ones."""
    rows = [((b"odd", name), contents(name)) for name in FILES]
    rows.append(((b"odd", b"sub:dir.", b"in?ner"), b"inner\n"))
    rows += [((b"folded", name), contents(name)) for name in FOLDED]
    return rows


def path_of(parts):
    # The ./ prefix keeps every name from looking like an option.
    return "./" + "/".join(shell(part) for part in parts)


def write_commands():
    commands = [
        f"/usr/sbin/mkfs.f2fs -f -t 0 -l {LABEL} "
        "-O extra_attr,inode_checksum,sb_checksum,casefold -C utf8 /dev/vda",
        "$bb mount -t f2fs -o rw,inline_data,inline_dentry /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "$bb mkdir odd many folded " + path_of((b"odd", b"sub:dir.")),
        "$f2io setflags casefold folded",
    ]
    for index, (parts, _) in enumerate(files()):
        commands.append(f"$bb cp /payload/{index} {path_of(parts)}")
    # Two names of one file in different directories, both unrepresentable.
    commands.append(f"$bb ln {path_of((b'odd', b'12:30:00.log'))} {path_of((b'many', b'hard?link'))}")
    for link, target in LINKS.items():
        commands.append(f"$bb ln -s {shell(target)} {path_of((link,))}")
    commands += [
        "i=0",
        f'while test "$i" -lt {MANY}; do',
        '    echo "$i" >"many/2026-12-23 12:$i.log"',
        "    i=$((i+1))",
        "done",
        "i=0",
        f'while test "$i" -lt {FOLDED_MANY}; do',
        '    echo "$i" >"folded/Straße 12:$i?.log"',
        "    i=$((i+1))",
        "done",
        "cd /", "$bb umount /mnt/f2fs", "$bb sync", f"echo {MARK_WRITE}", "$bb poweroff -f",
    ]
    return "\n".join(commands) + "\n"


def verify_commands():
    commands = [
        "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
    ]
    for index, (parts, _) in enumerate(files()):
        commands.append(f"$bb cmp /payload/{index} {path_of(parts)}")
    for alias, name in FOLD_ALIASES.items():
        commands.append(f'test "$($bb stat -c %i {path_of((b"folded", alias))})" = '
                        f'"$($bb stat -c %i {path_of((b"folded", name))})"')
    # The link names and targets contain no newline, so readlink is exact.
    for link, target in LINKS.items():
        commands.append(f'test "$($bb readlink {path_of((link,))})" = {shell(target)}')
    hard = path_of((b"many", b"hard?link"))
    commands += [
        f'test "$($bb stat -c %i:%h {hard})" = "$($bb stat -c %i:2 {path_of((b"odd", b"12:30:00.log"))})"',
        f'test "$($bb find odd -mindepth 1 -maxdepth 1 -print0 | $bb tr -dc "\\000" | $bb wc -c)" -eq {len(FILES) + 1}',
        f'test "$($bb ls -1 many | $bb wc -l)" -eq {MANY + 1}',
        f'test "$($bb ls -1 folded | $bb wc -l)" -eq {FOLDED_MANY + len(FOLDED)}',
        "$bb stat -c 'name=%n inode=%i' odd many folded",
        "i=0",
        f'while test "$i" -lt {MANY}; do',
        '    read contents < "many/2026-12-23 12:$i.log"',
        '    test "$contents" = "$i"',
        "    i=$((i+1))",
        "done",
        "i=0",
        f'while test "$i" -lt {FOLDED_MANY}; do',
        '    read contents < "folded/STRASSE 12:$i?.LOG"',
        '    test "$contents" = "$i"',
        "    i=$((i+1))",
        "done",
        "cd /", "$bb umount /mnt/f2fs", f"echo {MARK_READ}", "$bb poweroff -f",
    ]
    return "\n".join(commands) + "\n"


def verify_layout(raw, log):
    """The numbered directories must use hashed blocks and only folded may have +F."""
    nodes = active_nodes(raw)
    for path, folded, inline in (("odd", False, None), ("many", False, False), ("folded", True, False)):
        ino = int(re.search(rf"^name={path} inode=(\d+)$", log, re.MULTILINE)[1])
        owner, block = nodes[ino]
        inode = raw[block * BLOCK_BYTES:(block + 1) * BLOCK_BYTES]
        size, = struct.unpack_from("<Q", inode, 16)
        flags, = struct.unpack_from("<I", inode, 80)
        if owner != ino or bool(flags & 0x40000000) != folded or (inline is not None and bool(inode[3] & 4) != inline):
            raise ValueError(f"Unexpected layout for {path}")
        print(f"{path}: inode {ino}, {size} bytes, casefold={folded}, inline dentry={bool(inode[3] & 4)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, base = kernel_files(runtime)
    base |= tool_files(args.tools.resolve(strict=True))
    base |= {f"payload/{index}": (stat.S_IFREG | 0o644, data) for index, (_, data) in enumerate(files())}
    (work / "vmlinuz-virt").write_bytes(kernel)
    initramfs(work / "write.gz", base, SETUP + write_commands())
    initramfs(work / "verify.gz", base, SETUP + verify_commands())
    image = work / f"{STEM}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    run_vm(runtime, work, image.name, "write.gz", work / "write.log", MARK_WRITE)
    before = hashlib.sha256(image.read_bytes()).hexdigest()
    log = run_vm(runtime, work, image.name, "verify.gz", work / "verify.log", MARK_READ, read_only=True)
    raw = image.read_bytes()
    if hashlib.sha256(raw).hexdigest() != before:
        raise ValueError("Read-only verification changed the image")
    verify_layout(raw, log)
    archive = work / f"{STEM}.img.gz"
    with image.open("rb") as source, archive.open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as stream:
            shutil.copyfileobj(source, stream)
    print(f"PASS Linux 7.3.8, {len(files())} odd names, {MANY + FOLDED_MANY} numbered names, {len(LINKS)} symbolic links and a hard link")
    print(before, image.name)
    print(hashlib.sha256(archive.read_bytes()).hexdigest(), archive.name)


if __name__ == "__main__":
    main()
