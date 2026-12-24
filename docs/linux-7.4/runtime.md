# Linux 7.4 F2FS 런타임

Linux `v7.4`의 `fs/f2fs/` 하위 33개 파일을 기준으로 정리했습니다. 이 문서는 Linux가 디스크의 상태를 메모리에 올려 파일을 읽고, 쓰고, 복구하는 경로를 설명합니다. Windows 항목은 이 저장소의 x64 커널 드라이버와 C 파서를 기준으로 합니다. 온디스크 형식은 [disk.md](disk.md), 외부 인터페이스와 기능 목록은 [features.md](features.md)를 참고하세요. [Linux 7.4 소스 아카이브][release]

[함수·타입 정의 색인](runtime-index.tsv)은 파일명, 정의 시작 행, 종류, 이름, 버전이 고정된 소스 링크를 제공합니다. 함수 1,636개, 구조체 88개, 공용체 5개, 열거형 65개와 열거값 518개, 파일 범위 객체 106개, typedef 2개입니다. 서로 다른 조건부 컴파일 분기에 같은 이름의 정의가 있으면 각각의 행을 포함합니다. 함수 원형과 외부 선언, 다른 디렉터리와 공용 커널 계층은 제외됩니다. `LIST_HEAD`와 `DEFINE_SPINLOCK`에서 이름이 명시된 객체는 포함하고 일반적인 매크로 전개 결과는 포함하지 않습니다.

## 마운트에서 파일 읽기까지

1. **볼륨 열기.** VFS가 `f2fs_fill_super`를 호출합니다. 슈퍼블록 복사본과 영역 경계를 확인하고, 디스크 장치와 인코딩을 설정합니다. 메타·노드·압축 블록 [캐시][block-cache]를 초기화한 뒤 체크포인트, 세그먼트·노드 관리자를 초기화하고 루트를 읽습니다. 마운트 상태에 따라 고아 inode를 처리하고 fsync 이후의 복구 여부를 판단합니다. [super.c][mount] · [checkpoint.c][orphans] · [recovery.c][recover]
2. **체크포인트 선택.** 두 팩에서 첫 블록과 끝 블록의 체크섬·버전을 검증하고 순환을 고려해 최신 버전을 고릅니다. 체크포인트의 버전 비트맵은 NAT와 SIT에서 어느 복사본이 활성인지 지정합니다. 현재 세그먼트 요약을 복원할 때 compact/normal 레이아웃을 구분하며, 요약에 실린 NAT·SIT 갱신분을 테이블과 함께 사용합니다. `NAT bits`는 빈 NAT 영역을 빠르게 찾기 위한 보조 캐시입니다. [checkpoint.c][checkpoint] · [segment.c][summaries] · [node.c][node-manager]
3. **경로 조회.** Linux는 암호화 이름과 유니코드 비교 정책을 준비하고, 해시로 후보를 줄인 뒤 이름을 비교합니다. 디렉터리는 inode 내부나 별도 데이터 블록에 존재합니다. 각 항목에서 이름과 inode 번호를 얻습니다. 선형 열거에는 이름 해시 재계산이 필요하지 않습니다. [namei.c][lookup] · [dir.c][find-directory] · [hash.c][hash] · [inline.c][inline-directory]
4. **파일의 논리 위치 매핑.** inode 번호 또는 하위 노드 번호를 NAT로 찾습니다. inode 자체 주소 슬롯에 없는 블록은 direct node, indirect node, double-indirect node까지 따라갑니다. inode의 추가 속성 공간과 인라인 xattr 예약은 사용할 수 있는 주소 슬롯 수를 바꿉니다. 매핑이 없는 희소 구간은 0으로 읽습니다. Linux는 연속 매핑을 extent로 캐시할 수 있습니다. [node.c][node-map] · [inode.c][read-inode] · [data.c][map-blocks] · [extent_cache.c][extent]
5. **데이터 반환.** buffered I/O는 Linux page cache와 readahead를 거치고, direct I/O는 조건에 따라 iomap과 BIO를 사용합니다. 암호화된 파일의 I/O에는 fscrypt 문맥을 전달합니다. 읽기 완료 뒤에는 필요에 따라 클러스터 압축 해제와 fs-verity 검증을 수행합니다. 인라인 데이터는 inode에서 직접 복사합니다. [file.c][read-file] · [data.c][bio-crypto] · [data.c][post-read] · [inline.c][read-inline] · [compress.c][decompress] · [verity.c][verity]

## 메모리 상태와 작업 경로

