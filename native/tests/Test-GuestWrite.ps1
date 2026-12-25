# SPDX-License-Identifier: GPL-3.0-only
# Change files on writable F2FS disks from New-WriteDisk.py. Test VM only.
#   Allow    before the driver starts: permit writing for every attached F2FS
#            volume, except for the numbers in -ReadOnly.
#   Change   run all tests on one volume and leave files behind.
#   Compare  check those files, for example after another mount or a restart.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][ValidateSet('Allow','Change','Compare','List')][string]$Phase,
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

if ($Phase -eq 'Allow') {
    $key = 'HKLM:\SYSTEM\CurrentControlSet\Services\F2FSwin'
    if (!(Test-Path -LiteralPath $key)) { throw 'Install the driver first.' }
    if ((Get-Service F2FSwin).Status -ne 'Stopped') { throw 'Start the driver afterwards.' }
    $null = New-Item -Path "$key\Writable" -Force
    foreach ($part in $parts) {
        $disk = Get-Disk -Number $part.DiskNumber
        if ($disk.IsOffline) { $disk | Set-Disk -IsOffline $false }
        if ($disk.IsReadOnly) { $disk | Set-Disk -IsReadOnly $false }
        $raw = [IO.File]::Open("\\.\PhysicalDrive$($part.DiskNumber)", 'Open', 'Read', 'ReadWrite')
        try {
            $raw.Position = $part.Offset
            $block = New-Object byte[] 4096
            if ($raw.Read($block, 0, 4096) -ne 4096 -or [BitConverter]::ToUInt32($block, 1024) -ne [uint32]'0xF2F52010') {
                throw "No F2FS on disk $($part.DiskNumber)"
            }
        } finally { $raw.Dispose() }
        $hex = -join ($block[1132..1147] | ForEach-Object { $_.ToString('x2') })
        $uuid = $hex -replace '^(.{8})(.{4})(.{4})(.{4})', '$1-$2-$3-$4-'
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
if ($Phase -eq 'Change') { [F2FSwinTests.Writes]::Change($root, $work) }
[F2FSwinTests.Writes]::Compare($root, $work)
