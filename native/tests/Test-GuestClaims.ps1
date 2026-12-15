# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [ValidatePattern('^[D-W]$')][string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$letters = 0..3 | ForEach-Object { [string][char]([int][char]$Letter + $_) }
$hashes = @(
    @{
        'bulk.bin' = '9cbb7764c15d5383103a9245e6ee9ff1eb867bb623cac2bb71896028323f8bad'
        'keep.bin' = 'e55f88c50f4b297df86553bb5ce1154bd5ee8b0a14459e371c8667e64fb60bac'
        'tail.bin' = '7df6e665047293a9427f2cfe0b728f4462c9ce13854970eece5087588ac07fc0'
    }
    @{
        'bulk.bin' = 'b4ec724d3c927dc6dfa36aa3e21c5383f9371bf38881e9521598f09018ad4c43'
        'keep.bin' = 'f670d5b27d376ea8797fa00110f49d34cd77a405250b74dfcafa998c1a6b7470'
        'tail.bin' = '4b70b585952926937af5dea0d12e432915ecef659f8d7e37b9bb937b59120da8'
    }
)
foreach ($i in 0,1) {
    $case = @('Small','Wide')[$i]
    $block = @(4096,16384)[$i]
    $expected = $hashes[$i]
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[$i] -Claims $case
    if ($mount.Label -cne "CLAIMS-$block" -or !$mount.PartitionReadOnly -or
        $mount.WriteOpenDeniedWin32 -notin 5,19) { throw "Unexpected $case volume or write access." }
    foreach ($round in 1,2) {
        $names = @(Get-ChildItem -LiteralPath $mount.Root -Force | ForEach-Object { $_.Name })
        if (Compare-Object -ReferenceObject @($expected.Keys) -DifferenceObject $names -CaseSensitive) {
            throw "Unexpected $case listing on enumeration $round"
        }
    }
    $stream = [IO.File]::OpenRead((Join-Path $mount.Root 'bulk.bin'))
    try {
        $probe = [byte[]]::new(10)
        for ($k = 512; $k -le 6144; $k += 512) {
            $stream.Position = $k * $block - 1
            if ($stream.Read($probe, 0, 10) -ne 10 -or $probe[0] -ne (65 + ($k - 1) % 26) -or
                [Text.Encoding]::ASCII.GetString($probe, 1, 8) -cne $k.ToString('D8') -or $probe[9] -ne 0) {
                throw "Recovered $case data mismatch across block $k"
            }
        }
    } finally {
        $stream.Dispose()
    }
    foreach ($name in $expected.Keys) {
        $path = Join-Path $mount.Root $name
        $copy = [IO.Path]::GetTempFileName()
        try {
            [IO.File]::Copy($path, $copy, $true)
            $blocks = if ($name -ceq 'bulk.bin') { 6145 } else { 2 }
            if ((Get-Item -LiteralPath $copy).Length -ne $blocks * $block -or
                (Get-FileHash -LiteralPath $copy -Algorithm SHA256).Hash -ne $expected[$name]) {
                throw "Recovered size or SHA-256 mismatch for $name"
            }
        } finally {
            Remove-Item -LiteralPath $copy -Force
        }
    }
    "PASS $block bytes, 14 segments, 12 seeks, 3 Linux hashes, 2 listings, write denial $($mount.WriteOpenDeniedWin32)."
}
& "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[2] -Claims Conflict
& "$PSScriptRoot\Test-GuestReplay.ps1" -VMId $VMId -Letter $letters[3]
