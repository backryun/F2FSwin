# SPDX-License-Identifier: GPL-3.0-only
# Run inside the guest with disposable --sample and --fragmented disks.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$SampleLetter = 'T',
    [string]$FragmentedLetter = 'U',
    [ValidateRange(1,5)][int]$Rounds = 3,
    [switch]$Unaligned
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$sample = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $SampleLetter -Sample
$fragmented = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $FragmentedLetter -Fragmented
if (-not ('F2FSwinTests.RandomRead' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.IO;
using System.Security.Cryptography;

namespace F2FSwinTests {
    public static class RandomRead {
        // Both layouts have the same independently pinned file digest.
        public static byte[] Validate(string path) {
            if (new FileInfo(path).Length != 13 * 1024 * 1024)
                throw new IOException("Unexpected file size.");
            byte[] data = File.ReadAllBytes(path);
            using (SHA256 sha = SHA256.Create()) {
                string digest = BitConverter.ToString(sha.ComputeHash(data)).Replace("-", "");
                if (digest != "327EBCA47B0CB611ADA6DFCBCAE6D404A8F42045C105BEE023BB412E589EB291")
                    throw new IOException("Bad SHA-256 for " + path);
            }
            return data;
        }

        public static void Run(string path, byte[] reference, int rounds, bool unaligned) {
            byte[] buffer = new byte[65536];
            int[] positions = new int[256];
            using (FileStream file = new FileStream(path, FileMode.Open, FileAccess.Read,
                    FileShare.Read, 4096, FileOptions.RandomAccess)) {
                for (int pages = 1; pages <= 16; pages *= 2) {
                    int bytes = pages * 4096;
                    uint state = 0xF2F52010;
                    for (int i = 0; i < positions.Length; ++i) {
                        state ^= state << 13;
                        state ^= state >> 17;
                        state ^= state << 5;
                        int starts = (unaligned ? 2048 : 2049) - pages;
                        positions[i] = (1024 + (int)(((ulong)state * (uint)starts) >> 32)) * 4096
                                     + (unaligned ? 123 : 0);
                    }
                    for (int round = 1; round <= rounds; ++round) {
                        long[] ticks = new long[positions.Length];
                        long total = 0;
                        for (int i = 0; i < positions.Length; ++i) {
                            int pos = positions[i];
                            long start = Stopwatch.GetTimestamp();
                            if (file.Seek(pos, SeekOrigin.Begin) != pos || file.Read(buffer, 0, bytes) != bytes)
                                throw new IOException("Short random read.");
                            ticks[i] = Stopwatch.GetTimestamp() - start;
                            total += ticks[i];
                            for (int j = 0; j < bytes; ++j)
                                if (buffer[j] != reference[pos + j])
                                    throw new IOException("Data mismatch at " + (pos + j));
                        }
                        Array.Sort(ticks);
                        Console.WriteLine("{0} {1,2} KiB #{2} {3,9:F1} IOPS  p95 {4,8:F1} us",
                            path[0], pages * 4, round, (double)positions.Length * Stopwatch.Frequency / total,
                            ticks[(ticks.Length * 95 + 99) / 100 - 1] * 1e6 / Stopwatch.Frequency);
                    }
                }
            }
        }
    }
}
'@
}
$a = Join-Path $sample.Root 'folder\large.bin'
$b = Join-Path $fragmented.Root 'folder\large.bin'
$reference = [F2FSwinTests.RandomRead]::Validate($a)
[void][F2FSwinTests.RandomRead]::Validate($b)
if ($Unaligned) { 'Starting each read 123 bytes into a block.' }
[F2FSwinTests.RandomRead]::Run($a, $reference, $Rounds, $Unaligned)
[F2FSwinTests.RandomRead]::Run($b, $reference, $Rounds, $Unaligned)
'PASS both SHA-256 hashes, all seek ranges and write denial.'
