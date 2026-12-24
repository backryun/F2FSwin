# SPDX-License-Identifier: GPL-3.0-only
"""Linux 7.4 F2FS 공개 인터페이스를 소스에서 추출한다."""

from argparse import ArgumentParser
from collections import Counter
from pathlib import Path
import re

KCONFIG = "fs/f2fs/Kconfig"
SUPER = "fs/f2fs/super.c"
FILE = "fs/f2fs/file.c"
UAPI = "include/uapi/linux/f2fs.h"
SYSFS = "fs/f2fs/sysfs.c"
ABI = "Documentation/ABI/testing/sysfs-fs-f2fs"
TRACE = "include/trace/events/f2fs.h"
TAG_URL = "https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree"
REPO = Path(__file__).resolve().parents[1]
OUTPUT = REPO / "docs/linux-7.4/interfaces.md"


def notes(source):
    category = None
    result = {}
    for line in source.strip().splitlines():
        if line.startswith("@"):
            category = line[1:]
        elif line:
            name, description = line.split(" ", 1)
            if name in result or category is None:
                raise ValueError(f"중복 이름 또는 분류 누락 {name}")
            result[name] = (category, description)
    return result


KCONFIG_NOTES = notes("""
@핵심
F2FS_FS 블록 장치의 F2FS 드라이버 및 VFS 연동. Windows에는 독립 읽기 전용 드라이버가 있음.
@진단
F2FS_STAT_FS 전체 마운트 상태와 세그먼트·메모리 통계. Windows에 이 통계 노출 없음.
F2FS_CHECK_FS 런타임 정합성 추가 검사와 BUG_ON 진단. Windows는 자체 파서 경계·CRC 검사만 수행.
F2FS_FAULT_INJECTION 오류 처리 테스트용 메모리·공간·I/O 등 실패 주입. Windows 커널에 해당 옵션 없음.
F2FS_IOSTAT sysfs 제어로 I/O 통계와 주기적 통계 트레이스를 활성화. Windows에 해당 기능 없음.
@메타데이터
F2FS_FS_XATTR 확장 속성 읽기·쓰기. Windows는 `user.*`만 확장 속성(EA)으로 읽음.
F2FS_FS_POSIX_ACL 사용자·그룹 POSIX ACL. Windows 보안 설명자에 변환하지 않음.
F2FS_FS_SECURITY SELinux 등 Linux 보안 모듈용 security 확장 속성. Windows에서 해석·집행하지 않음.
@압축
F2FS_FS_COMPRESSION 일반 파일의 클러스터 단위 압축·해제. Windows는 16 KiB~1 MiB 클러스터의 LZO·LZO-RLE·LZ4·LZ4HC·Zstd 읽기와 선택적 CRC32 검증을 지원.
F2FS_FS_LZO LZO 압축 백엔드. Windows는 압축 수준 0의 LZO1X 블록을 읽음.
F2FS_FS_LZORLE LZO의 RLE 변형 백엔드. Windows는 압축 수준 0의 LZO-RLE 블록을 읽음.
F2FS_FS_LZ4 LZ4 압축 백엔드. Windows에서 기본 수준 0의 LZ4 블록 해제.
F2FS_FS_LZ4HC LZ4 고압축 인코더. Windows는 수준 3~16의 파일을 LZ4 형식으로 해제. 인코더 미구현.
F2FS_FS_ZSTD Zstandard 압축 백엔드. Windows에서 수준 0~22의 단일 프레임 해제. 사전 미지원.
@동시성
F2FS_UNFAIR_RWSEM 블록 cgroup I/O 우선순위 환경에서 읽기·쓰기 잠금의 비공정 모드 사용. Windows는 자체 동기화 사용.
""")


MOUNT_NOTES = notes("""
@회수·장치
background_gc 백그라운드 세그먼트 정리 실행 모드. 기본값 `on`.
discard 실시간 discard/TRIM 사용 여부. 장치와 존 구성에 따라 제약.
flush_merge 여러 캐시 플러시 요청 병합.
barrier 캐시 플러시 명령 허용 여부. `nobarrier`는 플러시를 억제.
atgc 시간 경과를 기준으로 희생 세그먼트를 고르는 GC 모드 사용.
gc_merge 백그라운드 GC 스레드로 포그라운드 GC 요청 처리.
discard_unit discard를 블록·세그먼트·섹션 중 어느 단위로 수행할지 선택.
resizable_tail_secno 크기 변경용 꼬리 영역을 지정하는 섹션 번호. 전체 섹션 수 미만.
@복구·동기화
disable_roll_forward fsync 이후 변경을 되살리는 롤포워드 복구를 끔.
norecovery 읽기 전용 마운트에서 롤포워드 복구를 건너뜀.
fastboot 빠른 마운트에 유리한 체크포인트 정책 사용.
data_flush 체크포인트 전에 일반 파일·심볼릭 링크 데이터를 플러시.
fsync_mode POSIX, 더 엄격한 지속성, 비원자적 파일의 플러시 생략 중 fsync 정책 선택.
checkpoint 체크포인트 활성화 또는 비활성화. 비활성화 시 재사용하지 못할 공간의 상한 지정 가능.
checkpoint_merge 체크포인트 요청을 병합해 전용 스레드에서 처리.
errors 오류 뒤 읽기 전용 전환, 계속 진행, 커널 패닉 중 선택. 기본값 `continue`.
nat_bits 사용 여부 비트를 생성해 NAT 초기 빈 NID 탐색 가속.
@할당·캐시
no_heap 폐기된 비힙 할당 옵션. 경고 후 무시.
heap 폐기된 힙 할당 옵션. 경고 후 무시.
active_logs 활성 로그 개수. 일반 볼륨은 2·4·6, 디스크 읽기 전용 형식은 기본 로그 수가 다름.
disable_ext_identify 파일 확장자를 기준으로 한 hot/cold 분류 해제.
extent_cache 파일 논리 주소와 물리 주소 사이의 읽기 extent 캐시.
reserve_root 지정한 사용자·그룹용 예약 블록 수.
reserve_node 지정한 사용자·그룹용 예약 노드 수.
resgid 예약 블록과 노드를 사용할 그룹 ID.
resuid 예약 블록과 노드를 사용할 사용자 ID.
mode 적응형·LFS 할당 방식 또는 단편화 시험용 방식 선택.
alloc_mode 기본 할당 정책 또는 희생 세그먼트 재사용 선호 정책.
memory 메모리 절약을 위한 축소 모드 선택.
age_extent_cache 쓰기 빈도를 반영하는 블록 나이 extent 캐시 활성화.
lookup_mode 파일명 해시 기반 조회와 호환성용 선형 조회 선택. 기본값 `perf`.
@inode·속성
user_xattr `user.*` 확장 속성 접근 활성화 또는 비활성화.
acl POSIX ACL 사용 활성화 또는 비활성화.
inline_xattr inode 내부의 확장 속성 저장 여부.
inline_xattr_size 인라인 xattr 예약 크기. 4바이트 단위이며 flexible inline xattr와 `inline_xattr` 필요.
inline_data 작은 파일 데이터를 inode에 직접 저장.
inline_dentry 작은 디렉터리 엔트리를 inode에 직접 저장.
lazytime inode 타임스탬프의 디스크 반영 지연.
@할당량
quota 사용자 할당량 활성화. `noquota`는 일반 quota와 사용자·그룹·프로젝트 설정 해제.
usrquota 사용자 할당량 활성화. 양의 `quota` 옵션과 같은 동작.
grpquota 그룹 할당량 활성화.
prjquota 프로젝트 할당량 활성화. 디스크의 project quota 기능 필요.
usrjquota 루트 디렉터리의 사용자 저널 할당량 파일을 지정하거나 비움.
grpjquota 루트 디렉터리의 그룹 저널 할당량 파일을 지정하거나 비움.
prjjquota 루트 디렉터리의 프로젝트 저널 할당량 파일을 지정하거나 비움.
jqfmt 저널 할당량 파일 형식. `CONFIG_QUOTA`가 꺼진 빌드는 값을 파싱한 뒤 사용하지 않음.
@암호화·시험
test_dummy_encryption fscrypt 시험용 더미 정책. 인자 미지정 시 `v2`, 명시값 `v1` 또는 `v2`.
inlinecrypt 블록 계층의 인라인 암호화 경로 사용.
fault_injection 오류 주입 간격 지정.
fault_type 오류 주입 종류의 비트마스크 지정.
@압축
compress_algorithm 압축 알고리즘과 선택적 레벨 지정.
compress_log_size 압축 클러스터 블록 수의 밑 2 로그.
compress_extension 선택한 확장자의 파일에 압축 적용.
nocompress_extension 선택한 확장자를 자동 압축 대상에서 제외.
compress_chksum 압축 데이터의 체크섬 기록과 검증 활성화.
compress_mode 파일시스템 제어 압축 또는 사용자 명령 기반 압축.
compress_cache 압축 블록용 별도 캐시 사용.
""")

