# SPDX-License-Identifier: GPL-3.0-only
# Compare Windows retrieval pointers against the block layout of each fixture.
[CmdletBinding(DefaultParameterSetName='Standard')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'R',
    [Parameter(ParameterSetName='Sample')][switch]$Sample,
    [Parameter(ParameterSetName='Fragmented')][switch]$Fragmented,
    [Parameter(ParameterSetName='PackedScattered')][switch]$PackedScattered,
    [Parameter(ParameterSetName='Verity')][switch]$Verity,
    [Parameter(ParameterSetName='Clusters')][switch]$Clusters
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$kind = $PSCmdlet.ParameterSetName
$mode = @{}
if ($kind -ne 'Standard') { $mode[$kind] = $true }
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS') { throw 'Wrong volume.' }

if (!('F2FSwinTests.Extents' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests {
    public static class Extents {
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inBytes,
            IntPtr output, uint size, out uint used, IntPtr overlapped);

        static void Require(bool ok, string message) {
            if (!ok) throw new IOException(message);
        }

        // Overlap the input and output and misalign both by one byte.
        static long[] Query(FileStream file, long start, int size, int error = 0, uint input = 8) {
            IntPtr raw = Marshal.AllocHGlobal(size + 10);
            try {
                IntPtr buffer = IntPtr.Add(raw, 1);
                Marshal.WriteByte(raw, 0, 0xA5);
                Marshal.WriteByte(buffer, size, 0x5A);
                Marshal.WriteInt64(buffer, start);
                uint used;
                bool ok = DeviceIoControl(file.SafeFileHandle, 0x90073, buffer, input,
                                           buffer, (uint)size, out used, IntPtr.Zero);
                int code = ok ? 0 : Marshal.GetLastWin32Error();
                Require(error == code && used <= size, "VCN " + start + ", expected Win32 " +
                        error + ", received " + code + " and " + used + " bytes.");
                Require(Marshal.ReadByte(raw) == 0xA5 && Marshal.ReadByte(buffer, size) == 0x5A,
                        "Buffer guard overwritten.");
                if (error != 0 && error != 234) {
                    Require(used == 0, "Partial data on failure.");
                    return null;
                }
                Require(used >= 32 && used % 16 == 0, "Short extent response.");
                long[] data = new long[used / 8];
                Marshal.Copy(buffer, data, 0, data.Length);
                Require(data[0] == data.Length / 2 - 1, "Incorrect count or padding.");
                return data;
            } finally { Marshal.FreeHGlobal(raw); }
        }

        static void Count(FileStream file, long start, int expected, int error = 0,
                          uint size = 4, uint input = 8) {
            IntPtr raw = Marshal.AllocHGlobal(10);
            try {
                IntPtr buffer = IntPtr.Add(raw, 1);
                Marshal.WriteByte(raw, 0, 0xA5);
                Marshal.WriteInt64(buffer, start);
                Marshal.WriteByte(raw, 9, 0x5A);
                uint used;
                bool ok = DeviceIoControl(file.SafeFileHandle, 0x9042b, buffer, input,
                                          buffer, size, out used, IntPtr.Zero);
                int code = ok ? 0 : Marshal.GetLastWin32Error();
                Require(error == code && used == (ok ? 4 : 0), "Count at VCN " + start +
                        ", expected Win32 " + error + ", received " + code + " and " + used + " bytes.");
                Require(Marshal.ReadInt64(buffer) == (ok ? expected : start), "Incorrect count or overwrite.");
                Require(Marshal.ReadByte(raw) == 0xA5 && Marshal.ReadByte(raw, 9) == 0x5A,
                        "Count buffer guard overwritten.");
            } finally { Marshal.FreeHGlobal(raw); }
        }

        public static void Check(string root, string kind) {
            if (kind == "Verity" || kind == "Clusters") {
                using (var f = File.OpenRead(root + (kind == "Verity" ? "sha256.bin" : "lz4-8.cmp"))) {
                    Query(f, 0, 64, 50);
                    Count(f, 0, 0, 50);
                }
                return;
            }
            if (kind == "Standard") {
                using (var f = File.OpenRead(root + "sparse.bin")) {
                    Count(f, 0, 3);
                    Count(f, 1000, 2);
                    Count(f, 1310720, 1);
                    Count(f, 1310721, 0, 38);
                    Count(f, -1, 0, 87);
                    Count(f, 0, 0, 87, 4, 7);
                    Count(f, 0, 0, 122, 3);
                    long[] all = Query(f, 0, 64);
                    Require(all[0] == 3 && all[1] == 0 && all[2] == 1 && all[3] == 5633 &&
                        all[4] == 1310720 && all[5] == -1 && all[6] == 1310721 && all[7] == 5635,
                        "Incorrect sparse map.");
                    long[] hole = Query(f, 1048576, 47, 234);
                    Require(hole[0] == 1 && hole[1] == 1 && hole[2] == 1310720 && hole[3] == -1,
                        "Incorrect starting VCN inside hole.");
                    Query(f, -1, 32, 87);
                    Query(f, 0, 32, 87, 7);
                    Query(f, 0, 31, 122);
                    Query(f, 1310721, 32, 38);
                    Query(f, long.MaxValue, 32, 38);
                }
                foreach (string name in new[] { "tiny.txt", "empty.txt" })
                    using (var f = File.OpenRead(root + name)) {
                        Query(f, 0, 32, 38);
                        Count(f, 0, 0, 38);
                    }
                return;
            }
            bool wide = kind == "PackedScattered";
            using (var f = File.OpenRead(root + (wide ? "bulk.bin" : @"folder\large.bin"))) {
                if (kind == "Sample") {
                    Count(f, 0, 3);
                    Count(f, 2457, 2);
                    long[] all = Query(f, 0, 64);
                    Require(all[0] == 3 && all[1] == 0 && all[2] == 1024 && all[3] == 7168 &&
                        all[4] == 3072 && all[5] == 8704 && all[6] == 3328 && all[7] == 11776,
                        "Incorrect sample extents.");
                    long[] mid = Query(f, 2457, 32, 234);
                    Require(mid[1] == 1024 && mid[2] == 3072 && mid[3] == 8704, "Middle of run.");
                    return;
                }
                // The last page of each shuffled segment is adjacent
                // to the first page of the next shuffled segment.
                int count = wide ? 2046 : 2050;
                Count(f, 0, count);
                long at = 0;
                int total = 0;
                while (total < count) {
                    long[] data = Query(f, at, 16 + 31 * 16, count - total > 31 ? 234 : 0);
                    Require(data[1] == at && data[0] == Math.Min(count - total, 31), "Continuation.");
                    for (int j = 2; j < data.Length; j += 2, ++total) {
                        long i = wide ? at : at - 1024;
                        long next = at + 1, block;
                        if (i < 0) { block = 7168; next = 1024; }
                        else if (i == 2048) { block = wide ? 10240 : 11776; next = wide ? 2177 : 3328; }
                        else if (wide) {
                            block = 7680 + i / 512 * 512 + i % 64 * 8 + i % 512 / 64;
                            if (i % 512 == 511 && i < 2047) ++next;
                        }
                        else block = 8704 + i % 4 * 512 + i / 4;
                        Require(data[j] == next && data[j + 1] == block, "Incorrect extent " + total);
                        at = next;
                    }
                }
                Require(total == count && at == (wide ? 2177 : 3328), "Final range.");
                Query(f, at, 32, 38);
            }
        }
    }
}
'@
}
[F2FSwinTests.Extents]::Check($mount.Root, $kind)
"PASS $kind retrieval pointers, counts, read-only mount and write denial."
