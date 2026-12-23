# SPDX-License-Identifier: GPL-3.0-only
# Time cold sequential reads of the --scattered bulk disk. Windows never reads
# ahead on an open for random access, which serves as the control.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][string]$Manifest,
    [string]$Letter = 'T',
    [ValidateRange(1,5)][int]$Rounds = 1
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$disk = Get-Content -LiteralPath $Manifest -Raw -Encoding UTF8 | ConvertFrom-Json
$file = $disk.files.'bulk.bin'
if ($disk.partition_sha256 -cne '6f6c78308bff4754f868ef3586b121c315c56ca04ba3cd89fc27a27bac98ee0e' -or
    $disk.chunk_bytes -ne 1MB -or $file.size -ne 4GB + 12345 -or $file.chunks.Count -ne 4097 -or
    @($file.chunks -cnotmatch '^[0-9a-f]{64}$').Count) {
    throw 'Use the manifest of the pinned --scattered image.'
}
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Bulk
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-BULK') {
    throw 'Unexpected volume.'
}
if (!('F2FSwinTests.ReadAhead' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class ReadAhead
    {
        private const int MiB = 1048576, Span = 64;
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inSize,
            IntPtr output, uint size, out uint used, IntPtr overlapped);
        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        private struct Privilege { public int Count; public long Luid; public int Attributes; }
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool OpenProcessToken(IntPtr process, uint access, out SafeFileHandle token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool LookupPrivilegeValueW(string system, string name, out long luid);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool AdjustTokenPrivileges(SafeFileHandle token, bool disableAll, ref Privilege state,
            uint length, IntPtr previous, IntPtr returned);

        // FSCTL_LOCK_VOLUME needs this for the rest of the process.
        private static void EnableVolumeLock()
        {
            SafeFileHandle token;
            if (!OpenProcessToken(Process.GetCurrentProcess().Handle, 0x28, out token))
                throw new IOException("OpenProcessToken failed.");
            using (token)
            {
                var state = new Privilege { Count = 1, Attributes = 2 };
                if (!LookupPrivilegeValueW(null, "SeManageVolumePrivilege", out state.Luid) ||
                    !AdjustTokenPrivileges(token, false, ref state, 0, IntPtr.Zero, IntPtr.Zero) ||
                    Marshal.GetLastWin32Error() != 0) throw new IOException("SeManageVolumePrivilege is missing.");
            }
        }

        private static int Control(SafeFileHandle volume, uint code)
        {
            uint used;
            return DeviceIoControl(volume, code, IntPtr.Zero, 0, IntPtr.Zero, 0, out used, IntPtr.Zero) ?
                0 : Marshal.GetLastWin32Error();
        }

        // Dismount to drop every cached page. Return how often the lock was refused.
        private static int Remount(string root)
        {
            using (SafeFileHandle volume = CreateFileW(@"\\.\" + root.Substring(0, 2), 0x80000000, 3,
                                                       IntPtr.Zero, 3, 0, IntPtr.Zero))
            {
                if (volume.IsInvalid) throw new IOException("Volume open failed, Win32 " + Marshal.GetLastWin32Error());
                int error, refused = 0;
                while ((error = Control(volume, 0x00090018)) != 0 && refused < 1000)
                {
                    ++refused;
                    Thread.Sleep(1);
                }
                if (error != 0 || (error = Control(volume, 0x00090020)) != 0 ||
                    (error = Control(volume, 0x0009001C)) != 0) throw new IOException("Remount failed, Win32 " + error);
                return refused;
            }
        }

        private static FileStream Open(string root, FileOptions options)
        {
            return new FileStream(root + "bulk.bin", FileMode.Open, FileAccess.Read, FileShare.Read, 1, options);
        }

        private static void Check(SHA256 sha, byte[] buf, int offset, int length, string expected)
        {
            string hash = BitConverter.ToString(sha.ComputeHash(buf, offset, length)).Replace("-", "");
            if (!String.Equals(hash, expected, StringComparison.OrdinalIgnoreCase)) throw new IOException("Wrong data.");
        }

        private static double Sequential(string root, string[] hashes, byte[] buf, int first, int request,
                                         FileOptions options)
        {
            Remount(root);
            double seconds;
            using (FileStream file = Open(root, options))
            {
                file.Position = (long)first * MiB;
                Stopwatch clock = Stopwatch.StartNew();
                for (int pos = 0; pos < buf.Length; pos += request)
                    if (file.Read(buf, pos, request) != request) throw new EndOfStreamException();
                seconds = clock.Elapsed.TotalSeconds;
            }
            using (var sha = new SHA256Cng())
                for (int i = 0; i < Span; ++i) Check(sha, buf, i * MiB, MiB, hashes[first + i]);
            return Span / seconds;
        }

        // Mean time in microseconds of the same shuffled reads.
        private static double Shuffled(string root, int request, int count, FileOptions options)
        {
            Remount(root);
            var random = new Random(7);
            int[] order = Enumerable.Range(0, 128 * MiB / request).OrderBy(x => random.Next()).Take(count).ToArray();
            byte[] buf = new byte[request];
            using (FileStream file = Open(root, options))
            {
                Stopwatch clock = Stopwatch.StartNew();
                foreach (int slot in order)
                {
                    file.Position = 3968L * MiB + (long)slot * request;
                    if (file.Read(buf, 0, request) != request) throw new EndOfStreamException();
                }
                return clock.Elapsed.TotalMilliseconds * 1000 / count;
            }
        }

        // Read-ahead must stop at the end of the file.
        private static void Tail(string root, string[] hashes)
        {
            const int request = 4096, tail = 12345;
            byte[] buf = new byte[2 * MiB + tail + request];
            Remount(root);
            using (FileStream file = Open(root, FileOptions.None))
            using (var sha = new SHA256Cng())
            {
                file.Position = 4094L * MiB;
                int pos = 0, n;
                while ((n = file.Read(buf, pos, request)) != 0) pos += n;
                if (pos != 2 * MiB + tail) throw new IOException("Wrong length at EOF.");
                for (int i = 0; i < 2; ++i) Check(sha, buf, i * MiB, MiB, hashes[4094 + i]);
                Check(sha, buf, 2 * MiB, tail, hashes[4096]);
            }
        }

        // Close several streams while Windows reads ahead, then lock at once.
        private static void CloseAndLock(string root, int count)
        {
            int refused = 0, longest = 0;
            for (int i = 0; i < count; ++i)
            {
                Exception failure = null;
                var threads = new Thread[4];
                for (int t = 0; t < threads.Length; ++t)
                {
                    int part = t, round = i;
                    threads[t] = new Thread(() =>
                    {
                        try
                        {
                            byte[] buf = new byte[65536];
                            using (FileStream file = Open(root, part % 2 == 0 ? FileOptions.None : FileOptions.SequentialScan))
                            {
                                file.Position = (3968L + 32 * part + round % 28) * MiB;
                                for (int n = 0; n < 4 + (round + part) % 13; ++n)
                                    if (file.Read(buf, 0, buf.Length) != buf.Length) throw new EndOfStreamException();
                            }
                        }
                        catch (Exception e) { failure = e; }
                    });
                }
                foreach (Thread thread in threads) thread.Start();
                foreach (Thread thread in threads) thread.Join();
                if (failure != null) throw new IOException("Reading failed.", failure);
                int tries = Remount(root);
                if (tries != 0) ++refused;
                longest = Math.Max(longest, tries);
            }
            Console.WriteLine("Lock after closing 4 streams: refused {0} of {1} times, at most {2} retries",
                refused, count, longest);
        }

        private static double Median(double[] values)
        {
            Array.Sort(values);
            return values[values.Length / 2];
        }

        public static void Run(string root, string[] hashes, int rounds)
        {
            EnableVolumeLock();
            var modes = new[] { FileOptions.None, FileOptions.SequentialScan, FileOptions.RandomAccess };
            int[] first = { 512, 3968 }, sizes = { 4096, 65536, 131072 };
            byte[] buf = new byte[Span * MiB];
            for (int i = 0; i < buf.Length; i += 4096) buf[i] = 1;
            bool slow = false;
            Console.WriteLine("Median of {0}, MiB/s     default  sequential  random access", rounds);
            foreach (int start in first)
                foreach (int size in sizes)
                {
                    var speed = new[] { new double[rounds], new double[rounds], new double[rounds] };
                    for (int r = 0; r < rounds; ++r)
                        for (int m = 0; m < 3; ++m)
                            speed[(m + r) % 3][r] = Sequential(root, hashes, buf, start, size, modes[(m + r) % 3]);
                    double[] median = speed.Select(Median).ToArray();
                    Console.WriteLine("{0} {1,3} KiB        {2,10:F1} {3,11:F1} {4,14:F1}",
                        start == 512 ? "linear" : "split ", size / 1024, median[0], median[1], median[2]);
                    // Small reads gain the most. A factor of two leaves room for noise.
                    if (size == 4096) slow |= Math.Min(median[0], median[1]) < 2 * median[2];
                }
            foreach (int size in new[] { 4096, 65536 })
            {
                int count = size == 4096 ? 3000 : 800;
                var time = new[] { new double[rounds], new double[rounds] };
                for (int r = 0; r < rounds; ++r)
                    for (int m = 0; m < 2; ++m)
                        time[(m + r) % 2][r] = Shuffled(root, size, count, (m + r) % 2 == 0 ? modes[0] : modes[2]);
                Console.WriteLine("Shuffled {0,2} KiB: default {1:F1} us, random access {2:F1} us per read",
                    size / 1024, Median(time[0]), Median(time[1]));
            }
            Tail(root, hashes);
            CloseAndLock(root, 100);
            if (slow) throw new IOException("Sequential 4 KiB reads are not faster than the control.");
        }
    }
}
'@
}
[F2FSwinTests.ReadAhead]::Run($mount.Root, [string[]]$file.chunks, $Rounds)
'PASS cold sequential reads, all MiB digests, end of file and volume lock after close.'
