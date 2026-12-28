# Linux 7.4 F2FS와 Windows 읽기 전용 드라이버

2026년 12월 20일에 나온 정식판 **Linux 7.4**를 기준으로 고정했다. 이전 기준인 7.3.8의 목록은 [이전 커밋](https://github.com/backryun/F2FSwin/tree/0a7d6c1f1adf2ea6277bd96771cdcb903168c2425557593f2eda21bd3f80f9e9/docs/linux-7.3.8)에 남아 있다. Windows 측 대상은 [native](../../native) 아래 x64 커널 드라이버다. 기존 WinFsp 프로그램의 기능을 이 드라이버의 실적으로 합산하지 않는다.

## 7.3.8에서 달라진 점

디스크 형식은 바뀌지 않았다. 슈퍼블록 기능 17개, 체크포인트 플래그 15개, inode 플래그 28개, 전용 ioctl 31개와 마운트 키 57개가 그대로다. 드라이버도 고칠 것이 없었다.

| 7.4의 변경 | F2FSwin에서 확인한 것 |
|---|---|
| 메타·노드·압축 블록을 페이지 캐시 대신 [전용 캐시](runtime.md#파일별-기능)에 둔다 | Linux 내부 구현이라 옮기지 않는다 |
| NAT·SIT·고아 목록·디렉터리·inode·xattr의 개수와 위치를 상수 대신 [블록 크기로 계산](disk.md#블록-크기에-따라-달라지는-배치)한다 | 4 KiB와 16 KiB의 결과가 기존 상수, `f2core.c`의 계산과 같다. 7.4도 블록 크기와 페이지 크기가 다르면 마운트하지 않는다 |
| 압축 캐시에서 다른 스레드가 이미 채운 항목을 덮어쓰지 않는다 | [드라이버의 캐시](../../native/contents.c)는 완성된 내용을 잠금 안에서 한 번만 넣는다 |
| fs-verity 설명자의 길이를 읽기 전에 검사한다 | [길이가 256바이트가 아니면](../../native/f2verity.c) 거부한다 |
| 여러 장치 없이 device alias만 켠 볼륨을 거부한다 | 이 기능 비트가 있는 볼륨을 모두 거부한다. 7.3.8에도 들어간 수정이다 |

7.4.0을 정식 소스로 빌드해 기존 표본과 같은 작업을 시켰다. [그렇게 만든 이미지](../../tests/fixtures/linux-7.4.txt)를 수정하지 않은 파서로 읽어 내용과 복구 결과를 대조했다.

## 무엇을 열어 볼지

| 질문 | 문서 | 범위 |
|---|---|---|
| 디스크의 어느 바이트를 읽어야 하는가 | [구조체 32개와 필드 177개](disk.md) | 기본 헤더의 25개, 확장 속성·ACL·압축·verity 7개. 4 KiB와 16 KiB 배치, 길이, union, 원본 행 |
| 이 볼륨과 파일을 안전하게 해석할 수 있는가 | [기능별 판정표](features.md) | 슈퍼블록 기능 17개, CP 플래그 15개, inode 플래그 28개, 특수 블록 주소와 확장 속성 |
| Linux가 어디서 어떤 일을 하는가 | [모듈별 기능](runtime.md) · [정의 색인](runtime-index.tsv) | fs/f2fs의 33개 파일, 함수 1,636개를 포함한 정의 2,420개 |
| Linux에서 무엇을 설정하거나 호출할 수 있는가 | [외부 인터페이스](interfaces.md) | Kconfig 15개, 마운트 키 57개, 전용 ioctl 31개, sysfs 164개, procfs 8개, 트레이스 이벤트 90개 |
| 무엇이 실제로 검증됐는가 | [네이티브 드라이버 안내](../../native/README.md) | 테스트 범위, 패키지 생성, 설치·서명 및 미검증 부분 |

이 범위는 F2FS 전용 원본에 선언된 항목을 대상으로 한다. 공용 VFS, fscrypt, fs-verity, 블록 계층, Unicode 표, 압축 라이브러리 전체 내부는 별도 의존성이다. f2fs-tools와 Linux 5.10·6.12로 만든 표본을 사용했고, Linux 7.3.8에서 파일 추가와 정상 언마운트를 거친 [별도 이미지](../../tests/fixtures/linux-7.3.8.img.gz)도 검사했다. [Linux 7.4로 만든 표본](../../tests/fixtures/linux-7.4.txt)은 두 블록 크기의 압축·fs-verity, 확장 속성 복구와 320 GiB NAT 경계를 다룬다.

## 디스크를 따라가는 순서

```text
파티션 시작
  ├─ SB 0, SB 1   크기, 기능, 각 영역의 주소, CRC
  ├─ CP 1, CP 2   유효 세대, 비트맵, 고아 목록, 요약과 저널
  ├─ SIT          세그먼트별 유효 블록
  ├─ NAT          NID에서 노드 블록으로 변환
  ├─ SSA          블록에서 소유 노드로 역추적
  └─ Main         inode, 주소 노드, 디렉터리, 데이터, 외부 속성
```

1. 첫 슈퍼블록의 형식과 경계를 확인한다. 첫 사본을 사용할 수 없을 때 두 번째 사본을 검사한다.
2. CP 팩의 시작과 끝을 모두 검증하고 버전이 최신인 완결 팩을 선택한다. 고아 목록을 검사하고 [지원하는 fsync 기록](../../native/README.md#read-only-recovery)을 메모리에 반영한다.
3. 루트 inode 3부터 시작한다. NID를 NAT 저널에서 먼저 찾고 없을 때만 버전 비트맵이 가리키는 NAT 사본을 사용한다. SIT와 노드 푸터로 해당 블록이 유효한지 확인한다.
4. 디렉터리에서 이름이 차지한 8바이트 슬롯 수를 계산해 자식 inode 번호를 얻는다. 디렉터리가 inode 내부에 있는 경우와 별도 블록인 경우를 구분한다.
5. 데이터가 inode 내부에 있으면 검증한 길이만 복사한다. 일반 데이터는 inode 주소, 직접 노드 두 개, 간접 노드 두 개, 이중 간접 노드 한 개 순으로 찾는다. 0과 미기록 예약 주소에서는 0을 반환한다. 할당된 블록은 SIT 확인 후 SSA 또는 현재 세그먼트 요약의 부모 NID·버전·슬롯을 검사한다. SSA가 없는 `RO` 형식은 마운트할 때 전체 주소 트리와 SIT의 할당 내역을 대조한다.
6. Windows는 원본 장치를 파일시스템 아래에서 읽는다. 반환 경로에는 파일·볼륨 정보, 핸들별 디렉터리 커서, 파일 위치, 공유 접근, 읽기 전용 상태가 필요하다.

## 구현 순서와 완료 조건

**이미지 통과**는 커널과 같은 C 코드를 사용자 모드 하네스로 검증했다는 뜻이다. **구현**은 코드가 존재한다는 뜻이며 실제 Windows 커널에서의 동작 확인과 구별한다. 미지원 형식을 명시적으로 거부하는 것과 그 기능을 지원하는 것도 구분한다.

| 순서 | 항목 | 상태 및 다음 완료 조건 |
|---|---|---|
| 01 | 기준 소스, 디스크 필드와 기능 목록 | 원본 해시·버전과 필드 수 검증. 버전 변경 시 목록 차이를 먼저 검토 |
| 02 | SB, 구역 경계, CRC와 대체 사본 | [Linux 7.3.8](../../tests/fixtures/sectors-7.3.8.txt)과 [Windows 게스트](../../native/tests/HyperV.md)에서 512n·512e·4Kn 각각에 4 KiB와 16 KiB 블록을 조합한 6건 통과. 실제 저장장치 검증은 남아 있다. |
| 03 | CP 두 세대, CRC, 비트맵, compact/일반 요약 | [Linux 7.3.8 표본 3개](../../tests/fixtures/nat-7.3.8.txt)에서 일반·확장 NAT를 대조했다. 320 GiB 표본의 4,608바이트 NAT 비트맵이 CP 추가 블록으로 넘어가는 경계를 [Windows 게스트](../../native/tests/HyperV.md)에서 확인했다. 확장 NAT 플래그 없이 SIT만 추가 블록에 두는 배치는 합성 검사 |
| 04 | NAT 사본과 저널, 노드 소유자와 트리 위치 | 이미지 통과. 저널에만 있는 루트와 새 파일 확인 |
| 05 | inode, 인라인 파일·폴더, 일반 디렉터리 | 이미지 통과. 추가 필드의 의존성·길이·링크 수·블록 수·CRC, 잘못된 verity 플래그 조합 거부 확인 |
| 06 | 직접·간접·이중 간접, 희소 파일, EOF | 이미지 통과. 13 MiB 전체 해시와 5 GiB 너머의 끝부분 대조 |
| 07 | SIT 버전과 저널, 유효 비트 검사 | 이미지 통과. 사본 선택과 저널 우선순위 확인. 미할당 블록, 세그먼트 종류 오류와 중복 저널 거부 |
| 08 | Windows 이름 변환, 열거·재개, 파일·볼륨 정보 | 조회 코드 하네스에서 12개 디렉터리 형식과 짧은 버퍼를 확인했다. [Windows 탐색기](../../native/tests/HyperV.md)에서 한글 폴더를 열었고 게스트 검사에서 한 디렉터리의 240개 파일을 모두 열거했다. Windows가 허용하지 않는 이름은 [대체 문자](../../native/README.md#names-that-windows-cannot-use)로 바꾸며 [Linux 표본](../../tests/fixtures/names-7.3.8.txt)의 이름과 내용을 대조했다. |
| 09 | 커널 마운트, 읽기, 쓰기 차단, 정리·제거 | Windows 11 게스트에서 기존 276개와 Zstd 비교 표본 16개 읽기·복사, 희소 구간, 변경 요청 5종 거부, 읽기 취소 12건과 VHD 10개 해시 불변을 확인. [T:와 문자 없는 경로의 잠금·분리](../../native/tests/HyperV.md), 읽기 전용 매핑 유지 중 잠금 거부와 해제 후 재마운트, 열린 파일이 있는 VHD 분리·재연결 통과 |
| 10 | SSA 역참조, 현재 세그먼트 요약, 타 파일 오연결 | 이미지 통과. 일반 SSA와 현재 세그먼트의 일반·compact 요약을 확인. 다른 파일이나 다른 슬롯의 유효 블록 거부. 2페이지 compact SSR은 합성 검사 |
| 11 | 7.3.8과 [7.4](../../tests/fixtures/linux-7.4.txt) 기록 표본, 서명과 Windows 검증 VM | Linux·C·테스트 서명한 Windows 드라이버에서 일반 파일 7개와 압축 시험 디스크 3개의 파일 22개 해시 일치. [Hyper-V 시험](../../native/tests/HyperV.md)에서 Driver Verifier 표준 검사와 대조군 병렬 읽기 64회 수행. 블록 소유권이 충돌하는 복구 표본의 마운트 거부도 확인했다. 장기 부하와 배포용 서명은 남아 있다. |
| 12 | xattr·ACL·소유권, 하드 링크, 심볼릭 링크, casefold | 부분. [`user.*` 확장 속성 조회, 하드 링크의 경로 열거·파일 ID·공유 모드, 볼륨 내부 심볼릭 링크, `+F` 디렉터리의 Unicode 12.1 이름 조회](../../native/tests/HyperV.md)를 검증했다. Linux 권한 적용, 암호화된 이름 조회는 미지원 |
| 13 | 특수 RO, packed SSA, 큰 페이지, 다중 장치·존 | 부분. SSA 없는 특수 RO의 main 영역 한도는 [4 KiB 블록](../../tests/fixtures/readonly-7.3.8.txt)에서 72 GiB, [16 KiB 블록](../../tests/fixtures/readonly16-7.3.8.txt)에서 288 GiB다. [Windows 게스트](../../native/tests/HyperV.md)에서 두 블록 크기와 중복 주소 거부를 확인했다. [16 KiB 일반 SSA와 packed SSA](../../native/tests/test_packed.py)의 요약 위치와 저널 크기도 검증했다. 다중 장치·존은 미지원 |
| 14 | LZO, LZ4, Zstd, LZO-RLE | 네 가지 형식의 읽기를 [Windows 게스트](../../native/tests/HyperV.md)에서 확인. [miniLZO 2.10과 RLE 확장](../../native/vendor/minilzo/README.md), [LZ4 v1.11.1](../../native/vendor/lz4/README.md), [Zstd v1.6.0](../../native/vendor/zstd/README.md)을 사용한다. 4 KiB 볼륨에서 최대 1 MiB, [16 KiB 볼륨](../../tests/fixtures/wide-7.3.8.txt)에서 최대 4 MiB 클러스터를 읽는다. LZ4HC와 일반 구간 혼합, 선택적 체크섬도 지원한다. 압축 쓰기는 미지원 |
| 15 | fs-verity, fscrypt | 부분. [fs-verity v1 검증](../../native/README.md#fs-verity)은 압축 파일에도 적용한다. [4 KiB·16 KiB 시험](../../native/tests/test_combined.py)에서 압축 해제 후 1·2·4·8·16 KiB 단위로 검증했다. 내장 서명과 fscrypt는 미지원 |
| 16 | 비정상 종료의 읽기 전용 복구 뷰 | 부분. [강제 리셋 표본](../../tests/fixtures/recovery-7.3.8.txt)으로 고아 inode 제외와 인라인·직접 노드를, [여러 세그먼트에 걸친 표본](../../tests/fixtures/replay-7.3.8.txt)으로 간접·이중 간접 영역의 생성과 갱신, 같은 이름의 단일 링크 파일 교체를 확인했다. [복구 한도](../../native/README.md#read-only-recovery)를 넘으면 마운트를 거부한다. |
| 별도 | 파일 생성·변경, 할당, 체크포인트 저장, GC, TRIM, 크기 변경, 원자 쓰기 | 읽기 전용 범위에서 실행하지 않는다. Linux 작동 원리는 모듈 문서에서 분류 |

## 구조체별 구현 위치와 남은 작업

번호는 [디스크 필드 표](disk.md)에 있는 번호다. Windows 코드는 [f2core.c](../../native/f2core.c)에 있고 검사항목은 [기본 회귀 테스트](../../native/tests/test_core.py)와 [7.3.8 교차 검사](../../native/tests/test_linux738.py)에 있다. 읽기에 필요한 필드만 소비하므로 구조체의 일부 필드를 건너뛰는 경우도 명시했다.

| 번호 | 읽기 경로 | 지원 범위 또는 보류 사유 |
|---|---|---|
| [D01](disk.md#d01) | `parse_super` | 다중 장치 경로가 있으면 거부. 보조 장치 매핑은 13단계 |
| [D02](disk.md#d02) | `parse_super` | 위치·기하·기능·UUID·레이블, 설정된 경우 CRC. 복사본 복구 쓰기 없음 |
| [D03](disk.md#d03) | `checkpoint_copy`, `parse_checkpoint` | 앞뒤 CRC와 세대·오프셋·비트맵·저널. 가속용 NAT bits는 공간만 검사 |
| [D04](disk.md#d04) | `recover_orphans` | [여러 블록에 걸친 고아 목록](../../tests/fixtures/orphans-7.3.8.txt)의 순번, 개수, 중복과 각 inode의 링크 수를 검사한다. 4 KiB에서 2,041개, 16 KiB에서 4,093개의 파일 ID 접근 차단을 확인했다. |
| [D05](disk.md#d05) | `recover_orphans` | 목록 블록 끝의 순번·전체 블록 수·항목 수. 7.4에서 별도 구조체로 나뉘었고 위치는 그대로다 |
| [D06](disk.md#d06) | `address_for_page` | 선택적 extent 가속은 생략. 노드 트리를 따라 위치를 찾음 |
| [D07](disk.md#d07) | `map_node`, `scan_log` | NID, 소유 inode, 예상 트리 위치. warm-node 체인의 체크포인트 버전·CRC, 다음 로그 주소, 세그먼트 전환 위치와 할당 상태를 검사한다. |
| [D08](disk.md#d08) | `f2_inode` | 파일 종류·크기·시간·추가 필드·인라인 영역·CRC. 소유권과 정책 변환은 12단계 |
| [D09](disk.md#d09) | `address_for_page` | 직접 노드의 데이터 주소, 빈 슬롯과 예약 주소 |
| [D10](disk.md#d10) | `address_for_page` | 간접·이중 간접 인덱스와 자식 NID |
| [D11](disk.md#d11) | `map_node` | 현재 탐색 깊이에 맞는 inode·직접·간접 노드 해석 |
| [D12](disk.md#d12) | `map_node` | NAT 항목의 소유자·주소·버전 |
| [D13](disk.md#d13) | `map_node` | NAT 비트맵으로 짝을 이룬 세그먼트 중 활성 사본 선택 |
| [D14](disk.md#d14) | `valid_sit_record` | 종류·유효 비트 개수와 실제 비트맵 대조. 수정 시각은 미사용 |
| [D15](disk.md#d15) | `check_live_block` | SIT 비트맵이 선택한 사본에서 요청 블록만 확인 |
| [D16](disk.md#d16) | `check_data_owner` | 데이터 요약의 부모 노드, 버전과 슬롯. 노드 자체는 D07·D12로 검증 |
| [D17](disk.md#d17) | `check_data_owner` | 일반 요약의 데이터 종류 검사. 푸터 체크섬은 미사용 |
| [D18](disk.md#d18) | `parse_checkpoint` | NAT 저널 단일 항목, NID·소유자·주소·버전 |
| [D19](disk.md#d19) | `parse_checkpoint`, `map_node` | NAT 저널 항목 수와 중복 검사. 테이블보다 우선 |
| [D20](disk.md#d20) | `parse_sit_journal` | SIT 저널 단일 항목의 세그먼트 및 레코드 검사 |
| [D21](disk.md#d21) | `parse_sit_journal`, `check_live_block` | SIT 저널 항목 수와 중복 검사. 테이블보다 우선 |
| [D22](disk.md#d22) | 생략 | 누적 쓰기 통계는 파일 읽기에 사용하지 않음 |
| [D23](disk.md#d23) | `parse_checkpoint` | compact와 일반 요약에서 NAT·SIT 저널의 위치 구분 |
| [D24](disk.md#d24) | `parse_data_segments`, `check_data_owner`, `check_ro_allocation` | 일반 SSA, LFS·SSR 현재 세그먼트와 SSA 없는 RO 형식의 할당 검사. 16 KiB 블록에서 일반 SSA는 블록 전체를 쓰고 packed SSA는 세그먼트 번호로 4 KiB 요약을 고른다 |
| [D25](disk.md#d25) | `f2_next`, `f2_lookup_exact` | TEA 해시로 후보 블록을 찾고 이름 바이트, inode 번호, 길이와 연속 슬롯을 검사한다. [Linux 표본의 8,196개 항목](../../tests/fixtures/lookup-7.3.8.txt)을 순차 열거 결과와 대조했다. 인라인·블록 디렉터리의 할당 비트맵과 이름 배열, 재개 커서도 처리한다. |
| [D26](disk.md#d26) | `f2_xattrs` | 인라인과 외부 노드의 결합 영역에서 헤더 매직과 참조 수 검사 |
| [D27](disk.md#d27) | `f2_xattrs` · [Windows EA](../../native/ea.c) | 이름·값 경계와 중복 검사. 영역에 걸친 값도 복원하고 `user.*`만 Windows에 공개 |
| [D28](disk.md#d28) | [`match_acl`](../../native/f2acl.inc) | 번호가 있는 사용자와 그룹의 항목. 쓰기 가능한 볼륨의 새 파일이 물려받는다. Windows 계정으로 바꾸지 않음 |
| [D29](disk.md#d29) | [`match_acl`](../../native/f2acl.inc) | 소유자, 소유 그룹이나 마스크, 나머지의 권한. 파일의 권한을 바꾸면 함께 바뀐다 |
| [D30](disk.md#d30) | [`match_acl`](../../native/f2acl.inc) | 버전 1만 처리. 접근을 막는 데에는 쓰지 않음 |
| [D31](disk.md#d31) | `read_cluster` · [LZO](../../native/f2lzo.c) · [LZ4](../../native/f2lz4.c) · [Zstd](../../native/f2zstd.c) | 24바이트 압축 헤더, 블록 수·길이·예약 필드·선택적 CRC 확인 및 LZO·LZO-RLE·LZ4·LZ4HC·Zstd 해제 |
| [D32](disk.md#d32) | [`f2_open_verity`, `f2_read_verified`](../../native/f2verity.c) | 확장 속성의 설명자 위치와 트리 크기를 대조한다. 열 때 보관한 루트 해시를 기준으로 읽는 범위를 검증한다. |

## 기준 소스 재현

구조체 표, 인터페이스 목록과 정의 색인은 [Linux 7.4 소스](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/?h=v7.4)에서 추출했다. Linux 원본에서 가져온 부분에는 각 파일의 라이선스가 그대로 적용된다. [원본 파일 목록](sources.sha256)과 [Linux 커널 라이선스 규칙](https://docs.kernel.org/process/license-rules.html)을 참고한다.

[공식 원본](https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.4.tar.xz)의 SHA-256은 [공식 체크섬 목록](https://cdn.kernel.org/pub/linux/kernel/v7.x/sha256sums.asc)의 `59e4a4492710120c2bbbb4308a230137d40e5c3addfda656ef443153f02c5db6`와 일치했다. [파일별 해시](sources.sha256)도 보관했다. 태그가 같은 커널이라도 제조사 하위 트리의 추가 기능까지 이 목록에서 보장하지 않는다.

루트에서 아래 명령을 실행한다. 첫 명령은 고정한 원본의 SHA-256을 확인하고 관련 소스만 `.lab/linux`에 풀어 필드 표와 파일 해시를 다시 만든다. 이어서 인터페이스 대조, 정의 색인 갱신, 기능 비트와 로컬 링크 검사를 수행한다. 드라이버를 설치하지 않는다.

```powershell
uv run --no-project -- python tools/inventory_disk.py
uv run --no-project -- python tools/inventory_interfaces.py .lab/linux/linux-7.4 --check
uv run --no-project --with tree-sitter==0.25.2 --with tree-sitter-c==0.24.1 -- tools/inventory_runtime.py .lab/linux/linux-7.4 docs/linux-7.4/runtime-index.tsv
uv run --no-project -- python tools/check_inventory.py
```

버전을 올릴 때는 기존 목록을 보존하고 새 버전의 소스 해시, 구조체·필드와 비트, 외부 인터페이스, 정의 색인을 비교한다. 달라진 기능마다 지원·조건부 허용·거부 중 하나를 결정한 뒤 정상 표본과 손상 표본을 모두 추가한다.
