# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T')

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Links
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-LINKS' -or !$mount.PartitionReadOnly) {
    throw 'Expected the dedicated read-only F2FS links volume.'
}

if (-not ('F2FSwinTests.Links' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Links
    {
        private const uint ReadAccess = 0x80000000;
        private const uint WriteAccess = 0x40000000;
        private const uint ShareRead = 1;
        private const uint OpenExisting = 3;
        private const uint OpenReparsePoint = 0x00200000;
        private const uint BackupSemantics = 0x02000000;
        private const uint ReparseAttribute = 0x400;
        private const uint GetReparsePoint = 0x000900A8;
        private const uint SymlinkTag = 0xA000000C;
        private const int FileIdInfo = 18;
        private static readonly byte[] Expected = Encoding.ASCII.GetBytes("F2FSwin links\n");

        [StructLayout(LayoutKind.Sequential)]
        private struct HandleInfo
        {
            public uint Attributes;
            public System.Runtime.InteropServices.ComTypes.FILETIME Creation, Access, LastWrite;
            public uint Serial, LengthHigh, LengthLow, LinkCount, IndexHigh, IndexLow;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct FileId
        {
            public ulong Serial, Low, High;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct UnicodeName
        {
            public ushort Length, MaximumLength;
            public IntPtr Buffer;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct ObjectAttributes
        {
            public int Length;
            public IntPtr RootDirectory, ObjectName;
            public uint Attributes;
            public IntPtr SecurityDescriptor, SecurityQualityOfService;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct IoStatusBlock
        {
            public IntPtr Status, Information;
        }

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint sharing,
            IntPtr security, uint disposition, uint flags, IntPtr template);

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool GetFileInformationByHandle(SafeFileHandle file, out HandleInfo info);

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool GetFileInformationByHandleEx(SafeFileHandle file, int infoClass,
            out FileId id, uint size);

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool ReadFile(SafeFileHandle file, [Out] byte[] buffer, uint length,
            out uint read, IntPtr overlapped);

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint control, IntPtr input, uint inputSize,
            [Out] byte[] output, uint outputSize, out uint written, IntPtr overlapped);

        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int NtOpenFile(out SafeFileHandle file, uint access, ref ObjectAttributes attributes,
            out IoStatusBlock io, uint sharing, uint options);

        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern uint RtlNtStatusToDosError(int status);

        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int NtQueryInformationFile(SafeFileHandle file, out IoStatusBlock io,
            [Out] byte[] data, uint length, int infoClass);

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr FindFirstFileNameW(string path, uint flags, ref uint length, StringBuilder name);

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool FindNextFileNameW(IntPtr search, ref uint length, StringBuilder name);

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool FindClose(IntPtr search);

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct StreamInfo
        {
            public long Size;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 296)]
            public string Name;
        }

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern IntPtr FindFirstStreamW(string path, int level, out StreamInfo data, uint flags);

        [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool FindNextStreamW(IntPtr search, out StreamInfo data);

        private static void Check(bool passed, string message)
        {
            if (!passed)
                throw new IOException(message);
        }

        private static SafeFileHandle Open(string path, uint share = ShareRead, uint flags = 0)
        {
            SafeFileHandle file = CreateFileW(path, ReadAccess, share, IntPtr.Zero, OpenExisting, flags, IntPtr.Zero);
            if (!file.IsInvalid)
                return file;
            int error = Marshal.GetLastWin32Error();
            file.Dispose();
            throw new Win32Exception(error, path + " open failed with Win32 " + error);
        }

        private static void Rejected(string path, uint access, params uint[] expected)
        {
            using (SafeFileHandle file = CreateFileW(path, access, ShareRead, IntPtr.Zero, OpenExisting, 0, IntPtr.Zero))
            {
                int error = Marshal.GetLastWin32Error();
                Check(file.IsInvalid && expected.Contains((uint)error),
                      path + " expected Win32 " + String.Join("/", expected) + ", got " + error);
            }
        }

        private static FileId CheckIdentity(SafeFileHandle file)
        {
            HandleInfo info;
            FileId id;
            if (!GetFileInformationByHandle(file, out info) ||
                !GetFileInformationByHandleEx(file, FileIdInfo, out id, (uint)Marshal.SizeOf(typeof(FileId))))
                throw new Win32Exception();
            Check(info.LinkCount == 3 && info.LengthHigh == 0 && info.LengthLow == Expected.Length,
                  "A file alias did not report three links and the expected length.");
            Check((info.IndexHigh != 0 || info.IndexLow != 0) && (id.High != 0 || id.Low != 0),
                  "File identity was zero.");
            return id;
        }

        private static void CheckAlias(SafeFileHandle file, FileId expectedId, string name)
        {
            FileId id = CheckIdentity(file);
            Check(id.Serial == expectedId.Serial && id.Low == expectedId.Low && id.High == expectedId.High,
                  name + " did not open the same file identity.");
            byte[] bytes = new byte[Expected.Length + 1];
            uint read;
            if (!ReadFile(file, bytes, (uint)bytes.Length, out read, IntPtr.Zero))
                throw new Win32Exception();
            Check(read == Expected.Length && bytes.Take((int)read).SequenceEqual(Expected),
                  name + " did not return the expected file data.");
        }

        private static byte ReadByte(SafeFileHandle file)
        {
            byte[] bytes = new byte[1];
            uint read;
            if (!ReadFile(file, bytes, 1, out read, IntPtr.Zero))
                throw new Win32Exception();
            Check(read == 1, "Could not read a byte at the handle's current position.");
            return bytes[0];
        }

        private static SafeFileHandle OpenRelative(SafeFileHandle directory, string path)
        {
            IntPtr buffer = Marshal.StringToHGlobalUni(path);
            IntPtr name = IntPtr.Zero;
            try
            {
                UnicodeName unicode = new UnicodeName {
                    Length = checked((ushort)(path.Length * 2)),
                    MaximumLength = checked((ushort)((path.Length + 1) * 2)),
                    Buffer = buffer
                };
                name = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(UnicodeName)));
                Marshal.StructureToPtr(unicode, name, false);
                ObjectAttributes attributes = new ObjectAttributes {
                    Length = Marshal.SizeOf(typeof(ObjectAttributes)),
                    RootDirectory = directory.DangerousGetHandle(), ObjectName = name, Attributes = 0x40
                };
                SafeFileHandle file;
                IoStatusBlock io;
                // SYNCHRONIZE plus FILE_SYNCHRONOUS_IO_NONALERT and FILE_NON_DIRECTORY_FILE.
                int result = NtOpenFile(out file, ReadAccess | 0x100000, ref attributes, out io, ShareRead, 0x60);
                GC.KeepAlive(directory);
                if (result >= 0 && !file.IsInvalid)
                    return file;
                if (file != null)
                    file.Dispose();
                throw new IOException(path + " relative open returned NTSTATUS 0x" + result.ToString("X8"));
            }
            finally
            {
                if (name != IntPtr.Zero)
                    Marshal.FreeHGlobal(name);
                Marshal.FreeHGlobal(buffer);
            }
        }

        private static ulong DirectoryId(string path)
        {
            using (SafeFileHandle dir = Open(path, 7, BackupSemantics))
            {
                HandleInfo info;
                if (!GetFileInformationByHandle(dir, out info))
                    throw new Win32Exception();
                return ((ulong)info.IndexHigh << 32) | info.IndexLow;
            }
        }

        public static void CheckNames(string root)
        {
            string[] expected = { @"\alias.bin", @"\data.bin", @"\sub\hard.bin" };
            ulong top = DirectoryId(root), sub = DirectoryId(root + "sub");
            Check(top != 0 && sub != 0 && top != sub, "Invalid parent IDs.");
            using (SafeFileHandle file = Open(root + "alias.bin", 7))
            {
                byte[] rows = new byte[256];
                IoStatusBlock io;
                int status = NtQueryInformationFile(file, out io, rows, 48, 46);
                Check(status == unchecked((int)0x80000005) && io.Information.ToInt64() == 48 &&
                      BitConverter.ToInt32(rows, 0) == 128 && BitConverter.ToInt32(rows, 4) == 1 &&
                      BitConverter.ToInt32(rows, 8) == 0, "Short hard link query returned " + status.ToString("X8"));
                status = NtQueryInformationFile(file, out io, rows, (uint)rows.Length, 46);
                Check(status == 0 && io.Information.ToInt64() == 128 && BitConverter.ToInt32(rows, 0) == 128 &&
                      BitConverter.ToInt32(rows, 4) == 3, "Hard link query returned " + status.ToString("X8"));
                string[] paths = new string[3];
                for (int i = 0; i < paths.Length; ++i)
                {
                    int offset = 8 + 40 * i;
                    ulong parent = BitConverter.ToUInt64(rows, offset + 8);
                    int chars = BitConverter.ToInt32(rows, offset + 16);
                    Check((parent == top || parent == sub) && (chars == 8 || chars == 9) &&
                          BitConverter.ToInt32(rows, offset) == (i == 2 ? 0 : 40), "Bad hard link entry.");
                    paths[i] = (parent == top ? @"\" : @"\sub\") + Encoding.Unicode.GetString(rows, offset + 20, chars * 2);
                }
                Check(paths.OrderBy(p => p, StringComparer.Ordinal).SequenceEqual(expected), "Wrong native names.");
            }
            StringBuilder name = new StringBuilder(1024);
            uint length = (uint)name.Capacity;
            IntPtr search = FindFirstFileNameW(root + @"sub\hard.bin", 0, ref length, name);
            if (search == new IntPtr(-1))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "FindFirstFileNameW failed");
            try
            {
                string[] paths = new string[3];
                int count = 0;
                do
                {
                    Check(count < paths.Length, "Extra hard link path.");
                    paths[count++] = name.ToString();
                    length = (uint)name.Capacity;
                } while (FindNextFileNameW(search, ref length, name));
                int error = Marshal.GetLastWin32Error();
                Check(error == 38 && count == 3 && paths.OrderBy(p => p, StringComparer.Ordinal).SequenceEqual(expected),
                      "Unexpected Win32 names " + String.Join(", ", paths) + " (error " + error + ")");
            }
            finally { FindClose(search); }
        }

        public static void CheckStreams(string root)
        {
            string path = root + "data.bin";
            StreamInfo stream;
            IntPtr search = FindFirstStreamW(path, 0, out stream, 0);
            if (search == new IntPtr(-1)) throw new Win32Exception();
            try
            {
                Check(stream.Name == "::$DATA" && stream.Size == Expected.Length,
                      "Unexpected default stream name or size.");
                using (var original = Open(path))
                {
                    FileId reference = CheckIdentity(original);
                    foreach (string alias in new[] { path + stream.Name, root + "alias.bin::$data", root + "rel::$DaTa" })
                        using (var handle = Open(alias)) CheckAlias(handle, reference, alias);
                    using (var directory = Open(root + "sub", 7, BackupSemantics))
                    using (var relative = OpenRelative(directory, "hard.bin::$DATA"))
                        CheckAlias(relative, reference, "relative stream");
                }
                Check(!FindNextStreamW(search, out stream) && Marshal.GetLastWin32Error() == 38,
                      "Expected a single data stream.");
            }
            finally { FindClose(search); }

            using (var exclusive = Open(path, 0))
                Rejected(root + "alias.bin::$DATA", ReadAccess, 32);
            Rejected(path + "::$DATA", WriteAccess, 5, 19);
            foreach (string suffix in new[] { ":Zone.Identifier", ":name:$DATA", ":$DATA", "::$INDEX_ALLOCATION" })
                Rejected(path + suffix, ReadAccess, 2, 123);
            Rejected(root + "sub::$DATA", ReadAccess, 2, 123);
        }

        public static void CheckHardLinks(string root)
        {
            FileId reference;
            using (SafeFileHandle original = Open(root + "data.bin"))
            using (SafeFileHandle alias = Open(root + "alias.bin"))
            using (SafeFileHandle nested = Open(root + @"sub\hard.bin"))
            {
                reference = CheckIdentity(original);
                CheckAlias(original, reference, "data.bin");
                CheckAlias(alias, reference, "alias.bin");
                CheckAlias(nested, reference, @"sub\hard.bin");
            }
            using (SafeFileHandle original = Open(root + "data.bin"))
            using (SafeFileHandle alias = Open(root + "alias.bin"))
                Check(ReadByte(original) == Expected[0] && ReadByte(original) == Expected[1] &&
                      ReadByte(alias) == Expected[0] && ReadByte(original) == Expected[2] &&
                      ReadByte(alias) == Expected[1], "Hard links shared a current file position.");
            using (SafeFileHandle exclusive = Open(root + "data.bin", 0))
            {
                Rejected(root + "alias.bin", ReadAccess, 32);
                Rejected(root + @"sub\hard.bin", ReadAccess, 32);
            }
            using (SafeFileHandle reopened = Open(root + "alias.bin"))
                CheckAlias(reopened, reference, "alias.bin after closing the exclusive handle");
            Rejected(root + "alias.bin", WriteAccess, 5, 19);
            var names = Directory.GetFileSystemEntries(root).Select(Path.GetFileName).ToArray();
            Check(names.Contains("data.bin") && names.Contains("alias.bin"), "Root aliases were missing from the listing.");
        }

        public static void CheckSymbolicLinks(string root)
        {
            FileId reference;
            using (SafeFileHandle original = Open(root + "data.bin"))
                reference = CheckIdentity(original);
            string[] links = { "rel", "abs", "chain", @"sub\up", @"dirlink\hard.bin",
                               "sub\\\uD55C\uAE00", "long", @"selfdir\alias.bin" };
            foreach (string name in links)
                using (SafeFileHandle file = Open(root + name))
                    CheckAlias(file, reference, name);

            using (SafeFileHandle directory = Open(root + "dirlink", ShareRead, BackupSemantics))
            using (SafeFileHandle file = OpenRelative(directory, "up"))
                CheckAlias(file, reference, "up relative to a directory link handle");
            using (SafeFileHandle exclusive = Open(root + "data.bin", 0))
                Rejected(root + "rel", ReadAccess, 32);
            Rejected(root + "rel", WriteAccess, 5, 19);
            uint missing = RtlNtStatusToDosError(unchecked((int)0xC0000034));
            uint pathMissing = RtlNtStatusToDosError(unchecked((int)0xC000003A));
            uint denied = RtlNtStatusToDosError(unchecked((int)0xC0000022));
            uint badName = RtlNtStatusToDosError(unchecked((int)0xC0000033));
            uint loop = RtlNtStatusToDosError(unchecked((int)0xC0000280));
            Rejected(root + "dangling", ReadAccess, missing, pathMissing);
            Rejected(root + "badcase", ReadAccess, missing, pathMissing);
            Rejected(root + "escape", ReadAccess, denied);
            Rejected(root + "winpath", ReadAccess, badName);
            Rejected(root + "loop1", ReadAccess, loop);
            Rejected(root + "loop2", ReadAccess, loop);

            var names = Directory.GetFileSystemEntries(root).Select(Path.GetFileName).ToArray();
            Check(names.Contains("dirlink") && names.Contains("dangling") && names.Contains("loop1"),
                  "Links were missing from the directory listing.");
            FileAttributes attrs = File.GetAttributes(root + "dirlink");
            Check((attrs & (FileAttributes.Directory | FileAttributes.ReparsePoint)) ==
                  (FileAttributes.Directory | FileAttributes.ReparsePoint), "The directory link lost its attributes.");
        }

        public static void CheckReparsePoint(string root)
        {
            byte[] bytes = new byte[16384];
            uint written;
            using (SafeFileHandle link = Open(root + "rel", ShareRead, OpenReparsePoint | BackupSemantics))
            {
                HandleInfo info;
                if (!GetFileInformationByHandle(link, out info) ||
                    !DeviceIoControl(link, GetReparsePoint, IntPtr.Zero, 0, bytes, (uint)bytes.Length,
                                     out written, IntPtr.Zero))
                    throw new Win32Exception();
                Check((info.Attributes & ReparseAttribute) != 0, "The final link lost its reparse attribute.");
            }
            Check(written >= 20 && BitConverter.ToUInt32(bytes, 0) == SymlinkTag &&
                  BitConverter.ToUInt16(bytes, 4) == written - 8 && BitConverter.ToUInt32(bytes, 16) == 1,
                  "Expected a native relative symbolic-link reparse buffer.");
            int offset = BitConverter.ToUInt16(bytes, 8);
            int length = BitConverter.ToUInt16(bytes, 10);
            Check(((offset | length) & 1) == 0 && 20 + offset + length <= written &&
                  Encoding.Unicode.GetString(bytes, 20 + offset, length) == "data.bin",
                  "The link substitute name was not data.bin.");
            using (SafeFileHandle file = Open(root + "data.bin"))
            {
                bool ok = DeviceIoControl(file, GetReparsePoint, IntPtr.Zero, 0, bytes, (uint)bytes.Length,
                                          out written, IntPtr.Zero);
                uint error = (uint)Marshal.GetLastWin32Error();
                Check(!ok && error == RtlNtStatusToDosError(unchecked((int)0xC0000275)),
                      "FSCTL_GET_REPARSE_POINT on a regular file returned Win32 " + error);
            }
        }
    }
}
'@
}

[F2FSwinTests.Links]::CheckHardLinks($mount.Root)
'PASS hard links, file IDs, link count, sharing, file positions and write protection.'
[F2FSwinTests.Links]::CheckStreams($mount.Root)
'PASS unnamed stream enumeration, reopening, aliases, sharing and named stream rejection.'
[F2FSwinTests.Links]::CheckNames($mount.Root)
'PASS native hard link records, parent IDs, short buffers and all three Win32 paths.'
[F2FSwinTests.Links]::CheckSymbolicLinks($mount.Root)
'PASS symbolic links, directory handle traversal, dangling links, loops and target confinement.'
[F2FSwinTests.Links]::CheckReparsePoint($mount.Root)
'PASS opening a symbolic link itself and reading its native reparse data.'
