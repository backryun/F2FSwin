# SPDX-License-Identifier: GPL-3.0-only
# Run inside the guest with the --clusters and --lzo test disks.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$ClusterLetter = 'T',
    [string]$LzoLetter = 'U',
    [ValidateRange(1,5)][int]$Rounds = 3
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$a = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $ClusterLetter -Clusters
$b = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $LzoLetter -Lzo
if ($a.Label -cne 'F2FS-CLUSTER' -or $b.Label -cne 'F2FS-LZO') { throw 'Unexpected compression fixtures.' }
if (-not ('F2FSwinTests.Codec' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Diagnostics;
using System.Security.Cryptography;

namespace F2FSwinTests {
    public static class Codec {
        const int MiB = 1048576;
        public static void Run(string path, string digest, int rounds, bool mixed) {
            int size = mixed ? 3 * MiB + 803 : MiB;
            if (new FileInfo(path).Length != size) throw new IOException("Unexpected size.");
            byte[] reference = File.ReadAllBytes(path);
            using (SHA256 sha = SHA256.Create()) {
                string actual = BitConverter.ToString(sha.ComputeHash(reference)).Replace("-", "");
                if (!actual.Equals(digest, StringComparison.OrdinalIgnoreCase)) throw new IOException(path);
            }
            byte[] buffer = new byte[65536];
            using (FileStream stream = new FileStream(path, FileMode.Open, FileAccess.Read,
                    FileShare.Read, 4096, FileOptions.RandomAccess)) {
                for (int round = 1; round <= rounds; ++round) {
                    // Reading another compressed file evicts the previous file's decode.
                    // The control read and all comparisons are outside the timer.
                    string control = Path.Combine(Path.GetDirectoryName(path),
                        Path.GetFileName(path).StartsWith("lzo") ? "rle-zero.cmp" : "lz4-2.cmp");
                    using (FileStream reset = File.OpenRead(control))
                        if (reset.ReadByte() < 0) throw new EndOfStreamException(control);
                    long seq = 0, random = 0;
                    for (int pos = 0; pos < size; pos += buffer.Length)
                        seq += Check(stream, reference, buffer, pos, Math.Min(buffer.Length, size - pos));
                    uint state = 0xF2F52010;
                    for (int i = 0; i < 32; ++i) {
                        state ^= state << 13;
                        state ^= state >> 17;
                        state ^= state << 5;
                        int pos = (int)(state & 255) * 4096;
                        if (mixed && (i & 1) != 0) pos += 2 * MiB;
                        random += Check(stream, reference, buffer, pos, 4096);
                    }
                    Console.WriteLine("{0,-13} #{1}  seq {2,8:F2} MiB/s  random {3,9:F1} us/read",
                        Path.GetFileName(path), round, size * (double)Stopwatch.Frequency / seq / MiB,
                        random * 1e6 / Stopwatch.Frequency / 32);
                }
                if (stream.Seek(0, SeekOrigin.End) != size || stream.ReadByte() != -1)
                    throw new IOException("Unexpected EOF.");
            }
        }

        static long Check(FileStream file, byte[] reference, byte[] buffer, int offset, int count) {
            long start = Stopwatch.GetTimestamp();
            if (file.Seek(offset, SeekOrigin.Begin) != offset || file.Read(buffer, 0, count) != count)
                throw new IOException("Short read.");
            long ticks = Stopwatch.GetTimestamp() - start;
            for (int i = 0; i < count; ++i)
                if (reference[offset + i] != buffer[i]) throw new IOException("Bad data at " + (offset + i));
            return ticks;
        }
    }
}
'@
}
[F2FSwinTests.Codec]::Run(($a.Root+'lz4-8.cmp'), '598b7a6869280b0ddc17425683e7143c02d008cef985202510cab4042b352bab', $Rounds, $true)
[F2FSwinTests.Codec]::Run(($a.Root+'zstd-8.cmp'), '75c56c3f91ae1175dff0997d1664a10761fb5b75f7e64395d2f525199b5b60c2', $Rounds, $true)
[F2FSwinTests.Codec]::Run(($b.Root+'lzo-8.cmp'), '67a07043ef7c3170b690106d93e8f8ab2c815a15588a32d9d9236e0a42940063', $Rounds, $false)
[F2FSwinTests.Codec]::Run(($b.Root+'lzorle-8.cmp'), 'ea73646ceebfbbb4c581316719ddf29bf48c8d3728d69bfdb5def7acf430d503', $Rounds, $true)
'PASS all four hashes, sequential reads, 4 KiB seeks, EOF and write denial.'