MOUNT_DETAIL = {
    "active_logs": "`2`, `4`, `6`",
    "inline_xattr_size": "정수 `MIN_INLINE_XATTR_SIZE`부터 `MAX_INLINE_XATTR_SIZE`",
    "fault_type": "부호 없는 32비트 마스크. 코드 검사 상한 `BIT(FAULT_MAX)`",
    "checkpoint": "`enable`, `disable`, `disable:<블록 수>`, `disable:<0…100>%`",
    "test_dummy_encryption": "인자 없이 사용 또는 `=v1`, `=v2`",
    "compress_algorithm": "`lzo`, `lzo-rle`, `lz4`, `lz4:<0 또는 3…16>`, `zstd`, `zstd:<0 이상 백엔드 상한 이하>`. "
                          "각 백엔드 설정 필요. LZ4 레벨 표기는 LZ4HC 필요.",
    "compress_log_size": "`2`–`8`로 4–256블록",
    "compress_extension": "확장자 문자열. 8바이트 미만, 목록당 최대 16개. `*` 전체 지정 가능",
    "nocompress_extension": "확장자 문자열. 8바이트 미만, 목록당 최대 16개",
}
for name in ("usrjquota", "grpjquota", "prjjquota"):
    MOUNT_DETAIL[name] = "인자 없이 사용, 빈 값 또는 `=<루트에 있는 파일명>`"

MOUNT_WINDOWS = {
    "inline_xattr": "inode 주소 영역 계산에 반영. `user.*`는 EA로 읽음.",
    "inline_xattr_size": "디스크에 기록된 크기 사용.",
    "inline_data": "이미 저장된 인라인 데이터 읽기 지원.",
    "inline_dentry": "이미 저장된 인라인 디렉터리 열거 지원.",
    "checkpoint": "정상 언마운트 체크포인트 읽기만 지원.",
    "nat_bits": "NAT 버전 비트맵·저널 해석. 빈 NID용 캐시 가속 없음.",
    "disable_roll_forward": "해당 옵션 없음. 지원 범위의 fsync 기록을 메모리에서만 복구.",
    "norecovery": "해당 옵션 없음. 지원 범위의 fsync 기록을 메모리에서만 복구.",
    "lookup_mode": "자체 디렉터리 순회 및 이름 비교 사용.",
    "errors": "Windows 오류 상태 반환. Linux 정책 스위치 없음.",
}

MOUNT_COMPILE = {
    **dict.fromkeys(("user_xattr", "inline_xattr", "inline_xattr_size"), "CONFIG_F2FS_FS_XATTR"),
    "acl": "CONFIG_F2FS_FS_POSIX_ACL",
    **dict.fromkeys(("fault_injection", "fault_type"), "CONFIG_F2FS_FAULT_INJECTION"),
    **dict.fromkeys(("quota", "usrquota", "grpquota", "prjquota", "usrjquota", "grpjquota", "prjjquota", "jqfmt"), "CONFIG_QUOTA"),
    "test_dummy_encryption": "CONFIG_FS_ENCRYPTION",
    "inlinecrypt": "CONFIG_FS_ENCRYPTION_INLINE_CRYPT",
    **dict.fromkeys((
        "compress_algorithm", "compress_log_size", "compress_extension", "nocompress_extension",
        "compress_chksum", "compress_mode", "compress_cache",
    ), "CONFIG_F2FS_FS_COMPRESSION"),
}
IOCTL_NOTES = notes("""
@원자적 쓰기
F2FS_IOC_START_ATOMIC_WRITE 파일의 원자적 쓰기 세션 시작.
F2FS_IOC_START_ATOMIC_REPLACE 원자적으로 파일 전체를 교체하는 세션 시작.
F2FS_IOC_COMMIT_ATOMIC_WRITE 원자적 쓰기 커밋.
F2FS_IOC_ABORT_ATOMIC_WRITE 원자적 쓰기 철회.
F2FS_IOC_START_VOLATILE_WRITE 과거의 휘발성 쓰기 시작 번호.
F2FS_IOC_RELEASE_VOLATILE_WRITE 과거의 휘발성 쓰기 해제 번호.
@정리·공간
F2FS_IOC_GARBAGE_COLLECT 동기 또는 비동기 GC 요청.
F2FS_IOC_GARBAGE_COLLECT_RANGE 지정한 블록 범위의 GC 요청.
F2FS_IOC_WRITE_CHECKPOINT 체크포인트 기록 요청.
F2FS_IOC_DEFRAGMENT 파일 범위를 재배치해 단편화 감소.
F2FS_IOC_MOVE_RANGE 다른 파일 디스크립터로 범위의 블록 이동.
F2FS_IOC_FLUSH_DEVICE 지정한 장치의 세그먼트를 GC로 비움.
F2FS_IOC_RESIZE_FS 파일시스템 크기 변경.
F2FS_IOC_SHUTDOWN 동기화 정책을 고르고 파일시스템 쓰기를 중단.
F2FS_IOC_SEC_TRIM_FILE 파일의 지정 범위에 discard 또는 zeroout 요청.
FITRIM 파일시스템 빈 공간을 스캔해 장치 discard 실행.
@메타데이터·캐시
FS_IOC_GETVERSION inode generation 조회.
FS_IOC_GETFSLABEL 볼륨 레이블 조회.
FS_IOC_SETFSLABEL 볼륨 레이블 변경.
F2FS_IOC_GET_FEATURES 슈퍼블록 기능 비트 및 호환성을 위한 원자적 쓰기 비트 조회.
F2FS_IOC_GET_PIN_FILE 고정 파일의 GC 실패 횟수 조회.
F2FS_IOC_SET_PIN_FILE GC가 파일 데이터를 재배치하지 않도록 고정하거나 해제.
F2FS_IOC_PRECACHE_EXTENTS 파일 범위의 블록 매핑을 extent 캐시에 미리 채움.
@fscrypt
FS_IOC_SET_ENCRYPTION_POLICY 파일·디렉터리 암호화 정책 지정.
FS_IOC_GET_ENCRYPTION_POLICY 구형 ABI로 암호화 정책 조회.
FS_IOC_GET_ENCRYPTION_POLICY_EX 확장 ABI로 암호화 정책 조회.
FS_IOC_GET_ENCRYPTION_PWSALT 레거시 암호화 솔트 조회. 없으면 생성·기록할 수 있음.
FS_IOC_ADD_ENCRYPTION_KEY 마운트의 fscrypt 키 등록.
FS_IOC_REMOVE_ENCRYPTION_KEY 현재 사용자가 등록한 fscrypt 키 제거.
FS_IOC_REMOVE_ENCRYPTION_KEY_ALL_USERS 모든 사용자의 fscrypt 키 등록 제거.
FS_IOC_GET_ENCRYPTION_KEY_STATUS fscrypt 키 등록 상태 조회.
FS_IOC_GET_ENCRYPTION_NONCE 파일의 fscrypt nonce 조회.
@fs-verity
FS_IOC_ENABLE_VERITY 파일의 fs-verity 보호 활성화.
FS_IOC_MEASURE_VERITY fs-verity 파일 다이제스트 조회.
FS_IOC_READ_VERITY_METADATA fs-verity 메타데이터 조회.
@압축
F2FS_IOC_GET_COMPRESS_BLOCKS 파일의 압축으로 절약된 블록 수 조회.
F2FS_IOC_RELEASE_COMPRESS_BLOCKS 압축 파일의 예약 블록 반환.
F2FS_IOC_RESERVE_COMPRESS_BLOCKS 압축 클러스터에 필요한 예약 블록 확보.
F2FS_IOC_GET_COMPRESS_OPTION 파일의 압축 알고리즘과 클러스터 크기 조회.
F2FS_IOC_SET_COMPRESS_OPTION 파일의 압축 알고리즘과 클러스터 크기 변경.
F2FS_IOC_DECOMPRESS_FILE 파일을 명시적으로 압축 해제.
F2FS_IOC_COMPRESS_FILE 파일을 명시적으로 압축.
@장치 별칭·I/O
F2FS_IOC_GET_DEV_ALIAS_FILE inode가 장치 별칭 파일인지 조회.
F2FS_IOC_GET_DEV_ALIAS_STATUS 장치 별칭 파일의 예약 상태 조회.
F2FS_IOC_RESERVE_DEV_ALIAS 장치 별칭 범위 예약.
F2FS_IOC_RELEASE_DEV_ALIAS 장치 별칭 범위의 예약 해제.
F2FS_IOC_IO_PRIO inode의 쓰기 I/O 우선순위 지정.
""")


