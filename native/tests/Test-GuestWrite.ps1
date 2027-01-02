# SPDX-License-Identifier: GPL-3.0-only
# Change files on writable F2FS disks from New-WriteDisk.py. Test VM only.
#   Allow    before the driver starts: permit writing for every attached F2FS
#            volume, except for the numbers in -ReadOnly.
#   Recover  let the driver bring a volume up to date that Linux did not
#            unmount. Without permission it must stay as it is.
#   Change   run all tests on one volume and leave files behind.
#   Compare  check those files, for example after another mount or a restart.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][ValidateSet('Allow','Recover','Change','Compare','List')][string]$Phase,
    [int]$Number,           # As given to New-WriteDisk.py.
    [int[]]$ReadOnly = @()
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId -or
    (Get-CimInstance Win32_ComputerSystem).Model -ne 'Virtual Machine') { throw 'Wrong guest. No action taken.' }
$parts = @(Get-Disk | Where-Object { !$_.IsBoot -and !$_.IsSystem } | Get-Partition -ErrorAction SilentlyContinue |
    Where-Object { $_.Guid -match '^\{6f1d2c30-5b4e-4f7a-8a11-' })
function Get-Number($part) { [Convert]::ToInt32($part.Guid.Substring(25, 10), 16) }
$key = 'HKLM:\SYSTEM\CurrentControlSet\Services\F2FSwin'
function Get-Uuid($part) {
    $raw = [IO.File]::Open("\\.\PhysicalDrive$($part.DiskNumber)", 'Open', 'Read', 'ReadWrite')
    try {
        $raw.Position = $part.Offset
        $block = New-Object byte[] 4096
        if ($raw.Read($block, 0, 4096) -ne 4096 -or [BitConverter]::ToUInt32($block, 1024) -ne [uint32]'0xF2F52010') {
            throw "No F2FS on disk $($part.DiskNumber)"
        }
    } finally { $raw.Dispose() }
    $hex = -join ($block[1132..1147] | ForEach-Object { $_.ToString('x2') })
    $hex -replace '^(.{8})(.{4})(.{4})(.{4})', '$1-$2-$3-$4-'
}

if ($Phase -eq 'Allow') {
    if (!(Test-Path -LiteralPath $key)) { throw 'Install the driver first.' }
    if ((Get-Service F2FSwin).Status -ne 'Stopped') { throw 'Start the driver afterwards.' }
    $null = New-Item -Path "$key\Writable" -Force
    foreach ($part in $parts) {
        $disk = Get-Disk -Number $part.DiskNumber
        if ($disk.IsOffline) { $disk | Set-Disk -IsOffline $false }
        if ($disk.IsReadOnly) { $disk | Set-Disk -IsReadOnly $false }
        $uuid = Get-Uuid $part
        if ((Get-Number $part) -notin $ReadOnly) {
            $null = New-ItemProperty -Path "$key\Writable" -Name $uuid -PropertyType DWord -Value 1 -Force
        }
        "volume $(Get-Number $part) $uuid $(if ((Get-Number $part) -in $ReadOnly) { 'read-only' } else { 'writable' })"
    }
    return
}

function Get-Root($part) {
    $letter = [int]$part.DriveLetter
    if (!$letter) {
        $used = [IO.Directory]::GetLogicalDrives().Substring(0, 1)
        $letter = [char[]](84..90 + 69..83) | Where-Object { [string]$_ -notin $used } | Select-Object -First 1
        $part | Set-Partition -NewDriveLetter $letter
        Start-Sleep 1
    }
    "$([char]$letter):\"
}
if ($Phase -eq 'List') {
    foreach ($part in $parts) {
        $root = Get-Root $part
        $drive = New-Object IO.DriveInfo $root
        "volume $(Get-Number $part) $root $($drive.DriveFormat) free $($drive.AvailableFreeSpace) of $($drive.TotalSize)"
    }
    return
}
$part = @($parts | Where-Object { (Get-Number $_) -eq $Number })
if ($part.Count -ne 1) { throw "Volume $Number is not attached." }
$root = Get-Root $part[0]
Add-Type -Path "$PSScriptRoot\Test-GuestWrite.cs" -ReferencedAssemblies System.Core
$work = Join-Path $env:ProgramFiles "F2FSwinLab\write-$Number"
$null = New-Item -ItemType Directory -Force -Path $work

