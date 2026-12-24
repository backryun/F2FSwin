# SPDX-License-Identifier: GPL-3.0-only
# Read cached data of the --sample disk through Fast I/O. A byte-range lock
# anywhere in the file sends its reads back to the IRP path, which serves as the
# control for the timings.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [switch]$TimingsOnly)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-RO') {
    throw 'Expected the disposable read-only sample volume.'
}
if (!('F2FSwinTests.FastRead' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class FastRead
    {
        private const int Limit = 128 * 1024, HandleEof = 38, LockViolation = 33, InvalidHandle = 6, IoPending = 997;
        [StructLayout(LayoutKind.Sequential)]
        private struct Overlapped { public IntPtr Status, Transferred; public uint Low, High; public IntPtr Event; }
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern unsafe bool ReadFile(IntPtr file, byte* buffer, int size, out int read, IntPtr overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern unsafe bool ReadFile(IntPtr file, byte* buffer, int size, IntPtr read, Overlapped* overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern unsafe bool GetOverlappedResult(IntPtr file, Overlapped* overlapped, out int read, bool wait);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool SetFilePointerEx(IntPtr file, long distance, out long position, uint method);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern unsafe bool LockFileEx(IntPtr file, uint flags, uint reserved, uint low, uint high,
            Overlapped* overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool UnlockFile(IntPtr file, uint offset, uint offsetHigh, uint low, uint high);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CloseHandle(IntPtr handle);

        private static Exception Failed(string what) { return Failed(what, Marshal.GetLastWin32Error()); }
        private static Exception Failed(string what, int error)
        {
            return new IOException(what + ", Win32 " + error);
        }

        private static SafeFileHandle Open(string path, uint flags)
        {
            SafeFileHandle file = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, flags, IntPtr.Zero);
            if (file.IsInvalid) throw Failed("CreateFileW " + path);
            return file;
        }

        private static long Seek(IntPtr file, long offset, uint method)
        {
            long position;
            if (!SetFilePointerEx(file, offset, out position, method)) throw Failed("SetFilePointerEx");
            return position;
        }

        // Requests above the cache limit bypass the cache.
        private static byte[] Reference(string path, string digest)
        {
            byte[] data;
            using (var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1))
            {
                data = new byte[stream.Length];
                int n;
                for (int pos = 0; pos < data.Length; pos += n)
                    if ((n = stream.Read(data, pos, data.Length - pos)) == 0) throw new EndOfStreamException();
            }
            using (var sha = new SHA256Cng())
                if (BitConverter.ToString(sha.ComputeHash(data)).Replace("-", "") != digest.ToUpperInvariant())
                    throw new IOException("Wrong reference data.");
            return data;
        }

        private static unsafe void Warm(IntPtr file, int length)
        {
            byte[] buf = new byte[65536];
            Seek(file, 0, 0);
            fixed (byte* p = buf)
                for (int n, pos = 0; pos < length; pos += n)
                    if (!ReadFile(file, p, buf.Length, out n, IntPtr.Zero) || n == 0) throw Failed("Filling the cache");
        }

        private static unsafe void Same(byte* data, byte[] expected, long offset, int count)
        {
            for (int i = 0; i < count; ++i)
                if (data[i] != expected[offset + i]) throw new IOException("Wrong byte at " + (offset + i));
        }

        // Any offset and length, up to and beyond the end of the file.
        private static unsafe void Contents(string path, byte[] expected, int count)
        {
            var random = new Random(11);
            byte[] buf = new byte[Limit + 16];
            using (SafeFileHandle sync = Open(path, 0))
            using (SafeFileHandle async = Open(path, 0x40000000))
            using (var done = new ManualResetEvent(false))
            fixed (byte* p = buf)
            {
                IntPtr file = sync.DangerousGetHandle(), other = async.DangerousGetHandle();
                Warm(file, expected.Length);
                for (int i = 0; i < count; ++i)
                {
                    int size = random.Next(4) == 0 ? random.Next(1, Limit + 1) : random.Next(1, 9000);
                    long offset = i % 16 == 0 ? expected.Length - random.Next(1, size + 1) : random.Next(expected.Length);
                    int left = (int)Math.Min(size, expected.Length - offset), n;
                    byte* at = p + random.Next(16);
                    at[left < size ? left : 0] = 0xA5;
                    if (i % 4 != 3)
                    {
                        Seek(file, offset, 0);
                        if (!ReadFile(file, at, size, out n, IntPtr.Zero)) throw Failed("ReadFile");
                        if (Seek(file, 0, 1) != offset + left) throw new IOException("Wrong file position.");
                    }
                    else
                    {
                        var o = new Overlapped { Low = (uint)offset, Event = done.SafeWaitHandle.DangerousGetHandle() };
                        if (!ReadFile(other, at, size, IntPtr.Zero, &o) && Marshal.GetLastWin32Error() != IoPending)
                            throw Failed("Overlapped ReadFile");
                        if (!GetOverlappedResult(other, &o, out n, true)) throw Failed("GetOverlappedResult");
                    }
                    if (n != left) throw new IOException("Read " + n + " of " + left + " bytes.");
                    Same(at, expected, offset, left);
                    if (left < size && at[left] != 0xA5) throw new IOException("Wrote past the end of the data.");
                }
                Seek(file, expected.Length, 0);
                int end;
                if (!ReadFile(file, p, 16, out end, IntPtr.Zero) || end != 0) throw new IOException("Data after EOF.");
                var tail = new Overlapped { Low = (uint)expected.Length, Event = done.SafeWaitHandle.DangerousGetHandle() };
                bool ok = ReadFile(other, p, 16, IntPtr.Zero, &tail);
                int error = Marshal.GetLastWin32Error();
                if (!ok && error == IoPending)
                {
                    ok = GetOverlappedResult(other, &tail, out end, true);
                    error = Marshal.GetLastWin32Error();
                }
                if (ok || error != HandleEof) throw Failed("Overlapped read at EOF", error);
                // An unusable buffer must fail the call and leave the position alone.
                Seek(file, 4096, 0);
                if (ReadFile(file, (byte*)0x10000, 4096, out end, IntPtr.Zero) || Seek(file, 0, 1) != 4096)
                    throw new IOException("Read into an unmapped buffer.");
            }
        }

        // Nanoseconds per read and thread, all of them hits.
        private static double Time(string path, int length, int size, int threads)
        {
            int count = Math.Max(2000, Math.Min(40000, (int)(400L * 1024 * 1024 / size)) / threads);
            var workers = new Thread[threads];
            Exception failure = null;
            long ticks = 0;
            using (var start = new ManualResetEvent(false))
            {
                for (int t = 0; t < threads; ++t)
                {
                    int seed = t;
                    workers[t] = new Thread(() =>
                    {
                        try
                        {
                            using (SafeFileHandle handle = Open(path, 0x10000000)) // Random access
                                Interlocked.Add(ref ticks, Hits(handle.DangerousGetHandle(), length, size, count, seed, start));
                        }
                        catch (Exception e) { failure = e; }
                    });
                    workers[t].Start();
                }
                Thread.Sleep(50);
                start.Set();
                foreach (Thread worker in workers) worker.Join();
            }
            if (failure != null) throw new IOException("Timing failed.", failure);
            return ticks * 1e9 / Stopwatch.Frequency / threads / count;
        }

        private static unsafe long Hits(IntPtr file, int length, int size, int count, int seed, ManualResetEvent start)
        {
            byte[] buf = new byte[size];
            int slots = length / size, slot = seed * 7;
            fixed (byte* p = buf)
            {
                int n;
                Seek(file, 0, 0);
                if (!ReadFile(file, p, size, out n, IntPtr.Zero)) throw Failed("First read");
                start.WaitOne();
                long begin = Stopwatch.GetTimestamp();
                for (int i = 0; i < count; ++i)
                {
                    slot = (slot + 13) % slots;
                    var o = new Overlapped { Low = (uint)(slot * size) };
                    if (!ReadFile(file, p, size, out n, new IntPtr(&o)) || n != size) throw Failed("Cached read");
                }
                return Stopwatch.GetTimestamp() - begin;
            }
        }

        private static readonly int[] Sizes = { 4096, 65536 }, Threads = { 1, 8 };
        private static double[] Timings(string path, int length)
        {
            var result = new double[4];
            for (int i = 0; i < 4; ++i)
            {
                var values = new double[3];
                for (int r = 0; r < 3; ++r) values[r] = Time(path, length, Sizes[i / 2], Threads[i % 2]);
                Array.Sort(values);
                result[i] = values[1];
            }
            return result;
        }

        // Every read after a lock is granted must see it.
        private static unsafe void Locks(string path, byte[] expected)
        {
            const uint first = 1048576;
            byte[] buf = new byte[4096];
            using (SafeFileHandle reader = Open(path, 0))
            using (SafeFileHandle owner = Open(path, 0))
            fixed (byte* p = buf)
            {
                IntPtr file = reader.DangerousGetHandle(), holder = owner.DangerousGetHandle();
                int n;
                for (int i = 0; i < 100; ++i)
                {
                    Seek(file, first, 0);
                    if (!ReadFile(file, p, 4096, out n, IntPtr.Zero) || n != 4096) throw Failed("Read before the lock");
                    var o = new Overlapped { Low = first };
                    if (!LockFileEx(holder, 3, 0, 4096, 0, &o)) throw Failed("LockFileEx");
                    Seek(file, first, 0);
                    if (ReadFile(file, p, 4096, out n, IntPtr.Zero)) throw new IOException("Read a locked range.");
                    int error = Marshal.GetLastWin32Error();
                    if (error != LockViolation) throw Failed("Read in a locked range", error);
                    Seek(file, first + 4096, 0);
                    if (!ReadFile(file, p, 4096, out n, IntPtr.Zero)) throw Failed("Read next to the lock");
                    Same(p, expected, first + 4096, n);
                    Seek(holder, first, 0);
                    if (!ReadFile(holder, p, 4096, out n, IntPtr.Zero)) throw Failed("Read by the lock owner");
                    if (!UnlockFile(holder, first, 0, 4096, 0)) throw Failed("UnlockFile");
                }
            }
        }

        // Releasing one lock grants the next one, and closing a handle drops its locks.
        private static unsafe void Waiting(string path, byte[] expected)
        {
            const uint first = 2097152;
            byte[] buf = new byte[4096];
            using (SafeFileHandle reader = Open(path, 0))
            using (SafeFileHandle holder = Open(path, 0))
            using (var granted = new ManualResetEvent(false))
            fixed (byte* p = buf)
            {
                IntPtr file = reader.DangerousGetHandle();
                for (int i = 0; i < 50; ++i)
                {
                    granted.Reset();
                    var o = new Overlapped { Low = first };
                    var w = new Overlapped { Low = first, Event = granted.SafeWaitHandle.DangerousGetHandle() };
                    int n;
                    using (SafeFileHandle waiter = Open(path, 0x40000000))
                    {
                        if (!LockFileEx(holder.DangerousGetHandle(), 3, 0, 4096, 0, &o)) throw Failed("First lock");
                        if (LockFileEx(waiter.DangerousGetHandle(), 2, 0, 4096, 0, &w) ||
                            Marshal.GetLastWin32Error() != IoPending) throw new IOException("The second lock did not wait.");
                        if (!UnlockFile(holder.DangerousGetHandle(), first, 0, 4096, 0)) throw Failed("UnlockFile");
                        if (!GetOverlappedResult(waiter.DangerousGetHandle(), &w, out n, true)) throw Failed("Second lock");
                        Seek(file, first, 0);
                        if (ReadFile(file, p, 4096, out n, IntPtr.Zero)) throw new IOException("Missed a granted waiter.");
                        int error = Marshal.GetLastWin32Error();
                        if (error != LockViolation) throw Failed("Read under the second lock", error);
                    }
                    Seek(file, first, 0);
                    if (!ReadFile(file, p, 4096, out n, IntPtr.Zero) || n != 4096) throw Failed("Read after the owner closed");
                    Same(p, expected, first, n);
                }
            }
        }

        // Lock one byte beyond the end of the file until the handle is closed.
        private static unsafe void HoldLock(IntPtr file, uint offset)
        {
            var o = new Overlapped { Low = offset };
            if (!LockFileEx(file, 3, 0, 1, 0, &o)) throw Failed("LockFileEx");
        }

        // Close a handle while other threads read cached data through it.
        private static void CloseRace(string path, int count)
        {
            long total = 0;
            for (int i = 0; i < count; ++i)
            {
                SafeFileHandle handle = Open(path, i % 2 == 0 ? 0u : 0x10000000);
                IntPtr file = handle.DangerousGetHandle();
                handle.SetHandleAsInvalid();
                Exception failure = null;
                int running = 0;
                var threads = new Thread[4];
                for (int t = 0; t < threads.Length; ++t)
                {
                    int seed = t;
                    threads[t] = new Thread(() =>
                    {
                        try { Interlocked.Add(ref total, UntilClosed(file, seed, ref running)); }
                        catch (Exception e) { failure = e; }
                    });
                }
                foreach (Thread thread in threads) thread.Start();
                while (Volatile.Read(ref running) < threads.Length && failure == null) Thread.Yield();
                Thread.SpinWait(200 * (i % 50));
                if (!CloseHandle(file)) throw Failed("CloseHandle");
                foreach (Thread thread in threads) thread.Join();
                if (failure != null) throw new IOException("Reading a closing handle failed.", failure);
            }
            Console.WriteLine("Closed {0} handles during {1} cached reads", count, total);
        }

        private static unsafe int UntilClosed(IntPtr file, int seed, ref int running)
        {
            byte[] buf = new byte[4096];
            fixed (byte* p = buf)
                for (int i = 0; ; ++i)
                {
                    int n;
                    var o = new Overlapped { Low = (uint)((seed * 97 + i) % 3000 * 4096) };
                    if (!ReadFile(file, p, 4096, out n, new IntPtr(&o)))
                    {
                        int error = Marshal.GetLastWin32Error();
                        if (error == InvalidHandle) return i;
                        throw Failed("ReadFile", error);
                    }
                    if (i == 0) Interlocked.Increment(ref running);
                }
        }

        public static void Run(string path, string digest, bool timingsOnly)
        {
            byte[] expected = Reference(path, digest);
            double[] fast, control, again;
            using (SafeFileHandle keep = Open(path, 0)) // Keeps the stream and its cache.
            {
                Warm(keep.DangerousGetHandle(), expected.Length);
                fast = Timings(path, expected.Length);
                if (!timingsOnly)
                {
                    Contents(path, expected, 20000);
                    CloseRace(path, 400);
                }
                Locks(path, expected);
                Waiting(path, expected);
                using (SafeFileHandle owner = Open(path, 0))
                {
                    HoldLock(owner.DangerousGetHandle(), (uint)expected.Length);
                    control = Timings(path, expected.Length);
                }
                again = Timings(path, expected.Length);
            }
            Console.WriteLine("Cached reads, median of 3    no lock    lock held     released");
            for (int i = 0; i < 4; ++i)
                Console.WriteLine("{0,3} KiB, {1} thread{2} {3,12:F2} {4,12:F2} {5,12:F2} us", Sizes[i / 2] / 1024,
                    Threads[i % 2], Threads[i % 2] == 1 ? " " : "s", fast[i] / 1000, control[i] / 1000, again[i] / 1000);
            if (!timingsOnly && Math.Max(fast[0], again[0]) * 1.5 > control[0])
                throw new IOException("Cached 4 KiB reads are not faster than the IRP path.");
        }
    }
}
'@ -CompilerParameters $(
        $options = [CodeDom.Compiler.CompilerParameters]::new(@('System.dll','System.Core.dll'))
        $options.CompilerOptions = '/unsafe /optimize'
        $options)
}
[F2FSwinTests.FastRead]::Run($mount.Root + 'folder\large.bin',
    '327ebca47b0cb611ada6dfcbcae6d404a8f42045c105bee023bb412e589eb291', $TimingsOnly)
if (!$TimingsOnly) { 'PASS cached contents, positions, EOF, byte-range locks and handles closed during reads.' }
