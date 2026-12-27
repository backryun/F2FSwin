# SPDX-License-Identifier: GPL-3.0-only
"""Create a fixed GPT VHD for Hyper-V or check a detached test copy."""

import argparse
import gzip
import hashlib
import json
import lzma
import os
from pathlib import Path
import struct
import sys
import tempfile
from typing import NamedTuple
from uuid import UUID
import zlib


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "tests" / "fixtures"
SECTOR = 512
MIB = 1024**2
PARTITION_OFFSET = MIB
COUNT = 128
ENTRY_SIZE = 128
TABLE_SECTORS = COUNT * ENTRY_SIZE // SECTOR
PARTITION_TYPE = UUID("ebd0a0a2-b9e5-4433-87c0-68b6b72699c7")
# MS-FSCC basic data attributes. Bits 60 and 63 are read-only and no drive letter.
GPT_READ_ONLY = 1 << 60
GPT_NO_DRIVE_LETTER = 1 << 63
GPT_HEADER = struct.Struct("<8sIIIIQQQQ16sQIII")
GPT_ENTRY = struct.Struct("<16s16sQQQ72s")
VHD_FOOTER = struct.Struct(">8sIIQI4sI4sQQHBBII16sB")
FIRST_PARTITION = PARTITION_OFFSET // SECTOR
FIRST_USABLE = 2 + TABLE_SECTORS
HEADS = 16


def configure_geometry(partition_length, sectors_per_track, *, sector_size=512):
    global SECTOR, TABLE_SECTORS, FIRST_PARTITION, FIRST_USABLE
    global PARTITION_LENGTH, LAST_PARTITION, SECTORS_PER_TRACK
    global CYLINDERS, TOTAL_SECTORS, DISK_LENGTH, LAST_LBA, LAST_USABLE
    if sector_size not in (512, 4096) or partition_length % sector_size:
        raise ValueError("Unsupported GPT sector geometry")
    SECTOR = sector_size
    TABLE_SECTORS = COUNT * ENTRY_SIZE // SECTOR
    FIRST_PARTITION = PARTITION_OFFSET // SECTOR
    FIRST_USABLE = 2 + TABLE_SECTORS
    PARTITION_LENGTH = partition_length
    LAST_PARTITION = (PARTITION_OFFSET + partition_length) // SECTOR - 1
    SECTORS_PER_TRACK = sectors_per_track
    # Round up to a whole cylinder so geometry-based readers see the backup GPT.
    cylinder_sectors = HEADS * sectors_per_track
    min_sectors = (PARTITION_OFFSET + partition_length + MIB) // SECTOR
    CYLINDERS = (min_sectors + cylinder_sectors - 1) // cylinder_sectors
    TOTAL_SECTORS = CYLINDERS * cylinder_sectors
    DISK_LENGTH = TOTAL_SECTORS * SECTOR
    LAST_LBA = TOTAL_SECTORS - 1
    LAST_USABLE = LAST_LBA - TABLE_SECTORS - 1


# Fixed VHD geometry uses 17 sectors per track for the original 128 MiB fixtures.
configure_geometry(128 * MIB, 17)


class Fixture(NamedTuple):
    path: Path
    sha256: str
    partition_name: str


class DiskLayout(NamedTuple):
    stem: str
    fixture: Fixture
    disk_id: UUID
    partition_id: UUID
    vhd_id: UUID
    attributes: int


LINUX_738 = Fixture(
    FIXTURES / "linux-7.3.8.img.gz",
    "362d3e621a077bacd2bd73de367ed1c71f90a508afa3fb304bc43cb544c98fb4",
    "F2FS Linux 7.3.8",
)
SAMPLE = Fixture(
    FIXTURES / "sample.img.gz",
    "4e30f9a73c0719be93c35721d5fc0f739b24451b67742dda4e1b19f56aa7b6da",
    "F2FS Sample",
)

