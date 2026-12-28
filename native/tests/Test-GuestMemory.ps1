# SPDX-License-Identifier: GPL-3.0-only
# Use a writable volume while Driver Verifier refuses some of the driver's
# requests for memory. Test VM only. Turn that on with
#   verifier /flags 0x209bf /driver f2fswin.sys
# and restart. Six of 100 requests fail then, beginning eight minutes after the
# start. The values VerifierFaultProbability, of 10,000, and
# VerifierFaultBootMinutes in the registry key "Session Manager\Memory
# Management" can change that.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][int]$Number, # As given to New-WriteDisk.py.
    [int]$First = 1,        # The first seed.
    [int]$Rounds = 20
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId -or
    (Get-CimInstance Win32_ComputerSystem).Model -ne 'Virtual Machine') { throw 'Wrong guest. No action taken.' }
$id = '{6f1d2c30-5b4e-4f7a-8a11-' + $Number.ToString('x10') + '01}'
if (@(Get-Partition | Where-Object { $_.Guid -eq $id }).Count -ne 1) { throw "Disk $Number is not attached." }
$state = @(verifier.exe /query)
if (!($state -match 'f2fswin\.sys') -or !($state -match '\[X\] 0x00000004')) { throw 'Turn on the low resources simulation for f2fswin.sys first.' }
Add-Type -Path "$PSScriptRoot\Test-GuestMemory.cs" -ReferencedAssemblies System, System.Core
[F2FSwinTests.Memory]::Run("\\?\Volume$id", $First, $Rounds)
