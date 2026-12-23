# SPDX-License-Identifier: GPL-3.0-only
# Run after Test-GuestExtents with all six disposable volumes attached.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Standard = 'R', [string]$Sample = 'T', [string]$Fragmented = 'U',
    [string]$Packed = 'S', [string]$Verity = 'V', [string]$Clusters = 'N'
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$tool = Join-Path $PSScriptRoot 'Get-F2FSwinLayout.ps1'
if (!(Test-Path -LiteralPath $tool)) { $tool = Join-Path $PSScriptRoot '..\Get-F2FSwinLayout.ps1' }
$mount = Join-Path $PSScriptRoot 'Test-GuestMount.ps1'
$a = (& $mount -VMId $VMId -Letter $Standard).Root
$b = (& $mount -VMId $VMId -Letter $Sample -Sample).Root
$c = (& $mount -VMId $VMId -Letter $Fragmented -Fragmented).Root
$d = (& $mount -VMId $VMId -Letter $Packed -PackedScattered).Root
$e = (& $mount -VMId $VMId -Letter $Verity -Verity).Root
$f = (& $mount -VMId $VMId -Letter $Clusters -Clusters).Root
$files = @($a+'sparse.bin'; $a+'empty.txt'; $a+'tiny.txt'; $b+'folder\large.bin';
           $c+'folder\large.bin'; $d+'bulk.bin')
$items = @($files | & $tool)
$counts = @($files | & $tool -CountOnly)
if (($counts.ExtentCount -join ',') -ne '3,0,0,3,2050,2046' -or
    ($counts.Path -join '|') -ne ($files -join '|')) { throw 'Invalid extent counts.' }
if ($items.Count -ne 6 -or $items[0].HoleBytes -ne (5GB - 4096) -or
    $items[0].DataRuns -ne 2 -or $items[0].HoleRuns -ne 1 -or $items[0].DataBlocks -ne 2 -or
    $items[1].Inline -or $items[1].Length -ne 0 -or !$items[2].Inline -or $items[2].DataRuns -or
    $items[3].DataRuns -ne 3 -or $items[4].DataRuns -ne 2050 -or $items[5].DataRuns -ne 2046 -or
    $items[5].BlockSize -ne 16384 -or $items[5].DataBlocks -ne 2177) { throw 'Invalid layout summary.' }
$rows = @(Get-Item -LiteralPath $files[0] | & $tool -Extents)
if ($rows.Count -ne 3 -or $rows[0].VolumeOffset -ne (5633 * 4096) -or
    !$rows[1].Hole -or $null -ne $rows[1].VolumeOffset -or $rows[1].FileOffset -ne 4096 -or
    $rows[2].FileOffset -ne 5GB -or $rows[2].Length -ne 154) { throw 'Sparse mapping mismatch.' }
if (@(& $tool -LiteralPath $files[1],$files[2] -Extents).Count) { throw 'Unexpected resident run.' }
foreach ($index in 3,4,5) {
    $end = 0L
    $n = 0
    & $tool $files[$index] -Extents | ForEach-Object {
        if ($_.FileOffset -ne $end -or $_.Hole -or $_.Length -le 0) { throw 'Gap in data.' }
        $end += $_.Length
        ++$n
    }
    if ($n -ne $items[$index].DataRuns -or $end -ne $items[$index].Length) { throw 'Incomplete map.' }
}
foreach ($path in @($e+'sha256.bin'; $f+'lz4-8.cmp'; $b+'folder'; $env:SystemRoot+'\notepad.exe')) {
    try {
        & $tool $path
        throw "Expected rejection for $path"
    } catch {
        $cause = $_.Exception.GetBaseException()
        if ($cause -isnot [NotSupportedException] -and $cause -isnot [IO.IOException]) { throw }
    }
}
$items | Format-Table Path,Length,BlockSize,DataRuns,HoleRuns,HoleBytes,Inline
'PASS pipeline, counts, inline, empty, sparse, partial tail, 4/16 KiB continuation and unsupported layouts.'
