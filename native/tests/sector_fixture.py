# SPDX-License-Identifier: GPL-3.0-only
"""Linux-checked F2FS volumes shared by the core and Hyper-V sector tests."""

import hashlib
import lzma
from pathlib import Path

FIXTURES = Path(__file__).resolve().parents[2] / "tests" / "fixtures"
SIZE = 256 << 20
HASHES = {
    (4096, 512): "7c41dab972a3852d13b3d7bb22a61e6a895090c3df204e486f2c25cf7aa60678",
    (4096, 4096): "943f03f372311d6662c13c5da026c1fab69cb9552763e565d5adf9f94bf965fa",
    (16384, 512): "766c75b5aeb83510cc5b7f7946e489ce7f23a9935d95c375d648bbbabfbadf81",
    (16384, 4096): "af850961f87ad8cd2a9f288a0b04e4bd0c99d329bcdf8ec1d8d9ae977b37d5b5",
}


def load(block, logical):
    path = FIXTURES / f"sector-{block}-{logical}.img.xz"
    with lzma.open(path) as stream:
        data = stream.read(SIZE + 1)
    if len(data) != SIZE or hashlib.sha256(data).hexdigest() != HASHES[block, logical]:
        raise ValueError(f"Unexpected sector fixture: {path}")
    return data
