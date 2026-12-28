# Linux 7.4 F2FS 기능별 판정표

[전체 순서와 검증 현황](README.md) · [구조별 필드](disk.md) · [런타임 구현](runtime.md) · [Linux 인터페이스](interfaces.md)

표는 Windows 네이티브 드라이버를 대상으로 한다. **허용**은 기능 비트가 켜져 있어도 볼륨을 읽을 수 있다는 뜻이다. **처리**는 해당 형식의 해석이나 검증까지 수행한다. **거부**는 볼륨 전체 또는 개별 inode를 열지 않는다는 뜻이다. 허용한 기능 중 실제 표본이 없는 것은 별도로 표시했다. Linux에서 활성화할 수 있는 기능과 개별 파일에 실제로 적용된 기능은 다르다.

## 슈퍼블록의 기능 비트 17개

원본은 [fs/f2fs/f2fs.h의 F2FS_FEATURE_*](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n276)다. 필드는 슈퍼블록 내부의 +2180에 있다. 아래 값은 16진수다.

| ID | 비트 | 이름 | Linux에서의 의미 | Windows 읽기 경로와 검증 |
|---|---|---|---|---|
| S01 | 00001 | ENCRYPT | fscrypt의 이름·내용 암호화 | 볼륨 허용. 암호화 inode 거부. 키 관리·복호화 미구현 |
| S02 | 00002 | BLKZONED | 존 순차 쓰기 제약과 용량 차이 | 볼륨 거부. 장치 및 zone 기하 검증 필요 |
| S03 | 00004 | ATOMIC_WRITE | 파일 단위 원자 갱신 | 볼륨 허용. 확정된 데이터만 읽고 트랜잭션 생성은 제외 |
| S04 | 00008 | EXTRA_ATTR | inode 주소 영역 앞부분에 추가 필드 | 처리. 4바이트 단위 오프셋을 modern과 journal에서 검증 |
| S05 | 00010 | PRJQUOTA | 파일별 프로젝트 ID와 할당량 | 허용. ID 및 한도는 Windows로 변환하지 않음. 쓸 때는 프로젝트별 사용량도 [기록](../../native/README.md#quotas)한다 |
| S06 | 00020 | INODE_CHKSUM | UUID, inode 번호 및 세대를 포함한 inode CRC | 처리. 정상 및 CRC 변조 검증 |
| S07 | 00040 | FLEXIBLE_INLINE_XATTR | inode별 인라인 xattr 공간 | 처리. 파일 데이터의 경계를 계산하고 인라인·외부 노드의 확장 속성 이름과 값을 읽는다. [Windows EA](../../native/README.md#extended-attributes)로는 `user.*`만 조회 가능 |
| S08 | 00080 | QUOTA_INO | 할당량을 숨은 inode에 저장 | 처리. 쓸 때 사용자·그룹·프로젝트별 [사용량을 갱신](../../native/README.md#quotas)한다. 한도는 적용하지 않음 |
| S09 | 00100 | INODE_CRTIME | 생성 시각 확장 | 처리. 생성 시각이 없으면 메타데이터 변경 시각으로 대체. [파일 시각](../../native/README.md#timestamps)은 100 ns 단위로 반환 |
| S10 | 00200 | LOST_FOUND | 복구용 디렉터리 | 허용. 기존 항목 열거만 가능. 고아 파일 복구 제외 |
| S11 | 00400 | VERITY | 파일 끝 너머의 Merkle 트리 및 검증 설명자 | 암호화하지 않은 일반 파일의 [서명 없는 v1 형식](../../native/README.md#fs-verity)을 검증한다. [압축 파일](../../tests/fixtures/combined-7.3.8.txt)은 압축을 푼 뒤 검증한다. SHA-256·SHA-512, 선택적 salt, 1 KiB부터 파일시스템 블록 크기까지 2의 거듭제곱 단위의 검증 블록 지원. 루트 해시의 발행자 인증은 미지원 |
| S12 | 00800 | SB_CHKSUM | 슈퍼블록 CRC | 처리. 정상 복사본을 선택하며 두 사본 손상 시 거부 |
| S13 | 01000 | CASEFOLD | 디렉터리별 Unicode 정규화·대소문자 무시 | `+F` 디렉터리의 일반 열기와 이름 지정 조회에 [Unicode 12.1 비교](../../native/README.md#file-name-lookup)를 적용한다. 암호화된 이름은 미지원 |
| S14 | 02000 | COMPRESSION | 클러스터 단위 압축 | 읽기 지원. LZO·LZO-RLE·LZ4·LZ4HC·Zstd의 4~256페이지 클러스터와 선택적 CRC32 검증 |
| S15 | 04000 | RO | 읽기 전용으로 제작한 특수 레이아웃 | [SSA가 없는 단일 장치 이미지](../../native/README.md#read-only-images)를 지원한다. 마운트와 미디어 재검증 때 SIT와 모든 활성 inode의 주소 트리를 대조한다. main 영역 한도는 4 KiB 블록에서 72 GiB, 16 KiB 블록에서 288 GiB |
| S16 | 08000 | DEVICE_ALIAS | 하나의 inode에 별도 장치를 연결 | 볼륨 거부. 장치별 주소·경계·동일성 검증 필요 |
| S17 | 10000 | PACKED_SSA | 한 블록에 여러 4 KiB 요약을 배치 가능 | [16 KiB 표본](../../tests/fixtures/packed-ssa.txt)에서 블록당 4개 요약을 읽는다. [압축·fs-verity 표본](../../tests/fixtures/wide-7.3.8.txt)도 검증했다. 이 비트가 없는 [일반 16 KiB 표본](../../tests/fixtures/plain-ssa.txt)은 블록당 16 KiB 요약 하나를 읽는다. 4 KiB 블록의 packed 단일 요약은 합성 시험을 통과했다. [SSA 없는 16 KiB RO](../../tests/fixtures/readonly16-7.3.8.txt)에서도 이 비트에 따라 체크포인트 저널의 위치가 달라진다. |

S04·S06·S07·S09·S12 조합은 테스트 이미지의 0x968이다. 모르는 비트는 마운트를 거부한다. [특수 RO의 기하 검사](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/super.c?h=v7.4#n4325), [요약 크기 산식](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/super.c?h=v7.4#n4543), [추가 필드의 의존성](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/inode.c?h=v7.4#n338)을 함께 확인한다.

## 체크포인트 플래그 15개

[원본 CP_*_FLAG](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.4#n175). 두 팩의 첫 블록과 마지막 블록을 각각 검증한 후 최신 유효 세대를 고른다. CRC가 유효하더라도 현재 정책에 맞지 않는 최신 팩이면 임의로 과거 세대로 되돌리지 않는다.

| 비트 | CP 이름 | 의미와 읽기 정책 |
|---|---|---|
| 0001 | UMOUNT | 정상 언마운트 때 저장한 노드 요약 3개를 반영한다. 재마운트 후 남은 fsync 로그도 확인한다. SSA 없는 특수 RO 형식에서는 필수 |
| 0002 | ORPHAN_PRESENT | CP 팩에 있는 고아 목록 전체를 검사하고 해당 inode를 읽기 대상에서 제외. 블록당 최대 1,020개(4 KiB) 또는 4,092개(16 KiB) |
| 0004 | COMPACT_SUM | 요약 앞쪽에 저널을 연속 배치. 일반 요약과 분리 처리 |
| 0008 | ERROR | 체크포인트 오류. 거부 |
| 0010 | FSCK | 검사 필요. 거부 |
| 0020 | FASTBOOT | UMOUNT가 없어도 노드 요약 3개가 있는 배치로 해석 |
| 0040 | CRC_RECOVERY | warm-node 로그와 체크포인트의 세대 및 CRC를 대조하고 [지원되는 변경](../../native/README.md#read-only-recovery)을 메모리에서 재생 |
| 0080 | NAT_BITS | 비어 있거나 꽉 찬 NAT 블록의 가속 정보. 주소 선택 비트맵과 별개. 가속 생략 |
| 0100 | TRIMMED | 미사용 공간 정리 완료. 읽기에 영향 없음 |
| 0200 | NOCRC_RECOVERY | 체크포인트 자체 CRC는 검사한다. 이 모드의 비정상 종료 및 로그 재생은 미지원 |
| 0400 | LARGE_NAT_BITMAP | CRC는 바이트 192, NAT는 196부터 시작하며 SIT가 뒤따른다. [Linux 7.3.8 표본](../../tests/fixtures/nat-7.3.8.txt)에서 128 MiB 단일 블록과 320 GiB 추가 블록을 검사했다. [Windows 게스트](../../native/tests/HyperV.md)에서 경계 양쪽의 파일을 읽었다. |
| 0800 | QUOTA_NEED_FSCK | 할당량 검사 필요. 파일에는 영향이 없어 허용한다. 쓸 때는 할당량을 바꾸지 않고 [이 표시를 유지](../../native/README.md#quotas) |
| 1000 | DISABLED | 체크포인트 비활성. 거부 |
| 2000 | DISABLED_QUICK | 빠른 비활성화 상태. 거부 |
| 4000 | RESIZEFS | 크기 조정 중. 거부 |

위 목록에 없는 체크포인트 비트가 설정되면 거부한다.

## inode, 노드 및 블록의 구분자

[인라인 플래그](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/include/linux/f2fs_fs.h?h=v7.4#n285), [i_advise](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n861), [i_flags](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n3465)를 구분한다. 같은 숫자가 필드마다 다른 뜻이다.

| 비트 | i_inline | i_advise |
|---|---|---|
| 01 | INLINE_XATTR · 내부 xattr 공간 | COLD · 저빈도 갱신 힌트 |
| 02 | INLINE_DATA · inode 내부 데이터 | LOST_PINO · 상위 inode 정보 재확인 필요 |
| 04 | INLINE_DENTRY · inode 내부 디렉터리 | ENCRYPT · 암호화 적용 |
| 08 | DATA_EXIST · 인라인 데이터 존재 표시 | ENC_NAME · 이름 암호화 표시 |
| 10 | INLINE_DOTS · 이전 형식의 암시적 점 항목 | KEEP_SIZE · 할당 후 기존 파일 길이 유지 |
| 20 | EXTRA_ATTR · 추가 필드 길이 사용 | HOT · 고빈도 갱신 힌트 |
| 40 | PIN_FILE · GC 이동 제한 | VERITY · 검증 필요 |
| 80 | COMPRESS_RELEASED · 압축 예약 블록 반환 | TRUNC · 잘라내기 상태 |

| i_flags 값 | 이름 | 기능 |
|---|---|---|
| 00000004 | COMPR | 압축 적용 또는 디렉터리 상속 정책 |
| 00000008 | SYNC | 동기 갱신 |
| 00000010 | IMMUTABLE | 변경 금지 |
| 00000020 | APPEND | 추가 쓰기만 허용 |
| 00000040 | NODUMP | 덤프 제외 |
| 00000080 | NOATIME | 접근 시간 갱신 생략 |
| 00000400 | NOCOMP | 압축 제외 |
| 00001000 | INDEX | 해시 디렉터리 |
| 00010000 | DIRSYNC | 디렉터리 변경 동기화 |
| 20000000 | PROJINHERIT | 프로젝트 ID 상속 |
| 40000000 | CASEFOLD | 해당 디렉터리 안의 이름에 볼륨의 Unicode 비교 규칙 적용 |
| 80000000 | DEVICE_ALIAS | 장치 별칭 파일 |

- 일반 데이터 주소 0과 0xFFFFFFFF는 각각 구멍과 미기록 예약이며 읽으면 0을 반환한다. 0xFFFFFFFE는 압축 클러스터의 첫 슬롯에만 허용한다. 뒤에는 최소 1개, 최대 클러스터 페이지 수보다 하나 적은 수의 물리 주소가 연속한 슬롯에 들어가며 나머지는 빈 슬롯이나 예약으로 채울 수 있다. 각 물리 주소는 SIT와 SSA 또는 현재 요약으로 검증한다.
- 노드 푸터 flag 하위 3비트는 cold, fsync, dentry 순서다. 나머지는 노드 트리 내 오프셋이다. 읽을 때 노드 번호·소유 inode·트리 위치를 대조한다.
- SIT의 vblocks는 하위 10비트가 유효 블록 수, 상위 6비트가 종류다. NAT/SIT 버전 비트맵은 높은 비트부터, 디렉터리 할당 비트맵은 낮은 비트부터 해석한다.
- 확장 속성 이름 공간은 [xattr.h](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/xattr.h?h=v7.4#n26)의 USER(1), POSIX_ACL_ACCESS(2), POSIX_ACL_DEFAULT(3), TRUSTED(4), LUSTRE(5), SECURITY(6), ADVISE(7), ENCRYPTION(9), VERITY(11)다. 이름 공간이 존재해도 Windows 보안 설명자로 자동 변환되지는 않는다.
- [압축 알고리즘](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n1631)은 LZO(0), LZ4(1), ZSTD(2), LZORLE(3)다. 클러스터의 페이지 수는 2의 i_log_cluster_size승이며 i_compress_flag의 비트 0은 체크섬, 상위 8비트는 수준이다.
- [읽기 구현](../../native/f2core.c)은 로그 크기 2~8에서 LZO·LZO-RLE·LZ4 수준 0, LZ4HC 3~16, Zstd 0~22를 허용한다. [Linux의 저장 형식](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/compress.c?h=v7.4#n675)에 맞춰 24바이트 헤더와 실제 페이지 수를 대조한다. 체크섬이 있으면 압축 바이트에만 초기값 0xF2F52010의 CRC32를 계산한다. [LZO·LZO-RLE 블록](../../native/f2lzo.c), [공식 LZ4 v1.11.1로 해제하는 블록](../../native/f2lz4.c), [사전을 쓰지 않는 단일 Zstd 프레임](../../native/f2zstd.c)은 입력 전체를 소비하고 정확히 한 클러스터 크기로 해제돼야 한다.
- [LZ4 해제기](../../native/vendor/lz4/README.md)를 호출하기 전에 입력의 참조 거리가 0인지 검사한다. 마지막 토큰 하위 4비트는 Linux에서 기록하는 0만 허용한다. 이 두 조건을 모두 확인해야 [체크섬 없는 표본 두 개](../../native/tests/Test-GuestLz4Tokens.ps1)에서 의도한 손상을 거부할 수 있다.
- 압축 일반 파일의 inode와 직접 노드가 담을 수 있는 데이터 주소 수는 각각 클러스터 페이지 수의 배수로 내린다. 256페이지라면 직접 노드의 1,018개 중 768개를 쓴다. 간접 노드의 NID는 1,018개를 유지한다. 압축 정책을 상속하는 디렉터리는 주소 수를 줄이지 않는다. [혼합·간접 노드 표본](../../tests/fixtures/cluster-7.3.8-expected.json)과 [inode에 주소가 하나도 남지 않는 표본](../../tests/fixtures/zero-slots-expected.json)을 검사했다. 압축 파일의 이중 간접 노드는 실제 표본 검증이 남았다.
