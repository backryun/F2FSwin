# SPDX-License-Identifier: GPL-3.0-only
# Use damaged volumes through the driver. Test VM only. Run-DamageTests.ps1
# -Save makes the files for -Pack. The test overwrites the whole partition of
# a disk from New-WriteDisk.py, which has to be at least as large as the image.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][int]$Number, # As given to New-WriteDisk.py.
    [Parameter(Mandatory)][string[]]$Pack,
    [int]$Skip = 0,
    [int]$Count = [int]::MaxValue
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId -or
    (Get-CimInstance Win32_ComputerSystem).Model -ne 'Virtual Machine') { throw 'Wrong guest. No action taken.' }
$id = '{6f1d2c30-5b4e-4f7a-8a11-' + $Number.ToString('x10') + '01}'
$part = @(Get-Disk | Where-Object { !$_.IsBoot -and !$_.IsSystem } | Get-Partition -ErrorAction SilentlyContinue |
    Where-Object { $_.Guid -eq $id })
if ($part.Count -ne 1) { throw "Disk $Number is not attached." }
if ((Get-Service F2FSwin).Status -ne 'Running') { throw 'Start the driver first.' }
Add-Type -Path "$PSScriptRoot\Test-GuestDamage.cs" -ReferencedAssemblies System, System.Core
foreach ($file in $Pack) {
    [F2FSwinTests.Damage]::Run("\\?\Volume$id", $part[0].DiskNumber, $part[0].Offset, (Resolve-Path -LiteralPath $file).Path, $Skip, $Count)
}
