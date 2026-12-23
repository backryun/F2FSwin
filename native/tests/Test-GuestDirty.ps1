# SPDX-License-Identifier: GPL-3.0-only
# Query the disposable default, --recovery and --remount volumes.
[CmdletBinding(DefaultParameterSetName='Clean')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'R',
    [Parameter(ParameterSetName='Recovery')][switch]$Recovery,
    [Parameter(ParameterSetName='Remount')][switch]$Remount
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mode = @{}
if ($Recovery) { $mode.Recovery = $true }
if ($Remount) { $mode.Remount = $true }
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS') { throw 'Wrong volume.' }
if (!('F2FSwinTests.Dirty' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests {
    public static class Dirty {
        const uint IsVolumeDirty = 0x90078;
        [DllImport("kernel32.dll", ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        static extern SafeFileHandle CreateFileW(string path, uint access, uint share, IntPtr security,
                                                 uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inBytes,
                                            [In, Out] byte[] output, uint size, out uint used, IntPtr overlapped);
        public static void Check(string path, uint expected, bool volume) {
            using (SafeFileHandle handle = CreateFileW(path, 0x80000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
                if (handle.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error());
                foreach (uint size in new uint[] { 4, 0, 3, 8 }) {
                    byte[] result = BitConverter.GetBytes(0x1122334455667788UL);
                    uint used;
                    bool ok = DeviceIoControl(handle, IsVolumeDirty, IntPtr.Zero, 0,
                                              result, size, out used, IntPtr.Zero);
                    int error = Marshal.GetLastWin32Error();
                    if (volume && size >= 4) {
                        if (!ok) throw new Win32Exception(error);
                        if (used != 4 || BitConverter.ToUInt32(result, 0) != expected ||
                            BitConverter.ToUInt32(result, 4) != 0x11223344)
                            throw new IOException("Wrong dirty mask or length.");
                    } else if (ok || BitConverter.ToUInt64(result, 0) != 0x1122334455667788UL ||
                               (error != 87 && error != 1784)) {
                        throw new IOException("Unexpected query result " + path + " " + size + " " + error);
                    }
                }
            }
        }
    }
}
'@
}
$expected = [uint32]($Recovery -or $Remount)
$file = if ($expected) { 'added.txt' } else { 'tiny.txt' }
$volume = '\\.\' + $Letter + ':'
[F2FSwinTests.Dirty]::Check($volume, $expected, $true)
[F2FSwinTests.Dirty]::Check(($mount.Root + $file), $expected, $false)
if ($expected) {
    & "$PSScriptRoot\Test-GuestRecovery.ps1" -VMId $VMId -Letter $Letter -Remount:$Remount
}
[F2FSwinTests.Dirty]::Check($volume, $expected, $true)
"PASS $($mount.Label) $($PSCmdlet.ParameterSetName) dirty=$expected, file rejection, short buffers and reopen."
