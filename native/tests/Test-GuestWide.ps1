# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [switch]$Combined)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$layout = if ($Combined) { @{ Combined = $true } } else { @{ Wide = $true } }
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @layout
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-WIDE' -or
    !$mount.PartitionReadOnly -or $mount.WriteOpenDeniedWin32 -notin 5,19) {
    throw 'Expected the dedicated read-only F2FS-WIDE fixture with write access denied.'
}

# From make_wide_fixture.py. Unit is the compression cluster or Merkle block size.
# Alternate the two read paths so that they reuse the same volume workspace.
$files = @(
    @{ Name = 'plain.txt'; Bytes = 20; Unit = 0; Hash = '846346C90AD3F42D76E03718AED0C2FD322B3B0D301F3D8054D1754E9E68DA5D' }
    @{ Name = 'lz4.cmp'; Bytes = 65673; Unit = 65536; Hash = '9BB6247AE6F9BA6DC925BAA4C525819113CA972485358F37BD276ED988B41E7D' }
    @{ Name = 'v1024.bin'; Bytes = 82037; Unit = 1024; Hash = '8A21C1294788F4C022C3FA79F4D1644B8925EFEFEC64876EB290265FEF5EC45C' }
    @{ Name = 'lz4hc.cmp'; Bytes = 4194441; Unit = 4194304; Hash = 'CD853C59B6451B39F79C9A3D569153D37100CAB223F083BE15067E2B910DFC75' }
    @{ Name = 'v2048.bin'; Bytes = 82037; Unit = 2048; Hash = '8A21C1294788F4C022C3FA79F4D1644B8925EFEFEC64876EB290265FEF5EC45C' }
    @{ Name = 'lzo.cmp'; Bytes = 262281; Unit = 262144; Hash = '04529813EC19BA27E4309978502727ACAFE8C3DFB701A3B7626ADD6F159B4BD5' }
    @{ Name = 'v4096.bin'; Bytes = 82037; Unit = 4096; Hash = '8A21C1294788F4C022C3FA79F4D1644B8925EFEFEC64876EB290265FEF5EC45C' }
    @{ Name = 'lzorle.cmp'; Bytes = 1048713; Unit = 1048576; Hash = '2B83366532563707A9AFDD6A87FFEF69CD894F6CA78A0EB580CA7AF2BCE610A7' }
    @{ Name = 'v8192.bin'; Bytes = 82037; Unit = 8192; Hash = '8A21C1294788F4C022C3FA79F4D1644B8925EFEFEC64876EB290265FEF5EC45C' }
    @{ Name = 'zstd.cmp'; Bytes = 4194441; Unit = 4194304; Hash = '43CCE90A23F57A4162B1FA861396B6F2EC0FB78616BA1F396208185F319F7D32' }
    @{ Name = 'v16384.bin'; Bytes = 4227189; Unit = 16384; Hash = 'FCDFF3DBF0C76D8BE2FFA52C66390D098BF0C76F709C82160AAD561F889D0DFE' }
)
# The combined fixture keeps the same bytes and adds fs-verity to the compressed files.
$merkle = @{
    'lz4.cmp' = 1024
    'lz4hc.cmp' = 8192
    'lzo.cmp' = 2048
    'lzorle.cmp' = 4096
    'zstd.cmp' = 16384
}
$buffer = [byte[]]::new(257)
$reads = 0
$rounds = 0
$sha = [Security.Cryptography.SHA256]::Create()
try {
    foreach ($file in $files) {
        $path = Join-Path $mount.Root $file.Name
        if ((Get-Item -LiteralPath $path).Length -ne $file.Bytes) { throw "Size mismatch for $path" }
        $file.Data = [IO.File]::ReadAllBytes($path)
        $digest = [BitConverter]::ToString($sha.ComputeHash($file.Data)).Replace('-', '')
        if ($digest -cne $file.Hash) { throw "SHA-256 mismatch for $path" }
        if (!$file.Unit) { continue }
        $file.Stream = [IO.FileStream]::new($path, [IO.FileMode]::Open, [IO.FileAccess]::Read,
            [IO.FileShare]::Read, 1, [IO.FileOptions]::RandomAccess)
        $file.Offsets = @(0, ($file.Unit - 37), (32768 - 37), ($file.Bytes - 173),
            ($file.Bytes - 17), $file.Bytes, ($file.Bytes + 1))
        # SHA-512 with 16 KiB hash blocks has 256 data digests per leaf.
        if ($file.Name -eq 'v16384.bin') { $file.Offsets += (256 * 16384 - 37) }
        if ($Combined -and $merkle.ContainsKey($file.Name)) {
            # Cross the first verification boundary and the next leaf, if present.
            $block = $merkle[$file.Name]
            $digestBytes = if ($file.Name -in 'lzorle.cmp','zstd.cmp') { 64 } else { 32 }
            $leafSpan = [int]($block * $block / $digestBytes)
            foreach ($boundary in $block, $leafSpan) {
                if ($boundary -lt $file.Bytes -and ($boundary - 37) -notin $file.Offsets) {
                    $file.Offsets += ($boundary - 37)
                }
            }
        }
        $rounds = [Math]::Max($rounds, $file.Offsets.Count)
    }

    # Compare independent FileStream seeks with the hash-checked bytes.
    for ($i = 0; $i -lt $rounds; ++$i) {
        foreach ($file in $files) {
            if (!$file.Unit -or $i -ge $file.Offsets.Count) { continue }
            $offset = $file.Offsets[$i]
            $null = $file.Stream.Seek($offset, [IO.SeekOrigin]::Begin)
            $read = $file.Stream.Read($buffer, 0, $buffer.Length)
            $expected = [Math]::Min($buffer.Length, [Math]::Max(0, $file.Bytes - $offset))
            if ($read -ne $expected) { throw "Read length mismatch for $($file.Name) at $offset" }
            for ($j = 0; $j -lt $read; ++$j) {
                if ($buffer[$j] -ne $file.Data[$offset + $j]) {
                    throw "Data mismatch for $($file.Name) at $($offset + $j)"
                }
            }
            ++$reads
        }
    }
} finally {
    foreach ($file in $files) {
        if ($file.ContainsKey('Stream')) { $file.Stream.Dispose() }
    }
    $sha.Dispose()
}
$mode = if ($Combined) { 'fs-verity on compressed files' } else { 'compression and fs-verity' }
"PASS 16 KiB F2FS $mode. $($files.Count) hashes and sizes, $reads interleaved range and EOF reads, write denial."
