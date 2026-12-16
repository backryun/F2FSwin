# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [ValidatePattern('^[D-W]$')][string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$letters = 0..3 | ForEach-Object { [string][char]([int][char]$Letter + $_) }
if (!('F2FSwinTests.FoldReplay' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class FoldReplay
    {
        [StructLayout(LayoutKind.Sequential)]
        struct FileId { public ulong Serial, Low, High; }

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int infoClass,
            out FileId id, uint size);

        static FileId Read(string root, string name, string expected)
        {
            using (var file = File.OpenRead(Path.Combine(root, name)))
            {
                FileId id;
                if (!GetFileInformationByHandleEx(file.SafeFileHandle, 18, out id, 24))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), name);
                foreach (char ch in expected)
                    if (file.ReadByte() != ch) throw new IOException("File contents " + name);
                if (file.ReadByte() != -1) throw new IOException("File size " + name);
                return id;
            }
        }

        static void Pair(string dir, string name, string alias, string expected)
        {
            if (!Read(dir, name, expected).Equals(Read(dir, alias, expected)))
                throw new IOException("Different IDs for " + name + " and " + alias);
        }

        static void Names(string dir, int rows, params string[] names)
        {
            var pending = new HashSet<string>(names, StringComparer.Ordinal);
            for (int i = 0; i < rows; ++i)
            {
                string n = i.ToString("D4", CultureInfo.InvariantCulture);
                pending.Add("Row-" + n + "-" + n.PadLeft(32, '0') + ".txt");
            }
            foreach (string path in Directory.EnumerateFileSystemEntries(dir))
                if (!pending.Remove(Path.GetFileName(path))) throw new IOException("Extra entry " + path);
            if (pending.Count != 0) throw new IOException("Missing names " + pending.Count);
        }

        public static void Run(string root)
        {
            string small = Path.Combine(root, "small");
            string many = Path.Combine(root, "many");
            string plain = Path.Combine(root, "plain");
            Pair(small, "Stra\u00dfe.txt", "STRASSE.TXT", "street\n");
            Pair(many, "CAF\u00c9.txt", "cafe\u0301.TXT", "coffee\n");
            Pair(many, "\ud55c\uae00.txt", "\u1112\u1161\u11ab\u1100\u1173\u11af.TXT", "hangul\n");
            Pair(many, "Replace.txt", "REPLACE.TXT", "after\n");
            Pair(many, "File-058145.txt", "file-058145.txt", "original\n");
            Pair(many, "FILE-062009.txt", "file-062009.txt", "new\n");
            Pair(many, "File-028019.txt", "file-028019.txt", "alpha\n");
            Pair(many, "FILE-075349.txt", "file-075349.txt", "beta\n");
            if (Read(plain, "Base.txt", "upper\n").Equals(Read(plain, "base.txt", "lower\n")))
                throw new IOException("Plain names merged");
            Names(plain, 0, "Base.txt", "base.txt");
            Names(small, 0, "Keep.txt", "Stra\u00dfe.txt");
            Names(many, 512, "Replace.txt", "CAF\u00c9.txt", "\ud55c\uae00.txt",
                  "File-058145.txt", "FILE-062009.txt", "File-028019.txt", "FILE-075349.txt");
        }
    }
}
'@
}
foreach ($i in 0,1) {
    $case = @('Small','Wide')[$i]
    $block = @(4096,16384)[$i]
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[$i] -Fold $case
    if ($mount.Label -cne "FOLD-$block" -or !$mount.PartitionReadOnly -or
        $mount.WriteOpenDeniedWin32 -notin 5,19) { throw "Unexpected $case volume or write access." }
    [F2FSwinTests.FoldReplay]::Run($mount.Root)
    "PASS $block bytes, 523 spellings, 8 alias IDs, distinct plain names, write denial $($mount.WriteOpenDeniedWin32)."
}
& "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[2] -Fold Conflict
& "$PSScriptRoot\Test-GuestReplay.ps1" -VMId $VMId -Letter $letters[3]
