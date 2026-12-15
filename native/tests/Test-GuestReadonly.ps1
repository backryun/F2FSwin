# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [ValidateSet('Plain','Packed','Conflict')][string]$Readonly16
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mountScript = "$PSScriptRoot\Test-GuestMount.ps1"
if ($Readonly16 -eq 'Conflict') {
    & $mountScript -VMId $VMId -Letter $Letter -Readonly16 Conflict
    return
}
if ($Readonly16) {
    $mount = & $mountScript -VMId $VMId -Letter $Letter -Readonly16 $Readonly16
    $label = 'F2FS-RO16'
    $block = 16384
    $fullBlocks = 4096
    $direct = 3945
    $bulkHash = '2D506659BA0B2D50B7D0FBAA723C06CCC6623E7F0E385EAF264E6DEFAFE230A6'
} else {
    $mount = & $mountScript -VMId $VMId -Letter $Letter -ReadonlyLayout
    $label = 'F2FS-READONLY'
    $block = 4096
    $fullBlocks = 1024
    $direct = 873
    $bulkHash = '5CF1DC0CFAF3F4164C1083617DB376B4407184D132BD761036FBDB49F4277F29'
}
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne $label -or
    !$mount.PartitionReadOnly -or $mount.WriteOpenDeniedWin32 -notin 5,19) {
    throw 'Expected the dedicated F2FS read-only layout test volume with write access denied.'
}

function Assert-F2fsReadonlyFile([string]$Path, [long]$Length, [string]$Sha256) {
    if ((Get-Item -LiteralPath $Path).Length -ne $Length) { throw "Size mismatch for $Path" }
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Sha256) { throw "SHA-256 mismatch for $Path" }
}

# Expected values agree with the hashes verified on Linux 7.3.8.
$files = @(
    @{ Name = 'bulk.bin'; Bytes = ($fullBlocks * $block + 137); Hash = $bulkHash }
    @{ Name = 'short.txt'; Bytes = 22; Hash = '8FAECBD571DF7FFD633ACB16745FB790AC707500BF87ADEEFA350C79AF71112F' }
    @{ Name = 'sub\nested.txt'; Bytes = 22; Hash = '952DB536778B29D28F6A4030E932ACE8C65DC04BBC67E88A7B522E46A2FE971D' }
    @{ Name = 'empty.bin'; Bytes = 0; Hash = 'E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855' }
)
foreach ($file in $files) {
    Assert-F2fsReadonlyFile (Join-Path $mount.Root $file.Name) $file.Bytes $file.Hash
}

$bulk = $files[0]
$bulkPath = Join-Path $mount.Root $bulk.Name
# Both fixtures start two blocks into a segment and end with a 137-byte tail.
$offsets = @(0, ($block - 17), ($direct * $block - 17), ($bulk.Bytes - 137 - 17),
    ($bulk.Bytes - 17), $bulk.Bytes, ($bulk.Bytes + 31))
for ($page = 510; $page * $block -lt $bulk.Bytes; $page += 512) {
    $offsets += $page * $block - 17
}
$buffer = [byte[]]::new(257)
$stream = [IO.FileStream]::new($bulkPath, [IO.FileMode]::Open, [IO.FileAccess]::Read,
    [IO.FileShare]::Read, 1, [IO.FileOptions]::RandomAccess)
try {
    foreach ($offset in $offsets) {
        $null = $stream.Seek($offset, [IO.SeekOrigin]::Begin)
        $read = $stream.Read($buffer, 0, $buffer.Length)
        $expected = [Math]::Min($buffer.Length, [Math]::Max(0, $bulk.Bytes - $offset))
        if ($read -ne $expected) { throw "Unexpected bulk.bin read length at offset $offset" }
        for ($i = 0; $i -lt $read; $i++) {
            $page = [int][Math]::Floor(($offset + $i) / $block)
            if ($buffer[$i] -ne (65 + $page % 26)) { throw "Unexpected bulk.bin data at offset $($offset + $i)" }
        }
    }
} finally {
    $stream.Dispose()
}

$temp = [IO.Path]::GetTempPath()
$tempRoot = [IO.Path]::GetPathRoot($temp)
if ($tempRoot -eq $mount.Root -or ([IO.DriveInfo]::new($tempRoot)).DriveFormat -cne 'NTFS') {
    throw 'Expected a separate NTFS temporary directory.'
}
$trial = Join-Path $temp ('F2FSwin-readonly-' + [guid]::NewGuid().ToString('N'))
$copy = Join-Path $trial $bulk.Name
$null = New-Item -Path $trial -ItemType Directory
try {
    [IO.File]::Copy($bulkPath, $copy)
    Assert-F2fsReadonlyFile $copy $bulk.Bytes $bulk.Hash
} finally {
    if ([IO.File]::Exists($copy)) {
        $attributes = [IO.File]::GetAttributes($copy)
        if ($attributes -band [IO.FileAttributes]::ReadOnly) {
            [IO.File]::SetAttributes($copy, ($attributes -band (-bnot [IO.FileAttributes]::ReadOnly)))
        }
        [IO.File]::Delete($copy)
    }
    [IO.Directory]::Delete($trial)
}
"PASS $Letter $label $Readonly16 4 hashes, $($offsets.Count) boundary/EOF reads, NTFS copy, write error $($mount.WriteOpenDeniedWin32)"
