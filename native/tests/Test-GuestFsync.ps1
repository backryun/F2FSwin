# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [ValidatePattern('^[D-W]$')][string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$letters = 0..3 | ForEach-Object { [string][char]([int][char]$Letter + $_) }
$expected = @{
    'first.bin' = '5ad4d2954e95a0fd2cc8b33a96c18b43dbccb7ba029f851b36de33048dc82355'
    'second.bin' = '60c955786bcd2eef6c5d536a9415d8f08871d78cece74132338d60e807bed811'
    'added.bin' = '51bd29046c7387a57a53bbd519047894ae6fd836a7e67e8393da973a6bbda905'
}
foreach ($i in 0,1) {
    $case = @('Small','Wide')[$i]
    $block = @(4096,16384)[$i]
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[$i] -Fsync $case
    if ($mount.Label -cne "FSYNC-$block" -or !$mount.PartitionReadOnly -or
        $mount.WriteOpenDeniedWin32 -notin 5,19) { throw "Unexpected $case volume or write access." }
    foreach ($round in 1,2) {
        $names = @(Get-ChildItem -LiteralPath $mount.Root -Force | ForEach-Object { $_.Name })
        if (Compare-Object -ReferenceObject @($expected.Keys) -DifferenceObject $names -CaseSensitive) {
            throw "Unexpected $case listing on enumeration $round"
        }
    }
    foreach ($name in $expected.Keys) {
        $path = Join-Path $mount.Root $name
        $copy = [IO.Path]::GetTempFileName()
        try {
            [IO.File]::Copy($path, $copy, $true)
            if ((Get-Item -LiteralPath $copy).Length -ne 4096 -or
                (Get-FileHash -LiteralPath $copy -Algorithm SHA256).Hash -ne $expected[$name]) {
                throw "Recovered size or SHA-256 mismatch for $name"
            }
        } finally {
            Remove-Item -LiteralPath $copy -Force
        }
    }
    "PASS $block bytes, 1052 records, three Linux hashes, two listings, write denial $($mount.WriteOpenDeniedWin32)."
}
& "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[2] -Fsync BadCrc
& "$PSScriptRoot\Test-GuestReplay.ps1" -VMId $VMId -Letter $letters[3]