SYSFS_NOTES = notes("""
@GC
gc_urgent_sleep_time 긴급 GC의 실행 간격.
gc_min_sleep_time GC 최소 대기 시간.
gc_max_sleep_time GC 최대 대기 시간.
gc_no_gc_sleep_time 정리할 대상이 없을 때 대기 시간.
gc_no_zoned_gc_percent 구역형 장치에서 GC를 건너뛸 여유 공간 기준.
gc_boost_zoned_gc_percent 구역형 장치에서 GC를 가속할 여유 공간 기준.
gc_valid_thresh_ratio GC 후보 선택에 사용하는 유효 블록 비율 기준.
gc_boost_gc_multiple 가속 GC의 정리량 배수.
gc_boost_gc_greedy 가속 GC의 탐욕적 희생 섹션 선택 여부.
gc_idle 유휴 시 GC 방식 설정.
gc_urgent 긴급 GC 상태 또는 정책 설정.
reclaim_segments 재활용 대기 세그먼트 회수 기준.
gc_mode 현재 GC 모드.
max_victim_search GC 희생 후보 검색 상한.
migration_granularity GC 데이터 이동 단위.
migration_window_granularity GC 데이터 이동 구간의 단위.
gc_idle_interval GC 유휴 판단 시간.
bggc_io_aware 백그라운드 GC가 장치 I/O 활동을 고려할지 설정.
gc_pin_file_thresh 고정 파일을 이동할 수 없었던 경우의 GC 한계 횟수.
gc_remaining_trials 지정한 GC 모드의 남은 실행 횟수.
dirty_segments 더티 세그먼트 수.
free_segments 가용 세그먼트 수.
gc_foreground_calls 포그라운드 GC 호출 횟수.
gc_background_calls 백그라운드 GC 호출 횟수.
moved_blocks_foreground 포그라운드 GC로 이동한 블록 수.
moved_blocks_background 백그라운드 GC로 이동한 블록 수.
avg_vblocks 세그먼트의 평균 유효 블록 수.
defrag_blocks 단편화 정도에 따른 유효 블록 집계.
atgc_candidate_ratio 나이 기반 GC의 후보 비율.
atgc_candidate_count 나이 기반 GC의 최대 후보 수.
atgc_age_weight 나이 기반 GC 점수의 나이 가중치.
atgc_age_threshold 나이 기반 GC 후보에 필요한 최소 경과 시간.
atgc_enabled 나이 기반 GC 활성 여부.
gc_segment_mode 회수 세그먼트 통계를 조회할 GC 모드.
gc_reclaimed_segments 선택한 GC 모드에서 회수한 세그먼트 수.
@discard·장치
max_small_discards 소규모 discard 후보 목록 상한.
max_discard_request 처리 시 제출하는 최대 discard 요청 수.
min_discard_issue_time discard 요청 스레드의 최소 대기 시간.
mid_discard_issue_time discard 요청 스레드의 중간 대기 시간.
max_discard_issue_time discard 요청 스레드의 최대 대기 시간.
discard_io_aware_gran 장치 I/O가 유휴 상태가 아닐 때 처리할 discard 길이 기준.
discard_urgent_util discard 긴급 정책을 적용할 사용률.
discard_granularity discard 구간의 최소 블록 수.
max_ordered_discard 순차 discard 정책의 최대 길이.
discard_io_aware discard가 장치 I/O 활동을 고려할지 설정.
pending_discard 대기 중인 discard 명령 수.
discard_idle_interval discard 유휴 판단 시간.
umount_discard_timeout 언마운트 중 discard 처리 시간 한도.
unusable_blocks_per_sec 구역형 장치 섹션당 쓸 수 없는 블록 수.
max_open_zones 장치에서 동시에 열 수 있는 존의 최대 개수.
blkzone_alloc_policy 구역형 장치의 섹션 할당 정책.
issued_discard 제출한 discard 요청 수.
queued_discard 대기 중인 discard 요청 수.
undiscard_blks 아직 discard하지 않은 블록 수.
@할당·읽기
main_blkaddr 주 데이터 영역의 시작 블록.
ipu_policy 기존 위치 갱신(IPU) 정책 비트마스크.
min_ipu_util 기존 위치 갱신 정책의 사용률 기준.
min_fsync_blocks fsync의 기존 위치 갱신에 쓰이는 더티 블록 기준.
min_seq_blocks 순차 쓰기로 취급할 최소 블록 수.
min_hot_blocks hot/warm 분류용 더티 블록 기준.
min_ssr_sections SSR 할당을 고려하는 가용 섹션 기준.
reserved_segments 할당 등에 사용하는 예약 세그먼트 수.
dir_level 새 디렉터리의 해시 분포 성향.
ram_thresh 자료구조 캐시의 메모리 사용량 임계값.
ra_nid_pages 비어 있는 NID 검색 시 미리 읽을 NAT 블록 수.
dirty_nats_ratio 체크포인트 압박을 판단하는 더티 NAT 비율.
readdir_ra 디렉터리 열거 중 inode 읽기 선행 사용 여부.
max_io_bytes 병합된 쓰기 I/O의 크기 한도.
extension_list 파일 온도 분류용 확장자 목록의 조회 및 수정.
ovp_segments 오버프로비저닝에 배정된 세그먼트 수.
unusable 현재 재사용할 수 없는 블록 수.
reserved_blocks 권한에 따라 사용을 허용할 예약 블록 수.
current_reserved_blocks 현재 사용 가능한 예약 블록 수.
seq_file_ra_mul 순차 파일의 최대 읽기 선행량 배수.
max_fragment_chunk 단편화 시험 모드의 연속 할당 블록 상한.
max_fragment_hole 단편화 시험 모드의 빈 구간 블록 상한.
hot_data_age_threshold 블록 나이 기준 hot 데이터 임계값.
warm_data_age_threshold 블록 나이 기준 warm 데이터 임계값.
last_age_weight 블록 나이 계산에서 직전 관측치에 줄 가중치.
max_read_extent_count inode당 읽기 extent 캐시 상한.
carve_out 쓰기 할당에서 제외할 섹션 범위 관리.
reserved_pin_section 고정 파일을 위한 예약 섹션 한도.
pinned_area_max_secno 고정 파일 할당 영역의 끝 섹션 번호.
allocate_section_hint 섹션 할당 검색을 시작할 위치 힌트.
allocate_section_policy 섹션 할당 힌트와 검색 정책 제어.
reclaim_caches_kb 메모리 회수 목표를 KiB로 지정.
@체크포인트·I/O
max_roll_forward_node_blocks 롤포워드 대상 노드 블록의 상한.
cp_interval 체크포인트 갱신 간격.
idle_interval I/O 유휴 판단 시간.
data_io_flag 데이터 쓰기의 I/O 요청 플래그 설정.
node_io_flag 노드 쓰기의 I/O 요청 플래그 설정.
ckpt_thread_ioprio 체크포인트 스레드의 I/O 우선순위.
cache_wb_interval 메타데이터 캐시 기록 스레드의 주기. 100~30,000 ms, 기본값 5,000.
cache_wb_dirty_threshold 기록 스레드를 깨우는 더티 메타·노드 캐시 수. 기본값 8,192, 0은 검사 안 함.
cache_wb_total_threshold 기록 스레드를 깨우는 데 함께 필요한 전체 캐시 수. 기본값 0은 검사 안 함.
lifetime_write_kbytes 누적 쓰기량 KiB.
mounted_time_sec 마운트 후 경과 시간.
cp_foreground_calls 포그라운드 체크포인트 횟수.
cp_background_calls 백그라운드 체크포인트 횟수.
sb_status 마운트된 슈퍼블록의 런타임 상태 비트.
cp_status 현재 체크포인트의 상태 비트.
iostat_enable F2FS I/O 통계 수집 활성화.
iostat_period_ms I/O 통계 트레이스의 수집 주기.
@inode·형식
features 디스크 기능을 한 줄로 표시하는 레거시 파일.
encoding 디스크 이름 비교용 인코딩과 버전 조회.
encoding_flags 파일 이름 인코딩 정책 플래그.
effective_lookup_mode 실제 적용 중인 파일 이름 조회 모드.
@오류·잠금
inject_rate 오류 주입 발생 간격.
inject_type 오류 주입 종류 비트마스크.
inject_lock_timeout 잠금 시간 제한 오류를 주입할 태스크 상태 값.
max_lock_elapsed_time 잠금 경과 시간 추적의 임계값.
lock_duration_priority 잠금 보유 시간에 따른 우선순위 설정.
adjust_lock_priority 잠금 동작 중 태스크 우선순위 조정.
critical_task_priority 핵심 경로 태스크의 우선순위.
@압축
compr_written_block 압축 후 기록한 블록 수 통계.
compr_saved_block 압축으로 절약한 블록 수 통계.
compr_new_inode 생성한 압축 inode 수 통계.
compress_percent 압축 블록 캐시 사용률 한도.
compress_watermark 압축 캐시 사용에 필요한 메모리 여유 기준.
@원자적 쓰기
max_atc_write_bio_size 인터럽트 문맥에서 완료 처리할 쓰기 BIO의 크기 상한.
max_atc_write_bio_entry_cnt 인터럽트 문맥에서 완료 처리할 쓰기 BIO의 folio·캐시 블록 수 상한.
current_atomic_write 원자적 쓰기에 사용 중인 블록 수.
peak_atomic_write 동시 원자적 쓰기 블록 수의 최고치.
committed_atomic_block 커밋된 원자적 쓰기 블록 수.
revoked_atomic_block 취소된 원자적 쓰기 블록 수.
@기능
encryption fscrypt 암호화.
test_dummy_encryption_v2 더미 암호화 정책 v2.
encrypted_casefold 암호화된 디렉터리의 Unicode 대소문자 무시 조회.
block_zoned 구역형 블록 장치.
atomic_write 파일의 원자적 쓰기.
extra_attr inode의 확장 필드.
project_quota 프로젝트 단위 할당량.
inode_checksum inode 체크섬.
flexible_inline_xattr inode별 인라인 xattr 예약 크기.
quota_ino 할당량 전용 inode.
inode_crtime 파일의 생성 시각.
lost_found 복구 시 분리된 파일을 모으는 전용 디렉터리.
verity fs-verity 인증된 파일 읽기.
sb_checksum 슈퍼블록 체크섬.
casefold Unicode 대소문자 무시 파일명 비교.
compression 파일 압축.
readonly 디스크의 읽기 전용 저장 레이아웃.
pin_file 파일 블록의 GC 이동을 방지하는 고정 기능.
device_alias 장치 영역을 파일로 노출하는 별칭 기능.
linear_lookup 디렉터리의 선형 파일 이름 조회.
packed_ssa 세그먼트 요약 정보의 압축 배치 형식.
fserror 파일시스템 오류 보고 기능.
resizable_tail 크기를 변경할 수 있는 꼬리 영역.
metadata_cache 7.4에서 추가된 메타·노드·압축 블록 전용 캐시.
""")
TRACE_NOTES = notes("""
@inode·디렉터리
iget inode 읽기 또는 캐시 조회 시작.
iget_exit inode 읽기 또는 캐시 조회 결과.
evict_inode inode 캐시 제거.
new_inode 새 inode 생성 결과.
unlink_enter 디렉터리 항목 삭제 시작.
unlink_exit 디렉터리 항목 삭제 결과.
drop_inode inode 폐기 여부.
lookup_start 이름으로 디렉터리 항목 찾기 시작.
lookup_end 이름 조회 결과.
rename_start 이름 바꾸기 시작.
rename_end 이름 바꾸기 결과.
readdir 디렉터리 엔트리 열거.
@절단·할당
truncate 파일 끝 절단.
truncate_data_blocks_range inode나 직접 노드의 데이터 블록 범위 절단.
truncate_blocks_enter 블록 절단 시작.
truncate_blocks_exit 블록 절단 결과.
truncate_inode_blocks_enter inode 하위 블록 절단 시작.
truncate_inode_blocks_exit inode 하위 블록 절단 결과.
truncate_nodes_enter 간접 노드 트리 절단 시작.
truncate_nodes_exit 간접 노드 트리 절단 결과.
truncate_node 단일 노드 절단.
truncate_partial_nodes 간접 노드의 일부 범위 절단.
fallocate 파일 범위 할당, 해제 또는 이동 요청.
reserve_new_blocks 새로운 데이터 블록 예약.
@체크포인트·동기화
sync_file_enter 파일 fsync 시작.
sync_file_exit 파일 fsync 결과 및 체크포인트 이유.
sync_fs 슈퍼블록 동기화 요청.
write_checkpoint 체크포인트 기록 단계.
sync_dirty_inodes_enter 더티 inode 동기화 시작.
sync_dirty_inodes_exit 더티 inode 동기화 완료.
shutdown 파일시스템 종료 정책 수행.
@GC·장치
background_gc 백그라운드 GC 상황.
gc_begin GC 시작과 당시 세그먼트 상태.
gc_end GC 결과와 남은 공간.
get_victim GC 또는 SSR의 희생 위치 선택 결과.
queue_discard discard 대기열에 추가.
issue_discard 블록 장치에 discard 전송.
remove_discard discard 대기열 항목 제거.
queue_reset_zone 존 리셋 요청 대기열 추가.
issue_reset_zone 존 리셋 요청 전송.
issue_flush 장치 캐시 플러시 결과.
@블록 매핑·캐시
map_blocks 파일 논리 블록에서 물리 블록으로 변환한 결과.
bmap 논리 블록의 물리 주소 조회.
fiemap 파일의 extent 매핑 조회.
lookup_extent_tree_start 읽기·나이 extent 트리 검색 시작.
lookup_read_extent_tree_end 읽기 extent 캐시 조회 적중.
lookup_age_extent_tree_end 블록 나이 extent 캐시 조회 적중.
update_read_extent_tree_range 읽기 extent 캐시 범위 갱신.
update_age_extent_tree_range 블록 나이 extent 캐시 범위 갱신.
shrink_extent_tree 메모리 압박에 따른 extent 트리 축소.
destroy_extent_tree inode의 extent 트리 제거.
fadvise 파일 읽기·캐시 힌트.
@읽기·캐시 I/O
prepare_read_bio 읽기 블록 I/O 요청 준비.
submit_read_bio 읽기 블록 I/O 요청 제출.
readpage 페이지 읽기 요청.
read_folio folio 단위 읽기 요청.
readpages 여러 페이지 읽기 요청.
filemap_fault 매핑된 파일에서 페이지 폴트 처리.
dataread_start 파일 데이터 읽기 시작.
dataread_end 파일 데이터 읽기 결과.
direct_IO_enter 직접 I/O 진입.
direct_IO_exit 직접 I/O 결과.
submit_folio_bio folio와 연결된 블록 I/O 제출.
@쓰기 I/O
file_write_iter 파일 쓰기 요청.
submit_folio_write folio 쓰기 제출.
cache_set_dirty 메타데이터 캐시 블록을 더티 상태로 표시.
write_cache 메타데이터 캐시 블록 하나를 기록.
write_caches 메타 또는 노드 캐시의 묶음 기록 시작과 결과.
prepare_write_bio 쓰기 블록 I/O 요청 준비.
submit_write_bio 쓰기 블록 I/O 요청 제출.
write_begin 버퍼를 사용하는 쓰기 준비.
write_end 버퍼를 사용하는 쓰기 완료.
writepage 단일 페이지 쓰기.
do_write_data_page 데이터 페이지를 디스크로 기록.
set_page_dirty 페이지를 더티 상태로 표시.
replace_atomic_write_block 원자적 쓰기가 기존 데이터 블록을 교체.
vm_page_mkwrite 메모리 매핑 페이지의 쓰기 준비.
writepages 여러 페이지의 쓰기 내용을 디스크로 반영.
datawrite_start 파일 데이터 쓰기 시작.
datawrite_end 파일 데이터 쓰기 결과.
@압축
compress_pages_start 파일 클러스터 압축 시작.
compress_pages_end 파일 클러스터 압축 결과.
decompress_pages_start 파일 클러스터 압축 해제 시작.
decompress_pages_end 파일 클러스터 압축 해제 결과.
@통계·진단
iostat I/O 유형과 크기별 통계.
iostat_latency I/O 종류별 지연 시간 통계.
lock_elapsed_time 임계 구역의 잠금 및 태스크 시간.
priority_uplift 중요 경로에서 태스크 우선순위를 높인 결과.
priority_restore 태스크 우선순위를 복구한 결과.
fault_report 주입된 파일시스템 오류를 기록.
""")


