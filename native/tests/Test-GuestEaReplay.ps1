# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [ValidatePattern('^[D-W]$')][string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$letters = 0..3 | ForEach-Object { [string][char]([int][char]$Letter + $_) }
& "$PSScriptRoot\Test-GuestXattr.ps1" -VMId $VMId -Letter $letters[0] -EaReplay Small
& "$PSScriptRoot\Test-GuestXattr.ps1" -VMId $VMId -Letter $letters[1] -EaReplay Wide
& "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[2] -EaReplay Conflict
& "$PSScriptRoot\Test-GuestReplay.ps1" -VMId $VMId -Letter $letters[3]
