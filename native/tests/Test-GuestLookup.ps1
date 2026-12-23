# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [switch]$Filtered, [switch]$ListedId)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Lookup
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-LOOKUP' -or !$mount.PartitionReadOnly) {
    throw 'Expected the read-only lookup fixture.'
}
if (-not ('F2FSwinTests.Lookup' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Lookup
    {
        [StructLayout(LayoutKind.Sequential)]
        private struct IoStatus { public IntPtr Status, Information; }
        [StructLayout(LayoutKind.Sequential)]
        private struct FileId { public int Size, Type; public long Low, High; }
        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int NtQueryInformationFile(SafeFileHandle file, out IoStatus io,
            [Out] byte[] data, uint length, int infoClass);
        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern SafeFileHandle OpenFileById(SafeFileHandle volume, ref FileId id,
            uint access, uint share, IntPtr security, uint flags);
        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);

        // File.Exists may fall back to a directory search that returns both spellings.
        private static void Rejected(string path, int expected)
        {
            using (SafeFileHandle handle = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, 0, IntPtr.Zero))
            {
                int error = Marshal.GetLastWin32Error();
                if (!handle.IsInvalid || error != expected)
                    throw new IOException(path + " expected Win32 " + expected + ", got " + error);
            }
        }

        private static void ReadName(string path, string expected)
        {
            if (File.ReadAllText(path) != expected + "\n") throw new IOException(path);
        }

        public static void Filtered(string root)
        {
            var dir = new DirectoryInfo(root + "many");
            foreach (string pattern in new[] { "document-*.txt", "document-18???.txt", "document-18?91.txt",
                                                "document-*.txt" })
            {
                Stopwatch watch = Stopwatch.StartNew();
                FileInfo[] files = dir.GetFiles(pattern);
                watch.Stop();
                int count = pattern == "document-*.txt" ? 8192 : pattern == "document-18???.txt" ? 192 : 2;
                if (files.Length != count) throw new IOException(pattern + " returned " + files.Length);
                var found = new bool[8192];
                foreach (FileInfo file in files)
                {
                    int n = int.Parse(file.Name.Substring(9, 5));
                    if (n < 10000 || n > 18191 || found[n-10000] || file.Length != 6 ||
                        file.Name != "document-" + n + ".txt" ||
                        (count != 8192 && n < 18000) || (count == 2 && n % 100 != 91))
                        throw new IOException("Bad or duplicate entry " + file.Name);
                    found[n-10000] = true;
                }
                Console.WriteLine("PASS {0} {1} files {2:F2} ms", pattern, count, watch.Elapsed.TotalMilliseconds);
            }
        }

        private static void SingleLink(string dir)
        {
            // A new volume has no ID index. Use the last enumerated single-link
            // file to make a full tree walk visible in the initial timing.
            string path = Directory.EnumerateFiles(dir, "document-*.txt").Last();
            string name = Path.GetFileName(path);
            using (FileStream stream = File.OpenRead(path))
            {
                var handle = stream.SafeFileHandle;
                byte[] data = new byte[512];
                IoStatus io;
                Stopwatch timer = Stopwatch.StartNew();
                int status = NtQueryInformationFile(handle, out io, data, (uint)data.Length, 46);
                timer.Stop();
                if (status != 0 || BitConverter.ToInt32(data, 4) != 1 ||
                    io.Information.ToInt64() != BitConverter.ToInt32(data, 0) ||
                    BitConverter.ToInt32(data, 8) != 0 || BitConverter.ToInt64(data, 16) != 4 ||
                    BitConverter.ToInt32(data, 24) != name.Length ||
                    Encoding.Unicode.GetString(data, 28, name.Length * 2) != name)
                    throw new IOException("Single link " + status.ToString("X8"));
                Console.WriteLine("PASS single link {0} {1:F3} ms", name, timer.Elapsed.TotalMilliseconds);
            }
        }

        public static void ReopenListed(string root)
        {
            string path = Directory.EnumerateFiles(root + @"many\", "document-*.txt").Last();
            using (FileStream stream = File.OpenRead(path))
            {
                byte[] data = new byte[512];
                IoStatus io;
                if (NtQueryInformationFile(stream.SafeFileHandle, out io, data, 8, 6) != 0 ||
                    io.Information.ToInt64() != 8) throw new IOException("Missing file ID.");
                FileId id = new FileId { Size = Marshal.SizeOf(typeof(FileId)), Low = BitConverter.ToInt64(data, 0) };
                foreach (int type in new[] { 0, 2 })
                {
                    id.Type = type;
                    Stopwatch sw = Stopwatch.StartNew();
                    using (var h = OpenFileById(stream.SafeFileHandle, ref id, 0x80000000, 7, IntPtr.Zero, 0))
                    {
                        sw.Stop();
                        if (h.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error());
                        if (NtQueryInformationFile(h, out io, data, (uint)data.Length, 9) != 0 ||
                            Encoding.Unicode.GetString(data, 4, BitConverter.ToInt32(data, 0)) != path.Substring(2))
                            throw new IOException("Wrong path from file ID.");
                        byte[] expected = File.ReadAllBytes(path);
                        using (var reopened = new FileStream(h, FileAccess.Read))
                        {
                            int n = reopened.Read(data, 0, data.Length);
                            if (!data.Take(n).SequenceEqual(expected)) throw new IOException("Bad file ID data.");
                        }
                        Console.WriteLine("PASS {0}-bit ID {1} {2:F3} ms", type == 0 ? 64 : 128,
                                          Path.GetFileName(path), sw.Elapsed.TotalMilliseconds);
                    }
                }
            }
        }

        private static void Links(SafeFileHandle file)
        {
            byte[] data = new byte[512];
            IoStatus io;
            int status = NtQueryInformationFile(file, out io, data, (uint)data.Length, 46);
            if (status != 0 || BitConverter.ToInt32(data, 4) != 3 ||
                io.Information.ToInt64() != BitConverter.ToInt32(data, 0))
                throw new IOException("Hard links " + status.ToString("X8"));
            string[] found = new string[3];
            int offset = 8;
            for (int i = 0; i < found.Length; ++i)
            {
                int bytes = checked(2 * BitConverter.ToInt32(data, offset + 16));
                found[i] = BitConverter.ToInt64(data, offset + 8) + "/" +
                    Encoding.Unicode.GetString(data, offset + 20, bytes);
                offset += BitConverter.ToInt32(data, offset);
            }
            string[] expected = { "3/shared.bin", "4/other.bin", "8200/alias.bin" };
            if (!found.OrderBy(x => x, StringComparer.Ordinal).SequenceEqual(expected))
                throw new IOException(String.Join(", ", found));
        }

        private static void ById(SafeFileHandle file)
        {
            FileId id = new FileId { Size = Marshal.SizeOf(typeof(FileId)), Low = 8201 };
            using (SafeFileHandle byId = OpenFileById(file, ref id, 0x80000000, 7, IntPtr.Zero, 0))
            {
                if (byId.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error());
                using (FileStream stream = new FileStream(byId, FileAccess.Read))
                {
                    byte[] data = new byte[8];
                    if (stream.Read(data, 0, data.Length) != 7 || Encoding.ASCII.GetString(data, 0, 7) != "shared\n")
                        throw new IOException("Wrong file opened by ID.");
                }
            }
        }

        public static void Run(string root)
        {
            string dir = root + @"many\";
            SingleLink(dir);
            ReadName(dir + "document-10000.txt", "10000");
            Stopwatch sw = Stopwatch.StartNew();
            for (int i = 0; i < 64; ++i)
            {
                int n = 10000 + ((i * 4051 + 97) % 8192);
                ReadName(dir + "document-" + n + ".txt", n.ToString());
            }
            Console.WriteLine("PASS exact 64 opens + reads {0:F2} ms", sw.Elapsed.TotalMilliseconds);
            sw.Restart();
            for (int i = 0; i < 8; ++i)
            {
                int n = 10000 + i * 1013;
                ReadName(dir + "DOCUMENT-" + n + ".TXT", n.ToString());
            }
            Console.WriteLine("PASS changed case 8 opens + reads {0:F2} ms", sw.Elapsed.TotalMilliseconds);
            ReadName(dir + "ReadMe.txt", "upper");
            ReadName(dir + "README.txt", "lower");
            ReadName(dir + "\uD55C\uAE00-lookup.txt", "original");
            Rejected(dir + "readme.txt", 80);
            Rejected(dir + "missing.txt", 2);
            using (FileStream stream = File.OpenRead(root + "shared.bin"))
            {
                sw.Restart();
                Links(stream.SafeFileHandle);
                Console.WriteLine("PASS first 3-link query {0:F2} ms", sw.Elapsed.TotalMilliseconds);
                sw.Restart();
                for (int i = 0; i < 3; ++i) Links(stream.SafeFileHandle);
                Console.WriteLine("PASS repeat 3-link queries x3 {0:F2} ms", sw.Elapsed.TotalMilliseconds);
                sw.Restart();
                for (int i = 0; i < 3; ++i) ById(stream.SafeFileHandle);
                Console.WriteLine("PASS file ID opens + reads x3 {0:F2} ms", sw.Elapsed.TotalMilliseconds);
            }
        }
    }
}
'@
}
if ($ListedId) {
    [F2FSwinTests.Lookup]::ReopenListed($mount.Root)
    return
}
if ($Filtered) {
    [F2FSwinTests.Lookup]::Filtered($mount.Root)
    return
}
[F2FSwinTests.Lookup]::Run($mount.Root)
'PASS Unicode, case collisions, missing names and write denial.'
