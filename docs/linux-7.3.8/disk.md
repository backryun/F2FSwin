# Linux 7.3.8 F2FS 디스크 구조 및 필드

[구현 현황으로 돌아가기](README.md)

기본 헤더의 구조체 25개와 확장 속성·ACL·압축·verity 구조체 7개, 총 183개 필드 선언을 추출했다. 4 KiB 페이지에서 각 구조체의 시작을 0으로 둔다. 단위는 바이트다. 숫자는 리틀 엔디언이다. 같은 위치가 반복되면 union의 대안이다. 길이 0 또는 가변 배열은 고정 크기에 포함하지 않는다. 구조체의 고정 크기는 디스크 소비량과 다를 수 있다.

| 번호 | 구조체 | 고정 크기 | 역할 | 원본 |
|---|---|---:|---|---|
| D01 | [f2fs_device](#d01) | 68 | 장치별 경로와 세그먼트 수. 여러 장치에 걸친 주소 변환에 사용. | [f2fs_fs.h L66](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n66) |
| D02 | [f2fs_super_block](#d02) | 3072 | 볼륨의 배치 기준. 블록 0과 1의 각 +1024에 복제된다. UUID, 기능, 영역 크기와 위치를 담는다. | [f2fs_fs.h L116](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n116) |
| D03 | [f2fs_checkpoint](#d03) | 192 | 두 체크포인트 팩 중 일관된 최신 세대를 선택한다. 고정 헤더 뒤에 비트맵과 CRC가 온다. | [f2fs_fs.h L186](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n186) |
| D04 | [f2fs_orphan_block](#d04) | 4096 | 삭제됐지만 열린 채로 남은 inode의 복구 목록. 한 블록에 최대 1,020개. | [f2fs_fs.h L229](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n229) |
| D05 | [f2fs_extent](#d05) | 12 | 논리 시작, 물리 시작, 연속 길이. inode 안의 빠른 경로이며 주소 트리로 대체 가능하다. | [f2fs_fs.h L241](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n241) |
| D06 | [node_footer](#d06) | 24 | 노드 식별자와 소유자, 플래그, 체크포인트 세대와 다음 블록. 노드의 마지막 24바이트. | [f2fs_fs.h L254](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n254) |
| D07 | [f2fs_inode](#d07) | 4072 | 파일 메타데이터. 360부터 추가 속성과 주소가 겹치며 마지막 5개 NID는 직접 2개, 간접 2개, 이중 간접 1개다. | [f2fs_fs.h L293](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n293) |
| D08 | [direct_node](#d08) | 4072 | 데이터 블록 주소 1,018개. 예약 값은 일반 주소와 구분한다. | [f2fs_fs.h L348](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n348) |
| D09 | [indirect_node](#d09) | 4072 | 하위 노드를 가리키는 NID 1,018개. 주소를 얻으려면 NAT를 거친다. | [f2fs_fs.h L352](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n352) |
| D10 | [f2fs_node](#d10) | 4096 | inode 또는 직접·간접 노드와 공통 푸터를 묶은 블록. | [f2fs_fs.h L365](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n365) |
| D11 | [f2fs_nat_entry](#d11) | 9 | NID가 속한 inode와 실제 노드 블록 위치, 재사용 구분용 버전. | [f2fs_fs.h L380](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n380) |
| D12 | [f2fs_nat_block](#d12) | 4095 | NAT 항목 455개와 블록 끝 1바이트 여유. 테이블 세그먼트마다 복제본을 선택한다. | [f2fs_fs.h L386](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n386) |
| D13 | [f2fs_sit_entry](#d13) | 74 | 세그먼트 종류와 유효 블록 수, 512비트 유효성 지도, 수정 시각. | [f2fs_fs.h L421](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n421) |
| D14 | [f2fs_sit_block](#d14) | 4070 | SIT 항목 55개. 구조체 뒤 26바이트는 엔트리에 포함되지 않는다. | [f2fs_fs.h L427](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n427) |
| D15 | [f2fs_summary](#d15) | 7 | 블록을 소유 노드로 역추적한다. 데이터 요약일 때 버전 및 노드 내 오프셋을 쓴다. | [f2fs_fs.h L452](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n452) |
| D16 | [summary_footer](#d16) | 5 | 요약 블록 끝의 노드/데이터 구분과 체크섬 필드. | [f2fs_fs.h L467](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n467) |
| D17 | [nat_journal_entry](#d17) | 13 | NID와 갱신된 NAT 항목. 활성 NAT 페이지보다 먼저 조회한다. | [f2fs_fs.h L481](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n481) |
| D18 | [nat_journal](#d18) | 0 | 가변 배열. 4 KiB 요약에서는 최대 38개이며 개수 필드는 바깥 저널에 있다. | [f2fs_fs.h L494](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n494) |
| D19 | [sit_journal_entry](#d19) | 78 | 세그먼트 번호와 갱신된 SIT 항목. | [f2fs_fs.h L498](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n498) |
| D20 | [sit_journal](#d20) | 0 | 가변 배열. 4 KiB 요약에서는 최대 6개이며 개수 필드는 바깥 저널에 있다. | [f2fs_fs.h L511](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n511) |
| D21 | [f2fs_extra_info](#d21) | 8 | 누적 쓰기량 등을 위한 요약 내 추가 정보. | [f2fs_fs.h L515](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n515) |
| D22 | [f2fs_journal](#d22) | 10 | 같은 위치가 NAT, SIT 또는 부가 정보로 해석된다. 4 KiB 요약에서는 실제 507바이트를 쓴다. | [f2fs_fs.h L520](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n520) |
| D23 | [f2fs_summary_block](#d23) | 0 | 4 KiB일 때 7×512바이트 항목, 507바이트 저널, 5바이트 푸터. C 선언은 길이 0인 자리표시자다. | [f2fs_fs.h L556](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n556) |
| D24 | [f2fs_dir_entry](#d24) | 11 | 파일명 해시, inode 번호, 이름 바이트 수와 유형. 이름 자체는 뒤의 별도 슬롯에 있다. | [f2fs_fs.h L610](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n610) |
| D25 | [f2fs_dentry_block](#d25) | 4096 | 27바이트 비트맵, 3바이트 간격, 214개 엔트리와 214개 이름 슬롯. | [f2fs_fs.h L618](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.3.8#n618) |
| D26 | [f2fs_xattr_header](#d26) | 24 | 인라인 및 외부 노드의 확장 속성 영역. magic은 0xF2F52011. | [xattr.h L42](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/xattr.h?h=v7.3.8#n42) |
| D27 | [f2fs_xattr_entry](#d27) | 4 | 이름 뒤에 값이 이어진다. 전체 길이를 4바이트 단위로 올리며 0인 헤더가 끝을 나타낸다. | [xattr.h L48](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/xattr.h?h=v7.3.8#n48) |
| D28 | [f2fs_acl_entry](#d28) | 8 | 사용자·그룹 ID가 필요한 POSIX ACL 항목. | [acl.h L19](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/acl.h?h=v7.3.8#n19) |
| D29 | [f2fs_acl_entry_short](#d29) | 4 | 별도 ID가 없는 POSIX ACL 항목. | [acl.h L25](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/acl.h?h=v7.3.8#n25) |
| D30 | [f2fs_acl_header](#d30) | 4 | POSIX ACL 형식 버전 1. | [acl.h L30](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/acl.h?h=v7.3.8#n30) |
| D31 | [compress_data](#d31) | 24 | 클러스터 압축 데이터의 길이와 선택적 체크섬. LZO, LZ4, Zstd, LZO-RLE를 구분한다. | [f2fs.h L1658](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.3.8#n1658) |
| D32 | [fsverity_descriptor_location](#d32) | 16 | verity 확장 속성에 기록한 설명자 주소. 해시 트리는 파일 크기를 64 KiB 경계로 올린 위치에서 시작한다. | [verity.c L113](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/verity.c?h=v7.3.8#n113) |

<a id="d01"></a>
## D01 · f2fs_device

장치별 경로와 세그먼트 수. 여러 장치에 걸친 주소 변환에 사용.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `path` | 0 | 64 | `__u8[MAX_PATH_LEN]` |
| `total_segments` | 64 | 4 | `__le32` |

<a id="d02"></a>
## D02 · f2fs_super_block

볼륨의 배치 기준. 블록 0과 1의 각 +1024에 복제된다. UUID, 기능, 영역 크기와 위치를 담는다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `magic` | 0 | 4 | `__le32` |
| `major_ver` | 4 | 2 | `__le16` |
| `minor_ver` | 6 | 2 | `__le16` |
| `log_sectorsize` | 8 | 4 | `__le32` |
| `log_sectors_per_block` | 12 | 4 | `__le32` |
| `log_blocksize` | 16 | 4 | `__le32` |
| `log_blocks_per_seg` | 20 | 4 | `__le32` |
| `segs_per_sec` | 24 | 4 | `__le32` |
| `secs_per_zone` | 28 | 4 | `__le32` |
| `checksum_offset` | 32 | 4 | `__le32` |
| `block_count` | 36 | 8 | `__le64` |
| `section_count` | 44 | 4 | `__le32` |
| `segment_count` | 48 | 4 | `__le32` |
| `segment_count_ckpt` | 52 | 4 | `__le32` |
| `segment_count_sit` | 56 | 4 | `__le32` |
| `segment_count_nat` | 60 | 4 | `__le32` |
| `segment_count_ssa` | 64 | 4 | `__le32` |
| `segment_count_main` | 68 | 4 | `__le32` |
| `segment0_blkaddr` | 72 | 4 | `__le32` |
| `cp_blkaddr` | 76 | 4 | `__le32` |
| `sit_blkaddr` | 80 | 4 | `__le32` |
| `nat_blkaddr` | 84 | 4 | `__le32` |
| `ssa_blkaddr` | 88 | 4 | `__le32` |
| `main_blkaddr` | 92 | 4 | `__le32` |
| `root_ino` | 96 | 4 | `__le32` |
| `node_ino` | 100 | 4 | `__le32` |
| `meta_ino` | 104 | 4 | `__le32` |
| `uuid` | 108 | 16 | `__u8[16]` |
| `volume_name` | 124 | 1024 | `__le16[MAX_VOLUME_NAME]` |
| `extension_count` | 1148 | 4 | `__le32` |
| `extension_list` | 1152 | 512 | `__u8[F2FS_MAX_EXTENSION][F2FS_EXTENSION_LEN]` |
| `cp_payload` | 1664 | 4 | `__le32` |
| `version` | 1668 | 256 | `__u8[VERSION_LEN]` |
| `init_version` | 1924 | 256 | `__u8[VERSION_LEN]` |
| `feature` | 2180 | 4 | `__le32` |
| `encryption_level` | 2184 | 1 | `__u8` |
| `encrypt_pw_salt` | 2185 | 16 | `__u8[16]` |
| `devs` | 2201 | 544 | `struct f2fs_device[MAX_DEVICES]` |
| `qf_ino` | 2745 | 12 | `__le32[F2FS_MAX_QUOTAS]` |
| `hot_ext_count` | 2757 | 1 | `__u8` |
| `s_encoding` | 2758 | 2 | `__le16` |
| `s_encoding_flags` | 2760 | 2 | `__le16` |
| `s_stop_reason` | 2762 | 32 | `__u8[MAX_STOP_REASON]` |
| `s_errors` | 2794 | 16 | `__u8[MAX_F2FS_ERRORS]` |
| `reserved` | 2810 | 258 | `__u8[258]` |
| `crc` | 3068 | 4 | `__le32` |

<a id="d03"></a>
## D03 · f2fs_checkpoint

두 체크포인트 팩 중 일관된 최신 세대를 선택한다. 고정 헤더 뒤에 비트맵과 CRC가 온다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `checkpoint_ver` | 0 | 8 | `__le64` |
| `user_block_count` | 8 | 8 | `__le64` |
| `valid_block_count` | 16 | 8 | `__le64` |
| `rsvd_segment_count` | 24 | 4 | `__le32` |
| `overprov_segment_count` | 28 | 4 | `__le32` |
| `free_segment_count` | 32 | 4 | `__le32` |
| `cur_node_segno` | 36 | 32 | `__le32[MAX_ACTIVE_NODE_LOGS]` |
| `cur_node_blkoff` | 68 | 16 | `__le16[MAX_ACTIVE_NODE_LOGS]` |
| `cur_data_segno` | 84 | 32 | `__le32[MAX_ACTIVE_DATA_LOGS]` |
| `cur_data_blkoff` | 116 | 16 | `__le16[MAX_ACTIVE_DATA_LOGS]` |
| `ckpt_flags` | 132 | 4 | `__le32` |
| `cp_pack_total_block_count` | 136 | 4 | `__le32` |
| `cp_pack_start_sum` | 140 | 4 | `__le32` |
| `valid_node_count` | 144 | 4 | `__le32` |
| `valid_inode_count` | 148 | 4 | `__le32` |
| `next_free_nid` | 152 | 4 | `__le32` |
| `sit_ver_bitmap_bytesize` | 156 | 4 | `__le32` |
| `nat_ver_bitmap_bytesize` | 160 | 4 | `__le32` |
| `checksum_offset` | 164 | 4 | `__le32` |
| `elapsed_time` | 168 | 8 | `__le64` |
| `alloc_type` | 176 | 16 | `unsigned char[MAX_ACTIVE_LOGS]` |
| `sit_nat_version_bitmap` | 192 | 가변/표식 | `unsigned char[]` |

<a id="d04"></a>
## D04 · f2fs_orphan_block

삭제됐지만 열린 채로 남은 inode의 복구 목록. 한 블록에 최대 1,020개.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `ino` | 0 | 4080 | `__le32[F2FS_ORPHANS_PER_BLOCK]` |
| `reserved` | 4080 | 4 | `__le32` |
| `blk_addr` | 4084 | 2 | `__le16` |
| `blk_count` | 4086 | 2 | `__le16` |
| `entry_count` | 4088 | 4 | `__le32` |
| `check_sum` | 4092 | 4 | `__le32` |

<a id="d05"></a>
## D05 · f2fs_extent

논리 시작, 물리 시작, 연속 길이. inode 안의 빠른 경로이며 주소 트리로 대체 가능하다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `fofs` | 0 | 4 | `__le32` |
| `blk` | 4 | 4 | `__le32` |
| `len` | 8 | 4 | `__le32` |

<a id="d06"></a>
## D06 · node_footer

노드 식별자와 소유자, 플래그, 체크포인트 세대와 다음 블록. 노드의 마지막 24바이트.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `nid` | 0 | 4 | `__le32` |
| `ino` | 4 | 4 | `__le32` |
| `flag` | 8 | 4 | `__le32` |
| `cp_ver` | 12 | 8 | `__le64` |
| `next_blkaddr` | 20 | 4 | `__le32` |

<a id="d07"></a>
## D07 · f2fs_inode

파일 메타데이터. 360부터 추가 속성과 주소가 겹치며 마지막 5개 NID는 직접 2개, 간접 2개, 이중 간접 1개다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `i_mode` | 0 | 2 | `__le16` |
| `i_advise` | 2 | 1 | `__u8` |
| `i_inline` | 3 | 1 | `__u8` |
| `i_uid` | 4 | 4 | `__le32` |
| `i_gid` | 8 | 4 | `__le32` |
| `i_links` | 12 | 4 | `__le32` |
| `i_size` | 16 | 8 | `__le64` |
| `i_blocks` | 24 | 8 | `__le64` |
| `i_atime` | 32 | 8 | `__le64` |
| `i_ctime` | 40 | 8 | `__le64` |
| `i_mtime` | 48 | 8 | `__le64` |
| `i_atime_nsec` | 56 | 4 | `__le32` |
| `i_ctime_nsec` | 60 | 4 | `__le32` |
| `i_mtime_nsec` | 64 | 4 | `__le32` |
| `i_generation` | 68 | 4 | `__le32` |
| `i_current_depth` | 72 | 4 | `__le32` |
| `i_gc_failures` | 72 | 2 | `__le16` |
| `i_xattr_nid` | 76 | 4 | `__le32` |
| `i_flags` | 80 | 4 | `__le32` |
| `i_pino` | 84 | 4 | `__le32` |
| `i_namelen` | 88 | 4 | `__le32` |
| `i_name` | 92 | 255 | `__u8[F2FS_NAME_LEN]` |
| `i_dir_level` | 347 | 1 | `__u8` |
| `i_ext` | 348 | 12 | `struct f2fs_extent` |
| `i_extra_isize` | 360 | 2 | `__le16` |
| `i_inline_xattr_size` | 362 | 2 | `__le16` |
| `i_projid` | 364 | 4 | `__le32` |
| `i_inode_checksum` | 368 | 4 | `__le32` |
| `i_crtime` | 372 | 8 | `__le64` |
| `i_crtime_nsec` | 380 | 4 | `__le32` |
| `i_compr_blocks` | 384 | 8 | `__le64` |
| `i_compress_algorithm` | 392 | 1 | `__u8` |
| `i_log_cluster_size` | 393 | 1 | `__u8` |
| `i_compress_flag` | 394 | 2 | `__le16` |
| `i_extra_end` | 396 | 가변/표식 | `__le32[0]` |
| `i_addr` | 360 | 3692 | `__le32[DEF_ADDRS_PER_INODE]` |
| `i_nid` | 4052 | 20 | `__le32[DEF_NIDS_PER_INODE]` |

<a id="d08"></a>
## D08 · direct_node

데이터 블록 주소 1,018개. 예약 값은 일반 주소와 구분한다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `addr` | 0 | 4072 | `__le32[DEF_ADDRS_PER_BLOCK]` |

<a id="d09"></a>
## D09 · indirect_node

하위 노드를 가리키는 NID 1,018개. 주소를 얻으려면 NAT를 거친다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `nid` | 0 | 4072 | `__le32[NIDS_PER_BLOCK]` |

<a id="d10"></a>
## D10 · f2fs_node

inode 또는 직접·간접 노드와 공통 푸터를 묶은 블록.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `i` | 0 | 4072 | `struct f2fs_inode` |
| `dn` | 0 | 4072 | `struct direct_node` |
| `in` | 0 | 4072 | `struct indirect_node` |
| `footer` | 4072 | 24 | `struct node_footer` |

<a id="d11"></a>
## D11 · f2fs_nat_entry

NID가 속한 inode와 실제 노드 블록 위치, 재사용 구분용 버전.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `version` | 0 | 1 | `__u8` |
| `ino` | 1 | 4 | `__le32` |
| `block_addr` | 5 | 4 | `__le32` |

<a id="d12"></a>
## D12 · f2fs_nat_block

NAT 항목 455개와 블록 끝 1바이트 여유. 테이블 세그먼트마다 복제본을 선택한다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `entries` | 0 | 4095 | `struct f2fs_nat_entry[NAT_ENTRY_PER_BLOCK]` |

<a id="d13"></a>
## D13 · f2fs_sit_entry

세그먼트 종류와 유효 블록 수, 512비트 유효성 지도, 수정 시각.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `vblocks` | 0 | 2 | `__le16` |
| `valid_map` | 2 | 64 | `__u8[SIT_VBLOCK_MAP_SIZE]` |
| `mtime` | 66 | 8 | `__le64` |

<a id="d14"></a>
## D14 · f2fs_sit_block

SIT 항목 55개. 구조체 뒤 26바이트는 엔트리에 포함되지 않는다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `entries` | 0 | 4070 | `struct f2fs_sit_entry[SIT_ENTRY_PER_BLOCK]` |

<a id="d15"></a>
## D15 · f2fs_summary

블록을 소유 노드로 역추적한다. 데이터 요약일 때 버전 및 노드 내 오프셋을 쓴다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `nid` | 0 | 4 | `__le32` |
| `reserved` | 4 | 3 | `__u8[3]` |
| `version` | 4 | 1 | `__u8` |
| `ofs_in_node` | 5 | 2 | `__le16` |

<a id="d16"></a>
## D16 · summary_footer

요약 블록 끝의 노드/데이터 구분과 체크섬 필드.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `entry_type` | 0 | 1 | `unsigned char` |
| `check_sum` | 1 | 4 | `__le32` |

<a id="d17"></a>
## D17 · nat_journal_entry

NID와 갱신된 NAT 항목. 활성 NAT 페이지보다 먼저 조회한다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `nid` | 0 | 4 | `__le32` |
| `ne` | 4 | 9 | `struct f2fs_nat_entry` |

<a id="d18"></a>
## D18 · nat_journal

가변 배열. 4 KiB 요약에서는 최대 38개이며 개수 필드는 바깥 저널에 있다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `entries` | 0 | 가변/표식 | `struct nat_journal_entry[0]` |

<a id="d19"></a>
## D19 · sit_journal_entry

세그먼트 번호와 갱신된 SIT 항목.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `segno` | 0 | 4 | `__le32` |
| `se` | 4 | 74 | `struct f2fs_sit_entry` |

<a id="d20"></a>
## D20 · sit_journal

가변 배열. 4 KiB 요약에서는 최대 6개이며 개수 필드는 바깥 저널에 있다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `entries` | 0 | 가변/표식 | `struct sit_journal_entry[0]` |

<a id="d21"></a>
## D21 · f2fs_extra_info

누적 쓰기량 등을 위한 요약 내 추가 정보.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `kbytes_written` | 0 | 8 | `__le64` |
| `reserved` | 8 | 가변/표식 | `__u8[]` |

<a id="d22"></a>
## D22 · f2fs_journal

같은 위치가 NAT, SIT 또는 부가 정보로 해석된다. 4 KiB 요약에서는 실제 507바이트를 쓴다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `n_nats` | 0 | 2 | `__le16` |
| `n_sits` | 0 | 2 | `__le16` |
| `nat_j` | 2 | 가변/표식 | `struct nat_journal` |
| `sit_j` | 2 | 가변/표식 | `struct sit_journal` |
| `info` | 2 | 8 | `struct f2fs_extra_info` |

<a id="d23"></a>
## D23 · f2fs_summary_block

4 KiB일 때 7×512바이트 항목, 507바이트 저널, 5바이트 푸터. C 선언은 길이 0인 자리표시자다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `entries` | 0 | 가변/표식 | `struct f2fs_summary[0]` |

<a id="d24"></a>
## D24 · f2fs_dir_entry

파일명 해시, inode 번호, 이름 바이트 수와 유형. 이름 자체는 뒤의 별도 슬롯에 있다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `hash_code` | 0 | 4 | `__le32` |
| `ino` | 4 | 4 | `__le32` |
| `name_len` | 8 | 2 | `__le16` |
| `file_type` | 10 | 1 | `__u8` |

<a id="d25"></a>
## D25 · f2fs_dentry_block

27바이트 비트맵, 3바이트 간격, 214개 엔트리와 214개 이름 슬롯.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `dentry_bitmap` | 0 | 27 | `__u8[SIZE_OF_DENTRY_BITMAP]` |
| `reserved` | 27 | 3 | `__u8[SIZE_OF_RESERVED]` |
| `dentry` | 30 | 2354 | `struct f2fs_dir_entry[NR_DENTRY_IN_BLOCK]` |
| `filename` | 2384 | 1712 | `__u8[NR_DENTRY_IN_BLOCK][F2FS_SLOT_LEN]` |

<a id="d26"></a>
## D26 · f2fs_xattr_header

인라인 및 외부 노드의 확장 속성 영역. magic은 0xF2F52011.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `h_magic` | 0 | 4 | `__le32` |
| `h_refcount` | 4 | 4 | `__le32` |
| `h_reserved` | 8 | 16 | `__u32[4]` |

<a id="d27"></a>
## D27 · f2fs_xattr_entry

이름 뒤에 값이 이어진다. 전체 길이를 4바이트 단위로 올리며 0인 헤더가 끝을 나타낸다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `e_name_index` | 0 | 1 | `__u8` |
| `e_name_len` | 1 | 1 | `__u8` |
| `e_value_size` | 2 | 2 | `__le16` |
| `e_name` | 4 | 가변/표식 | `char[]` |

<a id="d28"></a>
## D28 · f2fs_acl_entry

사용자·그룹 ID가 필요한 POSIX ACL 항목.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `e_tag` | 0 | 2 | `__le16` |
| `e_perm` | 2 | 2 | `__le16` |
| `e_id` | 4 | 4 | `__le32` |

<a id="d29"></a>
## D29 · f2fs_acl_entry_short

별도 ID가 없는 POSIX ACL 항목.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `e_tag` | 0 | 2 | `__le16` |
| `e_perm` | 2 | 2 | `__le16` |

<a id="d30"></a>
## D30 · f2fs_acl_header

POSIX ACL 형식 버전 1.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `a_version` | 0 | 4 | `__le32` |

<a id="d31"></a>
## D31 · compress_data

클러스터 압축 데이터의 길이와 선택적 체크섬. LZO, LZ4, Zstd, LZO-RLE를 구분한다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `clen` | 0 | 4 | `__le32` |
| `chksum` | 4 | 4 | `__le32` |
| `reserved` | 8 | 16 | `__le32[COMPRESS_DATA_RESERVED_SIZE]` |
| `cdata` | 24 | 가변/표식 | `u8[]` |

<a id="d32"></a>
## D32 · fsverity_descriptor_location

verity 확장 속성에 기록한 설명자 주소. 해시 트리는 파일 크기를 64 KiB 경계로 올린 위치에서 시작한다.

| 필드 | 상대 위치 | 길이 | 자료형과 배열 크기 |
|---|---:|---:|---|
| `version` | 0 | 4 | `__le32` |
| `size` | 4 | 4 | `__le32` |
| `pos` | 8 | 8 | `__le64` |

## 오류 및 체크포인트 중단 사유

이 값은 진단용 인덱스다. 각 enum의 MAX 종결자는 제외했다. 비트 플래그와 구별한다.

### f2fs_error

| 값 | 이름 |
|---:|---|
| 0 | ERROR_CORRUPTED_CLUSTER |
| 1 | ERROR_FAIL_DECOMPRESSION |
| 2 | ERROR_INVALID_BLKADDR |
| 3 | ERROR_CORRUPTED_DIRENT |
| 4 | ERROR_CORRUPTED_INODE |
| 5 | ERROR_INCONSISTENT_SUMMARY |
| 6 | ERROR_INCONSISTENT_FOOTER |
| 7 | ERROR_INCONSISTENT_SUM_TYPE |
| 8 | ERROR_CORRUPTED_JOURNAL |
| 9 | ERROR_INCONSISTENT_NODE_COUNT |
| 10 | ERROR_INCONSISTENT_BLOCK_COUNT |
| 11 | ERROR_INVALID_CURSEG |
| 12 | ERROR_INCONSISTENT_SIT |
| 13 | ERROR_CORRUPTED_VERITY_XATTR |
| 14 | ERROR_CORRUPTED_XATTR |
| 15 | ERROR_INVALID_NODE_REFERENCE |
| 16 | ERROR_INCONSISTENT_NAT |
| 17 | ERROR_INCONSISTENT_ORPHAN |

### stop_cp_reason

| 값 | 이름 |
|---:|---|
| 0 | STOP_CP_REASON_SHUTDOWN |
| 1 | STOP_CP_REASON_FAULT_INJECT |
| 2 | STOP_CP_REASON_META_PAGE |
| 3 | STOP_CP_REASON_WRITE_FAIL |
| 4 | STOP_CP_REASON_CORRUPTED_SUMMARY |
| 5 | STOP_CP_REASON_UPDATE_INODE |
| 6 | STOP_CP_REASON_FLUSH_FAIL |
| 7 | STOP_CP_REASON_NO_SEGMENT |
| 8 | STOP_CP_REASON_CORRUPTED_FREE_BITMAP |
| 9 | STOP_CP_REASON_CORRUPTED_NID |
| 10 | STOP_CP_REASON_READ_META |
| 11 | STOP_CP_REASON_READ_NODE |
| 12 | STOP_CP_REASON_READ_DATA |
