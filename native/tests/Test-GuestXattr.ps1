# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T',
      [ValidateSet('Small','Wide')][string]$EaReplay)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
if ($EaReplay) {
    $block = if ($EaReplay -eq 'Small') { 4096 } else { 16384 }
    $label = "EA-$block"
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -EaReplay $EaReplay
} else {
    $label = 'F2FS-XATTR'
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Xattr
}
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne $label -or !$mount.PartitionReadOnly) {
    throw 'Expected the dedicated read-only F2FS extended attribute volume.'
}

if (-not ('F2FSwinTests.Xattr' -as [type])) {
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
    public static class Xattr
    {
        private const uint ReadEa = 0x8, WriteEa = 0x10, OpenExisting = 3;
        private const uint ShareRead = 1, BackupSemantics = 0x02000000;
        private const int FileEaInformation = 7;
        private const int Success = 0;
        private const int BufferTooSmall = unchecked((int)0xc0000023);
        private const int BufferOverflow = unchecked((int)0x80000005);
        private const int NoEasOnFile = unchecked((int)0xc0000052);
        private const int NoMoreEas = unchecked((int)0x80000012);
        private const int NonexistentEa = unchecked((int)0xc0000051);
        private const int AccessDenied = 5, WriteProtect = 19;

        [StructLayout(LayoutKind.Sequential)]
        private struct IoStatusBlock
        {
            public IntPtr Status;
            public UIntPtr Information;
        }

        private sealed class Attribute
        {
            public readonly string Name;
            public readonly byte[] Value;

            public Attribute(string name, byte[] value)
            {
                Name = name;
                Value = value;
            }

            public Attribute(string name, string value) : this(name, Encoding.ASCII.GetBytes(value)) { }

            public int Size { get { return 9 + Name.Length + Value.Length; } }
        }

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint sharing,
            IntPtr security, uint disposition, uint flags, IntPtr template);

        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int NtQueryEaFile(SafeFileHandle file, out IoStatusBlock io,
            [Out] byte[] buffer, uint length, byte single, [In] byte[] names, uint namesLength,
            [In] uint[] index, byte restart);

        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int NtQueryInformationFile(SafeFileHandle file, out IoStatusBlock io,
            out uint eaSize, uint length, int infoClass);

        private static void Check(bool passed, string message)
        {
            if (!passed)
                throw new IOException(message);
        }

        private static SafeFileHandle Open(string path, uint access, bool directory = false)
        {
            return CreateFileW(path, access, ShareRead, IntPtr.Zero, OpenExisting,
                directory ? BackupSemantics : 0, IntPtr.Zero);
        }

        private static SafeFileHandle OpenEa(string path, bool directory = false)
        {
            SafeFileHandle file = Open(path, ReadEa, directory);
            if (file.IsInvalid)
            {
                int error = Marshal.GetLastWin32Error();
                file.Dispose();
                throw new Win32Exception(error, "Opening " + path + " for FILE_READ_EA");
            }
            return file;
        }

        private static int Align(int size)
        {
            return (size + 3) & ~3;
        }

        private static byte[] PackNames(string[] names)
        {
            if (names.Length == 0)
                return null;
            using (var stream = new MemoryStream())
            using (var writer = new BinaryWriter(stream))
            {
                for (int i = 0; i < names.Length; ++i)
                {
                    byte[] name = Encoding.ASCII.GetBytes(names[i]);
                    int size = 6 + name.Length;
                    int next = i + 1 == names.Length ? 0 : Align(size);
                    writer.Write(next);
                    writer.Write((byte)name.Length);
                    writer.Write(name);
                    writer.Write((byte)0);
                    if (next > size)
                        writer.Write(new byte[next - size]);
                }
                return stream.ToArray();
            }
        }

        private static List<Attribute> Query(SafeFileHandle file, string action, int expectedStatus,
            bool restart = false, bool single = false, int length = 8192, uint? index = null,
            params string[] names)
        {
            byte[] request = PackNames(names);
            uint[] position = index.HasValue ? new[] { index.Value } : null;
            byte[] response = new byte[length];
            IoStatusBlock io;
            int status = NtQueryEaFile(file, out io, response, (uint)response.Length, (byte)(single ? 1 : 0),
                request, (uint)(request == null ? 0 : request.Length), position, (byte)(restart ? 1 : 0));
            Check(status == expectedStatus, action + " returned 0x" + status.ToString("X8") +
                ", expected 0x" + expectedStatus.ToString("X8"));
            ulong returned = io.Information.ToUInt64();
            Check(returned <= (uint)response.Length, action + " reported too many output bytes");
            Check(expectedStatus == Success || expectedStatus == BufferOverflow || returned == 0,
                action + " returned bytes along with the failure");

            var entries = new List<Attribute>();
            for (int start = 0; start < (int)returned;)
            {
                Check((int)returned - start >= 9, action + " returned a partial EA header");
                uint next = BitConverter.ToUInt32(response, start);
                int nameLength = response[start + 5];
                int valueLength = BitConverter.ToUInt16(response, start + 6);
                int size = 9 + nameLength + valueLength;
                Check(size <= (int)returned - start && nameLength > 0,
                    action + " returned a partial EA record");
                Check(response[start + 4] == 0 && response[start + 8 + nameLength] == 0,
                    action + " returned invalid EA flags or name termination");
                string name = Encoding.ASCII.GetString(response, start + 8, nameLength);
                byte[] value = new byte[valueLength];
                Array.Copy(response, start + 9 + nameLength, value, 0, value.Length);
                entries.Add(new Attribute(name, value));
                if (next == 0)
                {
                    Check(start + size == (int)returned, action + " returned trailing bytes");
                    return entries;
                }
                Check(next == Align(size) && next < (int)returned - start,
                    action + " returned an invalid next-entry offset");
                start += (int)next;
            }
            return entries;
        }

        private static void CheckAttributes(string action, IList<Attribute> actual,
            params Attribute[] expected)
        {
            Check(actual.Count == expected.Length, action + " returned " + actual.Count +
                " attribute(s), expected " + expected.Length + ". Names: " +
                String.Join(", ", actual.Select(entry => entry.Name)));
            for (int i = 0; i < expected.Length; ++i)
            {
                Check(actual[i].Name == expected[i].Name && actual[i].Value.SequenceEqual(expected[i].Value),
                    action + " returned unexpected name or value for " + expected[i].Name);
            }
        }

        private static void CheckEaSize(SafeFileHandle file, string name, params Attribute[] attributes)
        {
            IoStatusBlock io;
            uint size;
            int status = NtQueryInformationFile(file, out io, out size, sizeof(uint), FileEaInformation);
            int expected = attributes.Sum(entry => Align(entry.Size));
            Check(status == Success && io.Information.ToUInt64() == sizeof(uint) && size == expected,
                "FileEaInformation for " + name + " returned 0x" + status.ToString("X8") +
                " and size " + size + ", expected " + expected);
        }

        private static void CheckScans(string path, Attribute[] expected, bool directory = false)
        {
            using (SafeFileHandle file = OpenEa(path, directory))
            {
                CheckEaSize(file, path, expected);
                string action = "EA scan for " + path;
                CheckAttributes(action, Query(file, action, Success, restart: true), expected);
                CheckAttributes(action, Query(file, action, NoMoreEas));
            }
        }

        private static void CheckMixedSelection(string path, Attribute[] attributes)
        {
            using (SafeFileHandle file = OpenEa(path))
            {
                const string action = "Distinct case labels and maximum-length name";
                CheckAttributes(action, Query(file, action, Success, names: new[] {
                    attributes[3].Name.ToLowerInvariant(), attributes[4].Name.ToLowerInvariant(),
                    attributes[5].Name.ToLowerInvariant()
                }), attributes[3], attributes[4], attributes[5]);
            }
        }

        private static void CheckSelection(string path, Attribute[] attributes)
        {
            using (SafeFileHandle file = OpenEa(path))
            using (SafeFileHandle independent = OpenEa(path))
            {
                Attribute first = attributes[0];
                CheckAttributes("Tiny scan", Query(file, "Tiny scan", BufferTooSmall, restart: true, length: 1));
                CheckAttributes("Short scan", Query(file, "Short scan", BufferOverflow, length: first.Size), first);
                CheckAttributes("Independent open", Query(independent, "Independent open", Success, single: true),
                    first);
                CheckAttributes("Continuation", Query(file, "Continuation", Success), attributes.Skip(1).ToArray());
                CheckAttributes("EOF", Query(file, "EOF", NoMoreEas));
                CheckAttributes("Restart and single", Query(file, "Restart and single", Success,
                    restart: true, single: true), first);

                Attribute third = attributes[2];
                Attribute missing = new Attribute("USER.MISSING", "");
                CheckAttributes("Named list", Query(file, "Named list", Success, restart: true,
                    names: new[] { third.Name.ToLowerInvariant(), "user.missing", first.Name,
                        third.Name }), third, missing, first);
                CheckAttributes("Named single", Query(file, "Named single", Success, single: true,
                    names: new[] { third.Name, first.Name }), third);
                CheckAttributes("Short named list", Query(file, "Short named list", BufferOverflow,
                    length: third.Size, names: new[] { third.Name, first.Name }));
                CheckAttributes("Scan after named query", Query(file, "Scan after named query", Success,
                    single: true), attributes[1]);

                CheckAttributes("Index 0", Query(file, "Index 0", NonexistentEa, index: 0));
                CheckAttributes("Index 1", Query(file, "Index 1", Success, single: true, index: 1), first);
                CheckAttributes("Restart and index", Query(file, "Restart and index", Success,
                    restart: true, single: true, index: 2), attributes[1]);
                CheckAttributes("Scan after index", Query(file, "Scan after index", Success), third);
                CheckAttributes("Past end index", Query(file, "Past end index", NoMoreEas, index: 4));
                CheckAttributes("Invalid index", Query(file, "Invalid index", NonexistentEa, index: 5));
            }
        }

        private static void CheckEmpty(string path)
        {
            using (SafeFileHandle file = OpenEa(path))
            {
                CheckEaSize(file, path);
                CheckAttributes("Empty EA scan", Query(file, "Empty EA scan", NoEasOnFile, restart: true));
                CheckAttributes("Empty EA index", Query(file, "Empty EA index", NonexistentEa, index: 1));
                CheckAttributes("Missing name on empty file", Query(file, "Missing name on empty file", Success,
                    names: new[] { "user.note" }), new Attribute("USER.NOTE", ""));
            }
        }

        private static void CheckWriteDenied(string path)
        {
            using (SafeFileHandle file = Open(path, WriteEa))
            {
                int error = Marshal.GetLastWin32Error();
                Check(file.IsInvalid && (error == AccessDenied || error == WriteProtect),
                    file.IsInvalid ? "FILE_WRITE_EA was refused with Win32 " + error : "FILE_WRITE_EA was granted");
            }
        }

        private static void CheckRegularContents(string root)
        {
            foreach (string name in new[] { "inline.txt", "mixed.txt", "plain.txt", "external.txt" })
            {
                byte[] expected = Encoding.ASCII.GetBytes("F2FS xattr 7.3.8: " + name + "\n");
                Check(File.ReadAllBytes(Path.Combine(root, name)).SequenceEqual(expected),
                    "Unexpected regular file contents for " + name);
            }
        }

        private static void CheckCopy(string root, string name, byte[] expected, Attribute[] attributes)
        {
            string temp = Path.GetTempPath();
            string tempRoot = Path.GetPathRoot(temp);
            Check(!String.Equals(tempRoot, root, StringComparison.OrdinalIgnoreCase) &&
                new DriveInfo(tempRoot).DriveFormat == "NTFS", "Expected a separate NTFS temporary folder");
            string trial = Path.Combine(temp, "F2FSwin-xattr-" + Guid.NewGuid().ToString("N"));
            string copy = Path.Combine(trial, name);
            Directory.CreateDirectory(trial);
            try
            {
                File.Copy(Path.Combine(root, name), copy);
                Check(File.ReadAllBytes(copy).SequenceEqual(expected), "Copy to NTFS changed the file contents");
                using (SafeFileHandle file = OpenEa(copy))
                {
                    const string action = "EA values copied to NTFS";
                    CheckAttributes(action, Query(file, action, Success,
                        names: attributes.Select(entry => entry.Name).ToArray()), attributes);
                }
            }
            finally
            {
                if (File.Exists(copy))
                {
                    FileAttributes flags = File.GetAttributes(copy);
                    if ((flags & FileAttributes.ReadOnly) != 0)
                        File.SetAttributes(copy, flags & ~FileAttributes.ReadOnly);
                    File.Delete(copy);
                }
                Directory.Delete(trial);
            }
        }

        public static void VerifyReplay(string root)
        {
            var files = new Dictionary<string, int>(StringComparer.Ordinal) {
                { "add.txt", 1 }, { "update.txt", 3 }, { "remove.txt", 0 }, { "shrink.txt", 6 },
                { "stable.txt", 7 }, { "new.txt", 8 }, { "drop.txt", 0 }, { "replace.txt", 11 }
            };
            byte[] body = Encoding.ASCII.GetBytes("after!\n");
            Check(Directory.GetFileSystemEntries(root).Length == files.Count, "Wrong replay file count");
            foreach (var pair in files)
            {
                string path = Path.Combine(root, pair.Key);
                Check(File.ReadAllBytes(path).SequenceEqual(body), "Unexpected contents " + path);
                var attributes = new List<Attribute> { new Attribute("USER.NOTE", "keep") };
                int seed = pair.Value;
                int length = seed == 0 ? 0 : seed == 6 ? 17 : 3072;
                var value = new Attribute("USER.SPAN", Enumerable.Range(0, length)
                    .Select(i => (byte)((seed + 29 * i) & 255)).ToArray());
                if (length != 0) attributes.Add(value);
                CheckScans(path, attributes.ToArray());
                using (SafeFileHandle file = OpenEa(path))
                    CheckAttributes(path, Query(file, path, Success, names: new[] { "user.span" }), value);
                CheckWriteDenied(path);
                CheckCopy(root, pair.Key, body, attributes.ToArray());
            }
        }

        public static void Verify(string root)
        {
            var inline = new[] {
                new Attribute("USER.NOTE", "inline note"),
                new Attribute("USER.EMPTY", ""),
                new Attribute("USER.BINARY", new byte[] { 0x41, 0x00, 0xff, 0x7f })
            };
            byte[] span = Enumerable.Range(0, 3072).Select(i => (byte)((37 * i + 11) & 255)).ToArray();
            var mixed = new[] {
                new Attribute("USER.TINY", "first"),
                new Attribute("USER.SPAN", span),
                new Attribute("USER.TAIL", "after external value"),
                new Attribute("USER.~43ASE", "uppercase"),
                new Attribute("USER.CASE", "lowercase"),
                new Attribute("USER." + new string('M', 249), "long visible")
            };
            CheckScans(Path.Combine(root, "inline.txt"), inline);
            CheckScans(Path.Combine(root, "mixed.txt"), mixed);
            CheckMixedSelection(Path.Combine(root, "mixed.txt"), mixed);
            CheckScans(Path.Combine(root, "external.txt"),
                new[] { new Attribute("USER.NOTE", "external note") });
            CheckScans(Path.Combine(root, "folder"),
                new[] { new Attribute("USER.NOTE", "directory note") }, directory: true);
            CheckSelection(Path.Combine(root, "inline.txt"), inline);
            CheckEmpty(Path.Combine(root, "plain.txt"));
            CheckWriteDenied(Path.Combine(root, "inline.txt"));
            CheckRegularContents(root);
            CheckCopy(root, "mixed.txt", Encoding.ASCII.GetBytes("F2FS xattr 7.3.8: mixed.txt\n"), mixed);
        }
    }
}
'@
}
if ($EaReplay) {
    [F2FSwinTests.Xattr]::VerifyReplay($mount.Root)
    "PASS $block bytes, 8 files, 14 EAs, NTFS copies, FILE_WRITE_EA denied, write denial $($mount.WriteOpenDeniedWin32)."
    return
}
[F2FSwinTests.Xattr]::Verify($mount.Root)
'PASS F2FS extended attributes, inline and external values, named and resumed queries, copy to NTFS and write denial.'