# A closed file stays in memory, and a later change of it only costs the pages
# that it touched.
function Test-ClosedFile {
    $disk = [string]$part[0].DiskNumber
    $requests = {
        $row = @(Get-CimInstance Win32_PerfRawData_PerfDisk_PhysicalDisk | Where-Object { ($_.Name -split ' ')[0] -eq $disk })
        if ($row.Count -ne 1) { throw "No counters for disk $disk." }
        [uint64]$row[0].DiskReadsPersec
    }
    $path = $root + 'closed.bin'
    $data = New-Object byte[] 3000000
    (New-Object Random 31).NextBytes($data)
    [IO.File]::WriteAllBytes($path, $data)
    foreach ($round in 0..3) {
        if ($round -eq 2) {
            $file = [IO.File]::Open($path, 'Open', 'ReadWrite', 'Read')
            try {
                $file.Position = 1000000
                $file.Write($data, 0, 10000)
                [Array]::Copy($data, 0, $data, 1000000, 10000)
                $file.SetLength(2900000)
                [Array]::Resize([ref]$data, 2900000)
            } finally { $file.Dispose() }
        }
        Start-Sleep -Seconds 4
        $before = & $requests
        # Requests of more than 128 KiB go around the cache.
        $now = New-Object byte[] $data.Length
        $file = New-Object IO.FileStream $path, 'Open', 'Read', 'Read', 1
        try {
            for ($at = 0; $at -lt $now.Length; $at += $read) {
                $read = $file.Read($now, $at, [Math]::Min(65536, $now.Length - $at))
                if (!$read) { throw "Round $round ends at $at." }
            }
            if ($file.ReadByte() -ne -1) { throw "Round $round has a wrong size." }
        } finally { $file.Dispose() }
        $count = (& $requests) - $before
        if (![Linq.Enumerable]::SequenceEqual([byte[]]$now, [byte[]]$data)) { throw "Wrong contents in round $round." }
        # The first round fills the memory. The change leaves a few pages to read.
        if ($round -and $count -gt 8) { throw "Round $round read the closed file from the disk again, $count requests." }
    }
    Remove-Item -LiteralPath $path
    'PASS a closed file is read from memory, and a change of it is seen'
}
# Windows does not ask before it takes a disk offline. What a program wrote
# just before that has to be there afterwards.
function Test-Offline {
    $path = $root + 'offline.bin'
    $data = New-Object byte[] 300000
    (New-Object Random 32).NextBytes($data)
    [IO.File]::WriteAllBytes($path, $data)
    Set-Disk -Number $part[0].DiskNumber -IsOffline $true
    Set-Disk -Number $part[0].DiskNumber -IsOffline $false
    for ($i = 0; $i -lt 40 -and !(Test-Path -LiteralPath $path); ++$i) { Start-Sleep -Milliseconds 250 }
    $now = [IO.File]::ReadAllBytes($path)
    if (![Linq.Enumerable]::SequenceEqual([byte[]]$now, [byte[]]$data)) { throw 'Lost the last change before the disk went offline.' }
    Remove-Item -LiteralPath $path
    'PASS a file written just before the disk goes offline'
}
# Once a week, the disk hears about everything that is free. What was there
# before the mount goes as well.
function Test-Trim {
    $disk = $part[0].DiskNumber
    $device = "\\.\PhysicalDrive$disk"
    $list, $name = "$key\Writable", "$(Get-Uuid $part[0]).trimmed"
    $last = { (Get-Item -LiteralPath $list).GetValue($name) }
    for ($i = 0; $i -lt 90 -and !(& $last); ++$i) { Start-Sleep -Seconds 1 }
    if (!(& $last)) { throw 'The first mount did not end with a trim.' }
    $empty = [F2FSwinTests.Writes]::Empty($device, $part[0].Offset, $part[0].Size)
    if ($empty.Count -lt 1024) { throw "Only $($empty.Count) empty blocks." }
    foreach ($days in 6, 8) {
        Set-Disk -Number $disk -IsOffline $true
        [F2FSwinTests.Writes]::Fill($device, $empty)
        $time = [DateTime]::UtcNow.AddDays(-$days).ToFileTimeUtc()
        Set-ItemProperty -LiteralPath $list -Name $name -Value $time -Type QWord
        Set-Disk -Number $disk -IsOffline $false
        for ($i = 0; $i -lt 40 -and !(Test-Path -LiteralPath $root); ++$i) { Start-Sleep -Milliseconds 250 }
        $seconds = if ($days -lt 7) { 20 } else { 60 }
        for ($i = 0; $i -lt $seconds -and ((& $last) -eq $time); ++$i) { Start-Sleep -Seconds 1 }
        $left = [F2FSwinTests.Writes]::Filled($device, $empty)
        if ($days -lt 7 -and ($i -lt $seconds -or $left -ne $empty.Count)) { throw "Another trim after $days days, $left blocks left." }
        if ($days -gt 7 -and ($i -eq $seconds -or $left)) { throw "No trim after $days days, $left blocks left." }
    }
    "PASS a weekly trim of $($empty.Count) blocks that were free before the mount"
}
function Test-Recovery {
    $disk, $list, $uuid = $part[0].DiskNumber, "$key\Writable", (Get-Uuid $part[0])
    $files = {
        $all = Get-ChildItem -LiteralPath $root -Recurse -Force | Where-Object FullName -notlike '*System Volume Information*' | Sort-Object FullName
        @($all | ForEach-Object {
            # Some have holes of many gigabytes.
            $hash = if ($_ -is [IO.FileInfo] -and $_.Length -lt 256MB) { (Get-FileHash -LiteralPath $_.FullName).Hash }
            "$($_.FullName) $(if ($_ -is [IO.FileInfo]) { "$($_.Length) $($_.LastWriteTimeUtc.Ticks)" }) $hash"
        }) -join "`n"
    }
    $again = {
        Set-Disk -Number $disk -IsOffline $true
        Set-Disk -Number $disk -IsOffline $false
        for ($i = 0; $i -lt 60 -and !(Test-Path -LiteralPath $root); ++$i) { Start-Sleep -Milliseconds 250 }
    }
    $writes = { try { [IO.File]::WriteAllText("${root}probe.txt", 'x'); $true } catch { $false } }
    $before = & $files
    if (![F2FSwinTests.Writes]::IsDirty($root) -or (& $writes)) { throw 'This volume needs no recovery, or it was writable already.' }
    & $again
    if (![F2FSwinTests.Writes]::IsDirty($root) -or (& $writes) -or (& $files) -cne $before) { throw 'Another mount changed the volume.' }
    Set-ItemProperty -LiteralPath $list -Name $uuid -Value 2 -Type DWord
    & $again
    if ((& $files) -cne $before) { throw 'The recovery changed files.' }
    if ((Get-ItemPropertyValue -LiteralPath $list -Name $uuid) -ne 1) { throw 'The permission to recover is still there.' }
    if ([F2FSwinTests.Writes]::IsDirty($root)) { throw 'The volume still needs recovery.' }
    if (!(& $writes)) { throw 'The volume did not become writable.' }
    & $again
    Remove-Item -LiteralPath "${root}probe.txt"
    if ((& $files) -cne $before) { throw 'Something is different after the next mount.' }
    if (!(& $writes)) { throw 'The volume did not stay writable.' }
    Remove-Item -LiteralPath "${root}probe.txt"
    "PASS a volume that Linux did not unmount, with $(@($before -split "`n").Count) files and folders"
}
if ($Phase -eq 'Recover') {
    Test-Recovery
    return
}
if ($Phase -eq 'Change') {
    if ([F2FSwinTests.Writes]::Discards($root, "\\.\PhysicalDrive$($part[0].DiskNumber)", $part[0].Offset)) {
        Test-Trim
    } else {
        'SKIP a disk that discards nothing, or a volume without room for the test'
    }
    if (![F2FSwinTests.Writes]::Compressed($root)) { 'SKIP a volume without compressed files' }
    Test-ClosedFile
    Test-Offline
    [F2FSwinTests.Writes]::Saves($root, "\\.\PhysicalDrive$($part[0].DiskNumber)", $part[0].Offset)
    [F2FSwinTests.Writes]::Change($root, $work)
}
[F2FSwinTests.Writes]::Compare($root, $work)
