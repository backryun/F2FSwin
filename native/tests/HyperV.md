# F2FSwin의 Hyper-V 시험 기록

시험 결과의 SHA-256과 수치는 각 절에 명시된 당시 빌드를 기준으로 한다.

## 캐시된 데이터의 Fast I/O 읽기 · 2026년 12월 24일

`230e87c`까지는 캐시에 있는 데이터도 IRP를 만들고 볼륨 잠금을 거쳐 읽었다. 이제 [Fast I/O](../README.md#windows-file-cache)로 바로 복사한다. 서명 전 `f2fswin.sys`의 SHA-256은 `4e4b5603b3a27b3a651a01499369b1f2950777730aaa6dc0e08d61efdf34b205`이다.

아래 시간은 Driver Verifier 없이 `--sample` VHD의 13 MiB 파일을 캐시에 모두 올린 뒤 [Test-GuestFastRead.ps1](Test-GuestFastRead.ps1)의 `-TimingsOnly`로 쟀다. 레지스트리로 Fast I/O를 끌 수 있는 실험용 빌드에서 켜고 끄기를 번갈아 두 번씩 실행했다. 각 값은 3회 중앙값이고, 스레드마다 별도 핸들을 썼다.

| 캐시된 읽기 한 번 | Fast I/O 끔 | Fast I/O 켬 |
| --- | ---: | ---: |
| 4 KiB, 1스레드 | 1.84 / 1.88 µs | 0.62 / 0.72 µs |
| 4 KiB, 8스레드 | 181.0 / 202.3 µs | 3.6 / 3.7 µs |
| 64 KiB, 1스레드 | 4.2 / 4.4 µs | 2.1 / 2.3 µs |
| 64 KiB, 8스레드 | 202.3 / 203.7 µs | 4.5 / 4.7 µs |

캐시에 없는 데이터를 섞은 순서로 읽는 시간은 켜고 끄기를 번갈아 10번씩 쟀다. 중앙값은 4 KiB가 290.6 → 288.8 µs, 64 KiB가 726.5 → 732.8 µs로 차이가 없었다.

최종 빌드는 Driver Verifier 표준 검사와 함께 시험했다.

* 임의의 위치와 길이로 20,000번 읽어 내용, 전송량, 파일 위치를 원본과 대조했다. 파일 끝과 잘못된 버퍼, 비동기 핸들도 포함한다.
* 다른 핸들이 바이트 범위 잠금을 얻은 직후의 읽기는 100번 모두 오류 33으로 거부됐다. 대기하던 잠금이 넘겨받은 경우 50번도 같았다. 잠금이 풀리면 다시 Fast I/O를 사용했다. 시험용 게스트의 `FastIoIsQuestionable`은 잠금을 풀어도 해제되지 않아 드라이버가 상태를 따로 기록한다.
* 스레드 네 개가 캐시된 데이터를 읽는 도중 핸들을 닫는 과정을 400번 반복했다.
* 캐시된 4 KiB를 342만 번 읽던 중 VHD를 제거하면 오류 21로 끝났고 이후 1,000번은 모두 실패했다. 잠금을 기다리던 요청은 디스크를 제거하자 오류 158로 끝났다.
* [일괄 실행기](Run-GuestTests.ps1)로 디스크 24개의 시험 59개를 실행해 모두 통과했다. [미리 읽기](Test-GuestReadAhead.ps1), 대용량 파일의 읽기 취소, `-Mode Edges`, 4 GiB 경계 매핑, 8스레드 읽기도 통과했다.

시스템 이벤트 41·1001·6008과 스토리지 이벤트 7·11·15·51·129·153은 0건이었다. VHD 25개는 쓰기 0건이었고 분리 후 SHA-256이 원본과 일치했다.

## 일반 파일의 미리 읽기 · 2026년 12월 24일

`0cc477f`까지는 캐시 관리자의 미리 읽기를 껐고, 순차 전용으로 연 파일은 캐시를 거치지 않았다. 이제 순차 접근이면 캐시 관리자가 64 KiB 단위로 [미리 읽고](../README.md#windows-file-cache) 순차 전용 파일도 캐시를 사용한다. 서명 전 `f2fswin.sys`의 SHA-256은 `45616a44bb1d5508ccc2e89099e3c42f417476d71f2942889fef97ec8609e4b3`이다. Windows 11 게스트에서 Driver Verifier 표준 검사와 함께 시험했다.

`--scattered` VHD에서 [Test-GuestReadAhead.ps1](Test-GuestReadAhead.ps1)을 `-VMId $vmId -Manifest .\bulk.json -Rounds 3`으로 실행했다. 측정할 때마다 볼륨을 분리해 게스트 캐시를 비우고 64 MiB를 처음부터 읽었다. 모든 데이터는 1 MiB 단위로 해시를 대조했다. 아래 값은 3회 중앙값(MiB/s)이다. 호스트 캐시는 비우지 않았다.

| 구간과 요청 크기 | 일반 열기 전 → 후 | 순차 전용 열기 전 → 후 |
| --- | ---: | ---: |
| 연속 구간 4 KiB | 32.2 → 471.2 | 38.1 → 476.1 |
| 연속 구간 64 KiB | 393.9 → 639.8 | 499.7 → 638.3 |
| 연속 구간 128 KiB | 625.9 → 647.2 | 803.7 → 695.1 |
| 조각난 구간 4 KiB | 28.0 → 113.2 | 31.5 → 110.6 |
| 조각난 구간 64 KiB | 107.9 → 123.5 | 124.2 → 120.4 |
| 조각난 구간 128 KiB | 111.8 → 125.6 | 122.5 → 126.8 |

"전" 값은 미리 읽기를 레지스트리로 끌 수 있는 실험용 빌드에서 측정했다. 이 설정의 읽기 경로는 `0cc477f`와 같으며, 시험은 의도대로 실패했다. 순차 전용 128 KiB 읽기는 연속 구간에서 느려졌다. 128 KiB보다 큰 요청은 전과 같이 캐시를 거치지 않는다.

* 섞은 순서로 읽을 때 요청당 평균은 4 KiB가 339.6 → 333.7 µs, 64 KiB가 1,044.8 → 1,000.9 µs였다.
* 스트림 네 개를 읽다가 닫고 바로 볼륨을 잠그는 과정을 100번씩 두 차례 반복했다. 잠금은 매번 첫 시도에 성공했다. 실험용 빌드에서 단위를 1 MiB로 늘렸을 때는 스트림 하나로도 60번 중 한 번 거부됐다. 64, 128, 256 KiB는 속도 차이가 측정 편차보다 작았다.
* 4 KiB씩 순차로 읽는 도중 VHD를 제거하면 읽기가 오류 433으로 끝났다. 다시 연결한 뒤 8스레드 읽기와 이후 시험이 통과했다.
* 읽기 취소, `-Mode Edges`, 4 GiB 경계 매핑도 통과했다. [일괄 실행기](Run-GuestTests.ps1)로 디스크 24개의 시험 58개를 실행해 모두 통과했다.

시스템 이벤트 41·1001·6008과 스토리지 이벤트 7·11·15·51·129·153은 0건이었다. VHD 25개는 쓰기 0건이었고 분리 후 SHA-256이 원본과 일치했다. HDD와 Verifier를 끈 상태에서는 측정하지 않았다.

## 게스트 시험 일괄 실행 · 2026년 12월 24일

[Run-GuestTests.ps1](Run-GuestTests.ps1)은 연결된 표본 디스크를 GPT GUID로 찾아 해당하는 시험을 차례로 실행한다. 사용법은 [아래 절차](#여러-시험을-한-번에-실행)에 있다. `1d24466`의 드라이버를 Windows 11 게스트에서 Driver Verifier 표준 검사와 함께 사용했다. 서명 전 `f2fswin.sys`의 SHA-256은 아래 절과 같은 `1167846b74ed5c3f3462cb67a08b66b684b601c8bdc99204722ffc91a8228d20`이다.

* 디스크 35개를 22개와 20개로 나눠 연결했다. 7개는 두 번 모두 연결했다. 첫 묶음 46개와 두 번째 묶음 41개가 모두 통과했고, 중복을 빼면 시험 69개다. `Test-GuestWalk.ps1`이 82~85초, 나머지는 각각 2~8초 걸렸다.
* 해시를 모두 바꾼 `expected.sha256`으로 `Sample`을 실패시키고 제한 시간 20초로 `Walk`를 중단시켰다. 나머지 6개는 계속 실행돼 통과했고 종료 코드는 1이었다. 중단한 시험의 프로세스는 남지 않았다.
* `eventcreate`로 이벤트 153을 남기고 `Minidump`에 가짜 덤프를 만들면 시험이 모두 통과해도 종료 코드가 1이었다. 다른 VM의 GUID와 드라이브 문자가 모자란 구성은 시험을 시작하기 전에 거부됐다.

첫 묶음은 이벤트 조회를 고치기 전의 스크립트로 실행했다. 네트워크 어댑터(`Microsoft-Windows-Hyper-V-Netvsc`)가 정보 수준으로 남긴 이벤트 11 때문에 종료 코드가 1이었다. 지금은 경고 이상의 이벤트만 센다. `LastBootUpTime`이 커널의 부팅 이벤트보다 2초 늦었으므로 조회는 부팅 이벤트의 시각부터 시작한다. 두 번째 묶음과 실패 시험은 고친 버전으로 실행했다. 이후 시험하지 않은 디스크를 한 줄로 출력하게만 바꿨고, 이 최종 버전에서 `Sample`, `Links`, `Lookup`, `Casefold`, `Names`, `InodeErrors`가 통과해 종료 코드 0을 반환했다.

디스크 35개는 모두 쓰기 0건이었고 분리 후 SHA-256이 원본과 일치했다. Hyper-V `ErrorCount`는 먼저 분리한 15개가 3, 마지막까지 연결한 20개가 4였다. 늘어난 원인은 확인하지 못했다.

## 하드 링크와 파일 ID 조회의 취소와 한도 · 2026년 12월 23일

`35d76a9`까지는 볼륨을 순회하는 동안 다른 요청이 모두 기다렸고, 순회를 취소할 수 없었으며, 항목이 262,144개를 넘으면 조회가 실패했다. 이제 [순회](../README.md#hard-links-and-symbolic-links) 중에도 다른 요청을 처리하고 취소를 확인한다. 항목 수 제한은 없앴다. 서명 전 `f2fswin.sys`의 SHA-256은 `1167846b74ed5c3f3462cb67a08b66b684b601c8bdc99204722ffc91a8228d20`이다. Windows 11 게스트에서 Driver Verifier 표준 검사와 함께 시험했다.

표본은 Linux 7.3.8에서 만든 이름 688,196개, 디렉터리 32,834개이고 파일마다 하드 링크가 64개다. 이름 인덱스 32 MiB를 넘는 크기다. [Test-GuestWalk.ps1](Test-GuestWalk.ps1)의 결과는 다음과 같다.

| 순회 중 다른 요청 | 순회 시간 | 단일 조회 평균 / 최대 | 경로로 열기 최대 |
| --- | ---: | ---: | ---: |
| 인덱스가 없을 때 | 16.9초 | 1.21 / 9.5 ms | 43.2 ms |
| 인덱스가 가득 찬 뒤 | 3.5초 | 1.17 / 4.7 ms | 28.6 ms |

* 파일 ID로 열기와 하드 링크 조회를 각각 24회 취소했다. 48회 모두 오류 995로 끝났고, 취소 후 반환까지 최대 1.2 ms였다. 취소 뒤 다시 조회한 링크 64개와 파일 내용은 모두 맞았다.
* 순회 중인 `fsutil`을 네 번 강제 종료했고 최대 2.7 ms 안에 끝났다.
* 파일 ID로 여는 도중 볼륨 잠금을 네 번 요청했다. 잠금은 모두 허용됐고 열기는 오류 5로 끝났다. 두 번은 이어서 분리까지 했다.
* 첫 순회 도중 VHD를 제거하면 열기가 오류 433으로 끝났다. 다시 연결한 뒤에는 정상으로 조회됐다.

파서 캐시를 함께 쓰고 10 ms 간격으로 양보하던 중간 빌드에서는 같은 부하에서 순회가 32.1초, 가장 느린 열기가 3,293 ms였다. 이전 커밋의 드라이버는 이 표본으로 시험하지 않았다. 인덱스에 들어가지 않은 이름은 조회할 때마다 나머지를 다시 순회하며, 이 표본에서는 한 번에 약 3.3초 걸렸다. `fsutil hardlink list`는 링크마다 부모를 ID로 열기 때문에 더 오래 걸린다. HDD에서는 측정하지 않았다.

[이름](Test-GuestNames.ps1), [링크](Test-GuestLinks.ps1), [조회](Test-GuestLookup.ps1), [casefold](Test-GuestCasefold.ps1), [읽기 취소](Test-GuestCancel.ps1), [분리](Test-GuestDismount.ps1), [표본 파일 복사](Test-GuestSample.ps1) 시험도 통과했다. 시스템 이벤트 41·1001·6008과 스토리지 이벤트 7·11·15·51·129·153은 0건이었다. VHD 6개는 쓰기 0건이었고 분리 후 SHA-256이 원본과 일치했다.

표본은 `--many`와 같은 방법으로 만들며 시험 PC에서 1분 35초 걸렸다. [아래 재현 절차](#재현-1)의 명령에서 `--many`를 `--walk`로 바꾼다.

## Windows에서 쓸 수 없는 이름 · 2026년 12월 23일

`c8911a6`까지의 드라이버는 `:`나 `?`가 들어간 이름을 목록에서 뺐고, 폴더를 복사해도 빠진 파일을 알리지 않았다. 이제 [대체 문자](../README.md#names-that-windows-cannot-use)로 바꿔 보여 준다. 서명 전 `f2fswin.sys`의 SHA-256은 `16e19a014d152144ef7eceec1ada22fa820fbcb29743e089df351dc22d28a47f`이다. Windows 11 게스트에서 Driver Verifier 표준 검사와 함께 시험했다.

[New-TestDisk.py](New-TestDisk.py)의 `--names`로 [Linux 7.3.8 표본](../../tests/fixtures/names-7.3.8.txt)을 연결하고 [Test-GuestNames.ps1](Test-GuestNames.ps1)을 실행했다.

* 이름 30개가 모두 목록에 나왔고, 파일 29개와 하위 폴더 안의 파일 내용이 일치했다. 금지 문자, 제어 문자, 끝의 점과 공백, 장치 이름, 잘못된 UTF-8, 255자 이름을 포함한다.
* 2,001개 항목이 있는 일반 디렉터리에서 2,000개, 604개 항목이 있는 `+F` 디렉터리에서 철자를 바꾼 600개를 열어 읽었다.
* 심볼릭 링크 대상, 하드 링크 이름, 파일 ID로 다시 연 경로도 같은 대체 문자를 사용했다. 대상이 `C:\Windows\win.ini`인 링크는 게스트의 파일을 열지 않고 Win32 오류 2를 반환했다.
* `robocopy`로 NTFS에 복사한 이름 28개와 내용이 일치했다. NTFS에서 같은 이름이 되는 `Case:a`와 `case:A`는 제외했다. 탐색기의 복사 기능으로 옮긴 `+F` 디렉터리의 파일 604개도 이름과 SHA-256이 일치했다.

[Test-GuestLookup.ps1](Test-GuestLookup.ps1), [Test-GuestCasefold.ps1](Test-GuestCasefold.ps1), [Test-GuestLinks.ps1](Test-GuestLinks.ps1), [Test-GuestInodeErrors.ps1](Test-GuestInodeErrors.ps1)도 통과했다. 링크 표본의 `winpath`는 대상 `C:\outside`가 볼륨 안의 이름 하나로 처리되므로 오류가 123에서 2로 바뀌었다. 데이터 읽기 경로는 바꾸지 않아 대용량 읽기와 캐시 시험은 다시 실행하지 않았다.

이번 부팅에서 시스템 이벤트 41·1001·6008과 스토리지 이벤트 7·11·15·51·129·153은 0건이었다. VHD 5개는 쓰기 0건이었고 분리 후 SHA-256이 원본과 일치했다.

## 손상된 inode가 있는 목록과 Fast I/O 테이블 · 2026년 12월 23일

`b3cf3b7`에 두 가지 수정을 적용한 드라이버를 Windows 11 게스트에서 Driver Verifier 표준 검사와 함께 시험했다. [New-TestDisk.py](New-TestDisk.py)의 `--inode-errors`는 기본 표본에서 `crowded\entry-120.txt`와 `folder`의 링크 수를 0으로 바꾼다. 디렉터리 항목은 그대로 둔다.

[Test-GuestInodeErrors.ps1](Test-GuestInodeErrors.ps1)을 두 번 반복한 결과는 다음과 같다.

* 루트의 이름 4개와 `crowded`의 이름 240개가 모두 나왔다. 손상된 파일은 크기 0, 손상된 디렉터리는 디렉터리 속성으로 표시됐고 수정 시각은 둘 다 1970년 1월 1일이었다.
* 손상된 두 항목을 열면 Win32 오류 1392가 반환됐다. 나머지 239개 파일의 내용은 모두 일치했다.

이전 드라이버는 이 디스크로 시험하지 않았다. 호스트의 [query_harness.c](query_harness.c) 시험은 수정 전 `query.c`에서 실패하고 수정 후 통과한다.

Fast I/O 테이블을 등록한 뒤 `--scattered` VHD에서 [Test-GuestCache.ps1](Test-GuestCache.ps1)을 다시 실행했다. 같은 핸들로 즉시 재읽기한 3회 중앙값은 조각난 구간 4,022.8 MiB/s, 연속 구간 4,121.2 MiB/s였다. 테이블이 없을 때의 커널 오류는 `ntoskrnl` 코드를 읽어 판단한 것이며 실제로 재현하지는 않았다.

`-Mode Edges`, 읽기 취소 24건, 바이트 범위 잠금, 링크, `--lookup` 목록 검색, 1·8스레드 읽기, 4 GiB 경계 매핑, 일반 및 `-MappedView` 분리 시험도 통과했다. 4 GiB + 12,345바이트를 NTFS로 복사한 파일의 SHA-256이 일치했다. 이번 부팅에서 시스템 이벤트 41·1001·6008과 디스크·스토리지 이벤트 7·11·15·51·129·153은 0건이었다. VHD 5개는 쓰기 0건이었고 분리 후 SHA-256이 원본과 일치했다. Hyper-V `ErrorCount`는 연결 직후와 분리 직전 모두 각각 3이었다.

## 일반 파일의 Windows 캐시 · 2026년 12월 23일

Windows 11 x64 게스트에서 `f2fswin.sys`에 Driver Verifier 표준 검사를 적용했다. 아래 페이징 시험과 같은 VHD, 체크포인트, 구간, 순서로 [Test-GuestCache.ps1](Test-GuestCache.ps1)을 실행했다. `0ef8326`과 캐시 적용 후의 3회 중앙값을 비교했다. 호스트 캐시는 비우지 않았다.

| 같은 핸들 또는 뷰에서 즉시 재읽기 | 적용 전 MiB/s | 적용 후 MiB/s | 128 KiB당 p95 전 → 후 |
| --- | ---: | ---: | ---: |
| 조각난 구간 일반 읽기 | 111.6 | 3,924.2 | 1,947.3 → 55.3 µs |
| 연속 구간 일반 읽기 | 691.3 | 3,912.2 | 331.7 → 55.3 µs |
| 조각난 구간 매핑 읽기 | 2,497.1 | 3,045.4 | 61.8 → 46.8 µs |

첫 회차에 조각난 구간을 처음 읽을 때 일반 읽기는 113.7 MiB/s, 매핑 읽기는 119.1 MiB/s였다. 두 번째와 세 번째 회차에는 직전 회차에서 읽은 페이지를 새 핸들과 뷰에서도 재사용할 수 있었다. 캐시가 유지되는 시간은 보장되지 않는다. 세 회차 동안 Hyper-V가 기록한 VHD 읽기 증가량은 305,650건에서 67,939건으로 줄었다. 이 수치는 호스트의 물리 디스크 읽기 횟수와 다를 수 있다.

* `-Mode Edges -Rounds 3`으로 두 핸들이 4 GiB 경계와 파일 끝을 나눠 읽고 하나를 닫은 뒤 남은 핸들로 해시를 다시 확인했다. 별도 매핑 시험에서도 핸들을 닫은 뒤 정렬되지 않은 뷰와 파일 끝을 확인했다.
* [Test-GuestCancel.ps1](Test-GuestCancel.ps1)의 `-Cached` 시험에서 서로 다른 128 KiB 구간 12건이 모두 취소됐고 전송량은 각각 0바이트였다. 1 MiB와 13 MiB 읽기도 각 12건이 취소됐다. 시험 전후 전체 표본 또는 기준 구간의 SHA-256이 일치했다.
* [분리 시험](Test-GuestDismount.ps1)을 일반 모드와 `-MappedView`로 실행했다. 열린 핸들과 살아 있는 뷰가 각각 잠금을 막았다. 해제 후 잠금, 분리, 명시적 잠금 해제 또는 핸들 닫기, 재마운트와 해시 검사가 통과했다.
* 4~64 KiB 임의 읽기와 비정렬 읽기, 바이트 범위 잠금, 1·8스레드 비교, 희소 파일, 4·16 KiB 레이아웃도 검사했다. 디렉터리 조회 중 4 GiB + 12,345바이트를 NTFS에 복사한 한 번의 기록은 3.52초였고 목적지 SHA-256이 일치했다.

최종 시험용 VHD 9개는 쓰기 0건이었고 분리 후 SHA-256이 모두 원본과 일치했다. 대용량 VHD의 Hyper-V `ErrorCount`는 연결 직후부터 분리 직전까지 3으로 유지됐다. 나머지 8개도 분리 직전 각각 3이었다. 이 카운터의 발생 원인은 확인하지 못했다.

## 일반 파일의 페이징 읽기 · 2026년 12월 23일

[Test-GuestCache.ps1](Test-GuestCache.ps1)은 `--scattered` VHD의 같은 파일에서 512 MiB부터 시작하는 연속 구간과 4 GiB 직전의 조각난 구간을 각각 128 MiB씩 읽는다. `-VMId $vmId -Manifest .\bulk.json -Rounds 3`으로 실행했다. 매 회차에 새 뷰 또는 핸들로 처음 읽은 뒤 같은 뷰 또는 핸들에서 다시 읽었다. 뷰의 경우 파일과 매핑 핸들을 먼저 닫았다. 전송 단위는 128 KiB다. 매번 1 MiB 단위로 원본 해시를 대조했다. 해시 계산, 매핑 생성과 핸들 열기 시간은 제외했다.

Windows 11 게스트에서 같은 체크포인트와 Driver Verifier 표준 검사를 사용했다. 아래 값은 `a032e7b`와 페이징 읽기 병렬화 직후의 중앙값이다. 호스트 캐시를 비우지 않았다. `faults`는 프로세스 전체의 소프트 폴트를 포함한다. 저장장치 요청 횟수와 다를 수 있다.

| 128 MiB 구간 | 기존 MiB/s | 수정 MiB/s | 128 KiB당 p95 기존 → 수정 |
| --- | ---: | ---: | ---: |
| 조각난 구간 첫 매핑 읽기 | 32.7 | 97.6 | 30.08 → 9.22 ms |
| 같은 뷰 재읽기 | 2,894.6 | 2,497.1 | 48.7 → 61.8 µs |
| 연속 구간 첫 매핑 읽기 | 576.2 | 556.3 | 1.37 → 1.43 ms |
| 조각난 구간 첫 일반 읽기 | 122.1 | 111.7 | 1.61 → 1.86 ms |

두 빌드에서 벤치마크 시작 전후 VHD 읽기 증가량은 305,626건과 305,650건이었다. 변경 후 4 GiB에 걸치는 매핑과 정렬되지 않은 뷰에서 파일 끝까지 해시가 일치했다.

## 파일 구간 수 조회 · 2026년 12월 23일

Driver Verifier를 켠 Windows 11 게스트에서 [Test-GuestExtents.ps1](Test-GuestExtents.ps1)로 `FSCTL_GET_RETRIEVAL_POINTER_COUNT`를 검사했다. 5 GiB 희소 파일의 시작, 빈 구간 중간, 마지막 블록에서 각각 3, 2, 1을 반환했다. 출력은 4바이트였으며 입력과 출력이 같은 주소이고 1바이트 어긋난 경우에도 경계를 지켰다. 음수 VCN, 짧은 입출력, EOF, 압축 파일, fs-verity 파일의 오류도 확인했다.

[Test-GuestLayout.ps1](Test-GuestLayout.ps1)에서 `-CountOnly` 결과는 희소 파일 3개 구간, 빈 파일과 인라인 파일 각 0개, 4 KiB 일반 파일 3개, 조각난 4 KiB 파일 2,050개, 조각난 16 KiB 파일 2,046개였다. 시험 VHD 여섯 개 모두 쓰기 0건이었고 분리 후 SHA-256이 일치했다.

`--scattered` 이미지에서 4 GiB를 넘는 `bulk.bin`은 32,758개, `sidecar.bin`은 1개로 전체 구간 목록과 같았다. [Test-GuestCancel.ps1](Test-GuestCancel.ps1)의 `-BulkManifest .\bulk.json`에 `-CountOnly`, `-Extents`, `-Ranges`를 각각 지정하고 일반 읽기도 시험했다. 네 경우에 12건씩 총 48건이 모두 취소됐고 각 시험 전후의 결과 해시가 일치했다. 취소된 구간 수 조회는 0바이트를 반환했다.

이어서 128 MiB씩 다섯 번 읽고, 8개 스레드에서 64개 범위를 대조했다. 목록 조회를 병행한 NTFS 복사는 1회 3.941초였고 전체 SHA-256이 일치했다. 핸들을 닫은 뒤의 매핑과 4 GiB 경계 시험도 통과했다. 이번 부팅에서 시스템 이벤트 41·1001·6008과 디스크·스토리지 이벤트 7·11·15·51·129·153은 0건이었다.

직전 시험에서 Hyper-V 가상 저장장치의 누적 오류 수가 3에서 4로 한 번 늘었다. 이번에는 연결 직후부터 조회, 취소, 순차 읽기, 동시 읽기, 복사, 매핑을 마칠 때마다 카운터를 확인했다. 분리 직전까지 오류 수는 3으로 유지됐고 읽기는 263,063건이었다. 이전 증가의 원인은 확인하지 못했다. 두 시험 모두 쓰기는 0건이었고 분리 후 VHD의 SHA-256이 원본과 일치했다.

## 4 GiB 경계의 메모리 매핑과 취소 · 2026년 12월 23일

`16fb3ab` 드라이버에서 [Test-GuestBulk.ps1](Test-GuestBulk.ps1)의 `-Phase Mapped`로 4 GiB 경계를 가로지르는 뷰와 4 GiB보다 37바이트 뒤에서 시작하는 뷰를 열었다. 파일과 매핑 핸들을 모두 닫은 뒤 128 MiB의 순서를 섞어 읽었다. 매 MiB와 마지막 12,345바이트의 SHA-256이 일치했다. 별도 시험에서는 8개 스레드에서 64개 범위를 확인하고 폴더를 탐색하며 전체 파일을 NTFS로 복사했다. 이때 한 번 측정한 복사 시간은 3.781초였고 전체 SHA-256이 일치했다.

`--scattered` 이미지의 [주소 대조 시험](test_bulk.py)은 4 GiB 직전 32,768개 블록의 위치를 독립적으로 계산했다. [Test-GuestCancel.ps1](Test-GuestCancel.ps1)에 `-BulkManifest .\bulk.json`을 지정하고 일반 읽기, `-Ranges`, `-Extents`를 각각 12회 취소했다. 세 경우 모두 12회씩 `ERROR_OPERATION_ABORTED`를 확인했고 취소 전후 결과 해시가 일치했다. 32,758개 구간이 포함된 물리 배치 응답의 SHA-256은 `aeb85a1bd33469406120ea913ab47e1b21eadc820a5ad6f891b27fc365ab6330`이었다.

## 파일의 물리 배치 조회 · 2026년 12월 23일

Windows 11 게스트에서 [Test-GuestExtents.ps1](Test-GuestExtents.ps1)로 `FSCTL_GET_RETRIEVAL_POINTERS` 결과를 이미지의 블록 주소와 대조했다. 4 KiB 기본 파일은 3개 구간, 같은 파일을 조각낸 경우는 2,050개 구간이었다. 16 KiB 시험 파일은 세그먼트 경계 세 곳에서 주소가 연속되어 2,046개 구간이었다. 두 조각 파일은 31개씩 나눠 끝까지 조회했다. 입력과 출력이 겹치고 1바이트 어긋난 버퍼도 검사했다.

5 GiB 희소 파일은 첫 블록, 빈 구간, 끝 블록을 반환했다. 빈 구간 중간에서 시작한 조회도 첫 VCN을 1로 돌려줬다. 인라인과 빈 파일은 EOF, 압축 및 fs-verity 파일은 지원하지 않음으로 반환했다. `fsutil file queryextents`는 이 게스트에서 NTFS 또는 ReFS가 필요하다는 메시지와 함께 올바른 구간을 출력했다.

[Test-GuestLayout.ps1](Test-GuestLayout.ps1)로 [PowerShell 도구](../Get-F2FSwinLayout.ps1)의 요약과 개별 구간을 검사했다. 5 GiB 경계에서 마지막 154바이트만 포함했으며 빈 구간의 볼륨 오프셋은 비어 있었다. `--scattered` VHD의 `bulk.bin`은 4,294,979,641바이트, 1,048,580개 블록, 32,758개 데이터 구간으로 나왔다. 같은 디스크의 16 MiB 파일은 구간 하나였다.

[Test-GuestDismount.ps1](Test-GuestDismount.ps1)의 `-MappedView`로 볼륨 기준점 0과 짧은 버퍼 거부를 검사했다. 파일 또는 매핑 사용 중 잠금은 거부됐고 명시적 잠금 해제, 핸들 닫기 두 경우 모두 다시 마운트한 파일의 SHA-256이 일치했다.

## 목록에서 확인한 파일을 ID로 열기 · 2026년 12월 23일

[Test-GuestLookup.ps1](Test-GuestLookup.ps1)의 `-ListedId`로 `af51ea3`과 수정본을 비교했다. Driver Verifier를 켜고 `--lookup` VHD를 다시 연결해 빌드별로 세 번 측정했다. `many` 디렉터리의 `document-*.txt`를 끝까지 열거한 뒤 마지막 파일을 이름으로 열어 ID를 얻었다. 두 형식의 `OpenFileById` 호출 시간을 따로 측정하고 반환된 경로와 파일 내용을 대조했다.

| 작업 | 변경 전 중앙값 (ms) | 변경 후 중앙값 (ms) |
| --- | ---: | ---: |
| 첫 호출, 64비트 ID | 15.135 | 0.073 |
| 두 번째 호출, 128비트 ID | 0.062 | 0.080 |

수정본의 첫 호출은 0.405, 0.073, 0.049 ms였다. 첫 두 회차에서 마운트 및 열거를 포함한 VHD 읽기가 758회에서 629회로 줄었다. 이름이 여러 개이거나 목록 작성이 끝나지 않은 경우에는 이 최적화를 사용하지 않는다.

## 블록 경계에서 123바이트 떨어진 임의 읽기 · 2026년 12월 23일

[Test-GuestRandom.ps1](Test-GuestRandom.ps1)의 `-Unaligned`로 `8b0874d`와 변경 후 드라이버를 비교했다. Windows 11 게스트에서 Driver Verifier를 켜고 같은 내용의 13 MiB 파일 두 개에 대해 크기별로 256곳을 세 차례 읽었다. 표는 매번 읽은 바이트를 대조한 뒤 구한 초당 작업 수의 중앙값이다. 읽기와 위치 이동을 측정했고 데이터 비교 시간은 제외했다.

| 요청 | 연속 배치 전 → 후 (IOPS) | 조각난 배치 전 → 후 (IOPS) |
| --- | ---: | ---: |
| 4 KiB | 3,799 → 6,128 | 4,474 → 5,826 |
| 8 KiB | 2,531 → 6,628 | 2,953 → 5,549 |
| 16 KiB | 2,468 → 6,203 | 2,362 → 4,169 |
| 32 KiB | 2,321 → 5,772 | 2,034 → 3,231 |
| 64 KiB | 2,438 → 4,821 | 1,817 → 2,864 |

마운트와 전체 파일 해시 검사를 포함한 VHD 읽기는 연속 파일에서 10,843→3,928회, 조각난 파일에서 17,011→13,168회였다. 두 이미지 모두 쓰기 0회였고 분리 후 SHA-256이 일치했다. 호스트 시험에서는 4 KiB 및 16 KiB 블록 경계 양쪽의 1바이트, 출력 버퍼 앞뒤 경계, 희소 구간, 역순 완료, 취소와 실패 후 재시도를 검사했다.

## fs-verity 연속 데이터 읽기 · 2026년 12월 23일

Driver Verifier를 켠 Windows 11 게스트에서 `793a5b8`과 수정본을 비교했다. [Test-GuestVerity.ps1](Test-GuestVerity.ps1)의 `-Rounds 3`으로 Linux의 `sha256.bin` 앞 512 KiB를 회차마다 여덟 번 읽었다. 매번 반환된 내용을 대조했다. 아래는 읽기 호출 시간만 합산해 구한 처리량의 중앙값이다. 같은 구간을 반복해서 읽은 시험이므로 콜드 캐시나 디스크 전체의 처리량을 나타내지 않는다.

| 요청 크기 | 변경 전 (MiB/s) | 변경 후 (MiB/s) |
| --- | ---: | ---: |
| 16 KiB | 19.42 | 35.49 |
| 64 KiB | 27.53 | 138.24 |
| 128 KiB | 29.18 | 281.24 |
| 512 KiB | 31.36 | 430.29 |

512 KiB 요청의 변경 후 범위는 279.10~470.33 MiB/s였다. 기본 검사를 포함한 정상 verity VHD 읽기는 15,659회에서 4,122회로 줄었다. 손상된 VHD의 여섯 요청은 모두 `STATUS_CRC_ERROR`와 전송량 0을 반환했다. 16 KiB 볼륨 두 개에서 압축과 fs-verity를 별도로, 같은 파일에도 적용한 경우를 검사했다. 네 VHD 모두 쓰기 0회였고 분리 후 SHA-256이 일치했다.

## 와일드카드가 있는 디렉터리 조회 · 2026년 12월 23일

Windows 11 게스트에서 `ed1ff41`과 수정본에 Driver Verifier 표준 검사를 적용했다. [Test-GuestLookup.ps1](Test-GuestLookup.ps1)의 `-Filtered`로 아래 네 검색을 순서대로 실행하고 파일 이름, 중복, 크기와 개수를 대조했다. VHD를 분리한 뒤 다시 연결하는 방식으로 세 차례 실행했다. 표는 `DirectoryInfo.GetFiles` 소요 시간의 중앙값이다.

| 패턴 | 파일 수 | 변경 전 (ms) | 변경 후 (ms) |
| --- | ---: | ---: | ---: |
| `document-*.txt` 첫 조회 | 8,192 | 1,118.16 | 216.92 |
| `document-18???.txt` | 192 | 31.84 | 36.38 |
| `document-18?91.txt` | 2 | 34.73 | 39.17 |
| `document-*.txt` 재조회 | 8,192 | 39.29 | 41.54 |

첫 번째 검색에서 연속으로 일치한 파일의 inode를 묶어 읽었다. 후속 검색은 이미 캐시된 상태에서 진행했다. 각 빌드의 첫 두 회차에서 마운트와 네 검색을 포함한 VHD 읽기가 9,146회에서 1,012회로 줄었다. 세 번째 회차 뒤에는 별도로 링크·ID·대소문자 충돌 검사를 실행했다. 호스트 시험에서는 드문 일치, 재시작, 단일 항목, 커서를 갱신하지 않는 조회와 일괄 읽기 실패를 검사했다.

## 이름이 하나인 파일의 링크 조회 · 2026년 12월 23일

`3493a89`와 수정본에서 [Test-GuestLookup.ps1](Test-GuestLookup.ps1)을 3회씩 실행했다. 각 회차 사이에 `--lookup` VHD를 분리했다가 다시 연결했다. `many`의 `document-*.txt` 중 마지막에 열거된 `document-18117.txt`를 연 뒤 `FileHardLinkInformation` 호출 하나만 측정했다. 세 번 모두 부모 ID 4와 원래 이름이 일치했다.

| 작업 | 변경 전 (ms) | 변경 후 (ms) |
| --- | ---: | ---: |
| 이름이 하나인 파일의 첫 조회 | 15.312 / 15.266 / 13.114 | 0.349 / 0.009 / 0.009 |
| 그 뒤 이름이 세 개인 파일의 첫 조회 | 1.96 / 0.95 / 0.93 | 16.13 / 13.55 / 14.56 |

여러 이름이 있는 파일을 찾는 비용은 남아 있다. 첫 단일 이름 조회에서 볼륨 인덱스를 만들지 않으므로 이후 세 이름을 처음 조회할 때 인덱스를 만든다. 반복 조회 3회의 합계는 두 빌드 모두 0.08 ms 이하였다. 호스트 시험에서는 단일 이름 조회 중 디렉터리 순회 호출과 인덱스 할당이 0건임을 확인했다. 게스트의 링크·잠금 시험과 파일 ID 열기도 통과했고 분리 후 VHD 해시가 일치했다.

## Linux 소유자·그룹·모드 조회 · 2026년 12월 23일

Windows 11 게스트에서 Driver Verifier 표준 검사를 켜고 [Test-GuestStat.ps1](Test-GuestStat.ps1)을 `--links`, `--casefold`, `--packed-ssa` 볼륨에서 실행했다. 일반 권한 PowerShell(무결성 수준 `S-1-16-8192`)에서도 [Get-F2FSwinStat.ps1](../Get-F2FSwinStat.ps1)로 세 볼륨을 조회했다. `rel`을 따라가면 inode 4, 모드 `100644`, 링크 수 3이었다. `-NoFollow`를 주면 inode 6, 모드 `120777`, 링크 수 1이었다. 대상이 없는 링크 자체의 조회도 성공했다.

`sub`와 `folded`는 모드가 `040755`로 같고 대소문자 구분 플래그는 달랐다. 16 KiB 블록 볼륨의 `bulk.bin`은 `100777`이었다. 게스트 표본의 UID·GID는 0이다. [파서 시험](test_linux738.py)에서는 체크섬을 다시 계산한 사본으로 상위 비트가 설정된 UID·GID와 특수 권한 비트를 검사하고, 이후 체크섬 오류가 발생하면 해당 inode를 거부하는지 확인했다.

## 16 KiB 블록의 단편화 구간 읽기 · 2026년 12월 23일

[New-TestDisk.py](New-TestDisk.py)의 `--packed-scattered` 옵션은 [packed SSA 표본](../../tests/fixtures/packed-ssa.txt)에서 `bulk.bin`의 첫 32 MiB를 재배치한다. 각 세그먼트에서 연속된 논리 블록 64개를 물리적으로 8블록 간격으로 배치했다. inode의 주소와 SSA 항목을 갱신하고 기존 연속 구간 정보를 지웠다. WSL에서 `fsck.f2fs --dry-run -f`가 통과했고, 검사 전후 이미지 SHA-256이 일치했다.

Windows 11 게스트에서 `e0cba30`과 수정본에 Driver Verifier 표준 검사를 적용했다. [Test-GuestPacked.ps1](Test-GuestPacked.ps1)에 `-Scattered -Rounds 3`을 주고 원본에는 `-Rounds 3`만 줬다. 32 MiB를 읽는 시간을 재고 매회 SHA-256을 대조했다. 아래 값은 세 번의 중앙값이다.

| 요청 크기 | 단편화 구간 변경 전 → 후 (MiB/s) | 연속 구간 변경 전 → 후 (MiB/s) |
| --- | ---: | ---: |
| 32 KiB | 96.31 → 139.80 | 214.86 → 202.71 |
| 64 KiB | 97.83 → 243.06 | 323.12 → 388.97 |
| 128 KiB | 105.98 → 359.84 | 600.03 → 680.16 |
| 512 KiB | 108.92 → 405.16 | 1,307.56 → 1,416.15 |
| 1 MiB | 111.29 → 428.18 | 1,901.28 → 2,147.43 |

두 볼륨에서 각각 파일 4개의 크기·해시, 경계와 EOF 읽기 10건, 쓰기 거부를 확인했다. 수정본에서 4 KiB 블록 볼륨의 임의 읽기도 재검사했다. 시스템 이벤트 41·1001·6008은 0건이었다. 호스트 부하와 캐시를 통제하지 않았으며 실제 디스크 성능은 달라질 수 있다.

## 작은 요청의 단편화 구간 읽기 · 2026년 12월 23일

`ac9fb87`과 수정본에서 [Test-GuestRandom.ps1](Test-GuestRandom.ps1)을 같은 Windows 11 게스트 체크포인트와 Driver Verifier 표준 검사로 실행했다. 파일시스템 블록 크기는 4 KiB다. `folder\large.bin`의 4~12 MiB 구간을 연속 배치와 네 세그먼트에 번갈아 놓은 배치에서 읽었다. 요청 크기별로 같은 256개 위치를 세 차례 읽었다. 아래 값은 회차별 IOPS와 p95의 중앙값이다.

| 배치 | 요청 | IOPS 변경 전 → 후 | p95 변경 전 → 후 (µs) |
| --- | ---: | ---: | ---: |
| 단편화 | 8 KiB | 4,521.1 → 6,394.2 | 330.9 → 190.5 |
| 단편화 | 16 KiB | 2,331.3 → 4,693.4 | 500.0 → 305.6 |
| 단편화 | 32 KiB | 1,905.9 → 3,316.7 | 665.4 → 339.4 |
| 연속 | 8 KiB | 7,057.1 → 7,343.7 | 200.9 → 226.0 |
| 연속 | 16 KiB | 7,259.5 → 7,135.5 | 166.0 → 162.7 |
| 연속 | 32 KiB | 6,885.1 → 6,353.1 | 180.2 → 235.8 |

4 KiB와 64 KiB 요청의 처리 경로는 그대로다. 단편화 구간에서 각각 8,094.6 → 7,520.7 IOPS, 3,003.6 → 2,995.0 IOPS였다. 호스트 부하와 캐시 상태를 통제하지 않았다. 두 파일의 SHA-256과 모든 읽기 결과가 기준값과 일치했다. 두 빌드 모두 링크·잠금 시험을 통과했다.

## 기본 데이터 스트림과 파일 복사 · 2026년 12월 23일

Windows 11 게스트에서 Driver Verifier 표준 검사를 켜고 [링크 시험](Test-GuestLinks.ps1)을 실행했다. `FindFirstStreamW`와 `FindNextStreamW`가 일반 파일에 `::$DATA` 하나만 반환했다. 그 이름으로 파일을 다시 열고 하드링크, 심볼릭 링크와 디렉터리 핸들 기준 상대 경로를 통해 같은 데이터·파일 ID·링크 수를 확인했다. 이름이 있는 스트림 열기, 쓰기 열기와 공유 위반은 거부됐다. [구간 잠금 시험](Test-GuestLocks.ps1)에서도 기본 스트림을 명시한 읽기가 잠금을 따랐다.

`--sample` 디스크의 루트를 `robocopy /E /COPY:DAT /DCOPY:DAT /R:0 /W:0`으로 게스트 NTFS의 새 폴더에 복사했다. 파일 247개(13,900,359바이트)를 복사하고 각각의 SHA-256과 UTC 수정 시각을 원본과 대조했다. 불일치와 시스템 이벤트 41·1001·6008은 모두 0건이었다.

## 볼륨의 전체 공간과 여유 공간 · 2026년 12월 23일

Windows 11 게스트에서 Driver Verifier 표준 검사를 켜고 [Test-GuestSpace.ps1](Test-GuestSpace.ps1)을 실행했다. `GetDiskFreeSpaceW`, `GetDiskFreeSpaceExW`, `GetDiskSpaceInformation`과 .NET `DriveInfo`가 다음 값과 모두 일치했다. 각 볼륨의 파티션은 읽기 전용이었다.

| 표본 | 블록 크기 | 여유 블록 | 전체 블록 |
| --- | ---: | ---: | ---: |
| Standard | 4 KiB | 21,999 | 32,256 |
| Wide | 16 KiB | 4,215 | 15,872 |
| Recovery | 4 KiB | 22,009 | 32,256 |
| Remount | 4 KiB | 22,010 | 32,256 |
| ReadonlyLayout | 4 KiB | 27,126 | 32,766 |
| PackedSsa | 16 KiB | 2,935 | 15,872 |

전체 블록 수는 첫 세그먼트 이전 영역을 제외했다. Recovery와 Remount의 여유 공간은 마지막 체크포인트 기준이다. 시스템 이벤트 41·1001·6008은 0건이었다.

## 파일 구간 잠금 · 2026년 12월 23일

Windows 11 게스트에서 `f2fswin.sys`에 Driver Verifier 표준 검사를 적용하고 [Test-GuestLocks.ps1](Test-GuestLocks.ps1)을 실행했다. `--links` 사본에서 `data.bin`, 두 하드링크와 심볼릭 링크 `rel`을 열었다. 배타 잠금 소유자의 읽기와 잠금 구간 밖의 읽기는 성공했다. 다른 핸들이 한 바이트라도 겹치게 읽으면 Win32 오류 33을 받았다. 별도 PowerShell 프로세스에서도 같은 결과였다. 공유 잠금, 범위를 넘는 잠금, 소유자 핸들 종료와 읽기 전용 메모리 매핑을 확인했다.

비동기 잠금 요청은 명시적 잠금 해제와 소유자 핸들 종료 시 각각 성공했고, `CancelIoEx`로 취소했을 때 오류 995를 받았다. `-WaitForRemoval` 대기 중 시험 VHD를 분리하자 오류 158로 종료했다. 같은 디스크를 다시 연결해 잠금 시험을 반복했다.

`-Modern`으로 5 GiB 지점, `-Sample`로 128 KiB 읽기, `-Combined`로 압축과 fs-verity가 적용된 블록 경계를 확인했다. [링크 시험](Test-GuestLinks.ps1)과 [매핑 유지 중 분리 시험](Test-GuestDismount.ps1)도 통과했다. 시스템 이벤트 41·1001·6008은 0건이었다.

## 할당 구간을 조회하는 동안의 탐색 지연 · 2026년 12월 23일

`4bf31a9`와 수정본에서 같은 `--scattered` 디스크 사본과 VM 체크포인트를 사용했다. `f2fswin.sys`에만 Driver Verifier 표준 검사를 켰다. [Test-GuestBulk.ps1](Test-GuestBulk.ps1)의 `-Phase Ranges`로 `bulk.bin` 전체에 `FSCTL_QUERY_ALLOCATED_RANGES`를 한 번 요청하면서 루트 목록을 조회하고 `sidecar.bin`을 열어 4 KiB를 읽었다. 한 번에 연속된 논리 구간 하나(4 GiB + 12,345바이트)를 반환해야 한다. 목록 조회가 끝나기 전에 구간 검사가 끝나도 마지막 지연을 기록했다.

| 5회 측정 중앙값 | 변경 전 | 변경 후 |
|---|---:|---:|
| 구간 검사 시간 | 246.908 ms | 223.875 ms |
| 검사마다 시작한 목록 조회 수 | 1 | 14 |
| 회차별 목록 조회 최대 지연 | 237.605 ms | 1.010 ms |
| 회차별 열기 및 4 KiB 읽기 최대 지연 | 5.235 ms | 4.700 ms |

목록 조회 최대 지연은 적용 전 230.365~253.455 ms, 적용 후 0.908~1.209 ms였다. 측정치는 호스트 부하와 저장 장치의 영향을 받는다. 수정본에서 [취소 시험](Test-GuestCancel.ps1)의 `-BulkManifest .\bulk.json -Ranges`와 `-BulkManifest .\bulk.json`은 각각 12회 모두 취소됐고 전후 결과가 일치했다. 1·8스레드 읽기, 5 GiB 희소 파일의 부분 응답과 NTFS 복사, LZ4 및 fs-verity 압축 파일 사용량 조회도 통과했다. 시험 VHD 쓰기는 0건이었다.

## 압축 파일의 디스크 사용량 · 2026년 12월 23일

Driver Verifier 표준 검사를 켜고 [Test-GuestStorage.ps1](Test-GuestStorage.ps1)에서 `GetCompressedFileSizeW`와 `GetFileInformationByHandleEx(FileCompressionInfo)`를 대조했다. 두 API가 반환한 크기는 Linux 이미지의 데이터 블록 수와 일치했다. 4 KiB 볼륨의 `--lz4` 3개와 `--clusters` 15개, 16 KiB 볼륨의 `--wide`와 `--combined` 각각 5개다. 총 28개 파일 모두 논리적 끝에서 마지막 바이트와 EOF를 확인했다.

`--lz4`의 `deep.lz4`는 논리 크기 13 MiB에 데이터 블록 832개(3.25 MiB), `--clusters`의 같은 이름 파일은 26개(104 KiB)였다. `zstd.cmp`는 4,194,441바이트에서 16 KiB 블록 4개를 썼다. fs-verity를 적용한 표본에서도 트리와 설명자는 사용량에서 제외됐다.

이어서 [4 KiB 시험](Test-GuestLz4.ps1)에서 NTFS 복사 20쌍의 SHA-256과 위치 지정 읽기 107회, [16 KiB 시험](Test-GuestWide.ps1)에서 22개 파일의 크기와 SHA-256, 구간 및 EOF 읽기 150회를 확인했다. 시험 VHD 4개 모두 쓰기 0건이었고 분리 후 SHA-256이 원본과 일치했다.

## 드라이브 문자 없이 Linux 파티션 조회 · 2026년 12월 23일

[New-LinuxGptDisk.py](New-LinuxGptDisk.py)의 기본 디스크와 `--recovery` 디스크를 한 번에 하나씩 연결했다. 두 디스크는 식별자가 같고 ext4 파티션 뒤에 F2FS 파티션이 있다. 각각 [Test-GuestLinuxGpt.ps1](Test-GuestLinuxGpt.ps1)의 기본 모드와 `-Recovery`를 실행했다.

일반 PowerShell에서 `-Info`는 정상 표본에 `Dirty=False`, 강제 종료 표본에 `Dirty=True`를 반환했다. 두 경우 모두 ext4 조회는 오류 1005로 거부했고 접근 경로는 생기지 않았다. 정상 표본에서 문자 충돌과 예외 처리, 파일 7개와 희소 구간 3개, NTFS 복사와 쓰기 거부를 확인했다. 강제 종료 표본은 일반 권한과 관리자 권한 모두 연결 시 경고를 한 번 출력했고 `added.txt`의 SHA-256이 일치했다. 작업 종료 시 문자가 해제됐다. 두 사본 모두 쓰기 0건, 분리 후 VHD 전체 SHA-256이 원본과 일치했다.

## 읽기 전용 볼륨의 종료 상태 · 2026년 12월 23일

Windows 11 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 켜고 [Test-GuestDirty.ps1](Test-GuestDirty.ps1)을 실행했다. `FSCTL_IS_VOLUME_DIRTY`의 반환값은 기본 Linux 7.3.8 디스크에서 0, [생성기](New-TestDisk.py)의 `--recovery`와 `--remount` 사본에서 각각 1이었다. `--remount`는 마지막 체크포인트가 정상 종료를 표시하지만 이후의 로그가 남아 있는 경우다.

4·8바이트 버퍼에 정확히 4바이트를 반환했다. 0·3바이트 버퍼나 일반 파일 핸들은 거부했고 출력 버퍼는 그대로였다. 두 복구 표본에서 각각 파일 4개의 길이와 SHA-256, 목록 두 번, 삭제된 이름, 희소 구간 경계와 쓰기 거부를 확인했다. 핸들을 다시 열어도 상태는 같았다. `fsutil dirty query`는 세 볼륨 모두 Win32 오류 19로 실패했다.

## 파일 시각의 100 ns 정밀도 · 2026년 12월 23일

기본 [Linux 7.3.8 디스크](New-TestDisk.py)의 사본에서 [Test-GuestTimes.ps1](Test-GuestTimes.ps1)을 실행했다. Windows 11 게스트에서 `f2fswin.sys`에 Driver Verifier 표준 검사를 적용했다. 폴더 목록의 생성·접근·수정 시각과 `GetFileInformationByHandleEx`로 받은 네 시각을 원본 inode와 대조했다. `tiny.txt`, `sparse.bin`, `linux738\linux-7.3.8.txt` 모두 일치했다.

`tiny.txt`의 생성 시각은 `134416144549801852`, 수정 시각은 `134416144549811852`였다. 두 값의 차이는 1 ms다. 게스트 NTFS로 복사한 파일도 수정 시각과 SHA-256이 일치했다. 이어서 [희소 파일 시험](Test-GuestSparse.ps1)을 실행했고, `CopyFile2`로 복사한 5 GiB + 154바이트 파일은 NTFS에서 131,072바이트를 차지했다. 시험 VHD 쓰기는 0건이었다.

## 인접한 블록이 없는 대용량 파일 읽기 · 2026년 12월 23일

[생성기](New-BulkDisk.py)의 `--scattered`는 아래 교차 배치 시험과 같은 128 MiB 구간을 쓴다. 각 세그먼트의 512개 블록을 8열로 나눠 정렬된 1 MiB 요청 하나가 각 세그먼트에서 여덟 블록마다 한 블록씩 읽도록 했다. 내용, 할당 비트와 파일 길이는 그대로다. Linux `fsck.f2fs --dry-run -f`와 파서의 구간별 SHA-256 검사를 통과했다. 다섯 요청 크기 모두 데이터 32,768회, 메타데이터 107회를 읽었다. 단일 요청 안에서 합쳐진 데이터 블록은 없었다.

Windows 11 x64 Hyper-V 게스트에서 `3da0320`과 수정본을 같은 체크포인트에서 각각 시작했다. `f2fswin.sys`에만 Driver Verifier 표준 검사를 켰다. [Test-GuestBulk.ps1](Test-GuestBulk.ps1)의 `Sequential`과 `Browse`를 각각 세 번 실행했다. 표는 처리량 중앙값이다. 전체 복사는 F2FS에서 게스트 NTFS로 복사하면서 폴더 목록 조회와 별도 파일 읽기를 병행했다.

| 작업 | 변경 전 (MiB/s) | 변경 후 (MiB/s) | 배율 |
|---|---:|---:|---:|
| 64 KiB 읽기 | 34.38 | 123.48 | 3.59배 |
| 128 KiB 읽기 | 36.38 | 128.56 | 3.53배 |
| 256 KiB 읽기 | 36.85 | 122.40 | 3.32배 |
| 512 KiB 읽기 | 34.72 | 132.42 | 3.81배 |
| 1 MiB 읽기 | 35.67 | 126.53 | 3.55배 |
| 4 GiB 전체 복사 | 641.45 | 1,034.12 | 1.61배 |

전체 복사 시간 중앙값은 6.386초에서 3.961초로 줄었다. 복사 중 폴더 조회 p95의 중앙값은 1.345 ms에서 1.505 ms로, 열기와 4 KiB 읽기는 5.365 ms에서 6.331 ms로 늘었다. 결과는 호스트 부하와 캐시 상태의 영향을 받는다. 모든 복사본의 SHA-256이 원본과 일치했다. 두 빌드 모두 시험 VHD 쓰기는 0건이고 연결 시 오류 카운터 3은 증가하지 않았다.

수정본에서 [읽기 취소 시험](Test-GuestCancel.ps1)의 `-BulkManifest .\bulk.json`으로 4 GiB 직전 1 MiB를 지정했다. 12회 모두 Windows에서 취소됐고 전후 해시가 일치했다. 이 시험만으로 개별 하위 요청이 전송된 시점까지 알 수는 없다. 파서 시험은 일부 묶음이 완료된 뒤의 취소, 역순 완료, 할당 실패, I/O 오류와 재시도를 별도로 검사한다. 게스트에서 스레드 1개와 8개로 두 파일의 64개 구간을 비교하고 4 GiB 경계와 EOF를 확인했다. 연속 배치와 교차 배치 파일의 4~64 KiB 임의 읽기, 작은 파일 4,096개 복사 3회도 통과했다.

아래 재현 명령에서 `--fragmented` 대신 `--scattered`를 사용하고 출력 디렉터리를 바꾼다. 고정 VHD의 SHA-256은 `e3e70ac0ae4ac7d42c9ee043e8ba1bc3661d52c7ed7911debbba7a545fa4fb51`이다.

## 단편화된 대용량 파일의 읽기와 복사 · 2026년 12월 23일

[생성기](New-BulkDisk.py)의 `--fragmented` 옵션은 `bulk.bin`(4,294,979,641바이트)에서 4 GiB 직전 128 MiB만 재배치한다. 4 KiB 블록을 네 세그먼트에 번갈아 놓고 8 MiB마다 다음 네 세그먼트로 이동한다. 노드 세그먼트는 건너뛴다. 블록 주소, SSA 소유권 항목과 inode 체크섬을 갱신하고 기존 연속 구간 정보를 지웠다. Linux의 `fsck.f2fs --dry-run -f`가 통과했다. 연속 배치 원본과 단편화 사본의 파일 전체 SHA-256은 `fc63b6265d6e5dfb24cc8ba9be067b486101167dee85f9cb411b26dc6ec844f3`이다.

Windows 11 x64 게스트에서 `7e41d03`과 수정 빌드를 차례로 설치했다. 둘 다 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. [게스트 시험](Test-GuestBulk.ps1)의 `Sequential`로 재배치한 구간을 읽고 `Browse`로 폴더 조회와 다른 파일 열기를 반복하면서 `File.Copy`로 파일 전체를 NTFS에 복사했다. 표는 빌드별 세 번의 중앙값이고 SHA-256 계산 시간은 제외했다.

| 작업 | 변경 전 (MiB/s) | 변경 후 (MiB/s) | 배율 |
|---|---:|---:|---:|
| 64 KiB 읽기 | 29.83 | 96.81 | 3.25배 |
| 128 KiB 읽기 | 30.10 | 166.97 | 5.55배 |
| 256 KiB 읽기 | 29.69 | 305.14 | 10.28배 |
| 512 KiB 읽기 | 30.70 | 580.20 | 18.90배 |
| 1 MiB 읽기 | 29.84 | 955.00 | 32.00배 |
| 전체 파일 NTFS 복사 | 528.17 | 1,364.78 | 2.58배 |

Hyper-V에서 순차 읽기 세 번의 VHD 읽기 횟수는 508,399회에서 49,162회로 줄었다. 전체 복사 시간은 7.755초에서 3.001초로 줄었다. 복사 중 조회 표본은 709개에서 291개로 달라졌다. 두 시험 모두 VHD 쓰기는 0건이었고 연결 직후 오류 카운터 3은 늘지 않았다. 모든 NTFS 복사본의 해시가 일치했고, 분리한 VHD의 GPT, 파티션, 푸터와 전체 해시도 원본과 일치했다. 수정 빌드는 스레드 1개와 8개로 두 파일의 같은 64개 구간에서 4 GiB 경계와 EOF까지 확인했다.

[파서 시험](test_bulk.py)에서 128 MiB를 1 MiB씩 읽을 때 데이터 호출은 32,768회에서 512회로, SSA 읽기는 1,086회에서 64회로 줄었다. 파일 전체의 하위 읽기 호출은 39,407회에서 6,129회로 줄었고 연속 배치 원본은 두 빌드 모두 5,700회였다. 이 시험은 한 요청 안에서 인접한 물리 블록이 여러 묶음으로 모이는 경우를 측정한다. 모든 블록이 서로 떨어져 있으면 합칠 수 있는 요청이 없다. 측정 시간은 호스트 작업과 디스크 캐시에 따라 달라진다.

WSL에 f2fs-tools 1.17.0을 준비한 뒤 호스트에서 아래 명령으로 재현한다. 생성기는 변환 직전 이미지의 SHA-256이 일치할 때만 재배치한다. 두 배치의 GPT 식별자가 같아서 VM에는 한 번에 한 사본만 연결한다.

```powershell
$dir = '.lab/fragmented/disks'
uv run --no-project -- python -I native/tests/New-BulkDisk.py --output-dir $dir --fragmented
uv run --no-project -- python -I native/tests/test_bulk.py .lab/native_tests/f2core-tests.dll $dir --profile
uv run --no-project -- python -I native/tests/test_bulk.py .lab/native_tests/f2core-tests.dll $dir --batch-kib 1024
```

## 대용량 순차 읽기의 SIT 캐시와 SSA 미리 읽기 · 2026년 12월 23일

Windows 11 x64 게스트에서 `a8d20af`와 수정 빌드를 차례로 시험했다. 두 번 모두 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. 같은 [시험 디스크](New-BulkDisk.py)의 `bulk.bin`은 4,294,979,641바이트, `sidecar.bin`은 16 MiB다.

[파서 시험](test_bulk.py)의 `--profile`로 4 GiB 직전 128 MiB를 읽었다. 요청 크기 다섯 가지에서 모두 메타데이터 읽기 호출이 160회에서 63회로 줄었다. SIT는 58회에서 5회, SSA는 64회에서 20회로 줄었고 노드 37회와 NAT 1회는 같았다. 새 SSA 호출 중 15회는 한 번에 네 페이지를 읽었다. `--batch-kib 1024`로 파일 전체를 읽으면 4,097개 요청에 대한 하위 호출은 9,202회에서 5,700회로, 전송한 4 KiB 블록은 1,053,684개에서 1,051,706개로 줄었다. 모든 조각과 파일 전체의 SHA-256이 일치했다.

[게스트 시험](Test-GuestBulk.ps1)의 `Sequential`은 같은 128 MiB를 읽고 `Browse`는 `File.Copy`로 파일 전체를 NTFS에 복사하면서 폴더 목록 조회와 `sidecar.bin`의 첫 4 KiB 읽기를 반복한다. 표는 각 세 번의 중앙값이다. 해시 계산 시간은 제외했다.

| 작업 | 변경 전 (MiB/s) | 변경 후 (MiB/s) |
|---|---:|---:|
| 64 KiB 읽기 | 460.63 | 424.17 |
| 128 KiB 읽기 | 696.42 | 694.02 |
| 256 KiB 읽기 | 1,039.49 | 1,064.18 |
| 512 KiB 읽기 | 1,171.13 | 1,253.08 |
| 1 MiB 읽기 | 1,462.63 | 1,754.45 |
| 조회 중 NTFS 복사 | 1,106.49 | 1,126.87 |

복사 중 목록 조회의 실행별 p95 중앙값은 2.884 ms에서 2.898 ms로, 파일 열기와 4 KiB 읽기는 7.328 ms에서 8.726 ms로 늘었다. 복사 속도 범위는 변경 전 1,062.45~1,237.72 MiB/s, 변경 후 1,095.40~1,165.84 MiB/s였다. 호스트에서 다른 작업이 진행됐고 디스크 캐시를 비우지 않아 시간 차이를 드라이버 변경만으로 설명할 수 없다.

Hyper-V가 집계한 F2FS 시험 VHD 읽기 횟수는 순차 읽기 세 번에 14,305회에서 12,787회로, 복사와 조회 세 번에 44,097회에서 32,850회로 줄었다. 복사 중 목록 조회와 파일 열기를 한 쌍으로 센 표본은 변경 전 342개, 변경 후 337개였다. 변경 후 두 파일의 32개 구간을 스레드 1개와 8개로 읽어 4 GiB 경계 및 EOF를 확인했다. 모든 복사본의 SHA-256이 일치했다. 두 빌드 모두 VHD 쓰기는 0건이었고 연결 직후의 오류 카운터 3은 증가하지 않았다. 분리 후 GPT, 파티션, 푸터와 VHD 전체 SHA-256도 원본과 일치했다.

## 외부 노드의 홀 한 개와 디렉터리 열거 · 2026년 12월 23일

기존 `sample`의 `folder\large.bin`은 13 MiB이고 4 KiB 데이터 블록 3,328개를 쓴다. [시험 디스크 생성기](random_layout.py)는 첫 간접 노드 아래에서 논리 블록 3,000번을 비우고, SIT와 체크포인트의 유효 블록 수, inode의 블록 수와 연속 구간 정보를 갱신한다. 데이터 블록 3,327개에 주소 노드 4개와 inode를 더한 값은 3,332다. 이전 빌드 `f949478`의 파서는 이 파일의 할당 구간을 정확히 반환했지만 희소 속성은 표시하지 않았다.

Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. [희소 파일 시험](Test-GuestSparse.ps1)을 두 번 실행해 디렉터리 목록과 파일 조회 양쪽에서 희소 속성을 확인했다. 길이는 13,631,488바이트, 데이터 사용량은 13,627,392바이트였다. 첫 할당 구간은 0에서 12,288,000바이트, 두 번째는 12,292,096에서 1,339,392바이트였다. 전체 파일의 SHA-256이 일치했고, 0을 저장한 `zeroes.bin`은 일반 파일로 표시됐다.

`--lookup` 볼륨의 `many` 폴더를 게스트에서 두 번 열거했다. 매번 8,196개가 반환됐고 희소 속성이 붙은 항목은 없었다. [호스트 파서 시험](test_inode_batch.py)에서는 변경 전후 모두 같은 목록을 개별 조회로 8,736회, 일괄 조회로 490회의 읽기 호출에 처리했다. 두 VHD는 쓰기 0건이었고 오류 카운터는 연결 직후의 3에서 늘지 않았다. 분리 후 각 사본의 GPT, 파티션, 푸터와 전체 SHA-256을 원본과 대조했다.

호스트에서 아래 명령으로 VHD를 만든다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --external-hole --output-dir .lab/external/disks
uv run --no-project -- python -I native/tests/New-TestDisk.py --lookup --output-dir .lab/external/disks
```

[INF 시험 절차](#inf-시험-재현)에 따라 드라이버를 시작하고 두 VHD의 사본을 연결한다. 게스트의 같은 폴더에 `Test-GuestMount.ps1`, `Test-GuestSparse.ps1`, `Test-GuestLookup.ps1`을 두고 관리자 PowerShell에서 실제 VM ID와 드라이브 문자를 지정한다.

```powershell
.\Test-GuestSparse.ps1 -VMId $vmId -Letter R -ExternalHole
.\Test-GuestLookup.ps1 -VMId $vmId -Letter T
1..2 | ForEach-Object {
    $files = ([IO.DirectoryInfo]'T:\many').GetFiles()
    if ($files.Count -ne 8196 -or ($files | Where-Object { $_.Attributes -band [IO.FileAttributes]::SparseFile })) {
        throw 'Unexpected listing'
    }
}
```

사본을 분리한 뒤 각 생성 명령에 `--verify-copy`와 사본 경로를 추가해 검사한다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 `f2fswin.sys`의 SHA-256은 `54c51577907e7f440c2545a7140c15cc3bebc7fba58faca3e7323366412d5c1d`다.

## 희소 파일의 할당 구간 조회와 NTFS 복사 · 2026년 12월 23일

Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. [게스트 시험](Test-GuestSparse.ps1)으로 일반 볼륨과 복구 볼륨에서 희소 속성, `GetCompressedFileSizeW` 사용량과 `FSCTL_QUERY_ALLOCATED_RANGES` 결과를 대조했다. 표의 구간은 바이트 단위로 시작 위치와 길이를 나타낸다.

| 파일 | 파일 길이 | 첫 구간 | 마지막 구간 | 데이터 블록 사용량 |
| --- | ---: | --- | --- | ---: |
| `sparse.bin` | 5,368,709,274 | 0 + 4,096 | 5,368,709,120 + 154 | 8 KiB |
| 복구된 `large.bin` | 9,421,209,609 | 16,793,600 + 4,096 | 9,421,209,600 + 9 | 8 KiB |
| 복구된 `fresh.bin` | 9,626,009,609 | 12,697,600 + 4,096 | 9,626,009,600 + 9 | 8 KiB |

세 파일 모두 16바이트 출력 버퍼에서 첫 구간과 `ERROR_MORE_DATA`를 받았다. 첫 구간이 끝난 위치부터 다시 조회해 마지막 구간을 받았다. 홀 내부, EOF, 길이 0, 블록 경계에 맞지 않는 요청과 잘못된 입력도 확인했다.

`CopyFile2`에 `COPY_FILE_ENABLE_SPARSE_COPY`를 지정해 `sparse.bin`을 게스트 NTFS에 복사했다. 복사본은 두 번 모두 길이가 같고 희소 속성을 유지했다. 첫 구간은 65,536바이트였고 마지막 구간은 원본과 같았다. 두 구간의 파일 내용을 모두 대조했다. 복사 직후에는 사용량이 일시적으로 0으로 나온 적이 있어 내용 대조 후 최대 3초간 재조회한다. 최종 사용량은 두 번 모두 128 KiB였다.

호스트에서 다음 명령으로 시험 디스크를 만든다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --output-dir .lab/sparse/disks
uv run --no-project -- python -I native/tests/New-TestDisk.py --replay --output-dir .lab/sparse/disks
```

[INF 시험 절차](#inf-시험-재현)로 드라이버를 시작하고 두 VHD의 사본을 연결한다. `Test-GuestMount.ps1`과 `Test-GuestSparse.ps1`을 같은 폴더에 둔다. 게스트의 `%ProgramFiles%\F2FSwinLab`이 위치한 NTFS 볼륨에 6 GiB 이상 여유 공간을 확보한다. 게스트 관리자 PowerShell에서 실제 VM ID와 드라이브 문자를 사용한다.

```powershell
.\Test-GuestSparse.ps1 -VMId $vmId -Letter R
.\Test-GuestSparse.ps1 -VMId $vmId -Letter W -Replay
```

두 사본의 쓰기는 0건이었고 각 오류 카운터는 연결 직후의 3에서 늘지 않았다. 분리 후 위 생성 명령에 `--verify-copy`와 각 사본의 경로를 추가해 GPT, 파티션, 푸터와 VHD 전체 해시가 시험 전과 일치함을 확인했다.

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 `f2fswin.sys`의 SHA-256은 `22e8926b7872373dbb532ca6d489b194543f9de2c205be85c252fd97c608826e`다.

## 압축 파일 메모리 매핑과 fs-verity 오류 전달 · 2026년 12월 22일

`d17eefe`를 SDK·WDK 10.0.28000.3231로 빌드했다. Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. [게스트 시험](Test-GuestMapped.ps1)은 디스크와 파티션 GUID를 확인한 뒤 파일별로 [x64 시험 프로그램](mapped.c)을 실행한다. 프로그램은 읽기 전용 뷰를 만들고 파일과 매핑 핸들을 모두 닫은 뒤 처음으로 뷰를 읽는다. 마지막 페이지부터 첫 페이지까지 역순으로 복사하고 파일 순서대로 SHA-256을 계산해 Linux 원본과 대조했다.

| 시험 이미지 | 블록 크기 | 대상 | 결과 |
| --- | ---: | --- | --- |
| `--clusters` | 4 KiB | LZ4, LZ4HC, Zstd, 혼합 구간과 13 MiB 파일 포함 | 15개 일치 |
| `--lzo` | 4 KiB | LZO, LZO-RLE, 연속된 0 압축 포함 | 5개 일치 |
| `--combined` | 16 KiB | 다섯 압축 방식 모두에 fs-verity 적용 | 5개 일치 |
| `--combined-corrupt` | 16 KiB | 변조한 `lz4.cmp`와 정상 `lzo.cmp` | 손상 파일 읽기 거부, 대조 파일 해시 일치 |

정상 파일 25개에서 쓰기 열기는 Win32 오류 19로 거부됐다. 읽기 핸들로 `PAGE_READWRITE` 매핑 생성과 읽기 전용 매핑에서 `FILE_MAP_WRITE` 뷰 생성을 시도한 결과는 모두 오류 5였다. 원본을 변경하는 쓰기 요청은 보내지 않았다. 64 KiB보다 큰 17개 파일은 두 번째 뷰로 끝부분을 대조했다. 마지막 4 KiB 페이지가 일부만 채워진 파일 10개는 EOF 뒤부터 해당 페이지 끝까지 0이었다. 매핑을 해제하고 다시 연 25개 파일 모두 EOF에서 0바이트를 반환했다.

[손상 사본 생성기](New-TestDisk.py)는 `lz4.cmp`의 첫 리터럴 한 바이트를 바꾸고 압축 데이터 CRC를 다시 계산한다. Merkle 트리와 루트 해시는 유지한다. 뷰의 첫 바이트에서 `EXCEPTION_IN_PAGE_ERROR`(`0xc0000006`)가 발생했다. [예외 레코드](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-exception_record)의 접근 종류와 주소가 해당 읽기와 일치했고, 원인 상태는 `STATUS_CRC_ERROR`(`0xc000003f`)였다. 다시 연 파일의 `ReadFile`도 `ERROR_CRC`로 실패했고 전송량은 0바이트였다. [파서 시험](test_combined.py)에서는 같은 변조로 1바이트부터 64 KiB까지 첫 블록에서 검증에 실패한 요청의 출력 버퍼가 그대로 유지됐다.

`Test-GuestWide.ps1 -Combined`의 일반 읽기에서도 파일 11개의 크기와 해시, 79개 범위 및 EOF 검사가 통과했다. 네 VHD 모두 쓰기 0건이었으며 연결 직후 3이던 각 오류 카운터는 증가하지 않았다. 분리한 사본의 GPT, 파티션, 푸터와 VHD 전체 해시가 각각 시험 전과 일치했다.

호스트에서 다음 명령으로 준비한다.

```powershell
pwsh -NoProfile -File native/tests/Build-Mapped.ps1
foreach ($layout in 'clusters','lzo','combined','combined-corrupt') {
    uv run --no-project -- python -I native/tests/New-TestDisk.py "--$layout" --output-dir .lab/mapped/disks
}
```

[INF 시험 절차](#inf-시험-재현)로 게스트에서 드라이버를 시작한다. `.lab/native_tests/mapped.exe`, `native/tests`의 `Test-GuestMount.ps1` 및 `Test-GuestMapped.ps1`, `tests/fixtures`의 `cluster-7.3.8-expected.json`, `lzo-7.3.8.txt`, `wide-7.3.8.txt`를 게스트의 같은 폴더에 둔다. 처음 세 VHD의 사본을 연결하고 관리자 PowerShell에서 실제 드라이브 문자를 지정한다.

```powershell
.\Test-GuestMapped.ps1 -VMId $vmId -Layout Clusters -Letter N
.\Test-GuestMapped.ps1 -VMId $vmId -Layout Lzo -Letter U
.\Test-GuestMapped.ps1 -VMId $vmId -Layout Combined -Letter T
```

`combined-7.3.8.vhd`와 `combined-corrupt.vhd`는 F2FS UUID가 같다. 정상 사본을 분리한 뒤 손상 사본을 연결해서 `.\Test-GuestMapped.ps1 -VMId $vmId -Layout CombinedCorrupt -Letter S`를 실행한다. 분리 후 각 생성 명령에 `--verify-copy`와 사본의 경로를 추가해 대조한다.

서명 전 `f2fswin.sys`의 SHA-256은 `59ecc1edd212e0442d62bbc22baf6676e35581b3552b836efdc6d9b98ceb860e`다.

## 압축 파일의 순차 읽기와 두 구간 교차 읽기 · 2026년 12월 22일

Windows 11 x64 게스트에서 `c52fb0a`와 수정본을 차례로 시험했다. 두 빌드 모두 SDK·WDK 10.0.28000.3231을 사용했고 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. [게스트 시험](Test-GuestCodec.ps1)은 Linux 7.3.8에서 만든 파일의 SHA-256을 먼저 확인한다. 매회 같은 볼륨의 다른 압축 파일을 읽어 직전 압축 해제 결과를 교체하고, 대상 파일을 처음부터 64 KiB씩 읽은 뒤 고정된 난수열로 선택한 4 KiB 정렬 위치 32개를 읽는다. 위치 이동과 읽기만 재고 반환된 모든 바이트와 파일 끝을 확인한다.

아래 값은 세 차례 실행의 중앙값이다. 순차 속도는 압축 해제 후의 바이트 수로 계산했다. 임의 읽기 시간은 한 회에 걸린 시간을 32로 나눈 평균을 회차별로 구했다.

| 파일 | 순차 읽기 MiB/s (기존 → 수정) | 배율 | 4 KiB 읽기 µs/건 (기존 → 수정) |
| --- | ---: | ---: | ---: |
| `lz4-8.cmp` | 31.12 → 280.64 | 9.02배 | 22,439.0 → 134.0 |
| `zstd-8.cmp` | 50.09 → 334.00 | 6.67배 | 20,223.6 → 138.0 |
| `lzo-8.cmp` | 188.75 → 1,167.82 | 6.19배 | 5.7 → 5.3 |
| `lzorle-8.cmp` | 91.34 → 531.10 | 5.81배 | 1,825.8 → 21.6 |

혼합 파일 세 개는 1 MiB 압축 구간, 1 MiB 일반 구간, 1 MiB 압축 구간, 803바이트 꼬리로 구성된다. 임의 읽기는 첫 번째와 세 번째 구간을 번갈아 방문한다. 수정본에서는 첫 요청 뒤 나머지 31건이 두 구간의 캐시를 재사용했다. LZO 파일은 1 MiB 구간 하나만 있어 두 빌드 모두 순차 읽기 결과를 그대로 사용했다. 수정본의 LZO 순차 속도는 421.07~1,314.92 MiB/s로 편차가 컸다. 이 짧은 반복 시험은 호스트 부하와 캐시에 민감하며 대용량 복사나 여러 구간에 흩어진 요청의 성능을 예측하기 어렵다.

[파서 시험](test_codec_reads.py)에서 꼬리와 메타데이터를 제외한 순차 데이터 읽기 호출은 표 순서대로 556 → 28회, 552 → 27회, 38 → 2회, 279 → 18회였다. 4 KiB 요청 32건에 필요한 압축 입력 읽기 호출은 4,800 → 8회, 4,736 → 8회, 0 → 0회, 368 → 1회였다. 물리적으로 떨어진 압축 블록, 전송 한도, 취소와 재시도, 메모리 부족, 잘못된 소유권과 재탑재도 검사했다.

게스트 시험 스크립트 실행 전후의 VHD 읽기 횟수 차이는 LZ4·Zstd 디스크에서 34,403 → 337회, LZO·LZO-RLE 디스크에서 2,449 → 106회였다. 여기에는 해시 확인과 캐시 교체용 읽기가 포함된다. 수정본으로 [LZ4·Zstd 시험](Test-GuestLz4.ps1)과 [LZO 시험](Test-GuestLzo.ps1)도 실행해 파일 22개와 위치 118곳을 확인했다. 두 빌드 모두 쓰기 열기는 Win32 오류 19로 거부됐고 VHD 쓰기는 0회였다. 연결 직후 각 디스크에서 3이던 오류 카운터는 증가하지 않았다. 분리한 두 사본의 GPT, 파티션, 푸터와 VHD 전체 SHA-256이 각 원본과 일치했다.

호스트에서 아래 명령으로 파서와 두 VHD를 준비한다. 이전 빌드와 비교할 때는 `test_codec_reads.py`에 이전 DLL 경로와 `--compare`를 전달한다.

```powershell
$dir = '.lab/codec/disks'
pwsh -NoProfile -File native/tests/Run-CoreTests.ps1
uv run --no-project -- python -I native/tests/New-TestDisk.py --output-dir $dir --clusters
uv run --no-project -- python -I native/tests/New-TestDisk.py --output-dir $dir --lzo
```

[INF 시험 절차](#inf-시험-재현)로 드라이버를 시작하고 `cluster-7.3.8.vhd`와 `lzo-7.3.8.vhd`의 별도 사본을 VM에 연결한다. 게스트에서 `Test-GuestMount.ps1`과 `Test-GuestCodec.ps1`을 같은 폴더에 둔다. 관리자 PowerShell에서 실제 드라이브 문자를 지정해 `.\Test-GuestCodec.ps1 -VMId $vmId -ClusterLetter N -LzoLetter U`를 실행한다. 분리 후 각 생성 명령에 `--verify-copy`와 사본 경로를 추가해 검사한다.

서명 전 `f2fswin.sys`의 SHA-256은 기존 빌드 `df533fc9b30e1467d4d706da98953f6f16efb179c6804e8c1aea837aac9d5d9a`, 수정본 `b149a4fccb056f00bebe01f2d97e215cc3533102b9307f66d3cebd704ff10481`이다.

## 연속 구간과 단편화 구간의 임의 읽기 · 2026년 12월 22일

Windows 11 x64 게스트에서 `94a5eed`와 수정본을 차례로 시험했다. SDK·WDK 10.0.28000.3231과 `f2fswin.sys` 전용 Driver Verifier 표준 검사를 사용했다. `sample.img`의 `folder\large.bin`은 13 MiB다. 파일에서 4 MiB부터 12 MiB 직전까지는 물리적으로 연속이다. [단편화 사본](random_layout.py)은 같은 8 MiB를 4 KiB씩 네 세그먼트에 번갈아 배치하고, 노드 주소와 소유권 요약을 갱신한 뒤 기존 연속 구간 정보를 지웠다. WSL에서 사본의 `fsck.f2fs --dry-run -f`가 종료 코드 0을 반환했다.

[게스트 시험](Test-GuestRandom.ps1)은 두 파일의 SHA-256을 먼저 확인한다. 각 크기별로 고정된 난수열에서 뽑은 4 KiB 정렬 위치 256개를 순서대로 세 번 읽는다. 한 스레드가 한 번에 한 건씩 요청한다. 위치 이동과 읽기만 재고 반환된 모든 바이트를 확인한다. 아래 값은 세 차례 실행에서 얻은 IOPS와 p95 지연 시간 각각의 중앙값이다.

| 배치 | 요청 | IOPS (기존 → 수정) | 배율 | p95 (µs, 기존 → 수정) |
| --- | ---: | ---: | ---: | ---: |
| 연속 | 4 KiB | 2,283.1 → 6,673.4 | 2.92배 | 1,150.2 → 250.2 |
| 연속 | 8 KiB | 1,879.4 → 6,240.4 | 3.32배 | 1,914.2 → 208.8 |
| 연속 | 16 KiB | 1,889.7 → 5,385.2 | 2.85배 | 1,227.4 → 289.8 |
| 연속 | 32 KiB | 1,910.9 → 4,861.6 | 2.54배 | 1,198.7 → 280.3 |
| 연속 | 64 KiB | 1,895.8 → 3,827.6 | 2.02배 | 1,117.6 → 407.9 |
| 단편화 | 4 KiB | 2,924.9 → 5,125.1 | 1.75배 | 848.4 → 368.8 |
| 단편화 | 8 KiB | 1,659.5 → 3,281.1 | 1.98배 | 1,246.9 → 607.1 |
| 단편화 | 16 KiB | 822.6 → 1,256.7 | 1.53배 | 2,892.1 → 1,711.3 |
| 단편화 | 32 KiB | 340.7 → 772.4 | 2.27배 | 6,216.1 → 2,399.7 |
| 단편화 | 64 KiB | 167.6 → 395.6 | 2.36배 | 10,940.0 → 4,521.1 |

탑재 직후 VHD 카운터를 뺀 읽기 횟수는 파일 해시 확인까지 포함해 연속 구간 시험에서 9,378 → 3,902회, 단편화 시험에서 53,268 → 25,910회였다. 두 빌드 모두 쓰기는 0회였고 연결 직후 3이던 오류 카운터는 증가하지 않았다. 분리한 사본의 GPT, 파티션, 푸터와 VHD 전체 해시가 각 원본과 일치했다. 이 시험은 네 세그먼트를 반복해서 읽으며 호스트 캐시와 부하의 영향을 받는다. 더 넓게 분산된 파일에서는 캐시 교체가 잦아질 수 있다.

[파서 시험](test_random.py)은 요청 크기마다 새로 마운트한다. 단편화 구간의 64 KiB 요청 256건에서 노드 읽기는 167 → 4회, 요약표 읽기는 4,030 → 4회였다. 데이터 읽기는 두 빌드 모두 4,096회다. 물리적으로 떨어진 블록을 각각 읽는 비용은 남아 있다. 연속 구간의 같은 요청은 노드 167 → 4회, 요약표 207 → 4회, 데이터 256회였다.

호스트에서 아래 명령으로 파서와 두 VHD를 준비한다. 이전 빌드를 비교할 때만 `test_random.py`에 `--compare`를 추가해 캐시 횟수 검사를 생략한다.

```powershell
$dir = '.lab/random/disks'
pwsh -NoProfile -File native/tests/Run-CoreTests.ps1
uv run --no-project -- python -I native/tests/New-TestDisk.py --output-dir $dir --sample
uv run --no-project -- python -I native/tests/New-TestDisk.py --output-dir $dir --fragmented
```

`sample.vhd`와 `fragmented.vhd`의 별도 사본을 VM에 연결한다. [INF 시험 절차](#inf-시험-재현)로 드라이버를 시작하고 게스트에서 `Test-GuestMount.ps1`과 `Test-GuestRandom.ps1`을 같은 폴더에 둔다. 관리자 PowerShell에서 `.\Test-GuestRandom.ps1 -VMId $vmId`를 실행한다. 기본 드라이브 문자는 각각 T와 U다. 분리 후 호스트에서 각 생성 명령에 `--verify-copy`와 해당 사본의 경로를 추가해 검사한다.

서명 전 `f2fswin.sys`의 SHA-256은 기존 빌드 `c535a734b9d9a038ee8543f0085fe1f30dc1d2c03185513f834bb59bab7d1394`, 수정본 `df533fc9b30e1467d4d706da98953f6f16efb179c6804e8c1aea837aac9d5d9a`다.

## 연속된 읽기 요청 사이의 노드 매핑 재사용 · 2026년 12월 22일

Windows 11 x64 게스트에서 `850ca75`와 수정본을 차례로 시험했다. SDK·WDK 10.0.28000.3231로 빌드하고 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. 빌드마다 같은 고정 VHD를 다시 연결했다. [Sequential](Test-GuestBulk.ps1)은 `bulk.bin`에서 4 GiB 직전의 128 MiB를 아래 순서로 읽는다. 각 1 MiB를 다 읽으면 타이머를 멈추고 SHA-256을 대조한다. 세 번 실행했으며 단위는 MiB/s다.

| 요청 크기 | 기존 3회 | 수정 후 3회 | 중앙값 변화 | 배율 |
| ---: | ---: | ---: | ---: | ---: |
| 64 KiB | 70.22 / 51.59 / 60.21 | 375.67 / 240.97 / 302.62 | 60.21 → 302.62 | 5.03배 |
| 128 KiB | 133.48 / 116.88 / 115.81 | 382.44 / 439.48 / 343.92 | 116.88 → 382.44 | 3.27배 |
| 256 KiB | 222.50 / 189.49 / 208.90 | 709.25 / 703.85 / 552.81 | 208.90 → 703.85 | 3.37배 |
| 512 KiB | 352.48 / 365.81 / 353.36 | 778.27 / 714.91 / 938.06 | 353.36 → 778.27 | 2.20배 |
| 1 MiB | 714.02 / 624.48 / 540.58 | 989.35 / 1,162.05 / 1,206.11 | 624.48 → 1,162.05 | 1.86배 |

탑재 직후 누계를 뺀 세 차례 시험의 VHD 읽기는 71,925회에서 14,381회로 줄었다. 읽기량은 2,259,529,728바이트에서 2,023,829,504바이트로 줄었다. 차이는 정확히 4 KiB 읽기 57,544회에 해당한다. 두 빌드 모두 쓰기는 0회였고, 연결 직후 3이던 VHD 오류 카운터는 증가하지 않았다. 같은 구간을 반복해서 읽었으므로 호스트 캐시와 다른 작업의 영향을 받는다. 실제 디스크의 지속 전송률로 해석하기 어렵다.

[파서 시험](test_bulk.py)의 `--profile`은 요청 크기마다 볼륨을 새로 열고 같은 구간에서 콜백 횟수를 센다. 전체 데이터 128 MiB가 다중 블록 콜백으로 전달됐는지 확인한 뒤, 단일 블록 요청을 디스크 주소별로 구분했다.

| 요청 크기 | 데이터 읽기 (공통) | 기존 NAT | 기존 SIT | 기존 메타데이터 합계 | 수정 후 메타데이터 합계 |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 64 KiB | 2,048 | 4,095 | 5,869 | 10,065 | 160 |
| 128 KiB | 1,024 | 2,047 | 2,962 | 5,110 | 160 |
| 256 KiB | 512 | 1,023 | 1,508 | 2,632 | 160 |
| 512 KiB | 256 | 511 | 781 | 1,393 | 160 |
| 1 MiB | 128 | 255 | 418 | 774 | 160 |

수정 후에는 요청 크기와 관계없이 노드 주소표(NAT) 1회, 세그먼트 정보표(SIT) 58회, 노드 37회, 소유권 요약(SSA) 64회였다. 노드와 SSA 읽기 횟수는 기존과 같다. `--batch-kib 1024`로 파일 전체를 읽으면 `bulk.bin`의 하위 읽기가 23,794회에서 9,202회로 줄었다. 두 빌드에서 4,097개 구간과 전체 파일의 해시가 일치했다.

게스트에서 두 빌드 모두 쓰기 거부, 마지막 12,345바이트와 EOF를 확인했다. 수정본은 `-Phase Concurrent -Workers 8 -ReadsPerWorker 4`로 두 파일의 32개 구간을 단일 스레드와 8개 스레드에서 확인했다. 이 중 8개가 4 GiB 경계를 넘었다. 빌드별로 분리한 VHD의 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치했다.

서명 전 `f2fswin.sys`의 SHA-256은 기존 빌드 `31271dec593f33fba82170e5fc10e9155fa6016189fc86b91cdfc8fbcac7dc6d`, 수정본 `c535a734b9d9a038ee8543f0085fe1f30dc1d2c03185513f834bb59bab7d1394`다. [대용량 시험 재현](#대용량-시험-재현)에서 호스트와 게스트의 실행 명령을 확인할 수 있다.

## 목록에서 얻은 블록 주소로 8 KiB 파일 복사 · 2026년 12월 22일

Windows 11 x64 게스트에서 같은 `F2FS-SMALL` 고정 VHD를 빌드별로 다시 연결했다. SDK·WDK 10.0.28000.3231과 `f2fswin.sys` 전용 Driver Verifier 표준 검사를 사용했다. 첫 목록 조회가 끝난 뒤 8,192바이트 파일 1,024개를 NTFS로 세 번 복사했다. 시간은 각 복사 구간만, VHD 카운터는 목록 재조회와 결과 검사를 포함한 세 차례 실행의 합계다.

| 빌드 | 각 복사 시간 (ms) | 중앙값 (ms) | VHD 읽기 횟수 | VHD 읽기 바이트 |
| --- | --- | ---: | ---: | ---: |
| `09972d9` | 1,146.64 / 1,152.39 / 1,100.69 | 1,146.64 | 6,338 | 38,543,360 |
| 첫 네 블록 주소 재사용 | 1,076.93 / 970.53 / 982.34 | 982.34 | 3,266 | 25,960,448 |

두 빌드 모두 첫 목록 조회 직후 VHD 읽기 누계는 11,194회였다. 이후 읽기 요청이 3,072회, 읽기량이 12 MiB 줄었다. 파일 하나당 4 KiB inode 한 번에 해당한다. 복사 시간 중앙값은 14.3% 줄었다. 호스트 부하를 통제하지 않았고 빌드당 세 번 측정했다. 모든 복사본의 이름·길이·SHA-256이 일치했다. 수정본에서 네 가지 크기 전체를 추가로 한 번 복사했을 때 4,096개 검사를 모두 통과했고 4.055초가 걸렸다.

Verifier의 페이징 풀 최대 사용량은 3,683,616바이트에서 3,794,064바이트로 늘었다. 비페이징 풀 최대 사용량은 372,848바이트로 같았다. VHD 분리 후 두 풀의 잔여 할당은 0이었다. 두 빌드 모두 VHD 쓰기는 0회였고 연결 직후 3이던 오류 수는 증가하지 않았다. 매번 분리 후 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치했다.

아래 작은 파일 복사 시험과 같은 디스크와 Linux 해시 목록을 준비한다. 게스트에서 첫 명령이 끝난 뒤와 반복문이 끝난 뒤에 호스트의 해당 VHD 읽기 누계를 기록한다.

```powershell
.\Test-GuestInlineTrace.ps1 -VMId $vmId -Letter T -Phase List
foreach ($round in 1..3) {
    .\Test-GuestSmallCopy.ps1 -VMId $vmId -Letter T -BlockFilesOnly -Rounds 1
}
```

서명 전 `f2fswin.sys`의 SHA-256은 기존 빌드 `a5a01c001f25dfffabf219298310529f8019ade04c35012f406f6d1972a077e9`, 수정본 `31271dec593f33fba82170e5fc10e9155fa6016189fc86b91cdfc8fbcac7dc6d`다.

## 인라인 파일의 일반 읽기와 페이징 읽기 · 2026년 12월 22일

Windows 11 x64 게스트에서 `F2FS-SMALL`의 파일 4,096개를 열거했다. 이 중 번호 0~255에서 8,192바이트 파일을 제외한 192개를 같은 순서로 읽었다. 각 방법으로 얻은 데이터는 Linux의 SHA-256과 모두 일치했다. SDK·WDK 10.0.28000.3231을 사용했고 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

| 수정 후 실행 순서 | 일반 읽기 중 캐시 적중 | 페이징 요청 | 열기·정보 조회 중 하위 읽기 | 데이터 요청 중 하위 읽기 | Hyper-V VHD 읽기 증가량 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `File.Copy` | 192/192 | 0 | 3 | 0 | 3 |
| `File.ReadAllBytes` | 192/192 | 192 | 0 | 192 | 192 |
| `FileStream.ReadAsync` | 192/192 | 192 | 0 | 192 | 192 |
| `File.Copy` 반복 | 192/192 | 0 | 0 | 0 | 0 |

수정 전에는 세 방식 모두 일반 읽기 191건이 적중했다. `ReadAllBytes`의 첫 번째 열기 ID에서 일반 읽기가 파서로 넘어갔다. 첫 파일은 `item-0000.bin`이었다. 첫 항목만 요청하고 이어서 나머지를 열거하는 회귀 시험에서 같은 누락을 재현했다. 이제 큰 디렉터리에서 한 항목만 조회할 때도 이미 검증한 inode의 인라인 내용과 빈 EA 여부를 보관한다. 이웃 inode는 추가로 읽지 않는다.

수정 전 첫 복사의 하위 읽기는 열기 3회와 정보 조회 1회였다. `ReadAllBytes`에서는 별도 페이징 요청 192건이 하위 읽기 191회를 발생시켰다. 수정 후 두 단계의 하위 읽기 합계는 195회로 같았다. **일반 읽기의 캐시 적중률만으로 전체 디스크 요청 수를 예측할 수 없다.**

수정 후 일반 읽기의 IRP 플래그는 복사 `0x60100`, 동기 읽기 `0x60900`, 비동기 읽기 `0x62900`이었다. 두 읽기 방식에서 추가로 관찰한 `0x60043` 3건과 `0x60403` 189건은 모두 `IRP_PAGING_IO`와 `IRP_NOCACHE`가 설정되어 있었다. 드라이버는 이 요청을 인라인 캐시로 처리하지 않는다. 비동기 스트림에서 `SequentialScan`을 켜고 끄고 다시 켰을 때도 매번 페이징 요청이 192건이었다. 이 기록으로 페이징 요청을 최초로 발생시킨 구성 요소까지 식별할 수는 없다.

별도로 수정본에서 전체 4,096개를 NTFS로 한 번 복사했다. 목록을 이미 조회한 상태에서 복사에 3.934초가 걸렸고 이름·길이·SHA-256이 모두 일치했다. 두 빌드 모두 VHD 쓰기가 없었고 연결 직후 3이던 오류 수가 증가하지 않았다. 분리 후 Verifier의 페이징·비페이징 풀 잔여 할당은 0이었고 GPT, 파티션, 푸터와 전체 VHD SHA-256이 원본과 일치했다.

아래 4,096개 파일 복사 시험과 같은 게스트 준비 절차를 따른다. [Test-GuestInlineTrace.ps1](Test-GuestInlineTrace.ps1), `Test-GuestMount.ps1`, `small.sha256`을 한 폴더에 놓고 관리자 Windows PowerShell에서 실행한다.

```powershell
foreach ($phase in 'List','Copy','Read','Stream','Copy','Sequential','Stream','Sequential') {
    .\Test-GuestInlineTrace.ps1 -VMId $vmId -Letter T -Phase $phase
}
```

ETW 공급자 `{5e875281-c3cc-48eb-9e98-dae83edafa6d}`의 키워드 2, 수준 4를 사용한다. `F2I` 뒤에 마운트 ID, 열기 ID, 요청 PID, 동작, IRP 플래그, 파일 객체 플래그, IRQL, 하위 읽기 수, NTSTATUS를 기록한다. 플래그와 상태는 16진수다. 파일 이름·내용·포인터는 기록하지 않는다. 스크립트는 시험 프로세스의 열기 ID로 요청을 연결한다. `LowerReads`는 각 동작 중 드라이버가 저장 장치에 보낸 읽기 횟수다. Hyper-V 카운터는 해당 VHD의 다른 요청도 포함한다.

서명 전 `f2fswin.sys`의 SHA-256은 추적만 추가한 빌드 `0aec7144a08934c158e7a62625f384e1edf5fbf9de96834b5d2eeadca96bd88b`, 수정본 `a5a01c001f25dfffabf219298310529f8019ade04c35012f406f6d1972a077e9`다.

## 목록에서 읽은 인라인 파일 재사용 · 2026년 12월 22일

아래 4,096개 파일 복사 시험을 같은 VHD의 새 복사본과 같은 Driver Verifier 설정으로 반복했다. 64, 512, 2,048바이트 파일 3,072개는 내용 전체가 inode에 있다. 8,192바이트 파일 1,024개는 별도 블록에 있다. 각 행의 VHD 읽기 수치는 드라이브 문자 연결과 첫 목록 조회, 복사 3회를 모두 포함한다.

| 빌드와 마운트 | 첫 목록 (ms) | 복사 1·2·3회 (ms) | VHD 읽기 요청 | 읽은 바이트 |
| --- | ---: | ---: | ---: | ---: |
| `438ec1a` 1 | 1,635.41 | 5,145.01 / 4,360.86 / 4,299.06 | 26,568 | 122,548,224 |
| `438ec1a` 2 | 1,593.51 | 4,274.69 / 4,661.39 / 4,461.99 | 26,568 | 122,548,224 |
| 묶음 읽기만 재사용한 중간 빌드 | 1,461.44 | 4,302.58 / 4,331.41 / 4,469.18 | 25,500 | 118,173,696 |
| 개별 읽기 포함 1 | 1,308.00 | 3,812.94 / 3,666.34 / 3,530.24 | 17,355 | 84,811,776 |
| 개별 읽기 포함 2 | 1,794.07 | 3,866.33 / 4,025.54 / 4,230.31 | 17,355 | 84,811,776 |

이전 빌드와 최종 빌드의 복사 시간 중앙값은 각각 6회 기준 4.411초와 3.840초였다. 호스트 부하를 통제하지 않았고 기존 빌드는 직전 시험 결과를 사용했다. 첫 목록 조회는 두 마운트에서 서로 다른 방향으로 변했다.

미리 읽은 이웃을 사용하지 않으면 드라이버가 묶음 읽기를 제한한다. 최종 빌드는 제한이 걸려도 목록에 필요한 inode에서 인라인 데이터를 복사한다. 비어 있다고 검증된 확장 속성 영역도 다시 읽지 않는다. Verifier의 페이징 풀 최대 사용량은 722,208바이트에서 3,683,616바이트로 늘었다. 비페이징 풀 최대 사용량은 372,848바이트로 같았다. VHD 분리 후 두 풀의 할당은 모두 0이었다.

최종 빌드에서 복사한 24,576개 파일은 모두 이름, 길이, SHA-256이 일치했다. 쓰기 요청은 0회였고 연결 직후 3이었던 오류 카운터는 증가하지 않았다. 중간 빌드와 최종 빌드에 사용한 세 VHD 모두 분리 후 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치했다.

첫 마운트의 정규 측정 후 `File.ReadAllBytes`로 인라인 파일 3,072개를 읽어 SHA-256을 확인했을 때 VHD 읽기 요청이 3,081회 늘었다. 이어서 번호 0~255 중 8,192바이트 파일을 제외한 192개를 `File.Copy`로 NTFS에 복사했을 때 2회, 같은 파일을 `File.ReadAllBytes`로 읽었을 때 191회 늘었다. 두 방식 모두 SHA-256이 일치했다. 이 추가 검사 수치는 표에서 제외했다. 요청별 IRP 플래그와 캐시 사용 여부는 추적하지 않았다.

최종 `f2fswin.sys`의 서명 전 SHA-256은 `b094db589785ab51de927fe6e410adc8ff98174f04c64c6bb7ed939516dffda2`다.

## F2FS에서 NTFS로 작은 파일 4,096개 복사 · 2026년 12월 22일

Windows 11 x64 게스트에서 `b30cfff`와 상위 폴더 경로를 재사용하는 빌드를 비교했다. SDK·WDK 10.0.28000.3231을 사용했고 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. 한 번에 하나씩 같은 고정 VHD의 새 복사본을 연결했다.

[Test-GuestSmallCopy.ps1](Test-GuestSmallCopy.ps1)은 `DirectoryInfo.GetFiles`로 목록을 한 번 읽고 이름순으로 정렬한다. 파일 크기는 64, 512, 2,048, 8,192바이트 순으로 반복되며 각각 1,024개다. 한 회에 11,075,584바이트를 게스트의 NTFS로 복사한다. 복사 시간은 `File.Copy` 루프만 측정했다. 매회 파일 이름, 길이와 SHA-256을 확인하고 복사본을 지운 뒤 다음 회를 시작했다.

| 빌드와 마운트 | 첫 목록 (ms) | 복사 1·2·3회 (ms) | 복사 중앙값 (ms) | VHD 읽기 요청 | 읽은 바이트 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `b30cfff` | 1,759.38 | 6,207.59 / 5,843.15 / 5,624.87 | 5,843.15 | 52,981 | 230,735,872 |
| 경로 재사용 1 | 1,635.41 | 5,145.01 / 4,360.86 / 4,299.06 | 4,360.86 | 26,568 | 122,548,224 |
| 경로 재사용 2 | 1,593.51 | 4,274.69 / 4,661.39 / 4,461.99 | 4,461.99 | 26,568 | 122,548,224 |

VHD 열은 드라이브 문자 연결 전부터 검사 종료까지 원본 가상 디스크의 Hyper-V 카운터 증가분이다. 목록 조회와 쓰기 권한 거부 검사도 포함한다. 연결 직후 오류 카운터는 세 번 모두 3이었고 시험 중에는 증가하지 않았다. 쓰기 요청은 0회였다. 분리 후 Verifier가 보고한 페이징 풀과 비페이징 풀 할당은 매번 0이었다. 페이징 풀 최대 사용량은 721,088바이트에서 722,208바이트로 늘었다.

9회에 걸쳐 복사한 파일 36,864개의 이름, 길이와 SHA-256이 모두 일치했다. 분리 후 세 복사본의 GPT, 파티션, 푸터와 전체 SHA-256도 원본과 일치했다.

기존 빌드 3회와 변경 후 6회의 복사 시간 중앙값은 각각 5.843초와 4.411초였다. 기존 빌드부터 순서대로 실행했고 호스트 캐시는 비우지 않았다. 호스트 부하와 NTFS 파일 생성 비용이 포함된 수치다. 이 경로 최적화는 색인을 완성한 뒤 같은 폴더의 파일을 여는 경우에 적용한다.

### 재현

아래 `$runtime`과 `$tools`는 Linux 7.3.8 커널과 시험 도구 디렉터리다. Linux에서 파일을 만든 뒤 `ro,norecovery`로 다시 마운트해 해시 목록과 대조한다.

```powershell
uv run --no-sync -- python -I native/tests/make_lookup_fixture.py --small --runtime $runtime --tools $tools --workdir .lab/small-linux
uv run --no-sync -- python -I native/tests/New-TestDisk.py --small .lab/small-linux --output-dir .lab/small-disks
```

`small-7.3.8.vhd`의 복사본을 시험 VM에 연결한다. `.lab/small-linux/small.sha256`과 [Test-GuestMount.ps1](Test-GuestMount.ps1)을 복사 시험 스크립트와 같은 폴더에 둔다. 게스트에서 패키지 시험 폴더가 있고 드라이버가 실행 중일 때 `.\Test-GuestSmallCopy.ps1 -VMId $vmId -Letter T`를 실행한다. 분리 후 호스트에서 두 번째 명령에 `--verify-copy $copy`를 추가해 원본과 비교한다.

| 대상 | SHA-256 |
| --- | --- |
| 변경 전 `f2fswin.sys` (서명 전) | `4976bd25fe1494427bba4c445750c2124839cf05137962cae800cc3e832fc36c` |
| 변경 후 `f2fswin.sys` (서명 전) | `ad8824a058e22270c25856b44ab04427885b0b76d56f4fa767a9b573eb55e709` |
| 고정 VHD | `e155588c0e9cd70e3b13df9a54c2e7237baa0e6066282c084ecc25cedb739e2d` |

## 인접 inode를 묶어서 읽을 때의 첫 목록 조회 · 2026년 12월 17일

아래 24,580개 항목 시험에서 사용한 Windows 11 x64 게스트와 동일한 VHD, SDK·WDK, Driver Verifier 설정을 사용했다. [Test-GuestMany.ps1](Test-GuestMany.ps1)을 실행할 때마다 새 VHD 복사본을 연결했다. 파일 하나를 미리 연 다음 `DirectoryInfo.GetFiles`로 첫 목록 조회와 두 번의 반복 조회를 측정했다. 게스트의 마운트별 캐시는 매번 새로 만들었고 호스트의 저장장치 캐시는 비우지 않았다.

| 빌드와 마운트 | 첫 전체 조회 (ms) | 반복 조회 2회 (ms) | 전체 시험의 VHD 읽기 요청 | 읽은 바이트 |
| --- | ---: | ---: | ---: | ---: |
| `bb7b2b2` 이전 측정 | 4,897.04 | 141.54 / 162.61 | 33,858 | 138,682,368 |
| 묶음 읽기 1 | 992.62 | 176.69 / 206.95 | 7,278 | 126,836,736 |
| 묶음 읽기 2 | 844.11 | 150.25 / 149.57 | 7,278 | 126,836,736 |
| 묶음 읽기 3 | 978.49 | 197.01 / 204.71 | 7,278 | 126,836,736 |

첫 조회 중앙값은 978.49ms였다. 반복 조회 평균은 이전 152.08ms에서 180.86ms로 늘었다. 측정 중 호스트에서 다른 작업도 진행했고 이전 빌드는 한 번만 마운트해 측정했다. 두 빌드를 번갈아 실행하지 않아 반복 조회 시간 차이의 원인은 구분하기 어렵다. 묶음 읽기는 메타데이터 캐시에 없는 항목에만 적용한다. 표의 VHD 수치는 검색, 열기·읽기·닫기를 포함한 시험 전체의 카운터 증가분이다.

세 복사본에서 각각 세 차례씩 전체 목록, 와일드카드 1,000개, 파일 내용, 대소문자 충돌, 한글 이름, 없는 이름과 쓰기 거부 검사를 통과했다. 쓰기 요청은 모두 0회였고 분리 후 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치했다. 마지막 실행 직후 드라이버의 비페이징 풀 368,736바이트와 페이징 풀 4,174,656바이트는 이전 빌드와 같았다. 분리한 뒤 둘 다 0으로 돌아왔다.

[파서 시험](test_inode_batch.py)에서 개별 조회 결과와 대조하고 NAT 페이지 및 세그먼트 경계, SIT 할당 비트, 소유자, 푸터, 체크섬과 확장 속성을 검사한다. 16 KiB 시험은 기존 이미지의 저널 매핑 일곱 개를 메모리에서 NAT로 옮겨 연속 전송을 유도한다. [Windows 쿼리 시험](query_harness.c)은 미리 읽은 항목을 사용하지 않을 때의 제한, 읽기 실패 후 개별 재시도와 미디어 재검증 처리를 확인한다.

아래 재현 절차에서 만든 원본 이미지로 다음 명령을 실행하면 두 파서 인스턴스의 전체 항목, 커서, inode 메타데이터를 비교할 수 있다. 두 방식의 결과는 24,580개 모두 일치했다. Windows의 미리 읽기 제한을 적용하지 않고 유효한 inode를 모두 보관하는 이 시험에서 파서 읽기 호출은 28,636회에서 1,636회로 줄었다.

```powershell
uv run --no-sync -- python -I native/tests/test_inode_batch.py .lab/native_tests/f2core-tests.dll .lab/many-linux/many-7.3.8.img
```

서명 전 `f2fswin.sys`의 SHA-256은 `4976bd25fe1494427bba4c445750c2124839cf05137962cae800cc3e832fc36c`이다. 아래 재현 절차에서 서로 다른 복사본 세 개를 한 번에 하나씩 사용한다.

## 24,580개 항목이 있는 폴더 조회 · 2026년 12월 17일

Windows 11 x64 게스트(가상 CPU 6개)에서 `0a9c0cb`와 디렉터리 캐시를 추가한 빌드를 비교했다. SDK·WDK 10.0.28000.3231로 빌드하고 각 부팅에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. 두 빌드에 같은 고정 VHD의 새 복사본을 하나씩 연결했다.

[Test-GuestMany.ps1](Test-GuestMany.ps1)은 번호가 붙은 파일 하나를 열어 내용을 확인한 뒤 아래 순서로 세 번 측정한다. 목록 조회는 `DirectoryInfo.GetFiles`가 반환될 때까지 잰다. 이름 중복과 누락, 크기, 디렉터리 속성은 측정 후 검사한다. 파일 열기는 같은 256개 파일을 대상으로 `File.ReadAllText`와 내용 확인을 합친 시간이다. 중간에 운영체제 캐시를 비우지 않았으며 탐색기의 정렬이나 그리기 시간은 포함하지 않았다.

| 작업 | 기존 1·2·3회 (ms) | 변경 후 1·2·3회 (ms) |
| --- | ---: | ---: |
| 전체 목록 24,580개 | 6,582.15 / 6,652.31 / 6,774.25 | 4,897.04 / 141.54 / 162.61 |
| `document-21???.txt` 1,000개 | 414.76 / 426.88 / 423.02 | 123.22 / 130.42 / 120.22 |
| 원래 이름으로 열기·읽기·닫기 256개 | 1,395.37 / 406.46 / 352.19 | 826.66 / 315.98 / 327.88 |
| 대문자로 열기·읽기·닫기 256개 | 406.53 / 405.99 / 358.59 | 304.02 / 313.67 / 310.76 |

파서에서 각 항목을 열거한 직후 자식 inode를 읽으면 부모 inode를 별도 페이지에 보관하면서 블록 읽기 호출이 53,214회에서 28,634회로 줄었다. 게스트 시험 전체에서 해당 VHD의 Hyper-V 읽기 요청 증가분은 178,088회에서 33,858회로 줄었다. 쓰기 요청은 양쪽 모두 0회였다.

세 번째 실행 직후 Verifier가 집계한 드라이버의 페이징 풀 사용량은 1,564,704바이트에서 4,174,656바이트로, 비페이징 풀은 352,352바이트에서 368,736바이트로 늘었다. 새 빌드에서 VHD를 분리한 뒤 두 할당량 모두 0이었다. 한글 이름, 대소문자 충돌, 없는 파일, 쓰기 거부를 확인했다. 기존 8,196개 항목 [시험](Test-GuestLookup.ps1)에서도 하드 링크 세 개와 파일 ID를 통한 열기·읽기를 확인했다.

### 재현

Linux 7.3.8 시험용 커널과 도구가 있는 디렉터리를 각각 `$runtime`과 `$tools`로 지정한다. 새 작업 폴더에 256 MiB 이미지를 만들고 Linux에서 `ro,norecovery`로 다시 마운트해 파일 내용을 검증한다.

```powershell
uv run --no-sync -- python -I native/tests/make_lookup_fixture.py --many --runtime $runtime --tools $tools --workdir .lab/many-linux
uv run --no-sync -- python -I native/tests/New-TestDisk.py --many .lab/many-linux --output-dir .lab/many-disks
```

`many-7.3.8.vhd`의 복사본을 시험 VM에 연결한다. 게스트에서 드라이버가 실행 중일 때 `.\Test-GuestMany.ps1 -VMId $vmId -Letter T`를 실행한다. 디스크를 분리한 뒤 호스트에서 두 번째 명령에 `--verify-copy $copy`를 추가해 원본과 대조한다. 이번 시험에서는 두 복사본 모두 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치했다.

| 대상 | SHA-256 |
| --- | --- |
| 변경 전 `f2fswin.sys` (서명 전) | `39b4734219741d83f441c4252fcaf77af7f329ad887865f0b02d05ee85160dab` |
| 변경 후 `f2fswin.sys` (서명 전) | `e09d352d7a408cd34ef6a985c11281c08df0a50a2183d54927662b13ad92eedc` |
| Linux 이미지 | `c36008da81b292a02fd17b3c165077ef7a6c56b092b0b5117df6196ea0c1891a` |
| 고정 VHD | `42e432f8cb960fdafbadffeecc1d63c7910596e0263a6f94236afcea823ea205` |

## 대용량 연속 읽기의 전송 크기 · 2026년 12월 17일

Windows 11 x64 게스트(가상 CPU 6개)에서 `56e04d4`를 바탕으로 전송 크기를 비교했다. SDK·WDK 10.0.28000.3231을 사용했고 Driver Verifier 표준 검사는 각 부팅에서 `f2fswin.sys`에만 적용했다. [Browse](Test-GuestBulk.ps1)로 4,294,979,641바이트를 NTFS에 복사하는 동안 목록 조회와 별도 파일 열기·4 KiB 읽기·닫기를 반복했다. 복사 시간에 복사본 해시 검사 시간은 포함하지 않았다.

### 고정 크기 비교

계측용 빌드에서만 5 GiB 시험 파티션을 다시 마운트할 때마다 전용 버퍼 상한을 바꿨다. 크기 순서는 KiB 단위로 `128 256 512 1024`, `1024 512 256 128`, `512 128 1024 256`이었다. 각 조회 지연 값은 세 실행에서 구한 p95의 중앙값이다. 전송 횟수는 드라이버가 상한 크기로 보낸 요청만 세었다. 메타데이터와 파일 끝의 짧은 읽기는 제외했다.

| 상한 | 복사 속도 3회 (MiB/s) | 중앙값 (MiB/s) | 목록 p95 (ms) | 열기·읽기·닫기 p95 (ms) | 상한 크기 전송 횟수 |
| --- | --- | ---: | ---: | ---: | ---: |
| 128 KiB | 449.74, 378.93, 354.89 | 378.93 | 7.091 | 10.205 | 32,768 |
| 256 KiB | 501.54, 436.72, 445.12 | 445.12 | 6.980 | 11.256 | 16,384 |
| 512 KiB | 539.29, 513.40, 498.56 | 513.40 | 4.643 | 10.617 | 8,192 |
| 1 MiB | 731.36, 750.58, 480.08 | 731.36 | 2.954 | 8.845 | 4,096 |

1 MiB의 속도 편차가 가장 컸고 세 번째 실행에서는 512 KiB가 더 빨랐다. [파서 시험](test_bulk.py)에서 `--batch-kib`를 같은 네 값으로 지정하면 `bulk.bin` 전체를 1 MiB씩 읽을 때 메타데이터까지 포함한 읽기 호출은 각각 52,466회, 36,082회, 27,890회, 23,794회였다. 네 경우 모두 4 GiB 경계, EOF와 모든 조각의 SHA-256을 확인했다.

### 최종 빌드

계측 코드를 뺀 서명 전 SYS의 SHA-256은 `39b4734219741d83f441c4252fcaf77af7f329ad887865f0b02d05ee85160dab`이다. [전용 버퍼 8개 중 앞의 2개](../README.md#parallel-reads)만 필요한 만큼 최대 1 MiB로 키웠다. 버퍼가 모두 커져도 기존보다 볼륨당 최대 1.75 MiB를 더 유지한다. 공유 버퍼와 병렬 읽기 시작 기준은 128 KiB다.

```powershell
$p = @{ VMId = $vmId; Letter = 'T'; Manifest = '.\bulk.json' }
1..3 | ForEach-Object { .\Test-GuestBulk.ps1 @p -Phase Browse -PassThru }
1..3 | ForEach-Object { .\Test-GuestBulk.ps1 @p -Phase Concurrent -Workers 8 -ReadsPerWorker 64 }
.\Test-GuestBulk.ps1 @p -Phase Concurrent -Workers 16 -ReadsPerWorker 32
```

| 지표 | 측정값 3회 | 중앙값 |
| --- | --- | ---: |
| 복사 속도 (MiB/s) | 558.05, 598.36, 628.98 | 598.36 |
| 복사 중 조회 표본 수 | 212, 204, 197 | 204 |
| 목록 조회 p95 (ms) | 4.136, 3.407, 3.247 | 3.407 |
| 열기·읽기·닫기 p95 (ms) | 10.757, 10.582, 9.497 | 10.582 |
| 구간 읽기 1스레드 (MiB/s) | 399.87, 481.58, 496.72 | 481.58 |
| 구간 읽기 8스레드 합계 (MiB/s) | 1552.15, 2007.98, 1509.35 | 1552.15 |

구간 읽기는 해시 검증을 포함한다. 16스레드도 512개 구간이 모두 일치했다. 두 빌드의 복사 15회 모두 복사본 길이와 SHA-256, 별도 파일 SHA-256이 일치했다. 캐시를 비우지 않았고 두 빌드는 다른 부팅에서 실행했다. 고정 128 KiB와 최종 빌드의 복사 중앙값 차이(+57.9%)는 이 가상 디스크에서 관찰한 값이다.

[13 MiB 취소 시험](Test-GuestCancel.ps1)의 첫 두 실행에서는 24건 모두 취소 수락 없이 읽기가 끝났다. 시험 스레드가 `ReadFile`에 진입할 때부터 짧게 재시도하도록 바꾼 뒤 같은 SYS에서 12건 모두 취소가 수락되고 오류 995로 중단됐다. 전후 파일 해시가 일치했다. [파일 매핑 중 볼륨 잠금 거부와 해제 후 재연결](Test-GuestDismount.ps1)도 두 방식 모두 통과했다.

최종 빌드에서 Driver Verifier가 기록한 비페이지 풀 최대치는 두 시험 볼륨을 포함해 6,505,332바이트였다. 대용량 디스크 분리 뒤 352,448바이트, 두 디스크 모두 분리한 뒤 0건·0바이트였다. 풀 할당 실패는 0건으로 메모리 부족 시의 동작은 이번 VM 시험에서 관찰하지 못했다. 세 VHD 사본 모두 Hyper-V 오류 카운터는 연결 직후와 분리 직전 3으로 같았고 쓰기는 0바이트였다. 분리 후 GPT, 파티션, 푸터와 VHD 전체 SHA-256이 원본과 일치했다.

별도 사용자 모드 시험에서 `volume.c`의 슬롯 확보·확장·해제 코드를 가져와 풀 할당과 장치 읽기를 모의 처리했다. 초기 할당 두 단계와 256·512·1024 KiB 확장에서 각각 할당 실패를 유도했다. 초기 실패 시 미사용 슬롯에 할당이 남지 않았고, 확장 실패 시 이전 크기로 읽은 뒤 확장을 재시도할 수 있었다. 슬롯 8개를 모두 반환하고 해제한 뒤 남은 모의 할당은 0건이었다.

시험 중 게스트 시스템 이벤트 41·1001·6008은 0건이었다. 시험 후 패키지와 인증서·키를 제거하고 보안 부팅 복원, 시험 서명과 Verifier 대상 해제를 확인했다.

## 대용량 파일 병렬 읽기 · 2026년 12월 16일

Windows 11 x64 게스트(가상 CPU 6개)에서 `d604472`와 [병렬 읽기](../README.md#parallel-reads) 적용 빌드를 비교했다. 두 빌드 모두 `f2fswin.sys`에만 한 부팅 동안 Driver Verifier 표준 검사를 적용했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 각각 `2d90fb084a114e02da3dc7d918ebff480f987a05464ae36cd24ac0c9d9ec06a2`와 `de835f5ca3a1cfc543ca0714c88abb3f459fc8cbdb60195b94b28ff333802b02`다.

[New-BulkDisk.py](New-BulkDisk.py)로 만든 5 GiB F2FS 파티션의 별도 사본을 각 빌드에 연결했다. [Test-GuestBulk.ps1](Test-GuestBulk.ps1)로 아래 순서대로 실행했다. `Browse`는 4,294,979,641바이트의 `bulk.bin`을 NTFS로 복사하면서 루트 파일 목록을 얻고 `sidecar.bin`을 열어 처음 4 KiB를 읽고 닫는다. 각 쌍을 측정한 뒤 20ms 동안 쉰다. 복사본 생성 전과 복사 종료에 걸친 표본은 제외했다. 지연 시간은 파일 API 호출 기준이며 탐색기의 화면 갱신 시간은 포함하지 않는다.

```powershell
$p = @{ VMId = $vmId; Letter = 'T'; Manifest = '.\bulk.json' }
.\Test-GuestBulk.ps1 @p -Phase Browse
1..3 | ForEach-Object { .\Test-GuestBulk.ps1 @p -Phase Concurrent -Workers 8 -ReadsPerWorker 64 }
1..2 | ForEach-Object { .\Test-GuestBulk.ps1 @p -Phase Browse }
```

| 지표 | 적용 전 3회 | 적용 후 3회 | 중앙값 변화 |
| --- | --- | --- | --- |
| 복사 중 조회 표본 수 | 157, 147, 154 | 351, 372, 357 | 154 → 357 |
| 목록 조회 p95 (ms) | 28.676, 22.857, 31.987 | 3.665, 4.618, 4.492 | 28.676 → 4.492 |
| 열기·읽기·닫기 p95 (ms) | 51.320, 43.741, 56.941 | 10.661, 12.455, 10.856 | 51.320 → 10.856 |
| 조회 중 NTFS 복사 (MiB/s) | 312.68, 380.57, 322.69 | 342.68, 311.89, 334.16 | 322.69 → 334.16 |
| 구간 읽기 1스레드 (MiB/s) | 271.84, 315.04, 302.69 | 264.46, 285.84, 294.28 | 302.69 → 285.84 |
| 구간 읽기 8스레드 합계 (MiB/s) | 346.00, 342.54, 320.69 | 1545.62, 1734.11, 1528.27 | 342.54 → 1545.62 |

각 복사본의 길이와 전체 SHA-256이 일치했다. 구간 시험은 스레드 수에 관계없이 같은 512개 구간(총 536,969,672바이트)을 읽고 SHA-256과 4 GiB 경계 및 EOF를 확인한다. 이 수치에는 해시 검증 시간과 가상 디스크 캐시의 영향이 포함된다. 목록 조회의 단일 최댓값은 적용 전 47.797ms, 적용 후 78.108ms였다. 적용 후에만 추가로 세 번 반복한 1스레드 결과는 315.10, 323.85, 314.32 MiB/s였다. 단일 읽기 속도 변화는 일관되지 않았다. `-Workers 16 -ReadsPerWorker 32`에서도 512개 구간이 일치했다.

별도의 `--sample` 사본 두 개에서 [13 MiB 읽기 취소](Test-GuestCancel.ps1)가 각각 12회 모두 성공했다. [매핑된 파일이 있는 볼륨](Test-GuestDismount.ps1)의 잠금은 거부됐고 매핑 해제 후 명시적 잠금 해제와 핸들 닫기 두 방식으로 분리·재연결해 해시를 확인했다. 대용량 사본은 마지막에 `bulk.bin`을 8 MiB씩 읽는 동안 Hyper-V에서 분리했다. 752 MiB까지 읽은 후 장치가 없다는 오류로 끝났고 서비스는 계속 실행됐다.

Hyper-V 누적 오류는 적용 전 대용량 사본에서 3으로 유지됐다. 적용 후 대용량 사본과 첫 `--sample` 사본에서는 각각 3에서 4로 증가했다. 대용량 사본은 분리 시험 전에 이미 4였다. 새 `--sample` 사본에서는 취소와 분리·재연결을 반복해도 3으로 유지됐다. 증가 원인은 확인하지 못했다. 네 사본 모두 기록량은 0바이트였고 분리 후 GPT, 파티션, 푸터와 VHD 전체 SHA-256이 원본과 일치했다.

게스트 시스템 이벤트 41·1001·6008은 시험 중 0건이었다. `disk` 이벤트 157 네 건은 사본을 분리한 시각과 일치했다. 시험 전부터 부팅 시 `volmgr` 이벤트 46(크래시 덤프 초기화 실패)이 기록됐고 게스트에서 `Win32_PageFileUsage` 조회 결과가 비어 있었다. 덤프 설정은 변경하지 않았다. 시험 후 드라이버·패키지·시험 인증서와 키를 제거하고 보안 부팅 복원, 시험 서명 및 Verifier 대상 해제를 확인했다.

## Linux GPT 파티션을 탐색기에서 열기 · 2026년 12월 16일

아래 inode 체크섬 시험과 동일한 `f2fswin.sys`로 Windows 11 x64 게스트에서 시험했다. Driver Verifier 표준 검사는 이 드라이버에만 한 부팅 동안 적용했다.

```powershell
uv run --no-sync -- python -I native/tests/New-LinuxGptDisk.py --output-dir .lab/gpt
```

[생성기](New-LinuxGptDisk.py)는 WSL의 Ubuntu-26.04에서 `sfdisk`로 일반 파일에 GPT를 작성하고 `mkfs.ext4`로 만든 대조군과 Linux 7.3.8 F2FS 이미지를 넣는다. `sfdisk --verify`와 `blkid -p`로 확인한 뒤 고정 VHD 푸터를 붙인다. 두 파티션 모두 Linux filesystem data 형식이며 GPT 속성은 0이다.

| 파티션 | 시작 | 크기 | 결과 |
| --- | --- | --- | --- |
| ext4 | 1 MiB | 16 MiB | Win32 오류 1005로 거부, 문자 할당 없음 |
| F2FS | 17 MiB | 128 MiB | `F2FS-MODERN (T:)`으로 탐색기에서 열림 |

원본을 보관하고 사본만 VM에 연결했다. 두 파티션 모두 `Get-Partition`에서 숨김으로 나타났고 `Get-Volume`에는 대응하는 볼륨이 없었다. [연결 도구](../F2FSwinDrive.ps1)와 [C# 소스](../F2FSwinDrive.cs), [게스트 시험](Test-GuestLinuxGpt.ps1), [파일 검사](Test-GuestRead.ps1), [해시 목록](../../tests/fixtures/linux-7.3.8-expected.json)을 게스트의 같은 폴더에 두고 다음 명령을 실행했다.

```powershell
.\Test-GuestLinuxGpt.ps1 -VMId $VMId -Letter T
.\F2FSwinDrive.ps1 -PartitionId 48864cf5-2ce5-4073-a408-e67a41fec9a7 -Letter T
```

일반 권한과 관리자 권한의 PowerShell에서 자동 시험을 통과했다. 파일 7개의 크기와 전체 SHA-256, 희소 파일의 시작·4 GiB 경계·5 GiB 이후 끝부분, NTFS로 복사한 `tiny.txt`의 SHA-256이 일치했다. 쓰기용 열기는 오류 19로 거부됐다. 이미 쓰는 문자는 유지됐고 작업 중 예외가 발생해도 새로 연결한 문자가 해제됐다.

관리자 세션에서 연결한 문자는 일반 탐색기에서 열리지 않았다. 일반 PowerShell에서 연결해 탐색기의 `한글 폴더\한글 파일.txt` 항목을 확인했다. 첫 사본에서는 탐색기 창을 닫은 뒤 문자 연결을 유지한 채 디스크를 분리했다. 도구가 장치 제거를 감지하고 `T:`를 해제했다. 두 번째 사본에서는 Enter로 해제한 뒤 분리했다.

첫 사본은 초기 장치 경로 조사도 포함했다. Hyper-V 가상 저장 장치의 누적 오류가 연결 직후 3에서 분리 직전 4로 증가한 원인은 확인하지 못했다. 새 사본에서는 연결 직후, 자동 시험 후, 탐색기 루트와 한글 폴더를 각각 연 뒤, 정상 해제 후 모두 3이었다. 두 사본에서 쓰기 횟수와 기록량은 모두 0이었다. 분리 후 아래 검사로 양쪽 GPT, 파티션, 푸터와 VHD 전체 SHA-256이 원본과 일치함을 확인했다.

```powershell
uv run --no-sync -- python -I native/tests/New-LinuxGptDisk.py --output-dir .lab/gpt --verify-copy $DetachedCopy
```

시험 중 게스트 시스템 이벤트 41·1001·6008은 0건이었다. 재부팅 후 서비스·패키지·시험 인증서와 키가 제거되고 보안 부팅이 켜진 상태에서 시험 서명과 Verifier 대상이 남지 않았음을 확인했다.

## inode 체크섬이 없는 볼륨의 복구 · 2026년 12월 16일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `2d90fb084a114e02da3dc7d918ebff480f987a05464ae36cd24ac0c9d9ec06a2`이다. Windows 11 x64 게스트에서 `f2fswin.sys`에만 한 번의 부팅 동안 Driver Verifier 표준 검사를 적용했다.

[Linux 7.3.8 표본](../../tests/fixtures/noic-7.3.8.txt)은 기본 형식과 확장 속성이 있는 형식 모두 체크포인트 CRC를 사용한다. [코어 시험](test_noic_replay.py)은 체크포인트와 네 개의 로그 레코드 사이에서 읽기를 중단한 결과, 손상된 메타데이터 및 마운트 이후의 변경을 확인한다. [게스트 시험](Test-GuestNoInodeCrc.ps1)은 [New-TestDisk.py](New-TestDisk.py)로 만든 다음 네 디스크의 사본에서 `-VMId $VMId -Letter T`로 실행했다.

| 옵션 | 드라이브 | 결과 |
| --- | --- | --- |
| `--noic4` | T | 4 KiB 기본 형식에서 파일 3개 크기와 전체 SHA-256 일치, 쓰기용 열기 오류 19 |
| `--noic16` | U | 16 KiB 확장 형식에서 파일 3개 크기와 전체 SHA-256 일치, 쓰기용 열기 오류 19 |
| `--noic-conflict` | V | `grow.bin`의 inode 세대 번호가 달라 두 차례 모두 마운트 오류 1393 |
| `--replay` | W | 체크섬이 있는 기존 표본에서 파일 크기 7개, 전체 해시 5개, 희소 구간 8개 일치 |

`dir`로 T와 U의 파일 목록을 확인했다. V는 `fsutil`과 `dir`에서도 디스크 구조 손상으로 표시됐다. 4개 디스크 각각에서 누적 오류 수는 연결 직후와 분리 직전 모두 3이었고, 쓰기 횟수와 기록량은 0이었다. 분리 후 `--verify-copy`에서 GPT·파티션·푸터와 VHD 전체 해시가 원본과 일치했다. 게스트 시스템 이벤트 41·1001·6008은 시험 중 0건이었다. 재부팅 후 서비스·패키지·시험 인증서와 키가 제거되고 보안 부팅이 켜진 상태에서 시험 서명과 Verifier 대상이 남지 않았음을 확인했다.

## 외부 확장 속성 복구 · 2026년 12월 16일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `5e661b19207e9f1272843ccb62124e08f02d3a9a44a420c35b4f297f645f0363`이다. Windows 11 x64 게스트에서 한 번의 부팅 동안 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

[Linux 7.3.8 강제 종료 표본](../../tests/fixtures/ea-7.3.8.txt)에는 파일별 fsync 기록이 총 19개 있다. [코어 시험](test_ea_replay.py)에서는 체크포인트의 파일 7개와 복구 후 파일 8개의 본문과 속성을 대조했다. 두 블록 크기에서 각각 로그를 중간에 끊을 수 있는 18개 지점을 검사했다. 새 인라인 값에 예전 외부 노드의 뒷부분이 붙을 수 있는 경우에는 마운트를 거부했다.

[New-TestDisk.py](New-TestDisk.py)로 아래 VHD를 만든 뒤 게스트에 사본을 연결하고 [Test-GuestEaReplay.ps1](Test-GuestEaReplay.ps1)을 `-VMId $VMId -Letter T`로 실행했다.

| 옵션 | 드라이브 | 결과 |
| --- | --- | --- |
| `--ea4` | T | 4 KiB 블록, 파일 8개와 EA 14개 일치 |
| `--ea16` | U | 16 KiB 블록, 파일 8개와 EA 14개 일치 |
| `--ea-conflict` | V | 외부 노드의 소유 inode가 달라 두 번 모두 오류 1393으로 마운트 거부 |
| `--replay` | W | 기존 표본의 파일 크기 7개, 전체 해시 5개, 희소 구간 8개 일치 |

T와 U에서 [Windows EA 조회](Test-GuestXattr.ps1)로 `USER.NOTE`와 `USER.SPAN`을 확인했다. 3,072바이트 값을 갱신하거나 삭제한 경우, 17바이트로 줄인 경우, 삭제 후 재생성한 경우를 구별했다. 파일마다 NTFS 임시 폴더로 복사해 본문과 남아 있는 EA의 값을 대조했다. `FILE_WRITE_EA`와 본문 쓰기용 열기가 거부됐다. V는 `fsutil`과 `dir`에서도 디스크 구조 손상으로 표시됐다.

각 디스크의 누적 오류 수는 연결 직후와 분리 직전에 3으로 같았고 기록량은 0바이트였다. `--verify-copy`로 분리한 사본 4개의 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치함을 확인했다. 시스템 이벤트 41·1001·6008은 0건이었다. 드라이버와 시험 인증서를 제거하고 보안 부팅 복원, 시험 서명 해제와 Verifier 대상 해제를 확인했다.

## Casefold 디렉터리의 이름 복구 · 2026년 12월 16일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `10f6689dc952fa4f481cca1ea31d45183e2ba54b79e95e87bad47c429a157fc6`이다. Windows 11 x64 게스트에서 한 번의 부팅 동안 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

[Linux 7.3.8에서 강제 종료한 두 이미지](../../tests/fixtures/fold-7.3.8.txt)에는 인라인 `+F` 디렉터리, 여러 블록에 걸친 `+F` 디렉터리와 일반 디렉터리가 있다. [코어 시험](test_fold_replay.py)에서 체크포인트의 파일 516개와 복구 후 파일 523개의 원래 이름과 내용을 모두 대조했다.

[게스트 시험](Test-GuestFold.ps1)에는 [New-TestDisk.py](New-TestDisk.py)로 만든 VHD 사본 4개를 사용했다.

| 옵션 | 드라이브 | 결과 |
| --- | --- | --- |
| `--fold4` | T | 4 KiB 블록, 파일명 523개와 대체 표기 8쌍의 파일 ID·내용 일치 |
| `--fold16` | U | 16 KiB 블록, 파일명 523개와 대체 표기 8쌍의 파일 ID·내용 일치 |
| `--fold-conflict` | V | 체크포인트와 로그의 이름이 같은 키로 변환돼 두 번 모두 오류 50으로 마운트 거부 |
| `--replay` | W | 기존 표본의 파일 크기 7개, 전체 해시 5개, 희소 구간 8개 일치 |

T와 U에서 `Straße.txt`와 `STRASSE.TXT`, 완성형과 자모로 쓴 한글, 악센트 조합을 바꾼 이름이 각각 같은 파일로 열렸다. 일반 디렉터리에서는 `Base.txt`와 `base.txt`의 ID와 내용이 달랐다. 같은 TEA 해시를 가진 두 쌍도 구별했다. 쓰기용 열기는 오류 19로 거부됐다. V에서 `fsutil`과 `dir`도 지원하지 않는 요청이라고 보고했다.

디스크마다 연결 직후와 분리 직전의 누적 오류 수는 3으로 같았고 기록량은 0바이트였다. 분리 후 `--verify-copy`에서 사본 4개의 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치했다. 시스템 이벤트 41·1001·6008은 0건이었다. 드라이버와 시험 인증서를 제거하고 보안 부팅 복원, 시험 서명 해제와 Verifier 대상 해제를 확인했다.

## 큰 디렉터리의 이름 복구 · 2026년 12월 16일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `e0050b8a70b513091615e62cb685a276cc1da038ac9369f722dfcafa05ab59b4`이다. Windows 11 x64 게스트에서 한 번의 부팅 동안 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

[Linux 7.3.8 표본](../../tests/fixtures/dirs-7.3.8.txt)의 `many` 디렉터리는 체크포인트 당시 파일이 10,002개였다. 이후 기존 파일 하나를 삭제하고 같은 이름으로 다시 만들고, 새 파일 세 개를 추가했다. Linux에서 각 파일을 fsync한 뒤 마운트를 해제하지 않고 재시작했다. 두 블록 크기 모두 Linux와 [코어 시험](test_dirs.py)에서 체크포인트와 복구 후의 모든 파일 이름과 내용을 확인했다.

[New-TestDisk.py](New-TestDisk.py)로 만든 VHD 네 개의 복사본을 연결하고 게스트에서 `.\Test-GuestDirs.ps1 -VMId $VMId -Letter T`를 실행했다. 분리 후 새 복사본으로 한 번 더 실행했다.

| 생성 옵션 | 드라이브 | 결과 |
| --- | --- | --- |
| `--dirs4` | T | 4 KiB 블록, 디렉터리 논리 크기 2,045블록, 이름 10,005개 일치 |
| `--dirs16` | U | 16 KiB 블록, 디렉터리 논리 크기 509블록, 이름 10,005개 일치 |
| `--dirs-conflict` | V | 기존 항목에 새 inode 번호를 넣은 사본에서 마운트 거부 |
| `--replay` | W | 기존 표본의 파일 크기 7개, 전체 해시 5개, 희소 구간 8개 일치 |

정상 표본마다 디렉터리를 두 번 열거하고 원래 표기 69건과 대소문자를 바꾼 표기 2건의 파일 내용을 대조했다. 같은 TEA 해시를 가진 두 쌍이 모두 구분됐고 쓰기용 열기는 오류 19로 거부됐다. 코어 시험에서는 복구 중 할당된 디렉터리 데이터 블록을 각각 한 번씩만 읽었다. 두 번째 게스트 시험에서 T와 U의 연결 직후부터 분리 직전까지 읽기 요청은 각각 106,565회와 43,970회였다. 이 값은 파일 열기, 목록 조회와 게스트의 다른 요청을 모두 포함한다.

첫 V 사본의 최초 볼륨 조회는 Win32 오류 87로 중단됐다. 같은 사본의 `fsutil`과 재검사 두 번은 오류 1393을 반환했고 W 시험은 별도로 통과했다. 새 사본에서 전체 시험을 다시 실행했을 때는 V 조회가 두 번 모두 1393이었고 새 PowerShell 프로세스 두 개에서 추가로 조회한 네 번도 1393이었다. 최초 오류 87의 원인은 확인하지 못했다.

디스크별 누적 오류 수는 두 차례 모두 연결 직후와 분리 직전에 3이었다. 기록량은 0바이트였으며 분리한 사본 8개 모두 `--verify-copy`로 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치함을 확인했다. 시험 중 확인한 시스템 이벤트 41·1001·6008은 0건이었다. 드라이버와 테스트 인증서를 제거하고 보안 부팅 복원, 테스트 서명 해제와 Verifier 대상 해제를 확인했다.

## 14개 세그먼트에 걸친 복구 데이터 · 2026년 12월 15일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `0ffaed0478b31d7018750250b2482db4a734a6f47b1399093d6922f661e9cc86`이다. Windows 11 x64 게스트에서 한 번의 부팅 동안 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

[Linux 7.3.8 표본](../../tests/fixtures/claims-7.3.8.txt)에서는 체크포인트 이후 `bulk.bin`과 `tail.bin`에 새 블록 6,147개가 기록됐다. [New-TestDisk.py](New-TestDisk.py)로 생성한 VHD의 복사본을 연결하고 게스트에서 `.\Test-GuestClaims.ps1 -VMId $VMId -Letter T`를 실행했다.

| 생성 옵션 | 드라이브 | 결과 |
| --- | --- | --- |
| `--claims4` | T | 4 KiB 블록, `bulk.bin` 25,169,920바이트, 쓰기 열기 오류 19 |
| `--claims16` | U | 16 KiB 블록, `bulk.bin` 100,679,680바이트, 쓰기 열기 오류 19 |
| `--claims-conflict` | V | `bulk.bin`의 마지막 블록이 첫 블록과 겹치는 사본을 두 번 모두 오류 1393으로 거부 |
| `--replay` | W | 기존 표본의 파일 크기 7개, 전체 해시 5개, 희소 구간 8개 일치 |

T와 U에서 각각 디렉터리를 두 번 열거하고 `bulk.bin`의 세그먼트 경계 12곳에 걸쳐 읽었다. 게스트 임시 폴더에 복사한 파일 6개의 크기와 SHA-256은 별도 사본을 복구한 Linux 결과와 일치했다. V에서는 `fsutil`과 `dir`도 디스크 손상을 보고했다.

디스크별 누적 오류 수는 연결 직후와 분리 직전에 3이었고 기록량은 0바이트였다. 분리 후 `--verify-copy`로 사본 네 개의 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치함을 확인했다. 시험 중 게스트 시스템 이벤트 41·1001·6008은 0건이었다. 패키지와 인증서를 제거하고 보안 부팅 복원, 테스트 서명 해제와 Verifier 대상 해제를 확인했다.

[사용자 모드 시험](test_claims.py)에서 4 KiB와 16 KiB 표본은 각각 9개와 5개 구간으로 묶였다. 합성 표본에서는 262,144번째 구간의 실제 데이터를 읽었고, 구간이 262,145개일 때 마운트가 거부됐다. 이 한도는 정렬용 인덱스를 포함해 한 번에 최대 4 MiB를 할당하도록 정했다.

## 세 세그먼트에 걸친 fsync 기록 1,052개 · 2026년 12월 15일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `cc361ad16e6dfdcffe4f221feec5ac7b145419e32c54ac8aaaea293d96dd7ee8`이다. Windows 11 x64 게스트 한 번의 부팅 동안 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

[New-TestDisk.py](New-TestDisk.py)로 아래 VHD 네 개를 생성했다. 복사본을 연결하고 게스트에서 `.\Test-GuestFsync.ps1 -VMId $VMId -Letter T`를 실행했다. 분리 후 새 복사본 네 개로 같은 시험을 반복했다.

| 생성 옵션 | 드라이브 | 결과 |
| --- | --- | --- |
| `--fsync4` | T | 4 KiB 블록, 파일 3개 크기와 SHA-256 일치, 쓰기 열기 오류 19 |
| `--fsync16` | U | 16 KiB 블록, 인라인 파일 3개 크기와 SHA-256 일치, 쓰기 열기 오류 19 |
| `--fsync-bad` | V | 1,052번째 inode의 체크섬을 손상시킨 사본에서 읽기 거부 |
| `--replay` | W | 기존 표본의 파일 크기 7개, 전체 해시 5개, 희소 구간 8개 일치 |

[Linux 7.3.8 리셋 표본](../../tests/fixtures/fsync-7.3.8.txt) 두 개에서 `first.bin`은 1,049번째, `second.bin`은 1,050번째 갱신 내용과 일치했다. `added.bin`은 1,051번째 기록의 이름과 1,052번째 기록의 내용으로 나타났다. 디렉터리를 두 번 열거하고 각 파일을 게스트의 임시 폴더로 복사한 뒤 Linux 복구 결과와 비교했다.

첫 손상 사본의 최초 볼륨 조회는 예상 밖의 Win32 오류 87로 시험이 중단됐다. 같은 사본을 재검사한 두 번과 추가 조회 여섯 번은 모두 오류 1393이었다. 새 사본에서도 두 번 모두 1393이었고 `fsutil`과 `dir`도 디스크 손상을 보고했다. 최초 오류 87의 원인은 확인하지 못했다.

두 차례 모두 디스크별 누적 오류 수는 연결 직후와 분리 직전에 3이었고 기록량은 0바이트였다. 분리한 사본 8개 모두 `--verify-copy`로 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치함을 확인했다. 게스트 시스템 이벤트 41·1001·6008은 시험 중 0건이었다. 패키지와 인증서를 제거하고 보안 부팅 복원, 테스트 서명 해제와 Verifier 대상 해제를 확인했다.

[사용자 모드 시험](test_fsync.py)에서는 합성 로그의 65,535번째 기록이 소유한 데이터 블록을 읽고, 65,536개에서 마운트가 거부되는지 확인했다. 기존 768개와 769개는 모두 복구된다. 긴 로그의 중간 단절, 메모리 부족, 매체 재검증 시 기록 비교와 읽기 오류 후 재시도도 시험했다.

## 여러 블록에 걸친 고아 inode 목록 · 2026년 12월 15일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `f64cad7ddc17ed1350ac47ca92cc5f4777da244623ebafba68091c70310274fb`이다. Windows 11 x64 게스트에서 `f2fswin.sys`에만 한 번의 부팅 동안 Driver Verifier 표준 검사를 적용했다.

[New-TestDisk.py](New-TestDisk.py)로 네 VHD를 만들고 복사본을 연결한 뒤 게스트에서 `.\Test-GuestOrphans.ps1 -VMId $VMId -Letter T`를 실행했다.

| 생성 옵션 | 드라이브 | 결과 |
| --- | --- | --- |
| `--orphans4` | T | 4 KiB 블록 3개에 있던 고아 inode 2,041개 모두 열기 거부 |
| `--orphans16` | U | 16 KiB 블록 2개에 있던 고아 inode 4,093개 모두 열기 거부 |
| `--orphans-conflict` | V | 마지막 번호를 첫 번호로 바꾼 사본의 마운트 2회 모두 Win32 오류 1393 |
| `--recovery` | W | 기존 단일 블록 표본의 파일 4개 해시와 희소 구간 경계 일치 |

[Linux 7.3.8 리셋 표본](../../tests/fixtures/orphans-7.3.8.txt) 두 개에서 `OpenFileById`는 고아 inode마다 Win32 오류 2를 반환했다. 각 볼륨의 정상 파일 두 개는 ID로 열렸고, 디렉터리를 두 번 열거한 결과도 같았다. 체크포인트에 있던 `keep.txt`와 이후 fsync로 추가한 `added.txt`를 게스트 임시 폴더로 복사해 Linux 복구 결과와 크기와 SHA-256을 대조했다. 정상 볼륨 세 개 모두 쓰기용 열기가 거부됐다.

네 VHD의 기록량은 0바이트였고 디스크별 누적 오류 수는 연결 직후와 분리 직전 모두 3이었다. 분리 후 `--verify-copy`로 GPT, 파티션, 푸터와 전체 SHA-256이 원본과 일치함을 확인했다. 게스트 시스템 이벤트 41·1001·6008은 시험 중 0건이었다. 패키지와 시험 인증서를 제거한 뒤 보안 부팅 복원, 테스트 서명 해제와 Verifier 대상 해제를 확인했다.

목록 순서 변경, 마지막 블록이 가득 찬 경우, 메모리 부족과 읽기 오류 후의 재시도는 [사용자 모드 시험](test_orphans.py)에서 다룬다.

## SSA 없는 16 KiB 읽기 전용 이미지 · 2026년 12월 15일

[Linux 7.3.8 ARM64에서 확인한 두 이미지](../../tests/fixtures/readonly16-7.3.8.txt)와 기존 [4 KiB 이미지](../../tests/fixtures/readonly-7.3.8.txt)를 Windows 11 x64 게스트에서 읽었다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `3c83e06a5e2f4437ce7cc25e877b96e370842e9a9a07d414e2ac09cc0c3cb10c`이다. 한 부팅 동안 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

[New-TestDisk.py](New-TestDisk.py)로 아래 VHD를 생성하고 각 복사본을 연결했다. 게스트에서 [Test-GuestReadonly.ps1](Test-GuestReadonly.ps1)에 `-VMId $VMId`와 표의 인수를 전달했다.

| 생성 옵션 | 게스트 인수 | 결과 |
| --- | --- | --- |
| `--readonly16` | `-Letter T -Readonly16 Plain` | 파일 4개 해시 일치, 경계·EOF 읽기 15건 통과 |
| `--readonly16-packed` | `-Letter U -Readonly16 Packed` | 파일 4개 해시 일치, 경계·EOF 읽기 15건 통과 |
| `--readonly16-conflict` | `-Letter V -Readonly16 Conflict` | 마운트 시도 2회 모두 Win32 오류 1393 |
| `--readonly-layout` | `-Letter W` | 파일 4개 해시 일치, 경계·EOF 읽기 9건 통과 |

정상 볼륨 세 개에서 `bulk.bin`을 NTFS로 복사한 뒤 해시를 대조했다. 쓰기용 열기는 모두 Win32 오류 19로 거부됐다. 16 KiB 표본의 `bulk.bin`은 67,109,001바이트다. 세그먼트 경계 8곳과 inode에서 직접 노드로 넘어가는 논리 블록 3,945를 확인했다. 손상 표본은 직접 노드의 첫 데이터 주소를 7,021에서 3,076으로 바꿔 inode의 첫 주소와 중복시켰다.

네 VHD 모두 Hyper-V 쓰기량이 0바이트였고 디스크별 누적 오류 수는 연결 직후와 분리 직전에 각각 3이었다. 분리 후 `--verify-copy`로 GPT, 파티션, VHD 푸터와 전체 SHA-256이 원본과 일치함을 확인했다. 게스트 시스템 이벤트 41·1001·6008은 시험 중 0건이었다. 패키지와 시험 인증서를 제거하고 보안 부팅을 복원한 뒤 테스트 서명과 Verifier 대상이 해제됐음을 확인했다.

게스트의 16 KiB 표본은 각각 256 MiB다. main 영역 288 GiB와 한 세그먼트 초과 시의 동작은 [사용자 모드 파서 시험](test_readonly16.py)에서 가상 용량과 빈 SIT 항목으로 확인했다.

## 512n·512e·4Kn과 두 가지 F2FS 블록 크기 · 2026년 12월 15일

[Linux 7.3.8에서 읽은 표본](../../tests/fixtures/sectors-7.3.8.txt)을 Windows 11 x64 게스트에서 대조했다. 512n과 512e는 같은 파티션 내용을 사용했다. 4Kn은 포맷할 때부터 논리 섹터가 4,096바이트였다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `cdfc5e9211e05e7403584336b7b8787b56ca44689f07671a431657bbc7b87f65`이다.

| 가상 디스크 | 논리 섹터 | 물리 섹터 | 4 KiB 블록당 섹터 수 | 16 KiB 블록당 섹터 수 |
| --- | ---: | ---: | ---: | ---: |
| 512n | 512 | 512 | 8 | 32 |
| 512e | 512 | 4,096 | 8 | 32 |
| 4Kn | 4,096 | 4,096 | 1 | 4 |

1. [New-SectorDisks.py](New-SectorDisks.py)에 `--qemu`로 qemu-img 디렉터리, `--output-dir`로 빈 출력 디렉터리를 지정했다. 생성기는 논리 섹터 크기에 맞게 GPT 두 사본을 만들고 VHDX 변환 결과를 원본과 대조한 뒤 VHDX 섹터 정보를 설정한다. 호스트에서 `Test-VHD`와 `Get-VHD`로 여섯 파일을 확인하고 복사본만 연결했다.
2. 게스트에서 `f2fswin.sys`에만 한 부팅 동안 Driver Verifier 표준 검사를 적용했다. [Test-GuestSectors.ps1](Test-GuestSectors.ps1)을 `-VMId $VMId -Letter T`로 실행했다. 첫 빌드는 장치 객체의 초기 섹터 크기와 조회값이 다르면 마운트를 거부해 4Kn에서 실패했다. 저장장치 조회에 성공하면 그 값을 사용하도록 바꾸고 같은 디스크로 다시 시험했다.
3. 여섯 볼륨 모두 `Get-Disk`와 파일 핸들의 `FileStorageInfo`가 일치했다. 원자성·성능·파일시스템 유효 물리 섹터는 표의 물리 섹터와 같았고 정렬 오프셋은 모두 0이었다. `GetDiskFreeSpaceW`로 확인한 할당 단위는 F2FS 블록 크기와 같았다.
4. `probe.bin`에서 512바이트, 4 KiB, 16 KiB, 128 KiB 경계와 파일 끝을 읽었다. `FILE_FLAG_NO_BUFFERING`으로 논리 섹터에 맞춘 읽기도 검사했다. 262,281바이트 파일과 게스트에 복사한 파일의 SHA-256이 모두 Linux 결과와 일치했다. 쓰기용 열기는 6건 모두 Win32 오류 19로 거부됐다.

각 VHDX의 Hyper-V 쓰기량은 0바이트였다. 누적 오류 수는 연결 직후와 분리 직전 모두 디스크당 3이었다. 분리 후 여섯 VHDX 전체의 SHA-256이 각각 원본과 일치했다. 시험 시간대의 게스트 시스템 이벤트 41·1001·6008은 0건이었다. 패키지와 인증서를 제거한 뒤 보안 부팅이 켜지고 테스트 서명과 Verifier 대상이 해제됐음을 확인했다. 실제 물리 디스크와 장시간 부하 시험은 이 결과에 포함하지 않았다.

## 320 GiB 볼륨의 NAT 비트맵 경계 · 2026년 12월 15일

[Linux 7.3.8 표본](../../tests/fixtures/nat-7.3.8.txt)에서 체크포인트 첫 블록의 마지막 비트는 첫 번째 NAT 사본을, 추가 블록의 첫 비트는 두 번째 사본을 선택한다. NAT 저널에는 루트만 있다. SDK·WDK 10.0.28000.3231로 만든 [8855c18](https://github.com/backryun/F2FSwin/commit/8855c1894f1732917daf1dcaee29cbbd01fba975abd1e3eeb620b0492724ed86)의 드라이버를 그대로 시험했다. 서명 전 SYS의 SHA-256은 `42ccc7b98832b16c1f23ab05958c6d62ce8d9cd4264ab598e3877dccf6a8294f`이다.

호스트에서 [New-NatDisk.py](New-NatDisk.py)에 `--qemu`로 qemu-img가 있는 디렉터리, `--output`으로 새 VHDX 경로를 지정한다. 생성기는 GPT 양쪽과 데이터가 있는 구간을 기록하고 읽어 대조한다. `Test-VHD`를 통과한 파일의 복사본을 Windows 11 x64 게스트에 연결했다. `f2fswin.sys`에만 한 부팅 동안 Driver Verifier 표준 검사를 적용하고 [Test-GuestNat.ps1](Test-GuestNat.ps1)을 `-VMId $VMId -Letter T`로 실행했다.

| 파일 | Windows 파일 ID와 Linux inode | 크기 | SHA-256 |
| --- | ---: | ---: | --- |
| `before.bin` | 14,195,999 | 8,193바이트 | 일치 |
| `after.bin` | 14,196,000 | 8,293바이트 | 일치 |

504개 파일을 열거했다. `after.bin`을 쓰기용으로 열면 Win32 오류 19가 반환됐다. 읽기 전용 GPT 파티션에서 측정한 Hyper-V 기록량은 0바이트였고, 누적 오류 수는 연결 직후와 분리 직전 모두 3이었다. 28 MiB 동적 VHDX 전체의 SHA-256은 두 시점 모두 `a09338d28a3ee1b1acd94a0d88865c77306392deaa7f16e23e3eb0f136233195`였다. 시험 중 시스템 이벤트 41·1001·6008은 없었다. 패키지와 인증서를 제거한 뒤 보안 부팅이 켜지고 테스트 서명과 Verifier 대상이 해제된 것을 확인했다.

## 대형 디렉터리 검색과 파일 ID 인덱스 · 2026년 12월 15일

Windows 11 x64 게스트에서 [기존 빌드](https://github.com/backryun/F2FSwin/commit/5c7e9a49c078354ec06fd51532cac52db1371c0fecd37e0064ab23fe8a80bbed)와 새 빌드에 같은 [Linux 7.3.8 표본](../../tests/fixtures/lookup-7.3.8.txt)을 연결했다. 두 빌드 모두 SDK·WDK 10.0.28000.3231을 사용했고 `f2fswin.sys`에만 Driver Verifier 표준 검사를 한 부팅 동안 적용했다. 서명 전 새 SYS의 SHA-256은 `42ccc7b98832b16c1f23ab05958c6d62ce8d9cd4264ab598e3877dccf6a8294f`이다.

호스트에서 [New-TestDisk.py](New-TestDisk.py)를 `--lookup`으로 실행하고 VHD 복사본을 연결한다. 게스트에서 [Test-GuestLookup.ps1](Test-GuestLookup.ps1)을 `-VMId $VMId -Letter T`로 실행한다. 먼저 파일 하나를 읽은 뒤 아래 순서로 측정했다. 각 칸은 해당 횟수의 합계이며 단위는 ms다.

| 작업 | 기존 | 변경 후 | 변경 후 디스크 재연결 |
| --- | ---: | ---: | ---: |
| 이름이 정확히 일치하는 파일 열기·읽기 64회 | 752.63 | 433.99 | 211.66 |
| 대소문자가 다른 파일 열기·읽기 8회 | 161.22 | 57.65 | 35.99 |
| 세 이름을 가진 파일의 첫 하드 링크 조회 | 2,426.83 | 24.69 | 19.26 |
| 같은 핸들로 하드 링크 재조회 3회 | 6,348.79 | 0.06 | 0.05 |
| 같은 파일을 ID로 열고 읽기 3회 | 4,418.46 | 1.52 | 1.13 |

첫 하드 링크 조회에는 인덱스 생성 비용이 포함된다. 이후 조회와 ID 열기는 이미 찾은 경로를 재사용한다. VHD 연결 직후와 분리 직전의 Hyper-V 읽기 요청 수 차이는 기존 108,956회, 변경 후 1,279회였다. VM과 호스트의 캐시를 따로 비우지 않은 짧은 비교이므로 물리 장치의 처리량으로 해석할 수 없다.

`ReadMe.txt`와 `README.txt`의 서로 다른 내용과 한글 이름을 확인했다. `File.Exists`로는 모호한 이름을 구분할 수 없어 `CreateFileW`로 검사했다. 두 빌드 모두 `readme.txt`는 오류 80, 존재하지 않는 이름은 오류 2를 반환했다. 표에는 이 검사를 적용한 실행만 포함했다.

새 빌드에서는 대형 표본을 분리하고 같은 T:에 [링크 표본](../../tests/fixtures/links-7.3.8.txt)을 연결했다. [기존 회귀 시험](Test-GuestLinks.ps1)을 통과했고 `fsutil file queryfilenamebyid T:\ 4`가 `\data.bin`을 반환했다. 대형 표본으로 다시 교체하니 같은 ID가 `\many`로 바뀌었다. `fsutil hardlink list T:\shared.bin`에서도 세 경로를 확인했다.

두 디스크 모두 기록량은 0바이트였고 누적 오류 수는 연결 직후와 분리 직전 모두 3이었다. `--verify-copy`로 GPT, 파티션, 푸터와 전체 SHA-256을 대조했다. 대형 표본 VHD는 `fde3a1877f1dde95729485569701ea54518d355a05198f3d8b5b8983efcccad4`, 링크 표본 VHD는 `0c47371c065b72fc47a72295d4473c4bf996c3066388318015a714175728ab35`로 유지됐다. 시험 중 시스템 이벤트 41·1001·6008은 0건이었다.

## 하드 링크 경로 열거와 16 KiB 일반 SSA · 2026년 12월 15일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `17d5bedca9436fb518236b81fda8488ad6f40ed713c1946d35c71afc73ab396b`이다. Windows 11 x64 게스트에서 한 번의 부팅 동안 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

1. [New-TestDisk.py](New-TestDisk.py)로 `--links`와 `--plain-ssa` VHD를 각각 만들고 시험용 복사본을 하나씩 연결했다.
2. [Test-GuestLinks.ps1](Test-GuestLinks.ps1)을 `-VMId $VMId -Letter T`로 실행했다. `FileHardLinkInformation`에 48바이트를 주면 완전한 이름 한 개와 필요한 크기 128바이트를 반환했다. 전체 응답의 부모 ID와 이름을 확인하고 `FindFirstFileNameW`·`FindNextFileNameW`로 세 경로를 대조했다. 공유 모드, 핸들별 위치, 쓰기 거부, 심볼릭 링크와 재분석 데이터 조회도 통과했다.
3. `fsutil hardlink list T:\alias.bin`은 `\data.bin`, `\sub\hard.bin`, `\alias.bin`을 반환했다. `fsutil file queryfileid T:\sub\hard.bin`으로 얻은 ID 4를 `fsutil file queryfilenamebyid T:\ 4`에 넣어 `T:\data.bin`을 확인했다.
4. [Test-GuestPacked.ps1](Test-GuestPacked.ps1)을 `-VMId $VMId -Letter U -Plain`으로 실행했다. [일반 SSA 표본](../../tests/fixtures/plain-ssa.txt)에서 할당 단위 16 KiB, 파일 4개의 크기와 SHA-256, 세그먼트 경계와 파일 끝을 포함한 구간 읽기 10건, 읽기 전용 플래그와 쓰기 거부를 확인했다. ID 8로 `U:\sub\nested.txt`를 다시 찾았다.

두 VHD 모두 연결 직후와 분리 직전의 누적 오류 수가 3으로 같았고 기록량은 0바이트였다. 분리 후 `--verify-copy`로 GPT, 파티션, 푸터와 전체 SHA-256을 대조했다.

| VHD | 분리 후 원본과 일치한 SHA-256 |
| --- | --- |
| `links-7.3.8.vhd` | `0c47371c065b72fc47a72295d4473c4bf996c3066388318015a714175728ab35` |
| `plain-ssa.vhd` | `b0f44e9cbb13a32bd179977f069f5705b7078dca61f613ef4ff35edc4a0a9a87` |

시험 구간의 시스템 이벤트 41·1001·6008은 0건이었다. 재부팅 후 패키지·서비스·시험 인증서와 키가 없고 보안 부팅이 켜졌으며 테스트 서명과 Verifier 대상이 해제된 것을 확인했다. 장시간 부하 시험은 진행하지 않았다.

## 세그먼트 경계를 넘는 복구와 손상 볼륨 거부 · 2026년 12월 15일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `535bb850febd137f0ec070a3d37ee3665ce858f85358181d15cbc3c2ed9af39a`이다. Windows 11 x64 게스트의 한 번의 부팅 동안 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다.

[Linux 강제 리셋 표본](../../tests/fixtures/replay-7.3.8.txt)의 복구 로그에는 두 세그먼트에 걸쳐 155개 노드가 있다. 압축 파일 변경과 이름 변경은 마지막 체크포인트에 포함됐다. 이후의 일반 파일 생성과 교체, 간접·이중 간접 노드 갱신은 로그를 재생해야 보였다.

1. [New-TestDisk.py](New-TestDisk.py)를 `--replay-conflict`와 `--replay`로 각각 실행한다. 생성한 VHD의 시험용 복사본을 한 번에 하나씩 연결한다.
2. 손상 사본에서 [Test-GuestReplay.ps1](Test-GuestReplay.ps1)을 `-VMId $VMId -Letter U -Conflict`로 실행했다. 두 노드가 같은 블록을 가리키는 볼륨에 대해 `GetVolumeInformationW`가 두 번 모두 Win32 오류 1393을 반환했다. 파티션 GUID와 서비스 실행 상태도 매번 확인했다.
3. 손상 사본을 분리하고 재부팅 없이 정상 사본을 연결했다. 같은 스크립트를 `-VMId $VMId -Letter T`로 실행했다. 두 번 열거한 경로, 파일 7개의 크기, 작은 파일 5개의 전체 해시, 희소 파일 2개의 총 8개 구간 해시가 Linux가 복구한 사본과 일치했다. 쓰기용 열기는 거부됐다.
4. 두 VHD 모두 연결 직후와 분리 전의 누적 오류 수는 3으로 같았고 기록량은 0바이트였다. 분리 후 생성 명령에 `--verify-copy`와 시험용 복사본 경로를 추가해 GPT, 파티션, 푸터와 전체 해시를 대조했다.

| VHD | 분리 후 원본과 일치한 SHA-256 |
|---|---|
| 손상 | `c0672723d6450979daf8a92343ce8f7b7ae32474cb27cd0d75413f6fc6fb027c` |
| 정상 | `27bb50222616fe70244f39258e09d1db848a4df1a23c7db4f5f4067834f4b611` |

기록 768개와 769개, 데이터 세그먼트 10개와 11개의 경계는 [사용자 모드 합성 시험](test_replay.py)에서 검증했다.

## 비정상 종료 후 읽기 전용 복구 · 2026년 12월 15일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `99bdaad6a62900776c026451b2c7b6d05e22992b04e21890f97ba02ceb998105`이다. Windows 11 x64 게스트에서 `f2fswin.sys`에만 한 번의 부팅 동안 Driver Verifier 표준 검사를 적용했다.

[Linux 7.3.8 강제 리셋 표본](../../tests/fixtures/recovery-7.3.8.txt)은 4 KiB 블록을 사용한다. Linux에서 복구를 생략하면 파일이 2개였다. 별도 사본에서 Linux가 복구한 파일 4개와 [Windows 게스트](Test-GuestRecovery.ps1)에서 읽은 파일 4개의 크기와 SHA-256이 일치했다. 디렉터리를 두 번 열거해 같은 목록을 확인했고 열린 상태로 삭제한 파일은 보이지 않았다. 희소 구간 끝과 첫 데이터 바이트를 읽고 복구한 파일의 쓰기 열기가 거부되는지 확인했다.

가상 디스크 누적 오류 수는 연결 직후와 분리 직전 모두 3이었고 기록량은 0바이트였다. 분리한 VHD의 GPT, 파티션, 푸터와 전체 SHA-256(`a86e42feebf4825eb6fdfb23462a4cf020d3e2a970381ba2c6c53fecc6622c34`)이 원본과 일치했다.

호스트에서 `uv run --no-sync -- python -I native/tests/New-TestDisk.py --recovery --output-dir .lab/recovery`로 만든 `recovery-7.3.8.vhd`의 복사본만 연결한다. 게스트에서 `.\Test-GuestRecovery.ps1 -VMId $VMId -Letter T`를 실행한다. 분리 후 생성 명령에 `--verify-copy`와 복사본 경로를 추가해 검증한다.

정상 언마운트 표시가 남은 재마운트 표본, 로그 단절과 중복 블록, 고아 목록 오류, 읽기 오류 및 재시도는 [사용자 모드 파서 시험](test_recovery.py)에서 다룬다.

별도 ARM64 Linux 7.3.8 시험에서는 [16 KiB 표본](../../tests/fixtures/combined-7.3.8.txt) 사본에 일반 파일을 수정하고 새 파일을 만든 뒤 강제로 재시작했다. 사용자 모드 파서로 읽은 15개 파일의 SHA-256이 모두 Linux가 복구한 사본과 일치했다. 기존 압축·fs-verity 파일도 비교에 포함했다.

## 같은 파일에 적용한 압축과 fs-verity · 2026년 12월 15일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `9df99c59fae7b0577fd28834bc55a808c338cafcafca353ea67981f65be27e3b`이다. Windows 11 x64 게스트에서 `f2fswin.sys`에만 한 번의 부팅 동안 Driver Verifier 표준 검사를 적용했다.

[Linux 7.3.8의 16 KiB 표본](../../tests/fixtures/combined-7.3.8.txt)은 LZ4·LZ4HC·LZO·LZO-RLE·Zstd로 압축한 파일 5개에 fs-verity를 적용했다. [게스트 시험](Test-GuestWide.ps1)에서 전체 11개 파일의 크기와 SHA-256이 일치했다. 검증 블록과 Merkle 트리 리프의 경계, 압축이 풀린 데이터와 일반 블록의 경계, 파일 끝을 포함해 79회 구간 읽기를 확인했다. 쓰기 권한으로 열기는 거부됐다.

시험 전후 Hyper-V 가상 디스크의 누적 오류 수는 3으로 같았고 기록량은 0바이트였다. 분리한 VHD의 GPT, 파티션, 푸터와 전체 SHA-256(`9139fec13bc6474cdc264928138c9dec70afb8f56c38cad88ce3f3f9ea2d0c83`)이 원본과 일치했다.

호스트에서 `uv run --no-sync -- python -I native/tests/New-TestDisk.py --combined --output-dir .lab/combined`로 만든 `combined-7.3.8.vhd`의 복사본만 연결한다. 게스트에서 `.\Test-GuestWide.ps1 -VMId $VMId -Letter T -Combined`를 실행한다. 분리 후 생성 명령에 `--verify-copy`와 복사본 경로를 추가해 검증한다.

[4 KiB 표본](../../tests/fixtures/combined4k-7.3.8.txt), 압축 데이터의 CRC를 다시 계산한 변조 사례, 합성한 압축 Merkle 트리, 할당 실패와 취소·재시도는 [사용자 모드 파서 시험](test_combined.py)에서 확인했다.

## 16 KiB 볼륨의 압축 파일과 fs-verity · 2026년 12월 15일

SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `f38d5636f55cc7c5472878d424b49b89b619d4c1fa18bfc9731fd765b1c2e54e`이다. Windows 11 x64 게스트에서 `f2fswin.sys`에만 한 번의 부팅 동안 Driver Verifier 표준 검사를 적용했다.

[Linux 7.3.8 ARM64 표본](../../tests/fixtures/wide-7.3.8.txt)에는 압축 파일 5개, fs-verity 파일 5개와 일반 파일 1개가 있다. [게스트 시험](Test-GuestWide.ps1)에서 11개 파일의 크기와 SHA-256이 모두 일치했다. 압축·검증 파일을 번갈아 읽으며 구간과 파일 끝을 71회 확인했고 쓰기 열기는 거부됐다. 4 MiB LZ4HC·Zstd 클러스터에서 일반 데이터로 전환하는 지점과 SHA-512 트리의 두 번째 리프 진입 지점도 검사했다.

연결 직후와 분리 직전 Hyper-V의 가상 디스크 누적 오류 수는 3으로 같았고 기록량은 0바이트였다. 분리한 VHD의 GPT, 파티션, 푸터를 확인했다. 전체 SHA-256은 원본과 같은 `31be2609fe856629ff61953e404d8617f5cc993a12ef39e714072aae4ae62e59`이었다.

호스트에서 `uv run --no-sync -- python -I native/tests/New-TestDisk.py --wide --output-dir .lab/wide`로 만든 `wide-7.3.8.vhd`의 복사본만 시험 VM에 연결한다. 게스트에서 `.\Test-GuestWide.ps1 -VMId $VMId -Letter T`를 실행한다. 분리 후 생성 명령에 `--verify-copy`와 복사본 경로를 추가해 검증한다.

손상된 데이터·트리 및 압축 체크섬, 할당 실패, 취소와 재시도는 [사용자 모드 파서 시험](test_wide.py)에서 확인했다.

## 16 KiB Packed SSA · 2026년 12월 15일

Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 적용했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `a87ae331b96a6b4faba8919978a0dd2cf7443444e70c2189c8fc4fcb9267fa9a`이다.

[ARM64 Linux 7.3.8에서 읽은 256 MiB 표본](../../tests/fixtures/packed-ssa.txt)을 사용했다. 첫 실행에서 `sub/nested.txt`의 기대 해시를 잘못 옮긴 것을 확인해 원본 목록과 대조하고 수정했다. 드라이버와 디스크는 그대로 두고 [게스트 시험](Test-GuestPacked.ps1)을 다시 실행했다. Windows의 16 KiB 할당 단위, 읽기 전용 플래그, 쓰기 열기 거부, 파일 4개의 크기와 SHA-256, 구간 읽기 10건을 확인했다. `bulk.bin`의 32 MiB 지점은 닫힌 세그먼트의 SSA에서 현재 세그먼트의 체크포인트 요약으로 넘어가는 경계다.

연결 직후와 분리 직전 Hyper-V의 가상 디스크 누적 오류 수는 모두 3이었고 기록량은 0바이트였다. 분리한 VHD의 SHA-256은 원본과 같은 `8eac04f4096705ffd1b145604e61841c7da3f6844f9e2f07d40f716c223b7f0c`이었다.

호스트에서 `uv run --no-sync -- python -I native/tests/New-TestDisk.py --packed-ssa --output-dir .lab/packed`로 VHD를 만들어 `packed-ssa.vhd`의 복사본만 시험 VM에 연결한다. 게스트에서 `.\Test-GuestPacked.ps1 -VMId $VMId -Letter T`를 실행한다. 분리한 뒤 생성 명령에 `--verify-copy`와 복사본 경로를 추가해 검증한다.

## SSA가 없는 읽기 전용 이미지 · 2026년 12월 15일

Windows 11 x64 게스트에서 `f2fswin.sys`에만 한 번의 부팅 동안 Driver Verifier 표준 검사를 적용했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `a5c5f867a8a3abcb7bcf29e6ab700b77e1bb601b9700f3e5ea9c43638cb91184`이다.

[Linux 7.3.8에서 검증한 표본](../../tests/fixtures/readonly-7.3.8.txt)은 `mkfs.f2fs -O ro`와 `sload.f2fs`로 만들었다. SSA는 없고 체크포인트의 두 팩은 버전이 같다. Linux와 Windows 양쪽에서 첫 팩에 기록된 파일을 읽었다.

[게스트 시험](Test-GuestReadonly.ps1)은 첫 실행과 이후 연속 10회 모두 통과했다. 매회 파일 4개의 크기와 SHA-256, 구간 읽기 9건, NTFS 복사본과 쓰기 열기 거부를 확인했다. `bulk.bin`은 논리 블록 510과 1022에서 각각 다음 물리 세그먼트로 넘어간다. 873에서는 inode의 주소 배열에서 직접 노드로 넘어간다. 마지막 블록은 137바이트다.

접속 직후와 분리 직전 Hyper-V의 가상 디스크 누적 오류 수는 모두 3이었고 기록량은 0바이트였다. 분리 후 GPT, 파티션, 푸터를 검사했다. VHD 전체의 SHA-256은 원본과 같은 `7d9d4e0b55fef06a9a372c24829cbfa30ddd7c8edcd082866568e08c3c2cacca`였다.

호스트에서 새 디렉터리에 표본 디스크를 만들고 복사본만 시험 VM에 연결한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --readonly-layout --output-dir .lab/readonly
Copy-Item -LiteralPath .lab/readonly/readonly-7.3.8.vhd -Destination .lab/readonly/trial.vhd
```

게스트에서 드라이버를 시작한 뒤 `Test-GuestMount.ps1`과 같은 폴더에서 `.\Test-GuestReadonly.ps1 -VMId $VMId -Letter T`를 실행한다. `$VMId`는 시험 VM의 GUID다. 복사본을 분리하고 호스트에서 검증한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --readonly-layout --output-dir .lab/readonly --verify-copy .lab/readonly/trial.vhd
```

## fs-verity 읽기 · 2026년 12월 15일

Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 한 번의 부팅 동안 적용했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `e6772e1c5eda6919d6f7746bdade921813aeaa0e5f30660b7ce87e9514627410`이다.

[Linux 7.3.8 표본](../../tests/fixtures/verity-7.3.8.txt)의 보호 파일 5개는 4 KiB 검증 블록을 쓴다. [파서 시험](test_verity.py)에서 Linux가 측정한 파일 다이제스트 5개를 대조하고 별도로 1 KiB와 2 KiB 블록을 검사했다. [게스트 시험](Test-GuestVerity.ps1)은 아래 두 디스크에서 각각 10회 통과했다.

- 정상 디스크에서 매회 보호 파일 5개와 일반 파일 1개의 크기와 SHA-256을 대조했다. 빈 파일, 희소 파일, 블록 경계와 EOF를 포함한 구간 읽기 33건, NTFS 복사본의 내용과 쓰기 거부를 확인했다.
- 손상 디스크에서는 `sha256.bin`의 데이터 블록 19와 `sha512.bin`의 최상위 해시 블록을 각각 한 바이트씩 바꿨다. 매회 읽기 5건이 `STATUS_CRC_ERROR`와 전송량 0바이트를 반환했다. 정상 블록과 손상 블록에 걸친 요청에서도 검증에 실패한 구간의 버퍼는 초기값을 유지했다. 정상 구간과 EOF는 계속 읽을 수 있었다.

두 디스크 모두 Hyper-V 누적 오류 수는 연결 직후와 분리 직전 각각 3이었고 기록량은 0바이트였다. 분리 후 GPT, 파티션, 푸터와 VHD 전체의 SHA-256이 각각의 시험 전 원본과 일치했다.

| 디스크 | VHD SHA-256 |
| --- | --- |
| 정상 | `8aae13273eb0fdaee0d16a8a33868fd7c86681c3131050b14217ac5ab8c2dae7` |
| 손상 | `04e94ce55923ef5e85ca8a75c60ae31ecc64a41f53f617cd6bd37d7df05ba324` |

호스트에서 새 디렉터리에 두 디스크와 시험용 복사본을 만든다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --verity --output-dir .lab/verity
uv run --no-project -- python -I native/tests/New-TestDisk.py --verity-corrupt --output-dir .lab/verity
Copy-Item -LiteralPath .lab/verity/verity-7.3.8.vhd -Destination .lab/verity/trial-verity-7.3.8.vhd
Copy-Item -LiteralPath .lab/verity/verity-corrupt.vhd -Destination .lab/verity/trial-verity-corrupt.vhd
```

게스트에서 드라이버를 시작한 뒤 정상 복사본만 연결한다. `Test-GuestMount.ps1`과 같은 폴더에서 `.\Test-GuestVerity.ps1 -VMId $VMId -Letter T`를 실행한다. `$VMId`는 시험 VM의 GUID다. 정상 복사본을 분리하고 손상 복사본을 연결한 뒤 같은 명령에 `-Corrupt`를 추가한다. 마지막 복사본도 분리한 후 호스트에서 두 디스크를 검증한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --verity --output-dir .lab/verity --verify-copy .lab/verity/trial-verity-7.3.8.vhd
uv run --no-project -- python -I native/tests/New-TestDisk.py --verity-corrupt --output-dir .lab/verity --verify-copy .lab/verity/trial-verity-corrupt.vhd
```

## 확장 속성 읽기 · 2026년 12월 14일

Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 한 번의 부팅 동안 적용했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `501ea69a97c7db5d9af82bc6aa7979545da9a56c6c2c4bbaa65faa812ec121a9`이다.

[Linux 7.3.8 표본](../../tests/fixtures/xattr-7.3.8.txt)에는 인라인, 외부 노드 전용, 두 영역을 함께 쓰는 파일과 디렉터리가 있다. [파서 시험](test_xattr.py)에서 속성 13개를 확인했다. Windows에서 [게스트 시험](Test-GuestXattr.ps1)을 10회 실행해 공개 대상 11개의 이름과 값을 매번 대조했다. `trusted.note`와 이름 길이가 255바이트인 항목은 열거되지 않았다. 254바이트 이름은 지정 조회도 통과했다.

- `fsutil file queryea T:\inline.txt`로 `USER.NOTE`, 길이 0의 `USER.EMPTY`, 값이 `41 00 ff 7f`인 `USER.BINARY`를 확인했다.
- `NtQueryEaFile`로 이름 지정, 중복·누락 이름, 단일 항목, 짧은 버퍼, 인덱스와 핸들별 이어 읽기를 검사했다. `FILE_WRITE_EA`를 요청한 열기는 거부됐다.
- 매회 파일 4개의 본문을 확인하고 `mixed.txt`를 NTFS로 복사했다. 복사본에서도 본문과 EA 6개가 일치했다. 여기에는 인라인 152바이트와 외부 2,920바이트에 걸친 `USER.SPAN`이 포함된다.

Hyper-V 가상 디스크의 누적 오류 수는 연결 직후와 분리 직전 모두 3이었고 기록량은 0바이트였다. 분리 후 GPT, 파티션과 푸터를 검증했다. 전체 VHD의 SHA-256은 원본과 같은 `714e3c76907382846f569c32e99e894d0c1f331aa64d6701a526a0e0b3a1a126`이었다.

호스트에서 새 디렉터리에 시험용 디스크를 만들고 복사본만 게스트에 연결한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --xattr --output-dir .lab/xattr
Copy-Item -LiteralPath .lab/xattr/xattr-7.3.8.vhd -Destination .lab/xattr/trial.vhd
```

게스트에서 드라이버를 시작하고 `Test-GuestMount.ps1`과 같은 폴더에서 `.\Test-GuestXattr.ps1 -VMId $VMId -Letter T`를 실행한다. `$VMId`는 시험 VM의 GUID다. 디스크를 분리하고 호스트에서 아래 명령으로 원본과 비교한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --xattr --output-dir .lab/xattr --verify-copy .lab/xattr/trial.vhd
```

## 디렉터리별 Unicode 12.1 이름 조회 · 2026년 12월 14일

Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 한 번의 부팅 동안 적용했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `7c040fdc44612a3a695f967f22c1dcc8e70c78245ae3aa1db596d076eb95bdc3`이다.

[Linux 7.3.8에서 만든 표본](../../tests/fixtures/casefold-7.3.8.txt)을 마운트하고 [게스트 시험](Test-GuestCasefold.ps1)을 10회 실행했다. 매회 `+F` 디렉터리에서 `Straße.txt`와 `STRASSE.TXT`, 완성형과 자모로 쓴 한글 등 표기 8쌍이 같은 파일 ID와 내용을 반환했다. 이름 조회와 열거에서는 디스크의 원래 표기를 확인했다. 중간 디렉터리, 심볼릭 링크 대상, 디렉터리별 대소문자 구분 플래그와 쓰기 거부도 검사했다.

일반 디렉터리의 `Base.txt`와 `base.txt`는 파일 ID가 달랐다. `BASE.txt`로 열면 이름 충돌이 발생했다. 첫 실행에서 `CreateFileW`가 오류 80을 반환해 183만 예상했던 시험을 수정했다. 이후 10회는 같은 드라이버로 두 충돌 오류만 허용해 모두 통과했다.

연결 직후와 분리 직전 Hyper-V 가상 디스크의 누적 오류 수는 모두 3이었고 기록량은 0바이트였다. 분리 후 GPT, 파티션, 푸터를 확인했다. VHD 전체의 SHA-256은 원본과 같은 `c5bb9e64bd841d254dbedbb55a22a0ab00ac95565834aae92ddb2fa381b4daa1`이었다.

호스트에서 새 디렉터리에 디스크를 만들고 복사본만 게스트에 연결한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --casefold --output-dir .lab/casefold
Copy-Item -LiteralPath .lab/casefold/casefold-7.3.8.vhd -Destination .lab/casefold/trial.vhd
```

게스트에서 드라이버를 시작하고 `Test-GuestMount.ps1`과 같은 폴더에서 `.\Test-GuestCasefold.ps1 -VMId $VMId -Letter T`를 실행한다. `$VMId`는 시험 VM의 GUID다. 디스크를 분리하고 호스트에서 다음 명령으로 비교한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --casefold --output-dir .lab/casefold --verify-copy .lab/casefold/trial.vhd
```

## LZO와 LZO-RLE · 2026년 12월 14일

Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 한 번의 부팅 동안 적용했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `ae1739ccc1a3a0b4fab0c5f99701d4c7fdb8a9eb5ff1ff224765949181ddc49a`이다.

[Linux 7.3.8 표본](../../tests/fixtures/lzo-7.3.8.txt)의 압축 파일 5개와 일반 파일 1개를 [게스트 시험](Test-GuestLzo.ps1)으로 읽었다. 두 코덱 모두 16 KiB와 1 MiB 클러스터, 체크섬 유무, 압축 구간과 일반 구간이 섞인 파일을 포함한다. `rle-zero.cmp`는 첫 번째 0 반복 명령 하나로 2,051바이트를 복원하는 LZO-RLE 표본이다.

같은 마운트에서 10회 실행했다. 매회 6개 파일의 전체 4,277,876바이트를 읽어 Linux SHA-256과 대조하고, 별도 핸들로 블록·클러스터 경계와 파일 끝을 포함한 28개 위치를 확인했다. 매회 해시와 부분 읽기 결과가 일치했고 모든 압축 파일에서 쓰기용 열기가 거부됐다.

호스트에서 새 디렉터리에 시험용 디스크를 생성하고 복사본만 게스트에 연결한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --lzo --output-dir .lab/lzo
Copy-Item -LiteralPath .lab/lzo/lzo-7.3.8.vhd -Destination .lab/lzo/trial.vhd
```

게스트에서 드라이버를 시작한 후 `Test-GuestMount.ps1`과 같은 폴더의 `.\Test-GuestLzo.ps1 -VMId $VMId -Letter T`를 실행한다. `$VMId`는 호스트에서 확인한 시험 VM의 GUID다. 디스크를 분리하고 호스트에서 다음 명령으로 원본과 비교한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --lzo --output-dir .lab/lzo --verify-copy .lab/lzo/trial.vhd
```

Hyper-V가 기록한 해당 VHD 쓰기 바이트는 0이었다. 오류 카운터는 연결 직후와 분리 직전 모두 3이었다. GPT, 파티션, VHD 푸터와 전체 SHA-256(`6490fcd735cb75a98e7208ce7474fad5345e1b93420e29c8b62397070020d932`)이 원본과 일치했다.

## 하드 링크와 심볼릭 링크 · 2026년 12월 14일

Windows 11 x64 게스트에서 `f2fswin.sys`에만 Driver Verifier 표준 검사를 한 번의 부팅 동안 적용했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 SYS의 SHA-256은 `f66c08f0a44490131367c4664bd42686a0182b5886d8d5d8a333809736dc9d4f`이다.

[Linux 7.3.8에서 만든 볼륨](../../tests/fixtures/links-7.3.8.txt)을 읽기 전용 GPT 파티션에 넣었다. [링크 시험](Test-GuestLinks.ps1)을 같은 마운트에서 10회 실행했고 매번 세 항목을 모두 통과했다.

- `data.bin`, `alias.bin`, `sub\hard.bin`의 파일 ID와 내용이 같고 링크 수가 3이었다. 독점 핸들을 열면 다른 이름으로도 열 수 없었다. 각각의 읽기 위치는 독립적이었다.
- 상대·절대 경로, 연쇄 링크, 디렉터리 핸들 기준 열기, 한글 이름, 별도 데이터 블록에 저장된 3,908바이트 경로를 확인했다. 끊어진 링크, 순환, 대소문자 불일치, 루트 이탈, Windows 드라이브 경로는 열리지 않았다. 두 종류의 링크 모두 쓰기용 열기를 거부했다.
- `FILE_OPEN_REPARSE_POINT`로 `rel`을 열고 `FSCTL_GET_REPARSE_POINT`로 상대 경로 `data.bin`을 받았다. 일반 파일에서는 같은 요청이 거부됐다.

`cmd /c dir`에서도 파일과 디렉터리 링크가 각각 `<SYMLINK>`와 `<SYMLINKD>`로 표시됐다. `fsutil reparsepoint query`는 `sub\up`에 대해 `..\data.bin`을 반환했다. 중간 경로도 링크인 `dirlink\up`에서는 원래 경로에 `..`를 적용하면 다른 부모를 가리킬 수 있어 대상 문자열 조회를 거부했다(오류 1921). 해당 디렉터리 핸들에서 `up`을 일반 파일로 여는 시험은 통과했다.

재현할 때는 호스트의 저장소 루트에서 다음과 같이 원본과 시험용 복사본을 준비한다. 새 디렉터리를 사용하고 가상 머신에는 복사본만 연결한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --links --output-dir .lab/links
Copy-Item -LiteralPath .lab/links/links-7.3.8.vhd -Destination .lab/links/trial.vhd
```

게스트에서 드라이버를 시작한 뒤 `Test-GuestMount.ps1`과 같은 폴더의 `.\Test-GuestLinks.ps1 -VMId $VMId -Letter T`를 실행한다. `$VMId`는 호스트에서 확인한 시험 VM의 GUID다. VHD를 분리한 뒤 호스트에서 다음 명령으로 검증한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --links --output-dir .lab/links --verify-copy .lab/links/trial.vhd
```

Hyper-V의 해당 VHD 쓰기 바이트는 0이었다. 오류 카운터는 연결 직후와 분리 직전 모두 3이었다. GPT, 파티션, VHD 푸터와 전체 SHA-256(`0c47371c065b72fc47a72295d4473c4bf996c3066388318015a714175728ab35`)이 원본과 일치했다.

## 연속 블록 읽기 · 2026년 12월 14일

Windows 11 x64 게스트에서 이전과 동일한 5 GiB F2FS 파티션으로 시험했다. 새로 만든 VHD 전체의 SHA-256이 이전 시험 이미지와 일치했다. SDK·WDK 10.0.28000.3231로 빌드한 서명 전 `f2fswin.sys`의 SHA-256은 `34f5be6365ca0e635ff51ca640465a76ebe4f13a7219923c1f605667264eb62d`이다.

| 작업 | 이전 빌드 (`a19dc05`) | 연속 읽기 적용 후 |
|---|---:|---:|
| 4,294,979,641바이트를 NTFS로 복사, 첫 실행 | 78.472초 · 52.20 MiB/s | 8.211초 · 498.86 MiB/s |
| 연결 직후부터 첫 복사까지 Hyper-V 원본 VHD 읽기 횟수 | 1,068,280 | 52,470 |
| 128개 구간, 스레드 1개 | 3.113초 · 41.15 MiB/s | 0.343초 · 373.40 MiB/s |
| 128개 구간, 스레드 8개 합계 | 3.494초 · 36.66 MiB/s | 0.282초 · 454.35 MiB/s |
| 512개 구간, 스레드 1개 | 14.766초 · 34.68 MiB/s | 1.292초 · 396.45 MiB/s |
| 512개 구간, 스레드 8개 합계 | 14.672초 · 34.90 MiB/s | 1.072초 · 477.91 MiB/s |

표는 Driver Verifier를 끈 상태의 측정값이다. 이전 빌드의 첫 복사와 비교해 소요 시간이 89.5% 줄었다. 두 번 더 복사했을 때 7.538초(543.40 MiB/s), 8.180초(500.75 MiB/s)가 걸렸다. 세 복사본의 길이와 SHA-256은 모두 일치했다. 첫 복사본을 해시 확인 직후 같은 NTFS 볼륨에 다시 복사했을 때는 2.737초(1,496.79 MiB/s)가 걸렸다. 이 값은 캐시 및 가상 디스크 구성이 다른 참고용 측정치다.

사용자 모드에서 같은 파서로 `bulk.bin`을 1 MiB씩 요청했다. `--single-block`을 지정하면 1,068,276번 읽었고, 기본 설정에서는 단일 블록 19,697회와 연속 블록 32,769회를 합쳐 52,466번 읽었다. 두 경로가 읽은 4 KiB 블록 수는 같았다. Hyper-V 수치는 시험 VHD의 `ReadOperationsPersec` 원시 카운터에서 연결 직후 값을 뺀 것으로 마운트 작업도 포함한다.

이후 한 번의 부팅에서만 `f2fswin.sys`에 [Driver Verifier 표준 검사](https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/verifier-command-line)를 적용했다. 드라이버를 다시 시작해 시험 전후 `verifier /query`로 검사 대상을 확인했다.

- [일반 파일 247개](Test-GuestSample.ps1)는 이름, 원본 해시 및 복사본 해시가 모두 일치했다. [13 MiB 동기 읽기 취소](Test-GuestCancel.ps1)는 12회 모두 취소 완료를 확인했고 취소 전후의 파일 해시가 같았다.
- 대용량 파일 전체를 10.723초에 복사했다. 길이와 SHA-256을 대조한 뒤 두 파일의 512개 구간을 한 스레드와 여덟 스레드로 읽어 각각 536,969,672바이트를 검증했다.
- 탐색기로 같은 대용량 파일을 복사하는 중에 128개 구간을 두 방식으로 다시 읽었다. 모두 통과했고, 탐색기 복사본도 길이와 SHA-256이 일치했다.
- 두 시험 VHD의 Hyper-V 쓰기량은 0바이트였고 분리 후 원본과 전체 해시가 일치했다. 대용량 VHD의 `ErrorCount`는 연결 직후와 분리 직전 모두 3이었다. 이 결과는 짧은 VM 시험에 한정된다. 물리 장치와 장시간 부하, 커널의 대형 버퍼 할당 실패 및 하위 장치의 짧은 응답은 별도 검증이 필요하다.

## 4 GiB 경계 파일 복사와 동시 읽기 · 2026년 12월 14일

Windows 11 x64 게스트(빌드 26100, 가상 프로세서 6개)에서 같은 5 GiB F2FS 파티션으로 두 빌드를 비교했다. 시험 파일은 빈 구간 없이 채운 `bulk.bin`(4,294,979,641바이트)과 `sidecar.bin`(16 MiB)이다. Driver Verifier는 끈 상태였다.

| 작업 | 변경 전 (`fc89098`) | 노드 재사용 적용 후 |
|---|---:|---:|
| `bulk.bin` 전체를 NTFS로 복사 | 445.760초 · 9.19 MiB/s | 78.472초 · 52.20 MiB/s |
| 두 파일에서 128개 구간 읽기, 스레드 1개 | 16.778초 · 7.63 MiB/s | 3.113초 · 41.15 MiB/s |
| 같은 128개 구간 읽기, 스레드 8개 합계 | 17.155초 · 7.47 MiB/s | 3.494초 · 36.66 MiB/s |

복사 시간은 `File.Copy` 호출만 잰 값이다. 두 복사본 모두 크기와 SHA-256이 일치했다. 첫 시험에서 읽기 전용 속성이 복사본에 남아 해시 확인 후 삭제가 실패했다. 시험 스크립트가 직접 만든 파일에만 `-Force`를 적용해 정리하고 다음 시험에서 삭제까지 확인했다.

구간 읽기 시간은 핸들 열기와 SHA-256 계산을 포함한다. 각 실행에서 134,316,488바이트를 대조했고, 4 GiB 경계를 넘는 요청 8개와 파일 끝 검사도 모두 통과했다. 같은 볼륨에서 파서는 요청을 하나씩 처리한다. 표에는 각 조건의 첫 측정값을 기록했다. 호스트와 게스트의 캐시 상태는 통제하지 않았다.

[파서](../f2core.c)는 한 번의 읽기 또는 디렉터리 조회 안에서 노드 번호와 논리 오프셋이 같으면 이미 검증한 노드를 재사용한다. 데이터 블록의 할당 및 소유권은 매번 확인한다. 사용자 모드에서 `bulk.bin`을 1 MiB씩 4,097회 읽었을 때 4 KiB 블록 읽기 콜백은 4,777,201회에서 1,068,276회로 77.64% 줄었다. 이는 파서가 요청한 횟수이며 물리 디스크의 I/O 횟수와 구별된다.

수정 빌드는 탐색기에서 `bulk.bin`을 별도의 빈 NTFS 폴더로 복사하면서도 같은 구간 검사를 통과했다. 대상 파일이 생긴 시점에 `Concurrent`를 시작해 복사 중 스레드 1개로 7.816초, 8개로 4.580초가 걸렸다. 복사 완료 후 대상 파일의 크기와 SHA-256을 대조했다. 복사 없이 `-ReadsPerWorker 64`로 늘린 시험에서도 두 실행 모두 512개 구간, 536,969,672바이트가 일치했다(14.766초, 14.672초). 마지막으로 기본 128개 구간을 다시 읽어 각각 3.665초와 3.478초에 검증을 마쳤다.

| SHA-256 대상 | 값 |
|---|---|
| 서명 전 `f2fswin.sys`, 변경 전 | `eaf4cb52582afc70c688aa418e14be8b5c3ae6cb0b0b6bf3033d12bcae7c6a0d` |
| 서명 전 `f2fswin.sys`, 변경 후 | `69d3a8bb66b1a15f498d3fde185e6e20d8410e16fbddb77e4e77a804017d8a16` |
| `bulk.bin` | `fc63b6265d6e5dfb24cc8ba9be067b486101167dee85f9cb411b26dc6ec844f3` |
| 고정 VHD 전체 | `869699a89115a0bbc47e1de348a13aba0e98fcd4ef13c6ae67d61f0f4defc845` |

두 빌드 모두 시험 후 분리한 VHD의 GPT, 파티션, 푸터 및 전체 해시가 원본과 일치했다. Hyper-V 가상 저장 장치의 누적 쓰기량은 0바이트였다. `ErrorCount`는 F2FSwin을 제거한 상태에서도 VHD 연결 직후 3이었다. 기존 빌드에서는 구간 읽기 중 3에서 4로 증가했고, 수정 빌드에서는 분리 직전까지 3이었다. 게스트에서 확인한 디스크 이벤트 157은 VHD를 분리한 시각에 기록됐다. 기존 빌드의 추가 카운트 1건은 원인을 확인하지 못했다.

시험 중 게스트 시스템 로그에서 버그 검사나 비정상 종료 기록은 발견되지 않았다. 시험 후 게스트의 패키지와 서비스, 시험 인증서, 시험 서명 부팅 옵션을 제거하고 보안 부팅을 복원했다. 이 시험은 단시간의 복사와 동시 읽기를 다룬다. 장시간 부하와 Driver Verifier를 켠 상태의 검증은 별도 과제다.

### 대용량 시험 재현

호스트에 드라이버를 설치하거나 VHD를 탑재하지 않는다. WSL 배포판에서 `mkfs.f2fs`, `sload.f2fs`, `fsck.f2fs`를 실행할 수 있어야 한다. 기본 배포판은 `Ubuntu-26.04`이며 `--distro`로 바꿀 수 있다. 이번 시험에서는 f2fs-tools 1.16.0의 `sload.f2fs`가 확장 속성 크기를 올바르게 설정하지 않아 이 이미지에만 `flexible_inline_xattr` 옵션을 생략했다. `fsck.f2fs --dry-run -f` 검사를 통과했다. 실행 파일이 PATH에 없으면 생성기에 `--wsl-tools`로 Linux 실행 파일 디렉터리를 지정한다. WSL 임시 공간과 Windows의 원본·사본 저장 공간에 각각 약 10 GiB가 필요하다. 기존 출력 파일은 덮어쓰지 않는다.

```powershell
$dir = '.lab/bulktrial/disk'
uv run --no-project -- python -I native/tests/New-BulkDisk.py --output-dir $dir
pwsh -NoProfile -File native/tests/Run-CoreTests.ps1
uv run --no-project -- python -I native/tests/test_bulk.py .lab/native_tests/f2core-tests.dll $dir
uv run --no-project -- python -I native/tests/test_bulk.py .lab/native_tests/f2core-tests.dll $dir --single-block
uv run --no-project -- python -I native/tests/test_bulk.py .lab/native_tests/f2core-tests.dll $dir --profile
```

[생성기](New-BulkDisk.py)는 파일 이름과 구간 번호를 입력으로 SHAKE256 데이터를 생성한다. 이미지에 넣기 전에 파일 전체와 각 1 MiB 구간의 SHA-256을 `bulk.json`에 기록한다. [파서 시험](test_bulk.py)은 원본 VHD의 파티션을 읽기 전용으로 메모리에 매핑해 모든 구간과 파일 끝을 확인한다.

호스트에서 `bulk.vhd`를 `.lab/bulktrial/trial.vhd`로 복사한 뒤 사본만 가상 머신의 SCSI 컨트롤러에 연결한다. 아래 [INF 시험 절차](#inf-시험-재현)로 드라이버를 시작한 뒤 게스트에서 `$env:ProgramFiles\F2FSwinLab` 폴더와 5 GiB 이상의 NTFS 여유 공간을 준비한다. [부하 시험](Test-GuestBulk.ps1)과 [마운트 검사](Test-GuestMount.ps1)를 같은 디렉터리에 두고, `bulk.json`과 함께 게스트 관리자 PowerShell에서 실행한다. `$vmId`는 호스트에서 확인한 시험 VM의 ID다.

```powershell
.\Test-GuestBulk.ps1 -VMId $vmId -Letter T -Manifest .\bulk.json -Phase Copy
.\Test-GuestBulk.ps1 -VMId $vmId -Letter T -Manifest .\bulk.json -Phase Concurrent
1..3 | ForEach-Object { .\Test-GuestBulk.ps1 -VMId $vmId -Letter T -Manifest .\bulk.json -Phase Sequential }
```

`Copy`는 게스트의 새 폴더에 복사하고 해시 대조를 마치면 시험 복사본을 지운다. `Concurrent`는 기본값으로 스레드 8개에 각각 16개 구간을 배정한다. 같은 구간을 한 스레드로 먼저 읽고, 다시 스레드마다 별도 파일 핸들을 열어 동시에 읽는다. 각 스레드는 4 GiB 직전의 1 MiB와 경계를 넘는 마지막 12,345바이트를 한 번에 요청하고 EOF도 확인한다.

`Copy`에 `-CompareNtfs`를 추가하면 첫 복사본을 같은 NTFS 볼륨의 새 파일에 복사하고 크기와 해시를 확인한 뒤 두 파일을 모두 정리한다. 게스트에 9 GiB 이상의 여유 공간을 권장한다. 512개 구간을 시험하려면 `Concurrent` 명령에 `-ReadsPerWorker 64`를 추가한다.

탐색기와 함께 시험하려면 게스트의 빈 NTFS 폴더에 `T:\bulk.bin`을 복사한다. 복사가 진행되는 동안 위 `Concurrent` 명령을 실행한다. 복사 후 `Get-FileHash`와 `Get-Item`으로 대상 파일의 SHA-256과 길이를 `bulk.json`의 `files` 항목과 대조한다.

시험이 끝나면 Hyper-V에서 VHD 사본을 분리하고 호스트에서 생성 시 기록한 해시를 기준으로 원본과 사본을 확인한다.

```powershell
uv run --no-project -- python -I native/tests/New-BulkDisk.py --output-dir $dir --verify-copy .lab/bulktrial/trial.vhd
```

## INF 설치와 제거 · 2026년 12월 14일

호스트에서 SDK·WDK 10.0.28000.3231로 빌드한 패키지를 Windows 11 x64 게스트에서 시험했다. Windows가 [INF](../f2fswin.inf)를 처리해 서비스를 등록했다. 서명 전 `f2fswin.sys`의 SHA-256은 `eaf4cb52582afc70c688aa418e14be8b5c3ae6cb0b0b6bf3033d12bcae7c6a0d`이다.

| 단계 | 결과 |
|---|---|
| 최초 설치 | `DiInstallDriverW`가 성공했다. 게시된 OEM INF와 Driver Store의 INF·SYS·CAT를 시험 패키지와 대조했다. 서비스 형식은 파일시스템, 시작 방식은 수동, 실행 경로는 Driver Store였다. 첫 부팅에만 `f2fswin.sys`에 Driver Verifier 표준 검사를 적용했다. |
| 탐색기와 파일 복사 | 탐색기에 `T:\`의 항목 4개와 `crowded` 폴더의 파일 240개가 표시됐다. [복사 시험](Test-GuestSample.ps1)에서 247개 파일의 이름, 원본과 복사본의 SHA-256이 일치했다. 기존 파일에 대한 쓰기용 열기는 거부됐다. |
| 재부팅과 재설치 | 재부팅 후 서비스는 중지 상태였다. 다시 시작한 뒤와 제거·재설치 후에 같은 복사 시험을 반복했다. 세 번 모두 13,900,359바이트를 복사했고 매번 분리한 VHD의 GPT, 파티션, 푸터와 전체 해시가 원본과 일치했다. |
| 제거 | 두 번 모두 `DiUninstallDriverW`가 성공하고 재부팅 플래그는 거짓이었다. OEM INF는 사라졌지만 서비스에 `DeleteFlag=1`이 남았다. 게스트를 재부팅한 뒤 패키지와 서비스가 사라졌는지 확인했다. |

[시험 스크립트](Test-GuestPackage.ps1)는 실행 중인 서비스의 제거를 거부한다. 삭제 대기 중에는 설치를 중단한다. 두 조건 모두 게스트에서 확인했다. 시험 후에는 보안 부팅을 복원하고 시험 서명 옵션과 임시 인증서를 제거했다. 게스트에서 서비스 조회가 오류 1060을 반환하고 Driver Verifier에 검사 중인 드라이버가 없는 것을 확인했다.

### INF 시험 재현

1. 체크포인트가 있는 일회용 게스트에서 [테스트 서명 부팅](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)을 준비한다. [패키지 시험 서명](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/test-signing-driver-packages) 절차에 따라 SYS 복사본을 서명한 다음 Inf2Cat으로 CAT를 다시 만들고 CAT에 서명한다. 이 시험에서는 게스트 전용 인증서의 공개 부분만 게스트의 로컬 컴퓨터 `Root` 및 `TrustedPublisher` 저장소에 등록했다. 서명 직후 개인 키를 지우고 SignTool로 INF와 SYS가 서명된 CAT에 포함되는지 확인했다.
2. 게스트의 관리자 권한 Windows PowerShell에서 호스트가 확인한 VM ID를 `$vmId`에, 서명된 패키지 디렉터리를 `$package`에 지정한다. 재부팅할 때마다 두 변수를 다시 설정한다. [직접 등록 스크립트](Start-GuestDriver.ps1)의 `Load` 단계와 함께 사용하지 않는다.

```powershell
.\Test-GuestPackage.ps1 -VMId $vmId -Phase Install -Package $package
.\Test-GuestPackage.ps1 -VMId $vmId -Phase Start -Package $package
```

3. 아래의 `--sample` VHD 사본을 연결한다. 게스트에 `$env:ProgramFiles\F2FSwinLab`을 준비하고 [검증 목록](../../tests/fixtures/expected.sha256)과 `Test-GuestSample.ps1`, `Test-GuestMount.ps1`이 있는 디렉터리에서 실행한다.

```powershell
.\Test-GuestSample.ps1 -VMId $vmId -Letter T -Manifest .\expected.sha256
```

4. 사본을 분리해 비교한 뒤 게스트를 재부팅한다. 재시작 시험에서는 `Start`부터 반복한다. 제거 시험에서는 드라이버를 시작하기 전에 `Remove`를 실행한다.

```powershell
.\Test-GuestPackage.ps1 -VMId $vmId -Phase Remove -Package $package
# 삭제 대기 상태이면 게스트를 재부팅하고 VM ID를 다시 지정한다.
.\Test-GuestPackage.ps1 -VMId $vmId -Phase Absent
```

`Absent`가 통과한 뒤에만 재설치한다. 시험을 마치면 인증서의 지문을 확인해 두 저장소에서 제거하고 게스트 부팅 설정을 복원한다.

## 설치형 Windows SDK·WDK 28000 기본 빌드 · 2026년 12월 14일

[공통 빌드 설정](../WindowsKit.ps1)은 Visual Studio의 x64 도구와 설치된 28000 키트를 선택한다. SDK와 UCRT의 폴더 버전이 `10.0.28000.0`인지 검사하고 같은 루트에서 WDK 헤더, 커널 라이브러리, InfVerif와 Inf2Cat을 찾는다. 기본 빌드에 사용한 SDK는 10.0.28000.2957, WDK는 10.0.28000.3231이다. 코어와 조회 형식 12종을 포함해 시험했고, 링크 결과의 외부 의존성은 ntoskrnl.exe 하나였다.

당시 미서명 드라이버의 SHA-256은 `0a46c464947f67c07c1ea9b46e4db935a16f9fee67675035954982220f701f60`이다. 게스트에서 28000 SDK의 SignTool로 복사본에만 시험 서명한 뒤 Driver Verifier를 한 번의 부팅에 한정했다. 실행한 드라이버의 해시는 시험 서명된 복사본과 일치했다.

| 시험 | 관측 결과 |
|---|---|
| T:와 문자 없는 GUID 경로 | 열린 파일과 읽기 전용 매핑이 각각 잠금을 막았다. 매핑을 통한 13 MiB 전체 해시가 일치했다. 매핑 해제 후에는 명시적 잠금 해제와 핸들 닫기 두 방식에서 잠금·분리·재마운트가 성공했다. |
| 사용 중 디스크 제거와 추적 | 읽기 42건을 확인한 뒤 장치를 제거했다. 직후 읽기와 기존 핸들로 재시도한 세 번 모두 오류 21이었다. 추적을 종료했을 때 남은 파일 객체는 0개였다. |
| 일반 파일과 희소 파일, 복사 및 쓰기 차단, 읽기 취소 | 일반 파일 254개의 복사 해시, 5 GiB 희소 파일 길이와 세 구간을 대조했다. 쓰기 가능한 디스크에서 변경 요청 5종이 오류 19로 거부됐다. 병렬 읽기 64건, 취소 12건 통과. |
| Linux 7.3.8 압축 표본과 비교 표본 | 기존 압축 시험 디스크의 22개와 Zstd 1.6.0 비교용 16개에서 복사 해시와 비순차 읽기 204건이 일치했다. 비교용 16개는 기존 파일 목록을 다시 사용했다. |
| 손상된 압축 데이터와 원본 대조 | 손상 구간 읽기 12건은 모두 오류 1392였고 이후 정상 데이터의 해시는 일치했다. 정상·손상 표본을 합한 VHD 10개 모두 연결 전후 전체 해시가 같았다. |

마지막 디스크를 분리하고 3초 뒤 조회했을 때 누적 풀 할당은 187,371회, 현재 0건·0바이트였다. 시험 서명 설정을 제거하고 보안 부팅을 다시 켠 뒤 시험 서비스와 파일, 검증기 정리를 확인했다. 아래는 이전 빌드들의 시험 이력이다.

## 볼륨 잠금과 매핑 수명 · 2026년 12월 14일

이전 26100 빌드의 미서명 파일 SHA-256은 `0d7a2b40ce58e35347b715d05fd32e6882778df563b920a9849b40eb2f0a1648`이다. Windows 11 게스트에서 한 번의 부팅에만 검증기 적용, 복사본 서명과 서비스 시작을 확인했다. 링크 결과의 외부 의존성은 ntoskrnl.exe 하나다.

**재현과 원인.** 대조 빌드는 추적과 분리 시 읽기 버퍼 회수만 적용하고 기존 파일 객체 해제 방식을 유지했다. T: 잠금 시도는 파일 핸들을 닫고 30초간 재시도해도 오류 5가 났다. 추적 기록에 볼륨을 연 요청 1개와 이미 CLEANUP을 받은 일반 파일 객체 1개가 보인다. 이 파일은 데이터 섹션을 유지했고 마지막 잠금 시도 뒤에 CLOSE가 왔다. 이 결과만으로 매핑을 만든 프로그램이나 모든 과거 지연의 원인을 단정할 수 없다.

[파일별 마지막 CLEANUP](../open.c)에서 일반 파일에 섹션이 남아 있으면 [볼륨 잠금을 놓고](../driver.c) [MmForceSectionClosed](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-mmforcesectionclosed)를 DelayClose=TRUE로 호출한다. 사용 중인 매핑은 마지막 참조가 사라질 때까지 유지한다. 잠금 요청은 볼륨 소유자 이외의 파일 객체가 CLOSE까지 끝나야 통과한다. [분리할 때](../volume.c)는 진행 중인 블록 읽기가 끝난 상태에서 압축 버퍼와 4 KiB 읽기 버퍼를 반환한다.

| 시험 | 결과 |
|---|---|
| T: 기본, T: 매핑, 문자 제거 후 GUID 경로 매핑 | 각 시험에서 명시적 잠금 해제와 핸들 닫기를 한 번씩 수행했다. 실제 파일 또는 매핑 사용 중 잠금 거부, 뷰에서 13 MiB 전체 해시 일치, 사용 종료 후 재시도 없이 잠금·분리 및 재마운트 해시 일치. |
| 사용 중 장치 제거와 추적 | 확인한 읽기 40건 이후 제거 시 오류 21. 기존 핸들에서 추가 3회도 같은 오류. 마지막 CLOSE 뒤 정리가 끝났고 추적 종료 시 남은 파일 객체는 0개였다. |
| 시험 디스크 4개 분리 | 동일한 시험 디스크 4개를 연결해 일반·희소 파일을 읽고 분리했다. 대조 빌드는 3초와 45초 시점에 26건, 5,266바이트가 남았고 74초에는 0건이었다. 추적에서 데이터 섹션이 남은 8개가 함께 닫혔다. 수정 후에는 분리 시점에 각 볼륨의 파일 객체가 0개, 3초 시점에 풀 할당 0건이었다. 수치는 해당 실행에서 관측한 값이다. |
| 일반·희소 파일, 복사와 변경 거부, 읽기 취소 | 일반 파일 254개, 5 GiB 희소 파일 길이와 세 범위, 변경 거부 5종, 병렬 읽기 64건과 취소 12건 통과. |
| 압축 원본, 비교 표본, 손상 표본 | 기존 22개와 Zstd 1.6.0 비교 16개의 복사 해시 일치. 손상 읽기 12회 모두 오류 1392, 이어 읽은 정상 데이터 해시 일치. |
| 10개 VHD의 전체 해시, 최종 검증기 | 모두 원본과 동일. 마지막 분리 3초 뒤 누적 할당 224,694회, 현재 0건·0바이트. 시험 서명 설정 제거 및 보안 부팅 복원과 게스트 정리 완료. |

### 추적과 매핑 시험 방법

아래 1~2절에 따라 격리된 시험 VM에 드라이버를 로드한다. 시험용 --sample 디스크를 연결하기 전에 게스트에서 [기록](Test-GuestLifetime.ps1)을 시작한다. 디스크를 연결하고 [매핑 시험](Test-GuestDismount.ps1)을 실행한 뒤 분리하고 기록을 종료한다. 문자 없는 볼륨은 -Letter T 대신 -WithoutLetter를 사용한다.

```powershell
.\Test-GuestLifetime.ps1 -VMId $vmId -Phase Start -Trial sample01
# Attach the disposable sample disk to this VM.
.\Test-GuestDismount.ps1 -VMId $vmId -Letter T -MappedView
# Detach the disposable sample disk.
.\Test-GuestLifetime.ps1 -VMId $vmId -Phase Stop -Trial sample01
```

ETW 공급자는 `{5e875281-c3cc-48eb-9e98-dae83edafa6d}`이며 키워드 1, 수준 4를 사용한다. 이름·내용·포인터는 기록하지 않는다. live는 CLEANUP 전 열기 수, obj는 CLOSE 전 객체 수, vpb는 볼륨 매개변수 블록 참조 수다. section은 데이터 1, 이미지 2 비트다. PID는 열기를 요청한 프로세스다. 임시 폴더의 ETL을 다시 읽으려면 -Phase Report를 사용한다. 순환 기록에서 앞부분이 사라질 수 있어 실제 잔여 할당은 Driver Verifier로 별도 확인한다.

## 공식 Zstandard v1.6.0 해제기 · 2026년 12월 14일

당시 WDK 빌드에서 생성한 미서명 드라이버의 SHA-256은 `17b538417aded87aeeb1d372719b80e877f485066af55d3568c752689be5796d`이다. 게스트 복사본 서명 후 Driver Verifier 표준 검사를 한 번의 부팅에만 적용했다. 게스트에서 시작한 드라이버의 파일 해시는 서명한 복사본과 일치했다.

| 시험 | 관측 결과 |
|---|---|
| Zstd 1.6.0으로 생성한 프레임 | 공식 Windows x64 라이브러리로 16 KiB부터 1 MiB까지 7개 크기, 수준 1·6·15·22, 원문 길이 및 프레임 체크섬 유무를 조합했다. 1.5.7과 1.6.0 코어 각각 112개 프레임의 원문이 일치했다. 잘린 입력, 뒤에 붙은 바이트, 연결된 프레임 및 잘못된 체크섬 392건을 각각 거부했다. 실패 직후 정상 프레임도 다시 해제했다. |
| 코어 및 WDK 조회 | 정적 해제 문맥은 95,968바이트이고 시험 중 볼륨별 최대 압축 작업 버퍼는 2,090,720바이트였다. 링크 결과에서 단일 프레임 해제 함수를 확인했다. 커널 드라이버의 외부 의존성은 ntoskrnl.exe 하나다. |
| N 드라이브 · U 드라이브 | N은 Linux 7.3.8 원본이다. U는 원본의 `zstd-5.cmp` 한 클러스터를 공식 1.6.0으로 다시 압축한 비교 표본이다. 원문은 128 KiB이며 프레임 자체의 체크섬을 켜고 원문 길이 필드를 생략했다. 두 디스크에서 각각 16개 파일 복사와 비순차 읽기 90건을 확인했다. |
| O·L 드라이브 · 일반·희소 파일 · 복사와 쓰기 차단 | N의 16개, O·L의 6개, 일반 파일 254개로 기존 276개를 대조했다. U의 16개는 같은 파일 목록을 다시 사용한 별도 비교다. 5 GiB 희소 파일은 길이와 세 구간을 확인했다. 쓰기 가능한 대조군에서 변경 요청 5종을 차단했고 병렬 읽기 64건과 읽기 취소 12건이 통과했다. |
| 손상 표본 | Zstd 프레임 시작 부분과 압축 길이를 바꾼 두 파일에서 각각 2회 거부했다. LZ4·LZ4HC를 합쳐 총 12회 모두 오류 1392였으며 직후 정상 파일 또는 다음 정상 구간의 해시가 일치했다. |
| 분리 후 해시 | 정상 7개, 손상 3개의 VHD 전체 해시가 연결 전과 일치했다. GPT 양쪽 사본, F2FS 파티션 해시와 VHD 푸터도 확인했다. |

마지막 디스크를 분리하고 3초 뒤 풀 할당 15건, 14,512바이트가 남아 있었다. 186초 시점에 누적 97,272회, 현재 0건·0바이트였다. 재부팅 전의 관측값이며 지연 원인은 확인하지 못했다. 시험 서명 설정 제거 후 보안 부팅을 복원하고 게스트 서비스·시험 파일과 검증기 정리를 확인했다.

### Zstd 1.6.0 비교 디스크 재현

[Linux 원본](../../tests/fixtures/cluster-7.3.8.img.gz)에서 변경된 물리 블록은 6971과 7000 두 개다. [두 블록](../../tests/fixtures/zstd-1.6.0-blocks.gz)을 포함했으므로 디스크 생성에 별도 Zstd DLL이 필요하지 않다. [원본 프레임을 다시 압축하는 절차](../vendor/zstd/README.md)는 선택 사항이다. 아래 1~2절에 따라 시험 VM을 준비한 뒤 호스트에 마운트하지 않고 별도의 시험 사본을 만든다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --zstd160 --output-dir .lab/hyperv/zstd160
Copy-Item -LiteralPath .lab/hyperv/zstd160/cluster-z160.vhd -Destination .lab/hyperv/zstd160/z160-trial.vhd
```

사본을 게스트에 연결하고 게스트 안에서 실행한다. [검사 스크립트](Test-GuestLz4.ps1), [볼륨 확인 도구](Test-GuestMount.ps1)와 [기준 파일 목록](../../tests/fixtures/cluster-7.3.8-expected.json)을 같은 폴더에 둔다.

```powershell
.\Test-GuestLz4.ps1 -VMId $vmId -Manifest .\cluster-7.3.8-expected.json -Letter U -Zstd160
```

게스트에서 사본을 분리한 후 호스트에서 원본과 대조한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --zstd160 --output-dir .lab/hyperv/zstd160 --verify-copy .lab/hyperv/zstd160/z160-trial.vhd
```

## 공식 LZ4 v1.11.1 해제기 · 2026년 12월 14일

Zstd 1.5.7 사용 당시 미서명 드라이버의 SHA-256은 `f88f10ae6883ec832b67982b3de25c4bd7d91ccda870828098ef268fb65bc45c`이다. [공식 릴리스의 소스·라이선스](../vendor/lz4/README.md)를 사용했다. 링크 결과에서 해제 함수와 드라이버 검사 함수만 포함되고 압축 함수는 제외됐음을 확인했다. Hyper-V 게스트에서 복사본에만 서명한 후 Driver Verifier 표준 검사를 한 번의 부팅에 한정했다. 시작된 드라이버의 파일 해시는 서명한 복사본과 일치했다.

| 시험 | 결과 |
|---|---|
| 공식 라이브러리와 이전 구현 대조 | 별도 사용자 모드 DLL에서 기본·고속·HC 압축으로 만든 140개 블록은 모두 원문과 일치했다. 길이 오류 280건을 거부했다. 무작위·절단·변형 입력 12,000건에서 이전 코어와 성공 여부가 같았다. 해제에 성공한 2,908건은 출력도 일치했다. 체크섬이 없으면 형식이 유효한 변조는 검출하지 못할 수 있다. |
| 코어와 조회 | 16 KiB~1 MiB의 7가지 크기에서 블록 중간의 잘못된 거리와 마지막 토큰을 검사했다. 기존 Linux 이미지, Zstd, 메모리·취소 오류 및 WDK 디렉터리 조회 형식 12종도 통과했다. |
| N 드라이브와 O·L 드라이브 | 압축 시험 디스크 3개에서 파일 22개의 원본·복사본 해시와 비순차 읽기 114건 일치. Linux의 LZ4HC 수준 16 표본을 포함한다. |
| 일반·희소 파일 및 복사·변경 요청 차단 | 일반 파일 254개를 포함해 전체 276개 복사 대조. 별도 5 GiB 희소 파일은 길이와 세 구간만 확인했다. 쓰기 가능한 대조 디스크에서 변경 요청 5종 모두 오류 19로 거부했고 병렬 읽기 64회가 성공했다. 비압축 파일의 읽기 12건 취소 후 해시 일치. |
| 손상된 클러스터 7개 | Q 드라이브의 체크섬 없는 `lz4hc-9.cmp`에서 두 번째 참조 거리를 126에서 0으로, `lz4hc-16.cmp`에서 마지막 토큰을 0x50에서 0x51로 변경했다. 두 파일 각각 오프셋 0과 8,192에서 거부하고 매번 정상 LZ4HC 파일 해시를 확인했다. 기존 P·M 드라이브의 검사 8건을 합쳐 12회 모두 오류 1392가 반환됐다. |
| 디스크 분리 후 대조 | 정상 6개와 손상 3개의 전체 VHD 해시가 각각 연결 전과 일치했다. GPT 양쪽 사본, VHD 푸터 및 F2FS 파티션 해시를 검사했다. |

마지막 디스크를 분리하고 약 3초와 85초 뒤에 풀 할당 15건, 14,512바이트가 남아 있었다. 112초 시점에는 누적 95,428회, 현재 0건·0바이트였다. 재부팅 전의 관측값이며 지연의 원인은 미확인이다. 시험 서명 설정 제거 후 보안 부팅을 복원하고 게스트의 서비스·시험 파일·검증기 정리를 확인했다.

### 추가 손상 시험 재현

아래 1~2절의 격리된 VM과 [검사 스크립트](Test-GuestLz4Tokens.ps1), [볼륨 확인 도구](Test-GuestMount.ps1), [해시 목록](../../tests/fixtures/cluster-7.3.8-expected.json)을 사용한다. 호스트에서 아래 명령으로 새 VHD를 만들고 사본만 VM에 연결한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --bad-lz4-tokens --output-dir .lab/hyperv/lz4tokens
Copy-Item -LiteralPath .lab/hyperv/lz4tokens/lz4-bad-tokens.vhd -Destination .lab/hyperv/lz4tokens/lib111-trial.vhd
```

게스트에서 다음 명령으로 시험한다.

```powershell
.\Test-GuestLz4Tokens.ps1 -VMId $vmId -Manifest .\cluster-7.3.8-expected.json -Letter Q
```

사본을 게스트에서 분리한 후 호스트에서 비교한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --bad-lz4-tokens --output-dir .lab/hyperv/lz4tokens --verify-copy .lab/hyperv/lz4tokens/lib111-trial.vhd
```

## LZ4HC·Zstd와 가변 클러스터 읽기 · 2026년 12월 14일

공식 LZ4 도입 전 WDK 빌드에서 생성한 미서명 드라이버의 SHA-256은 `d4f18abf1f2c7f305f398b019f01f85940cf21e392d7564b83c9916ab233564a`이다. 게스트의 복사본에만 서명하고 일회용 키를 삭제했다. 한 번의 부팅에만 Driver Verifier 표준 검사를 적용했다. 실행 중인 드라이버의 파일 해시는 시험 서명한 복사본과 일치했다.

| 시험 | 결과 |
|---|---|
| Linux 7.3.8에서 기록·재부팅·읽기 전용 재검사 | LZ4는 16 KiB부터 1 MiB까지 7가지 크기, LZ4HC는 수준 3·9·12·16, Zstd는 1·6·9를 검사했다. LZ4HC와 Zstd의 실제 표본 크기는 16 KiB·128 KiB·1 MiB다. 압축·일반 구간이 섞인 파일과 13 MiB 파일의 직접·간접 노드 경계도 포함한다. |
| N 드라이브 | 파일 16개에서 원본·복사본 SHA-256 일치, 비순차 읽기 90회 통과. |
| O 및 L 드라이브 | 인라인 확장 속성에 900워드를 배정한 디스크의 파일 2개에서 7개 구간 통과. 1 MiB 클러스터로 정렬하면 inode의 데이터 주소 슬롯이 0개여서 첫 클러스터부터 직접 노드를 사용한다. 기존 LZ4 표본 4개와 17개 구간도 통과. |
| 일반 파일과 희소 파일 · 복사와 쓰기 차단 | 한글 경로를 포함한 파일 7개와 기존 표본 247개를 복사하고 해시를 확인했다. 전체 복사 대조는 276개다. 별도 5 GiB 희소 파일은 길이와 3곳만 비교했다. 쓰기 가능한 대조 디스크에서 변경 요청 5종은 모두 오류 19로 거부됐고 병렬 읽기 64회는 성공했다. |
| 취소 | 13 MiB 비압축 파일의 읽기 요청 12건이 취소됐고 전후 해시가 같았다. 압축 읽기 중 취소와 할당 실패는 사용자 모드 코어 시험에서 확인했다. |
| 손상된 파일 4개의 클러스터 5개 | P 드라이브에서 LZ4HC 체크섬, 체크섬이 없는 Zstd 프레임의 시작 부분, Zstd 압축 길이를 각각 손상시켰다. 각 파일의 오프셋 0과 8,192에서 오류 1392를 확인하고 매번 정상 Zstd 파일을 읽었다. M 드라이브는 종전 LZ4 오류 2개를 거부한 뒤 각각 같은 핸들에서 다음 정상 구간의 해시가 일치했다. |
| 분리 후 디스크 대조 | 정상 6개와 손상 2개의 전체 VHD 해시가 연결 전후 일치했다. GPT 양쪽 사본, VHD 푸터, F2FS 파티션 해시도 확인했다. 손상 표본은 의도한 부분을 바꾼 뒤 연결 전에 기준값을 계산했다. |

마지막 시험 디스크 분리 후 3초와 189초에 풀 할당 845건, 207,936바이트가 남아 있었다. 231초 시점에 누적 80,184회, 현재 0건·0바이트였다. 마지막 수치는 재부팅 전의 관측값이다. 참조 해제 지연의 원인은 확인하지 못했다. 게스트 시험 서명 설정 제거 후 재부팅하여 보안 부팅 복원과 서비스·시험 파일·검증기 정리를 확인했다.

### 확장 압축 시험 재현

[기본 이미지](../../tests/fixtures/cluster-7.3.8.img.gz)와 [직접 노드 표본](../../tests/fixtures/zero-slots.img.gz)에서 호스트에 연결하지 않고 시험용 VHD를 만든다. 각 출력 경로는 새 디렉터리여야 한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --clusters --output-dir .lab/hyperv/clusters
uv run --no-project -- python -I native/tests/New-TestDisk.py --zero-slots --output-dir .lab/hyperv/zero-slots
uv run --no-project -- python -I native/tests/New-TestDisk.py --bad-clusters --output-dir .lab/hyperv/bad-clusters
```

아래 1~2절을 따라 격리된 시험 VM에 드라이버를 준비한다. [일반 시험](Test-GuestLz4.ps1)과 [손상 시험](Test-GuestClusterErrors.ps1), [볼륨 확인 도구](Test-GuestMount.ps1), [기본 해시 목록](../../tests/fixtures/cluster-7.3.8-expected.json)과 [직접 노드 해시 목록](../../tests/fixtures/zero-slots-expected.json)을 게스트의 같은 폴더에 둔다. 정상 디스크 두 개의 복사본으로 첫 두 명령을 수행하고 분리한 뒤, 손상 디스크 복사본만 연결해서 마지막 명령을 실행한다. 아래 명령은 모두 시험 게스트 안에서 실행한다.

```powershell
.\Test-GuestLz4.ps1 -VMId $vmId -Manifest .\cluster-7.3.8-expected.json -Letter N -Clusters
.\Test-GuestLz4.ps1 -VMId $vmId -Manifest .\zero-slots-expected.json -Letter O -ZeroSlots
.\Test-GuestClusterErrors.ps1 -VMId $vmId -Manifest .\cluster-7.3.8-expected.json -Letter P
```

게스트에서 시험 디스크를 분리한 뒤 호스트에서 사본을 대조한다. 아래는 사본 이름이 `clusters-trial.vhd`일 때의 예다. `--verify-copy`는 읽기 전용으로 원본·사본을 각각 검사하고 생성 당시 JSON의 해시와 비교한다. 각 디스크 유형과 출력 경로는 생성할 때와 같게 지정한다. 원본 자신이나 같은 파일의 하드 링크는 사본으로 인정하지 않는다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --clusters --output-dir .lab/hyperv/clusters --verify-copy .lab/hyperv/clusters/clusters-trial.vhd
uv run --no-project -- python -I native/tests/New-TestDisk.py --zero-slots --output-dir .lab/hyperv/zero-slots --verify-copy .lab/hyperv/zero-slots/clusters-trial.vhd
uv run --no-project -- python -I native/tests/New-TestDisk.py --bad-clusters --output-dir .lab/hyperv/bad-clusters --verify-copy .lab/hyperv/bad-clusters/clusters-trial.vhd
```

이미지를 새로 만들려면 아래 LZ4 시험의 QEMU 환경과 [클러스터 생성기](make_cluster_fixture.py)를 사용한다. 매번 별도의 새 작업 폴더가 필요하다.

```powershell
uv run --no-project -- python -I native/tests/make_cluster_fixture.py --runtime .lab/linux738vm --tools .lab/lz4_fixture --workdir .lab/cluster-fresh
uv run --no-project -- python -I native/tests/make_cluster_fixture.py --runtime .lab/linux738vm --tools .lab/lz4_fixture --workdir .lab/zero-fresh --zero-slots
```

## LZ4 압축 파일 읽기 · 2026년 12월 14일

이전 LZ4 전용 빌드의 미서명 드라이버는 SHA-256 `facecba88109dea750fd76530544c1fa138c60a0cba19a6a0d18510b5bb1648d`이다. 게스트에서 복사본에 서명하고 표준 Driver Verifier를 한 번의 부팅에만 적용했다. 시작한 드라이버의 해시는 게스트에서 서명한 복사본과 일치했다.

| 범위 | 결과 |
|---|---|
| Linux 7.3.8에서 기록·재부팅·읽기 전용 재검사 | 128 MiB 이미지의 4개 파일 검증. `mixed.lz4`에 물리 블록 1개, 2개, 3개를 사용하는 압축 클러스터와 일반 클러스터, 803바이트 꼬리가 들어 있다. `deep.lz4`는 13 MiB로 직접 노드 2개와 간접 노드를 지난다. `unchecked.lz4`는 압축 체크섬이 없고 `tiny.txt`는 일반 파일이다. |
| Windows 원본·복사본과 17개 구간 | 4개 파일의 길이 및 SHA-256 대조와 비순차 읽기 성공. 첫 실행에서 읽기 전용 속성을 상속한 게스트 복사본 삭제가 거부됐다. 검증한 로컬 복사본만 지우도록 시험 절차를 수정한 후 전부 재실행했다. |
| 손상 헤더 두 개 | 별도 디스크의 `mixed.lz4` 클러스터 0은 체크섬 1비트, 클러스터 2는 압축 길이를 바꿨다. 두 구간에서 각각 Win32 1392가 반환됐다. 같은 핸들로 바로 다음 클러스터 1과 3을 4 KiB씩 읽고 SHA-256을 대조했다. 이 시험은 파일 데이터의 오류 경로만 다룬다. |
| 기존 표본 회귀 | Linux 표본 7개와 5 GiB 희소 파일 세 구간, 254개 복사·쓰기 요청 5종 차단·병렬 읽기 64회, 비압축 파일 읽기 취소 12건 통과. |
| 디스크 분리 후 대조 | 정상 VHD 4개와 오류 시험용 VHD 1개의 전체 SHA-256이 각각 연결 전과 일치했다. 오류 표본의 기준값은 시험용으로 헤더를 변경한 뒤 게스트에 연결하기 전에 계산했다. |

마지막 디스크를 분리하고 약 78초 뒤 풀 할당 90,335회 중 현재 남은 할당은 0건이었다. 시험에서 관찰한 시점의 수치이며 장기 부하 시험은 남아 있다. 보안 부팅 복원과 시험 파일·서비스·Verifier 정리를 확인하고 시험용 DVD도 제거했다.

### LZ4 시험 재현

[표본 파일 목록](../../tests/fixtures/lz4-7.3.8-expected.json)과 [읽기 전용 원본 이미지](../../tests/fixtures/lz4-7.3.8.img.gz)를 사용한다. 호스트에서 아래 명령으로 GPT 식별자가 서로 다른 고정 VHD 두 개를 생성한다. 출력 경로가 이미 있으면 중단한다.

```powershell
uv run --no-project -- python -I native/tests/New-TestDisk.py --lz4 --output-dir .lab/hyperv/lz4
uv run --no-project -- python -I native/tests/New-TestDisk.py --lz4-bad-headers --output-dir .lab/hyperv/lz4fault
```

아래 1~2절의 준비를 마치고 드라이버가 실행되는 시험 VM 안에서만 수행한다. 정상 디스크 복사본을 연결하고 [일반 읽기 검사](Test-GuestLz4.ps1)를 실행한다. 이를 분리한 뒤 오류 디스크 복사본을 연결하고 [헤더 오류 검사](Test-GuestLz4Errors.ps1)를 실행한다. 두 스크립트는 [볼륨 확인 도구](Test-GuestMount.ps1)와 같은 폴더에 둔다.

```powershell
.\Test-GuestLz4.ps1 -VMId $vmId -Manifest .\lz4-7.3.8-expected.json -Letter L
.\Test-GuestLz4Errors.ps1 -VMId $vmId -Letter M
```

표본 생성 과정을 다시 검증하려면 [QEMU용 생성기](make_lz4_fixture.py)를 사용한다. 런타임 디렉터리에는 Alpine의 `linux-virt-7.3.8-r0.apk`, `busybox-static.apk`와 `qemu/qemu-system-x86_64.exe`, `qemu/share`가 필요하다. 도구 디렉터리에는 생성기의 `TOOL_APKS`에 명시된 6개 패키지가 필요하다. 이 외부 도구는 저장소에 포함하지 않는다. 이미 배포된 표본을 이용한 드라이버 시험에는 재생성이 필요 없다.

```powershell
uv run --no-project -- python -I native/tests/make_lz4_fixture.py --runtime .lab/linux738vm --tools .lab/lz4_fixture --workdir .lab/lz4_fixture/fresh
```

최초 Linux 부팅 로그에는 압축된 커널 모듈을 읽는 단계의 ELF 경고가 있었다. 생성기에서 모듈을 미리 해제하도록 수정했고 재생성 시험에서 경고 없이 4개 파일과 재부팅 전후 이미지 해시를 확인했다. 새로 포맷하면 UUID와 블록 배치가 달라질 수 있다. Windows 시험에는 위의 고정된 원본을 사용했다.

## Driver Verifier와 볼륨 분리 시험 · 2026년 12월 14일

LZ4 추가 전 빌드의 미서명 SYS는 SHA-256 `a08938cd06282927f5fe5be10fffbad6f71fea710148c14551d1688c8cfa13e2`이다. Windows 11 x64 시험 VM에서 표준 검사 대상을 당시 시험 드라이버 하나로 제한하고 부팅 한 번만 적용했다. 게스트에서 서명과 시작을 확인한 뒤 표본 디스크를 연결했다. 검사 설정은 [Microsoft의 Verifier 명령 설명](https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/verifier-command-line)을 참고했다.

| 시험 | 관측 결과 |
|---|---|
| [읽기 취소](Test-GuestCancel.ps1) | 13 MiB 읽기 12건에서 취소 요청이 수락되고 12건 모두 오류 995로 중단됐다. 전후 전체 파일 SHA-256이 일치했다. 수락된 요청과 실제 중단을 분리 집계했다. |
| [볼륨 잠금과 정상 분리](Test-GuestDismount.ps1) | 문자를 처음부터 할당하지 않은 표본에서 파일을 열어 두면 잠금이 거부됐다. 열린 파일을 닫고 잠근 뒤에는 분리 전후에 새 파일 열기가 차단됐다. 명시적 잠금 해제와 잠금 핸들 닫기를 각각 시험했다. 두 차례 재마운트 후 파일 해시가 일치했다. |
| [열린 파일이 있는 디스크 분리](Test-GuestRemoval.ps1) | 52회 읽은 뒤 가상 SCSI 디스크 분리. 최초 오류와 같은 핸들의 후속 3회가 모두 오류 21로 끝났다. 대상 GPT 디스크가 게스트에서 사라진 것도 확인했다. |
| 분리 후 Verifier | 분리 약 18초 후 현재 풀 할당과 바이트가 모두 0이었다. 이 시점의 누적 할당 시도는 77,825회였다. 한 번의 짧은 시험으로 장기 누수나 모든 경쟁 조건을 배제할 수 없다. |

[CancelSynchronousIo](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelsynchronousio)로 취소가 관찰되면 완료 길이는 0이고 동기 파일 위치를 진행시키지 않는다. 이미 하위 장치로 보낸 요청은 완료를 기다린다. 저장 장치 자체가 멈춘 경우의 응답 시간은 보장하지 않는다. VHD 분리 시 파일 핸들이 열려 있었지만 분리 순간에 특정 저장소 요청이 실행 중이었는지는 계측하지 않았다.

**이전 빌드에서 관측한 잠금 실패** · 재연결 후 T:에서 13 MiB를 읽어 해시가 맞았지만 잠금은 거부됐다. 시험 파일을 닫고 약 30초 동안 다시 요청해도 Win32 오류 5가 반환됐다. 문자를 제거한 직후에도 같은 현상이 있었다. 시작부터 드라이브 문자를 할당하지 않은 새 연결에서만 위 두 가지 잠금 해제 방식을 확인했다. 잠금을 막은 참조의 소유자를 특정하지 못했다. [Windows 잠금 조건](https://learn.microsoft.com/en-us/windows/win32/api/winioctl/ni-winioctl-fsctl_lock_volume)을 유지하고 실패 시 강제로 분리하지 않는다.

### 같은 빌드에서 다시 확인한 범위

표준 검사를 유지한 채 Linux 7.3.8 표본 7개와 5 GiB 희소 파일의 세 구간을 확인했다. 254개 파일 복사·해시 대조와 쓰기 차단을 다시 통과했다. 디스크와 파티션 모두 쓰기 가능한 대조군에서도 변경 요청 5종은 모두 오류 19로 거부됐고, 그 뒤 최대 4개씩 동시에 읽은 64건의 해시가 일치했다. VHD 3개의 전체 SHA-256이 시험 전후 같았다.

마지막 가상 디스크를 분리한 시점부터 약 18초 후 745건, 128초 후 4건, 143초 후 0건의 풀 할당이 남아 있었다. 마지막 조회에서 누적 할당 시도와 성공은 각각 134,120회였고 현재 사용량은 0바이트였다. 이 값은 각 조회 시점의 관측치다. 참조 해제 지연의 원인이나 다른 환경에서 걸리는 시간은 확인하지 못했다.

시험 서비스와 설치 파일을 제거하고 보안 부팅이 켜진 상태에서 테스트 서명 옵션이 사라진 것을 확인했다. 다시 부팅한 뒤 Verifier에 등록된 드라이버와 실행 중인 검사가 없었다. VM은 원래 시스템 디스크 한 개로 실행 중이며 시험용 DVD도 분리했다. 기존 체크포인트를 보존했다.

## 최초 커널 마운트 시험 · 2026년 12월 14일

Hyper-V 2세대 게스트에서 당시 빌드를 요청 시 시작하는 로컬 파일시스템 서비스로 등록했다. 첫 실행에서 Windows 오류 6이 발생했다. [DriverEntry](../driver.c)에서 드라이버 객체와 구별되는 제어 장치 이름을 지정한 후 다시 빌드했다. 테스트 서명과 실행을 확인한 뒤에만 시험 디스크를 연결했다.

최초 시험에 사용한 이전 빌드의 미서명 SYS는 SHA-256 `fd078e7aafd05b92f6daeb14eb4126d4a1409b1976f0f97dc295105f79451265`이다. 탐색기 화면은 이 빌드에서 캡처했다. 게스트에서만 사용한 일회용 서명 키는 삭제했다.

| 볼륨 | 범위 | 결과 |
|---|---|---|
| R · Linux 7.3.8 | GPT 읽기 전용, F2FS-MODERN | 탐색기 루트와 한글 폴더 열람. 7개 파일의 정확한 이름·길이·SHA-256과 게스트에 복사한 7개의 SHA-256 일치 |
| R · sparse.bin | 논리 크기 5,368,709,274바이트 | 시작 18바이트, 4,294,967,294 위치에서 32바이트, 마지막 31바이트 일치. 전체 해시는 계산하지 않음 |
| S · Linux 7.3.8 대조군 | 디스크·파티션의 읽기 전용 속성 모두 꺼짐 | 볼륨 읽기 전용 플래그 확인. 쓰기 열기, 새 파일 생성, 덮어쓰기, 이름 변경, 삭제가 모두 Win32 오류 19로 거부됨. 이후 tiny.txt를 최대 병렬도 4로 64회 읽어 해시 일치 |
| T · 별도 247개 표본 | GPT 읽기 전용, 볼륨 레이블 `F2FS-RO` | 한 폴더에서 240개 열거. 긴 이름, 한글, 빈 파일, 큰 파일을 포함해 총 13,900,359바이트. 247개 이름과 원본·복사본 해시 전부 일치 |

복사는 게스트에서 .NET `File.Copy`로 수행했다. VM을 정상 종료하고 디스크를 분리했다. 각 VHD 136,339,968바이트 전체와 F2FS 파티션의 전후 SHA-256을 확인했다. 세 VHD 모두 바뀐 바이트가 없었다.

게스트의 테스트 서명 부팅 옵션을 제거하고 보안 부팅을 다시 켰다. 다시 부팅한 후 시험 서비스와 설치 파일, 임시 복제본을 정리했다. 호스트에는 드라이버를 설치하거나 부팅 설정을 변경하지 않았다.

## 1. 복구 지점과 시험용 디스크

- 시스템 디스크와 별개인 폐기 가능한 고정 VHD 파일을 사용한다. Linux 7.3.8에서 갱신한 [표본](../../tests/fixtures/linux-7.3.8.img.gz)을 1 MiB 위치에 복사한다. GPT에는 128 MiB Microsoft Basic Data 파티션 하나가 있으며 읽기 전용 및 자동 문자 할당 금지 속성을 지정한다.
- [생성기](New-TestDisk.py)는 새로운 출력 경로에만 기록한다. GPT 양쪽 헤더, 테이블 CRC, VHD 푸터, 파일시스템 해시를 검증하고 JSON에 기록한다. 호스트에 디스크를 탑재하지 않는다.

```powershell
uv run --no-project -- python native/tests/New-TestDisk.py --output-dir .lab/hyperv/disks
uv run --no-project -- python native/tests/New-TestDisk.py --writable-backing --output-dir .lab/hyperv/disks
uv run --no-project -- python native/tests/New-TestDisk.py --sample --output-dir .lab/hyperv/disks
```

- [Hyper-V 체크포인트](https://learn.microsoft.com/en-us/virtualization/hyper-v-on-windows/user-guide/checkpoints)를 만든 뒤 이름과 ID를 확인한다. VM의 Windows 업데이트와 재부팅 완료 여부, 시스템 디스크의 BitLocker 상태를 먼저 확인한다. 보호 또는 암호화 상태가 불명확하면 부팅 설정을 변경하지 않는다.
- 시험 디스크를 붙일 때에는 VHD의 별도 복사본을 사용한다. 두 번째 명령은 GPT의 읽기 전용 비트가 없는 대조용 디스크를 만들며 세 번째 명령은 [247개 파일 표본](../../tests/fixtures/sample.img.gz)을 사용한다. 세 디스크의 GPT·파티션·VHD 식별자는 각각 다르다. 초기화·포맷 요청은 취소한다. 검사 종료 후 VM에서 분리한 복사본 전체에 `Get-FileHash -Algorithm SHA256`을 실행해 JSON의 `vhd_sha256`과 비교한다. 부팅 디스크나 체크포인트 파일에는 이 작업을 수행하지 않는다.

## 2. Windows 게스트 안에서 수행할 단계

[Start-GuestDriver.ps1](Start-GuestDriver.ps1)은 Hyper-V 게스트 레지스트리의 VM ID와 전달받은 ID를 비교한다. 호스트에서는 사용하지 않는다. 관리자 권한이 필요하다. [PowerShell Direct](https://learn.microsoft.com/en-us/windows-server/virtualization/hyper-v/powershell-direct)는 게스트 계정으로 인증해야 한다.

| 단계 | 역할 |
|---|---|
| Inspect | VM ID, OS, 보안 부팅, BitLocker, 기존 서비스와 파일 유무 확인 |
| Sign | 게스트의 Program Files 아래 `F2FSwinLab` 폴더의 `f2fswin.sys`와 Microsoft SDK SignTool의 SHA-256을 대조하고 복사본에 테스트 서명. 개인 키는 사용 후 제거하고 신뢰 루트는 추가하지 않음 |
| Load | 승인된 시험 구성에서 서명한 이미지의 해시를 대조한 후 수동 시작 파일시스템 서비스 `F2FSwin`으로 등록·시작. 기존 드라이버 덮어쓰기 금지 |

[Microsoft의 테스트 서명 요구 사항](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/the-testsigning-boot-configuration-option)을 충족해야 한다. 개발용 커널 모듈은 게스트를 중단시킬 수 있다. 별도의 승인 없이 호스트에 시험 구성을 적용하지 않는다.

## 3. 검증과 한계

1. [Test-GuestMount.ps1](Test-GuestMount.ps1)은 GPT 디스크·파티션 GUID, 읽기 전용 속성, 시작 위치와 길이를 확인한 후 비어 있는 드라이브 문자에 연결한다. Windows가 보고한 형식이 F2FS인지 확인하고 기존 파일에 쓰기 권한으로 열기를 요청한다. 실제 데이터는 쓰지 않는다.
2. [Test-GuestRead.ps1](Test-GuestRead.ps1)에 드라이브 루트와 [검증 목록](../../tests/fixtures/linux-7.3.8-expected.json)을 전달한다. 정확한 이름, 파일 7개의 길이와 SHA-256, 5 GiB 희소 파일의 세 구간을 확인한다.
3. [Test-GuestProtection.ps1](Test-GuestProtection.ps1)은 `--writable-backing` 전용 GUID와 검사 파일의 해시를 확인하고 변경 요청을 보낸다. **보호가 실패하면 내용이 변경될 수 있다.** 폐기 가능한 대조용 VHD 복사본에서만 실행한다.
4. [Test-GuestSample.ps1](Test-GuestSample.ps1)은 `--sample` 디스크와 [247개 파일 목록](../../tests/fixtures/expected.sha256)을 사용한다. 게스트의 시험 폴더에 새 하위 디렉터리를 만들어 복사한다.

시험 폴더에 스크립트와 검증 목록을 복사한 경우, 다음은 게스트 관리자 PowerShell에서 실행하는 예다. `$vmId`에는 호스트에서 확인한 대상 게스트의 GUID를 넣는다. 서명 및 서비스 시작을 완료한 후 해당 시험 디스크 복사본을 연결한다.

```powershell
$mount = .\Test-GuestMount.ps1 -VMId $vmId -Letter R
.\Test-GuestRead.ps1 -Root $mount.Root -Manifest .\linux-7.3.8-expected.json
.\Test-GuestProtection.ps1 -VMId $vmId -Letter S
.\Test-GuestSample.ps1 -VMId $vmId -Letter T -Manifest .\expected.sha256
```

### 여러 시험을 한 번에 실행

[Run-GuestTests.ps1](Run-GuestTests.ps1)은 드라이버를 시작하고 표본 디스크를 연결한 다음 게스트 관리자 PowerShell에서 실행한다. 같은 폴더에 `Test-Guest*.ps1`, [Get-F2FSwinStat.ps1](../Get-F2FSwinStat.ps1)과 [표본 폴더](../../tests/fixtures)의 `expected.sha256`, `*-expected.json`을 둔다.

```powershell
.\Run-GuestTests.ps1 -VMId $vmId
.\Run-GuestTests.ps1 -VMId $vmId -Test Sample,Links,'Lookup*' -TimeoutSeconds 60
```

- 드라이브 문자는 디스크마다 하나씩 빈 문자를 할당한다. 문자가 모자라면 시험을 시작하지 않는다. DVD가 `D:`인 게스트에서는 한 번에 22개까지 연결할 수 있다.
- 시험마다 새 Windows PowerShell 5.1 프로세스를 사용한다. 실패하거나 제한 시간(기본 300초)을 넘겨도 다음 시험을 계속한다. 시간을 넘기면 그 시험의 프로세스와 하위 프로세스만 종료한다.
- 마지막에 시험별 결과와 시간, 실패 원인, 시험하지 않은 디스크 번호, 부팅 후 시스템 이벤트와 크래시 덤프를 출력한다. 시험이 모두 통과하고 이벤트와 덤프가 없을 때만 종료 코드가 0이다. 전체 출력은 `C:\Program Files\F2FSwinLab\run-*\run.log`에 저장한다.
- 디스크 여러 개를 함께 쓰는 시험, 성능 측정, 호스트에서 디스크를 분리하는 시험, `--writable-backing` 시험은 포함하지 않는다. 문자를 할당하기 전에 해야 하는 `Test-GuestDismount.ps1 -WithoutLetter`도 따로 실행한다.

## 4. 안정성 시험 재현

일반 파일 검사를 시작하기 전에 문자 없는 새 `--sample` 복사본으로 첫 명령을 실행한다. 볼륨 경로와 GPT ID, 파일 해시를 검사한다. 이후 시험은 T:를 사용한다. 별도 VM 전용이며 호스트의 실제 디스크에는 적용하지 않는다.

```powershell
.\Test-GuestDismount.ps1 -VMId $vmId -WithoutLetter
.\Test-GuestCancel.ps1 -VMId $vmId -Letter T
.\Test-GuestRemoval.ps1 -VMId $vmId -Letter T -Phase Watch
# Reconnect the same verified sample VHD after Watch finishes.
.\Test-GuestRemoval.ps1 -VMId $vmId -Letter T -Phase Reattach
.\Test-GuestDismount.ps1 -VMId $vmId -Letter T
```

`Watch`가 `READY TO DETACH`를 표시하면 Hyper-V에서 해당 가상 SCSI 슬롯과 복사본 파일 경로를 재확인하고 시험 VHD만 분리한다. 기존 파일 핸들의 읽기와 세 차례 재시도가 장치 오류로 끝나고 GPT 디스크가 사라져야 성공이다. 지연 시간 제한은 동기 호출이 반환되어야 검사할 수 있다. `Reattach` 전에 분리한 파일의 해시를 검증하고 같은 VHD를 다시 연결한다.

시험 종료 후 설정 복원 여부를 기록한다. 체크포인트로 되돌리는 경우 그 이후의 게스트 변경을 잃을 수 있다. 손상 볼륨의 커널 경로, 장시간 동시 접근, 매핑된 파일의 수명, 저장소 응답 중단, 실제 장치와 배포용 서명 검증이 남았다.
