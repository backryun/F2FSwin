# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [switch]$Remount)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mode = if ($Remount) { @{ Remount = $true } } else { @{ Recovery = $true } }
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if ($mount.Label -cne 'F2FS-RECOVER' -or !$mount.PartitionReadOnly -or
    $mount.WriteOpenDeniedWin32 -notin 5,19) { throw 'Unexpected recovery volume or write access.' }

# Independent hashes from a writable Linux replay on a separate clone.
$expected = @{
    'added.txt' = @(14, 'd0b82bce79938360464158c1f74beb9087d1130322fafdc1d07dfb648ae33f25')
    'edited.bin' = @(12345, '3fa0094522cf4b115ee62f0d9dcc6e0180f84f459984689c136521beada8bc1a')
    'keep.txt' = @(16, 'fcee0ba11378b2d900d0c864b3c5c7a5d6671ea3f26a641ba85e57fdc27382c9')
    'sparse.bin' = @(4223003, '49ac32120ee9c66ecb770d2c67b90284d31bb490956a7fcbdc1c0013c39c3996')
}
foreach ($round in 1,2) {
    $names = @(Get-ChildItem -LiteralPath $mount.Root -Force | ForEach-Object { $_.Name })
    if (Compare-Object -ReferenceObject @($expected.Keys) -DifferenceObject $names -CaseSensitive) {
        throw "Recovered directory mismatch on enumeration $round"
    }
}
foreach ($name in $expected.Keys) {
    $path = Join-Path $mount.Root $name
    if ((Get-Item -LiteralPath $path).Length -ne $expected[$name][0] -or
        (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $expected[$name][1]) {
        throw "Recovered size or SHA-256 mismatch for $name"
    }
}
if ([IO.File]::Exists((Join-Path $mount.Root 'removed.txt'))) { throw 'Orphan visible' }
$stream = [IO.File]::OpenRead((Join-Path $mount.Root 'sparse.bin'))
try {
    $null = $stream.Seek(1031 * 4096 - 1, [IO.SeekOrigin]::Begin)
    if ($stream.ReadByte() -ne 0 -or $stream.ReadByte() -ne 101) { throw 'Sparse boundary mismatch' }
} finally {
    $stream.Dispose()
}
'PASS recovery: 4 sizes and SHA-256 hashes, 2 listings, orphan hidden, sparse boundary, write denial.'
