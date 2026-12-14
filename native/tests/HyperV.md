# F2FSwin의 Hyper-V 시험 기록

## Driver Verifier와 볼륨 분리 시험 · 2026년 12월 14일

이번 패키지의 미서명 SYS는 SHA-256 `a08938cd06282927f5fe5be10fffbad6f71fea710148c14551d1688c8cfa13e2`이다. Windows 11 x64 시험 VM에서 표준 검사 대상을 F2fsRo.sys 하나로 제한하고 부팅 한 번만 적용했다. 게스트에서 서명과 시작을 확인한 뒤 표본 디스크를 연결했다. 검사 설정은 [Microsoft의 Verifier 명령 설명](https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/verifier-command-line)을 참고했다.

| 시험 | 관측 결과 |
|---|---|
| [읽기 취소](Test-GuestCancel.ps1) | 13 MiB 읽기 12건에서 취소 요청이 수락되고 12건 모두 오류 995로 중단됐다. 전후 전체 파일 SHA-256이 일치했다. 수락된 요청과 실제 중단을 분리 집계했다. |
| [볼륨 잠금과 정상 분리](Test-GuestDismount.ps1) | 문자를 처음부터 할당하지 않은 표본에서 파일을 열어 두면 잠금이 거부됐다. 열린 파일을 닫고 잠근 뒤에는 분리 전후에 새 파일 열기가 차단됐다. 명시적 잠금 해제와 잠금 핸들 닫기를 각각 시험했다. 두 차례 재마운트 후 파일 해시가 일치했다. |
| [열린 파일이 있는 디스크 분리](Test-GuestRemoval.ps1) | 52회 읽은 뒤 가상 SCSI 디스크 분리. 최초 오류와 같은 핸들의 후속 3회가 모두 오류 21로 끝났다. 대상 GPT 디스크가 게스트에서 사라진 것도 확인했다. |
| 분리 후 Verifier | 분리 약 18초 후 현재 풀 할당과 바이트가 모두 0이었다. 이 시점의 누적 할당 시도는 77,825회였다. 한 번의 짧은 시험으로 장기 누수나 모든 경쟁 조건을 배제할 수 없다. |

[CancelSynchronousIo](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelsynchronousio)로 취소가 관찰되면 완료 길이는 0이고 동기 파일 위치를 진행시키지 않는다. 이미 하위 장치로 보낸 요청은 완료를 기다린다. 저장 장치 자체가 멈춘 경우의 응답 시간은 보장하지 않는다. VHD 분리 시 파일 핸들이 열려 있었지만 분리 순간에 특정 저장소 요청이 실행 중이었는지는 계측하지 않았다.

**드라이브 문자 연결 시 주의** · 재연결 후 T:에서 13 MiB를 읽어 해시가 맞았지만 잠금은 거부됐다. 시험 파일을 닫고 약 30초 동안 다시 요청해도 Win32 오류 5가 반환됐다. 문자를 제거한 직후에도 같은 현상이 있었다. 시작부터 드라이브 문자를 할당하지 않은 새 연결에서만 위 두 가지 잠금 해제 방식을 확인했다. 잠금을 막은 참조의 소유자를 특정하지 못했다. [Windows 잠금 조건](https://learn.microsoft.com/en-us/windows/win32/api/winioctl/ni-winioctl-fsctl_lock_volume)을 유지하고 실패 시 강제로 분리하지 않는다.

### 같은 빌드에서 다시 확인한 범위

표준 검사를 유지한 채 Linux 7.3.8 표본 7개와 5 GiB 희소 파일의 세 구간을 확인했다. 254개 파일 복사·해시 대조와 쓰기 차단을 다시 통과했다. 디스크와 파티션 모두 쓰기 가능한 대조군에서도 변경 요청 5종은 모두 오류 19로 거부됐고, 그 뒤 최대 4개씩 동시에 읽은 64건의 해시가 일치했다. VHD 3개의 전체 SHA-256이 시험 전후 같았다.

마지막 가상 디스크를 분리한 시점부터 약 18초 후 745건, 128초 후 4건, 143초 후 0건의 풀 할당이 남아 있었다. 마지막 조회에서 누적 할당 시도와 성공은 각각 134,120회였고 현재 사용량은 0바이트였다. 이 값은 각 조회 시점의 관측치다. 참조 해제 지연의 원인이나 다른 환경에서 걸리는 시간은 확인하지 못했다.

시험 서비스와 설치 파일을 제거하고 보안 부팅이 켜진 상태에서 테스트 서명 옵션이 사라진 것을 확인했다. 다시 부팅한 뒤 Verifier에 등록된 드라이버와 실행 중인 검사가 없었다. VM은 원래 시스템 디스크 한 개로 실행 중이며 시험용 DVD도 분리했다. 기존 체크포인트를 보존했다.

## 최초 커널 마운트 시험 · 2026년 12월 14일

Hyper-V 2세대 게스트에서 `F2fsRo.sys`를 요청 시 시작하는 로컬 파일시스템 서비스로 등록했다. 첫 실행에서 Windows 오류 6이 발생했다. [DriverEntry](../driver.c)에서 제어 장치 이름을 `\FileSystem\F2fsRoControl`로 바꿔 드라이버 객체 `\FileSystem\F2fsRo`와 구별한 후 다시 빌드했다. 테스트 서명과 실행을 확인한 뒤에만 시험 디스크를 연결했다.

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
| Sign | 게스트의 Program Files 아래 F2fsRoLab 폴더에 제공한 드라이버와 Microsoft SDK SignTool의 SHA-256을 대조하고 복사본에 테스트 서명. 개인 키는 사용 후 제거하고 신뢰 루트는 추가하지 않음 |
| Load | 승인된 시험 구성에서 서명한 이미지의 해시를 대조한 후 수동 시작 파일시스템 서비스로 등록·시작. 기존 드라이버 덮어쓰기 금지 |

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
