# SPDX-License-Identifier: GPL-3.0-only
# Requests that ordinary programs make and that once failed on F2FS while they
# worked on NTFS: wildcard copies, empty directories, change notifications, the
# path of a running program and queries on the volume handle.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T')
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-RO') {
    throw 'Expected the disposable read-only sample volume.'
}
$root = $mount.Root
$lab = Join-Path $env:ProgramFiles 'F2FSwinLab'
if ((Get-Item -LiteralPath $lab).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected lab directory.' }
$dst = (New-Item -ItemType Directory -Path "$lab\programs-$([guid]::NewGuid().ToString('N'))").FullName
if (!('F2FSwinTests.Programs' -as [type])) {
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
    public static class Programs
    {
        [StructLayout(LayoutKind.Sequential)]
        private struct Overlapped { public IntPtr Status, Transferred; public uint Low, High; public IntPtr Event; }
        [StructLayout(LayoutKind.Sequential)]
        private struct IoStatus { public IntPtr Status, Information; }
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool ReadDirectoryChangesW(SafeFileHandle directory, IntPtr buffer, uint length,
            bool subtree, uint filter, IntPtr returned, IntPtr overlapped, IntPtr routine);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool GetOverlappedResult(SafeFileHandle file, IntPtr overlapped, out uint count, bool wait);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CancelIoEx(SafeFileHandle file, IntPtr overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, byte[] input, uint inSize,
            [Out] byte[] output, uint size, out uint used, IntPtr overlapped);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool GetVolumeNameForVolumeMountPointW(string mount, StringBuilder name, int length);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool QueryFullProcessImageNameW(IntPtr process, int flags, StringBuilder name, ref int length);
        [DllImport("psapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern int GetMappedFileNameW(IntPtr process, IntPtr address, StringBuilder name, int length);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr CreateFileMappingW(SafeFileHandle file, IntPtr security, uint protect,
            uint high, uint low, string name);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern IntPtr MapViewOfFile(IntPtr section, uint access, uint high, uint low, UIntPtr length);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool UnmapViewOfFile(IntPtr view);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CloseHandle(IntPtr handle);
        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int NtQueryDirectoryFile(SafeFileHandle file, IntPtr e, IntPtr routine, IntPtr context,
            out IoStatus io, [Out] byte[] data, uint length, int infoClass, bool single, IntPtr pattern, bool restart);

        private static Exception Failed(string what) { return new Win32Exception(Marshal.GetLastWin32Error(), what); }

        private static SafeFileHandle Open(string path, uint flags)
        {
            SafeFileHandle file = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, flags, IntPtr.Zero);
            if (file.IsInvalid) throw Failed(path);
            return file;
        }

        // FileIdBothDirectoryInformation, one entry at a time.
        private static List<string> List(string path, out long self)
        {
            var names = new List<string>();
            self = 0;
            using (SafeFileHandle dir = Open(path, 0x02000000))
            {
                byte[] row = new byte[1024];
                IoStatus io;
                int status;
                while ((status = NtQueryDirectoryFile(dir, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero, out io, row,
                                                      (uint)row.Length, 37, true, IntPtr.Zero, false)) == 0)
                {
                    if (names.Count == 0) self = BitConverter.ToInt64(row, 96);
                    names.Add(Encoding.Unicode.GetString(row, 104, BitConverter.ToInt32(row, 60)));
                }
                if (status != unchecked((int)0x80000006)) throw new IOException("Listing " + path + ": 0x" + status.ToString("x8"));
            }
            return names;
        }

        // Nothing changes on this volume. The request waits until it is cancelled or its handle closes.
        private static void Watch(string path, bool cancel)
        {
            IntPtr buffer = Marshal.AllocHGlobal(4096), pending = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(Overlapped)));
            using (var done = new ManualResetEvent(false))
            {
                SafeFileHandle dir = Open(path, 0x42000000);
                Marshal.StructureToPtr(new Overlapped { Event = done.SafeWaitHandle.DangerousGetHandle() }, pending, false);
                if (!ReadDirectoryChangesW(dir, buffer, 4096, true, 0x17F, IntPtr.Zero, pending, IntPtr.Zero))
                    throw Failed("ReadDirectoryChangesW");
                if (done.WaitOne(200)) throw new IOException("The change request did not stay pending.");
                if (cancel)
                {
                    uint count;
                    if (!CancelIoEx(dir, pending)) throw Failed("CancelIoEx");
                    if (GetOverlappedResult(dir, pending, out count, true) || Marshal.GetLastWin32Error() != 995)
                        throw Failed("Cancelled change request");
                }
                dir.Dispose();
                if (!done.WaitOne(5000)) throw new IOException("Closing the directory left its request pending.");
            }
            Marshal.FreeHGlobal(pending);
            Marshal.FreeHGlobal(buffer);
        }

        // The name must stay available after every handle to the mapped file is closed.
        private static void MappedName(string path)
        {
            IntPtr section, view;
            using (SafeFileHandle file = Open(path, 0))
                if ((section = CreateFileMappingW(file, IntPtr.Zero, 2, 0, 0, null)) == IntPtr.Zero) throw Failed("Section");
            if ((view = MapViewOfFile(section, 4, 0, 0, UIntPtr.Zero)) == IntPtr.Zero) throw Failed("View");
            CloseHandle(section);
            var name = new StringBuilder(1024);
            int length = GetMappedFileNameW(new IntPtr(-1), view, name, name.Capacity);
            int error = Marshal.GetLastWin32Error();
            UnmapViewOfFile(view);
            if (length == 0) throw new Win32Exception(error, "GetMappedFileNameW");
            if (!name.ToString().EndsWith(path.Substring(2), StringComparison.OrdinalIgnoreCase))
                throw new IOException("Mapped name " + name);
        }

        public static void Run(string root)
        {
            long self;
            List<string> names = List(root, out self);
            if (names.Contains(".") || names.Contains("..")) throw new IOException("Dot entries in the root.");
            names = List(root + "folder", out self);
            if (names.Count < 3 || names[0] != "." || names[1] != ".." || self == 0) throw new IOException("Missing dot entries.");
            foreach (bool cancel in new[] { true, false }) Watch(root + "folder", cancel);
            Watch(root, true);
            MappedName(root + @"folder\large.bin");
            foreach (string bad in new[] { "*.txt", "folder\\a?b", "x<y" })
            {
                SafeFileHandle file = CreateFileW(root + bad, 0x80000000, 7, IntPtr.Zero, 3, 0, IntPtr.Zero);
                int error = Marshal.GetLastWin32Error();
                if (!file.IsInvalid || error != 123) throw new IOException("Opening " + bad + " gave Win32 " + error);
            }
            var volume = new StringBuilder(100);
            if (!GetVolumeNameForVolumeMountPointW(root, volume, volume.Capacity)) throw Failed("Volume name");
            using (SafeFileHandle handle = Open(@"\\.\" + root.Substring(0, 2), 0))
            {
                byte[] extents = new byte[32];
                uint used;
                if (!DeviceIoControl(handle, 0x00560000, null, 0, extents, 32, out used, IntPtr.Zero)) throw Failed("Disk extents");
                if (BitConverter.ToInt32(extents, 0) != 1 || BitConverter.ToInt64(extents, 16) != 1048576)
                    throw new IOException("Unexpected disk extents.");
                // Storage changes still have to be refused.
                if (DeviceIoControl(handle, 0x00560034, new byte[16], 16, null, 0, out used, IntPtr.Zero))
                    throw new IOException("Changed the partition attributes.");
            }
        }
    }
}
'@
}
[F2FSwinTests.Programs]::Run($root)

$expected = @(Get-ChildItem -LiteralPath ($root + 'crowded') -File | Sort-Object Name | ForEach-Object {
    $_.Name + (Get-FileHash -LiteralPath $_.FullName).Hash })
$null = cmd.exe /d /c "copy /y `"$($root)crowded\*.*`" `"$dst`""
if ($LASTEXITCODE) { throw "copy *.* returned $LASTEXITCODE" }
$copied = @(Get-ChildItem -LiteralPath $dst -File | Sort-Object Name | ForEach-Object {
    $_.Name + (Get-FileHash -LiteralPath $_.FullName).Hash })
if ($expected.Count -ne 240 -or ($expected -join '|') -cne ($copied -join '|')) { throw 'The wildcard copy differs.' }
"PASS dot entries, change notifications, mapped names, illegal names, volume queries and $($copied.Count) files from copy *.*"