READ_ONLY = DiskLayout(
    "linux-7.3.8",
    LINUX_738,
    UUID("28b3f4d5-fc78-4d7a-8a5f-7c4283f90de5"),
    UUID("cb075c11-9f57-44bb-8f53-c0aa7f6c204c"),
    UUID("f488fa0a-a479-44a0-a154-c2a2812a559a"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
WRITABLE_BACKING = DiskLayout(
    "linux-7.3.8-writable-backing",
    LINUX_738,
    UUID("09f9339e-0e98-49c0-af3d-ff80e7fce1bb"),
    UUID("96c310cc-2cfb-401c-85b4-e953d30ffe08"),
    UUID("beb966ce-f805-4634-b1b6-c7827913a072"),
    GPT_NO_DRIVE_LETTER,
)
LZ4_READ_ONLY = DiskLayout(
    "lz4-7.3.8",
    Fixture(FIXTURES / "lz4-7.3.8.img.gz",
            "09621cbc5bd375a237e033d4cde850f52fa6bca1eb8f67561eb01cb0125072d2",
            "F2FS LZ4"),
    UUID("f44a63bd-26ab-4918-be54-0d84fe36d7dc"),
    UUID("4d00cbf4-529f-4a8c-a3ca-63190b48d317"),
    UUID("0d6dd4fc-4caa-4ff5-ae3e-a380c5dc190d"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
LZO_READ_ONLY = DiskLayout(
    "lzo-7.3.8",
    Fixture(FIXTURES / "lzo-7.3.8.img.gz",
            "93e49bbd418684e89c9ef48c44df47cf04d935f1f323788d8000999237293400",
            "F2FS LZO"),
    UUID("9a790742-0c44-412d-9cc1-e6e3e0ba1cbd"),
    UUID("93c57e6d-4ece-4b10-954e-12eabc310819"),
    UUID("43fb31ca-f309-46af-b87c-b4824e75addf"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
LZ4_BAD_HEADERS = DiskLayout(
    "lz4-bad-headers",
    Fixture(LZ4_READ_ONLY.fixture.path,
            "b69f5b9619391f88d64769b11b98eefe7b3f937a74ee3dab5b32dbe0433db260",
            "F2FS LZ4 Bad Headers"),
    UUID("7922b212-8a72-4fba-8562-025d9a705997"),
    UUID("3ef882da-55da-4dc5-9ccc-c05565ea30f5"),
    UUID("c5024176-928f-4f57-aba3-675f5f707166"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
CLUSTERS = DiskLayout(
    "cluster-7.3.8",
    Fixture(FIXTURES / "cluster-7.3.8.img.gz",
            "529fb6d624fb28e7b162aa42cb3a93a90d12593b9b35fecb96b5a17b9c3c0297",
            "F2FS Clusters"),
    UUID("9d3b15ab-d1a4-411b-92d7-679f209c9d3d"),
    UUID("983cb507-18e3-447a-a932-cfd00e0cccc4"),
    UUID("e92e3f8c-61a3-40ed-9ac3-f06ff0b41969"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
ZERO_SLOTS = DiskLayout(
    "zero-slots",
    Fixture(FIXTURES / "zero-slots.img.gz",
            "17dfcf3c585b8fe41f151ed925adf662cccd4bb9fa54077308a61bd690b26d81",
            "F2FS Zero Slots"),
    UUID("98eba1d4-c4fb-4e74-bf19-c2c916e52048"),
    UUID("281dcb18-4437-427d-8c02-c9c74e010c8c"),
    UUID("75022495-e852-405a-94f2-4fc28dcc4c98"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
ZSTD160 = DiskLayout(
    "cluster-z160",
    Fixture(CLUSTERS.fixture.path,
            "cd6675e18b6930724efd2a2b8d99fdce43067973031d0e0cce6abcd6608defa8",
            "F2FS Zstd 1.6.0"),
    UUID("63dec329-cfae-4e0e-a22b-3f0d32d81313"),
    UUID("f90d51d5-a6a7-4d04-b953-97e84c51698f"),
    UUID("be9e5942-27a3-4039-a605-604dd2504d96"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
BAD_CLUSTERS = DiskLayout(
    "bad-clusters",
    Fixture(CLUSTERS.fixture.path,
            "5b6167c48d5894a580079505e714d1adaef45f0cb79e4ab3dfa0691070b338a9",
            "F2FS Cluster Errors"),
    UUID("f10144aa-0674-49f0-83c9-c7dcc09995e5"),
    UUID("ca90fa1f-0fe7-4a31-bc6c-c2f13ad9c099"),
    UUID("0d368cb5-6d86-4d2d-b5cf-fbb2f572d201"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
BAD_LZ4_TOKENS = DiskLayout(
    "lz4-bad-tokens",
    Fixture(CLUSTERS.fixture.path,
            "c5509a134197662fa9e4ebdcd6f6681bc0c3f6cd8533cbea5780c9fdf83c9c75",
            "F2FS LZ4 Token Errors"),
    UUID("33295919-f104-4739-a8ab-ba1be59c5ea6"),
    UUID("55136dda-2f21-4f27-b786-fa0edb0a6cf8"),
    UUID("ab1044d6-c49a-4d01-95ed-84a8f7ac3b06"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
SAMPLE_READ_ONLY = DiskLayout(
    "sample",
    SAMPLE,
    UUID("3efb2aea-86ba-4dfa-8d96-79820e817e64"),
    UUID("f71410c5-68c4-4ef2-b301-d3334604176c"),
    UUID("97be445b-25db-487b-87ca-9ef0ff71b25c"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
EXTERNAL_HOLE = DiskLayout(
    "external-hole",
    Fixture(SAMPLE.path, "80483ba8546278400517eaef0dea3b03e683f2995c885cc73efa0b146002a37a",
            "F2FS External Hole"),
    UUID("365c68e6-cca0-45d3-924b-ed812f7a39d5"),
    UUID("04c49785-8e25-41b3-9558-9cb2b6c18241"),
    UUID("64a82089-1201-4202-86c6-785502c885c3"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
FRAGMENTED = DiskLayout(
    "fragmented",
    Fixture(SAMPLE.path, "f1cf30f97acabfb815a07432add72a35ac787f8995039f563209d98aa96e85e6",
            "F2FS Fragmented"),
    UUID("6a0f6cea-7917-41bc-b2b6-6db3f67afb96"),
    UUID("e68bec5e-e86e-42c1-b17a-fbfd031aee0e"),
    UUID("0889ed53-76d5-4a45-9905-ef04f68889a2"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
INODE_ERRORS = DiskLayout(
    "inode-errors",
    Fixture(SAMPLE.path, "bc37db67f9a454d8e710713b011df3a7ffd96afb554135f2d3f7c31ade43dd80",
            "F2FS Inode Errors"),
    UUID("4e8812ac-e566-4927-97f9-c684e1d0c188"),
    UUID("56b9f907-0d30-470f-b252-eca50da3d985"),
    UUID("e12b0f12-d73e-40a6-a7a6-d25242f2da6a"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
CASEFOLD_READ_ONLY = DiskLayout(
    "casefold-7.3.8",
    Fixture(FIXTURES / "casefold-7.3.8.img.gz",
            "07bc05204c565451403b5160909950890e53c382ed6b0cd14cd04f09f2f9df80",
            "F2FS Casefold"),
    UUID("75563867-da13-4f09-bdcc-0a32b7799d7f"),
    UUID("a64d6dd7-9273-4d71-9b60-4966bdc885a4"),
    UUID("fbb20c80-ac55-4626-8758-a3b0c5248dde"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
XATTR_READ_ONLY = DiskLayout(
    "xattr-7.3.8",
    Fixture(FIXTURES / "xattr-7.3.8.img.gz",
            "009cb2c301eafe81f97ab131530431b5b9fd6f6a9adda9f239d0ed5b3b43d0be",
            "F2FS Extended Attributes"),
    UUID("075bc3e3-1080-4cfb-ab4e-cce035ab48ad"),
    UUID("cad72fb5-9165-4448-bb08-6e7ccaa725cc"),
    UUID("6fb79fe8-7606-4f7a-a8e5-67339c362df3"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
VERITY_READ_ONLY = DiskLayout(
    "verity-7.3.8",
    Fixture(FIXTURES / "verity-7.3.8.img.gz",
            "353d567878d6a84cb654d8ea8e5f23452cdfba415f1d21cf3cc4ab8a8f61a3d5",
            "F2FS Verity"),
    UUID("db979857-0c11-4295-a807-078f4f004b74"),
    UUID("49f5a50c-b763-4334-9018-33594409cd0d"),
    UUID("eb59cd93-8575-47e9-842e-f79026297e7c"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
VERITY_CORRUPT = DiskLayout(
    "verity-corrupt",
    Fixture(VERITY_READ_ONLY.fixture.path,
            "8014c0af56f781dfa11799a07fb1db24bbd5655b37e4f4647057786e5fa97063",
            "F2FS Verity Corrupt"),
    UUID("b07a74ad-9980-4ce2-b54d-453657271e7b"),
    UUID("707a627d-c711-413e-a6ef-982332410543"),
    UUID("d1bd163f-782d-42c0-b7b9-57408db3843e"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
READONLY_LAYOUT = DiskLayout(
    "readonly-7.3.8",
    Fixture(FIXTURES / "readonly-7.3.8.img.gz",
            "ebec20c45c911fd132423e1dab6414d7c26c1c4d23cbbc6a607d7ba388aeb5f2",
            "F2FS Read-only Layout"),
    UUID("8a6c813b-a026-49ef-bd8e-1902e7429bf2"),
    UUID("e39d9700-09b4-4183-a558-40cd9012b0e9"),
    UUID("45e37e25-8ea9-423f-b7a1-76d9a02edaf9"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
READONLY16 = DiskLayout(
    "readonly16-7.3.8",
    Fixture(FIXTURES / "readonly16-7.3.8.img.xz",
            "b5512cb621de83e716d289cad8c3a8c7469da4ae9c81a21ee0b573345a27c4bd",
            "F2FS Read-only 16K"),
    UUID("9f767d0d-562e-44e7-82ba-389d8074b15f"),
    UUID("c9a0ee91-0efd-42c2-94e5-a9c10fde0060"),
    UUID("6cb98269-5f52-437e-b721-d258c4d2740d"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
READONLY16_PACKED = DiskLayout(
    "readonly16-packed-7.3.8",
    Fixture(FIXTURES / "readonly16-packed-7.3.8.img.xz",
            "060c6eb4d266e550dd027a72fc1db3b8a2b3cf2292103136f2b21c25bfacc797",
            "F2FS Read-only 16K Packed"),
    UUID("0a5db71d-b6c4-423c-a9bc-3b67adab8d30"),
    UUID("0c55ef6d-3b19-409f-b1ab-427d7e5f36b1"),
    UUID("67e4b30b-03c8-4eee-9f73-b1cd766bd8dd"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
READONLY16_CONFLICT = DiskLayout(
    "readonly16-conflict",
    Fixture(READONLY16.fixture.path,
            "19e76af2e638a44aa1389f34c72650e80c35b3f2d63bc5d6c2d44754517be1b2",
            "F2FS Read-only 16K Conflict"),
    UUID("6141dd2e-7ac6-44be-9dea-bdd11b925ccd"),
    UUID("c18f4757-9318-4cab-a3b9-a1245b13e261"),
    UUID("f77c2c57-9bed-447e-ac1b-930ed4b65427"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
ORPHANS4 = DiskLayout(
    "orphans-4096-7.3.8",
    Fixture(FIXTURES / "orphans-4096-7.3.8.img.xz",
            "cba97ab4a9eef98320b4288979b50be5ae23388eeb8e36583df7455e0c7e7fac",
            "F2FS Orphans 4K"),
    UUID("4959f9cd-4996-490b-9900-eb757dfc75ee"),
    UUID("51f55abc-e4f1-468f-b8ff-58e640327d9e"),
    UUID("44cd855b-1d9c-4a2b-88ea-20a6cb428fe2"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
ORPHANS16 = DiskLayout(
    "orphans-16384-7.3.8",
    Fixture(FIXTURES / "orphans-16384-7.3.8.img.xz",
            "344fbb410cfd48dd7687c63dfbc12c2962e5e51bf6191679edc88ef2b72f8363",
            "F2FS Orphans 16K"),
    UUID("837a4d05-ef21-4fc1-9203-bff0142787a1"),
    UUID("24d848ad-d4ff-4805-80f7-58c56bc3537c"),
    UUID("877d3d39-d21b-49dd-bed8-2d97a3a34803"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
ORPHANS_CONFLICT = DiskLayout(
    "orphans-conflict",
    Fixture(ORPHANS4.fixture.path,
            "95d261fb98b8bcf4c54f7cfa4d340e15e956cb69cc1d187c37b40f90a29256e8",
            "F2FS Orphans Conflict"),
    UUID("a202618a-743c-4f18-a65b-3c5481df0cf9"),
    UUID("18a92894-03dc-4186-9dde-328721df791e"),
    UUID("21f47dc8-23a1-4847-9ce7-4db03629105c"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
PACKED_SSA = DiskLayout(
    "packed-ssa",
    Fixture(FIXTURES / "packed-ssa.img.gz",
            "467f529270419d0204e7afa279a108dcd25253817e8e0f66a65b592e15699753",
            "F2FS Packed SSA"),
    UUID("e54b0896-217c-4cd3-9096-613e5445b9d5"),
    UUID("bcd0a340-79cf-4226-ba40-f39dcc7263f2"),
    UUID("f6a4eebe-28f0-4304-a22a-c483e31a4a8a"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
PACKED_SCATTERED = DiskLayout(
    "packed-scattered",
    Fixture(PACKED_SSA.fixture.path,
            "a656e4b7b9e475b38046848e370e60eeb0eba7785ffe4edab278a58ae14b2d28",
            "F2FS Packed Scattered"),
    UUID("0b4fe98d-4131-46e6-b7b5-76fb93e0c27e"),
    UUID("95f0eaa1-cf9c-48c6-9dfb-a93454834094"),
    UUID("3716f606-d1ad-4e4f-9ecb-4d3f6b837da8"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
PLAIN_SSA = DiskLayout(
    "plain-ssa",
    Fixture(FIXTURES / "plain-ssa.img.gz",
            "778dac9d86a49d27d3d5e326df0d9dc0f9a8f178972038e827c6c455d49e7dd0",
            "F2FS Plain SSA"),
    UUID("0efaabd5-99a5-4cc8-85e4-d9da7b8b4681"),
    UUID("59d70a73-6951-433c-9d7f-ab6effa163c6"),
    UUID("8a9b61eb-ff3b-488b-a7c2-cd2f95cfe238"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
WIDE = DiskLayout(
    "wide-7.3.8",
    Fixture(FIXTURES / "wide-7.3.8.img.gz",
            "dcdbee3f80e87dbe08f0d541ecb2644fb13072452c118f06230c99cfafad7d33",
            "F2FS Wide"),
    UUID("7d511115-2a1d-4ddf-a5fe-91ad903d4b4d"),
    UUID("72fac1a0-9f20-4a39-8c4d-42654f63b767"),
    UUID("30001b6d-de79-46e2-9b3c-012f37f5ce5d"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
COMBINED = DiskLayout(
    "combined-7.3.8",
    Fixture(FIXTURES / "combined-7.3.8.img.gz",
            "9429b6f3157915a21cc6834d0ec72bc090e263ad2c42ffc1dabc5c11168e15d3",
            "F2FS Compression and Verity"),
    UUID("6f223b27-f9f4-400c-894c-88dfe5786163"),
    UUID("8019b342-b03d-43dc-bae6-0b946d2d73be"),
    UUID("acc4b845-874a-4d08-b59c-375170964231"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
COMBINED_CORRUPT = DiskLayout(
    "combined-corrupt",
    Fixture(COMBINED.fixture.path,
            "d074d1fd950008fa092f8034e02b754027c67a7d6c1db6060cebf6a8f7c05afa",
            "F2FS Verity LZ4 Mismatch"),
    UUID("b8bc32e5-e59a-4159-8db0-bdbe66f1b8d1"),
    UUID("0158c295-2b52-4864-b41f-b2262d91c800"),
    UUID("e18b9708-b771-4b67-8d2d-58f8046b7b26"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
RECOVERY = DiskLayout(
    "recovery-7.3.8",
    Fixture(FIXTURES / "recovery-7.3.8.img.gz",
            "c9b866f714ce8eeaacc3681b1d20dfe59d9ab3dbf21876d8fc4795ae63142b8b",
            "F2FS Crash Recovery"),
    UUID("01a276df-ca60-7409-b86b-923548ade020"),
    UUID("01a276df-ca6c-7ce2-afc7-c018acacec4b"),
    UUID("01a276df-ca6c-74b9-89b0-2bc6323681a7"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
REMOUNT = DiskLayout(
    "remount-7.3.8",
    Fixture(FIXTURES / "remount-7.3.8.img.gz",
            "77b9abb2e2798932a9f7e46ac87d7afb748c1f66afef203586cbc087b554a674",
            "F2FS Remount Recovery"),
    UUID("ff77343a-c1f9-41c9-a0d8-08efc16be3b2"),
    UUID("c4ea135b-113d-417c-8885-ae1bb7f48a11"),
    UUID("581580b8-5999-4f91-bec3-a268d6c4facd"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
NOIC4 = DiskLayout(
    "noic-4096-7.3.8",
    Fixture(FIXTURES / "noic-4096-7.3.8.img.xz",
            "74018bd26bb6f666c0238b72c6879fa5cce3724dec032139624160b956618af2",
            "F2FS No Inode CRC 4K"),
    UUID("96f25edd-3a9c-400d-9510-fc2bdf4f3f29"),
    UUID("16b3692f-63e1-4c9b-8e70-b42edad6999b"),
    UUID("4da92ab9-672f-4550-9529-32e847fc8feb"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
NOIC16 = DiskLayout(
    "noic-16384-7.3.8",
    Fixture(FIXTURES / "noic-16384-7.3.8.img.xz",
            "755a44dfaf60c5201a997ebfd1c6fa2390e9eae23d517e99ad10185ffa97b135",
            "F2FS No Inode CRC 16K"),
    UUID("6fe160ce-54eb-46f9-bad1-1882e125713f"),
    UUID("b3635fea-aaa4-4f42-9888-76c4316d726b"),
    UUID("d8ce6ce6-11c2-4f06-9061-2a5a1686180a"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
NOIC_CONFLICT = DiskLayout(
    "noic-conflict",
    Fixture(NOIC4.fixture.path,
            "53c6e7ef530a81a8755feb68c70cfb0b45797a11adb1cf7a47a4e4227aad54bc",
            "F2FS No Inode CRC Conflict"),
    UUID("e752517c-a846-465d-a6ab-984289eb3c6a"),
    UUID("dbc0fa01-b20a-488a-91a1-823272fc7bb9"),
    UUID("bc3fc8b0-0592-43c9-ba7c-4ca514422579"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
EA4 = DiskLayout(
    "ea-4096-7.3.8",
    Fixture(FIXTURES / "ea-4096-7.3.8.img.xz",
            "eb4fdea65e0a791e0830a14b6fbde7fe87dd5ab3d360bb8f3f48db79e2cd26eb",
            "F2FS Xattr Replay 4K"),
    UUID("a60e9997-1d05-4b5c-8152-be80ef5e07c2"),
    UUID("dd0ed8c0-1f85-4740-a368-d133b6add623"),
    UUID("9ece3b04-2229-4ed8-ae37-29bca935fd73"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
EA16 = DiskLayout(
    "ea-16384-7.3.8",
    Fixture(FIXTURES / "ea-16384-7.3.8.img.xz",
            "51917d4246f2a019746b28e4612d617b12ba3494b145ebe9902886470bb98ce6",
            "F2FS Xattr Replay 16K"),
    UUID("1cccc1e2-5c25-4a6c-8111-c59fd491e695"),
    UUID("f7a24bef-a26d-445f-b024-103252eaac43"),
    UUID("a25987bb-0309-4586-a1f5-4a3720a323f6"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
EA_CONFLICT = DiskLayout(
    "ea-conflict",
    Fixture(EA4.fixture.path,
            "a15599a01f291fac27eae8096e8c375258f0103f9dc7de914ca4483e098b0f20",
            "F2FS Xattr Replay Conflict"),
    UUID("b411443b-c7ec-4cc2-9a37-0e20e38f780c"),
    UUID("4baf2dcc-6964-40f8-8a6c-5e98fa76ba0a"),
    UUID("1a440cc4-e254-4545-931b-b4b3000c92e7"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
FOLD4 = DiskLayout(
    "fold-4096-7.3.8",
    Fixture(FIXTURES / "fold-4096-7.3.8.img.xz",
            "1e1607766ffbd0e161b141ee27531c9f1e519a460a620efaca0fcc7e3a0600b9",
            "F2FS Casefold Replay 4K"),
    UUID("8374758c-93f9-41bd-b44a-5b1421e74465"),
    UUID("e2d70c1d-24ec-4499-89cd-4e4fe3827d5a"),
    UUID("3c3f24d6-788c-4a75-bb26-822a9d540f01"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
FOLD16 = DiskLayout(
    "fold-16384-7.3.8",
    Fixture(FIXTURES / "fold-16384-7.3.8.img.xz",
            "0e794b39a18c43838b52d6a3f2420c2cb8d424ba03741560cf77cb284d282b1f",
            "F2FS Casefold Replay 16K"),
    UUID("84253d2b-b124-474c-95f7-729b17bfbfcd"),
    UUID("70f2e846-478d-4118-a298-6763db67cb61"),
    UUID("c7dccf90-a9aa-4163-a907-39e136d3d9f5"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
FOLD_CONFLICT = DiskLayout(
    "fold-conflict",
    Fixture(FOLD4.fixture.path,
            "03a90ff79a167896cd191e340130a04dbda3b37cc2711920fe614e04029e9702",
            "F2FS Casefold Replay Conflict"),
    UUID("a6d923b5-0750-4faf-a4c6-3cfe8a971047"),
    UUID("28bfe459-5573-4ce8-b25f-291ca26686ef"),
    UUID("083a5f67-f505-49f5-a06c-acd00d96587a"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
DIRS4 = DiskLayout(
    "dirs-4096-7.3.8",
    Fixture(FIXTURES / "dirs-4096-7.3.8.img.xz",
            "5f9b59726f41ac2590cbbe95d52256859785028244c5dd0335e35cd4a6d237fd",
            "F2FS Directory Replay 4K"),
    UUID("b220092b-3e5c-4326-86aa-7a405b15348d"),
    UUID("f7564138-8b05-4def-91f6-86516600671a"),
    UUID("1c9ed97d-676a-483b-a30f-8101b5f3e0f1"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
DIRS16 = DiskLayout(
    "dirs-16384-7.3.8",
    Fixture(FIXTURES / "dirs-16384-7.3.8.img.xz",
            "4332b213c52a814c6467d2bf657c22dad1dd48f813bb5e5a5b3c295bb52c0f85",
            "F2FS Directory Replay 16K"),
    UUID("05e5b933-5cb9-4ad9-94c3-c64490ccbc05"),
    UUID("3c46ca32-a110-4d63-99aa-6879fc1a7dbc"),
    UUID("fde6ceae-9f05-4fd3-8e14-eb44c20d6c76"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
DIRS_CONFLICT = DiskLayout(
    "dirs-conflict",
    Fixture(DIRS4.fixture.path,
            "1dc1b3d624371dbdd800646b0203ca6fd7bcb10b45c57269fb0550b0375ceae5",
            "F2FS Directory Replay Conflict"),
    UUID("b81fbab6-a87d-4cab-9b5e-f48f3bab5af6"),
    UUID("f5d21e09-332c-4c0f-bd59-2b956323d7e3"),
    UUID("b368d51b-4ac6-410a-b0e7-e484723f9b52"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
CLAIMS4 = DiskLayout(
    "claims-4096-7.3.8",
    Fixture(FIXTURES / "claims-4096-7.3.8.img.xz",
            "225f556364ca3905401c52b435ebbb74d03e370545a03c4583535a3e875c04e4",
            "F2FS Data Claims 4K"),
    UUID("385f5b90-e7b4-44dc-9be9-87fd10a6f253"),
    UUID("96ef478f-9076-40a3-bd4a-f70b33a5bf36"),
    UUID("68c1493d-3e27-433c-b102-6dca05b40029"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
CLAIMS16 = DiskLayout(
    "claims-16384-7.3.8",
    Fixture(FIXTURES / "claims-16384-7.3.8.img.xz",
            "1a46554b49f4a70a4b5011982f86e8c8211c3f84da5b785e03a1a6c694c270de",
            "F2FS Data Claims 16K"),
    UUID("a2f7161a-c419-4c45-bb13-e79d8e115c7e"),
    UUID("72df46f5-6401-4e39-bad0-fde52fe75c3e"),
    UUID("f7f2d3da-ccb6-4411-9916-26603cec5bd0"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
CLAIMS_CONFLICT = DiskLayout(
    "claims-conflict",
    Fixture(CLAIMS4.fixture.path,
            "00851cf7a051b107de6599f105fdece2fa461357fe167889bf27cfec992fbee7",
            "F2FS Data Claims Conflict"),
    UUID("6b9d0395-50f3-447a-aa18-269891f92c64"),
    UUID("099545ef-61ef-4726-a2eb-b002e2aa3cfc"),
    UUID("2a594f9e-2305-47fb-bc5a-cfd8abef278f"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
FSYNC4 = DiskLayout(
    "fsync-4096-7.3.8",
    Fixture(FIXTURES / "fsync-4096-7.3.8.img.xz",
            "9c3f6af10135d2c45bd3bb31aa5aef641000b942120cd0d3479ae3f8bcc4f2f6",
            "F2FS Fsync 4K"),
    UUID("398fdf01-db5b-46aa-9619-cc91bf8ded34"),
    UUID("377d022e-f252-467c-a095-6db3383a99d4"),
    UUID("dab5221b-690f-4335-8769-8f484fe4ff32"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
FSYNC16 = DiskLayout(
    "fsync-16384-7.3.8",
    Fixture(FIXTURES / "fsync-16384-7.3.8.img.xz",
            "c0053e4732e7cdee06eead7fff929896ea4eb434da51afd753aff6a22b6a04de",
            "F2FS Fsync 16K"),
    UUID("c8656551-e792-41c8-bf67-718f14c71237"),
    UUID("364f80d2-5989-4d98-8719-c43bd1153e94"),
    UUID("fa1dd1ed-cba9-411f-a617-a0c30a111a02"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
FSYNC_BAD = DiskLayout(
    "fsync-bad",
    Fixture(FSYNC4.fixture.path,
            "f555d76ac0335785fb8133b6e6adc5c8727af0401e9206a41f2f4f421548105e",
            "F2FS Fsync Bad CRC"),
    UUID("ee4ba0c0-60a1-49cb-973f-3f9cbb145696"),
    UUID("6cf07592-4010-49b6-b052-c19edb905dc3"),
    UUID("d333788b-f5ba-4151-8f86-cc2fa1ac089a"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
REPLAY = DiskLayout(
    "replay-7.3.8",
    Fixture(FIXTURES / "replay-7.3.8.img.gz",
            "d068df318c5cc982281ce829cf2cc94b0c955bfcebd0d41f2743ebc99d9a345b",
            "F2FS Multi-segment Replay"),
    UUID("be483fed-9679-42d8-9665-06e082c9044f"),
    UUID("48cf1b03-4e71-4765-83bf-7510d4ab37be"),
    UUID("b414a4a3-e5eb-4318-a161-6e5f0b4011ab"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
REPLAY_CONFLICT = DiskLayout(
    "replay-conflict-7.3.8",
    Fixture(REPLAY.fixture.path,
            "e8515fb51650cd2c70fc73cf9c62196a4be7d333f868d83282028a173a5b7955",
            "F2FS Duplicate Replay Claim"),
    UUID("46a0aca8-55bd-47a4-8ef5-1f935942b1bc"),
    UUID("d71f2965-657d-44d5-9256-03953de08158"),
    UUID("4f4e1c90-2ff9-4e5e-96ad-8544d1739416"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
LOOKUP = DiskLayout(
    "lookup-7.3.8",
    Fixture(FIXTURES / "lookup-7.3.8.img.gz",
            "c221927dcfee6c7461ccef2132ff7670fedfda48fbb7b68c5899945f5272e4cc",
            "F2FS Lookup"),
    UUID("bf4491d3-4d4c-4303-b78a-747935600ad9"),
    UUID("12713ce5-4db3-4404-b092-036d91afc86a"),
    UUID("54069119-ade2-49dd-9130-0034773b0176"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
NAMES = DiskLayout(
    "names-7.3.8",
    Fixture(FIXTURES / "names-7.3.8.img.gz",
            "5ae15085883ea088683fe4672d9b9b9d7aebe963efe7b16488a3f5e074b22758",
            "F2FS Names"),
    UUID("8f8d4628-57cc-45a2-a343-6c18ac4cf212"),
    UUID("3dd445dd-314e-490b-84b4-c64f13c9a917"),
    UUID("c184ba37-aae5-40c4-bd03-482c018f4967"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)
LINKS_READ_ONLY = DiskLayout(
    "links-7.3.8",
    Fixture(FIXTURES / "links-7.3.8.img.gz",
            "a54b2eb37d28504821085d3efd5993b51ce8a5b8f7e560cf07f812e896d56307",
            "F2FS Links"),
    UUID("7bf6d25e-4808-4106-8d0c-7d2e61b95137"),
    UUID("aad0b984-5ab6-48ca-9f82-58d6c3fb518d"),
    UUID("2701225c-5556-46c1-be11-c9857667d63c"),
    GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
)


def validate(condition, description):
    if not condition:
        raise ValueError(f"Invalid {description}")


def protective_mbr():
    mbr = bytearray(SECTOR)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\x00\x02\x00", 0xEE,
                     b"\xff\xff\xff", 1, LAST_LBA)
    mbr[510:512] = b"\x55\xaa"
    return mbr


def partition_table(layout):
    entry = GPT_ENTRY.pack(PARTITION_TYPE.bytes_le, layout.partition_id.bytes_le,
                           FIRST_PARTITION, LAST_PARTITION, layout.attributes,
                           layout.fixture.partition_name.encode("utf-16-le"))
    return entry.ljust(COUNT * ENTRY_SIZE, b"\0")


def gpt_header(lba, other_lba, table_lba, table_crc, layout):
    header = bytearray(SECTOR)
    GPT_HEADER.pack_into(header, 0, b"EFI PART", 0x00010000, GPT_HEADER.size, 0, 0,
                         lba, other_lba, FIRST_USABLE, LAST_USABLE, layout.disk_id.bytes_le,
                         table_lba, COUNT, ENTRY_SIZE, table_crc)
    struct.pack_into("<I", header, 16, zlib.crc32(header[:GPT_HEADER.size]))
    return header


def vhd_footer(layout):
    footer = bytearray(SECTOR)
    VHD_FOOTER.pack_into(footer, 0, b"conectix", 2, 0x00010000, 0xffffffffffffffff,
                         0, b"f2ro", 0x00010000, b"Wi2k", DISK_LENGTH, DISK_LENGTH,
                         CYLINDERS, HEADS, SECTORS_PER_TRACK, 2, 0, layout.vhd_id.bytes, 0)
    struct.pack_into(">I", footer, 64, ~sum(footer) & 0xffffffff)
    return footer


def write_disk(path, layout=READ_ONLY):
    table = partition_table(layout)
    crc = zlib.crc32(table)
    with path.open("x+b") as disk:
        disk.write(protective_mbr())
        disk.write(gpt_header(1, LAST_LBA, 2, crc, layout))
        disk.write(table)
        disk.seek(PARTITION_OFFSET)
        decompress = lzma.open if layout.fixture.path.suffix == ".xz" else gzip.open
        with decompress(layout.fixture.path, "rb") as source:
            remaining = PARTITION_LENGTH
            original = hashlib.sha256()
            while remaining:
                block = source.read(min(remaining, MIB))
                validate(block, "fixture length")
                original.update(block)
                disk.write(block)
                remaining -= len(block)
            validate(not source.read(1), "fixture length")
        if layout in (FRAGMENTED, EXTERNAL_HOLE, PACKED_SCATTERED):
            sys.path.insert(0, str(Path(__file__).resolve().parent))
            from random_layout import external_hole, fragment, scatter_packed
            transform = {FRAGMENTED: fragment, EXTERNAL_HOLE: external_hole,
                         PACKED_SCATTERED: scatter_packed}[layout]
            image = transform(read_at(disk, PARTITION_OFFSET, PARTITION_LENGTH))
            disk.seek(PARTITION_OFFSET)
            disk.write(image)
        if layout == NOIC_CONFLICT:
            # The logged grow.bin inode now has a different generation.
            validate(original.hexdigest() == NOIC4.fixture.sha256, "inode source SHA-256")
            location = PARTITION_OFFSET + 4611 * 4096 + 68
            generation = read_at(disk, location, 4)
            validate(generation == read_at(disk, location - 2 * 4096, 4), "checkpoint generation")
            disk.seek(location)
            disk.write(bytes([generation[0] ^ 1]))
        if layout == EA_CONFLICT:
            # An xattr node of update.txt now claims to belong to stable.txt. It
            # is not the last one in the log, so no reset can explain it.
            validate(original.hexdigest() == EA4.fixture.sha256, "xattr source SHA-256")
            location = PARTITION_OFFSET + 4626 * 4096 - 20
            validate(read_at(disk, location, 4) == struct.pack("<I", 5), "external node owner")
            disk.seek(location)
            disk.write(struct.pack("<I", 11))
        if layout == FOLD_CONFLICT:
            # The checkpoint spelling now folds to the logged FILE-062009.txt.
            # The two keys already have the same TEA hash.
            validate(original.hexdigest() == FOLD4.fixture.sha256, "casefold source SHA-256")
            location = PARTITION_OFFSET + 34305 * 4096 - 16
            validate(read_at(disk, location, 15) == b"File-058145.txt", "checkpoint spelling")
            disk.seek(location)
            disk.write(b"file-062009.txt")
        if layout == DIRS_CONFLICT:
            # A checkpoint entry under a different name points to the
            # newly logged inode of replace.txt.
            validate(original.hexdigest() == DIRS4.fixture.sha256, "directory source SHA-256")
            location = PARTITION_OFFSET + 34304 * 4096 + 2164 + 4
            validate(read_at(disk, location, 4) == struct.pack("<I", 10007), "original file inode")
            disk.seek(location)
            disk.write(struct.pack("<I", 10009))
        if layout == CLAIMS_CONFLICT:
            # The last direct leaf now claims the first block of bulk.bin again.
            validate(original.hexdigest() == CLAIMS4.fixture.sha256, "claims source SHA-256")
            location = PARTITION_OFFSET + 4616 * 4096 + 190 * 4
            validate(read_at(disk, location, 4) == struct.pack("<I", 11776), "last data block")
            disk.seek(location)
            disk.write(struct.pack("<I", 34304))
        if layout == FSYNC_BAD:
            # Corrupt only the last inode checksum, beyond the old 768-record limit.
            validate(original.hexdigest() == FSYNC4.fixture.sha256, "fsync source SHA-256")
            location = PARTITION_OFFSET + 7709 * 4096 + 368
            validate(read_at(disk, location, 1) == b"\x78", "last inode checksum")
            disk.seek(location)
            disk.write(b"\x79")
        if layout == ORPHANS_CONFLICT:
            # Repeat the first orphan in the final block of the private copy.
            validate(original.hexdigest() == ORPHANS4.fixture.sha256, "orphan source SHA-256")
            location = PARTITION_OFFSET + 1027 * 4096
            validate(read_at(disk, location, 4) == struct.pack("<I", 2045), "last orphan")
            disk.seek(location)
            disk.write(struct.pack("<I", 5))
        if layout == READONLY16_CONFLICT:
            # In this private copy, make the direct node claim bulk.bin's
            # first inode-resident address a second time.
            validate(original.hexdigest() == READONLY16.fixture.sha256, "RO16 source SHA-256")
            location = PARTITION_OFFSET + 15869 * 16384
            validate(read_at(disk, location, 4) == struct.pack("<I", 7021), "original direct address")
            disk.seek(location)
            disk.write(struct.pack("<I", 3076))
        if layout == REPLAY_CONFLICT:
            validate(original.hexdigest() == REPLAY.fixture.sha256, "replay source SHA-256")
            # The last double-indirect leaf claims the first indirect
            # leaf's block. Only change the private copy under construction.
            location = PARTITION_OFFSET + 6286 * 4096 + 710 * 4
            validate(read_at(disk, location, 4) == struct.pack("<I", 6789), "original leaf")
            disk.seek(location)
            disk.write(struct.pack("<I", 6788))
        if layout == LZ4_BAD_HEADERS:
            # Only the new, unpublished disk receives these changes. The
            # physical offsets are specific to the exact pinned fixture.
            validate(original.hexdigest() == LZ4_READ_ONLY.fixture.sha256, "LZ4 source SHA-256")
            disk.seek(PARTITION_OFFSET + 10752 * 4096 + 4)
            disk.write(struct.pack("<I", 0xfaf8d9cc ^ 1))  # mixed.lz4 cluster 0 CRC
            disk.seek(PARTITION_OFFSET + 10757 * 4096)
            disk.write(struct.pack("<I", 8192))  # cluster 2 has only 8192 - 24 payload bytes
        if layout == ZSTD160:
            # make_zstd160_fixture.py re-encodes one 30-block cluster. Only
            # the first and last physical blocks differ on this pinned image.
            validate(original.hexdigest() == CLUSTERS.fixture.sha256, "cluster source SHA-256")
            with gzip.open(FIXTURES / "zstd-1.6.0-blocks.gz", "rb") as patch:
                for block_no in (6971, 7000):
                    disk.seek(PARTITION_OFFSET + block_no * 4096)
                    replacement = patch.read(4096)
                    validate(len(replacement) == 4096, "Zstd 1.6.0 block size")
                    disk.write(replacement)
                validate(not patch.read(1), "Zstd 1.6.0 block count")
        if layout == BAD_CLUSTERS:
            # Payload locations and original values are pinned to this one
            # fixture. Only write to the newly created, unpublished copy.
            validate(original.hexdigest() == CLUSTERS.fixture.sha256, "cluster source SHA-256")
            disk.seek(PARTITION_OFFSET + 6479 * 4096 + 4)
            disk.write(struct.pack("<I", 3582174409 ^ 1))  # LZ4HC level 12 CRC
            disk.seek(PARTITION_OFFSET + 6971 * 4096 + 24)
            disk.write(bytes([0x28 ^ 1]))  # Zstd frame magic, no cluster checksum
            disk.seek(PARTITION_OFFSET + 7001 * 4096)
            disk.write(struct.pack("<I", 0xffffffff))  # Zstd stored length
        if layout == BAD_LZ4_TOKENS:
            # Only edit the raw LZ4 payloads in two clusters without CRCs
            # on the verified, unpublished copy. Offsets are partition-relative.
            validate(original.hexdigest() == CLUSTERS.fixture.sha256, "cluster source SHA-256")
            for offset, expected, replacement in (
                (26537778, b"\x7e\x00", b"\x00\x00"),  # lz4hc-9.cmp second match offset
                (28436233, b"\x50", b"\x51"),  # lz4hc-16.cmp final literal token
            ):
                position = PARTITION_OFFSET + offset
                validate(read_at(disk, position, len(expected)) == expected, "original LZ4 token bytes")
                disk.seek(position)
                disk.write(replacement)
        if layout == COMBINED_CORRUPT:
            # Same first literal as test_combined.check_integrity. Keep the
            # LZ4 stream and its CRC valid, leaving only fs-verity to reject it.
            validate(original.hexdigest() == COMBINED.fixture.sha256, "combined source SHA-256")
            start = PARTITION_OFFSET + 109051904
            length, checksum = struct.unpack("<II", read_at(disk, start, 8))
            validate((length, checksum) == (36145, 0x0aaaeb81), "lz4.cmp cluster header")
            payload = bytearray(read_at(disk, start + 24, length))
            validate(payload[142] == 0xc2, "lz4.cmp first literal")
            payload[142] ^= 1
            checksum = zlib.crc32(payload, 0xf2f52010 ^ 0xffffffff) ^ 0xffffffff
            disk.seek(start + 4)
            disk.write(struct.pack("<I", checksum))
            disk.seek(start + 24 + 142)
            disk.write(payload[142:143])
        if layout == INODE_ERRORS:
            # Clear the link counts of crowded/entry-120.txt and folder. Both
            # names stay in their directories, ahead of intact entries.
            validate(original.hexdigest() == SAMPLE.sha256, "sample source SHA-256")
            for block_no, links in ((6780, 1), (6658, 2)):
                location = PARTITION_OFFSET + block_no * 4096 + 12
                validate(read_at(disk, location, 4) == struct.pack("<I", links), "original link count")
                disk.seek(location)
                disk.write(bytes(4))
        if layout == VERITY_CORRUPT:
            # Offsets come from the mapped Linux 7.3.8 fixture. Change only
            # the two indicated payload bytes on the unpublished copy.
            validate(original.hexdigest() == VERITY_READ_ONLY.fixture.sha256, "verity source SHA-256")
            for offset, expected in (
                (73478181, 0x54),  # sha256.bin data block 19, byte 37
                (74285069, 0x9c),  # sha512.bin root hash block, byte 13
            ):
                position = PARTITION_OFFSET + offset
                validate(read_at(disk, position, 1) == bytes([expected]), "original verity byte")
                disk.seek(position)
                disk.write(bytes([expected ^ 1]))
        disk.seek((LAST_LBA - TABLE_SECTORS) * SECTOR)
        disk.write(table)
        disk.write(gpt_header(LAST_LBA, 1, LAST_LBA - TABLE_SECTORS, crc, layout))
        disk.write(vhd_footer(layout))


def read_at(disk, offset, length):
    disk.seek(offset)
    data = disk.read(length)
    validate(len(data) == length, "disk length")
    return data


def validate_gpt(disk, lba, other_lba, table_lba, layout):
    header = bytearray(read_at(disk, lba * SECTOR, SECTOR))
    (signature, revision, header_size, header_crc, reserved, current, alternate,
     first, last, disk_id, entries_lba, entries, entry_size, table_crc) = GPT_HEADER.unpack_from(header)
    validate((signature, revision, header_size, reserved) == (b"EFI PART", 0x10000, 92, 0),
             f"GPT header at LBA {lba}")
    struct.pack_into("<I", header, 16, 0)
    validate(zlib.crc32(header[:header_size]) == header_crc, f"GPT header CRC at LBA {lba}")
    validate((current, alternate, first, last, entries_lba, entries, entry_size)
             == (lba, other_lba, FIRST_USABLE, LAST_USABLE, table_lba, COUNT, ENTRY_SIZE),
             f"GPT layout at LBA {lba}")
    validate(disk_id == layout.disk_id.bytes_le, f"GPT disk GUID at LBA {lba}")
    table = read_at(disk, entries_lba * SECTOR, entries * entry_size)
    validate(zlib.crc32(table) == table_crc, f"GPT table CRC at LBA {entries_lba}")
    return table


def validate_disk(path, layout=READ_ONLY):
    validate(path.stat().st_size == DISK_LENGTH + SECTOR, "fixed VHD file size")
    with path.open("rb") as disk:
        mbr = read_at(disk, 0, SECTOR)
        validate(mbr[510:] == b"\x55\xaa" and mbr[450] == 0xee
                 and struct.unpack_from("<II", mbr, 454) == (1, LAST_LBA)
                 and not any(mbr[462:510]), "protective MBR")
        primary = validate_gpt(disk, 1, LAST_LBA, 2, layout)
        backup = validate_gpt(disk, LAST_LBA, 1, LAST_LBA - TABLE_SECTORS, layout)
        validate(primary == backup and not any(primary[ENTRY_SIZE:]), "partition table copies")
        p_type, p_id, first, last, attrs, name = GPT_ENTRY.unpack_from(primary)
        validate((p_type, p_id, attrs) == (PARTITION_TYPE.bytes_le, layout.partition_id.bytes_le, layout.attributes)
                 and name.decode("utf-16-le").rstrip("\0") == layout.fixture.partition_name,
                 "partition identity")
        validate((first, last) == (FIRST_PARTITION, LAST_PARTITION) and FIRST_USABLE <= first <= last <= LAST_USABLE,
                 "partition range")
        disk.seek(first * SECTOR)
        digest = hashlib.sha256()
        for _ in range(PARTITION_LENGTH // MIB):
            data = disk.read(MIB)
            validate(len(data) == MIB, "partition length")
            digest.update(data)
        validate(digest.hexdigest() == layout.fixture.sha256, "F2FS partition SHA-256")
        footer = bytearray(read_at(disk, DISK_LENGTH, SECTOR))
        (cookie, features, version, offset, _, _, _, _, original, current, cylinders,
         heads, track, disk_type, checksum, unique_id, saved) = VHD_FOOTER.unpack_from(footer)
        struct.pack_into(">I", footer, 64, 0)
        validate(checksum == (~sum(footer) & 0xffffffff), "VHD footer checksum")
        validate((cookie, features, version, offset, disk_type, unique_id, saved)
                 == (b"conectix", 2, 0x00010000, 0xffffffffffffffff, 2, layout.vhd_id.bytes, 0)
                 and not any(footer[VHD_FOOTER.size:]), "fixed VHD footer")
        validate(original == current == DISK_LENGTH == cylinders * heads * track * SECTOR,
                 "VHD geometry and capacities")
        disk.seek(0)
        return hashlib.file_digest(disk, "sha256").hexdigest()


def verify_copy(original, manifest_path, copy, layout):
    """Check both files against the creation-time digest without mounting either."""
    validate(original.is_file() and copy.is_file(), "original or test copy")
    validate(not original.samefile(copy), "test copy (same file as original)")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    validate(isinstance(manifest, dict) and manifest.get("vhd") == original.name
             and manifest.get("partition_sha256") == layout.fixture.sha256
             and manifest.get("partition_guid") == str(layout.partition_id)
             and manifest.get("disk_guid") == str(layout.disk_id), "fixture manifest")
    before = validate_disk(original, layout)
    validate(before == manifest.get("vhd_sha256"), "original VHD SHA-256")
    after = validate_disk(copy, layout)
    validate(after == before, "test copy VHD SHA-256")
    print(f"PASS {layout.stem} GPT, partition, footer and full VHD SHA-256 {after}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, default=ROOT / ".lab" / "hyperv" / "disks")
    parser.add_argument("--verify-copy", type=Path, metavar="VHD",
                        help="Read-only check of a detached copy against the original in --output-dir.")
    options = parser.add_mutually_exclusive_group()
    options.add_argument("--writable-backing", dest="layout", action="store_const", const=WRITABLE_BACKING,
                         help="Create a separate Linux 7.3.8 test image without the GPT read-only attribute.")
    options.add_argument("--sample", dest="layout", action="store_const", const=SAMPLE_READ_ONLY,
                         help="Create a read-only VHD with the 247-file F2FS sample.")
    options.add_argument("--external-hole", dest="layout", action="store_const", const=EXTERNAL_HOLE,
                         help="Remove one data block below the first indirect node of large.bin.")
    options.add_argument("--fragmented", dest="layout", action="store_const", const=FRAGMENTED,
                         help="Interleave 8 MiB of the sample's large.bin across four segments.")
    options.add_argument("--inode-errors", dest="layout", action="store_const", const=INODE_ERRORS,
                         help="Damage one file inode and one directory inode in the sample.")
    options.add_argument("--casefold", dest="layout", action="store_const", const=CASEFOLD_READ_ONLY,
                         help="Create a read-only Linux 7.3.8 disk with casefold directories.")
    options.add_argument("--xattr", dest="layout", action="store_const", const=XATTR_READ_ONLY,
                         help="Create a read-only Linux 7.3.8 disk with extended attributes.")
    options.add_argument("--verity", dest="layout", action="store_const", const=VERITY_READ_ONLY,
                         help="Create a read-only Linux 7.3.8 fs-verity test disk.")
    options.add_argument("--verity-corrupt", dest="layout", action="store_const", const=VERITY_CORRUPT,
                         help="Corrupt one data byte and one tree byte on a distinct test disk.")
    options.add_argument("--readonly-layout", dest="layout", action="store_const", const=READONLY_LAYOUT,
                         help="Create a Linux 7.3.8 test disk with the F2FS read-only layout.")
    options.add_argument("--readonly16", dest="layout", action="store_const", const=READONLY16,
                         help="Create a 16 KiB read-only layout without an SSA.")
    options.add_argument("--readonly16-packed", dest="layout", action="store_const", const=READONLY16_PACKED,
                         help="Use packed checkpoint summaries on a 16 KiB read-only layout.")
    options.add_argument("--readonly16-conflict", dest="layout", action="store_const", const=READONLY16_CONFLICT,
                         help="Duplicate a data address on a disposable 16 KiB read-only layout.")
    options.add_argument("--orphans4", dest="layout", action="store_const", const=ORPHANS4,
                         help="4K multi-block orphan checkpoint")
    options.add_argument("--orphans16", dest="layout", action="store_const", const=ORPHANS16,
                         help="16K multi-block orphan checkpoint")
    options.add_argument("--orphans-conflict", dest="layout", action="store_const", const=ORPHANS_CONFLICT,
                         help="duplicate orphan across checkpoint blocks")
    options.add_argument("--noic4", dest="layout", action="store_const", const=NOIC4,
                         help="4K replay without extra inode attributes")
    options.add_argument("--noic16", dest="layout", action="store_const", const=NOIC16,
                         help="16K replay without inode checksums")
    options.add_argument("--noic-conflict", dest="layout", action="store_const", const=NOIC_CONFLICT,
                         help="mismatched generation on a logged inode")
    options.add_argument("--ea4", dest="layout", action="store_const", const=EA4,
                         help="4K external xattr replay")
    options.add_argument("--ea16", dest="layout", action="store_const", const=EA16,
                         help="16K external xattr replay")
    options.add_argument("--ea-conflict", dest="layout", action="store_const", const=EA_CONFLICT,
                         help="wrong owner on a logged external xattr node")
    options.add_argument("--fold4", dest="layout", action="store_const", const=FOLD4,
                         help="4K casefold directory replay")
    options.add_argument("--fold16", dest="layout", action="store_const", const=FOLD16,
                         help="16K casefold directory replay")
    options.add_argument("--fold-conflict", dest="layout", action="store_const", const=FOLD_CONFLICT,
                         help="ambiguous checkpoint and log spellings in a casefold directory")
    options.add_argument("--dirs4", dest="layout", action="store_const", const=DIRS4,
                         help="4K replay in a directory with 10002 checkpoint entries")
    options.add_argument("--dirs16", dest="layout", action="store_const", const=DIRS16,
                         help="16K replay in a directory with 10002 checkpoint entries")
    options.add_argument("--dirs-conflict", dest="layout", action="store_const", const=DIRS_CONFLICT,
                         help="unexpected checkpoint alias for a newly logged inode")
    options.add_argument("--claims4", dest="layout", action="store_const", const=CLAIMS4,
                         help="4K fsync data across fourteen segments")
    options.add_argument("--claims16", dest="layout", action="store_const", const=CLAIMS16,
                         help="16K fsync data across fourteen segments")
    options.add_argument("--claims-conflict", dest="layout", action="store_const", const=CLAIMS_CONFLICT,
                         help="duplicate data block at the end of a replayed file")
    options.add_argument("--fsync4", dest="layout", action="store_const", const=FSYNC4,
                         help="4K multi-segment fsync log with 1052 records")
    options.add_argument("--fsync16", dest="layout", action="store_const", const=FSYNC16,
                         help="16K multi-segment fsync log with 1052 records")
    options.add_argument("--fsync-bad", dest="layout", action="store_const", const=FSYNC_BAD,
                         help="damaged final inode in a long fsync log")
    options.add_argument("--packed-ssa", dest="layout", action="store_const", const=PACKED_SSA,
                         help="Create a 256 MiB F2FS packed SSA test partition with 16 KiB blocks.")
    options.add_argument("--packed-scattered", dest="layout", action="store_const", const=PACKED_SCATTERED,
                         help="Scatter 32 MiB of bulk.bin on a 16 KiB packed SSA test partition.")
    options.add_argument("--plain-ssa", dest="layout", action="store_const", const=PLAIN_SSA,
                         help="Create a 256 MiB F2FS ordinary SSA test partition with 16 KiB blocks.")
    options.add_argument("--wide", dest="layout", action="store_const", const=WIDE,
                         help="Create a 16 KiB F2FS volume with compressed and fs-verity files.")
    options.add_argument("--combined", dest="layout", action="store_const", const=COMBINED,
                         help="Create a 16 KiB F2FS volume with fs-verity on compressed files.")
    options.add_argument("--combined-corrupt", dest="layout", action="store_const", const=COMBINED_CORRUPT,
                         help="Change an LZ4 literal and refresh its CRC while retaining the original Merkle tree.")
    options.add_argument("--recovery", dest="layout", action="store_const", const=RECOVERY,
                         help="Wrap the unmodified Linux crash image with orphan and fsync records.")
    options.add_argument("--remount", dest="layout", action="store_const", const=REMOUNT,
                         help="Wrap a clean checkpoint with later fsync records from a Linux remount.")
    options.add_argument("--replay", dest="layout", action="store_const", const=REPLAY,
                         help="Create the multi-segment Linux 7.3.8 crash disk.")
    options.add_argument("--replay-conflict", dest="layout", action="store_const", const=REPLAY_CONFLICT,
                         help="Create a separate disk with a conflicting recovery block claim.")
    options.add_argument("--lookup", dest="layout", action="store_const", const=LOOKUP,
                         help="Create a large Linux 7.3.8 directory with three aliases.")
    options.add_argument("--names", dest="layout", action="store_const", const=NAMES,
                         help="Create a Linux 7.3.8 disk with names that Windows cannot represent.")
    options.add_argument("--many", type=Path, metavar="WORKDIR",
                         help="Pack the optional large directory from make_lookup_fixture.py --many.")
    options.add_argument("--walk", type=Path, metavar="WORKDIR",
                         help="Pack the optional 688,196 names from make_lookup_fixture.py --walk.")
    options.add_argument("--small", type=Path, metavar="WORKDIR",
                         help="Pack the optional NTFS copy source from make_lookup_fixture.py --small.")
    options.add_argument("--links", dest="layout", action="store_const", const=LINKS_READ_ONLY,
                         help="Create a read-only Linux 7.3.8 disk with hard and symbolic links.")
    options.add_argument("--lz4", dest="layout", action="store_const", const=LZ4_READ_ONLY,
                         help="Create a read-only Linux 7.3.8 LZ4 test disk.")
    options.add_argument("--lzo", dest="layout", action="store_const", const=LZO_READ_ONLY,
                         help="Create a read-only Linux 7.3.8 LZO and LZO-RLE test disk.")
    options.add_argument("--lz4-bad-headers", dest="layout", action="store_const", const=LZ4_BAD_HEADERS,
                         help="Dedicated negative test with bad cluster CRC and length on a new disk.")
    options.add_argument("--clusters", dest="layout", action="store_const", const=CLUSTERS,
                         help="Linux 7.3.8 LZ4, LZ4HC and Zstd at multiple cluster sizes.")
    options.add_argument("--zero-slots", dest="layout", action="store_const", const=ZERO_SLOTS,
                         help="The first cluster is mapped from a direct node instead of the inode.")
    options.add_argument("--zstd160", dest="layout", action="store_const", const=ZSTD160,
                         help="Linux cluster fixture with one frame recompressed using Zstd 1.6.0.")
    options.add_argument("--bad-clusters", dest="layout", action="store_const", const=BAD_CLUSTERS,
                         help="A separate test disk with a bad LZ4HC CRC, Zstd frame and Zstd length.")
    options.add_argument("--bad-lz4-tokens", dest="layout", action="store_const", const=BAD_LZ4_TOKENS,
                         help="A separate test disk with zero LZ4 match offset and nonzero final nibble.")
    parser.set_defaults(layout=READ_ONLY)
    args = parser.parse_args()
    layout = args.layout
    if args.many or args.small or args.walk:
        work = (args.many or args.small or args.walk).resolve()
        stem = "many-7.3.8" if args.many else "small-7.3.8" if args.small else "walk-7.3.8"
        digest = (work / f"{stem}.sha256").read_text(encoding="ascii").strip()
        if len(digest) != 64 or any(ch not in "0123456789abcdef" for ch in digest):
            parser.error("invalid directory fixture SHA-256")
    if args.small:
        layout = DiskLayout(
            stem, Fixture(work / f"{stem}.img.gz", digest, "F2FS Small"),
            UUID("6245aab3-26d7-4ce4-986a-d710243f0875"),
            UUID("ddef4d0c-954c-42ac-8f59-69a70a3241f0"),
            UUID("1bc390f5-0894-4730-be7b-22c065024ce1"),
            GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
        )
        configure_geometry(128 * MIB, 17)
    elif args.walk:
        layout = DiskLayout(
            stem, Fixture(work / f"{stem}.img.gz", digest, "F2FS Walk"),
            UUID("2853ae00-e39a-4750-acc5-6d0be5dd4cb9"),
            UUID("eee6c663-a387-4ef4-8263-161ae7415c92"),
            UUID("535fa365-382c-4088-ba21-e8f05750e1e1"),
            GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
        )
        configure_geometry(256 * MIB, 63)
    elif args.many:
        layout = DiskLayout(
            stem, Fixture(work / f"{stem}.img.gz", digest, "F2FS Many"),
            UUID("2621854e-4b38-41ab-a851-0b26de98de26"),
            UUID("ed6208b6-8e87-4448-a511-bb507dc66de2"),
            UUID("09ea7c63-57da-49c7-8e68-54e3ccbf041f"),
            GPT_READ_ONLY | GPT_NO_DRIVE_LETTER,
        )
        configure_geometry(256 * MIB, 63)
    elif layout in (CLAIMS16, DIRS16, FOLD16, EA16, NOIC16):
        configure_geometry(512 * MIB, 63)
    elif layout in (PACKED_SSA, PACKED_SCATTERED, PLAIN_SSA, WIDE, COMBINED, COMBINED_CORRUPT,
                    READONLY16, READONLY16_PACKED,
                    READONLY16_CONFLICT, ORPHANS4, ORPHANS16, ORPHANS_CONFLICT, FSYNC4, FSYNC16, FSYNC_BAD,
                    CLAIMS4, CLAIMS_CONFLICT, DIRS4, DIRS_CONFLICT, FOLD4, FOLD_CONFLICT, EA4, EA_CONFLICT,
                    NOIC4, NOIC_CONFLICT):
        # The larger fixtures require 63 sectors per track under the VHD CHS rules.
        configure_geometry(256 * MIB, 63)
    else:
        configure_geometry(128 * MIB, 17)
    output = args.output_dir.resolve()
    vhd_path = output / f"{layout.stem}.vhd"
    manifest_path = output / f"{layout.stem}.json"
    if args.verify_copy is not None:
        try:
            verify_copy(vhd_path, manifest_path, args.verify_copy, layout)
        except (OSError, ValueError) as error:
            parser.error(str(error))
        return
    output.mkdir(parents=True, exist_ok=True)
    if any(os.path.lexists(path) for path in (vhd_path, manifest_path)):
        parser.error("the VHD or manifest already exists")
    # Publish only complete files. Hard links hold the no-overwrite guarantee if
    # two invocations race after the existence check.
    with tempfile.TemporaryDirectory(dir=output) as staging:
        staged_vhd = Path(staging) / vhd_path.name
        staged_manifest = Path(staging) / manifest_path.name
        write_disk(staged_vhd, layout)
        vhd_sha256 = validate_disk(staged_vhd, layout)
        manifest = {
            "vhd": vhd_path.name,
            "vhd_sha256": vhd_sha256,
            "virtual_disk_bytes": DISK_LENGTH,
            "sector_bytes": SECTOR,
            "disk_guid": str(layout.disk_id),
            "partition_guid": str(layout.partition_id),
            "partition_type_guid": str(PARTITION_TYPE),
            "partition_name": layout.fixture.partition_name,
            "partition_attributes": f"0x{layout.attributes:016x}",
            "partition_offset": PARTITION_OFFSET,
            "partition_length": PARTITION_LENGTH,
            "partition_sha256": layout.fixture.sha256,
        }
        metadata = json.dumps(manifest, indent=2) + "\n"
        staged_manifest.write_text(metadata, encoding="utf-8")
        os.link(staged_vhd, vhd_path)
        try:
            os.link(staged_manifest, manifest_path)
        except OSError:
            if vhd_path.exists() and os.path.samefile(staged_vhd, vhd_path):
                vhd_path.unlink()
            raise
    print(metadata, end="")


if __name__ == "__main__":
    main()
