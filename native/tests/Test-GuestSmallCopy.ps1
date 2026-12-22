# SPDX-License-Identifier: GPL-3.0-only
# The guest receives the Linux SHA-256 manifest alongside this script.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T',
      [ValidateRange(1, 3)][int]$Rounds = 3, [switch]$BlockFilesOnly)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Small
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-SMALL' -or !$mount.PartitionReadOnly) {
    throw 'Expected the small file test disk.'
}
$lab = Get-Item -LiteralPath (Join-Path $env:ProgramFiles 'F2FSwinLab')
if (!$lab.PSIsContainer -or ($lab.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'Unexpected lab directory.'
}
$drive = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($lab.FullName))
if ($drive.DriveType -ne 'Fixed' -or $drive.DriveFormat -cne 'NTFS' -or $drive.AvailableFreeSpace -lt 256MB) {
    throw 'Use a local NTFS volume with at least 256 MiB free.'
}
$manifest = Join-Path $PSScriptRoot 'small.sha256'
if ((Get-FileHash -LiteralPath $manifest).Hash -ne 'D5C725CC57F99A18E7F09A452A71EDF0DAE8B8D68C024951668A215201EC888A') {
    throw 'Wrong Linux file manifest.'
}
if (-not ('F2FSwinTests.SmallCopy' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Security.Cryptography;

namespace F2FSwinTests
{
    public static class SmallCopy
    {
        private static readonly int[] Sizes = { 64, 512, 2048, 8192 };

        public static void Run(string source, string destination, string manifest, int rounds, bool blocksOnly)
        {
            string[] hashes = File.ReadAllLines(manifest);
            Stopwatch timer = Stopwatch.StartNew();
            FileInfo[] files = new DirectoryInfo(source).GetFiles("*");
            timer.Stop();
            Console.WriteLine("List {0} files {1:F2} ms", files.Length, timer.Elapsed.TotalMilliseconds);
            if (files.Length != 4096 || hashes.Length != files.Length) throw new IOException("File count");
            Array.Sort(files, (a, b) => String.CompareOrdinal(a.Name, b.Name));
            string[] targets = new string[files.Length];
            for (int i = 0; i < files.Length; ++i)
            {
                string name = "item-" + i.ToString("D4", CultureInfo.InvariantCulture) + ".bin";
                if (files[i].Name != name || files[i].Length != Sizes[i % Sizes.Length] ||
                    hashes[i].Substring(64) != "  small/" + name) throw new IOException(name);
                targets[i] = Path.Combine(destination, name);
            }
            int first = blocksOnly ? 3 : 0;
            int step = blocksOnly ? Sizes.Length : 1;
            int count = files.Length / step;
            using (SHA256 sha = SHA256.Create())
            {
                for (int round = 1; round <= rounds; ++round)
                {
                    long[] ticks = new long[Sizes.Length];
                    timer.Restart();
                    for (int i = first; i < files.Length; i += step)
                    {
                        long start = Stopwatch.GetTimestamp();
                        File.Copy(files[i].FullName, targets[i], false);
                        ticks[i % Sizes.Length] += Stopwatch.GetTimestamp() - start;
                    }
                    timer.Stop();
                    Console.WriteLine("Round {0} copy {1:F2} ms {2:F1} files/s", round,
                        timer.Elapsed.TotalMilliseconds, count / timer.Elapsed.TotalSeconds);
                    for (int j = first; j < Sizes.Length; ++j)
                        Console.WriteLine("  {0,4} B x1024 {1:F2} ms", Sizes[j], ticks[j] * 1000.0 / Stopwatch.Frequency);
                    if (Directory.GetFileSystemEntries(destination).Length != count)
                        throw new IOException("Unexpected destination count");
                    for (int i = first; i < files.Length; i += step)
                    {
                        byte[] bytes = File.ReadAllBytes(targets[i]);
                        string digest = BitConverter.ToString(sha.ComputeHash(bytes)).Replace("-", "");
                        if (bytes.Length != Sizes[i % Sizes.Length] ||
                            !hashes[i].StartsWith(digest, StringComparison.OrdinalIgnoreCase))
                            throw new IOException("SHA-256 mismatch " + targets[i]);
                    }
                    Console.WriteLine("PASS {0} names, lengths and SHA-256", count);
                    for (int i = first; i < files.Length; i += step)
                    {
                        File.SetAttributes(targets[i], FileAttributes.Normal);
                        File.Delete(targets[i]);
                    }
                }
            }
        }
    }
}
'@
}
$dst = Join-Path $lab.FullName ('small-' + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $dst
[F2FSwinTests.SmallCopy]::Run((Join-Path $mount.Root 'small'), $dst, $manifest, $Rounds, $BlockFilesOnly.IsPresent)
[IO.Directory]::Delete($dst, $false)
'PASS small file copy and write denial.'
