# SPDX-License-Identifier: GPL-3.0-only
# Attach the disk of New-LinuxGptDisk.py. Windows hides both of its partitions.
# The F2FS one must get a drive letter while the driver serves it and lose it
# otherwise. The ext4 one must stay hidden. Stage Test-GuestRead.ps1 and the
# manifest next to this script.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [switch]$Recovery, [ValidateRange(1,1000)][int]$Rounds = 10)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId) { throw 'Wrong guest.' }
$diskId = [guid]'cb777021-49c7-4820-96fd-240308408b3d'
$f2fs = [guid]'48864cf5-2ce5-4073-a408-e67a41fec9a7'
$label = if ($Recovery) { 'F2FS-RECOVER' } else { 'F2FS-MODERN' }
$disk = @(Get-Disk | Where-Object { $_.Guid -and [guid]$_.Guid -eq $diskId })
if ($disk.Count -ne 1 -or $disk[0].IsBoot -or $disk[0].IsSystem -or $disk[0].Size -ne 153190400) { throw 'Wrong test disk.' }
$number = $disk[0].Number

if (!('F2FSwinTests.Letters' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Letters
    {
        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        private struct Privilege { public int Count; public long Luid; public int Attributes; }
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inSize,
            [Out] uint[] output, uint size, out uint used, IntPtr overlapped);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool OpenProcessToken(IntPtr process, uint access, out SafeFileHandle token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool LookupPrivilegeValueW(string system, string name, out long luid);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool AdjustTokenPrivileges(SafeFileHandle token, bool disableAll, ref Privilege state,
            uint length, IntPtr previous, IntPtr returned);

        private static void Check(bool condition, string what)
        {
            if (!condition) throw new Win32Exception(Marshal.GetLastWin32Error(), what);
        }

        private static SafeFileHandle Open(string path, uint access)
        {
            SafeFileHandle handle = CreateFileW(path, access, 7, IntPtr.Zero, 3, 0, IntPtr.Zero);
            Check(!handle.IsInvalid, path);
            return handle;
        }

        public static void Allow(string name)
        {
            SafeFileHandle token;
            Check(OpenProcessToken(Process.GetCurrentProcess().Handle, 0x28, out token), "Token");
            using (token)
            {
                var state = new Privilege { Count = 1, Attributes = 2 };
                Check(LookupPrivilegeValueW(null, name, out state.Luid) &&
                    AdjustTokenPrivileges(token, false, ref state, 0, IntPtr.Zero, IntPtr.Zero) &&
                    Marshal.GetLastWin32Error() == 0, name);
            }
        }

        public static void Pause(bool on)
        {
            using (SafeFileHandle device = Open(@"\\?\GLOBALROOT\FileSystem\F2FSwinControl", 0))
            {
                uint used;
                Check(DeviceIoControl(device, on ? 0x82004u : 0x82008u, IntPtr.Zero, 0, new uint[3], 12, out used, IntPtr.Zero), "Pause");
            }
        }

        public static bool Dismount(int disk, int partition, int tries)
        {
            using (SafeFileHandle volume = Open(@"\\?\GLOBALROOT\Device\Harddisk" + disk + @"\Partition" + partition, 0x80000000))
            {
                uint used;
                for (; !DeviceIoControl(volume, 0x00090018, IntPtr.Zero, 0, null, 0, out used, IntPtr.Zero); Thread.Sleep(50))
                    if (--tries <= 0) return false;
                Check(DeviceIoControl(volume, 0x00090020, IntPtr.Zero, 0, null, 0, out used, IntPtr.Zero), "Dismount");
                return true;
            }
        }
    }
}
'@
}

