# SPDX-License-Identifier: GPL-3.0-only
"""Build and independently remount a 128 MiB Linux 7.3.8 LZ4 F2FS fixture.

Supply the existing Alpine kernel/BusyBox APKs and QEMU via --runtime. The
--tools directory contains the Alpine v3.23 x86_64 APKs listed in TOOL_APKS.
A runtime with a bzImage of Linux 7.4 replaces the Alpine kernel here and in
the other x86_64 generators. See tests/fixtures/linux-7.4.txt.
The working directory must be new. Outputs are placed there.
"""
import argparse
import gzip
import hashlib
import io
import json
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tarfile


RELEASE = "7.3.8-0-virt"
CLUSTER = 16384
IMAGE_BYTES = 128 * 1024**2
TOOL_APKS = (
    "f2fs-tools-1.16.0-r4.apk",
    "f2fs-tools-libs-1.16.0-r4.apk",
    "libblkid-2.41.6-r1.apk",
    "libeconf-0.8.3-r0.apk",
    "libuuid-2.41.6-r1.apk",
    "musl-1.2.5-r24.apk",
)
MARK_WRITE = "LINUX 7.3.8 LZ4 WRITE COMPLETE"
MARK_READ = "LINUX 7.3.8 LZ4 READONLY COMPLETE"

SETUP = """#!/bin/busybox.static sh
set -eu
bb=/bin/busybox.static
f2io=/usr/sbin/f2fs_io
case "$($bb uname -r)" in 7.3.8-0-virt|7.4.0) ;; *) exit 1 ;; esac
$bb uname -a
$bb mount -t proc proc /proc
$bb mount -t sysfs sysfs /sys
$bb mount -t devtmpfs devtmpfs /dev
if test -d /lib/modules; then
    $bb modprobe virtio_blk
    $bb modprobe f2fs
fi
test "$($bb cat /sys/class/block/vda/size)" = 262144
test ! -e /dev/vdb
$bb mkdir -p /mnt/f2fs
"""

CHECK = """
cd /mnt/f2fs
$bb grep '/mnt/f2fs ' /proc/mounts
$bb sha256sum -c /fixture-hashes
for file in mixed.lz4 deep.lz4 unchecked.lz4; do
    $bb stat -c 'inode=%i size=%s blocks=%b name=%n' "$file"
    option=$($f2io get_coption "$file")
    printf '%s\\n' "$option"
    printf '%s\\n' "$option" | $bb grep -Eq '^compression algorithm: *1$'
    printf '%s\\n' "$option" | $bb grep -Eq '^compression cluster log size: *2$'
    count=$($f2io get_cblocks "$file")
    printf '%s saved blocks: %s\\n' "$file" "$count"
    test "$count" -gt 0
done
cd /
$bb umount /mnt/f2fs
"""

WRITE = """set -x
/usr/sbin/mkfs.f2fs -f -t 0 -l F2FS-LZ4 -O extra_attr,inode_checksum,sb_checksum,inode_crtime,flexible_inline_xattr,compression /dev/vda
$bb mount -t f2fs -o rw,compress_algorithm=lz4,compress_log_size=2,compress_extension=lz4,compress_chksum /dev/vda /mnt/f2fs
$bb cp /payload/mixed.lz4 /payload/deep.lz4 /payload/tiny.txt /mnt/f2fs/
$bb sync
$bb umount /mnt/f2fs
$bb mount -t f2fs -o rw,compress_algorithm=lz4,compress_log_size=2,compress_extension=lz4 /dev/vda /mnt/f2fs
$bb cp /payload/unchecked.lz4 /mnt/f2fs/
$bb sync
$bb umount /mnt/f2fs
$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs
set +x
""" + CHECK + f"$bb sync\n$bb echo '{MARK_WRITE}'\n$bb poweroff -f\n"

VERIFY = "$bb mount -t f2fs -o ro,norecovery /dev/vda /mnt/f2fs\n" + CHECK + (
    f"$bb echo '{MARK_READ}'\n$bb poweroff -f\n"
)


