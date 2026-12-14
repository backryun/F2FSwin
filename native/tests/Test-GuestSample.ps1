# SPDX-License-Identifier: GPL-3.0-only
# Read and copy the separate --sample fixture. Copy targets are new files in
# a fresh directory under the VM lab, never paths supplied by the manifest.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][string]$Manifest,
    [string]$Letter = 'T'
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
$root = $mount.Root
$lab = Join-Path $env:ProgramFiles 'F2FSwinLab'
if ((Get-Item -LiteralPath $lab).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected lab directory.' }
$dst = Join-Path $lab ('sample-' + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $dst
$expected = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
foreach ($line in Get-Content -LiteralPath $Manifest -Encoding utf8) {
    if ($line -cnotmatch '^([0-9a-f]{64})  (.+)$') { throw 'Malformed sample manifest.' }
    $expected.Add($Matches[2],$Matches[1])
}
if ($expected.Count -ne 247) { throw 'Wrong fixture manifest.' }
$entries = [IO.Directory]::GetFiles(($root+'crowded'))
if ($entries.Length -ne 240) { throw "Wrong crowded directory count $($entries.Length)." }
"$root $($mount.FileSystem)   Label=$($mount.Label)   Directory count=$($entries.Length)"
$files = [IO.Directory]::GetFiles($root, '*', [IO.SearchOption]::AllDirectories)
if ($files.Length -ne 247) { throw "Unexpected file count $($files.Length)." }
$count = 0
$total = 0L
foreach ($file in $files) {
    $name = $file.Substring($root.Length).Replace('\','/')
    if (!$expected.ContainsKey($name)) { throw "Unexpected name $name." }
    $digest = $expected[$name]
    if ((Get-FileHash -LiteralPath $file).Hash -ne $digest) { throw "Wrong contents of $name." }
    $target = Join-Path $dst ($count.ToString() + '.bin')
    [IO.File]::Copy($file, $target, $false)
    if ((Get-FileHash -LiteralPath $target).Hash -ne $digest) { throw "Wrong copy of $name." }
    $total += [IO.FileInfo]::new($target).Length
    $null = $expected.Remove($name)
    $count++
    if ($count % 50 -eq 0) { "Checked $count" }
}
if ($expected.Count) { throw 'Missing expected paths.' }
"PASS $count exact names, $count original hashes, $count copy hashes, $total bytes"
