# SPDX-License-Identifier: GPL-3.0-only
# The pages of a closed file stay in memory. Test-GuestDismount.ps1 covers that
# they do not keep the volume from being locked. Use the --sample disk.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T')
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-RO') {
    throw 'Expected the disposable read-only sample volume.'
}
$path = $mount.Root + 'folder\large.bin'
$disk = [string](Get-Partition -DriveLetter $Letter).DiskNumber

function Get-Requests {
    $row = @(Get-CimInstance Win32_PerfRawData_PerfDisk_PhysicalDisk | Where-Object { ($_.Name -split ' ')[0] -eq $disk })
    if ($row.Count -ne 1) { throw "No counters for disk $disk." }
    [uint64]$row[0].DiskReadsPersec
}

function Read-Sample([int]$Step) {
    $sha = [Security.Cryptography.SHA256]::Create()
    $file = New-Object IO.FileStream $path, 'Open', 'Read', 'Read', 1
    try {
        $buffer = New-Object byte[] $Step
        while (($count = $file.Read($buffer, 0, $Step)) -gt 0) { $null = $sha.TransformBlock($buffer, 0, $count, $null, 0) }
        $null = $sha.TransformFinalBlock($buffer, 0, 0)
    } finally { $file.Dispose() }
    if (([BitConverter]::ToString($sha.Hash) -replace '-') -ne '327ebca47b0cb611ada6dfcbcae6d404a8f42045c105bee023bb412e589eb291') {
        throw 'Wrong contents.'
    }
}

Read-Sample 65536
# Windows writes back and releases idle cache maps after a few seconds.
foreach ($round in 1..3) {
    Start-Sleep -Seconds 4
    $before = Get-Requests
    Read-Sample $(if ($round -eq 2) { 4096 } else { 65536 })
    $requests = (Get-Requests) - $before
    if ($requests -gt 5) { throw "Round $round read the closed file from the disk again, $requests requests." }
}
'PASS a closed file is read from memory 4, 8 and 12 seconds later.'
