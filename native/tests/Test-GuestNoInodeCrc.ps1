# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [ValidatePattern('^[D-W]$')][string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$letters = 0..3 | ForEach-Object { [string][char]([int][char]$Letter + $_) }
foreach ($i in 0,1) {
    $case = @('Small','Wide')[$i]
    $b = @(4096,16384)[$i]
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[$i] -NoInodeCrc $case
    if ($mount.Label -cne "NOIC-$b" -or !$mount.PartitionReadOnly -or
        $mount.WriteOpenDeniedWin32 -notin 5,19) { throw 'Unexpected test volume or write access.' }
    $expected = @{
        'tiny.txt' = @(7, '94b2653828c6a6f1f0f1b24383ad3249637ade3dceeaa0213bd93982cce2993c')
        'grow.bin' = @((2 * $b + 4), @(
            '23666d97b0004eeb9ec1da21af0d8dd16e467c55f3f16bb6dfcc53e33f4bc2bf',
            'd389cf29ffdc4cd0b0fb32f544ca53f6afa00eca3cd35988d28ee8d3aa8bc535'
        )[$i])
        'new.bin' = @((($b / 4 + 1) * $b + 4), @(
            '1c937a78a878ffe46f8c73492a1bbf94419ea2e91956ef8792f00a71b21f04f3',
            '13d5aaacdc793e56dd62f0b2157c3ba274f4356258d4751f0b01cd640323cdaf'
        )[$i])
    }
    $names = @(Get-ChildItem -LiteralPath $mount.Root -Force | ForEach-Object { $_.Name })
    if (Compare-Object -ReferenceObject @($expected.Keys) -DifferenceObject $names -CaseSensitive) {
        throw "Unexpected directory on $b"
    }
    foreach ($name in $expected.Keys) {
        $path = Join-Path $mount.Root $name
        if ((Get-Item -LiteralPath $path).Length -ne $expected[$name][0] -or
            (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $expected[$name][1]) {
            throw "Size or SHA-256 mismatch for $name on $b"
        }
    }
    "PASS $b bytes, 3 full SHA-256 checks, listing, write denied Win32 $($mount.WriteOpenDeniedWin32)"
}
& "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[2] -NoInodeCrc Conflict
& "$PSScriptRoot\Test-GuestReplay.ps1" -VMId $VMId -Letter $letters[3]
