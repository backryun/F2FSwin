# SPDX-License-Identifier: GPL-3.0-only
# Read every file that is too small for the Windows cache, in random pieces and
# from several threads, and compare with unbuffered reads. Reading a file again
# must not reach the disk, even after it was closed. The default is the --small
# disk with 1,024 files of 8 KiB next to 3,072 files inside their inodes.
[CmdletBinding(DefaultParameterSetName='Small')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [Parameter(ParameterSetName='Lz4')][switch]$Lz4,
    [Parameter(ParameterSetName='Clusters')][switch]$Clusters,
    [Parameter(ParameterSetName='Lzo')][switch]$Lzo,
    [Parameter(ParameterSetName='Verity')][switch]$Verity,
    [Parameter(ParameterSetName='Wide')][switch]$Wide,
    [Parameter(ParameterSetName='Combined')][switch]$Combined
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$option = @{ $PSCmdlet.ParameterSetName = $true }
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @option
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS') { throw 'Expected a read-only test volume.' }
$number = (Get-Partition -DriveLetter $Letter).DiskNumber
if (!('F2FSwinTests.SmallFiles' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class SmallFiles
    {
        private const int Limit = 128 * 1024, Threads = 8, NoBuffering = 0x20000000;
        private const int HandleEof = 38, LockViolation = 33;
        [StructLayout(LayoutKind.Sequential)]
        private struct Overlapped { public IntPtr Status, Transferred; public uint Low, High; public IntPtr Event; }
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool ReadFile(SafeFileHandle file, IntPtr buffer, int size, out int read, ref Overlapped at);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool LockFileEx(SafeFileHandle file, uint flags, uint reserved, uint low, uint high, ref Overlapped at);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inSize,
            [Out] byte[] output, uint size, out uint used, IntPtr overlapped);

        private static Exception Failed(string what) { return new Win32Exception(Marshal.GetLastWin32Error(), what); }

        private static SafeFileHandle Open(string path, uint access, uint flags)
        {
            SafeFileHandle file = CreateFileW(path, access, 3, IntPtr.Zero, 3, flags, IntPtr.Zero);
            if (file.IsInvalid) throw Failed(path);
            return file;
        }

        // DISK_PERFORMANCE.ReadCount
        private static uint Reads(SafeFileHandle disk)
        {
            byte[] data = new byte[88];
            uint used;
            if (!DeviceIoControl(disk, 0x00070020, IntPtr.Zero, 0, data, 88, out used, IntPtr.Zero)) throw Failed("Disk counters");
            return BitConverter.ToUInt32(data, 40);
        }

        private sealed class Item { public string Path; public byte[] Data; }

        private sealed class Reader : IDisposable
        {
            private readonly IntPtr raw = Marshal.AllocHGlobal(Limit + 2 * 4096);
            public readonly byte[] Bytes = new byte[Limit + 4096];
            private IntPtr Buffer { get { return new IntPtr((raw.ToInt64() + 4095) & ~4095L); } }
            public void Dispose() { Marshal.FreeHGlobal(raw); }

            public int Read(SafeFileHandle file, int size, int offset, string path)
            {
                var at = new Overlapped { Low = (uint)offset };
                int read;
                if (!ReadFile(file, Buffer, size, out read, ref at))
                {
                    if (Marshal.GetLastWin32Error() != HandleEof) throw Failed(path);
                    read = 0;
                }
                Marshal.Copy(Buffer, Bytes, 0, read);
                return read;
            }

            public void Check(SafeFileHandle file, Item item, int size, int offset)
            {
                int read = Read(file, size, offset, item.Path);
                if (read != Math.Max(0, Math.Min(size, item.Data.Length - offset)))
                    throw new IOException(item.Path + ": wrong length at " + offset);
                for (int i = 0; i < read; ++i)
                    if (Bytes[i] != item.Data[offset + i]) throw new IOException(item.Path + ": wrong data at " + (offset + i));
            }
        }

        private static List<Item> Reference(string root, int limit)
        {
            var items = new List<Item>();
            using (var reader = new Reader())
                foreach (string path in Directory.GetFiles(root, "*", SearchOption.AllDirectories))
                {
                    long size = new FileInfo(path).Length;
                    if (size == 0 || size >= limit || (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0) continue;
                    var item = new Item { Path = path, Data = new byte[size] };
                    using (SafeFileHandle file = Open(path, 0x80000000, NoBuffering))
                        if (reader.Read(file, Limit, 0, path) != size) throw new IOException(path + ": short unbuffered read");
                    Buffer.BlockCopy(reader.Bytes, 0, item.Data, 0, (int)size);
                    items.Add(item);
                }
            return items;
        }

        // Two threads take each file in the same order, so its first reads can collide.
        private static void Together(List<Item> items)
        {
            Exception error = null;
            var threads = new Thread[Threads];
            for (int t = 0; t < Threads; ++t)
            {
                int id = t;
                threads[t] = new Thread(() =>
                {
                    try
                    {
                        var random = new Random(id);
                        using (var reader = new Reader())
                            for (int i = id / 2; i < items.Count && error == null; i += Threads / 2)
                            {
                                Item item = items[i];
                                using (SafeFileHandle file = Open(item.Path, 0x80000000, 0))
                                    for (int piece = 0; piece < 6; ++piece)
                                        reader.Check(file, item, 1 + random.Next(item.Data.Length + 16), random.Next(item.Data.Length + 8));
                            }
                    }
                    catch (Exception e) { error = e; }
                });
                threads[t].Start();
            }
            foreach (Thread thread in threads) thread.Join();
            if (error != null) throw new IOException(error.Message, error);
        }

        public static string Run(string root, int number, int limit)
        {
            List<Item> items = Reference(root, limit);
            long total = 0;
            foreach (Item item in items) total += item.Data.Length;
            if (items.Count == 0 || total > 24 << 20) throw new IOException("Unexpected set of small files: " + items.Count + ", " + total + " bytes.");
            Together(items);
            uint fewest = uint.MaxValue;
            using (var reader = new Reader())
            using (SafeFileHandle disk = Open(@"\\.\PhysicalDrive" + number, 0x80000000, NoBuffering))
            {
                uint start = Reads(disk);
                reader.Read(disk, 4096, 0, "Disk");
                if (Reads(disk) == start) throw new IOException("The counter does not work.");
                // Other programs can read the disk too. One quiet pass is enough.
                for (int pass = 0; pass < 3 && fewest != 0; ++pass)
                {
                    var files = new List<SafeFileHandle>();
                    try
                    {
                        foreach (Item item in items) files.Add(Open(item.Path, 0x80000000, 0));
                        uint before = Reads(disk);
                        for (int i = 0; i < items.Count; ++i) reader.Check(files[i], items[i], Limit, 0);
                        fewest = Math.Min(fewest, Reads(disk) - before);
                    }
                    finally { foreach (SafeFileHandle file in files) file.Dispose(); }
                }
                if (fewest != 0) throw new IOException("Reading " + items.Count + " files again took " + fewest + " disk reads.");

                // Contents in memory still obey byte-range locks.
                Item locked = items[items.Count / 2];
                using (SafeFileHandle owner = Open(locked.Path, 0x80000000, 0))
                using (SafeFileHandle other = Open(locked.Path, 0x80000000, 0))
                {
                    var at = new Overlapped();
                    int read;
                    if (!LockFileEx(owner, 3, 0, 1, 0, ref at)) throw Failed("Lock " + locked.Path);
                    IntPtr one = Marshal.AllocHGlobal(16);
                    try
                    {
                        at = new Overlapped();
                        if (ReadFile(other, one, 16, out read, ref at) || Marshal.GetLastWin32Error() != LockViolation)
                            throw new IOException("A locked range was readable: " + locked.Path);
                    }
                    finally { Marshal.FreeHGlobal(one); }
                    reader.Check(owner, locked, Limit, 0);
                }
                return items.Count + " files, " + total + " bytes";
            }
        }
    }
}
'@
}
# Files with fs-verity use the Windows cache from 64 KiB, others from 128 KiB.
$limit = if ($Verity -or $Wide -or $Combined) { 64KB } else { 128KB }
$result = [F2FSwinTests.SmallFiles]::Run($mount.Root, $number, $limit)
"PASS small files on $($PSCmdlet.ParameterSetName): $result, no disk reads the second time."
