# SPDX-License-Identifier: GPL-3.0-only
# Only for a disposable copy of the dedicated --writable-backing VHD.
# These operations could modify that copy if write protection is broken.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'S')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -WritableBacking
if ($mount.DiskReadOnly -or $mount.PartitionReadOnly -or $mount.Label -cne 'F2FS-MODERN') {
    throw 'Unexpected protection or label on the control disk.'
}
$root = $mount.Root
$path = $root + 'tiny.txt'
$expected = '01b6630a0c93fd1039893aa6454719ca64fd6bfd3453e32616d9c1accc07f422'
if ((Get-FileHash -LiteralPath $path).Hash -ne $expected) { throw 'Wrong test file.' }
if (-not ('F2fsGuestProbe' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading.Tasks;

public static class F2fsGuestProbe {
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool GetVolumeInformationW(string root, IntPtr label, uint labelLength,
        out uint serial, out uint maxName, out uint flags, IntPtr fsName, uint fsLength);
    public static bool ReadOnly(string root) {
        uint serial, maxName, flags;
        if (!GetVolumeInformationW(root, IntPtr.Zero, 0, out serial, out maxName, out flags, IntPtr.Zero, 0))
            throw new Win32Exception(Marshal.GetLastWin32Error());
        return (flags & 0x80000) != 0; // FILE_READ_ONLY_VOLUME
    }
    public static void CheckReads(string path, string expected) {
        Parallel.For(0, 64, new ParallelOptions { MaxDegreeOfParallelism=4 }, i => {
            using (var sha = SHA256.Create())
            using (var stream = File.OpenRead(path)) {
                string hash = BitConverter.ToString(sha.ComputeHash(stream)).Replace("-", "");
                if (!hash.Equals(expected, StringComparison.OrdinalIgnoreCase))
                    throw new IOException("Hash mismatch in parallel read " + i);
            }
        });
    }
}
'@
}
function Assert-Refused([string]$Operation, [scriptblock]$Action) {
    try { & $Action } catch {
        $code = $_.Exception.GetBaseException().HResult -band 65535
        if ($code -notin 5,19) { throw }
        return "$Operation denied, Win32 $code"
    }
    throw "Unexpected success for $Operation on the control disk."
}
if (![F2fsGuestProbe]::ReadOnly($root)) { throw 'Missing FILE_READ_ONLY_VOLUME.' }
"DiskReadOnly=$($mount.DiskReadOnly) PartitionReadOnly=$($mount.PartitionReadOnly)"
"$root F2FS FILE_READ_ONLY_VOLUME=True"
"Write open denied, Win32 $($mount.WriteOpenDeniedWin32)"
$new = $root + 'probe-' + [guid]::NewGuid().ToString('N') + '.tmp'
# Recheck the letter directly before making mutation requests.
$p = Get-Partition -DriveLetter $Letter
if ([guid]$p.Guid -ne [guid]'96c310cc-2cfb-401c-85b4-e953d30ffe08' -or $p.IsBoot -or $p.IsSystem) {
    throw 'Control disk changed.'
}
Assert-Refused Create    { [IO.File]::Open($new, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write).Dispose() }
Assert-Refused Overwrite { [IO.File]::Open($path, [IO.FileMode]::Create, [IO.FileAccess]::Write).Dispose() }
Assert-Refused Rename    { [IO.File]::Move($path, $new) }
Assert-Refused Delete    { [IO.File]::Delete($path) }
if ([IO.File]::Exists($new)) { throw 'Probe file exists after refusal.' }
[F2fsGuestProbe]::CheckReads($path, $expected)
'PASS 64 SHA256 reads after denials (parallelism limit 4)'
