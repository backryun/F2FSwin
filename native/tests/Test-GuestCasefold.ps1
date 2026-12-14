# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Casefold
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-CASEFOLD' -or !$mount.PartitionReadOnly) {
    throw 'Expected the dedicated read-only F2FS casefold volume.'
}

if (-not ('F2FSwinTests.Casefold' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Casefold
    {
        private const uint ReadAccess = 0x80000000, WriteAccess = 0x40000000;
        private const uint ShareRead = 1, OpenExisting = 3;
        private const uint BackupSemantics = 0x02000000;
        private const int FileNotFound = 2, PathNotFound = 3, NoMoreFiles = 18;
        private const int AccessDenied = 5, WriteProtect = 19;
        private const int FileIdInfo = 18, FileCaseSensitiveInfo = 23;
        private const uint DirectoryCaseSensitive = 1;

        [StructLayout(LayoutKind.Sequential)]
        private struct FileId
        {
            public ulong Serial, Low, High;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct FindData
        {
            public uint Attributes;
            public System.Runtime.InteropServices.ComTypes.FILETIME Creation, Access, LastWrite;
            public uint LengthHigh, LengthLow, Reserved0, Reserved1;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)]
            public string FileName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 14)]
            public string AlternateFileName;
        }

        private sealed class FindHandle : SafeHandleZeroOrMinusOneIsInvalid
        {
            public FindHandle() : base(true) { }
            protected override bool ReleaseHandle() { return FindClose(handle); }
        }

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint sharing,
            IntPtr security, uint disposition, uint flags, IntPtr template);

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool GetFileInformationByHandleEx(SafeFileHandle file, int infoClass,
            out FileId id, uint size);

        [DllImport("kernel32.dll", EntryPoint = "GetFileInformationByHandleEx", ExactSpelling = true,
            SetLastError = true)]
        private static extern bool GetCaseFlags(SafeFileHandle file, int infoClass, out uint flags, uint size);

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool ReadFile(SafeFileHandle file, [Out] byte[] buffer, uint length,
            out uint read, IntPtr overlapped);

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern FindHandle FindFirstFileW(string path, out FindData result);

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool FindNextFileW(FindHandle handle, out FindData result);

        [DllImport("kernel32.dll", ExactSpelling = true)]
        private static extern bool FindClose(IntPtr handle);

        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern uint RtlNtStatusToDosError(int status);

        private static string DosPath(string root, string path)
        {
            return "\\\\?\\" + root + path.Replace('/', '\\');
        }

        private static SafeFileHandle Open(string path, uint access, uint flags = 0)
        {
            return CreateFileW(path, access, ShareRead, IntPtr.Zero, OpenExisting, flags, IntPtr.Zero);
        }

        private static void Check(bool passed, string message)
        {
            if (!passed)
                throw new IOException(message);
        }

        private static Win32Exception Failed(int error, string action, string path)
        {
            return new Win32Exception(error, action + " " + path + " failed with Win32 " + error);
        }

        private static FileId ReadKnown(string root, string name, string canonical)
        {
            string path = DosPath(root, name);
            using (SafeFileHandle file = Open(path, ReadAccess))
            {
                if (file.IsInvalid)
                    throw Failed(Marshal.GetLastWin32Error(), "Opening", path);
                FileId id;
                if (!GetFileInformationByHandleEx(file, FileIdInfo, out id, (uint)Marshal.SizeOf(typeof(FileId))))
                    throw Failed(Marshal.GetLastWin32Error(), "Reading the file ID of", path);
                Check(id.Low != 0 || id.High != 0, "The file ID was zero for " + name);

                byte[] expected = Encoding.UTF8.GetBytes("F2FS casefold 7.3.8: " + canonical + "\n");
                byte[] bytes = new byte[expected.Length + 1];
                uint read;
                if (!ReadFile(file, bytes, (uint)bytes.Length, out read, IntPtr.Zero))
                    throw Failed(Marshal.GetLastWin32Error(), "Reading", path);
                Check(read == expected.Length && bytes.Take((int)read).SequenceEqual(expected),
                    "Unexpected file contents for " + name);
                return id;
            }
        }

        private static bool SameId(FileId first, FileId second)
        {
            return first.Serial == second.Serial && first.Low == second.Low && first.High == second.High;
        }

        private static void CheckCaseFlags(string root, string directory, uint expected)
        {
            string path = DosPath(root, directory);
            using (SafeFileHandle file = Open(path, ReadAccess, BackupSemantics))
            {
                if (file.IsInvalid)
                    throw Failed(Marshal.GetLastWin32Error(), "Opening", path);
                uint flags;
                if (!GetCaseFlags(file, FileCaseSensitiveInfo, out flags, sizeof(uint)))
                    throw Failed(Marshal.GetLastWin32Error(), "Reading case sensitivity of", path);
                Check(flags == expected, "Unexpected case-sensitivity flags for " + directory + ": " + flags);
            }
        }

        private static void Rejected(string root, string name, uint access, params int[] expected)
        {
            string path = DosPath(root, name);
            using (SafeFileHandle file = Open(path, access))
            {
                int error = Marshal.GetLastWin32Error();
                Check(file.IsInvalid && expected.Contains(error),
                    "Expected " + name + " to fail with Win32 " + String.Join("/", expected) +
                    (file.IsInvalid ? ", got " + error : ", but the file opened"));
            }
        }

        private static void FindOne(string root, string pattern, string canonical)
        {
            string path = DosPath(root, pattern);
            FindData entry;
            using (FindHandle find = FindFirstFileW(path, out entry))
            {
                if (find.IsInvalid)
                    throw Failed(Marshal.GetLastWin32Error(), "Enumerating", path);
                string expected = canonical.Substring(canonical.LastIndexOf('/') + 1);
                Check(String.Equals(entry.FileName, expected, StringComparison.Ordinal),
                    "Enumeration changed " + expected + " to " + entry.FileName);
                bool more = FindNextFileW(find, out entry);
                int error = Marshal.GetLastWin32Error();
                Check(!more && error == NoMoreFiles, "Expected exactly one result for " + pattern);
            }
        }

        private static void FindMissing(string root, string pattern)
        {
            string path = DosPath(root, pattern);
            FindData entry;
            using (FindHandle find = FindFirstFileW(path, out entry))
            {
                int error = Marshal.GetLastWin32Error();
                Check(find.IsInvalid && error == FileNotFound,
                    "Expected no enumeration result for " + pattern + ", got Win32 " + error);
            }
        }

        private static void CheckListing(string root, string directory, IEnumerable<string> names)
        {
            string path = DosPath(root, directory + "/*");
            var actual = new HashSet<string>(StringComparer.Ordinal);
            FindData entry;
            using (FindHandle find = FindFirstFileW(path, out entry))
            {
                if (find.IsInvalid)
                    throw Failed(Marshal.GetLastWin32Error(), "Listing", path);
                do
                {
                    if (entry.FileName != "." && entry.FileName != "..")
                        Check(actual.Add(entry.FileName), "Duplicate entry " + entry.FileName);
                }
                while (FindNextFileW(find, out entry));
                int error = Marshal.GetLastWin32Error();
                if (error != NoMoreFiles)
                    throw Failed(error, "Listing", path);
            }
            Check(actual.SetEquals(names), "Wrong spellings listed for " + directory + ": " +
                String.Join(", ", actual.OrderBy(name => name, StringComparer.Ordinal)));
        }

        public static void Verify(string root)
        {
            CheckCaseFlags(root, "plain", DirectoryCaseSensitive);
            CheckCaseFlags(root, "folded", 0);
            CheckCaseFlags(root, "folded/Nested", 0);
            string[,] pairs = {
                { "folded/Stra\u00dfe.txt", "folded/STRASSE.TXT" },
                { "folded/CAF\u00c9.txt", "folded/cafe\u0301.txt" },
                { "folded/\ud55c\uae00.txt", "folded/\u1112\u1161\u11ab\u1100\u1173\u11af.txt" },
                { "folded/\u039f\u03a3.txt", "folded/\u03bf\u03c2.txt" },
                { "folded/\U00010400.txt", "folded/\U00010428.txt" },
                { "folded/join\u200der.txt", "folded/joiner.txt" },
                { "folded/\u00c5\u0323.txt", "folded/A\u0323\u030a.TXT" },
                { "folded/Nested/dot.txt", "folded/NESTED/DOT.TXT" }
            };
            for (int i = 0; i < pairs.GetLength(0); ++i)
            {
                string canonical = pairs[i, 0], variant = pairs[i, 1];
                FileId first = ReadKnown(root, canonical, canonical);
                FileId second = ReadKnown(root, variant, canonical);
                Check(SameId(first, second), "Alternate spelling opened a different file " + variant);
                FindOne(root, variant, canonical);
            }
            CheckListing(root, "folded", new[] {
                "Stra\u00dfe.txt", "CAF\u00c9.txt", "\ud55c\uae00.txt", "\u039f\u03a3.txt", "\U00010400.txt",
                "join\u200der.txt", "\u00c5\u0323.txt", "Nested", "current"
            });
            CheckListing(root, "folded/Nested", new[] { "dot.txt" });

            string plainMixed = "plain/Base.txt", plainLower = "plain/base.txt";
            Check(!SameId(ReadKnown(root, plainMixed, plainMixed), ReadKnown(root, plainLower, plainLower)),
                "The ordinary directory did not keep distinct case-sensitive entries");
            // CreateFileW reported ERROR_FILE_EXISTS in the Windows 11 guest.
            // Direct NTSTATUS translation gives ERROR_ALREADY_EXISTS instead.
            const int FileExists = 80, NameCollision = unchecked((int)0xc0000035);
            Rejected(root, "plain/BASE.txt", ReadAccess, FileExists, (int)RtlNtStatusToDosError(NameCollision));
            ReadKnown(root, "plain/Stra\u00dfe.txt", "plain/Stra\u00dfe.txt");
            ReadKnown(root, "plain/control.txt", "plain/control.txt");
            Rejected(root, "plain/STRASSE.TXT", ReadAccess, FileNotFound, PathNotFound);
            FindMissing(root, "plain/STRASSE.TXT");
            CheckListing(root, "plain", new[] { "Base.txt", "base.txt", "Stra\u00dfe.txt", "control.txt", "tofold" });

            Check(SameId(ReadKnown(root, "plain/tofold", pairs[0, 0]), ReadKnown(root, pairs[0, 0], pairs[0, 0])),
                "The link from an ordinary directory did not resolve its folded target");
            Check(SameId(ReadKnown(root, "folded/current", pairs[7, 0]), ReadKnown(root, pairs[7, 0], pairs[7, 0])),
                "The link within the folded directory did not resolve its folded target");
            Rejected(root, "folded/missing.txt", ReadAccess, FileNotFound, PathNotFound);
            FindMissing(root, "folded/missing.txt");
            Rejected(root, pairs[0, 1], WriteAccess, AccessDenied, WriteProtect);
        }
    }
}
'@
}
[F2FSwinTests.Casefold]::Verify($mount.Root)
'PASS F2FS casefold, 8 alternate spellings and file IDs, original names, directory case flags, symbolic links and write denial.'
