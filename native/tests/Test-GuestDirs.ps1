# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [ValidatePattern('^[D-W]$')][string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$letters = 0..3 | ForEach-Object { [string][char]([int][char]$Letter + $_) }
if (!('F2FSwinTests.DirReplay' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;

namespace F2FSwinTests
{
    public static class DirReplay
    {
        static string Row(int i)
        {
            string digits = i.ToString("D5", CultureInfo.InvariantCulture);
            return "row-" + digits + "-" + digits.PadLeft(176, '0') + ".txt";
        }

        static void Read(string dir, string name, string expected)
        {
            byte[] data = File.ReadAllBytes(Path.Combine(dir, name));
            if (data.Length != expected.Length) throw new IOException("File size " + name);
            for (int i = 0; i < data.Length; ++i)
                if (data[i] != expected[i]) throw new IOException("File contents " + name);
        }

        public static void Run(string root)
        {
            string dir = Path.Combine(root, "many");
            var special = new Dictionary<string, string>(StringComparer.Ordinal) {
                { "replace.txt", "after\n" }, { "file-058145.txt", "original\n" },
                { "file-062009.txt", "new\n" }, { "file-028019.txt", "alpha\n" },
                { "file-075349.txt", "beta\n" }
            };
            foreach (var file in special) Read(dir, file.Key, file.Value);
            for (int i = 0; i < 64; ++i)
            {
                int number = (i * 4051 + 9999) % 10000;
                Read(dir, Row(number), "record " + number.ToString("D5", CultureInfo.InvariantCulture) + "\n");
            }
            for (int round = 0; round < 2; ++round)
            {
                var pending = new HashSet<string>(special.Keys, StringComparer.Ordinal);
                for (int i = 0; i < 10000; ++i) pending.Add(Row(i));
                foreach (string path in Directory.EnumerateFileSystemEntries(dir))
                    if (!pending.Remove(Path.GetFileName(path))) throw new IOException("Extra entry " + path);
                if (pending.Count != 0) throw new IOException("Missing names " + pending.Count);
            }
            Read(dir, "REPLACE.TXT", "after\n");
            Read(dir, "FILE-075349.TXT", "beta\n");
        }
    }
}
'@
}
foreach ($i in 0,1) {
    $case = @('Small','Wide')[$i]
    $block = @(4096,16384)[$i]
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[$i] -Dirs $case
    if ($mount.Label -cne "DIRS-$block" -or !$mount.PartitionReadOnly -or
        $mount.WriteOpenDeniedWin32 -notin 5,19) { throw "Unexpected $case volume or write access." }
    [F2FSwinTests.DirReplay]::Run($mount.Root)
    "PASS $block bytes, 10005 names twice, 69 exact reads, 2 case variants, write denial $($mount.WriteOpenDeniedWin32)."
}
& "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $letters[2] -Dirs Conflict
& "$PSScriptRoot\Test-GuestReplay.ps1" -VMId $VMId -Letter $letters[3]
