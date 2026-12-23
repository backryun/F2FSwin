# SPDX-License-Identifier: GPL-3.0-only
# Check the unmodified Linux 7.3.8 image and a copy on guest NTFS.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'R'
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter
if (!$mount.PartitionReadOnly -or $mount.Label -cne 'F2FS-MODERN') { throw 'Wrong time fixture.' }

if (!('F2FSwinTests.Times' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests {
    public static class Times {
        [StructLayout(LayoutKind.Sequential)]
        struct Basic {
            public long Creation, Access, Write, Change;
            public uint Attributes;
        }
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int type,
                                                       out Basic info, uint size);
        public static void Check(string path, long creation, long access, long write, long change) {
            string name = Path.GetFileName(path);
            FileInfo[] entries = new DirectoryInfo(Path.GetDirectoryName(path)).GetFiles(name);
            if (entries.Length != 1 || entries[0].Name != name ||
                entries[0].CreationTimeUtc.ToFileTimeUtc() != creation ||
                entries[0].LastAccessTimeUtc.ToFileTimeUtc() != access ||
                entries[0].LastWriteTimeUtc.ToFileTimeUtc() != write)
                throw new IOException("Directory times differ for " + name);
            using (FileStream file = File.OpenRead(path)) {
                Basic info;
                if (!GetFileInformationByHandleEx(file.SafeFileHandle, 0, out info,
                                                  (uint)Marshal.SizeOf(typeof(Basic))))
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                if (info.Creation != creation || info.Access != access ||
                    info.Write != write || info.Change != change)
                    throw new IOException("Handle times differ for " + name);
                Console.WriteLine("PASS {0} creation {1}, access {2}, write {3}, change {4}",
                                  name, info.Creation, info.Access, info.Write, info.Change);
            }
        }
    }
}
'@
}

# Constants are FILETIME ticks derived from the Linux fixture's raw inodes.
$tiny = $mount.Root + 'tiny.txt'
[F2FSwinTests.Times]::Check($tiny, 134416144549801852L, 134416144550221852L, 134416144549811852L, 134416144549811852L)
[F2FSwinTests.Times]::Check(($mount.Root + 'sparse.bin'),
    134416144549871852L, 134416144549871852L, 134416144550111852L, 134416144550111852L)
[F2FSwinTests.Times]::Check(($mount.Root + 'linux738\linux-7.3.8.txt'),
    134416235811140000L, 134416235811900000L, 134416235811140000L, 134416235811140000L)

$lab = Get-Item -LiteralPath (Join-Path $env:ProgramFiles 'F2FSwinLab')
if (!$lab.PSIsContainer -or ($lab.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
    [IO.DriveInfo]::new([IO.Path]::GetPathRoot($lab.FullName)).DriveFormat -ne 'NTFS') {
    throw 'Expected the local NTFS test folder.'
}
$dst = Join-Path $lab.FullName ('time-' + [guid]::NewGuid().ToString('N'))
[IO.File]::Copy($tiny, $dst, $false)
try {
    if ([IO.File]::GetLastWriteTimeUtc($dst).ToFileTimeUtc() -ne 134416144549811852L -or
        (Get-FileHash -LiteralPath $dst).Hash -ne (Get-FileHash -LiteralPath $tiny).Hash) {
        throw 'NTFS copy differs.'
    }
    'PASS 100 ns last-write time and SHA-256 on NTFS.'
} finally {
    Remove-Item -LiteralPath $dst -Force
}
