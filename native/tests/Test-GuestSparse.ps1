# SPDX-License-Identifier: GPL-3.0-only
# Query only the known disposable F2FS volumes. The copy goes to guest NTFS.
[CmdletBinding(DefaultParameterSetName='Standard')]
param(
    [Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'R',
    [Parameter(ParameterSetName='Replay')][switch]$Replay,
    [Parameter(ParameterSetName='ExternalHole')][switch]$ExternalHole
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mode = @{}
if ($Replay) { $mode.Replay = $true }
if ($ExternalHole) { $mode.ExternalHole = $true }
$m = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if (!$m.PartitionReadOnly -or $m.WriteOpenDeniedWin32 -notin 5,19) { throw 'Wrong partition protection.' }

if (!('F2FSwinTests.Sparse' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
namespace F2FSwinTests {
    public static class Sparse {
        [StructLayout(LayoutKind.Sequential)]
        struct CopyOptions {
            public uint Size, Flags;
            public IntPtr Cancel, Progress, Context;
        }
        [DllImport("kernel32.dll", ExactSpelling=true, CharSet=CharSet.Unicode)]
        static extern int CopyFile2(string from, string to, ref CopyOptions options);
        [DllImport("kernel32.dll", ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        static extern uint GetCompressedFileSizeW(string path, out uint high);
        [DllImport("kernel32.dll", ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        static extern bool GetVolumeInformationW(string root, IntPtr name, uint capacity, out uint serial,
            out uint maximum, out uint flags, IntPtr format, uint length);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool DeviceIoControl(SafeFileHandle file, uint code, long[] input, uint inSize,
            [Out] long[] output, uint outSize, out uint bytes, IntPtr overlapped);

        static void Require(bool ok, string message) {
            if (!ok) throw new IOException(message);
        }

        static long[] Query(FileStream stream, long start, long length, int records,
                            int error = 0, uint capacity = 64, uint inputBytes = 16) {
            long[] pairs = new long[8];
            uint bytes;
            bool ok = DeviceIoControl(stream.SafeFileHandle, 0x940cf, new long[]{start, length},
                inputBytes, pairs, capacity, out bytes, IntPtr.Zero);
            int code = ok ? 0 : Marshal.GetLastWin32Error();
            Require(code == error && bytes == records * 16, "Range at " + start +
                " returned Win32 " + code + ", bytes " + bytes + ", expected " + error + "/" + (records * 16));
            return pairs;
        }

        public static long Storage(string path) {
            uint high;
            uint low = GetCompressedFileSizeW(path, out high);
            Require(low != uint.MaxValue, "Cannot query allocated size " + Marshal.GetLastWin32Error());
            return ((long)high << 32) | low;
        }

        public static void Check(string path, long first, long last, int tail, int prefix = 4096) {
            uint serial, max, flags;
            Require(GetVolumeInformationW(Path.GetPathRoot(path), IntPtr.Zero, 0, out serial, out max,
                    out flags, IntPtr.Zero, 0) && (flags & 0x80040) == 0x80040, "Missing volume flags");
            Require((File.GetAttributes(path) & FileAttributes.SparseFile) != 0, "Missing sparse flag");
            long allocated = Storage(path);
            long expected = prefix + ((tail + 4095L) / 4096) * 4096;
            Require(allocated == expected, "Reported storage " + allocated);
            using (FileStream f = File.OpenRead(path)) {
                Require(f.Length == last + tail, "Length");
                long[] ranges = Query(f, 0, long.MaxValue, 2);
                Require(ranges[0] == first && ranges[1] == prefix && ranges[2] == last &&
                        ranges[3] == tail, "Full ranges");
                Query(f, first + prefix, last - first - prefix, 0);
                Query(f, f.Length, 1, 0);
                Query(f, 0, 0, 0);
                ranges = Query(f, last - 13, 17, 1);
                Require(ranges[0] == last && ranges[1] == 4, "Unaligned window");
                ranges = Query(f, 0, f.Length, 1, 234, 16);
                Require(ranges[0] == first && ranges[1] == prefix, "Overflow prefix");
                long next = ranges[0] + ranges[1];
                ranges = Query(f, next, f.Length - next, 1, 0, 16);
                Require(ranges[0] == last && ranges[1] == tail, "Continuation");
                Query(f, -1, 1, 0, 87);
                Query(f, 0, -1, 0, 87);
                Query(f, long.MaxValue, 1, 0, 87);
                Query(f, 0, 1, 0, 87, 16, 15);
                Query(f, 0, 1, 0, 122, 15);
                Require(f.Position == 0, "Query changed position");
                Console.WriteLine("PASS {0} {1} bytes, allocated {2}, ranges {3}+{4} {5}+{6}",
                                  path, f.Length, allocated, first, prefix, last, tail);
            }
        }

        public static void Dense(string path) {
            Require((File.GetAttributes(path) & FileAttributes.SparseFile) == 0, "False sparse flag");
            using (FileStream f = File.OpenRead(path)) {
                long[] ranges = Query(f, 0, f.Length, f.Length == 0 ? 0 : 1);
                Require(ranges[0] == 0 && ranges[1] == f.Length, "Dense coverage");
            }
        }

        public static void Copy(string from, string to) {
            CopyOptions opt = new CopyOptions();
            opt.Size = (uint)Marshal.SizeOf(typeof(CopyOptions));
            opt.Flags = 0x20000001; // ENABLE_SPARSE_COPY | FAIL_IF_EXISTS
            int status = CopyFile2(from, to, ref opt);
            if (status < 0) Marshal.ThrowExceptionForHR(status);
            Require((File.GetAttributes(to) & FileAttributes.SparseFile) != 0, "Lost sparse flag");
            using (FileStream source = File.OpenRead(from))
            using (FileStream copy = File.OpenRead(to)) {
                Require(source.Length == copy.Length, "Copy size");
                long[] runs = Query(copy, 0, copy.Length, 2);
                Require(runs[0] == 0 && runs[1] >= 4096 && runs[1] <= 131072 &&
                        runs[2] >= copy.Length - 131072 && runs[2] <= (5L << 30) &&
                        runs[3] >= copy.Length - runs[2] && runs[3] <= 131072, "NTFS ranges");
                for (int i = 0; i < 4; i += 2) {
                    source.Position = copy.Position = runs[i];
                    long end = Math.Min(copy.Length, runs[i] + runs[i + 1]);
                    while (source.Position < end) {
                        int a = source.ReadByte();
                        Require(a >= 0 && a == copy.ReadByte(), "Copy data");
                    }
                }
                Console.WriteLine("PASS NTFS ranges {0}+{1} {2}+{3}, allocated bytes match",
                                  runs[0], runs[1], runs[2], runs[3]);
            }
            // NTFS may initially report zero while cached writes are outstanding.
            // Check the allocation after verifying both runs and their contents.
            long allocated = Storage(to);
            for (int retry = 0; allocated == 0 && retry < 30; ++retry) {
                System.Threading.Thread.Sleep(100);
                allocated = Storage(to);
            }
            Console.WriteLine("CopyFile2 NTFS storage {0} bytes", allocated);
            Require(allocated > 0 && allocated <= 256 * 1024, "Lost sparse layout");
        }
    }
}
'@
}
$folder = if ($ExternalHole) { Join-Path $m.Root 'folder' } else { $m.Root }
$files = @(Get-ChildItem -LiteralPath $folder -File -Force | Where-Object { $_.Attributes -band [IO.FileAttributes]::SparseFile })
if ($ExternalHole) {
    if ($m.Label -cne 'F2FS-RO' -or $files.Count -ne 1 -or $files[0].Name -cne 'large.bin') {
        throw 'Wrong external hole listing.'
    }
    $source = Join-Path $folder 'large.bin'
    [F2FSwinTests.Sparse]::Check($source, 0, 3001*4096, 327*4096, 3000*4096)
    [F2FSwinTests.Sparse]::Dense((Join-Path $folder 'zeroes.bin'))
    $digest = (Get-FileHash -Algorithm SHA256 -LiteralPath $source).Hash
    if ($digest -ne 'ca234fe9b4adbd8ea90ed0ffc805beb367346af672df29953bbabea40e20d03d') {
        throw 'Unexpected external hole contents.'
    }
    'PASS external hole file SHA-256 and dense zero-filled file.'
} elseif ($Replay) {
    if ($m.Label -cne 'F2FS-REPLAY' -or $files.Count -ne 2) { throw 'Wrong replay listing.' }
    [F2FSwinTests.Sparse]::Check(($m.Root+'large.bin'), 4100L*4096, 2300100L*4096, 9)
    [F2FSwinTests.Sparse]::Check(($m.Root+'fresh.bin'), 3100L*4096, 2350100L*4096, 9)
    [F2FSwinTests.Sparse]::Dense(($m.Root+'packed.zst'))
} else {
    if ($files.Count -ne 1 -or $files[0].Name -cne 'sparse.bin') { throw 'Wrong sparse listing.' }
    $source = $m.Root + 'sparse.bin'
    [F2FSwinTests.Sparse]::Check($source, 0, 5GB, 154)
    [F2FSwinTests.Sparse]::Dense(($m.Root+'tiny.txt'))
    [F2FSwinTests.Sparse]::Dense(($m.Root+'empty.txt'))
    $lab = Get-Item -LiteralPath (Join-Path $env:ProgramFiles 'F2FSwinLab')
    $drive = [IO.DriveInfo]::new($lab.PSDrive.Root)
    if ($lab.Attributes -band [IO.FileAttributes]::ReparsePoint -or $drive.DriveFormat -ne 'NTFS' -or
        $drive.AvailableFreeSpace -lt 6GB) { throw 'Expected the guest NTFS lab with 6 GiB free.' }
    $target = Join-Path $lab.FullName ('sparse-' + [guid]::NewGuid().ToString('N') + '.tmp')
    if (Test-Path -LiteralPath $target) { throw 'Unexpected target.' }
    try {
        [F2FSwinTests.Sparse]::Copy($source, $target)
    } finally {
        if (Test-Path -LiteralPath $target) {
            $copy = Get-Item -LiteralPath $target -Force
            if ($copy.DirectoryName -ne $lab.FullName -or $copy.Name -notmatch '^sparse-[0-9a-f]{32}\.tmp$' -or
                $copy.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected copy path.' }
            Remove-Item -LiteralPath $target -Force
        }
    }
}
'PASS sparse attributes, allocated ranges, short buffers, invalid windows and write denial.'
