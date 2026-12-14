# SPDX-License-Identifier: GPL-3.0-only
"""Create and verify a 128 MiB Linux 7.3.8 F2FS extended attribute volume."""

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
import tarfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from make_cluster_fixture import BLOCK_BYTES, active_nodes, run_vm
from make_lz4_fixture import IMAGE_BYTES, SETUP, initramfs, kernel_files, tool_files


STEM = "xattr-7.3.8"
LABEL = "F2FS-XATTR"
MARK_WRITE = "LINUX 7.3.8 XATTR WRITE COMPLETE"
MARK_READ = "LINUX 7.3.8 XATTR READONLY COMPLETE"
FILES = {
    name: f"F2FS xattr 7.3.8: {name}\n".encode("ascii")
    for name in ("inline.txt", "mixed.txt", "plain.txt", "external.txt")
}
ATTRIBUTES = {
    "inline.txt": {
        "user.note": b"inline note",
        "user.empty": b"",
        "user.binary": b"A\x00\xff\x7f",
        "trusted.note": b"trusted note",
    },
    "mixed.txt": {
        "user.tiny": b"first",
        "user.span": bytes((37 * i + 11) & 255 for i in range(3072)),
        "user.tail": b"after external value",
        "user.Case": b"uppercase",
        "user.case": b"lowercase",
        "user." + "n" * 250: b"long name",
        "user." + "m" * 249: b"long visible",
    },
    "plain.txt": {},
    "external.txt": {"user.note": b"external note"},
    "folder": {"user.note": b"directory note"},
}
ATTR_APKS = {
    "attr-2.5.2-r2.apk": (
        "f5a727d9acd2044c278304888f73f1077ac57dccca976eacc4bae7148b8927b7",
        ("usr/bin/setfattr", "usr/bin/getfattr"),
    ),
    "libattr-2.5.2-r2.apk": (
        "611668a7bbe3976ba41f9fe657ff12f1ae12695924a706e872affd226fa74d4b",
        ("usr/lib/libattr.so.1", "usr/lib/libattr.so.1.1.2502"),
    ),
}