| 상태 | 역할과 수명 | Windows 읽기 전용의 대응 |
| --- | --- | --- |
| `f2fs_sb_info`, `f2fs_mount_info`, `f2fs_rwsem` | VFS 슈퍼블록에 종속되는 볼륨 상태. 선택한 슈퍼블록·CP와 관리자, 멀티디바이스 정보, 쓰기 큐, 오염 통계, 체크포인트·GC 락을 연결합니다. [볼륨 상태][sb-info] · [잠금·마운트 상태][rwsem] | `F2_VCB`가 디스크 대상·VPB·수명·단일 접근 잠금을, `F2_VOLUME`이 파서 상태와 캐시 인덱스를 관리합니다. `F2_SCRATCH`에 4 KiB 또는 16 KiB 블록을 저장합니다. |
| `f2fs_inode_info` | VFS inode를 내장하고 추가 속성 크기, 인라인 상태, 프로젝트·압축 정보, GC/쓰기 잠금, 파일별 extent 상태를 보존합니다. [inode 상태][inode-info] | `F2_NODE`가 읽기에 필요한 크기·위치·종류·시간을 보관하며, `F2_FCB`와 `F2_CCB`가 파일과 열린 핸들의 상태를 관리합니다. |
| `f2fs_nm_info`, `dnode_of_data`, `node_info`, `nat_entry`, `nat_entry_set`, `free_nid` | NAT 커서·버전 선택, nid 캐시와 예약/할당, dirty NAT 그룹을 관리합니다. `dnode_of_data`는 논리 인덱스에 해당하는 inode/노드·슬롯·물리 위치를 묶습니다. [노드 관리자 상태][nm-info] · [NAT 자료형][node-header] | NAT 활성 비트와 체크포인트 저널을 해석하고, 필요할 때 노드 블록을 읽습니다. 새 nid 할당은 없습니다. |
| `f2fs_sm_info`, `sit_info`, `seg_entry`, `sec_entry`, `curseg_info`, `free_segmap_info`, `dirty_seglist_info` | 실시간 세그먼트별 유효 블록·시간·유형, 섹션별 집계, 사용 중/dirty/prefree 상태, 활성 로그의 요약·저널·다음 슬롯을 보존합니다. [세그먼트 관리자][sm-info] · [세그먼트 자료형][segment-header] | 체크포인트의 NAT·SIT 저널과 활성 사본을 읽습니다. 접근할 노드·데이터 블록의 SIT 유형과 유효 비트를 확인합니다. 전체 SIT 재구축과 GC는 하지 않습니다. |
| `cp_control`, `ckpt_req_control`, `inode_management`, `fsync_node_entry` | 체크포인트 사유와 배치 요청, dirty/orphan inode 추적, fsync 쓰기 완료를 연결합니다. CP 락은 일관된 디스크 상태를 기록할 때 변경을 막습니다. [체크포인트 자료형][cp-control] · [CP 동기화][cp-block] | 선택한 CP의 고아 목록과 fsync 기록을 읽고 볼륨별 메모리에 복구 결과를 보존합니다. |
| `extent_tree_info`, `extent_tree`, `extent_node`, `extent_info` | inode별 extent를 RB-tree에 보관하고 최근·최대 extent로 read lookup을 가속합니다. age cache는 데이터 갱신 간격을 추정해 배치·GC 정책에 전달합니다. [extent 자료형][extent-header] · [검색·갱신][extent] | 선택적 가속입니다. Windows는 검증된 노드 경로로 매핑하며 Linux extent cache는 구축하지 않습니다. |
| `f2fs_cached_block_list`, `f2fs_cached_block`, `f2fs_cache_kthread` | 7.4에서 추가됐습니다. 메타·압축 블록은 물리 주소, 노드는 nid를 키로 radix tree에 두고, 볼륨마다 세 캐시를 따로 관리합니다. 항목 상태에는 잠금·최신·더티·기록 중·최근 사용이 있으며, 쓰기 가능한 마운트에서는 전용 스레드가 더티 블록을 주기적으로 기록합니다. [캐시 자료형][block-cache] · [회수·기록][block-cache-shrink] | 볼륨별 읽기 캐시를 [메타데이터 블록](../../native/blocks.c)과 [작은 파일 내용](../../native/contents.c)으로 나눕니다. 더티 상태와 기록 스레드는 없습니다. |
| `f2fs_io_info`, `f2fs_bio_info`, `bio_post_read_ctx`, `f2fs_folio_state` | 페이지 유형과 온도, 읽기/쓰기 요청, BIO 병합, 완료 콜백과 후처리, 큰 folio에서 하위 블록 상태를 관리합니다. [I/O 자료형][io-info] · [BIO 완료][post-read] · [큰 folio][large-folio] | Windows IRP와 정렬된 읽기 버퍼를 사용합니다. Linux의 BIO·folio 수명은 적용되지 않습니다. |
| `compress_ctx`, `compress_io_ctx`, `decompress_io_ctx` | 클러스터마다 원본·압축 folio, 임시/공유 버퍼, 코덱 상태와 I/O 완료 수를 보관합니다. [압축 자료형][compress-info] · [압축 I/O][decompress] | 물리 주소를 검사한 뒤 볼륨별로 메모리를 할당합니다. 입력·출력과 Zstd 문맥을 합쳐 최대 2.25 MiB이며, 마지막으로 해제에 성공한 클러스터 한 개를 재사용합니다. |
| `f2fs_gc_kthread`, `f2fs_gc_control`, `victim_sel_policy`, `victim_entry`, `gc_inode_list` | 공간 상황과 I/O 부하에 따른 GC 스레드, 후보 섹션 정책, age-threshold RB-tree와 이동 대상 inode 집합을 관리합니다. [볼륨 GC 상태][gc-kthread] · [GC 자료형][gc-header] · [후보 선택][victim] | 읽기 전용 볼륨에서 새 공간을 할당하거나 유효 데이터를 이동하지 않습니다. |
| `discard_cmd_control`, `discard_cmd`, `flush_cmd_control` | 버려도 되는 범위를 트리에 넣어 병합·분할하고 단위/정렬에 맞춰 discard, zoned reset을 발행합니다. flush 스레드는 캐시 플러시를 병합합니다. [명령 상태][discard-info] · [flush][segment-flush] · [discard][discard] | 원본에 discard, reset, flush 쓰기 작업을 발행하지 않습니다. |
| `f2fs_stat_info`, `bio_iostat_ctx`, `iostat_lat_info` | 볼륨 상태 스냅샷과 메모리 추산, 제출/완료 사이의 I/O 지연 및 유형별 통계를 관리합니다. [통계 상태][stats-header] · [I/O 통계 자료형][iostat-header] | 디스크 해석에 필요하지 않습니다. 운영 진단은 Windows 드라이버의 자체 관측 경로가 필요합니다. |