def code(value):
    return f"`{value}`"


def link(path, line=1, label=None):
    anchor = f"{path.rsplit('/', 1)[-1]}:{line}" if label is None else label
    return f"[{anchor}]({TAG_URL}/{path}?h=v7.4#n{line})"


def line_at(source, offset):
    return source.count("\n", 0, offset) + 1


def check_keys(section, found, annotated):
    duplicates = [key for key, count in Counter(found).items() if count != 1]
    missing = set(found) - annotated.keys()
    unused = annotated.keys() - set(found)
    if duplicates or missing or unused:
        raise ValueError(f"{section} 분류 불일치, 중복 {duplicates}, 설명 누락 {sorted(missing)}, 미사용 {sorted(unused)}")


def table(out, headings, rows):
    out.extend(("", "| " + " | ".join(headings) + " |", "| " + " | ".join(["---"] * len(headings)) + " |"))
    for row in rows:
        if len(row) != len(headings):
            raise ValueError(f"표의 열 개수 불일치 {row}")
        out.append("| " + " | ".join(str(cell).replace("|", r"\|") for cell in row) + " |")
    out.append("")


def extract_kconfig(text, out):
    entries = list(re.finditer(r"^config (\w+)\n(.*?)(?=^config |\Z)", text, re.M | re.S))
    check_keys("Kconfig", [m[1] for m in entries], KCONFIG_NOTES)
    rows = []
    for item in entries:
        name, body = item.groups()
        line = line_at(text, item.start())
        category, desc = KCONFIG_NOTES[name]
        kind = re.search(r"^\s*(bool|tristate)\b", body, re.M)[1]
        dependency = re.search(r"^\s*depends on (.+)$", body, re.M)[1]
        default = re.findall(r"^\s*default (.+)$", body, re.M) or ["n"]
        selected = re.findall(r"^\s*select (.+)$", body, re.M)
        rows.append((code("CONFIG_" + name), category, code(kind), code(dependency), code(", ".join(default)),
                     ", ".join(map(code, selected)) or "—", desc, link(KCONFIG, line)))
    out.extend(("", f"## Kconfig 설정 {len(rows)}개", "",
                "기본값은 Kconfig 선언이나 암묵적인 값을 표시합니다. 의존성과 다른 항목의 선택에 따라 실제 값은 달라집니다."))
    table(out, ("기능", "분류", "유형", "의존성", "기본값", "함께 선택", "설명과 Windows 관계", "원본"), rows)
    return len(rows)


