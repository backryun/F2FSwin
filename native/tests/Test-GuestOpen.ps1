# SPDX-License-Identifier: GPL-3.0-only
# Count the disk reads behind path lookups on the --sample disk. A repeated
# lookup must not reach the disk at all.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T')
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-RO') {
    throw 'Expected the disposable read-only sample volume.'
}
$number = (Get-Partition -DriveLetter $Letter).DiskNumber
if (!('F2FSwinTests.Lookups' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Lookups
    {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inSize,
            [Out] byte[] output, uint size, out uint used, IntPtr overlapped);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern uint GetFileAttributesW(string path);
        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        private struct Privilege { public int Count; public long Luid; public int Attributes; }
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool OpenProcessToken(IntPtr process, uint access, out SafeFileHandle token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool LookupPrivilegeValueW(string system, string name, out long luid);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool AdjustTokenPrivileges(SafeFileHandle token, bool disableAll, ref Privilege state,
            uint length, IntPtr previous, IntPtr returned);

        private static Exception Failed(string what) { return new Win32Exception(Marshal.GetLastWin32Error(), what); }

        private static SafeFileHandle Open(string path, uint access)
        {
            SafeFileHandle file = CreateFileW(path, access, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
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

        // Dismounting drops every cache of the driver.
        private static void Remount(string root)
        {
            SafeFileHandle token;
            if (!OpenProcessToken(Process.GetCurrentProcess().Handle, 0x28, out token)) throw Failed("Token");
            using (token)
            {
                var state = new Privilege { Count = 1, Attributes = 2 };
                if (!LookupPrivilegeValueW(null, "SeManageVolumePrivilege", out state.Luid) ||
                    !AdjustTokenPrivileges(token, false, ref state, 0, IntPtr.Zero, IntPtr.Zero) ||
                    Marshal.GetLastWin32Error() != 0) throw Failed("SeManageVolumePrivilege");
            }
            using (SafeFileHandle volume = Open(@"\\.\" + root.Substring(0, 2), 0x80000000))
            {
                uint used;
                int tries = 0;
                while (!DeviceIoControl(volume, 0x00090018, IntPtr.Zero, 0, null, 0, out used, IntPtr.Zero))
                {
                    if (++tries == 100) throw Failed("Lock");
                    Thread.Sleep(50);
                }
                foreach (uint code in new uint[] { 0x00090020, 0x0009001C })
                    if (!DeviceIoControl(volume, code, IntPtr.Zero, 0, null, 0, out used, IntPtr.Zero)) throw Failed("Dismount");
            }
        }

        public static void Run(string root, int number)
        {
            string[] files = Directory.GetFiles(root, "*", SearchOption.AllDirectories);
            if (files.Length != 247) throw new IOException("Unexpected file count.");
            using (SafeFileHandle disk = Open(@"\\.\PhysicalDrive" + number, 0))
            {
                Remount(root);
                GetFileAttributesW(root); // Mount again outside the count.
                var reads = new uint[3];
                for (int pass = 0; pass < 3; ++pass)
                {
                    uint before = Reads(disk);
                    Stopwatch clock = Stopwatch.StartNew();
                    foreach (string file in files)
                        if (GetFileAttributesW(file) == uint.MaxValue) throw Failed(file);
                    double us = clock.Elapsed.TotalMilliseconds * 1000 / files.Length;
                    reads[pass] = Reads(disk) - before;
                    Console.WriteLine("Pass {0}: {1,4} disk reads for {2} files, {3:F0} us per file", pass + 1, reads[pass], files.Length, us);
                }
                if (reads[0] == 0) throw new IOException("The counter does not work.");
                if (reads[0] > files.Length) throw new IOException("More than one read per file on the first pass.");
                if (Math.Min(reads[1], reads[2]) != 0) throw new IOException("Repeated lookups still read the disk.");
            }
        }
    }
}
'@
}
[F2FSwinTests.Lookups]::Run($mount.Root, $number)
'PASS lookups of 247 files with cached metadata.'
