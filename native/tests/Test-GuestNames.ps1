# SPDX-License-Identifier: GPL-3.0-only
# Run only in the test VM with the separate --names disk.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'E')
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Names
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-NAMES' -or !$mount.PartitionReadOnly) {
    throw 'Expected the read-only names fixture.'
}
if (-not ('F2FSwinTests.Names' -as [type])) {
    # Win32 calls and \\?\ paths keep .NET path checks out of the results.
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Names
    {
        [StructLayout(LayoutKind.Sequential, Pack = 4, CharSet = CharSet.Unicode)]
        private struct FindData
        {
            public uint Attributes;
            public long Created, Accessed, Written;
            public uint SizeHigh, SizeLow, Tag, Reserved;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string Name;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 14)] public string Short;
        }
        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        private struct FileInfo
        {
            public uint Attributes;
            public long Created, Accessed, Written;
            public uint Serial, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
        }
        [StructLayout(LayoutKind.Sequential)]
        private struct FileId { public int Size, Type; public long Low, High; }
        private const string K = "kernel32.dll";
        [DllImport(K, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr FindFirstFileW(string path, out FindData data);
        [DllImport(K, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool FindNextFileW(IntPtr find, out FindData data);
        [DllImport(K)] private static extern bool FindClose(IntPtr find);
        [DllImport(K, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr FindFirstFileNameW(string path, uint flags, ref uint length, StringBuilder name);
        [DllImport(K, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool FindNextFileNameW(IntPtr find, ref uint length, StringBuilder name);
        [DllImport(K, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share, IntPtr security,
            uint disposition, uint flags, IntPtr template);
        [DllImport(K, SetLastError = true)]
        private static extern bool GetFileInformationByHandle(SafeFileHandle file, out FileInfo info);
        [DllImport(K, SetLastError = true)]
        private static extern SafeFileHandle OpenFileById(SafeFileHandle volume, ref FileId id, uint access,
            uint share, IntPtr security, uint flags);
        [DllImport(K, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern uint GetFinalPathNameByHandleW(SafeFileHandle file, StringBuilder path, uint size, uint flags);

        private const string Directory = "sub\uF03Adir\uF02E";
        // The driver shows one byte B that Windows cannot use as U+F000 + B.
        private static readonly string[] Odd = {
            "12\uF03A30\uF03A00.log", "why\uF03F.txt", "a\uF03Cb\uF03Ec\uF07Cd.txt", "say \uF022hi\uF022.txt",
            "star\uF02A.txt", "back\uF05Cslash.txt", "tab\uF009here.txt", "line\uF00Abreak.txt", "\uF001\uF01F.txt",
            "dot\uF02E", "dots..\uF02E", "space\uF020", "co\uF06E", "CO\uF04E", "nu\uF06C.txt", "co\uF06D1.log",
            "au\uF078.tar.gz", "\uAC00\uACA9\uF03A 5000\uC6D0\uF03F.txt", "\uF0B0\uF0A1\uF0B0\uF0DD.txt",
            "half\uF0F0\uF09F", "\uF0FF", "\uD83D\uDE42\uF03A\uD83D\uDE42", "same\uF03Aname",
            "same\uF0EF\uF080\uF0BAname", "Case\uF03Aa", "case\uF03AA", "plain.txt",
            new string('\uF03A', 255), new string('\uD55C', 84) + "\uF03A\uF03A\uF03F", Directory };
        private static readonly string[] Folded = {
            "CAF\u00C9\uF03A Menu\uF03F.txt", "Stra\u00DFe\uF02A.txt", "\u00DCber\uF03A \uD55C\uAE00.txt", "RAW\uF0FF.txt" };

        private static void Need(bool ok, string what)
        {
            if (!ok) throw new IOException(what + " (Win32 " + Marshal.GetLastWin32Error() + ")");
        }

        private static List<FindData> List(string pattern)
        {
            var found = new List<FindData>();
            FindData data;
            IntPtr find = FindFirstFileW(pattern, out data);
            Need(find != new IntPtr(-1), "List " + pattern);
            try
            {
                do if (data.Name != "." && data.Name != "..") found.Add(data);
                while (FindNextFileW(find, out data));
                Need(Marshal.GetLastWin32Error() == 18, "End of " + pattern);
            }
            finally { FindClose(find); }
            return found;
        }

        private static string Escape(string name)
        {
            return String.Concat(name.Select(c => c < 127 ? c.ToString() : "\\u" + ((int)c).ToString("X4")));
        }

        private static void Same(IEnumerable<string> names, IEnumerable<string> expected, string what)
        {
            string[] a = names.OrderBy(n => n, StringComparer.Ordinal).ToArray();
            string[] b = expected.OrderBy(n => n, StringComparer.Ordinal).ToArray();
            if (!a.SequenceEqual(b, StringComparer.Ordinal))
                throw new IOException(String.Format("{0}: unexpected [{1}], missing [{2}]", what,
                    String.Join(" | ", a.Except(b).Select(Escape)), String.Join(" | ", b.Except(a).Select(Escape))));
        }

        private static SafeFileHandle Open(string path)
        {
            SafeFileHandle file = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero);
            Need(!file.IsInvalid, "Open " + path);
            return file;
        }

        private static byte[] Read(string path)
        {
            using (var stream = new FileStream(Open(path), FileAccess.Read))
            {
                var data = new byte[1024];
                int length = 0, n;
                while ((n = stream.Read(data, length, data.Length - length)) != 0) length += n;
                return data.Take(length).ToArray();
            }
        }

        // Each file holds its Linux name and a newline.
        private static byte[] Contents(string name)
        {
            var bytes = new List<byte>();
            for (int i = 0; i < name.Length; ++i)
            {
                if (name[i] > 0xF000 && name[i] <= 0xF0FF) { bytes.Add((byte)name[i]); continue; }
                int units = char.IsHighSurrogate(name[i]) ? 2 : 1;
                bytes.AddRange(Encoding.UTF8.GetBytes(name.Substring(i, units)));
                i += units - 1;
            }
            bytes.Add(10);
            return bytes.ToArray();
        }

        private static void Check(string dir, string[] expected)
        {
            Same(List(dir + "*").Select(f => f.Name), expected, "Names in " + dir);
            foreach (string name in expected)
            {
                if (name == Directory)
                {
                    Need(List(dir + name + "\\*").Single().Name == "in\uF03Fner", "Child of " + name);
                    Need(Encoding.ASCII.GetString(Read(dir + name + "\\in\uF03Fner")) == "inner\n", "Nested file");
                }
                else Need(Read(dir + name).SequenceEqual(Contents(name)), "Contents of " + name);
            }
        }

        // NTFS keeps only one of two names that differ in case.
        public static void CheckCopy(string dir, string omitted)
        {
            Check(@"\\?\" + dir + "\\", Odd.Where(n => !n.Equals(omitted, StringComparison.OrdinalIgnoreCase)).ToArray());
        }

        private static void Missing(string path, int expected)
        {
            using (var file = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero))
            {
                int error = Marshal.GetLastWin32Error();
                if (!file.IsInvalid || error != expected)
                    throw new IOException(path + " expected Win32 " + expected + ", got " + error);
            }
        }

        private static void Numbered(string dir, int count, Func<int, string> name, Func<int, string> request)
        {
            var watch = Stopwatch.StartNew();
            for (int i = 0; i < count; ++i)
                Need(Encoding.ASCII.GetString(Read(dir + request(i))) == i + "\n", dir + name(i));
            Console.WriteLine("PASS {0} opens and reads in {1} {2:F0} ms", count, dir.Substring(7), watch.Elapsed.TotalMilliseconds);
        }

        public static void Run(string drive)
        {
            // Drive paths go through Win32 normalization. The longest names need \\?\.
            string root = @"\\?\" + drive;
            Same(List(root + "*").Select(f => f.Name), new[] {
                "odd", "many", "folded", "to-colon", "to-dir", "back\uF03Alink", "win-path" }, "Root names");
            Check(root + @"odd\", Odd);
            foreach (string name in Odd.Where(n => n.Length < 200 && n != Directory))
                Need(Read(drive + @"odd\" + name).SequenceEqual(Contents(name)), "Normalized path to " + name);
            Need(Read(drive + "odd\\WHY\uF03F.TXT").SequenceEqual(Contents("why\uF03F.txt")), "Changed case");
            Missing(drive + "odd\\case\uF03Aa", 80); // Two names match and neither is exact.
            Missing(drive + "odd\\12:30:00.log", 123);
            Missing(root + "odd\\dot.", 2);
            Console.WriteLine("PASS {0} names, contents and opens, with changed case and rejected spellings", Odd.Length);

            var many = List(root + @"many\*");
            Need(many.Count == 2001 && many.Select(f => f.Name).Distinct().Count() == 2001, "Large listing");
            // As on NTFS, ? before a dot also matches nothing, so 199 is included.
            Need(List(root + @"many\2026-12-23 12?199?.log").Count == 11, "Wildcard over substitutes");
            Numbered(root + @"many\", 2000, i => "2026-12-23 12\uF03A" + i + ".log", i => "2026-12-23 12\uF03A" + i + ".log");
            var folded = List(root + @"folded\*").Select(f => f.Name).ToArray();
            Need(folded.Length == 604 && Folded.All(folded.Contains), "Casefold listing");
            foreach (string name in Folded)
                Need(Read(root + @"folded\" + name).SequenceEqual(Contents(name)), "Contents of " + name);
            Need(Read(root + "folded\\cafe\u0301\uF03A menu\uF03F.TXT").SequenceEqual(Contents(Folded[0])), "Casefold spelling");
            Need(List(root + "folded\\STRASSE 12\uF03A5\uF03F.LOG").Single().Name == "Stra\u00DFe 12\uF03A5\uF03F.log", "Casefold query");
            Numbered(root + @"folded\", 600, i => "Stra\u00DFe 12\uF03A" + i + "\uF03F.log", i => "STRASSE 12\uF03A" + i + "\uF03F.LOG");

            Need(Read(root + "to-colon").SequenceEqual(Contents(Odd[0])), "Link to a file");
            Need(Encoding.ASCII.GetString(Read(root + "back\uF03Alink")) == "inner\n", "Link with an odd name");
            Need(List(root + @"to-dir\*").Single().Name == "in\uF03Fner", "Link to a directory");
            Missing(root + "win-path", 2); // C:\Windows\win.ini is one Linux name on this volume.
            Console.WriteLine("PASS symbolic links stay on the volume");

            using (SafeFileHandle file = Open(root + @"odd\" + Odd[0]))
            {
                FileInfo info;
                Need(GetFileInformationByHandle(file, out info) && info.Links == 2, "Link count");
                var names = new List<string>();
                var buffer = new StringBuilder(1024);
                uint length = 1024;
                IntPtr find = FindFirstFileNameW(root + @"odd\" + Odd[0], 0, ref length, buffer);
                Need(find != new IntPtr(-1), "Hard links");
                do { names.Add(buffer.ToString()); length = 1024; } while (FindNextFileNameW(find, ref length, buffer));
                FindClose(find);
                Same(names, new[] { @"\odd\" + Odd[0], "\\many\\hard\uF03Flink" }, "Hard link names");
            }
            // Open the nested file by ID and ask for its path.
            FileInfo nested;
            string path = @"odd\" + Directory + "\\in\uF03Fner";
            using (SafeFileHandle file = Open(root + path)) Need(GetFileInformationByHandle(file, out nested), "Nested ID");
            using (SafeFileHandle volume = Open(root))
            {
                var id = new FileId { Size = Marshal.SizeOf(typeof(FileId)),
                                      Low = (long)((ulong)nested.IndexHigh << 32 | nested.IndexLow) };
                using (SafeFileHandle file = OpenFileById(volume, ref id, 0x80000000, 7, IntPtr.Zero, 0))
                {
                    Need(!file.IsInvalid, "Open by ID");
                    var final = new StringBuilder(1024);
                    Need(GetFinalPathNameByHandleW(file, final, 1024, 0) != 0 && final.ToString() == root + path, "Final path");
                }
            }
            Console.WriteLine("PASS hard link names and a path from a file ID");
        }
    }
}
'@
}
[F2FSwinTests.Names]::Run($mount.Root)

# A directory copy must keep every name and every byte.
$pair = 'case' + [char]0xF03A + 'a'
$copy = Join-Path $env:SystemDrive ('F2FSwin-names-' + [guid]::NewGuid().ToString('N'))
try {
    $log = robocopy.exe "$($mount.Root)odd" $copy /E /COPY:DAT /R:0 /W:0 /NP /XF $pair
    if ($LASTEXITCODE -ne 1) { throw "robocopy returned $LASTEXITCODE. $($log | Select-Object -Last 12 | Out-String)" }
    [F2FSwinTests.Names]::CheckCopy($copy, $pair)
    'PASS robocopy to NTFS kept 28 names and their contents'
} finally {
    if (Test-Path -LiteralPath $copy) { cmd.exe /d /c "rd /s /q `"\\?\$copy`"" }
}
$global:LASTEXITCODE = 0