def extract_mount(text, out):
    specs = re.search(r"\bf2fs_param_specs\[\] = \{(.*?)\n\};", text, re.S)
    enums = {
        m[1]: re.findall(r'\{\s*"([^"]+)"', m[2])
        for m in re.finditer(r"constant_table (\w+)\[\] = \{(.*?)\n\};", text, re.S)
    }
    params = {}
    for part in re.finditer(r'fsparam_(\w+)\("([^"]+)",\s*(\w+)(?:,\s*(\w+))?\)', specs[1]):
        kind, name, token, enum = part.groups()
        line = line_at(text, specs.start(1) + part.start())
        params.setdefault(name, []).append((kind, token, enum, line))
    check_keys("마운트", list(params), MOUNT_NOTES)
    parse = text[text.index("static int f2fs_parse_param("):text.index("static int f2fs_check_quota_consistency(")]
    tokens = set(re.findall(r"case (Opt_\w+):", parse))
    kinds = {
        "flag": "인자 없음", "flag_no": "인자 없음", "s32": "부호 있는 32비트 정수",
        "u32": "부호 없는 32비트 정수", "uid": "사용자 ID", "gid": "그룹 ID",
        "string": "문자열", "string_empty": "빈 값 허용 문자열",
    }
    rows, spellings = [], set()
    specs_count = sum(map(len, params.values()))
    for name, forms in params.items():
        if any(token not in tokens for _kind, token, _enum, _line in forms):
            raise ValueError(f"처리 토큰 누락 {name}")
        keys = [name]
        if any(kind == "flag_no" for kind, *_ in forms):
            keys.append("no" + name)
        spellings.update(keys)
        category, desc = MOUNT_NOTES[name]
        vals = ", ".join(
            ", ".join(map(code, enums[enum])) if kind == "enum" else kinds[kind]
            for kind, _token, enum, _line in forms
        )
        related = MOUNT_WINDOWS.get(name, "Linux 마운트 스위치 미제공.")
        extra = MOUNT_COMPILE.get(name)
        rows.append((", ".join(map(code, keys)), category, MOUNT_DETAIL.get(name, vals),
                     code(extra) if extra else "—", desc, related,
                     ", ".join(link(SUPER, line) for *_, line in forms)))
    out.extend(("", f"## 마운트 옵션 {len(rows)}개", "",
                f"기본 키 {len(rows)}개가 {specs_count}개 파서 선언에 나타납니다. "
                f"부정형을 포함한 키 표기는 {len(spellings)}개입니다. 값의 선택지는 별도 집계하지 않습니다.",
                "설정 열은 해당 기능이 실제로 동작하는 빌드 조건입니다. 대다수 조건부 옵션은 기능이 꺼져 있으면 "
                "안내 후 무시되며, `jqfmt`는 별도 안내 없이 사용되지 않습니다. "
                "기능 비트와 마운트 상태에 따른 제약도 있습니다.",
                "일반 VFS의 `ro`, `rw`, `nosuid` 등은 F2FS 전용 목록 집계에서 제외했습니다. "
                "`quota`와 `usrquota`의 활성화 동작은 같습니다. `usrjquota`, `grpjquota`, `prjjquota`, "
                "`test_dummy_encryption`의 두 선언은 각각 인자 있는 표기와 인자 없는 표기를 받습니다.",
                f"선언 외 조건은 [옵션 검증]({TAG_URL}/{SUPER}?h=v7.4#n1504)과 "
                f"[기본값]({TAG_URL}/{SUPER}?h=v7.4#n2594)에서 적용됩니다."))
    table(out, ("마운트 키", "분류", "값과 표기", "빌드 조건", "동작", "Windows 읽기 전용", "원본"), rows)
    return len(rows), specs_count, len(spellings)
