# SPDX-License-Identifier: GPL-3.0-only
"""Create and verify a 16 KiB packed or ordinary SSA image with upstream f2fs-tools."""

import argparse
import gzip
import hashlib
import mmap
from pathlib import Path, PurePosixPath
import shutil
import struct
import subprocess
import sys


STEM = "packed-ssa"
LABEL = "F2FS-PACKED"
BLOCK = 16384
SEGMENT_BLOCKS = 512
SUMMARY_BYTES = 4096
SUMMARY_ENTRY = 7
SIT_RECORD = 74
NAT_RECORD = 9
IMAGE_BYTES = 256 * 1024**2
BULK_BYTES = 34 * 1024**2 + 137
TIMESTAMP = "1700000000"
PACKED_SSA = 0x10000


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def write_payload(path):
    files = {"empty.bin": b"", "short.txt": b"F2FS packed summary\n",
             "sub/nested.txt": b"Nested packed summary\n"}
    (path / "sub").mkdir(parents=True)
    for name, body in files.items():
        (path / name).write_bytes(body)
    with (path / "bulk.bin").open("xb") as output:
        for number, offset in enumerate(range(0, BULK_BYTES, BLOCK)):
            output.write(bytes([65 + number % 26]) * min(BLOCK, BULK_BYTES - offset))
    return {name: digest(path / name) for name in sorted([*files, "bulk.bin"])}


class Tools:
    def __init__(self, directory, wsl_distribution, work):
        if wsl_distribution:
            wsl = ["wsl.exe", "-d", wsl_distribution]
            mapped = subprocess.check_output([*wsl, "--exec", "wslpath", "-a", "-u", str(work)],
                                             text=True, encoding="utf-8").strip()
            self.prefix = [*wsl, "--cd", mapped, "--exec"]
            self.directory = PurePosixPath(directory)
            if not self.directory.is_absolute():
                raise ValueError("--tools must be an absolute Linux path in WSL")
        else:
            self.prefix = []
            self.directory = Path(directory).resolve(strict=True)
        self.work = work

    def run(self, name, log, *args):
        cmd = [*self.prefix, "env", "LC_ALL=C", str(self.directory / name), *args]
        with (self.work / log).open("xb") as output:
            proc = subprocess.run(cmd, cwd=self.work, stdin=subprocess.DEVNULL, stdout=output,
                                  stderr=subprocess.STDOUT, timeout=60, check=False)
        result = (self.work / log).read_text(encoding="utf-8", errors="replace")
        if proc.returncode:
            raise RuntimeError(f"{name} returned {proc.returncode}\n{result}")
        return result


