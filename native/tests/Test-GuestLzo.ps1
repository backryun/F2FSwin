# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Lzo
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-LZO' -or !$mount.PartitionReadOnly) {
    throw 'Expected the dedicated read-only F2FS LZO test volume.'
}

# Keep these hashes tied to the Linux 7.3.8 payloads checked by make_lzo_fixture.py.
$files = @(
    @{Name='lzo-2.cmp'; Cluster=16KB; Size=49955;
        Hash='28524c168c345c944599a5d691a556badb3e13272409ce56f87502f927fdcee9'}
    @{Name='lzo-8.cmp'; Cluster=1MB; Size=1048576;
        Hash='67a07043ef7c3170b690106d93e8f8ab2c815a15588a32d9d9236e0a42940063'}
    @{Name='lzorle-2.cmp'; Cluster=16KB; Size=16384;
        Hash='4d75a13934288d52b118602eb62d64bc4277992ac9709cfa80ea508ee6891bd2'}
    @{Name='lzorle-8.cmp'; Cluster=1MB; Size=3146531;
        Hash='ea73646ceebfbbb4c581316719ddf29bf48c8d3728d69bfdb5def7acf430d503'}
    @{Name='rle-zero.cmp'; Cluster=16KB; Size=16384;
        Hash='4fe7b59af6de3b665b67788cc2f99892ab827efae3a467342b3bb4e3bc8e5bfe'}
    @{Name='tiny.txt'; Cluster=0; Size=46;
        Hash='b4ef91e3ddde411bf29cc346a22786b7a9763ceb57a6396145d445bc0ec1f591'}
)
$totalBytes = 0
$totalSeeks = 0
$sha256 = [Security.Cryptography.SHA256]::Create()
try {
    foreach ($expected in $files) {
        $name = $expected.Name
        $source = Join-Path $mount.Root $name
        $size = $expected.Size
        if ([IO.FileInfo]::new($source).Length -ne $size) { throw "Unexpected size for $name." }
        $data = [IO.File]::ReadAllBytes($source)
        $hash = [BitConverter]::ToString($sha256.ComputeHash($data)).Replace('-', '')
        if ($data.Length -ne $size -or $hash -ine $expected.Hash) { throw "SHA-256 mismatch for $name." }

        # Use an independent handle and compare partial reads with the verified file bytes.
        # Start at EOF and read backwards through the file's cluster boundaries.
        $offsets = @([Math]::Max(0, $size - 97), 0, $size)
        if ($expected.Cluster) {
            $offsets += 4096 - 31
            for ($edge = $expected.Cluster; $edge -lt $size; $edge += $expected.Cluster) {
                $offsets += $edge - 31
            }
        }
        $offsets = @($offsets | Sort-Object -Unique -Descending)
        $stream = [IO.FileStream]::new($source, [IO.FileMode]::Open, [IO.FileAccess]::Read,
            [IO.FileShare]::Read, 1, [IO.FileOptions]::RandomAccess)
        try {
            $buffer = [byte[]]::new(257)
            foreach ($offset in $offsets) {
                if ($stream.Seek($offset, [IO.SeekOrigin]::Begin) -ne $offset) { throw "Seek failed for $name." }
                $count = 0
                while ($count -lt $buffer.Length) {
                    $read = $stream.Read($buffer, $count, $buffer.Length - $count)
                    if (!$read) { break }
                    $count += $read
                }
                if ($count -ne [Math]::Min($buffer.Length, $size - $offset) -or
                    [Convert]::ToBase64String($buffer, 0, $count) -cne
                        [Convert]::ToBase64String($data, $offset, $count)) {
                    throw "Read mismatch for $name at offset $offset."
                }
            }
        } finally { $stream.Dispose() }

        if ($expected.Cluster) {
            $writeOpen = $null
            $denied = 0
            try {
                $writeOpen = [IO.File]::Open($source, [IO.FileMode]::Open, [IO.FileAccess]::Write)
            } catch {
                $denied = $_.Exception.GetBaseException().HResult -band 65535
                if ($denied -notin 5, 19) { throw }
            } finally {
                if ($writeOpen) { $writeOpen.Dispose() }
            }
            if (!$denied) { throw "Unexpected write access for $name." }
        }
        $totalBytes += $size
        $totalSeeks += $offsets.Count
        "PASS $name $size bytes, SHA-256 and $($offsets.Count) seek reads"
    }
} finally { $sha256.Dispose() }
"PASS F2FS LZO and LZO-RLE, $($files.Count) files, $totalBytes bytes, $totalSeeks seek reads, write access denied"
