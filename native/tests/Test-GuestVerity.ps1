# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [switch]$Corrupt,
      [ValidateRange(0,5)][int]$Rounds = 0)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mountParams = @{ VMId = $VMId; Letter = $Letter }
if ($Corrupt) { $mountParams.VerityCorrupt = $true } else { $mountParams.Verity = $true }
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" @mountParams
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-VERITY' -or !$mount.PartitionReadOnly) {
    throw 'Expected the dedicated read-only F2FS fs-verity test volume.'
}

if (-not ('F2FSwinTests.Verity' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Verity
    {
        private const int Block = 4096;
        private const int BadDataBlock = 19;
        private const int Sha256Length = 140 * Block + 123;
        private const int Sha512Length = 70 * Block + 117;
        private const int SparseLength = 20 * Block + 91;
        private const uint Read = 0x80000000, Write = 0x40000000, ShareRead = 1, OpenExisting = 3;
        private const uint RandomAccess = 0x10000000;
        private const int Success = 0;
        private const int EndOfFile = unchecked((int)0xc0000011);
        private const int CrcError = unchecked((int)0xc000003f);
        private const int AccessDenied = 5, WriteProtect = 19;
        private const byte Canary = 0xa5;

        [StructLayout(LayoutKind.Sequential)]
        private struct IoStatusBlock
        {
            public IntPtr Status;
            public UIntPtr Information;
        }

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint sharing,
            IntPtr security, uint disposition, uint flags, IntPtr template);

        [DllImport("ntdll.dll", ExactSpelling = true)]
        private static extern int NtReadFile(SafeFileHandle file, IntPtr completed, IntPtr routine,
            IntPtr context, ref IoStatusBlock io, [In, Out] byte[] data, uint length, ref long offset, IntPtr key);

        private static void Check(bool passed, string message)
        {
            if (!passed)
                throw new IOException(message);
        }

        private static SafeFileHandle Open(string path)
        {
            SafeFileHandle file = CreateFileW(path, Read, ShareRead, IntPtr.Zero, OpenExisting,
                RandomAccess, IntPtr.Zero);
            if (file.IsInvalid)
            {
                int error = Marshal.GetLastWin32Error();
                file.Dispose();
                throw new Win32Exception(error, "Opening " + path);
            }
            return file;
        }

        private static void CheckWriteDenied(string path)
        {
            using (SafeFileHandle file = CreateFileW(path, Write, ShareRead, IntPtr.Zero,
                OpenExisting, 0, IntPtr.Zero))
            {
                int error = Marshal.GetLastWin32Error();
                Check(file.IsInvalid && (error == AccessDenied || error == WriteProtect),
                    file.IsInvalid ? "Write open for " + path + " failed with Win32 " + error :
                    "Write access unexpectedly granted for " + path);
            }
        }

        private static byte[] FilePattern(int length, byte first)
        {
            return Enumerable.Range(0, length).Select(i => (byte)(first + i / Block % 26)).ToArray();
        }

        private static byte[] SparsePattern()
        {
            return Enumerable.Range(0, SparseLength).Select(i => i < Block ? (byte)'S' :
                i >= 20 * Block ? (byte)'Z' : (byte)0).ToArray();
        }

        private static int ReadAt(SafeFileHandle file, byte[] data, long offset, out ulong transferred)
        {
            IoStatusBlock io = new IoStatusBlock();
            int status = NtReadFile(file, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero,
                ref io, data, (uint)data.Length, ref offset, IntPtr.Zero);
            transferred = io.Information.ToUInt64();
            return status;
        }

        private static void CheckRange(SafeFileHandle file, string name, byte[] expected, int offset, int length)
        {
            byte[] bytes = new byte[length];
            ulong transferred;
            int status = ReadAt(file, bytes, offset, out transferred);
            int count = Math.Min(length, Math.Max(0, expected.Length - offset));
            Check(transferred == (ulong)count && (status == Success || (count == 0 && status == EndOfFile)),
                "Read of " + name + " at " + offset + " returned 0x" + status.ToString("X8") +
                " and " + transferred + " bytes, expected " + count);
            Check(bytes.Take(count).SequenceEqual(expected.Skip(offset).Take(count)),
                "Read of " + name + " at " + offset + " returned different bytes");
        }

        private static void CheckBadRange(SafeFileHandle file, string name, int offset, int length, int badStart)
        {
            byte[] bytes = Enumerable.Repeat(Canary, length).ToArray();
            ulong transferred;
            int status = ReadAt(file, bytes, offset, out transferred);
            Check(status == CrcError && transferred == 0,
                "Reading damaged " + name + " at " + offset + " returned 0x" + status.ToString("X8") +
                " and " + transferred + " bytes, expected STATUS_CRC_ERROR and zero bytes");
            Check(bytes.Skip(badStart).All(value => value == Canary),
                "Reading damaged " + name + " overwrote the buffer for the unverified range");
        }

        private static void CheckHashAndSize(string path, byte[] expected, SHA256 sha)
        {
            Check(new FileInfo(path).Length == expected.Length, "Unexpected reported size for " + path);
            using (FileStream file = File.OpenRead(path))
            {
                string actual = BitConverter.ToString(sha.ComputeHash(file));
                string hash = BitConverter.ToString(sha.ComputeHash(expected));
                Check(actual == hash, "SHA-256 mismatch for " + path + ": " + actual);
            }
        }

        private static int CheckFile(string path, byte[] expected, SHA256 sha)
        {
            CheckHashAndSize(path, expected, sha);
            var offsets = new HashSet<int> {
                0, Math.Max(0, expected.Length - 19), expected.Length, expected.Length + 31
            };
            foreach (int edge in new[] { Block, 19 * Block, 20 * Block, 64 * Block, 128 * Block })
            {
                if (edge < expected.Length)
                    offsets.Add(edge - 31);
            }
            using (SafeFileHandle file = Open(path))
            {
                foreach (int offset in offsets.OrderByDescending(i => i))
                    CheckRange(file, path, expected, offset, 257);
            }
            return offsets.Count;
        }

        private static void CheckCopy(string path, byte[] expected, SHA256 sha)
        {
            string temp = Path.GetTempPath();
            string tempRoot = Path.GetPathRoot(temp);
            Check(!String.Equals(tempRoot, Path.GetPathRoot(path), StringComparison.OrdinalIgnoreCase) &&
                new DriveInfo(tempRoot).DriveFormat == "NTFS", "Expected a separate NTFS temporary folder");
            string trial = Path.Combine(temp, "F2FSwin-verity-" + Guid.NewGuid().ToString("N"));
            string copy = Path.Combine(trial, Path.GetFileName(path));
            Directory.CreateDirectory(trial);
            try
            {
                File.Copy(path, copy);
                CheckHashAndSize(copy, expected, sha);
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

        public static void Measure(string root, int rounds)
        {
            byte[] expected = FilePattern(Sha256Length, (byte)'A');
            using (var handle = Open(Path.Combine(root, "sha256.bin")))
            {
                foreach (int size in new[] { 16384, 65536, 131072, 524288 })
                {
                    byte[] buffer = new byte[size];
                    for (int round = 1; round <= rounds; round++)
                    {
                        long elapsed = 0;
                        for (int pass = 0; pass < 8; pass++)
                        for (int offset = 0; offset < 524288; offset += size)
                        {
                            Array.Clear(buffer, 0, size);
                            ulong transferred;
                            long start = System.Diagnostics.Stopwatch.GetTimestamp();
                            int status = ReadAt(handle, buffer, offset, out transferred);
                            elapsed += System.Diagnostics.Stopwatch.GetTimestamp() - start;
                            Check(status == Success && transferred == (ulong)size, "Short verified read.");
                            for (int i = 0; i < size; i++)
                                if (buffer[i] != expected[offset+i]) throw new IOException("Incorrect bytes.");
                        }
                        Console.WriteLine("{0,3} KiB #{1} {2:F2} MiB/s", size / 1024, round,
                            4.0 * System.Diagnostics.Stopwatch.Frequency / elapsed);
                    }
                }
            }
        }

        public static string Verify(string root, bool corrupt)
        {
            var payloads = new Dictionary<string, byte[]> {
                { "empty.bin", new byte[0] },
                { "short.txt", Encoding.ASCII.GetBytes("F2FS verity short\n") },
                { "sha256.bin", FilePattern(Sha256Length, (byte)'A') },
                { "sha512.bin", FilePattern(Sha512Length, (byte)'a') },
                { "sparse.bin", SparsePattern() },
                { "plain.txt", Encoding.ASCII.GetBytes("F2FS verity control\n") }
            };
            string sha256Path = Path.Combine(root, "sha256.bin");
            string sha512Path = Path.Combine(root, "sha512.bin");
            CheckWriteDenied(sha256Path);
            int reads = 0;
            using (SHA256 sha = SHA256.Create())
            {
                if (!corrupt)
                {
                    foreach (var payload in payloads)
                        reads += CheckFile(Path.Combine(root, payload.Key), payload.Value, sha);
                    CheckCopy(sha256Path, payloads["sha256.bin"], sha);
                    return "PASS fs-verity: six file hashes, " + reads + " range or EOF reads, NTFS copy and write denial.";
                }

                foreach (string name in new [] { "empty.bin", "short.txt", "sparse.bin", "plain.txt" })
                    reads += CheckFile(Path.Combine(root, name), payloads[name], sha);
            }

            Check(new FileInfo(sha256Path).Length == Sha256Length, "Size changed for damaged data file");
            Check(new FileInfo(sha512Path).Length == Sha512Length, "Size changed for damaged tree file");
            using (SafeFileHandle file = Open(sha256Path))
            {
                int bad = BadDataBlock * Block;
                CheckRange(file, "sha256.bin", payloads["sha256.bin"], bad - 31, 31);
                CheckBadRange(file, "sha256.bin", bad + 37, 19, 0);
                CheckBadRange(file, "sha256.bin", bad - 31, 62, 31);
                CheckRange(file, "sha256.bin", payloads["sha256.bin"], bad + Block, 257);
                CheckBadRange(file, "sha256.bin", bad, 257, 0);
                CheckBadRange(file, "sha256.bin", 0, 128 * Block, bad);
                CheckRange(file, "sha256.bin", payloads["sha256.bin"], 0, bad);
            }
            using (SafeFileHandle file = Open(sha512Path))
            {
                CheckBadRange(file, "sha512.bin", 0, 257, 0);
                CheckBadRange(file, "sha512.bin", 64 * Block + 37, 257, 0);
                CheckRange(file, "sha512.bin", payloads["sha512.bin"], Sha512Length, 257);
            }
            return "PASS fs-verity: six CRC failures returned zero bytes, healthy data and EOF still readable.";
        }
    }
}
'@
}
[F2FSwinTests.Verity]::Verify($mount.Root, [bool]$Corrupt)
if ($Rounds -and !$Corrupt) { [F2FSwinTests.Verity]::Measure($mount.Root, $Rounds) }