def inspect_layout(image, payload, plain=False):
    summary_bytes = BLOCK if plain else SUMMARY_BYTES
    def u32(data, offset):
        return struct.unpack_from("<I", data, offset)[0]

    def u64(data, offset):
        return struct.unpack_from("<Q", data, offset)[0]

    def bit(bitmap, number):
        return bitmap[number // 8] & (0x80 >> (number % 8))

    with image.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as raw:
        def block(number):
            start = number * BLOCK
            return raw[start:start + BLOCK]

        sb = block(0)[1024:4096]
        if (block(1)[1024:4096] != sb or u32(sb, 0) != 0xf2f52010 or
                u32(sb, 16) != 14 or u32(sb, 20) != 9 or u32(sb, 2180) != (0 if plain else PACKED_SSA) or
                u64(sb, 36) * BLOCK != IMAGE_BYTES):
            raise ValueError("Unexpected 16 KiB superblock or SSA feature")
        cp, sit, nat, ssa, main = struct.unpack_from("<5I", sb, 76)
        packs = (cp, cp + SEGMENT_BLOCKS)
        start = max(packs, key=lambda number: u64(block(number), 0))
        head = block(start)
        summary = start + u32(head, 140)
        if u32(sb, 1664) or u32(head, 132) & 0x404 or not u32(head, 132) & 1:
            raise ValueError("Expected an unmounted checkpoint with normal summaries and version maps")
        current = struct.unpack_from("<3I", head, 84)
        journal_start = SUMMARY_ENTRY * (summary_bytes // 8)
        if any(block(page)[journal_start:journal_start + 2] != bytes(2) for page in (summary, summary + 2)):
            raise ValueError("Unexpected journals in the generated fixture")
        nat_start = 192 + u32(head, 156)
        sit_bitmap = head[192:nat_start]
        nat_bitmap = head[nat_start:nat_start + u32(head, 160)]
        active_nat = nat + (SEGMENT_BLOCKS if bit(nat_bitmap, 0) else 0)
        version, ino, inode_address = struct.unpack_from("<BII", block(active_nat), 4 * NAT_RECORD)
        inode = block(inode_address)
        if ino != 4 or inode[92:100] != b"bulk.bin" or u64(inode, 16) != BULK_BYTES or inode[3] & 0x22:
            raise ValueError("Expected bulk.bin as an ordinary inode with its addresses in the inode block")

        slots = BLOCK // summary_bytes
        closed = {}
        current_hits = set()
        sit_entries = BLOCK // SIT_RECORD
        half_sit = u32(sb, 56) // 2 * SEGMENT_BLOCKS
        with (payload / "bulk.bin").open("rb") as expected:
            for i, offset in enumerate(range(0, BULK_BYTES, BLOCK)):
                physical = u32(inode, 360 + i * 4)
                if not main <= physical < u64(sb, 36):
                    raise ValueError(f"Bulk block {i} outside main area")
                segment, index = divmod(physical - main, SEGMENT_BLOCKS)
                table, slot = divmod(segment, sit_entries)
                sit_page = block(sit + table + (half_sit if bit(sit_bitmap, table) else 0))
                record = sit_page[slot * SIT_RECORD:(slot + 1) * SIT_RECORD]
                if struct.unpack_from("<H", record)[0] >> 10 >= 3 or not bit(record[2:66], index):
                    raise ValueError(f"SIT rejects mapped data block {i}")
                if segment in current:
                    page = block(summary + current.index(segment))
                    current_hits.add(segment)
                else:
                    page_number, entry = divmod(segment, slots)
                    within_page = entry * summary_bytes
                    page = block(ssa + page_number)[within_page:within_page + summary_bytes]
                    closed[segment] = (ssa + page_number, within_page)
                record = struct.unpack_from("<IBH", page, index * SUMMARY_ENTRY)
                if page[summary_bytes - 5] != 0 or record != (ino, version, i):
                    raise ValueError(f"Summary does not match mapped data block {i}")
                size = min(BULK_BYTES - offset, BLOCK)
                if block(physical)[:size] != expected.read(size):
                    raise ValueError(f"Unexpected source bytes at logical block {i}")
        if len(closed) < 4 or not current_hits or {off // summary_bytes for _, off in closed.values()} != set(range(slots)):
            raise ValueError("Expected ordinary data in every SSA slot and a current segment")
        print(f"PASS geometry CP/SIT/NAT/SSA/main {cp}/{sit}/{nat}/{ssa}/{main}")
        for segment, (physical, offset) in sorted(closed.items()):
            print(f"PASS closed segment {segment}, SSA block {physical}, sub-block byte offset {offset}")
        print("PASS current data segments " + ", ".join(map(str, sorted(current_hits))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools", required=True, help="Directory of upstream f2fs-tools executables")
    parser.add_argument("--workdir", required=True, type=Path, help="New directory for all generated outputs")
    parser.add_argument("--wsl", metavar="DISTRO", help="Run Linux executables in this WSL distribution")
    parser.add_argument("--plain", action="store_true", help="Use one full 16 KiB summary per block")
    args = parser.parse_args()
    if sys.platform == "win32" and not args.wsl:
        parser.error("Windows requires --wsl to run the Linux tools")
    work = args.workdir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    tools = Tools(args.tools, args.wsl, work)
    payload = work / "payload"
    hashes = write_payload(payload)
    (work / "fixture-hashes.txt").write_text("".join(f"{value}  {name}\n" for name, value in hashes.items()),
                                            encoding="ascii", newline="\n")
    stem = "plain-ssa" if args.plain else STEM
    image = work / f"{stem}.img"
    with image.open("xb") as output:
        output.truncate(IMAGE_BYTES)
    features = [] if args.plain else ["-O", "packed_ssa"]
    tools.run("mkfs.f2fs", "mkfs.log", "-f", "-t", "0", "-b", str(BLOCK), "-w", "512", *features,
              "-R", "0:0", "-T", TIMESTAMP, "-l", "F2FS-PLAIN" if args.plain else LABEL, image.name)
    tools.run("sload.f2fs", "sload.log", "-T", TIMESTAMP, "-f", "payload", image.name)
    before = digest(image)
    fsck = tools.run("fsck.f2fs", "fsck.log", "-f", "-N", "-t", "--dry-run", "--no-kernel-check", image.name)
    if (not args.plain and "superblock features = 10000 :  packed_ssa" not in fsck) or "[Fail" in fsck:
        raise ValueError("fsck did not verify the SSA volume")
    tools.run("dump.f2fs", "dump.log", "-f", "-r", "-o", "restored", image.name)
    restored = work / "restored"
    actual = {path.relative_to(restored).as_posix(): digest(path)
              for path in restored.rglob("*") if path.is_file()}
    if actual != hashes or before != digest(image):
        raise ValueError("Restored file hashes differ or the offline verification modified the image")
    inspect_layout(image, payload, args.plain)
    compressed = work / f"{stem}.img.gz"
    with image.open("rb") as source, compressed.open("xb") as output:
        with gzip.GzipFile(filename="", mode="wb", fileobj=output, mtime=0) as archive:
            shutil.copyfileobj(source, archive)
    print(f"PASS four file hashes after fsck and dump and unchanged raw SHA-256 {before}")
    print(f"Compressed SHA-256 {digest(compressed)}")


if __name__ == "__main__":
    main()
