# SPDX-License-Identifier: GPL-3.0-only
# Run in the disposable Windows guest with all six New-SectorDisks.py copies attached.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [ValidatePattern('^[D-U]$')][string]$Letter = 'T'
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
if (!('F2SectorProbe' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

public static class F2SectorProbe {
    [StructLayout(LayoutKind.Sequential)]
    struct Storage {
        public uint Logical, Atomic, Performance, Effective, Flags, SectorOffset, PartitionOffset;
    }
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int type, out Storage info, int size);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool GetDiskFreeSpace(string root, out uint sectors, out uint bytes, out uint free, out uint total);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern SafeFileHandle CreateFile(string path, uint access, int share, IntPtr sa,
        int disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool SetFilePointerEx(SafeFileHandle handle, long offset, out long actual, int origin);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool ReadFile(SafeFileHandle handle, IntPtr buffer, int length, out int read, IntPtr overlapped);

    static void CheckBytes(byte[] data, int offset, int count) {
        for (int i = 0; i < count; ++i) {
            int p = offset + i;
            if (data[i] != (p * 17 + p / 512 + p / 4096) % 251)
                throw new InvalidDataException("Data mismatch at " + p);
        }
    }

    public static string Check(string path, int block, int logical, int physical) {
        uint sectors, bytes, free, total;
        if (!GetDiskFreeSpace(Path.GetPathRoot(path), out sectors, out bytes, out free, out total))
            throw new Win32Exception();
        if (bytes != logical || sectors * bytes != block)
            throw new InvalidDataException("Allocation geometry " + sectors + " x " + bytes);
        Storage info;
        byte[] data = new byte[block + 3];
        using (var file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1, FileOptions.RandomAccess)) {
            if (!GetFileInformationByHandleEx(file.SafeFileHandle, 16, out info, Marshal.SizeOf(typeof(Storage))))
                throw new Win32Exception();
            if (info.Logical != logical || info.Atomic != physical || info.Performance != physical ||
                info.Effective != physical)
                throw new InvalidDataException(String.Format("FileStorageInfo {0}/{1}/{2}/{3}",
                    info.Logical, info.Atomic, info.Performance, info.Effective));
            if (file.Length != 262281) throw new InvalidDataException("Length");
            foreach (int edge in new int[] {512, 4096, 16384, 131072, (int)file.Length}) {
                file.Position = edge - 1;
                int count = file.Read(data, 0, data.Length);
                if (count != Math.Min(data.Length, file.Length - edge + 1))
                    throw new InvalidDataException("Short read at " + edge);
                CheckBytes(data, edge - 1, count);
            }
            if (file.ReadByte() != -1) throw new InvalidDataException("EOF");
        }
        // FILE_FLAG_NO_BUFFERING, aligned memory and logical-sector-sized reads.
        using (var raw = CreateFile(path, 0x80000000, 1, IntPtr.Zero, 3, 0x20000000, IntPtr.Zero)) {
            if (raw.IsInvalid) throw new Win32Exception();
            IntPtr baseAddress = Marshal.AllocHGlobal(4095 + 2 * logical);
            try {
                var aligned = new IntPtr((baseAddress.ToInt64() + 4095) & ~4095L);
                byte[] pair = new byte[2 * logical];
                foreach (int offset in new int[] {logical, block - logical, 131072 - logical}) {
                    long position;
                    int count;
                    if (!SetFilePointerEx(raw, offset, out position, 0) ||
                        !ReadFile(raw, aligned, pair.Length, out count, IntPtr.Zero))
                        throw new Win32Exception();
                    if (position != offset || count != pair.Length) throw new InvalidDataException("Aligned read");
                    Marshal.Copy(aligned, pair, 0, count);
                    CheckBytes(pair, offset, count);
                }
            } finally { Marshal.FreeHGlobal(baseAddress); }
        }
        return String.Format("{0}/{1}/{2}/{3} AU={4} flags={5:x} offsets={6}/{7}",
            info.Logical, info.Atomic, info.Performance, info.Effective, bytes * sectors,
            info.Flags, info.SectorOffset, info.PartitionOffset);
    }
}
'@
}
$expected = '35d96d0f9ff182cb44511906f9a44a393cb4485ce3426f393a00a3ba5fd66b54'
foreach ($n in 1..6) {
    $drive = [char]([int][char]$Letter.ToUpperInvariant() + $n - 1)
    $block = if ($n -le 3) { 4096 } else { 16384 }
    $logical = if ($n % 3 -eq 0) { 4096 } else { 512 }
    $physical = if ($n % 3 -eq 1) { 512 } else { 4096 }
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $drive -SectorCase $n
    $disk = Get-Disk -Number (Get-Partition -DriveLetter $drive).DiskNumber
    if ($disk.LogicalSectorSize -ne $logical -or $disk.PhysicalSectorSize -ne $physical) {
        throw "Unexpected disk geometry on $drive ($($disk.LogicalSectorSize)/$($disk.PhysicalSectorSize))"
    }
    $path = $mount.Root + 'probe.bin'
    $info = [F2SectorProbe]::Check($path, $block, $logical, $physical)
    if ((Get-FileHash -LiteralPath $path).Hash -ne $expected) { throw "Source hash on $drive" }
    $copy = [IO.Path]::GetTempFileName()
    try {
        [IO.File]::Copy($path, $copy, $true)
        if ((Get-FileHash -LiteralPath $copy).Hash -ne $expected) { throw "Copy hash on $drive" }
    } finally {
        # File.Copy preserves ReadOnly on the guest's local copy.
        Remove-Item -LiteralPath $copy -Force
    }
    "PASS $drive $info write=$($mount.WriteOpenDeniedWin32)"
}
'PASS 6/6 disk, file and allocation geometry, buffered and direct reads, EOF, SHA-256 and copy.'
