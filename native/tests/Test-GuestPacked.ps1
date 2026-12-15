# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [switch]$Plain)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
if ($Plain) {
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -PlainSsa
    $label = 'F2FS-PLAIN'
} else {
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -PackedSsa
    $label = 'F2FS-PACKED'
}
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne $label -or
    !$mount.PartitionReadOnly -or $mount.WriteOpenDeniedWin32 -notin 5,19) {
    throw "Expected the dedicated read-only $label test volume with write access denied."
}

if (-not ('F2FSwinTests.PackedVolume' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;

namespace F2FSwinTests
{
    public static class PackedVolume
    {
        private const uint FileReadOnlyVolume = 0x00080000;

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool GetDiskFreeSpaceW(string root, out uint sectorsPerCluster,
            out uint bytesPerSector, out uint freeClusters, out uint totalClusters);

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool GetVolumeInformationW(string root, IntPtr label, uint labelSize,
            out uint serial, out uint maxNameLength, out uint flags, IntPtr fsName, uint fsNameSize);

        public static ulong ReadOnlyAllocationUnit(string root)
        {
            uint serial, maxNameLength, flags;
            if (!GetVolumeInformationW(root, IntPtr.Zero, 0, out serial, out maxNameLength, out flags, IntPtr.Zero, 0))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "GetVolumeInformationW");
            if ((flags & FileReadOnlyVolume) == 0)
                throw new IOException("Expected FILE_READ_ONLY_VOLUME in filesystem attributes.");

            uint sectorsPerCluster, bytesPerSector, freeClusters, totalClusters;
            if (!GetDiskFreeSpaceW(root, out sectorsPerCluster, out bytesPerSector, out freeClusters, out totalClusters))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "GetDiskFreeSpaceW");
            return (ulong)sectorsPerCluster * bytesPerSector;
        }
    }
}
'@
}

$block = 16384
$reportedUnit = [F2FSwinTests.PackedVolume]::ReadOnlyAllocationUnit($mount.Root)
if ($reportedUnit -ne $block) { throw "Expected a $block byte allocation unit, got $reportedUnit" }

# Expected values agree with the hashes verified on ARM64 Linux 7.3.8.
$files = @(
    @{ Name = 'bulk.bin'; Bytes = 35651721; Hash = '01951F373F912E97CDDC6BA7FA7FB55148E4DBDE89712DA15C79B3D5FD45D721' }
    @{ Name = 'short.txt'; Bytes = 20; Hash = 'F326C32D6D800983B85FB59427880B294F74866A9B87E84E545C3E9A5D0280A3' }
    @{ Name = 'sub\nested.txt'; Bytes = 22; Hash = 'BB70FFD267283E2EC6F326F2E8F66DA6B6E7E6F47C67E07FEFF8C571D65421C1' }
    @{ Name = 'empty.bin'; Bytes = 0; Hash = 'E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855' }
)
foreach ($file in $files) {
    $path = Join-Path $mount.Root $file.Name
    if ((Get-Item -LiteralPath $path).Length -ne $file.Bytes) { throw "Size mismatch for $path" }
    if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $file.Hash) { throw "SHA-256 mismatch for $path" }
}

$bulk = $files[0]
$bulkPath = Join-Path $mount.Root $bulk.Name
# The first four segments have closed SSA records. Page 2048 begins a
# current segment whose summary comes from the checkpoint.
$offsets = @(0, ($block - 37), (512 * $block - 37), (1024 * $block - 37),
    (1536 * $block - 37), (2048 * $block - 37), (2176 * $block - 37),
    ($bulk.Bytes - 17), $bulk.Bytes, ($bulk.Bytes + 31))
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
"PASS $label with 16 KiB allocation units. Four hashes and sizes, $($offsets.Count) boundary or EOF reads, read-only volume flag and write denial."