## 변경과 복구 알고리즘

- **로그 및 블록 갱신.** F2FS는 데이터/노드와 hot·warm·cold 온도 분류에 따라 현재 로그를 고릅니다. 새 위치 할당은 세그먼트 요약에 소유 정보를 기록하고 SIT의 유효 상태와 함께 갱신합니다. LFS는 로그의 다음 위치를 쓰고, SSR은 조건에 따라 기존 세그먼트의 사용 가능한 슬롯을 활용합니다. IPU는 별도 정책에 따라 기존 물리 주소를 재사용하는 데이터 쓰기이며 SSR과 구별됩니다. 새 노드 위치는 NAT로 갱신해 상위 트리 전체의 주소를 다시 쓰는 일을 줄입니다. [segment.c][allocation] · [data.c][ipu] · [node.c][node-map]
- **fsync·atomic write·체크포인트.** fsync는 데이터 writeback을 마친 뒤 상황에 따라 체크포인트를 요청하거나 복구용 표식이 있는 노드 로그를 기록합니다. atomic write는 별도 COW inode에 정리한 블록을 커밋할 때 교체하며, 실패 경로에서 이전 매핑을 복구합니다. 체크포인트는 변경을 멈추고 dirty 메타데이터, NAT·SIT 변경, 요약·고아 목록을 순서에 맞춰 기록한 뒤 마지막 체크포인트 블록을 커밋합니다. [file.c][fsync] · [segment.c][atomic] · [checkpoint.c][cp-write]
- **재시작.** 고아 목록에 남은 inode를 정리하는 복구와 warm-node 체인에 남은 fsync 기록을 재생하는 roll-forward가 있습니다. 후자는 재생 가능한 노드만 수집하고, 파일 이름과 블록 소유 정보를 확인하며, inode·dentry·데이터 매핑을 재구성합니다. Windows는 고아 inode를 제외하고 일반 파일의 fsync 변경을 [메모리에서만 복구](../../native/README.md#read-only-recovery)합니다. [checkpoint.c][orphans] · [recovery.c][recover]
- **복구 시 체크섬.** 노드의 체크포인트 버전과 CRC는 어느 체크포인트에 속한 기록인지 식별합니다. inode 본문의 체크섬은 별도 기능입니다. F2FSwin은 [inode 체크섬이 없는 볼륨](../../tests/fixtures/noic-7.3.8.txt)에서 로그를 재생할 때도 체크포인트 CRC를 요구하며, 슈퍼블록 두 사본의 기능 비트·블록 크기·UUID가 일치하는지 확인합니다. 마운트 전에 이미 발생한 인라인 데이터 손상은 이 검사만으로 발견할 수 없습니다.
- **공간 회수.** GC는 유효 블록 수, 세그먼트 나이, 필요 공간 등에 따라 대상을 선택합니다. foreground에서 간단한 비용으로 즉시 회수하거나 background에서 비용-편익·나이 기반 정책을 적용할 수 있습니다. summary의 역참조를 NAT·노드 주소와 비교한 후 살아 있는 블록만 이동합니다. 체크포인트와 연계해 빈 영역을 재사용하고 discard·reset을 처리합니다. [gc.c][victim] · [gc.c][gc-move] · [segment.c][discard]
- **암호화와 인증.** fscrypt는 디렉터리 이름과 파일 데이터를 별도로 처리하며, 이름 준비·검색·출력과 I/O의 암호화 문맥을 F2FS가 연결합니다. fs-verity는 EOF 이후의 메타데이터 공간에 Merkle 트리와 descriptor를 저장하고, 일반 읽기의 후처리에서 Linux 공용 검증 계층으로 넘깁니다. Windows의 슈퍼블록·체크포인트·inode CRC는 이러한 콘텐츠 검증을 제공하지 않습니다. [super.c][crypto] · [dir.c][filename] · [data.c][post-read] · [verity.c][verity] · [fscrypt 문서][fscrypt-doc] · [fs-verity 문서][verity-doc]
- **압축.** 클러스터의 논리 블록과 압축 payload 물리 블록을 구별합니다. 압축 쓰기에 유리한지 판단해 LZO, LZO-RLE, LZ4, Zstandard를 사용하며, 읽기에서는 클러스터 전체를 모은 뒤 길이·선택적 체크섬을 검사하고 원래 페이지로 돌립니다. 부분 overwrite·truncate는 클러스터의 기존 데이터를 보존하는 경로를 거칩니다. [compress.c][compress] · [compress.c][decompress]
- **디렉터리 특성.** 일반 디렉터리는 해시 수준·버킷에 블록을 배치하고, 긴 이름은 여러 연속 슬롯을 사용합니다. 인라인 디렉터리가 가득 차면 inode 밖으로 옮깁니다. Linux의 casefold는 볼륨에 지정된 인코딩에 따라 이름을 정규화하고 비교하며, 암호화 이름 검색도 별도 처리합니다. F2FSwin은 `+F` 디렉터리에서 [Unicode 12.1로 이름을 비교](../../native/README.md#file-name-lookup)하고 원래 표기를 반환합니다. 와일드카드 검색과 대소문자 구분을 명시한 요청은 Windows 규칙을 따릅니다. [dir.c][find-directory] · [inline.c][inline-convert] · [super.c][casefold]

## 파일별 기능

| 파일 | 주요 기능과 알고리즘 | Windows 읽기 전용에서의 범위 |
| --- | --- | --- |
| `acl.c` | POSIX ACL을 디스크 형식과 VFS 표현으로 변환해 xattr에서 읽고 씁니다. 기본 ACL 상속, chmod와 접근 ACL의 mode 동기화, inode 초기화를 처리합니다. [ACL 읽기·쓰기][acl] | Linux ACL을 Windows 보안 설명자로 번역하지 않습니다. |
| `acl.h` | 짧은 ACL 엔트리, 식별자를 가진 엔트리와 헤더, ACL 구성에 따른 연결 지점을 정의합니다. [ACL 자료형][acl-header] | ACL을 보존하거나 재현하는 기능에 필요합니다. |
| `cache.c` | 메타·노드·압축 블록 캐시의 조회·삽입·잠금·참조 계수, 더티와 기록 상태, 범위 폐기, LRU 회수와 기록 스레드입니다. 블록 크기만큼의 메모리를 할당해 페이지 캐시와 분리합니다. [캐시 조회][block-cache-find] · [회수·기록][block-cache-shrink] | 캐시 정책은 Linux 내부 구현이며 디스크 형식과 무관합니다. |
| `cache.h` | 캐시 항목과 볼륨별 목록, 상태 비트, 조회 플래그와 도우미입니다. [캐시 자료형][block-cache] | 읽기에는 필요하지 않습니다. |
| `checkpoint.c` | 메타 데이터 블록 읽기·writeback, 블록 주소 검사, dirty·orphan 추적, CP 복사본 검증, 변경 차단, 팩 커밋 및 배치 스레드입니다. [CP 선택][checkpoint] · [쓰기·동기화][cp-write] | CRC·버전·범위와 고아 목록의 모든 블록을 검사합니다. 고아 inode 번호는 정렬해 이진 탐색하고 매체 재검증 때 목록 전체를 대조합니다. |
| `compress.c` | 코덱별 워크스페이스·컨텍스트, 클러스터 압축·해제, 압축 BIO 완료, 부분 변경 처리, 압축 블록 캐시 연결, 메모리풀입니다. [코덱][compress] · [압축 해제][decompress] | LZO·LZO-RLE·LZ4·LZ4HC·Zstd 클러스터를 읽습니다. 4 KiB 볼륨에서는 16 KiB~1 MiB, 16 KiB 볼륨에서는 64 KiB~4 MiB입니다. 길이와 선택적 CRC32를 확인한 뒤 동기적으로 해제합니다. |
| `data.c` | 논리 블록 매핑·할당, folio/BIO 읽기·readahead·쓰기, BIO 암호화 문맥과 압축/verity 완료, in-place/out-of-place 정책, iomap 및 swap mapping입니다. [매핑][map-blocks] · [읽기][read-data] · [쓰기 정책][ipu] | 파일 범위를 데이터 블록으로 변환해 동기 읽기하고 hole을 0으로 채웁니다. |
| `debug.c` | SIT, 장치별·볼륨별 상태, 미사용 공간과 메모리 비용을 수집하고 debugfs 상태 화면으로 출력합니다. [통계 스냅샷][debug] | Linux debugfs 화면과 메모리 통계는 이식하지 않습니다. |
| `dir.c` | 파일명 준비·비교, 해시 버킷 검색, inline fallback, 항목 삽입/삭제, 빈 디렉터리 검사, readdir를 처리합니다. [이름 준비][filename] · [검색·열거][find-directory] | 복구 시 부모별로 한 번씩 디렉터리를 검사합니다. 검사하는 부모들의 논리 크기 합계는 최대 256 MiB입니다. [암호화되지 않은 `+F` 디렉터리](../../tests/fixtures/fold-7.3.8.txt)에서는 유니코드 비교 키로 해시를 계산하고 원래 표기를 보존합니다. 복구할 이름과 표기가 다른 항목이 같은 키를 가지면 마운트를 거부합니다. 큰 디렉터리에서는 복구된 이름과 디스크의 해시 버킷을 차례로 확인한 뒤 일치 항목이 없으면 슬롯을 순회합니다. |
| `extent_cache.c` | read/age extent tree의 생성·검색, 연속 범위 병합, 덮어쓴 범위의 분할·무효화, 메모리 압력 시 회수입니다. [extent 갱신][extent] | F2FS extent cache 이식 없이 노드 주소를 조회합니다. |
| `f2fs.h` | 볼륨·inode·관리자의 공통 메모리 표현, 정책 enum, 락/필드 포맷 도우미, VFS 접점과 모듈 간 함수 선언입니다. [공통 런타임 상태][sb-info] | 필요한 상태만 Windows의 FCB·CCB·VCB 및 C 구조체로 표현합니다. |
| `file.c` | 파일 open/read/write, mmap·fsync·seek, truncate, fallocate, direct/buffered I/O 선택, Linux 파일 제어 인터페이스를 연결합니다. [파일 쓰기·동기화][fsync] · [읽기 경로][read-file] | 파일 읽기와 속성 조회가 해당됩니다. Linux VFS·mmap·direct I/O 동작을 재현하지 않습니다. |
| `gc.c` | GC 스레드 스케줄, foreground/background 정책, victim 비용 계산, age 기반 후보, 노드·데이터 이동, 범위 회수와 resize입니다. [victim 선택][victim] · [블록 이동][gc-move] | 세그먼트 이동·회수·resize를 실행하지 않습니다. |
| `gc.h` | GC 목록·victim 자료형, 정책·기본값과 GC 제어 도우미입니다. [GC 후보 상태][gc-header] | 읽기에는 필요하지 않습니다. |
| `hash.c` | 이름을 TEA 기반으로 해시합니다. 이름 준비 단계의 fold/encryption 정책을 적용한 바이트열을 해시 버킷 lookup에서 활용합니다. [이름 해시][hash] | TEA 해시로 단계마다 후보 버킷을 고르고, 원래 이름의 바이트까지 대조합니다. |
| `inline.c` | 인라인 파일과 디렉터리의 적합성, 데이터·항목 read/write, 인라인에서 정상 블록으로 변환, 인라인 복구·fiemap입니다. [인라인 읽기][read-inline] · [인라인 디렉터리][inline-directory] | 인라인 데이터와 dentry를 직접 읽습니다. |
| `inode.c` | inode on-disk 읽기·직렬화, layout sanity, inode checksum/시각/플래그, dirty inode 기록, eviction과 불필요 inode 정리입니다. [inode 검사·전개][read-inode] | 주소·크기·속성·체크섬과 inode footer를 검증합니다. |
| `iostat.c` | I/O 유형별 읽기/쓰기 양, latency와 bio count, 제출·완료의 연결과 주기별 집계입니다. [I/O 기록·완료][iostat] | Linux 통계 없이 읽을 수 있습니다. |
| `iostat.h` | 동기/비동기 읽기·쓰기 latency 분류, BIO별 통계 상태, 비활성 구성의 대체 함수입니다. [통계 자료형][iostat-header] | Linux 통계의 일부입니다. |
| `Kconfig` | F2FS 및 ACL/xattr/압축/verity/통계 등 의존 조건과 선택 가능한 Linux 빌드 기능을 선언합니다. [빌드 구성][config] | Windows 빌드와 지원 범위는 별도입니다. |
| `Makefile` | 기본 객체를 연결하고 설정에 따라 ACL·xattr·압축·verity·통계 객체를 넣습니다. [객체 목록][make] | Windows WDK 빌드에 쓰이지 않습니다. |
| `namei.c` | pathname에서 inode 찾기, create/link/unlink, symlink·directory·special·tmpfile 생성, rename/cross-rename, 이름·온도와 새 파일의 압축 플래그 정책입니다. [VFS 이름 조회][lookup] · [이름 변경][rename] | 일반 파일·하위 폴더를 조회합니다. 링크의 대상 경로 이동과 특수 파일은 지원하지 않습니다. |
| `node.c` | NAT 조회·갱신, 하위 노드 탐색, nid 예약·캐시, inode/노드 I/O, truncate, fsync 노드 표식과 복구, NAT 저널/비트맵 쓰기입니다. [노드 주소·하위 경로][node-map] · [NAT 갱신·초기화][node-manager] | NAT와 저널, node footer, direct/indirect/double-indirect를 읽습니다. |
| `node.h` | NAT 메모리 자료형·활성 버전 주소 계산, footer/노드 식별 도우미, nid·NAT 캐시 상태입니다. [NAT 자료형][node-header] · [NAT 주소 선택][nat-address] | 읽기에 필요한 주소식과 검증만 적용합니다. |
| `recovery.c` | 체크포인트 이후의 fsync 노드 체인 검사·수집, orphan 이외의 inode/dentry/xattr/블록 매핑 재구성, 필요 공간 산정입니다. [롤포워드][recover] | [복구 코드](../../native/f2recovery.inc)에서 inode별 마지막 fsync까지 반영합니다. [외부 확장 속성](../../tests/fixtures/ea-7.3.8.txt)은 삭제 이후의 기록만 사용하고, 인라인 영역과 외부 노드를 합쳐 검사합니다. 로그는 최대 65,535개 기록을 보관합니다. 같은 노드에서 슬롯과 물리 주소가 연속인 새 블록은 세그먼트 경계를 넘어도 한 구간으로 묶습니다. 구간이 겹치거나 262,144개를 넘으면 마운트를 거부합니다. |
| `segment.c` | SIT·free/dirty/prefree 상태, 활성 로그·요약과 저널, 데이터·노드 블록 할당, flush·discard, atomic commit, zoned 포인터 검사입니다. [블록 할당][allocation] · [요약 복원][summaries] | 일반/compact 요약의 NAT·SIT 저널을 읽고 참조된 블록의 SIT 유효성을 검사합니다. 동적 공간 관리는 필요하지 않습니다. |
| `segment.h` | 세그먼트·섹션·SIT 주소와 비트, curseg/free/dirty 구조체, 요약 레이아웃·저널 도우미입니다. [세그먼트 자료형][segment-header] | 지원 레이아웃의 주소식을 계산하는 데 사용합니다. |
| `shrinker.c` | 볼륨 간 메모리 회수 목록, NAT/nid/extent와 블록 캐시 축소, inode 캐시 기부를 담당합니다. [캐시 회수][shrinker] | Windows 커널 자원과 파서 캐시의 자체 한도를 사용합니다. |
| `super.c` | 파일시스템 등록, mount/remount/unmount, 옵션·장치·슈퍼블록·체크포인트 검증, 오류 정책, 통계/쿼터·fscrypt·NFS export 연결입니다. [볼륨 마운트][mount] · [슈퍼블록 검증][super-check] | Windows FSD가 로컬 파티션을 등록·검증하고, 지원하지 않는 형식은 마운트를 거부합니다. |
| `sysfs.c` | Linux 런타임 상태·정책을 proc/sysfs 객체에 연결하고 통계 출력과 등록/정리 수명을 관리합니다. [상태 등록][sysfs] | Windows 읽기 경로와 독립적입니다. |
| `verity.c` | 데이터 EOF 뒤 Merkle 트리와 descriptor 위치, enable 수명과 오류 정리, 검증에 필요한 메타데이터 읽기·readahead를 제공합니다. [verity 접점][verity] | [서명 없는 v1 파일](../../native/README.md#fs-verity)을 열 때 설명자를 검사합니다. 압축된 데이터는 압축을 푼 뒤 요청 범위의 해시가 일치한 블록만 전달합니다. |
| `xattr.c` | namespace별 get/set/list 보안 확인, 인라인·별도 xattr 노드 경계 검사와 읽기/재할당, 보안 훅·캐시입니다. [xattr 읽기][xattr] · [xattr 쓰기][xattr-write] | 인라인과 외부 노드를 이어서 속성을 읽고 `user.*`만 [Windows EA](../../native/README.md#extended-attributes)로 제공합니다. |
| `xattr.h` | xattr 헤더·엔트리 길이와 패딩, namespace 인덱스, 인라인/외부 레이아웃 도우미와 조건부 함수입니다. [xattr 자료형][xattr-header] | 헤더와 항목 길이, 4바이트 정렬 및 이름 공간별 중복을 검사합니다. |

## Windows에서의 구현과 미적용 범위

일반 데이터 블록은 SIT에서 사용 여부와 종류를 검사한 뒤 소유권을 확인합니다. 닫힌 세그먼트는 SSA를, 현재 세그먼트는 체크포인트의 [compact 요약](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/segment.c?h=v7.4#n4483) 또는 [일반 요약](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/segment.c?h=v7.4#n4547)을 봅니다. 부모 노드 번호·NAT 버전·주소 슬롯을 대조해 다른 파일의 유효 블록을 잘못 읽는 경우를 거부합니다. 이는 메타데이터 일관성 검사이며 파일 내용의 암호학적 무결성을 증명하지 않습니다.

`mkfs.f2fs -O ro`로 만든 [4 KiB](../../tests/fixtures/readonly-7.3.8.txt)와 [16 KiB](../../tests/fixtures/readonly16-7.3.8.txt) 표본은 SSA가 없습니다. 활성 로그는 hot data와 hot node 두 개입니다. NAT·SIT 저널을 적용한 뒤 마운트와 미디어 재검증 때 모든 활성 inode의 주소 트리를 따라갑니다. 임시 비트맵에서 물리 데이터 블록의 SIT 비트를 한 번씩 지우면서 중복, 미할당 참조와 누락을 검출합니다. 유효한 주소 두 개가 서로 바뀐 경우에는 이를 구별할 수 없습니다. 활성 노드가 많으면 초기 검사가 길어집니다. main 영역 1 GiB당 임시 비트맵 크기는 4 KiB 블록에서 32 KiB, 16 KiB 블록에서 8 KiB입니다.

- **구현된 기본 읽기 경로.** 단일 장치의 4 KiB 블록 F2FS와 [16 KiB 일반·packed SSA](../../native/README.md#segment-summaries), 체크포인트 정본 선택, NAT·SIT 사본과 저널, inode·노드와 참조 블록의 검증, 슬롯 열거, 인라인과 일반/희소 파일 읽기입니다. Windows가 이해하는 속성과 디렉터리 레코드를 만들어 로컬 볼륨에 제공합니다. [C 파서](../../native/f2core.c) · [Windows 조회 처리](../../native/query.c)
- **읽기 호환성을 늘리려면 필요한 기능.** 압축 클러스터는 코덱만 추가해서 읽을 수 없으며 블록 매핑·길이·체크섬·실패 처리가 함께 필요합니다. 암호화는 암호화 정책 및 파일별 context·키와 이름/데이터 변환, verity 보장은 descriptor와 파일 페이지 검증이 필요합니다. 여러 장치와 zoned 및 특수 요약 배치를 지원하려면 위치 변환과 장치별 경계를 다시 확인해야 합니다. Unicode 이름 규칙과 Linux 권한·xattr, 심볼릭 링크를 노출하려면 Windows에서 충돌·보안을 어떻게 처리할지 결정해야 합니다. [압축 I/O][decompress] · [fscrypt 연결][crypto] · [verity 접점][verity] · [장치 검색][devices]
- **원본에 쓰는 기능.** Linux의 할당, GC, discard, 체크포인트 쓰기, quota 갱신, 복구 재생은 원본을 수정합니다. 현재 드라이버는 읽기 전용이며 커널을 로드한 운영체제에서 쓰기 동작을 제공하지 않습니다. [공간 회수][gc-move] · [CP 쓰기][cp-write] · [롤포워드][recover]

아래 명령으로 색인을 다시 생성합니다. 소스 링크의 버전은 입력 트리의 `Makefile`에서 읽습니다.

```powershell
uv run --no-project --with tree-sitter==0.25.2 --with tree-sitter-c==0.24.1 -- tools/inventory_runtime.py .lab/linux/linux-7.4 docs/linux-7.4/runtime-index.tsv
```

[release]: https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.4.tar.xz
[acl]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/acl.c?h=v7.4#n183
[acl-header]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/acl.h?h=v7.4#n19
[block-cache]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/cache.h?h=v7.4#n21
[block-cache-find]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/cache.c?h=v7.4#n275
[block-cache-shrink]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/cache.c?h=v7.4#n601
[checkpoint]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/checkpoint.c?h=v7.4#n1168
[orphans]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/checkpoint.c?h=v7.4#n953
[cp-block]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/checkpoint.c?h=v7.4#n1498
[cp-write]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/checkpoint.c?h=v7.4#n1753
[compress]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/compress.c?h=v7.4#n178
[decompress]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/compress.c?h=v7.4#n733
[bio-crypto]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/data.c?h=v7.4#n570
[post-read]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/data.c?h=v7.4#n228
[large-folio]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/data.c?h=v7.4#n2720
[read-data]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/data.c?h=v7.4#n2904
[map-blocks]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/data.c?h=v7.4#n1882
[ipu]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/data.c?h=v7.4#n3079
[debug]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/debug.c?h=v7.4#n127
[filename]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/dir.c?h=v7.4#n64
[find-directory]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/dir.c?h=v7.4#n179
[extent]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/extent_cache.c?h=v7.4#n489
[rwsem]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n217
[cp-control]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n354
[discard-info]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n481
[extent-header]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n771
[inode-info]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n945
[nm-info]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n1071
[sm-info]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n1191
[io-info]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n1345
[compress-info]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n1664
[gc-kthread]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n1749
[sb-info]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n1783
[stats-header]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/f2fs.h?h=v7.4#n4449
[fsync]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/file.c?h=v7.4#n346
[read-file]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/file.c?h=v7.4#n5288
[victim]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/gc.c?h=v7.4#n770
[gc-move]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/gc.c?h=v7.4#n1593
[gc-header]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/gc.h?h=v7.4#n50
[hash]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/hash.c?h=v7.4#n70
[read-inline]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/inline.c?h=v7.4#n82
[inline-directory]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/inline.c?h=v7.4#n358
[inline-convert]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/inline.c?h=v7.4#n600
[read-inode]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/inode.c?h=v7.4#n148
[iostat]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/iostat.c?h=v7.4#n95
[iostat-header]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/iostat.h?h=v7.4#n11
[config]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/Kconfig?h=v7.4#n2
[make]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/Makefile?h=v7.4#n2
[lookup]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/namei.c?h=v7.4#n488
[rename]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/namei.c?h=v7.4#n963
[node-map]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/node.c?h=v7.4#n577
[node-manager]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/node.c?h=v7.4#n3225
[node-header]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/node.h?h=v7.4#n65
[nat-address]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/node.h?h=v7.4#n215
[recover]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/recovery.c?h=v7.4#n898
[atomic]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/segment.c?h=v7.4#n309
[segment-flush]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/segment.c?h=v7.4#n632
[discard]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/segment.c?h=v7.4#n1294
[allocation]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/segment.c?h=v7.4#n3960
[summaries]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/segment.c?h=v7.4#n4483
[segment-header]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/segment.h?h=v7.4#n173
[shrinker]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/shrinker.c?h=v7.4#n89
[super-check]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/super.c?h=v7.4#n4014
[devices]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/super.c?h=v7.4#n5001
[casefold]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/super.c?h=v7.4#n5109
[crypto]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/super.c?h=v7.4#n3819
[mount]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/super.c?h=v7.4#n5204
[sysfs]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/sysfs.c?h=v7.4#n2071
[verity]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/verity.c?h=v7.4#n92
[xattr]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/xattr.c?h=v7.4#n320
[xattr-write]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/xattr.c?h=v7.4#n634
[xattr-header]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/fs/f2fs/xattr.h?h=v7.4#n42
[fscrypt-doc]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/Documentation/filesystems/fscrypt.rst?h=v7.4
[verity-doc]: https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/Documentation/filesystems/fsverity.rst?h=v7.4