def attr_tools(packages):
    files = {}
    for package, (expected_hash, entries) in ATTR_APKS.items():
        path = packages / package
        with path.open("rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() != expected_hash:
                raise ValueError(f"Unexpected SHA-256 of {package}")
        with tarfile.open(path, "r:gz", ignore_zeros=True) as archive:
            for name in entries:
                member = archive.getmember(name)
                if member.isfile():
                    with archive.extractfile(member) as stream:
                        files[name] = (stat.S_IFREG | member.mode, stream.read())
                elif member.issym():
                    files[name] = (stat.S_IFLNK | member.mode, member.linkname.encode("ascii"))
                else:
                    raise ValueError(f"Unexpected archive member {name}")
    return files


def write_commands():
    commands = [
        f"/usr/sbin/mkfs.f2fs -f -t 0 -l {LABEL} "
        "-O extra_attr,inode_checksum,sb_checksum,inode_crtime,flexible_inline_xattr /dev/vda",
        "$bb mount -t f2fs -o rw,inline_xattr,inline_xattr_size=50 /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "$bb mkdir folder",
    ]
    for path, attributes in ATTRIBUTES.items():
        if path == "external.txt":
            commands += ["cd /",
                         "$bb umount /mnt/f2fs",
                         "$bb mount -t f2fs -o rw,noinline_xattr /dev/vda /mnt/f2fs",
                         "cd /mnt/f2fs"]
        if path in FILES:
            commands.append(f"$bb cp /payload/{path} {path}")
        for name, value in attributes.items():
            encoded = "0x" + value.hex() if value else "''"
            commands.append(f"/usr/bin/setfattr -n {quote(name)} -v {encoded} {quote(path)}")
    commands += ["cd /", "$bb umount /mnt/f2fs", "$bb sync",
                 f"$bb echo '{MARK_WRITE}'", "$bb poweroff -f"]
    return "\n".join(commands) + "\n"


def verify_commands():
    commands = [
        'test "$($bb cat /sys/class/block/vda/ro)" = 1',
        "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs",
        "cd /mnt/f2fs",
        "$bb grep '^/dev/vda /mnt/f2fs f2fs ro[, ]' /proc/mounts",
        "$bb sha256sum -c /fixture-hashes",
    ]
    for path, attributes in ATTRIBUTES.items():
        commands += [
            f"$bb stat -c 'name=%n inode=%i' {path}",
            f"/usr/bin/getfattr -m - {path} > /attr-list",
            r"$bb sed '/^#/d;/^$/d' /attr-list > /attr-names",
            "$bb sort /attr-names > /attr-sorted",
            f"$bb cmp /attr-sorted /names/{path}",
        ]
        for name, value in attributes.items():
            digest = hashlib.sha256(value).hexdigest()
            commands += [
                f"/usr/bin/getfattr --only-values -n {quote(name)} {path} > /attr-value",
                f"printf '%s\\n' '{digest}  /attr-value' > /attr-hash",
                "$bb sha256sum -c /attr-hash",
                f"printf '%s\\n' {quote(path + ' ' + name + ' ' + digest)}",
            ]
    commands += ["cd /", "$bb umount /mnt/f2fs",
                 f"$bb echo '{MARK_READ}'", "$bb poweroff -f"]
    return "\n".join(commands) + "\n"


def verify_layout(raw, log):
    """Check the raw split and record ordering using the Linux inode numbers."""
    nodes = active_nodes(raw)
    main, = struct.unpack_from("<I", raw, 1024 + 92)
    counts = {"inline.txt": (200, False), "mixed.txt": (200, True),
              "plain.txt": (200, False), "external.txt": (0, True),
              "folder": (200, False)}

    def page(nid, owner):
        nat_owner, block = nodes[nid]
        if nat_owner != owner or not main <= block < len(raw) // BLOCK_BYTES:
            raise ValueError(f"Unexpected NAT entry for NID {nid}")
        start = block * BLOCK_BYTES
        result = raw[start:start + BLOCK_BYTES]
        if struct.unpack_from("<II", result, 4072) != (nid, owner):
            raise ValueError(f"Unexpected node footer for NID {nid}")
        return result

    for path, expected in ATTRIBUTES.items():
        match = re.search(rf"^name={re.escape(path)} inode=(\d+)$", log, re.MULTILINE)
        if match is None:
            raise ValueError(f"Missing Linux inode number for {path}")
        ino = int(match[1])
        inode = page(ino, ino)
        if inode[3] & 1:
            inline_size = struct.unpack_from("<H", inode, 362)[0] * 4
        else:
            inline_size = 0
        xnid, = struct.unpack_from("<I", inode, 76)
        if (inline_size, bool(xnid)) != counts[path]:
            raise ValueError(f"Unexpected xattr storage for {path}: {inline_size} inline, NID {xnid}")
        print(f"{path}: inode {ino}, inline xattr bytes {inline_size}, external NID {xnid}")
        data = inode[4052 - inline_size:4052]
        if xnid:
            external = page(xnid, ino)
            if struct.unpack_from("<I", external, 4080)[0] >> 3 != 0x1fffffff:
                raise ValueError(f"Wrong xattr node offset for NID {xnid}")
            data += external[:4072]
        if not expected:
            if any(data):
                raise ValueError(f"Expected empty inline space for {path}")
            continue
        if struct.unpack_from("<II", data) != (0xf2f52011, 1):
            raise ValueError(f"Missing xattr header for {path}")
        start = 24
        for name, value in expected.items():
            namespace, suffix = name.split(".", 1)
            suffix = suffix.encode("ascii")
            index, length, size = struct.unpack_from("<BBH", data, start)
            if (index, length, size) != ({"user": 1, "trusted": 4}[namespace], len(suffix), len(value)):
                raise ValueError(f"Wrong raw xattr entry fields for {path} {name}")
            offset = start + 4 + length
            if data[start + 4:offset] != suffix or data[offset:offset + size] != value:
                raise ValueError(f"Wrong raw xattr bytes for {path} {name}")
            if name == "user.span" and not offset < inline_size < offset + size:
                raise ValueError("Expected a value across the inline and external boundary")
            if name == "user.tail" and start < inline_size:
                raise ValueError("Expected a record entirely after the inline boundary")
            start = (offset + size + 3) & ~3
        if data[start:start + 4] != b"\0" * 4:
            raise ValueError(f"Missing xattr end marker for {path}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--attr-tools", type=Path, required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    tools = args.tools.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    files.update(tool_files(tools))
    files.update(attr_tools(args.attr_tools.resolve(strict=True)))
    (work / "vmlinuz-virt").write_bytes(kernel)

    mode = stat.S_IFREG | 0o644
    payloads = {f"payload/{path}": (mode, value) for path, value in FILES.items()}
    hashes = "".join(f"{hashlib.sha256(value).hexdigest()}  {path}\n" for path, value in FILES.items())
    names = {f"names/{path}": (mode, "".join(f"{name}\n" for name in sorted(entries)).encode("ascii"))
             for path, entries in ATTRIBUTES.items()}
    initramfs(work / "write-initrd.gz", files | payloads, SETUP + write_commands())
    initramfs(work / "verify-initrd.gz", files | names | {"fixture-hashes": (mode, hashes.encode("ascii"))},
              SETUP + "export LC_ALL=C\n" + verify_commands())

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
    (work / "fixture-hashes.txt").write_text(hashes, encoding="ascii", newline="\n")
    for path, attrs in ATTRIBUTES.items():
        for name, value in attrs.items():
            print(f"{hashlib.sha256(value).hexdigest()}  {path} {name}")
    count = sum(len(entries) for entries in ATTRIBUTES.values())
    print(f"PASS Linux 7.3.8 verified {len(FILES)} files, {count} xattrs and unchanged image SHA-256 {before}")


if __name__ == "__main__":
    main()
