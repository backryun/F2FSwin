# SPDX-License-Identifier: GPL-3.0-only
# Expected totals exclude the prefix before segment zero. The available
# block counts come from the two 64-bit counters of the latest checkpoint.
[CmdletBinding(DefaultParameterSetName='Standard')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [Parameter(ParameterSetName='Packed')][switch]$PackedSsa,
    [Parameter(ParameterSetName='Readonly')][switch]$ReadonlyLayout,
    [Parameter(ParameterSetName='Remount')][switch]$Remount,
    [Parameter(ParameterSetName='Recovery')][switch]$Recovery,
    [Parameter(ParameterSetName='Wide')][switch]$Wide
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mode = @{}
$block = 4096
$total = 32768 - 512
$free = 22016 - 17
if ($PackedSsa -or $Wide) {
    $block = 16384
    $total = 16384 - 512
    if ($PackedSsa) { $free = 5120 - 2185; $mode.PackedSsa = $true }
    else { $free = 5120 - 905; $mode.Wide = $true }
} elseif ($ReadonlyLayout) {
    $mode.ReadonlyLayout = $true
    $total = 32768 - 2
    $free = 28160 - 1034
} elseif ($Remount) {
    $mode.Remount = $true
    $free = 22016 - 6
} elseif ($Recovery) {
    $mode.Recovery = $true
    $free = 22016 - 7
}
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS') { throw 'Wrong volume.' }
if (!('F2FSwinTests.Space' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
namespace F2FSwinTests {
    public static class Space {
        [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        static extern bool GetDiskFreeSpace(string root, out uint sectors, out uint bytes,
                                            out uint free, out uint total);
        [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        static extern bool GetDiskFreeSpaceEx(string root, out ulong available, out ulong bytes, out ulong free);
        [StructLayout(LayoutKind.Sequential)]
        struct Details {
            public ulong Total, Free, PoolUnavailable, CallerTotal, CallerFree, CallerPoolUnavailable;
            public ulong Used, Reserved, Reserve, Committed, Pool;
            public uint Sectors, SectorBytes;
        }
        [DllImport("kernel32.dll", CharSet=CharSet.Unicode)]
        static extern int GetDiskSpaceInformation(string root, out Details info);

        public static void Check(string root, ulong block, ulong expected, ulong remaining) {
            uint sectors, bytes, free, total;
            if (!GetDiskFreeSpace(root, out sectors, out bytes, out free, out total)) throw new Win32Exception();
            if (sectors * bytes != block || free != remaining || total != expected)
                throw new IOException("GetDiskFreeSpace " + free + "/" + total);
            ulong caller, length, actual;
            if (!GetDiskFreeSpaceEx(root, out caller, out length, out actual)) throw new Win32Exception();
            if (length != expected * block || actual != remaining * block || caller != actual)
                throw new IOException("GetDiskFreeSpaceEx " + caller + "/" + actual + "/" + length);
            Details d;
            Marshal.ThrowExceptionForHR(GetDiskSpaceInformation(root, out d));
            if (d.Total != expected || d.CallerTotal != expected || d.Free != remaining ||
                d.CallerFree != remaining || d.Committed != remaining || d.Used != expected - remaining ||
                d.Sectors * d.SectorBytes != block || d.Reserved != 0 || d.Pool != 0)
                throw new IOException("GetDiskSpaceInformation " + d.Free + "/" + d.Total + " used " + d.Used);
        }
    }
}
'@
}
[F2FSwinTests.Space]::Check($mount.Root, $block, $total, $free)
$drive = [IO.DriveInfo]::new($mount.Root)
if ($drive.TotalSize -ne $total * $block -or $drive.TotalFreeSpace -ne $free * $block -or
    $drive.AvailableFreeSpace -ne $free * $block) { throw 'DriveInfo mismatch.' }
"PASS $($PSCmdlet.ParameterSetName) $free/$total blocks of $block bytes, three Win32 queries and DriveInfo."
