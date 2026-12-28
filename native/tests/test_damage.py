# SPDX-License-Identifier: GPL-3.0-only
"""Run damage.c on the Linux images. Started by Run-DamageTests.ps1."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import gzip
import lzma
from pathlib import Path
import struct
import subprocess
import sys

FIXTURES = Path(__file__).resolve().parents[2] / "tests/fixtures"
# Most features and both block sizes, clean and after a reset. Only the first
# image starts with a segment of nodes that cleaning can empty.
IMAGES = [
    "sample", "sizes-4096-7.4", "quota-4096-7.4", "acls-4096-7.4", "xattr-7.3.8", "casefold-7.3.8", "links-7.3.8",
    "lz4-7.3.8", "lzo-7.3.8", "verity-7.3.8", "combined4k-7.4", "wide-7.4", "quota-16384-7.4", "readonly-7.3.8",
    "quota-log-4096-7.4", "quota-log-16384-7.4", "reuse-4096-7.4", "reuse-16384-7.4", "orphans-4096-7.3.8",
    "fsync-4096-7.3.8",
]


def run(program, name, first, count, save):
    path = FIXTURES / f"{name}.img.gz"
    raw = gzip.open(path).read() if path.exists() else lzma.open(path.with_suffix(".xz")).read()
    command = [program, str(first), str(count)] + (["save"] if save else [])
    try:
        result = subprocess.run(command, input=raw, capture_output=True, timeout=60 + count)
    except subprocess.TimeoutExpired:
        return 1, "One of the seeds does not come to an end."
    if save and not result.returncode:
        # Test-GuestDamage.cs reads this: the image and the damaged parts.
        with gzip.open(Path(save) / f"{name}.damage.gz", "wb", 5) as out:
            out.write(b"F2DAMAGE" + struct.pack("<I", len(raw) // 4096) + raw + result.stdout)
        return 0, "saved"
    text = (result.stdout + result.stderr).decode(errors="replace")
    return result.returncode, text


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program")
    parser.add_argument("--first", type=int, default=1, help="other seeds damage other places")
    parser.add_argument("--count", type=int, default=500)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--save", help="only write the damaged versions to this folder, for Test-GuestDamage.ps1")
    parser.add_argument("images", nargs="*", default=IMAGES)
    args = parser.parse_args()
    failed = 0
    with ThreadPoolExecutor(args.jobs) as pool:
        jobs = {name: pool.submit(run, args.program, name, args.first, args.count, args.save) for name in args.images}
        for name, job in jobs.items():
            code, text = job.result()
            if code:
                failed += 1
                print(f"FAIL {name}\n{text}")
            else:
                print(f"PASS {args.count} damaged versions of {name}, {text.strip()}.")
    if failed:
        sys.exit(f"{failed} images failed. The same seed repeats a failure: --first SEED --count 1 IMAGE")


if __name__ == "__main__":
    main()