# The letter follows a moment after the mount, and so does its removal.
function Wait-Letter([bool]$Present, [string]$When) {
    $limit = [Diagnostics.Stopwatch]::StartNew()
    do {
        $found = @([IO.DriveInfo]::GetDrives() | Where-Object { $_.IsReady -and $_.DriveFormat -ceq 'F2FS' -and $_.VolumeLabel -ceq $label })
        if ($found.Count -gt 1) { throw "Several letters $When." }
        if ([bool]$found.Count -eq $Present) { return $(if ($Present) { $found[0].Name.Substring(0, 1) }) }
        Start-Sleep -Milliseconds 50
    } while ($limit.Elapsed.TotalSeconds -lt 15)
    throw "$(if ($Present) { 'No drive letter' } else { 'The drive letter is still there' }) $When."
}
# The storage service notices a change a little later still.
function Assert-Partitions([string]$Letter, [string]$When) {
    $expected = if ($Letter) { "${Letter}:\ \\?\Volume{$f2fs}\" } else { '' }
    $limit = [Diagnostics.Stopwatch]::StartNew()
    do {
        $parts = @(Get-Partition -DiskNumber $number | Sort-Object PartitionNumber)
        if ($parts.Count -ne 2 -or @($parts | Where-Object { !$_.IsHidden }).Count) { throw "Unexpected partitions $When." }
        if ($parts[0].AccessPaths -or [int]$parts[0].DriveLetter) { throw "The ext4 partition has a name $When." }
        $paths = "$($parts[1].AccessPaths)"
        if ($paths -eq $expected) { return }
        Start-Sleep -Milliseconds 200
    } while ($limit.Elapsed.TotalSeconds -lt 10)
    throw "Access paths ${When}: '$paths'"
}
function Test-Contents([string]$Letter) {
    if ($Recovery) {
        if ((Get-FileHash -LiteralPath "${Letter}:\added.txt").Hash -ne
            'd0b82bce79938360464158c1f74beb9087d1130322fafdc1d07dfb648ae33f25') { throw 'Wrong recovered file.' }
    } else {
        $result = & "$PSScriptRoot\Test-GuestRead.ps1" -Root "${Letter}:\" -Manifest "$PSScriptRoot\linux-7.3.8-expected.json"
        if ($result.FilesVerified -ne 7) { throw 'Incomplete read test.' }
    }
    # Enumerators in this process can keep a directory open until then.
    [GC]::Collect()
    [GC]::WaitForPendingFinalizers()
}

[F2FSwinTests.Letters]::Allow('SeLoadDriverPrivilege')
[F2FSwinTests.Letters]::Allow('SeManageVolumePrivilege')
$letter = Wait-Letter $true 'after attaching the disk'
Assert-Partitions $letter 'after attaching the disk'
Test-Contents $letter
try {
    for ($i = 0; $i -lt $Rounds; $i++) {
        [F2FSwinTests.Letters]::Pause($true)
        if (![F2FSwinTests.Letters]::Dismount($number, 2, 100)) { throw 'The volume is in use.' }
        $null = Wait-Letter $false 'while paused'
        if ($i -eq 0) { Assert-Partitions '' 'while paused' }
        [F2FSwinTests.Letters]::Pause($false)
        if ((Wait-Letter $true 'after resuming') -ne $letter) { throw 'Another drive letter after resuming.' }
    }
    # A volume in use stays, and so does its letter.
    $open = [IO.File]::OpenRead((Get-ChildItem -LiteralPath "${letter}:\" -File | Where-Object Length | Select-Object -First 1).FullName)
    try {
        [F2FSwinTests.Letters]::Pause($true)
        if ([F2FSwinTests.Letters]::Dismount($number, 2, 5)) { throw 'Dismounted a volume in use.' }
        Start-Sleep -Milliseconds 500
        Assert-Partitions $letter 'with a file open'
    } finally { $open.Dispose() }
} finally { [F2FSwinTests.Letters]::Pause($false) }
# Without a pause, the volume comes back by itself.
if (![F2FSwinTests.Letters]::Dismount($number, 2, 100)) { throw 'The volume is in use.' }
if ((Wait-Letter $true 'after a dismount') -ne $letter) { throw 'Another drive letter after a dismount.' }
Set-Disk -Number $number -IsOffline $true
$null = Wait-Letter $false 'while the disk is offline'
Set-Disk -Number $number -IsOffline $false
if ((Wait-Letter $true 'after the disk came back') -ne $letter) { throw 'Another drive letter after the disk came back.' }
Assert-Partitions $letter 'at the end'
Test-Contents $letter
"PASS drive letter $letter of $label over $Rounds pauses, a dismount and an offline disk. The ext4 partition stayed hidden."
