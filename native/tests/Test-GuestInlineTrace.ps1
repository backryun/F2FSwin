# SPDX-License-Identifier: GPL-3.0-only
# Run in the test VM with the F2FS-SMALL fixture and its Linux manifest.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][ValidateSet('List','Copy','Read','Stream','Sequential')][string]$Phase,
    [string]$Letter = 'T'
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Small
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-SMALL' -or !$mount.PartitionReadOnly) {
    throw 'Expected the read-only small file fixture.'
}
$source = [IO.DirectoryInfo]::new($mount.Root + 'small')
if ($Phase -eq 'List') {
    $files = $source.GetFiles('*')
    if ($files.Length -ne 4096) { throw 'Incomplete directory listing.' }
    'PASS listed 4096 entries'
    return
}
$lab = Get-Item -LiteralPath (Join-Path $env:ProgramFiles 'F2FSwinLab')
if (!$lab.PSIsContainer -or ($lab.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'Unexpected lab directory.'
}
$drive = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($lab.FullName))
if ($drive.DriveType -ne 'Fixed' -or $drive.DriveFormat -cne 'NTFS' -or $drive.AvailableFreeSpace -lt 64MB) {
    throw 'Use a local NTFS volume with at least 64 MiB free.'
}
$manifest = Join-Path $PSScriptRoot 'small.sha256'
if ((Get-FileHash -LiteralPath $manifest).Hash -ne 'D5C725CC57F99A18E7F09A452A71EDF0DAE8B8D68C024951668A215201EC888A') {
    throw 'Wrong Linux file manifest.'
}
$hashes = [IO.File]::ReadAllLines($manifest)
$provider = '{5e875281-c3cc-48eb-9e98-dae83edafa6d}'
$session = 'F2FSwinInline-' + [guid]::NewGuid().ToString('N')
$path = Join-Path $lab.FullName ($session + '.etl')
$sha = [Security.Cryptography.SHA256]::Create()
try {
    & logman.exe start $session -ets -p $provider 0x2 4 -o $path -bs 64 -nb 4 32 -max 16 -f bincirc | Out-Null
    if ($LASTEXITCODE) { throw 'Failed to start ETW.' }
    try {
        for ($i = 0; $i -lt 256; ++$i) {
            if (($i -band 3) -eq 3) { continue } # Exclude block-backed files.
            $name = 'item-{0:D4}.bin' -f $i
            $file = [IO.Path]::Combine($source.FullName, $name)
            if ($Phase -eq 'Copy') {
                $target = Join-Path $lab.FullName ($session + '-' + $name)
                [IO.File]::Copy($file, $target, $false)
                try { $data = [IO.File]::ReadAllBytes($target) }
                finally {
                    [IO.File]::SetAttributes($target, [IO.FileAttributes]::Normal)
                    [IO.File]::Delete($target)
                }
            } elseif ($Phase -in 'Stream','Sequential') {
                $options = [IO.FileOptions]::Asynchronous
                if ($Phase -eq 'Sequential') { $options = $options -bor [IO.FileOptions]::SequentialScan }
                $inputFile = [IO.FileStream]::new($file, [IO.FileMode]::Open, [IO.FileAccess]::Read,
                    [IO.FileShare]::Read, 4096, $options)
                try {
                    $data = [byte[]]::new((64,512,2048)[$i -band 3])
                    if ($inputFile.Length -ne $data.Length) { throw "Wrong size for $name" }
                    $offset = 0
                    while ($offset -lt $data.Length) {
                        $n = $inputFile.ReadAsync($data, $offset, $data.Length - $offset).GetAwaiter().GetResult()
                        if (!$n) { throw "Short stream read of $name" }
                        $offset += $n
                    }
                } finally { $inputFile.Dispose() }
            } else {
                $data = [IO.File]::ReadAllBytes($file)
            }
            $hash = [BitConverter]::ToString($sha.ComputeHash($data)).Replace('-', '')
            if ($hashes[$i] -ne "$hash  small/$name") { throw "Content mismatch for $name" }
        }
    } finally {
        & logman.exe stop $session -ets | Out-Null
        if ($LASTEXITCODE) { throw 'Failed to stop ETW.' }
    }
} finally { $sha.Dispose() }

# Correlate reads with our own opens, including IRPs sent on another thread.
$pattern = 'F2I (\d+) (\d+) (\d+) ([a-z]+) ([0-9a-f]+) ([0-9a-f]+) (\d+) (\d+) ([0-9a-f]+)'
$opens = @{}
$reads = @{}
$groups = @{}
Get-WinEvent -Path $path -Oldest | ForEach-Object {
    if ($_.ProviderId -ne [guid]$provider) { return }
    $line = $_.ToXml()
    if ($line -match '<EventPayload>([0-9a-f]{4,576})</EventPayload>') {
        $hex = $Matches[1]
        if ($hex.Length % 4) { throw 'Invalid UTF-16 payload.' }
        $bytes = [byte[]]::new($hex.Length / 2)
        for ($i = 0; $i -lt $bytes.Length; ++$i) {
            $bytes[$i] = [Convert]::ToByte($hex.Substring(2 * $i, 2), 16)
        }
        $line = [Text.Encoding]::Unicode.GetString($bytes)
    }
    if ($line -notmatch $pattern) { throw 'Unrecognized inline trace record.' }
    $id = $Matches[1] + '.' + $Matches[2]
    $action = $Matches[4]
    if ($action -eq 'open' -and [int]$Matches[3] -eq $PID) { $opens[$id] = $true }
    if (!$opens[$id]) { return }
    if ($action -in 'hit','parser') {
        $flags = [Convert]::ToUInt32($Matches[5], 16)
        $fileFlags = [Convert]::ToUInt32($Matches[6], 16)
        if ($action -eq 'hit' -and (($flags -band 3) -or ($fileFlags -band 8) -or
            [int]$Matches[7] -ne 0 -or [int]$Matches[8] -ne 0)) { throw 'Invalid inline cache hit.' }
        if (!($flags -band 2) -and $Matches[9] -eq '0') { $reads[$id] = $true }
    }
    $key = '{0,-6} {1,8} {2,8} {3,4} {4,8}' -f $action,$Matches[5],$Matches[6],$Matches[7],$Matches[9]
    if (!$groups[$key]) { $groups[$key] = @(0,0) }
    $groups[$key][0]++
    $groups[$key][1] += [int]$Matches[8]
}
"$Phase SHA256=192 opens=$($opens.Count) data-handles=$($reads.Count)"
'Action      IRP   FileObj IRQL   Status  Events LowerReads'
foreach ($key in ($groups.Keys | Sort-Object)) {
    '{0} {1,7} {2,10}' -f $key,$groups[$key][0],$groups[$key][1]
}
if ($reads.Count -ne 192) { throw "Incomplete or unexpected trace. Check $path" }
