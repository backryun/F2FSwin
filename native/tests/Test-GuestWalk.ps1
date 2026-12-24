# SPDX-License-Identifier: GPL-3.0-only
# Walk 688,196 names for file IDs and hard links. Measure other opens
# meanwhile, then interrupt walks by cancellation, process exit and lock.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [ValidateRange(4,32)][int]$Attempts = 12
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Walk
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-WALK' -or !$mount.PartitionReadOnly) {
    throw 'Expected the read-only volume walk fixture.'
}
if (-not ('F2FSwinTests.Walk' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Walk
    {
        private const int Aborted = 995, Denied = 5, Links = 64;
        [StructLayout(LayoutKind.Sequential)]
        private struct IoStatus { public IntPtr Status, Information; }
        [StructLayout(LayoutKind.Sequential)]
        private struct FileId { public int Size, Type; public long Low, High; }
        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int NtQueryInformationFile(SafeFileHandle file, out IoStatus io,
            [Out] byte[] data, uint length, int infoClass);
        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int RtlNtStatusToDosError(int status);
        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern SafeFileHandle OpenFileById(SafeFileHandle volume, ref FileId id,
            uint access, uint share, IntPtr security, uint flags);
        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inSize,
            IntPtr output, uint size, out uint used, IntPtr overlapped);
        [DllImport("kernel32.dll")]
        private static extern uint GetCurrentThreadId();
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern SafeWaitHandle OpenThread(uint access, bool inherit, uint threadId);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CancelSynchronousIo(SafeWaitHandle thread);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CancelIoEx(SafeFileHandle file, IntPtr overlapped);
        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        private struct Privilege { public int Count; public long Luid; public int Attributes; }
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool OpenProcessToken(IntPtr process, uint access, out SafeFileHandle token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool LookupPrivilegeValueW(string system, string name, out long luid);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool AdjustTokenPrivileges(SafeFileHandle token, bool disableAll, ref Privilege state,
            uint length, IntPtr previous, IntPtr returned);

        private static Exception Failed(int error, string what)
        {
            return new IOException(what + " failed, Win32 " + error);
        }

        // FSCTL_LOCK_VOLUME needs this for the rest of the process.
        private static void EnableVolumeLock()
        {
            SafeFileHandle token;
            if (!OpenProcessToken(Process.GetCurrentProcess().Handle, 0x28, out token))
                throw Failed(Marshal.GetLastWin32Error(), "OpenProcessToken");
            using (token)
            {
                var state = new Privilege { Count = 1, Attributes = 2 };
                bool ok = LookupPrivilegeValueW(null, "SeManageVolumePrivilege", out state.Luid) &&
                          AdjustTokenPrivileges(token, false, ref state, 0, IntPtr.Zero, IntPtr.Zero);
                int error = Marshal.GetLastWin32Error();
                if (!ok || error != 0) throw Failed(error, "SeManageVolumePrivilege");
            }
        }

        private static SafeFileHandle Open(string path)
        {
            // FILE_FLAG_BACKUP_SEMANTICS also opens directories.
            SafeFileHandle file = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero);
            if (file.IsInvalid) throw Failed(Marshal.GetLastWin32Error(), path);
            return file;
        }

        private static long Id(string path)
        {
            using (SafeFileHandle file = Open(path))
            {
                IoStatus io;
                byte[] data = new byte[8];
                if (NtQueryInformationFile(file, out io, data, 8, 6) != 0) throw new IOException("No ID " + path);
                return BitConverter.ToInt64(data, 0);
            }
        }

        private static string Document(string root, string tree, int i)
        {
            return root + tree + @"\part-" + (1000 + (i - 10000) / 20) + @"\document-" + i + ".txt";
        }

        // One request on a thread of its own, returning a Win32 code.
        private sealed class Request
        {
            public readonly Stopwatch Clock = new Stopwatch();
            public int Result;
            private readonly Thread thread;
            private uint id;
            private readonly SafeFileHandle handle;

            public Request(SafeFileHandle file, Func<int> body)
            {
                handle = file;
                var ready = new ManualResetEvent(false);
                thread = new Thread(() =>
                {
                    id = GetCurrentThreadId();
                    Clock.Start();
                    ready.Set();
                    Result = body();
                    Clock.Stop();
                });
                thread.IsBackground = true;
                thread.Start();
                ready.WaitOne();
            }
            public bool Running { get { return thread.IsAlive; } }
            public int Finish(int milliseconds)
            {
                if (!thread.Join(milliseconds)) throw new TimeoutException("A walk did not return.");
                return Result;
            }
            public bool Cancel()
            {
                using (SafeWaitHandle target = OpenThread(1, false, id))
                {
                    if (!target.IsInvalid && CancelSynchronousIo(target)) return true;
                    return CancelIoEx(handle, IntPtr.Zero);
                }
            }
        }

        private static int OpenId(SafeFileHandle volume, long number, string expected)
        {
            FileId id = new FileId { Size = Marshal.SizeOf(typeof(FileId)), Low = number };
            using (SafeFileHandle file = OpenFileById(volume, ref id, 0x80000000, 7, IntPtr.Zero, 0))
            {
                if (file.IsInvalid) return Marshal.GetLastWin32Error();
                byte[] data = new byte[16];
                using (var stream = new FileStream(file, FileAccess.Read))
                {
                    int n = stream.Read(data, 0, data.Length);
                    if (Encoding.ASCII.GetString(data, 0, n) != expected + "\n")
                        throw new IOException("Wrong file for ID " + number);
                }
                return 0;
            }
        }

        private static int QueryLinks(SafeFileHandle file, byte[] data)
        {
            IoStatus io;
            int status = NtQueryInformationFile(file, out io, data, (uint)data.Length, 46);
            return status == 0 ? 0 : RtlNtStatusToDosError(status);
        }

        private static void CheckLinks(string root, int document)
        {
            byte[] data = new byte[8192];
            using (SafeFileHandle file = Open(Document(root, "base", document)))
            {
                int error = QueryLinks(file, data);
                if (error != 0) throw Failed(error, "Hard links of " + document);
            }
            var parents = new HashSet<long>();
            int offset = 8, count = BitConverter.ToInt32(data, 4);
            for (int i = 0; i < count; ++i)
            {
                string name = Encoding.Unicode.GetString(data, offset + 20, 2 * BitConverter.ToInt32(data, offset + 16));
                if (name != "document-" + document + ".txt" || !parents.Add(BitConverter.ToInt64(data, offset + 8)))
                    throw new IOException("Wrong or repeated link " + name);
                offset += BitConverter.ToInt32(data, offset);
            }
            var expected = new HashSet<long>();
            for (int i = 0; i < Links; ++i)
                expected.Add(Id(Path.GetDirectoryName(Document(root, i == 0 ? "base" : "copy-" + (100 + i), document))));
            if (count != Links || !parents.SetEquals(expected)) throw new IOException("Incomplete links " + count);
        }

        private static SafeFileHandle OpenVolume(string root)
        {
            SafeFileHandle volume = CreateFileW(@"\\.\" + root.Substring(0, 2), 0x80000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
            if (volume.IsInvalid) throw Failed(Marshal.GetLastWin32Error(), "volume");
            return volume;
        }

        private static int Control(SafeFileHandle volume, uint code)
        {
            uint used;
            return DeviceIoControl(volume, code, IntPtr.Zero, 0, IntPtr.Zero, 0, out used, IntPtr.Zero) ?
                0 : Marshal.GetLastWin32Error();
        }

        // Start from a volume without any index.
        private static void Remount(string root)
        {
            using (SafeFileHandle volume = OpenVolume(root))
            {
                int error = 0;
                for (int i = 0; i < 50 && (error = Control(volume, 0x00090018)) != 0; ++i) Thread.Sleep(100);
                if (error != 0 || (error = Control(volume, 0x00090020)) != 0 || (error = Control(volume, 0x0009001C)) != 0)
                    throw Failed(error, "Remounting the volume");
            }
        }

        // Open files through paths while another request walks the volume.
        private static void Latency(string root, string text, long only)
        {
            using (SafeFileHandle volume = Open(root))
            {
                double slowest = 0, worst = 0, sum = 0;
                int opens = 0, queries = 0;
                byte[] data = new byte[24];
                IoStatus io;
                var walk = new Request(volume, () => OpenId(volume, only, "only"));
                while (walk.Running)
                {
                    for (int j = 0; j < 20 && walk.Running; ++j, ++queries)
                    {
                        long begin = Stopwatch.GetTimestamp();
                        if (NtQueryInformationFile(volume, out io, data, 24, 5) != 0) throw new IOException("Query failed.");
                        double ms = (Stopwatch.GetTimestamp() - begin) * 1000.0 / Stopwatch.Frequency;
                        sum += ms;
                        worst = Math.Max(worst, ms);
                    }
                    int i = 10000 + (opens * 4051 + 97) % 10240;
                    Stopwatch clock = Stopwatch.StartNew();
                    using (Open(Document(root, "copy-" + (101 + opens % 63), i))) { }
                    if (walk.Running) slowest = Math.Max(slowest, clock.Elapsed.TotalMilliseconds);
                    ++opens;
                }
                if (walk.Finish(1000) != 0) throw Failed(walk.Result, "Open by ID");
                double total = walk.Clock.Elapsed.TotalMilliseconds;
                Console.WriteLine("{0}: walk {1:F0} ms, {2} other opens, slowest {3:F1} ms", text, total, opens, slowest);
                Console.WriteLine("    {0} queries, average {1:F2} ms, slowest {2:F1} ms", queries, sum / queries, worst);
                // A walk through cached blocks can end before five opens.
                if (total > 1000 ? opens < 5 || slowest > total / 3 : opens == 0 || slowest > 100)
                    throw new IOException("The walk held up other requests.");
            }
        }

        private static void Alone(string root, string text, long only)
        {
            using (SafeFileHandle volume = Open(root))
            {
                Stopwatch clock = Stopwatch.StartNew();
                int error = OpenId(volume, only, "only");
                if (error != 0) throw Failed(error, "Open by ID");
                Console.WriteLine("{0}: {1:F0} ms", text, clock.Elapsed.TotalMilliseconds);
            }
        }

        private static void Cancel(string root, long only, int attempts)
        {
            int[] delays = { 5, 20, 60, 120 };
            foreach (bool links in new[] { false, true })
            {
                int aborted = 0;
                double slowest = 0;
                using (SafeFileHandle file = Open(links ? Document(root, "base", 20239) : root))
                {
                    byte[] data = new byte[8192];
                    for (int i = 0; i < attempts; ++i)
                    {
                        var walk = new Request(file, () => links ? QueryLinks(file, data) : OpenId(file, only, "only"));
                        Thread.Sleep(delays[i % delays.Length]);
                        Stopwatch clock = Stopwatch.StartNew();
                        bool accepted = false;
                        while (walk.Running && !(accepted = walk.Cancel())) Thread.Yield();
                        int result = walk.Finish(30000);
                        if (result == Aborted && accepted)
                        {
                            ++aborted;
                            slowest = Math.Max(slowest, clock.Elapsed.TotalMilliseconds);
                        }
                        else if (result != 0) throw Failed(result, "Cancelled walk");
                    }
                }
                Console.WriteLine("Cancelled {0}: {1} of {2}, slowest return {3:F1} ms",
                    links ? "link queries" : "opens by ID", aborted, attempts, slowest);
                if (aborted * 2 < attempts || slowest > 500) throw new IOException("Cancellation was missed or late.");
            }
        }

        private static void Kill(string root)
        {
            int hit = 0;
            double slowest = 0;
            for (int i = 0; i < 4; ++i)
            {
                var start = new ProcessStartInfo("fsutil.exe", "hardlink list " + Document(root, "base", 20239 - i));
                start.UseShellExecute = false;
                start.CreateNoWindow = true;
                start.RedirectStandardOutput = true;
                using (Process child = Process.Start(start))
                {
                    if (child.WaitForExit(400)) continue;
                    Stopwatch clock = Stopwatch.StartNew();
                    child.Kill();
                    if (!child.WaitForExit(30000)) throw new TimeoutException("A killed process did not exit.");
                    ++hit;
                    slowest = Math.Max(slowest, clock.Elapsed.TotalMilliseconds);
                }
            }
            Console.WriteLine("Killed fsutil: {0} of 4 while running, slowest exit {1:F1} ms", hit, slowest);
            if (hit == 0 || slowest > 1000) throw new IOException("A walk outlived its process.");
        }

        // The pending open is not counted as a file object, so the lock is
        // granted. It must then fail instead of opening a file.
        private static void Lock(string root, long only)
        {
            int granted = 0;
            for (int i = 0; i < 4; ++i)
            {
                using (SafeFileHandle volume = OpenVolume(root))
                {
                    var walk = new Request(volume, () => OpenId(volume, only, "only"));
                    Thread.Sleep(30);
                    int error = Control(volume, 0x00090018);
                    bool pending = walk.Running;
                    int result = walk.Finish(30000);
                    if (error == 0)
                    {
                        if (result != Denied && (pending || result != 0)) throw Failed(result, "Open on a locked volume");
                        if (result == Denied) ++granted;
                        if (i % 2 == 1 && (error = Control(volume, 0x00090020)) != 0) throw Failed(error, "dismount");
                        if ((error = Control(volume, 0x0009001C)) != 0) throw Failed(error, "unlock");
                    }
                    else if (result != 0) throw Failed(result, "Open after a refused lock");
                }
            }
            Console.WriteLine("Locked during an open by ID: {0} of 4 opens refused", granted);
            if (granted == 0) throw new IOException("No lock was granted during a walk.");
        }

        public static void Run(string root, int attempts)
        {
            EnableVolumeLock();
            long only = Id(root + @"last\only.txt");
            Remount(root);
            Latency(root, "Empty index", only);
            Alone(root, "Past the full index", only);
            Latency(root, "Past the full index", only);
            Stopwatch clock = Stopwatch.StartNew();
            CheckLinks(root, 10000);
            CheckLinks(root, 20239);
            Console.WriteLine("Two lists of {0} links: {1:F0} ms", Links, clock.Elapsed.TotalMilliseconds);
            Cancel(root, only, attempts);
            Kill(root);
            Lock(root, only);
            Remount(root);
            Cancel(root, only, attempts);
            Alone(root, "After cancelled walks", only);
            CheckLinks(root, 14321);
        }
    }
}
'@
}
[F2FSwinTests.Walk]::Run($mount.Root, $Attempts)
'PASS file IDs and hard links on 688,196 names, waiting opens, cancellation, process exit and volume lock.'
