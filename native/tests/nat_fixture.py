# SPDX-License-Identifier: GPL-3.0-only
"""Iterate the populated 4 KiB blocks of the Linux NAT fixtures."""

import gzip
import hashlib
from pathlib import Path
import struct

BLOCK = 4096
BOUNDARY = (BLOCK - 196) * 8 * (BLOCK // 9)
SIZES = {"large": 320 << 30, "ordinary": 128 << 20, "small": 128 << 20}
DIGESTS = {
    "large-7.4": "5fefcbdef65852330b4babf209a1cb59bef83c43770c5b2f02949c01a6b8889c",
    "large": "4a244a9daa37e03f4724987e820f774cca6e92a9f686d44084e536c097acf9aa",
    "ordinary": "bf7f79d7892cc019829cce8ff795bb90520d7b3c0cd673f1c0a089957b0012ef",
    "small": "d071beb206069964841d40ead9e8e0547ddb49355e21875db4e5576278e901fa",
}


LINUX_74 = "large-7.4"  # The large volume again, written by Linux 7.4.


def load_blocks(name):
    archive = Path(__file__).resolve().parents[2] / "tests" / "fixtures" / f"nat-{name}.blocks.gz"
    pages = {}
    digest = hashlib.sha256()
    previous = -1
    with gzip.open(archive, "rb") as stream:
        while record := stream.read(BLOCK + 8):
            if len(record) != BLOCK + 8 or len(pages) >= 2048:
                raise ValueError("Invalid NAT fixture record count or length")
            number, = struct.unpack_from("<Q", record)
            if not previous < number < SIZES[name.removesuffix("-7.4")] // BLOCK or record[8:] == bytes(BLOCK):
                raise ValueError("Invalid NAT fixture block")
            digest.update(record)
            pages[number] = record[8:]
            previous = number
    if digest.hexdigest() != DIGESTS[name]:
        raise ValueError(f"Unexpected {name} NAT fixture digest")
    return pages
