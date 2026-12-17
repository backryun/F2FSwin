# SPDX-License-Identifier: GPL-3.0-only
# Measure Windows directory APIs against the optional Linux --many fixture.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Many
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-MANY' -or !$mount.PartitionReadOnly) {
    throw 'Expected the read-only large directory fixture.'
}
if (-not ('F2FSwinTests.Many' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Many
    {
        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);

        private static void Reject(string path, int expected)
        {
            using (SafeFileHandle file = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, 0, IntPtr.Zero))
            {
                int error = Marshal.GetLastWin32Error();
                if (!file.IsInvalid || error != expected)
                    throw new IOException(path + " expected Win32 " + expected + ", got " + error);
            }
        }

        private static string Number(int i)
        {
            return i.ToString(CultureInfo.InvariantCulture);
        }

        private static void Check(string path, string value)
        {
            if (File.ReadAllText(path) != value + "\n") throw new IOException(path);
        }

        private static void Scan(string dir, string pattern, Dictionary<string, long> expected)
        {
            DirectoryInfo parent = new DirectoryInfo(dir);
            Stopwatch timer = Stopwatch.StartNew();
            FileInfo[] results = parent.GetFiles(pattern);
            timer.Stop();
            HashSet<string> seen = new HashSet<string>(StringComparer.Ordinal);
            foreach (FileInfo file in results)
            {
                long size;
                if (!seen.Add(file.Name) || !expected.TryGetValue(file.Name, out size) ||
                    file.Length != size || (file.Attributes & FileAttributes.Directory) != 0)
                    throw new IOException("Unexpected result " + file.Name);
            }
            if (seen.Count != expected.Count) throw new IOException("Incomplete listing " + seen.Count);
            Console.WriteLine("{0} {1} entries {2:F2} ms", pattern, seen.Count, timer.Elapsed.TotalMilliseconds);
        }

        private static void OpenFiles(string dir, bool upper)
        {
            Stopwatch timer = Stopwatch.StartNew();
            for (int i = 0; i < 256; ++i)
            {
                string id = Number(10000 + ((i * 4051 + 97) % 24576));
                string name = "document-" + id + ".txt";
                Check(dir + (upper ? name.ToUpperInvariant() : name), id);
            }
            Console.WriteLine("{0} 256 open/read/close {1:F2} ms", upper ? "case" : "exact", timer.Elapsed.TotalMilliseconds);
        }

        public static void Run(string root)
        {
            string dir = root + @"many\";
            Dictionary<string, long> all = new Dictionary<string, long>(StringComparer.Ordinal);
            Dictionary<string, long> subset = new Dictionary<string, long>(StringComparer.Ordinal);
            for (int i = 10000; i < 34576; ++i)
            {
                string name = "document-" + Number(i) + ".txt";
                all.Add(name, 6);
                if (i >= 21000 && i < 22000) subset.Add(name, 6);
            }
            all.Add("ReadMe.txt", 6);
            all.Add("README.txt", 6);
            all.Add("\uD55C\uAE00-lookup.txt", 9);
            all.Add("other.bin", 7);
            Check(dir + "document-10000.txt", "10000");
            for (int i = 0; i < 3; ++i)
            {
                Console.WriteLine("Round " + (i + 1));
                Scan(dir, "*", all);
                Scan(dir, "document-21???.txt", subset);
                OpenFiles(dir, false);
                OpenFiles(dir, true);
                Reject(dir + "readme.txt", 80);
                Reject(dir + "missing.txt", 2);
                Check(dir + "ReadMe.txt", "upper");
                Check(dir + "README.txt", "lower");
                Check(dir + "\uD55C\uAE00-lookup.txt", "original");
                Check(dir + "other.bin", "shared");
            }
        }
    }
}
'@
}
[F2FSwinTests.Many]::Run($mount.Root)
'PASS three rounds, sizes, contents, case collisions, Unicode, missing file and write denial.'