def extract_ioctls(header, file, out):
    declarations = {}
    regex = r"^#define (F2FS_IOC_\w+)[\t ]+(?:\\\n\s*)?(_IO\w*)\(([^,]+),\s*(\d+)(?:,\s*(?:\\\n\s*)?([^)]+))?\)"
    for m in re.finditer(regex, header, re.M):
        name, op, magic, num, arg = m.groups()
        declarations[name] = (op, magic, int(num), arg or "", line_at(header, m.start()))
    declared = re.findall(r"^#define (F2FS_IOC_\w+)\b", header, re.M)
    check_keys("UAPI ioctl", declared, declarations)
    start = file.index("static long __f2fs_ioctl(")
    end = file.index("\nlong f2fs_ioctl(", start)
    pending = []
    dispatch = {}
    for line, text in enumerate(file[start:end].splitlines(), line_at(file, start)):
        case = re.match(r"\s*case (\w+):", text)
        if case:
            pending.append((case[1], line))
        returned = re.match(r"\s*return ([\w-]+)", text)
        if returned:
            for name, no in pending:
                if name in dispatch:
                    raise ValueError(f"중복 디스패치 {name}")
                dispatch[name] = returned[1], no
            pending.clear()
    check_keys("file.c ioctl", list(dispatch), IOCTL_NOTES)
    compat_start = file.index("\nlong f2fs_compat_ioctl(")
    compat_end = file.index("\n#endif", compat_start)
    compat = {
        m[1]: line_at(file, compat_start + m.start())
        for m in re.finditer(r"^[\t ]*case (\w+):", file[compat_start:compat_end], re.M)
    }
    compat_substitutes = {
        "FS_IOC_GETVERSION": "FS_IOC32_GETVERSION",
        "F2FS_IOC_GARBAGE_COLLECT_RANGE": "F2FS_IOC32_GARBAGE_COLLECT_RANGE",
        "F2FS_IOC_MOVE_RANGE": "F2FS_IOC32_MOVE_RANGE",
    }
    check_keys("compat ioctl", [compat_substitutes.get(name, name) for name in dispatch], compat)
    if not set(declarations).issubset(dispatch):
        raise ValueError("정의에 대응하는 디스패치 누락")

    rows = []
    for name, (handler, dispatch_line) in dispatch.items():
        category, desc = IOCTL_NOTES[name]
        uapi_field = "공용 Linux ABI"
        source = link(FILE, dispatch_line)
        if name in declarations:
            op, magic, number, arg, uapi_line = declarations[name]
            magic = "0xF5" if magic == "F2FS_IOCTL_MAGIC" else magic
            uapi_field = code(f"{magic}, {number}, {op}" + (f", {arg}" if arg else ""))
            source = link(UAPI, uapi_line) + " · " + source
        replacement = compat_substitutes.get(name)
        compat_link = link(FILE, compat[replacement or name], replacement or "전달")
        relation = "미제공."
        if name == "FS_IOC_GETFSLABEL":
            relation = "Windows 볼륨 정보 조회에서 레이블 제공."
        elif name == "F2FS_IOC_GET_FEATURES":
            relation = "마운트 시 기능 비트 검사. Linux 조회 API 미제공."
        if handler.startswith("-"):
            rel = "Linux에서 미지원."
        else:
            rel = code(handler)
        rows.append((code(name), category, uapi_field, rel, compat_link, desc, relation, source))
    native_line = line_at(file, file.index("\nlong f2fs_ioctl(", start) + 1)
    out.extend(("", f"## ioctl 명령 {len(dispatch)}개", "",
                f"F2FS UAPI {len(declarations)}개와 Linux 공용 ABI {len(dispatch)-len(declarations)}개가 "
                f"실제 네이티브 스위치에 등장합니다. 그중 휘발성 쓰기 두 번호는 명시적으로 "
                f"{code('-EOPNOTSUPP')}를 반환하므로 실제 처리 경로는 {len(dispatch)-2}개입니다.",
                f"{link(FILE, native_line, '네이티브 진입점')}과 "
                f"{link(FILE, line_at(file, compat_start + 1), '32비트 호환 진입점')}은 "
                "CP 오류 시 EIO, 체크포인트 준비 공간 부족 시 ENOSPC를 먼저 반환합니다. "
                "등록되지 않은 명령은 네이티브 ENOTTY, 호환 스위치 ENOIOCTLCMD입니다. "
                "호환 경로는 CONFIG_COMPAT에 한하며 세 번호를 아래와 같이 변환하고 다른 번호는 포인터만 변환합니다.",
                "암호화와 fs-verity는 각각 fscrypt 및 fs-verity 하위 시스템의 설정과 디스크 기능에 의존합니다. "
                "축소·재배치·TRIM·원자적 쓰기·압축 변경 경로의 권한, 파일 상태 및 쓰기 가능 여부는 각 핸들러에서 별도로 검사합니다.",
                f"UAPI의 SHUTDOWN 번호는 XFS의 GOINGDOWN과 동일합니다. "
                f"종료 모드는 전체·메타 동기화·동기화 생략·메타 플러시·fsck 필요 표시, "
                f"파일 trim 플래그는 discard·zeroout, 높은 I/O 우선순위 값은 1, "
                f"장치 별칭 상태값은 해제 0·예약 1입니다. {link(UAPI, 52, '관련 상수와 인자 구조')}",
                "Linux 전용 ioctl ABI는 Windows에 구현하지 않았습니다. Windows의 표준 파일시스템 정보와 FSCTL은 별도 경로입니다."))
    table(out, ("명령", "분류", "매직·번호·방향·인자", "실제 처리", "32비트 호환", "기능", "Windows 관계", "원본"), rows)
    return len(declarations), len(dispatch), len(compat)


