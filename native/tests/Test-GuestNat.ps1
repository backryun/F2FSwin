# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -LargeNat
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-NAT' -or !$mount.PartitionReadOnly) {
    throw 'Expected the read-only large NAT fixture.'
}
if (-not ('F2NatId' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class F2NatId {
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int infoClass,
        [Out] byte[] buffer, uint size);
    public static long Read(SafeFileHandle handle) {
        byte[] data = new byte[24];
        if (!GetFileInformationByHandleEx(handle, 18, data, 24))
            throw new Win32Exception(Marshal.GetLastWin32Error());
        if (BitConverter.ToInt64(data, 16) != 0) throw new InvalidOperationException("High file ID");
        return BitConverter.ToInt64(data, 8);
    }
}
'@
}
$files = @(
    @('before.bin',14195999,8193,'4575817eff51c4196aaaa437716f557e85a9f8468a9b5bf801743bfbc1ddfe04'),
    @('after.bin',14196000,8293,'f680463c69a98f076363fdacd702f172d5033c163f029bd9fbb600d38726285c')
)
foreach ($file in $files) {
    $path = Join-Path $mount.Root $file[0]
    $stream = [IO.File]::OpenRead($path)
    try {
        $id = [F2NatId]::Read($stream.SafeFileHandle)
        if ($id -ne $file[1] -or $stream.Length -ne $file[2]) { throw "Unexpected file ID $id or size for $path" }
        if ((Get-FileHash -InputStream $stream -Algorithm SHA256).Hash -ne $file[3]) { throw "SHA-256 mismatch $path" }
        "PASS $path ID $id size $($stream.Length) SHA-256"
    } finally {
        $stream.Dispose()
    }
}
$names = [IO.Directory]::GetFiles($mount.Root)
if ($names.Count -ne 504) { throw "Unexpected file count $($names.Count)" }
"PASS 320 GiB large NAT, 504 entries, write open rejected Win32 $($mount.WriteOpenDeniedWin32)"
