# SPDX-License-Identifier: GPL-3.0-only
# Test the drive helper. Test-GuestLetters.ps1 covers the letter that Windows
# assigns. Stage the two F2FSwinDrive files, Test-GuestRead.ps1 and the manifest
# next to this script.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [ValidatePattern('^[D-Z]$')][string]$Letter = 'T',
      [switch]$Recovery)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId) { throw 'Wrong guest.' }
$diskId = [guid]'cb777021-49c7-4820-96fd-240308408b3d'
$ext4 = [guid]'3646a4a5-5267-49f0-b4ac-5a0bf3e2d119'
$f2fs = [guid]'48864cf5-2ce5-4073-a408-e67a41fec9a7'
$tool = "$PSScriptRoot\F2FSwinDrive.ps1"
$reader = "$PSScriptRoot\Test-GuestRead.ps1"
$manifest = "$PSScriptRoot\linux-7.3.8-expected.json"
$mountPath = $Letter.ToUpperInvariant() + ':\'

function Assert-Layout {
    $disk = @(Get-Disk | Where-Object { $_.Guid -and [guid]$_.Guid -eq $diskId })
    if ($disk.Count -ne 1 -or $disk[0].IsBoot -or $disk[0].IsSystem -or $disk[0].Size -ne 153190400) {
        throw 'Wrong test disk.'
    }
    $entries = @(& $tool -List | Where-Object Disk -eq $disk[0].Number | Sort-Object Partition)
    if ($entries.Count -ne 2 -or $entries[0].PartitionId -ne $ext4 -or $entries[1].PartitionId -ne $f2fs -or
        $entries[0].Size -ne 16MB -or $entries[1].Size -ne 128MB) { throw 'Unexpected Linux partitions.' }
    $parts = @(Get-Partition -DiskNumber $disk[0].Number | Sort-Object PartitionNumber)
    if ($parts.Count -ne 2 -or $parts[0].Offset -ne 1MB -or $parts[1].Offset -ne 17MB -or
        @($parts | Where-Object { !$_.IsHidden }).Count -or $parts[0].DriveLetter -or $parts[0].AccessPaths) {
        throw 'Unexpected partition access path or offset.'
    }
}

function Assert-Free {
    if ([Environment]::GetLogicalDrives() -contains $mountPath) { throw "$mountPath is still in use." }
}

Assert-Layout
Assert-Free
$status = & $tool -PartitionId $f2fs -Info
$expectedLabel = if ($Recovery) { 'F2FS-RECOVER' } else { 'F2FS-MODERN' }
if ($status.FileSystem -cne 'F2FS' -or $status.Label -cne $expectedLabel -or !$status.ReadOnly -or
    $status.PartitionId -ne $f2fs -or $status.Size -ne 128MB -or $status.Dirty -isnot [bool] -or
    $status.Dirty -ne [bool]$Recovery) { throw 'Wrong F2FS volume status.' }
Assert-Free
Assert-Layout
"PASS $expectedLabel dirty=$($status.Dirty) without a drive letter"
try {
    & $tool -PartitionId $ext4 -Info
    throw 'Unexpected F2FS status for ext4.'
} catch {
    $errorBase = $_.Exception.GetBaseException()
    if ($errorBase -isnot [ComponentModel.Win32Exception] -or $errorBase.NativeErrorCode -ne 1005) { throw }
}
Assert-Free
if ($Recovery) {
    $warnings = @()
    & $tool -PartitionId $f2fs -Letter $Letter -WarningVariable warnings -Action {
        param($root)
        if ($root -cne $mountPath -or (Get-FileHash -LiteralPath ($root + 'added.txt')).Hash -ne
            'd0b82bce79938360464158c1f74beb9087d1130322fafdc1d07dfb648ae33f25') {
            throw 'Wrong recovered file.'
        }
    }
    if (@($warnings).Count -ne 1 -or "$warnings" -notlike 'Pending F2FS recovery*') {
        throw 'Missing recovery warning.'
    }
    Assert-Free
    Assert-Layout
    'PASS recovery warning, recovered file and drive cleanup'
    return
}
try {
    & $tool -PartitionId $ext4 -Letter $Letter -Action { throw 'The ext4 control was exposed.' }
    throw 'Expected the ext4 control to fail.'
} catch {
    $errorBase = $_.Exception.GetBaseException()
    if ($errorBase -isnot [ComponentModel.Win32Exception] -or $errorBase.NativeErrorCode -ne 1005) { throw }
}
Assert-Free
'PASS ext4 control rejected, Win32 1005'

try {
    & $tool -PartitionId $f2fs -Letter $Letter -Action { throw 'Test action cancelled.' }
    throw 'Expected a failed action.'
} catch {
    if ($_.Exception.Message -ne 'Test action cancelled.') { throw }
}
Assert-Free
'PASS failed action released the drive letter'

& $tool -PartitionId $f2fs -Letter $Letter -Action {
    param($root)
    if ($root -cne $mountPath -or [IO.DriveInfo]::new($root).VolumeLabel -cne 'F2FS-MODERN') {
        throw 'Wrong drive.'
    }
    try {
        & $tool -PartitionId $f2fs -Letter $Letter -Action { throw 'Replaced a drive letter.' }
        throw 'Expected an occupied letter to fail.'
    } catch {
        if ($_.Exception.GetBaseException().Message -notlike 'Drive letter * is already in use.') { throw }
    }
    $result = & $reader -Root $root -Manifest $manifest
    if ($result.FilesVerified -ne 7 -or $result.SparseRanges.Count -ne 3) { throw 'Incomplete read test.' }
    'PASS occupied letter preserved, 7 file hashes and 3 sparse ranges'
    $destination = [IO.Path]::Combine([IO.Path]::GetTempPath(), [IO.Path]::GetRandomFileName())
    [IO.File]::Copy($root + 'tiny.txt', $destination, $false)
    try {
        if ((Get-FileHash -LiteralPath $destination).Hash -ne ($result.Files | Where-Object Path -eq 'tiny.txt').Sha256) {
            throw 'Copied data mismatch.'
        }
    } finally {
        # CopyFile preserves the source's read-only attribute on NTFS.
        [IO.File]::SetAttributes($destination, [IO.FileAttributes]::Normal)
        [IO.File]::Delete($destination)
    }

    try {
        $stream = [IO.File]::Open($root + 'tiny.txt', 'Open', 'Write', 'ReadWrite')
        $stream.Dispose()
        throw 'Unexpected write access.'
    } catch {
        $code = $_.Exception.GetBaseException().HResult -band 65535
        if ($code -notin 5,19) { throw }
    }
    "PASS local copy and write denial, Win32 $code"
}
Assert-Free
Assert-Layout
'PASS Linux GPT layout and drive cleanup'
