# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [ValidatePattern('^[D-W]$')][string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$letters = 0..3 | ForEach-Object { [string][char]([int][char]$Letter + $_) }
if (-not ('F2FSwinTests.Orphans' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Orphans
    {
        [StructLayout(LayoutKind.Sequential)]
        private struct FileId { public int Size, Type; public long Low, High; }
        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern SafeFileHandle OpenFileById(SafeFileHandle volume, ref FileId id,
            uint access, uint share, IntPtr security, uint flags);

        public static void Check(SafeFileHandle volume, int ino, long expectedLength)
        {
            FileId id = new FileId { Size = Marshal.SizeOf(typeof(FileId)), Low = ino };
            using (SafeFileHandle handle = OpenFileById(volume, ref id, 0x80000000, 7, IntPtr.Zero, 0))
            {
                if (handle.IsInvalid)
                {
                    int error = Marshal.GetLastWin32Error();
                    if (expectedLength < 0 && error == 2) return;
                    throw new IOException("OpenFileById " + ino + " returned " + error);
                }
                if (expectedLength < 0) throw new IOException("Opened orphan " + ino);
                using (FileStream stream = new FileStream(handle, FileAccess.Read))
                    if (stream.Length != expectedLength) throw new IOException("Wrong file ID " + ino);
            }
        }
    }
}
'@
}

$expected = @{
    'keep.txt' = @(25, 'e492b43ff536c18b75457e1080ecf1a017d67023d3521596e209ac0656988968')
    'added.txt' = @(34, '98f9b141c809a046bd100f839680d6f088bd46f59f272e47b6f0faf702c4b30f')
}
foreach ($i in 0,1) {
    $case = @('Small','Wide')[$i]
    $block = @(4096,16384)[$i]
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[$i] -Orphans $case
    if ($mount.Label -cne "ORPHAN-$block" -or !$mount.PartitionReadOnly -or
        $mount.WriteOpenDeniedWin32 -notin 5,19) { throw "Unexpected $case volume or write access." }
    foreach ($round in 1,2) {
        $names = @(Get-ChildItem -LiteralPath $mount.Root -Force | ForEach-Object { $_.Name })
        if (Compare-Object -ReferenceObject @($expected.Keys) -DifferenceObject $names -CaseSensitive) {
            throw "Unexpected $case listing on enumeration $round"
        }
    }
    foreach ($name in $expected.Keys) {
        $path = Join-Path $mount.Root $name
        $copy = [IO.Path]::GetTempFileName()
        try {
            [IO.File]::Copy($path, $copy, $true)
            if ((Get-Item -LiteralPath $copy).Length -ne $expected[$name][0] -or
                (Get-FileHash -LiteralPath $copy -Algorithm SHA256).Hash -ne $expected[$name][1]) {
                throw "Recovered size or SHA-256 mismatch for $name"
            }
        } finally {
            Remove-Item -LiteralPath $copy -Force
        }
    }
    $last = @(2045,4097)[$i]
    $stream = [IO.File]::OpenRead((Join-Path $mount.Root 'keep.txt'))
    try {
        [F2FSwinTests.Orphans]::Check($stream.SafeFileHandle, 4, 25)
        foreach ($ino in 5..$last) { [F2FSwinTests.Orphans]::Check($stream.SafeFileHandle, $ino, -1) }
        [F2FSwinTests.Orphans]::Check($stream.SafeFileHandle, ($last + 1), 34)
    } finally {
        $stream.Dispose()
    }
    "PASS $block bytes, $($last - 4) orphan IDs denied, two live IDs, copies, listings, write denial."
}
& "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[2] -Orphans Conflict
& "$PSScriptRoot\Test-GuestRecovery.ps1" -VMId $VMId -Letter $letters[3]
