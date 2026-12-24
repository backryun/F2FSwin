# SPDX-License-Identifier: GPL-3.0-only
# Open, query and read the files of the --sample disk from eight threads and
# compare every answer with a reference. Then do the same while the volume is
# locked, dismounted and mounted again and again. An open may fail then, but
# nothing may return something else.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [ValidateRange(1,600)][int]$Seconds = 6)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-RO') {
    throw 'Expected the disposable read-only sample volume.'
}
if (!('F2FSwinTests.Parallel' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Parallel
    {
        private const int Threads = 8, Piece = 256 * 1024, HandleEof = 38;
        [StructLayout(LayoutKind.Sequential)]
        private struct Information
        {
            public uint Attributes;
            public long Created, Accessed, Written;
            public uint Serial, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
        }
        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        private struct Privilege { public int Count; public long Luid; public int Attributes; }
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool ReadFile(SafeFileHandle file, byte[] buffer, int size, out int read, IntPtr overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool SetFilePointerEx(SafeFileHandle file, long distance, IntPtr position, uint method);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool GetFileInformationByHandle(SafeFileHandle file, [Out] byte[] information);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern uint GetFinalPathNameByHandleW(SafeFileHandle file, StringBuilder path, uint size, uint flags);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inSize,
            IntPtr output, uint size, out uint used, IntPtr overlapped);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool OpenProcessToken(IntPtr process, uint access, out SafeFileHandle token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool LookupPrivilegeValueW(string system, string name, out long luid);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool AdjustTokenPrivileges(SafeFileHandle token, bool disableAll, ref Privilege state,
            uint length, IntPtr previous, IntPtr returned);

        private static Exception Failed(string what) { return new Win32Exception(Marshal.GetLastWin32Error(), what); }

        private sealed class Item { public string Path, Final; public byte[] Data; public string Information; }

        // The volume part of the final path and the serial number come from
        // the mount manager and the volume, not from the file.
        private static bool Query(SafeFileHandle file, byte[] raw, out string information, out string final)
        {
            information = final = null;
            if (!GetFileInformationByHandle(file, raw)) return false;
            var path = new StringBuilder(1024);
            if (GetFinalPathNameByHandleW(file, path, 1024, 4) == 0) return false; // VOLUME_NAME_NONE
            information = BitConverter.ToString(raw, 0, 52);
            final = path.ToString();
            return true;
        }

        private static List<Item> Reference(string root)
        {
            var items = new List<Item>();
            foreach (string path in Directory.GetFileSystemEntries(root, "*", SearchOption.AllDirectories))
            {
                var item = new Item { Path = path };
                bool directory = (File.GetAttributes(path) & FileAttributes.Directory) != 0;
                if (!directory) item.Data = File.ReadAllBytes(path);
                using (SafeFileHandle file = CreateFileW(path, 0x80000000, 3, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero))
                    if (file.IsInvalid || !Query(file, new byte[52], out item.Information, out item.Final)) throw Failed(path);
                if (item.Final != path.Substring(2)) throw new IOException(path + " resolves to " + item.Final);
                items.Add(item);
            }
            return items;
        }

        // Returns zero, or the Win32 error of a request that failed.
        private static int Visit(Item item, Random random, byte[] buffer, byte[] raw)
        {
            string path = item.Path;
            int kind = random.Next(4);
            if (kind == 0) path = path.ToUpperInvariant();
            using (SafeFileHandle file = CreateFileW(path, 0x80000000, 3, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero))
            {
                if (file.IsInvalid) return Marshal.GetLastWin32Error();
                string information, final;
                if (!Query(file, raw, out information, out final)) return Marshal.GetLastWin32Error();
                if (information != item.Information) throw new IOException(path + ": other information");
                if (final != item.Final) throw new IOException(path + ": resolved to " + final);
                if (item.Data == null) return 0;
                long at = kind == 1 ? random.Next(item.Data.Length + 1) : 0;
                if (!SetFilePointerEx(file, at, IntPtr.Zero, 0)) return Marshal.GetLastWin32Error();
                for (;;)
                {
                    int size = kind == 2 ? Piece : 1 + random.Next(20000), read;
                    if (!ReadFile(file, buffer, size, out read, IntPtr.Zero))
                    {
                        int error = Marshal.GetLastWin32Error();
                        if (error != HandleEof) return error;
                        read = 0;
                    }
                    if (read != Math.Min(size, item.Data.Length - at)) throw new IOException(path + ": wrong length at " + at);
                    if (read == 0) return 0;
                    for (int i = 0; i < read; ++i)
                        if (buffer[i] != item.Data[at + i]) throw new IOException(path + ": wrong data at " + (at + i));
                    at += read;
                    if (at > 4 << 20) return 0;
                }
            }
        }

        private static void Allow(string name)
        {
            SafeFileHandle token;
            if (!OpenProcessToken(Process.GetCurrentProcess().Handle, 0x28, out token)) throw Failed("Token");
            using (token)
            {
                var state = new Privilege { Count = 1, Attributes = 2 };
                if (!LookupPrivilegeValueW(null, name, out state.Luid) ||
                    !AdjustTokenPrivileges(token, false, ref state, 0, IntPtr.Zero, IntPtr.Zero) ||
                    Marshal.GetLastWin32Error() != 0) throw Failed(name);
            }
        }

        private static string Together(List<Item> items, string root, int milliseconds, bool dismount)
        {
            Exception problem = null;
            var errors = new SortedDictionary<int, int>();
            int visits = 0, dismounts = 0, failures = 0, refused = 0, unlocked = 0;
            var clock = Stopwatch.StartNew();
            var threads = new Thread[Threads];
            for (int t = 0; t < Threads; ++t)
            {
                int id = t;
                threads[t] = new Thread(() =>
                {
                    var random = new Random(id);
                    byte[] buffer = new byte[Piece], raw = new byte[52];
                    try
                    {
                        while (problem == null && clock.ElapsedMilliseconds < milliseconds)
                        {
                            Interlocked.Increment(ref active);
                            if (paused)
                            {
                                Interlocked.Decrement(ref active);
                                Thread.Sleep(0);
                                continue;
                            }
                            Item item = items[random.Next(items.Count)];
                            int error = Visit(item, random, buffer, raw);
                            Interlocked.Decrement(ref active);
                            Interlocked.Increment(ref visits);
                            if (error == 0) continue;
                            if (!dismount) throw new Win32Exception(error, item.Path + ": error " + error);
                            lock (errors) { int seen; errors.TryGetValue(error, out seen); errors[error] = seen + 1; }
                        }
                    }
                    catch (Exception e) { problem = e; paused = false; }
                });
                threads[t].Start();
            }
            while (dismount && problem == null && clock.ElapsedMilliseconds < milliseconds)
            {
                Thread.Sleep(20 + dismounts % 5 * 10);
                using (SafeFileHandle volume = CreateFileW(@"\\.\" + root.Substring(0, 2), 0x80000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero))
                {
                    if (volume.IsInvalid) { refused = Marshal.GetLastWin32Error(); ++failures; continue; }
                    // Only a volume without open files can be locked. Requests
                    // run again from then on, through the dismount and the next mount.
                    paused = true;
                    while (Volatile.Read(ref active) != 0 && problem == null) Thread.Sleep(0);
                    uint used;
                    bool locked = false;
                    for (int i = 0; i < 50 && !locked; ++i)
                    {
                        locked = DeviceIoControl(volume, 0x00090018, IntPtr.Zero, 0, IntPtr.Zero, 0, out used, IntPtr.Zero);
                        if (!locked) Thread.Sleep(5);
                    }
                    paused = false;
                    if (!locked) { ++unlocked; continue; }
                    if (dismounts % 3 != 0) Thread.Sleep(dismounts % 3);
                    if (!DeviceIoControl(volume, 0x00090020, IntPtr.Zero, 0, IntPtr.Zero, 0, out used, IntPtr.Zero)) throw Failed("Dismount");
                    ++dismounts;
                }
            }
            foreach (Thread thread in threads) thread.Join();
            if (problem != null) throw new IOException(problem.Message, problem);
            var text = new StringBuilder(visits + " visits");
            if (dismount) text.Append(", " + dismounts + " dismounts");
            foreach (var error in errors) text.Append(", error " + error.Key + " x" + error.Value);
            if (dismount && dismounts < milliseconds / 400) throw new IOException("Too few dismounts: " + text + ", " + unlocked + " locks refused, " + failures + " volume opens failed, last error " + refused);
            foreach (int error in errors.Keys)
                if (Array.IndexOf(Allowed, error) < 0) throw new Win32Exception(error, "Unexpected error " + error + " in " + text);
            return text.ToString();
        }

        // ERROR_ACCESS_DENIED while the volume is locked
        private static readonly int[] Allowed = { 5 };
        private static volatile bool paused;
        private static int active;

        public static void Run(string root, int seconds)
        {
            List<Item> items = Reference(root);
            Allow("SeManageVolumePrivilege");
            Console.WriteLine("Mounted: {0}", Together(items, root, seconds * 300, false));
            Console.WriteLine("Dismounting: {0}", Together(items, root, seconds * 500, true));
            Console.WriteLine("Mounted again: {0}", Together(items, root, seconds * 200, false));
        }
    }
}
'@
}
[F2FSwinTests.Parallel]::Run($mount.Root, $Seconds)
'PASS parallel opens, queries and reads, also while the volume was dismounted.'
