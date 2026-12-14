# SPDX-License-Identifier: GPL-3.0-only
"""Compare the documented feature flags, definitions and links to Linux 7.3.8."""
import csv
import hashlib
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / ".lab/linux/linux-7.3.8"
DOC = ROOT / "docs/linux-7.3.8"


def read(path):
    return path.read_text(encoding="utf-8")


def check(label, documented, actual, count):
    documented, actual = sorted(documented), sorted(actual)
    if len(actual) != count or actual != documented:
        raise SystemExit(f"{label} mismatch, missing={set(actual)-set(documented)}, "
                         f"extra={set(documented)-set(actual)}, count={len(actual)} (expected {count})")
    print(f"PASS {label} ({count})")


def flags(header, pattern, bits=r"[0-9a-fA-F]+"):
    for name, value in re.findall(r"^#define\s+" + pattern + r"\s+0x(" + bits + r")\b", header, re.M):
        yield name, int(value, 16)


def main():
    files = {}
    for line in read(DOC / "sources.sha256").splitlines():
        digest, name = line.split("  ", 1)
        raw = (SOURCE / name).read_bytes()
        if hashlib.sha256(raw).hexdigest() != digest:
            raise SystemExit(f"Source mismatch in {name}")
        files[name] = raw.decode()
    assert len(files) == 37
    print("PASS SHA-256 of 37 source files")
    disk = files["include/linux/f2fs_fs.h"]
    runtime = files["fs/f2fs/f2fs.h"]
    feature = read(DOC / "features.md")
    rows = [[s.strip() for s in line.strip("|").split("|")]
            for line in feature.splitlines() if line.startswith("| ")]
    check("superblock features", ((r[2], int(r[1], 16)) for r in rows if re.fullmatch("S[0-9]{2}", r[0])),
          flags(runtime, r"F2FS_FEATURE_(\w+)"), 17)
    for count, width, label, header, symbol in [
        (15, 4, "checkpoint flags", disk, r"CP_(\w+)_FLAG"),
        (12, 8, "inode flags", runtime, r"F2FS_(\w+)_FL"),
    ]:
        check(label, ((r[1], int(r[0], 16)) for r in rows
                      if re.fullmatch(r"[0-9A-F]{%d}" % width, r[0])), flags(header, symbol), count)
    inline = [r for r in rows if re.fullmatch(r"[0-9A-F]{2}", r[0])]
    check("inline flags", ((r[1].split()[0], int(r[0], 16)) for r in inline),
          flags(disk, r"F2FS_(\w+)", r"[0-9a-fA-F]{2}"), 8)
    check("advice flags", ((r[2].split()[0], int(r[0], 16)) for r in inline),
          flags(runtime, r"FADVISE_(\w+)_BIT"), 8)
    pairs = re.findall(r"\b([A-Z][A-Z0-9_]+)\((\d+)\)", feature)
    namespaces = re.findall(r"^#define\s+F2FS_XATTR_INDEX_(\w+)\s+(\d+)", files["fs/f2fs/xattr.h"], re.M)
    codecs = re.findall(r"^\s*COMPRESS_(\w+),", runtime.split("enum compress_algorithm_type {")[1].split("};")[0], re.M)
    check("xattr namespaces and compression codecs", pairs,
          namespaces + [(s, str(i)) for i, s in enumerate(codecs) if s != "MAX"], 13)
    layout = read(DOC / "disk.md")
    assert len(re.findall(r"^## D\d{2} ", layout, re.M)) == 32
    check("structure implementation rows", re.findall(r"^\| \[(D\d{2})\]\(disk\.md#", read(DOC / "README.md"), re.M),
          re.findall(r"^## (D\d{2}) ", layout, re.M), 32)
    assert len(re.findall(r"^\| \x60[^|]+\x60 \| \d+ \| ", layout, re.M)) == 183
    print("PASS disk inventory (32 structures, 183 fields)")
    index = list(csv.DictReader(read(DOC / "runtime-index.tsv").splitlines(), delimiter="\t"))
    assert len(index) == 2332 and sum(r["kind"] == "function" for r in index) == 1571
    assert len({(r["file"], r["line"], r["kind"], r["symbol"]) for r in index}) == len(index)
    lines = {k: v.splitlines() for k, v in files.items()}
    for row in index:
        assert 1 <= int(row["line"]) <= len(lines[row["file"]])
        assert row["source"].endswith(f'/{row["file"]}?h=v7.3.8#n{row["line"]}')
    print("PASS runtime source links (2332 definitions including 1571 functions)")
    for path in [*DOC.glob("*.md"), ROOT / "native/README.md", ROOT / "README.md"]:
        for target in re.findall(r"\]\(([^)\s]+)\)", read(path)):
            if "://" in target or target.startswith("#"):
                continue
            if not (path.parent / target.split("#")[0]).exists():
                raise SystemExit(f"Broken local link in {path}: {target}")
    print("PASS local Markdown file links")


if __name__ == "__main__":
    main()
