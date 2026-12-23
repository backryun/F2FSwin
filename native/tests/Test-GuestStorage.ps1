# SPDX-License-Identifier: GPL-3.0-only
# Expected block counts come from the data slots in the Linux fixtures.
[CmdletBinding(DefaultParameterSetName='Lz4')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [Parameter(ParameterSetName='Clusters')][switch]$Clusters,
    [Parameter(ParameterSetName='Wide')][switch]$Wide,
    [Parameter(ParameterSetName='Combined')][switch]$Combined
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$block = 4096
if ($Wide -or $Combined) {
    $block = 16384
    $mode = if ($Combined) { @{ Combined = $true } } else { @{ Wide = $true } }
    $files = @{ 'lz4.cmp'=4; 'lz4hc.cmp'=3; 'lzo.cmp'=2; 'lzorle.cmp'=2; 'zstd.cmp'=4 }
} elseif ($Clusters) {
    $mode = @{ Clusters = $true }
    $files = @{
        'lz4-2.cmp'=2; 'lz4-3.cmp'=3; 'lz4-4.cmp'=6; 'lz4-5.cmp'=71
        'lz4-6.cmp'=59; 'lz4-7.cmp'=118; 'lz4-8.cmp'=557; 'deep.lz4'=26
        'lz4hc-3.cmp'=2; 'lz4hc-9.cmp'=29; 'lz4hc-12.cmp'=232; 'lz4hc-16.cmp'=232
        'zstd-2.cmp'=2; 'zstd-5.cmp'=30; 'zstd-8.cmp'=553
    }
} else {
    $mode = @{ Lz4 = $true }
    $files = @{ 'deep.lz4'=832; 'mixed.lz4'=11; 'unchecked.lz4'=1 }
}
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS') { throw 'Wrong volume.' }
if (!('F2FSwinTests.Storage' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests {
    public static class Storage {
        [DllImport("kernel32.dll", ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        static extern uint GetCompressedFileSizeW(string path, out uint high);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int type,
                                                        [Out] byte[] output, uint size);
        public static void Check(string path, long bytes) {
            uint high;
            uint low = GetCompressedFileSizeW(path, out high);
            if (low == uint.MaxValue) throw new Win32Exception();
            long actual = ((long)high << 32) | low;
            using (var stream = File.OpenRead(path)) {
                byte[] info = new byte[16];
                if (!GetFileInformationByHandleEx(stream.SafeFileHandle, 8, info, 16))
                    throw new Win32Exception();
                long byHandle = BitConverter.ToInt64(info, 0);
                if (bytes != actual || bytes != byHandle || BitConverter.ToUInt16(info, 8) != 0)
                    throw new IOException(path + " expected " + bytes + ", path " + actual + ", handle " + byHandle);
                if (stream.Length <= bytes || stream.Seek(-1, SeekOrigin.End) != stream.Length - 1 ||
                    stream.ReadByte() < 0 || stream.ReadByte() != -1)
                    throw new IOException("Size query changed logical EOF " + path);
            }
        }
    }
}
'@
}
foreach ($file in $files.Keys) {
    [F2FSwinTests.Storage]::Check(($mount.Root + $file), ($block * $files[$file]))
}
"PASS $($PSCmdlet.ParameterSetName) $($files.Count) on-disk sizes by path and handle, logical EOF."
