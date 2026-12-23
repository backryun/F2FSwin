# SPDX-License-Identifier: GPL-3.0-only
# Test dismount only on the disposable --sample GPT disk in the specified VM.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [switch]$WithoutLetter,
    [switch]$MappedView)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$expectedPartition = [guid]'f71410c5-68c4-4ef2-b301-d3334604176c'
if ($WithoutLetter) {
    # Test the fresh --sample disk before assigning any drive letter.
    $guest = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Virtual Machine\Guest\Parameters'
    if ($VMId -eq [guid]::Empty -or [guid]$guest.VirtualMachineId -ne $VMId -or
        (Get-CimInstance Win32_SystemDriver -Filter "Name='F2FSwin'").State -ne 'Running') {
        throw 'Wrong VM or driver state.'
    }
    $disks = @(Get-Disk | Where-Object { $_.PartitionStyle -eq 'GPT' -and $_.Guid -and
        [guid]$_.Guid -eq [guid]'3efb2aea-86ba-4dfa-8d96-79820e817e64' })
    if ($disks.Count -ne 1 -or $disks[0].IsBoot -or $disks[0].IsSystem -or $disks[0].Size -ne 136339456) {
        throw 'Expected only one matching sample disk.'
    }
    $parts = @(Get-Partition -DiskNumber $disks[0].Number | Where-Object { $_.Guid -and [guid]$_.Guid -eq $expectedPartition })
    if ($parts.Count -ne 1 -or $parts[0].Offset -ne 1048576 -or $parts[0].Size -ne 134217728 -or
        [int]$parts[0].DriveLetter -ne 0) { throw 'Expected the sample partition without a letter.' }
    $original = $parts[0]
    $guidRoots = @($original.AccessPaths | Where-Object {
        $_ -match '^\\\\\?\\Volume\{[a-f0-9-]{36}\}\\$'
    })
    if ($guidRoots.Count -ne 1) { throw 'Missing unique volume GUID path.' }
    $root = $guidRoots[0]
    $volumePath = $root.TrimEnd('\')
    'Testing via volume GUID without assigning a drive letter'
} else {
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
    if ([guid]$mount.PartitionGuid -ne $expectedPartition -or !$mount.PartitionReadOnly -or $mount.Label -cne 'F2FS-RO') {
        throw 'Expected the disposable read-only sample volume.'
    }
    $original = Get-Partition -DriveLetter $Letter
    $root = $mount.Root
    $volumePath = '\\.\' + $Letter + ':'
}

if (-not ('F2fsGuestDismount' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

public sealed class F2fsGuestDismount : IDisposable
{
    private const uint GenericRead = 0x80000000;
    private const uint ShareReadWrite = 3;
    private const uint OpenExisting = 3;
    private const uint StorageGetDeviceNumber = 0x002D1080;
    private const uint PageReadOnly = 0x02;
    private const uint FileMapRead = 0x04;
    private const int SampleLength = 13 * 1024 * 1024;
    public const uint Lock = 0x00090018;
    public const uint Unlock = 0x0009001C;
    public const uint Dismount = 0x00090020;

    [StructLayout(LayoutKind.Sequential)]
    private struct Luid
    {
        public uint Low;
        public int High;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct TokenPrivileges
    {
        public uint Count;
        public Luid Privilege;
        public uint Attributes;
    }

    [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFileW(string path, uint access, uint share, IntPtr attributes,
        uint disposition, uint flags, IntPtr template);

    [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFileMappingW(SafeFileHandle file, IntPtr attributes,
        uint protection, uint sizeHigh, uint sizeLow, string name);

    [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
    private static extern IntPtr MapViewOfFile(SafeFileHandle section, uint access, uint offsetHigh,
        uint offsetLow, UIntPtr length);

    [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
    private static extern bool UnmapViewOfFile(IntPtr view);

    [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
    private static extern bool DeviceIoControl(SafeFileHandle handle, uint code, IntPtr input, uint inputLength,
        [Out] byte[] output, uint outputLength, out uint returned, IntPtr overlapped);

    [DllImport("kernel32.dll", ExactSpelling = true)]
    private static extern IntPtr GetCurrentProcess();

    [DllImport("advapi32.dll", ExactSpelling = true, SetLastError = true)]
    private static extern bool OpenProcessToken(IntPtr process, uint access, out SafeFileHandle handle);

    [DllImport("advapi32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool LookupPrivilegeValueW(string system, string name, out Luid privilege);

    [DllImport("advapi32.dll", ExactSpelling = true, SetLastError = true)]
    private static extern bool AdjustTokenPrivileges(SafeFileHandle token, bool disableAll, ref TokenPrivileges state,
        uint previousLength, out TokenPrivileges previous, out uint returned);

    [DllImport("advapi32.dll", EntryPoint = "AdjustTokenPrivileges", ExactSpelling = true, SetLastError = true)]
    private static extern bool RestoreTokenPrivileges(SafeFileHandle token, bool disableAll, ref TokenPrivileges state,
        uint previousLength, IntPtr previous, IntPtr returned);

    private SafeFileHandle token;
    private TokenPrivileges previous;

    private static Win32Exception Failed(string operation, int error)
    {
        return new Win32Exception(error, operation + " failed, Win32 " + error);
    }

    public F2fsGuestDismount()
    {
        // TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY. Restore the previous state
        // in this process even if a volume operation throws.
        if (!OpenProcessToken(GetCurrentProcess(), 0x28, out token))
            throw Failed("OpenProcessToken", Marshal.GetLastWin32Error());
        try
        {
            TokenPrivileges state = new TokenPrivileges { Count = 1, Attributes = 2 };
            if (!LookupPrivilegeValueW(null, "SeManageVolumePrivilege", out state.Privilege))
                throw Failed("LookupPrivilegeValueW", Marshal.GetLastWin32Error());
            uint returned;
            uint length = (uint)Marshal.SizeOf(typeof(TokenPrivileges));
            bool enabled = AdjustTokenPrivileges(token, false, ref state, length, out previous, out returned);
            int error = Marshal.GetLastWin32Error();
            if (!enabled || error != 0)
                throw Failed("Enable SeManageVolumePrivilege", error);
        }
        catch
        {
            token.Dispose();
            throw;
        }
    }

    public void Dispose()
    {
        if (token.IsClosed)
            return;
        try
        {
            if (previous.Count != 0)
            {
                bool restored = RestoreTokenPrivileges(token, false, ref previous, 0, IntPtr.Zero, IntPtr.Zero);
                int error = Marshal.GetLastWin32Error();
                if (!restored || error != 0)
                    throw Failed("Restore SeManageVolumePrivilege", error);
            }
        }
        finally
        {
            token.Dispose();
        }
    }

    public static SafeFileHandle OpenVolume(string path)
    {
        SafeFileHandle handle = CreateFileW(path, GenericRead, ShareReadWrite, IntPtr.Zero, OpenExisting, 0, IntPtr.Zero);
        int error = Marshal.GetLastWin32Error();
        if (!handle.IsInvalid)
            return handle;
        handle.Dispose();
        throw Failed("CreateFileW " + path, error);
    }

    public static void CheckRetrievalBase(SafeFileHandle handle)
    {
        const uint getRetrievalPointerBase = 0x90234;
        byte[] result = BitConverter.GetBytes(-1L);
        uint returned;
        if (!DeviceIoControl(handle, getRetrievalPointerBase, IntPtr.Zero, 0, result, 8, out returned, IntPtr.Zero))
            throw Failed("FSCTL_GET_RETRIEVAL_POINTER_BASE", Marshal.GetLastWin32Error());
        if (returned != 8 || BitConverter.ToInt64(result, 0) != 0)
            throw new IOException("Expected F2FS blocks relative to volume sector zero.");
        result = BitConverter.GetBytes(-1L);
        uint shortBytes = 0;
        bool ok = DeviceIoControl(handle, getRetrievalPointerBase, IntPtr.Zero, 0, result, 7, out shortBytes, IntPtr.Zero);
        int error = Marshal.GetLastWin32Error();
        if (ok || error != 122 || shortBytes != 0 || BitConverter.ToInt64(result, 0) != -1)
            throw new IOException("Short retrieval base " + ok + ", Win32 " + error + ", bytes " + shortBytes);
    }

    public static uint[] GetDeviceNumbers(SafeFileHandle handle)
    {
        uint returned;
        byte[] number = new byte[12]; // STORAGE_DEVICE_NUMBER, three DWORDs
        if (!DeviceIoControl(handle, StorageGetDeviceNumber, IntPtr.Zero, 0, number, (uint)number.Length,
                out returned, IntPtr.Zero))
            throw Failed("IOCTL_STORAGE_GET_DEVICE_NUMBER", Marshal.GetLastWin32Error());
        if (returned != number.Length)
            throw new InvalidOperationException("Incomplete STORAGE_DEVICE_NUMBER.");
        return new uint[] { BitConverter.ToUInt32(number, 4), BitConverter.ToUInt32(number, 8) };
    }

    public static int ProbeFileOpen(string path)
    {
        using (SafeFileHandle handle = CreateFileW(path, GenericRead, ShareReadWrite, IntPtr.Zero,
            OpenExisting, 0, IntPtr.Zero))
        {
            int error = Marshal.GetLastWin32Error();
            return handle.IsInvalid ? error : 0;
        }
    }

    // Win32 volume GUID paths need not have a PowerShell drive.
    public static string HashFile(string path)
    {
        using (SafeFileHandle handle = OpenVolume(path))
        using (var stream = new System.IO.FileStream(handle, System.IO.FileAccess.Read))
        using (var sha = System.Security.Cryptography.SHA256.Create())
            return BitConverter.ToString(sha.ComputeHash(stream)).Replace("-", "");
    }

    public static IntPtr MapSample(string path)
    {
        // Leave just the view in use, with both the file and section handles closed.
        using (SafeFileHandle file = OpenVolume(path))
        using (SafeFileHandle section = CreateFileMappingW(file, IntPtr.Zero, PageReadOnly, 0, 0, null))
        {
            if (section.IsInvalid)
                throw Failed("CreateFileMappingW", Marshal.GetLastWin32Error());
            IntPtr view = MapViewOfFile(section, FileMapRead, 0, 0, new UIntPtr((uint)SampleLength));
            if (view == IntPtr.Zero)
                throw Failed("MapViewOfFile", Marshal.GetLastWin32Error());
            return view;
        }
    }

    public static string HashMappedSample(IntPtr view)
    {
        // The first byte was read before locking. Reading the full view now also
        // touches the later pages that were not faulted in by that first read.
        byte[] bytes = new byte[SampleLength];
        Marshal.Copy(view, bytes, 0, bytes.Length);
        using (var sha = System.Security.Cryptography.SHA256.Create())
            return BitConverter.ToString(sha.ComputeHash(bytes)).Replace("-", "");
    }

    public static void UnmapSample(IntPtr view)
    {
        if (!UnmapViewOfFile(view))
            throw Failed("UnmapViewOfFile", Marshal.GetLastWin32Error());
    }

    public static void Control(SafeFileHandle handle, uint code, string name)
    {
        uint returned;
        if (!DeviceIoControl(handle, code, IntPtr.Zero, 0, null, 0, out returned, IntPtr.Zero))
            throw Failed(name, Marshal.GetLastWin32Error());
    }
}
'@
}

function Assert-Locked([string]$Path, [string]$State) {
    $status = [F2fsGuestDismount]::ProbeFileOpen($Path)
    # Access denied, not ready (dismounted), sharing violation or device busy.
    if ($status -notin 5,21,32,170) {
        throw "File open during $State returned unexpected Win32 $status."
    }
    "$State blocked file open with Win32 $status"
}

function Assert-SampleHash([string]$Path) {
    $digest = [F2fsGuestDismount]::HashFile($Path)
    if ($digest -ne '327ebca47b0cb611ada6dfcbcae6d404a8f42045c105bee023bb412e589eb291') {
        throw "Wrong sample hash for $Path."
    }
    $digest
}

$filePath = $root + 'folder\large.bin'
$initialHash = Assert-SampleHash $filePath
"Verified $filePath SHA256=$initialHash"

if ([guid]$original.Guid -ne $expectedPartition -or !$original.IsReadOnly -or
    $original.IsSystem -or $original.IsBoot) { throw 'Unexpected sample mapping.' }
$privilege = [F2fsGuestDismount]::new()
try {
    foreach ($release in 'Unlock','Close') {
        $partition = Get-Partition -DiskNumber $original.DiskNumber -PartitionNumber $original.PartitionNumber
        if ([guid]$partition.Guid -ne $expectedPartition -or !$partition.IsReadOnly -or
            $partition.IsBoot -or $partition.IsSystem) {
            throw 'Unexpected partition before opening the volume.'
        }
        if ($WithoutLetter -and ([int]$partition.DriveLetter -ne 0 -or $partition.AccessPaths -notcontains $guidRoots[0])) {
            throw 'Unexpected access path during GUID-only trial.'
        }
        $handle = [F2fsGuestDismount]::OpenVolume($volumePath)
        try {
            $numbers = [F2fsGuestDismount]::GetDeviceNumbers($handle)
            if ($numbers[0] -ne $partition.DiskNumber -or $numbers[1] -ne $partition.PartitionNumber) {
                throw 'Open handle does not refer to the verified disk and partition.'
            }

            [F2fsGuestDismount]::CheckRetrievalBase($handle)
            'PASS volume-relative retrieval base and short buffer.'
            # A real open file must keep the exclusive lock from succeeding.
            $busy = [F2fsGuestDismount]::OpenVolume($filePath)
            try {
                try {
                    [F2fsGuestDismount]::Control($handle, [F2fsGuestDismount]::Lock, 'FSCTL_LOCK_VOLUME')
                    throw 'Volume lock granted while a sample file was open.'
                } catch {
                    $reason = $_.Exception.GetBaseException()
                    if ($reason -isnot [ComponentModel.Win32Exception] -or
                        $reason.NativeErrorCode -notin 5,32,170) { throw }
                    "In-use lock refused with Win32 $($reason.NativeErrorCode)"
                }
            } finally {
                $busy.Dispose()
            }
            if ($MappedView) {
                $view = [F2fsGuestDismount]::MapSample($filePath)
                try {
                    $null = [Runtime.InteropServices.Marshal]::ReadByte($view, 0)
                    try {
                        [F2fsGuestDismount]::Control($handle, [F2fsGuestDismount]::Lock, 'FSCTL_LOCK_VOLUME')
                        throw 'Volume lock granted with a live read-only mapped view.'
                    } catch {
                        $reason = $_.Exception.GetBaseException()
                        if ($reason -isnot [ComponentModel.Win32Exception] -or
                            $reason.NativeErrorCode -notin 5,32,170) { throw }
                        "Mapped view lock refused with Win32 $($reason.NativeErrorCode)"
                    }
                    $viewHash = [F2fsGuestDismount]::HashMappedSample($view)
                    if ($viewHash -cne $initialHash) { throw 'Wrong SHA256 through the read-only mapped view.' }
                    "Read-only mapped view SHA256=$viewHash after lock attempt"
                } finally {
                    [F2fsGuestDismount]::UnmapSample($view)
                }
                'Read-only view unmapped'
            }
            # Allow transient readers to finish. Only retry contention on
            # this verified volume handle, never force a dismount.
            for ($retry = 0; ; $retry++) {
                try {
                    [F2fsGuestDismount]::Control($handle, [F2fsGuestDismount]::Lock, 'FSCTL_LOCK_VOLUME')
                    break
                } catch {
                    $reason = $_.Exception.GetBaseException()
                    if ($reason -isnot [ComponentModel.Win32Exception] -or
                        $reason.NativeErrorCode -notin 5,32,170 -or $retry -ge 30) { throw }
                    if ($retry % 10 -eq 0) { "Waiting for other volume users ($retry s)" }
                    Start-Sleep -Seconds 1
                }
            }
            "$release cycle FSCTL_LOCK_VOLUME succeeded"
            Assert-Locked $filePath 'Locked'

            [F2fsGuestDismount]::Control($handle, [F2fsGuestDismount]::Dismount, 'FSCTL_DISMOUNT_VOLUME')
            "$release cycle FSCTL_DISMOUNT_VOLUME succeeded"
            Assert-Locked $filePath 'Dismounted while locked'

            if ($release -eq 'Unlock') {
                [F2fsGuestDismount]::Control($handle, [F2fsGuestDismount]::Unlock, 'FSCTL_UNLOCK_VOLUME')
                'FSCTL_UNLOCK_VOLUME succeeded'
            }
        } finally {
            $handle.Dispose()
        }
        "$release cycle remount SHA256=$(Assert-SampleHash $filePath)"
    }
} finally {
    $privilege.Dispose()
}
'PASS Dismount explicit unlock and close-only release'