GROUPS = {
    "f2fs_attrs": "<disk>/",
    "f2fs_feat_attrs": "features/",
    "f2fs_stat_attrs": "<disk>/stat/",
    "f2fs_sb_feat_attrs": "<disk>/feature_list/",
    "f2fs_tune_attrs": "tuning/",
}
PROC_NOTES = {
    "segment_info": "세그먼트 종류와 유효 블록 수",
    "segment_bits": "세그먼트의 유효 블록 비트맵",
    "iostat_info": "I/O 통계",
    "victim_bits": "희생 섹션 비트맵",
    "discard_plist_info": "discard 요청 대기열",
    "disk_map": "장치와 세그먼트 구성",
    "donation_list": "기부된 섹션의 배치",
    "inject_stats": "오류 주입 통계",
}


def preprocessor(lines):
    stack = []
    for line in lines:
        s = line.strip()
        if s.startswith("#ifdef "):
            stack.append(s.removeprefix("#ifdef "))
        elif s.startswith("#ifndef "):
            stack.append("!" + s.removeprefix("#ifndef "))
        elif s.startswith("#if "):
            stack.append(s.removeprefix("#if "))
        elif s.startswith("#endif"):
            stack.pop()
        elif s.startswith("#else"):
            stack[-1] = "!(" + stack[-1] + ")"
        elif s.startswith("#elif "):
            raise ValueError(f"복합 전처리 분기 {s}")
        else:
            yield line, tuple(stack)


def extract_sysfs(text, abi, out):
    declarations = {}
    for m in re.finditer(r"^([A-Z0-9_]+_ATTR)\(([^\n]*)\);\s*$", text, re.M):
        macro, args = m.groups()
        if not ("_RO_" in macro or "_RW_" in macro):
            continue
        position = {"F2FS_RW_ATTR": 2, "F2FS_RO_ATTR": 2, "FAULT_INFO_GENERAL_RW_ATTR": 1}.get(macro, 0)
        name = args.split(",")[position].strip()
        if macro == "F2FS_SB_FEATURE_RO_ATTR":
            name = "sb_" + name
        elif macro in ("F2FS_FEATURE_RO_ATTR", "F2FS_TUNE_RW_ATTR"):
            name = "base_" + name
        if name in declarations:
            raise ValueError(f"중복 sysfs 선언 {name}")
        declarations[name] = ("0444" if "_RO_" in macro else "0644", line_at(text, m.start()))

    prefix = "/sys/fs/f2fs/"
    documented = {
        m[1].removeprefix(prefix).rstrip("/"): line_at(abi, m.start())
        for m in re.finditer(r"^What:[\t ]+(\S+)", abi, re.M)
    }
    attrs, counts, names = {}, {}, set()
    for group, trail in GROUPS.items():
        m = re.search(rf"\b{group}\[\] = \{{(.*?)\n\}};", text, re.S)
        at = line_at(text, m.start(1))
        body = m[1].splitlines()
        guards = dict(preprocessor(body))
        count = 0
        for i, row in enumerate(body, at):
            a = re.search(r"\b(BASE_)?ATTR_LIST\((\w+)\)", row)
            if not a:
                continue
            base, token = a.groups()
            name = token.removeprefix("sb_") if group == "f2fs_sb_feat_attrs" else token
            decl_token = "base_" + token if base else token
            mode, decl_line = declarations[decl_token]
            category, desc = SYSFS_NOTES[name]
            path = trail + name
            if path in attrs:
                raise ValueError(f"중복 sysfs 경로 {path}")
            attrs[path] = (category, mode, guards[row], desc, i, decl_line)
            names.add(name)
            count += 1
        counts[trail] = count
    check_keys("sysfs 설명", list(names), SYSFS_NOTES)
    rows = []
    group_parent = [p.rstrip("/") for p in GROUPS.values()]
    for path, (category, mode, guards, desc, row, decl_line) in attrs.items():
        doc = documented.get(path)
        if doc is None:
            parent = next((p for p in group_parent if path.rsplit("/", 1)[0] == p and p in documented), None)
            doc_text = link(ABI, documented[parent], "그룹") if parent else "—"
        else:
            doc_text = link(ABI, doc, "개별")
        rows.append((code(path), category, code(mode), " 및 ".join(map(code, guards)) or "—", desc,
                     link(SYSFS, row, f"등록 {row}") + " · " + link(SYSFS, decl_line, f"선언 {decl_line}"), doc_text))
    unmatched = set(documented) - set(attrs)
    counterparts = {
        "<disk>/fault_rate": "<disk>/inject_rate",
        "<disk>/fault_type": "<disk>/inject_type",
        "<disk>/inject_timeout_type": "<disk>/inject_lock_timeout",
    }
    assert unmatched == set(counterparts) | {"features", "<disk>/feature_list"}
    out.extend(("", f"## sysfs 속성 파일 {len(attrs)}개", "",
                "아래 경로는 모두 `/sys/fs/f2fs/`를 기준으로 표시합니다. "
                "`<disk>`는 마운트의 장치 ID입니다. 빌드 조건을 만족하는 등록 행을 모두 합산했습니다. "
                "`0444`는 읽기, `0644`는 소유자 쓰기 허용입니다. 개별 store 콜백은 별도로 값과 장치 상태를 검사합니다.",
                " · ".join(f"{code(path)} {count}개" for path, count in counts.items()) + ".",
                f"ABI 문서의 경로 선언 {len(documented)}개 중 등록된 개별 파일과 일치하는 항목은 "
                f"{len(set(documented) & set(attrs))}개입니다. 문서에 개별 경로가 없는 등록 파일은 "
                f"{len(set(attrs) - set(documented))}개이며, 그중 기능 그룹의 하위 항목 "
                f"{counts['features/'] + counts['<disk>/feature_list/']}개는 그룹 단위로 설명됩니다. "
                "전역 `features/`는 커널 기능, 볼륨 `feature_list/`는 슈퍼블록 비트를 나타냅니다.",
                "Windows 커널 드라이버에 Linux sysfs 파일이나 조정 API는 없습니다. "
                "주 데이터 영역, 체크포인트, 인라인 주소, inode 및 슈퍼블록 체크섬 등은 마운트와 읽기에 필요한 범위에서 파서가 사용합니다."))
    table(out, ("등록 경로", "분류", "권한", "빌드 조건", "기능", "코드", "ABI 문서"), rows)
    out.extend(("### ABI 문서와 등록 경로가 다른 항목", "",
                "두 기능 그룹 경로는 디렉터리입니다. 아래 세 이름은 ABI 문서에 남은 표기로, 등록된 별칭 경로가 아닙니다."))
    table(out, ("문서 경로", "등록 경로 또는 종류", "근거"), [
        (code(path), code(counterparts[path]) if path in counterparts else "기능 디렉터리",
         link(ABI, documented[path]) + (" · " + link(SYSFS, attrs[counterparts[path]][4]) if path in counterparts else ""))
        for path in sorted(unmatched)
    ])

    proc_start = text.index("int f2fs_register_sysfs(")
    proc_end = text.index("\n\treturn 0;", proc_start)
    entries = []
    base_line = line_at(text, proc_start)
    proc_body = text[proc_start:proc_end].splitlines()
    proc_guards = dict(preprocessor(proc_body))
    for i, row in enumerate(proc_body, base_line):
        m = re.search(r'\bproc_create_single_data\("([^"]+)",\s*(\d+)', row)
        if m:
            entries.append((m[1], m[2], proc_guards[row], i))
    check_keys("procfs", [name for name, *_ in entries], PROC_NOTES)
    out.extend(("### 같은 파일에서 등록하는 procfs", "",
                "다음 항목은 `/proc/fs/f2fs/<disk>/`에 등록되며 sysfs 속성 집계에 포함하지 않습니다. "
                "Windows에 해당 인터페이스는 없습니다."))
    table(out, ("이름", "권한", "빌드 조건", "기능", "원본"), [
        (code(name), code(mode), " 및 ".join(map(code, guards)) or "—", PROC_NOTES[name], link(SYSFS, no))
        for name, mode, guards, no in entries
    ])
    return len(attrs), len(documented), len(set(attrs) & set(documented)), len(entries)