def patterned(tag, entropy_bytes=0):
    prefix = hashlib.shake_256(tag).digest(entropy_bytes)
    motif = b"F2FS LZ4 " + tag + bytes(range(97))
    return prefix + (motif * (1 + CLUSTER // len(motif)))[:CLUSTER - len(prefix)]


def fixture_files():
    return {
        "mixed.lz4": (
            patterned(b"one")
            + hashlib.shake_256(b"incompressible").digest(CLUSTER)
            + patterned(b"two", 6021)
            + patterned(b"three", 9133)
            + patterned(b"tail")[:803]
        ),
        "deep.lz4": b"".join(patterned(f"cluster {i:04d}".encode()) for i in range(13 * 64)),
        "unchecked.lz4": patterned(b"without checksum"),
        "tiny.txt": b"Small uncompressed F2FS file.\n",
    }


def archive_data(archive, path):
    with archive.extractfile(path) as stream:
        return stream.read()


def busybox_file(runtime):
    with tarfile.open(runtime / "busybox-static.apk", "r:gz", ignore_zeros=True) as apk:
        return {"bin/busybox.static": (stat.S_IFREG | 0o755, archive_data(apk, "bin/busybox.static"))}


def linux_version(runtime):
    return "7.4" if (runtime / "bzImage").is_file() else "7.3.8"


def kernel_files(runtime):
    if linux_version(runtime) == "7.4":  # F2FS and virtio are built in.
        return (runtime / "bzImage").read_bytes(), busybox_file(runtime)
    prefix = f"lib/modules/{RELEASE}/"
    with tarfile.open(runtime / "linux-virt-7.3.8-r0.apk", "r:gz", ignore_zeros=True) as apk:
        kernel = archive_data(apk, "boot/vmlinuz-virt")
        catalog = archive_data(apk, prefix + "modules.dep").decode()
        deps = dict(tuple(part.strip() for part in line.split(":", 1))
                    for line in catalog.splitlines() if ":" in line)
        wanted = {module for module in deps if module.endswith(("/virtio_blk.ko.gz", "/f2fs.ko.gz"))}
        if len(wanted) != 2:
            raise ValueError("Expected virtio_blk and f2fs modules for Linux 7.3.8")
        pending = list(wanted)
        while pending:
            for dependency in deps[pending.pop()].split():
                if dependency not in wanted:
                    pending.append(dependency)
                    wanted.add(dependency)
        # Give BusyBox uncompressed modules. The minimal loader may try the
        # compressed bytes as ELF before retrying a .ko.gz module.
        files = {}
        for path in sorted(wanted):
            data = archive_data(apk, prefix + path)
            if path.endswith(".ko.gz"):
                data = gzip.decompress(data)
            if not data.startswith(b"\x7fELF"):
                raise ValueError(f"Unexpected module format for {path}")
            files[prefix + path.removesuffix(".gz")] = (stat.S_IFREG | 0o644, data)
        for path in ("modules.builtin", "modules.alias", "modules.softdep"):
            files[prefix + path] = (stat.S_IFREG | 0o644, archive_data(apk, prefix + path))
        catalog = "".join(f"{path}: {deps[path]}\n" for path in sorted(wanted)).replace(".ko.gz", ".ko")
        files[prefix + "modules.dep"] = (stat.S_IFREG | 0o644, catalog.encode())
    return kernel, files | busybox_file(runtime)


def tool_files(tools):
    files = {}
    selected = {"usr/sbin/mkfs.f2fs", "usr/sbin/f2fs_io"}
    for package in TOOL_APKS:
        with tarfile.open(tools / package, "r:gz", ignore_zeros=True) as apk:
            for member in apk:
                if not (member.name.startswith(("lib/", "usr/lib/")) or member.name in selected):
                    continue
                if member.isfile() or member.islnk():
                    files[member.name] = (stat.S_IFREG | member.mode, archive_data(apk, member.name))
                elif member.issym():
                    files[member.name] = (stat.S_IFLNK | member.mode, member.linkname.encode())
    if not selected <= files.keys():
        raise ValueError("Missing Alpine f2fs-tools binaries")
    return files


def record(cpio, ino, name, mode, data=b"", links=1):
    path = name.encode() + b"\0"
    fields = (ino, mode, 0, 0, links, 1700000000, len(data), 0, 0, 0, 0, len(path), 0)
    cpio.write(("070701" + "".join(f"{value:08x}" for value in fields)).encode("ascii"))
    cpio.write(path)
    cpio.write(b"\0" * (-cpio.tell() % 4))
    cpio.write(data)
    cpio.write(b"\0" * (-cpio.tell() % 4))


def initramfs(path, files, script):
    files = files | {"init": (stat.S_IFREG | 0o755, script.encode())}
    folders = {"proc", "sys", "dev"}
    folders.update(parent.as_posix() for name in files for parent in Path(name).parents if parent.as_posix() != ".")
    with io.BytesIO() as cpio:
        for ino, folder in enumerate(sorted(folders, key=lambda p: (p.count("/"), p)), 1):
            record(cpio, ino, folder, stat.S_IFDIR | 0o755, links=2)
        for ino, (name, (mode, data)) in enumerate(sorted(files.items()), 1 + len(folders)):
            record(cpio, ino, name, mode, data)
        record(cpio, 0, "TRAILER!!!", 0)
        path.write_bytes(gzip.compress(cpio.getvalue(), mtime=0))


def run_vm(runtime, work, overlay, log_path, marker, read_only=False):
    qemu = runtime / "qemu"
    drive = "file=lz4-7.3.8.img,format=raw,if=virtio"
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
        subprocess.run(options, cwd=work, stdout=log, stderr=subprocess.STDOUT, timeout=100, check=True)
    log = log_path.read_bytes().replace(b"\r", b"").decode("utf-8", errors="replace")
    if marker not in log.splitlines():
        raise RuntimeError(f"QEMU did not reach {marker}. See {log_path}.")
    return log


def describe_layout(image, expected):
    """Inspect regular inodes of this tiny fixture independently of the driver."""
    block_bytes = 4096
    block_count = len(image) // block_bytes
    main = struct.unpack_from("<I", image, 1024 + 92)[0]
    compressed_counts = {"mixed.lz4": 6, "deep.lz4": 2496, "unchecked.lz4": 3}
    # Fresh, tiny fixture: all file NIDs fit in NAT page zero. Old versions
    # can survive in the main area. Consult the active NAT plus its journal
    # rather than guessing which inode matches the final name and size.
    first, _, nat = struct.unpack_from("<III", image, 1024 + 76)
    cp = max((first, first + 512), key=lambda n: struct.unpack_from("<Q", image, n * block_bytes)[0])
    head = cp * block_bytes
    flags, count, summary = struct.unpack_from("<III", image, head + 132)
    if not flags & 1 or flags & 0x400 or struct.unpack_from("<I", image, 1024 + 1664)[0]:
        raise ValueError("Expected a clean small-volume checkpoint")
    tail = head + (count - 1) * block_bytes
    if not 1 < count < 512 or image[head:head + 8] != image[tail:tail + 8]:
        raise ValueError("Incomplete checkpoint")
    sit_bytes = struct.unpack_from("<I", image, head + 156)[0]
    if image[head + 192 + sit_bytes] & 0x80:
        nat += 512
    active = {i: struct.unpack_from("<I", image, nat * block_bytes + i * 9 + 5)[0]
              for i in range(4, block_bytes // 9)}
    journal = (cp + summary) * block_bytes + (0 if flags & 4 else 512 * 7)
    records = struct.unpack_from("<H", image, journal)[0]
    if records > 38:
        raise ValueError("Invalid NAT journal length")
    for i in range(records):
        nid, _, address = struct.unpack_from("<IxII", image, journal + 2 + 13 * i)
        if nid in active:
            active[nid] = address
    found = {}
    for expected_nid, number in active.items():
        if not main <= number < block_count:
            continue
        page = memoryview(image)[number * block_bytes:(number + 1) * block_bytes]
        nid, ino, footer_flags = struct.unpack_from("<III", page, 4072)
        if nid != expected_nid or nid != ino or footer_flags >> 3:
            continue
        if struct.unpack_from("<H", page)[0] & 0xf000 != stat.S_IFREG:
            continue
        size = struct.unpack_from("<Q", page, 16)[0]
        name_size = struct.unpack_from("<I", page, 88)[0]
        if not 1 <= name_size <= 255:
            continue
        name = bytes(page[92:92 + name_size]).decode("ascii", errors="replace")
        if name not in expected or size != expected[name]["size"]:
            continue
        saved, codec, log_size, flags = struct.unpack_from("<QBBH", page, 384)
        if saved != compressed_counts.get(name, 0):
            continue
        if name in compressed_counts:
            if (codec, log_size, flags) != (1, 2, int(name != "unchecked.lz4")):
                raise ValueError(f"Wrong raw codec, cluster size or flags for {name}")
        if name in found:
            raise ValueError(f"Ambiguous raw fixture inode for {name}")
        found[name] = (number, page)
    if found.keys() != expected.keys():
        raise ValueError("Could not find all finalized raw fixture inodes")

    mixed_block, mixed = found["mixed.lz4"]
    extra = struct.unpack_from("<H", mixed, 360)[0]
    lines = ["Raw inode cross-check (4 KiB physical blocks)"]
    for cluster, payload_blocks in enumerate((1, 0, 2, 3, 0)):
        addresses = struct.unpack_from("<4I", mixed, 360 + extra + 16 * cluster)
        if not payload_blocks:
            live_count = 4 if cluster == 1 else 1
            if (not all(main <= address < block_count for address in addresses[:live_count])
                    or any(addresses[live_count:])):
                raise ValueError(f"Unexpected uncompressed cluster {cluster}")
            lines.append(f"mixed.lz4 inode block {mixed_block} cluster {cluster}: raw {addresses[:live_count]}")
            continue
        payload = addresses[1:1 + payload_blocks]
        if (addresses[0] != 0xfffffffe or not all(main <= address < block_count for address in payload)
                or any(address != 0xffffffff for address in addresses[1 + payload_blocks:])):
            raise ValueError(f"Unexpected compressed cluster {cluster}")
        length, crc = struct.unpack_from("<II", image, payload[0] * block_bytes)
        if not (payload_blocks - 1) * block_bytes < length + 24 <= payload_blocks * block_bytes:
            raise ValueError(f"Payload size does not match blocks in cluster {cluster}")
        lines.append(f"mixed.lz4 inode block {mixed_block} cluster {cluster}: "
                     f"LZ4 {payload}, {length} compressed bytes, checksum {crc:08x}")

    deep_block, deep = found["deep.lz4"]
    nids = struct.unpack_from("<5I", deep, 4052)
    if not all(nids[:3]) or any(nids[3:]):
        raise ValueError("13 MiB fixture must reach the first indirect node")
    lines.append(f"deep.lz4 inode block {deep_block}: direct NIDs {nids[:2]}, first indirect NID {nids[2]}")
    lines.append(f"unchecked.lz4 inode block {found['unchecked.lz4'][0]}: zero compression flags")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", required=True, type=Path)
    parser.add_argument("--tools", required=True, type=Path)
    parser.add_argument("--workdir", required=True, type=Path)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    tools = args.tools.resolve(strict=True)
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    kernel, files = kernel_files(runtime)
    files.update(tool_files(tools))
    (work / "vmlinuz-virt").write_bytes(kernel)
    payloads = fixture_files()
    expected = {
        name: {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        for name, data in payloads.items()
    }
    files["fixture-hashes"] = (stat.S_IFREG | 0o644, "".join(
        f"{row['sha256']}  {name}\n" for name, row in expected.items()
    ).encode())
    write_files = files | {f"payload/{name}": (stat.S_IFREG | 0o644, data) for name, data in payloads.items()}
    initramfs(work / "write-initrd.gz", write_files, SETUP + WRITE)
    initramfs(work / "verify-initrd.gz", files, SETUP + VERIFY)
    image = work / "lz4-7.3.8.img"
    with image.open("xb") as out:
        out.truncate(IMAGE_BYTES)
    write = run_vm(runtime, work, "write-initrd.gz", work / "write.log", MARK_WRITE)
    raw = image.read_bytes()
    before = hashlib.sha256(raw).hexdigest()
    layout = describe_layout(raw, expected)
    del raw
    verify = run_vm(runtime, work, "verify-initrd.gz", work / "verify.log", MARK_READ, read_only=True)
    after = hashlib.sha256(image.read_bytes()).hexdigest()
    if before != after:
        raise RuntimeError("Raw image changed during read-only boot")
    with image.open("rb") as src, (work / "lz4-7.3.8.img.gz").open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as compressed:
            shutil.copyfileobj(src, compressed)
    (work / "lz4-7.3.8-expected.json").write_text(
        json.dumps(expected, indent=2) + "\n", encoding="utf-8", newline="\n",
    )
    provenance = f"Linux kernel SHA-256 {hashlib.sha256(kernel).hexdigest()}\n"
    for package in TOOL_APKS:
        provenance += f"{package} SHA-256 {hashlib.sha256((tools / package).read_bytes()).hexdigest()}\n"
    (work / "lz4-linux.log").write_text(
        provenance + f"\nRaw image before read-only boot SHA-256 {before}\n"
        + f"Raw image after read-only boot SHA-256  {after}\n\n"
        + write + "\n" + verify + "\n" + layout, encoding="utf-8", newline="\n",
    )
    print(f"PASS Linux 7.3.8 wrote, remounted and hashed {len(expected)} files. Raw SHA-256 {after}")


if __name__ == "__main__":
    main()