def extract_trace(text, out):
    classes = {}
    events = []
    count = Counter()
    guards = dict(preprocessor(text.splitlines()))
    regex = r"^(TRACE_EVENT(?:_CONDITION)?|DEFINE_EVENT(?:_CONDITION)?|DECLARE_EVENT_CLASS)\((\w+),(?:\s*(f2fs_\w+),)?"
    for m in re.finditer(regex, text, re.M):
        macro, primary, secondary = m.groups()
        line = line_at(text, m.start())
        count[macro] += 1
        if macro == "DECLARE_EVENT_CLASS":
            classes[primary] = line
            continue
        template, event = (primary, secondary) if macro.startswith("DEFINE_") else (None, primary)
        config = [s for s in guards[m[0].splitlines()[0]] if "CONFIG_" in s]
        condition = []
        if macro.endswith("_CONDITION"):
            start = m.end()
            definition = text[start:text.index("\n);", start)]
            slot = re.search(r"\bTP_CONDITION\(([^)]+)\)", definition)[1]
            condition.append({
                "folio->mapping": "folio의 주소 공간 매핑이 있을 때",
                "bio": "BIO가 있을 때",
                "ei": "extent 검색 결과가 있을 때",
            }[slot])
        events.append((event, template, line, config, condition))
    check_keys("trace", [name.removeprefix("f2fs_") for name, *_ in events], TRACE_NOTES)
    unused = set(classes) - {template for _, template, *_ in events if template}
    if unused:
        raise ValueError(f"등록에 쓰이지 않는 템플릿 {unused}")
    rows = []
    for name, template, line, config, condition in events:
        category, desc = TRACE_NOTES[name.removeprefix("f2fs_")]
        rows.append((code(name), category, desc,
                     ", ".join([*map(code, config), *condition]) or "—",
                     link(TRACE, classes[template], template) if template else "직접 선언",
                     link(TRACE, line)))
    out.extend(("", f"## 트레이스 이벤트 {len(events)}개", "",
                "트레이스 이벤트 그룹 이름은 `f2fs`입니다. 직접 선언 "
                f"{count['TRACE_EVENT'] + count['TRACE_EVENT_CONDITION']}개, 템플릿 인스턴스 "
                f"{count['DEFINE_EVENT'] + count['DEFINE_EVENT_CONDITION']}개입니다. "
                f"그중 조건부 이벤트는 {count['TRACE_EVENT_CONDITION'] + count['DEFINE_EVENT_CONDITION']}개입니다. "
                f"템플릿 {len(classes)}개는 이벤트 개수에 포함하지 않았습니다. 템플릿의 정의 행은 표에서 연결합니다.",
                "빌드 조건 열은 헤더의 전처리 조건이며, 조건부 이벤트의 기록 조건도 함께 표시합니다. "
                "압축·오류 주입처럼 호출 경로가 선택 기능에 속하는 이벤트는 해당 기능이 실행될 때 기록됩니다. "
                "Windows 드라이버에서 Linux tracepoint 또는 대응 ETW 이벤트는 제공하지 않습니다."))
    table(out, ("이벤트", "분류", "기능", "빌드·기록 조건", "템플릿", "원본"), rows)
    return len(events), len(classes)


def generate(source):
    def read(path):
        return (source / path).read_text(encoding="utf-8")

    out = [
        "# Linux 7.4 F2FS 인터페이스 전수 목록",
        "",
        "Linux v7.4의 소스를 기준으로 확인했습니다. 공개 옵션, 명령, 파일 경로와 이벤트 이름은 "
        "커널에서 사용하는 표기를 유지했습니다. Windows 관계는 이 프로젝트의 네이티브 읽기 전용 드라이버 기준입니다.",
        "",
        "Linux의 쓰기·복구·관리 정책과 이미 만들어진 디스크 구조의 읽기 지원은 별개입니다. "
        "예를 들어 Windows는 인라인 데이터와 체크포인트를 읽지만 Linux 마운트 스위치와 관리 ABI는 노출하지 않습니다.",
        "",
        "원본은 작성 시 검증한 커널 아카이브를 사용합니다. "
        "[Linux 7.4 아카이브](https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.4.tar.xz)",
        "",
    ]
    marker = len(out)
    summary = [
        extract_kconfig(read(KCONFIG), out),
        extract_mount(read(SUPER), out),
        extract_ioctls(read(UAPI), read(FILE), out),
        extract_sysfs(read(SYSFS), read(ABI), out),
        extract_trace(read(TRACE), out),
    ]
    kconfig, mount, ioctl, sysfs, trace = summary
    intro = []
    table(intro, ("범위", "건수"), [
        ("Kconfig", f"{kconfig}개"),
        ("마운트", f"기본 키 {mount[0]}개 · 파서 선언 {mount[1]}개 · 부정형 포함 표기 {mount[2]}개"),
        ("ioctl", f"F2FS 전용 {ioctl[0]}개 · 네이티브 스위치 {ioctl[1]}개 · 32비트 호환 스위치 {ioctl[2]}개"),
        ("sysfs", f"등록 파일 {sysfs[0]}개 · ABI 문서 경로 {sysfs[1]}개 · 개별 일치 {sysfs[2]}개"),
        ("procfs", f"같은 구현에서 등록하는 보조 파일 {sysfs[3]}개"),
        ("트레이스", f"이벤트 {trace[0]}개 · 템플릿 {trace[1]}개"),
    ])
    out[marker:marker] = intro
    out.extend((
        "## 재현",
        "",
        "저장소 루트에서 Linux 7.4 소스 디렉터리를 지정합니다. "
        "생성기는 선언·등록 경로를 추출하고 설명표의 누락과 미사용 항목을 점검합니다. "
        "`--check`는 현재 문서가 이 결과와 일치하는지 검사합니다.",
        "",
        "```powershell",
        r"uv run --no-project -- python .\tools\inventory_interfaces.py .\.lab\linux\linux-7.4 --check",
        "```",
    ))
    return "\n".join(out).rstrip() + "\n", summary


def main():
    cli = ArgumentParser(description=__doc__)
    cli.add_argument("source", type=Path, help="압축을 푼 Linux 7.4 루트")
    cli.add_argument("--check", action="store_true", help="기존 문서 내용 비교")
    args = cli.parse_args()
    makefile = (args.source / "Makefile").read_text(encoding="utf-8")
    version = tuple(int(re.search(rf"^{name}\s*=\s*(\d+)", makefile, re.M)[1])
                    for name in ("VERSION", "PATCHLEVEL", "SUBLEVEL"))
    if version != (7, 4, 0):
        raise SystemExit(f"Linux 7.4 원본이 필요합니다. 현재 소스 {version}")
    document, counts = generate(args.source)
    if args.check:
        if OUTPUT.read_text(encoding="utf-8") != document:
            raise SystemExit("문서 내용이 자동 대조 결과와 다릅니다.")
    else:
        OUTPUT.write_text(document, encoding="utf-8", newline="\n")
    print(f"검증 완료 Kconfig, 마운트, ioctl, sysfs, 트레이스 {counts}")


if __name__ == "__main__":
    main()
