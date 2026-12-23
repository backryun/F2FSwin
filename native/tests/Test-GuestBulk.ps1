# SPDX-License-Identifier: GPL-3.0-only
# Verify a dense 4 GiB+ F2FS file through the normal Windows file APIs.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][string]$Manifest,
    [Parameter(Mandatory)][ValidateSet('Copy','Concurrent','Browse','Sequential','Ranges','Mapped')][string]$Phase,
    [string]$Letter = 'T',
    [ValidateRange(2,16)][int]$Workers = 8,
    [ValidateRange(4,128)][int]$ReadsPerWorker = 16,
    [switch]$CompareNtfs,
    [switch]$PassThru
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
if ($CompareNtfs -and $Phase -ne 'Copy') { throw 'Use -CompareNtfs with -Phase Copy.' }
if ($PassThru -and $Phase -notin 'Copy','Browse') { throw 'Use -PassThru with Copy or Browse.' }
$expectedSizes = @{ 'bulk.bin' = 4GB + 12345L; 'sidecar.bin' = 16MB }
$expected = Get-Content -LiteralPath $Manifest -Raw -Encoding UTF8 | ConvertFrom-Json
$chunkBytes = 1MB
if ($expected.chunk_bytes -ne $chunkBytes -or @($expected.files.PSObject.Properties).Count -ne 2) {
    throw 'Unexpected bulk fixture manifest.'
}
foreach ($name in $expectedSizes.Keys) {
    $file = $expected.files.$name
    $chunkCount = [math]::Ceiling($expectedSizes[$name] / $chunkBytes)
    if ($file.size -ne $expectedSizes[$name] -or $file.sha256 -cnotmatch '^[0-9a-f]{64}$' -or
        @($file.chunks).Count -ne $chunkCount -or @($file.chunks -cnotmatch '^[0-9a-f]{64}$').Count) {
        throw "Unexpected fixture metadata for $name."
    }
}

$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Bulk
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-BULK' -or !$mount.PartitionReadOnly) {
    throw 'Expected the read-only F2FS bulk fixture.'
}
$bulkPath = $mount.Root + 'bulk.bin'
$sidecarPath = $mount.Root + 'sidecar.bin'
if ([IO.FileInfo]::new($bulkPath).Length -ne $expectedSizes['bulk.bin'] -or
    [IO.FileInfo]::new($sidecarPath).Length -ne $expectedSizes['sidecar.bin']) {
    throw 'Unexpected fixture file size.'
}

if (-not ('F2FSwinTests.Bulk' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Bulk
    {
        public static Task<double> Copy(string source, string destination)
        {
            return Task.Run(() =>
            {
                Stopwatch clock = Stopwatch.StartNew();
                File.Copy(source, destination, false);
                return clock.Elapsed.TotalSeconds;
            });
        }

        // Measure synchronous filesystem calls made while the copy is active.
        // Exclude any sample that overlaps completion, and the sleep between probes.
        private static void Probe(string root, string sidecar, byte[] buffer, out double list, out double read)
        {
            var clock = Stopwatch.StartNew();
            string[] names = Directory.GetFiles(root);
            list = clock.Elapsed.TotalMilliseconds;
            if (Array.IndexOf(names, sidecar) < 0) throw new IOException("Missing sidecar in directory.");
            clock.Restart();
            using (FileStream file = File.OpenRead(sidecar))
            {
                if (file.Read(buffer, 0, buffer.Length) != buffer.Length)
                    throw new EndOfStreamException(sidecar);
            }
            read = clock.Elapsed.TotalMilliseconds;
        }

        public static double[][] Browse(string root, string sidecar, string source, string destination)
        {
            var buffer = new byte[4096];
            var dirs = new System.Collections.Generic.List<double>();
            var reads = new System.Collections.Generic.List<double>();
            double list, read;
            Probe(root, sidecar, buffer, out list, out read);
            byte[] expected = (byte[])buffer.Clone();
            var copy = Copy(source, destination);
            try
            {
                while (!copy.IsCompleted && !File.Exists(destination)) Thread.Sleep(1);
                while (!copy.IsCompleted)
                {
                    Probe(root, sidecar, buffer, out list, out read);
                    if (copy.IsCompleted) break;
                    for (int i = 0; i < buffer.Length; ++i)
                        if (expected[i] != buffer[i]) throw new IOException("Sidecar changed during copy.");
                    dirs.Add(list);
                    reads.Add(read);
                    Thread.Sleep(20);
                }
            }
            finally { copy.GetAwaiter().GetResult(); }
            if (dirs.Count < 20) throw new IOException("Too few overlapping probes.");
            dirs.Sort();
            reads.Sort();
            return new double[][] { new double[] { copy.Result }, dirs.ToArray(), reads.ToArray() };
        }

        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool DeviceIoControl(SafeFileHandle file, uint code, long[] input, uint inSize,
                                           [Out] long[] output, uint size, out uint used, IntPtr overlapped);

        // Keep the final probe even if a blocking call outlasts the query.
        // Discarding it would hide a lock held until the scan completes.
        public static double[][] RangeScan(string root, string sidecar, string source, long bytes)
        {
            var buffer = new byte[4096];
            var dirs = new System.Collections.Generic.List<double>();
            var reads = new System.Collections.Generic.List<double>();
            double list, read;
            Probe(root, sidecar, buffer, out list, out read);
            byte[] expected = (byte[])buffer.Clone();
            using (var stream = File.OpenRead(source))
            using (var ready = new ManualResetEventSlim())
            {
                var scan = Task.Run(() =>
                {
                    long[] input = { 0, long.MaxValue };
                    long[] output = new long[2];
                    var watch = Stopwatch.StartNew();
                    ready.Set();
                    uint used;
                    if (!DeviceIoControl(stream.SafeFileHandle, 0x940cf, input, 16, output, 16,
                                         out used, IntPtr.Zero))
                        throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
                    double ms = watch.Elapsed.TotalMilliseconds;
                    if (used != 16 || output[0] != 0 || output[1] != bytes)
                        throw new IOException("Expected a single dense range through EOF.");
                    return ms;
                });
                try
                {
                    if (!ready.Wait(10000)) throw new TimeoutException("Scan did not start.");
                    Thread.Sleep(5);
                    while (!scan.IsCompleted)
                    {
                        Probe(root, sidecar, buffer, out list, out read);
                        for (int i = 0; i < buffer.Length; ++i)
                            if (expected[i] != buffer[i]) throw new IOException("Sidecar changed during scan.");
                        dirs.Add(list);
                        reads.Add(read);
                        Thread.Sleep(5);
                    }
                }
                finally { scan.GetAwaiter().GetResult(); }
                if (dirs.Count == 0) throw new IOException("No overlapping probes.");
                dirs.Sort();
                reads.Sort();
                return new double[][] { new double[] { scan.Result }, dirs.ToArray(), reads.ToArray() };
            }
        }

        public sealed class ReadReport
        {
            public int Workers { get; internal set; }
            public int Ranges { get; internal set; }
            public int BoundaryRanges { get; internal set; }
            public long VerifiedBytes { get; internal set; }
            public double ElapsedSeconds { get; internal set; }
            public double MiBPerSecond { get { return VerifiedBytes / (1048576.0 * ElapsedSeconds); } }
        }

        private sealed class Range
        {
            internal int FileIndex;
            internal int FirstChunk;
            internal bool CheckTail;
        }

        private static Range[] CreateRanges(int bulkChunks, int sidecarChunks, int workers, int rangesPerWorker)
        {
            Random random = new Random(0xF2F5);
            Range[] ranges = new Range[workers * rangesPerWorker];
            for (int worker = 0; worker < workers; ++worker)
            {
                for (int i = 0; i < rangesPerWorker; ++i)
                {
                    Range range = new Range();
                    if (i == 0)
                    {
                        // Read from the final full chunk through the partial chunk above 4 GiB.
                        range.FirstChunk = bulkChunks - 2;
                        range.CheckTail = true;
                    }
                    else if (i % 3 == 1)
                    {
                        range.FileIndex = 1;
                        range.FirstChunk = random.Next(sidecarChunks);
                    }
                    else
                    {
                        range.FirstChunk = random.Next(bulkChunks);
                    }
                    ranges[worker * rangesPerWorker + i] = range;
                }
            }
            return ranges;
        }

        private static int ChunkLength(long length, int chunkBytes, int index)
        {
            return (int)Math.Min(chunkBytes, length - (long)index * chunkBytes);
        }

        private static void VerifyChunk(SHA256 sha, byte[] buffer, int start, int size, string expected,
            string path, long offset)
        {
            string digest = BitConverter.ToString(sha.ComputeHash(buffer, start, size)).Replace("-", "");
            if (!String.Equals(digest, expected, StringComparison.OrdinalIgnoreCase))
                throw new IOException("SHA-256 mismatch in " + path + " at byte " + offset + ".");
        }

        private static long CheckRange(Range range, FileStream stream, long size, string[] hashes,
            int chunkBytes, SHA256 sha, byte[] buffer)
        {
            int first = range.FirstChunk;
            long offset = (long)first * chunkBytes;
            int chunkLength = ChunkLength(size, chunkBytes, first);
            int tailLength = range.CheckTail ? ChunkLength(size, chunkBytes, first + 1) : 0;
            int requested = chunkLength + tailLength;
            if (stream.Seek(offset, SeekOrigin.Begin) != offset)
                throw new IOException("Incorrect seek position for " + stream.Name + " at byte " + offset + ".");

            int received = 0;
            while (received < requested)
            {
                int count = stream.Read(buffer, received, requested - received);
                if (count == 0)
                    throw new EndOfStreamException(stream.Name + " ended at byte " + (offset + received) + ".");
                received += count;
            }
            VerifyChunk(sha, buffer, 0, chunkLength, hashes[first], stream.Name, offset);
            if (range.CheckTail)
            {
                VerifyChunk(sha, buffer, chunkLength, tailLength, hashes[first + 1], stream.Name,
                    offset + chunkLength);
                if (stream.ReadByte() != -1)
                    throw new IOException("Unexpected data past EOF in " + stream.Name + ".");
            }
            return received;
        }

        private static FileStream Open(string path, long expectedSize)
        {
            FileStream file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 4096,
                FileOptions.RandomAccess);
            try
            {
                if (file.Length != expectedSize)
                    throw new IOException("Incorrect length for " + path + ".");
                return file;
            }
            catch
            {
                file.Dispose();
                throw;
            }
        }

        // Match test_bulk.py --profile. Time just the reads, then check
        // each completed MiB against the independent fixture manifest.
        public static void Sequential(string path, long size, string[] hashes)
        {
            const int mib = 1 << 20;
            const int first = 4096 - 128;
            byte[] buffer = new byte[mib];
            using (SHA256 sha = SHA256.Create())
            using (FileStream stream = new FileStream(path, FileMode.Open, FileAccess.Read,
                FileShare.Read, 4096, FileOptions.SequentialScan))
            {
                if (stream.Length != size) throw new IOException("Unexpected file size.");
                foreach (int kib in new int[] {64, 128, 256, 512, 1024})
                {
                    int step = kib * 1024;
                    long start = (long)first * mib;
                    if (stream.Seek(start, SeekOrigin.Begin) != start) throw new IOException("Bad seek.");
                    Stopwatch clock = new Stopwatch();
                    for (int i = first; i < 4096; ++i)
                    {
                        clock.Start();
                        for (int pos = 0; pos < mib; pos += step)
                            if (stream.Read(buffer, pos, step) != step)
                                throw new EndOfStreamException("Short sequential read.");
                        clock.Stop();
                        VerifyChunk(sha, buffer, 0, mib, hashes[i], path, (long)i * mib);
                    }
                    Console.WriteLine("{0,4} KiB  {1,8:F2} ms  {2,8:F2} MiB/s  SHA256 OK",
                        kib, clock.Elapsed.TotalMilliseconds, 128 / clock.Elapsed.TotalSeconds);
                }
                int tail = checked((int)(size - (4096L * mib)));
                if (stream.Read(buffer, 0, mib) != tail || stream.ReadByte() != -1)
                    throw new IOException("Incorrect end of file.");
                VerifyChunk(sha, buffer, 0, tail, hashes[4096], path, 4096L * mib);
            }
        }

        public static void Mapped(string path, long size, string[] hashes)
        {
            const int mib = 1024 * 1024;
            if (IntPtr.Size != 8) throw new PlatformNotSupportedException("Use a 64-bit process.");
            int tail = checked((int)(size - (4096L * mib)));
            // One view crosses 4 GiB, the other starts beyond 4 GiB.
            // Keep both views alive after closing the stream and section.
            using (var file = Open(path, size))
            using (var map = MemoryMappedFile.CreateFromFile(file, null, 0, MemoryMappedFileAccess.Read,
                                                            HandleInheritability.None, true))
            using (var window = map.CreateViewAccessor(3968L * mib, 128L * mib + tail, MemoryMappedFileAccess.Read))
            using (var last = map.CreateViewAccessor(4096L * mib + 37, tail - 37, MemoryMappedFileAccess.Read))
            using (var sha = SHA256.Create())
            {
                map.Dispose();
                file.Dispose();
                byte[] buffer = new byte[mib];
                if (window.ReadArray(128L * mib, buffer, 0, 37) != 37 ||
                    last.ReadArray(0, buffer, 37, tail - 37) != tail - 37)
                    throw new EndOfStreamException("Short mapped tail.");
                VerifyChunk(sha, buffer, 0, tail, hashes[4096], path, 4096L * mib);
                for (int i = 0; i < 128; ++i)
                {
                    // Permute the 128 MiB window across all 64 data segments.
                    int chunk = (i * 53 + 127) % 128;
                    if (window.ReadArray((long)chunk * mib, buffer, 0, mib) != mib)
                        throw new EndOfStreamException("Short mapped chunk.");
                    VerifyChunk(sha, buffer, 0, mib, hashes[3968 + chunk], path, (3968L + chunk) * mib);
                }
                if (window.ReadArray(128L * mib, buffer, 0, tail + 1) != tail)
                    throw new IOException("Mapped view length mismatch.");
                VerifyChunk(sha, buffer, 0, tail, hashes[4096], path, 4096L * mib);
            }
        }

        public static ReadReport Run(string bulkPath, string sidecarPath, long bulkSize, long sidecarSize,
            string[] bulkHashes, string[] sidecarHashes, int chunkBytes, int workers, int rangesPerWorker,
            bool concurrent)
        {
            int threadCount = concurrent ? workers : 1;
            Range[] ranges = CreateRanges(bulkHashes.Length, sidecarHashes.Length, workers, rangesPerWorker);
            long[] lengths = new long[] { bulkSize, sidecarSize };
            string[][] hashes = new string[][] { bulkHashes, sidecarHashes };
            long[] verified = new long[threadCount];
            Exception[] failures = new Exception[threadCount];
            Thread[] threads = new Thread[threadCount];
            using (CountdownEvent ready = new CountdownEvent(threadCount))
            using (ManualResetEventSlim start = new ManualResetEventSlim(false))
            {
                for (int i = 0; i < threadCount; ++i)
                {
                    int index = i;
                    threads[i] = new Thread(() =>
                    {
                        ready.Signal();
                        start.Wait();
                        try
                        {
                            using (FileStream bulk = Open(bulkPath, bulkSize))
                            using (FileStream sidecar = Open(sidecarPath, sidecarSize))
                            using (SHA256 sha = SHA256.Create())
                            {
                                FileStream[] files = new FileStream[] { bulk, sidecar };
                                byte[] buffer = new byte[chunkBytes * 2];
                                int perThread = ranges.Length / threadCount;
                                int first = index * perThread;
                                for (int r = first; r < first + perThread; ++r)
                                {
                                    Range range = ranges[r];
                                    int file = range.FileIndex;
                                    verified[index] += CheckRange(range, files[file], lengths[file], hashes[file],
                                        chunkBytes, sha, buffer);
                                }
                            }
                        }
                        catch (Exception error)
                        {
                            failures[index] = error;
                        }
                    });
                    threads[i].IsBackground = true;
                    threads[i].Start();
                }
                ready.Wait();
                Stopwatch clock = Stopwatch.StartNew();
                start.Set();
                foreach (Thread thread in threads)
                    thread.Join();
                clock.Stop();

                long total = 0;
                for (int i = 0; i < threadCount; ++i)
                {
                    if (failures[i] != null)
                        throw new IOException("Reader " + (i + 1) + " failed.", failures[i]);
                    total += verified[i];
                }
                return new ReadReport
                {
                    Workers = threadCount,
                    Ranges = ranges.Length,
                    BoundaryRanges = workers,
                    VerifiedBytes = total,
                    ElapsedSeconds = clock.Elapsed.TotalSeconds
                };
            }
        }
    }
}
'@
}

if ($Phase -in 'Copy','Browse') {
    $lab = Get-Item -LiteralPath (Join-Path $env:ProgramFiles 'F2FSwinLab')
    if (!$lab.PSIsContainer -or ($lab.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Unexpected lab directory.'
    }
    $drive = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($lab.FullName))
    if ($drive.DriveType -ne [IO.DriveType]::Fixed -or $drive.DriveFormat -cne 'NTFS') {
        throw 'Use a local NTFS destination for the copy.'
    }
    $needed = $expectedSizes['bulk.bin'] + 256MB
    if ($CompareNtfs) { $needed += $expectedSizes['bulk.bin'] }
    if ($drive.AvailableFreeSpace -lt $needed) {
        throw 'Not enough free space for the bulk copy.'
    }

    function Test-BulkCopy([string]$SourcePath, [string]$Destination) {
        $result = [ordered]@{ Source = $SourcePath }
        Write-Host ('Copying {0:N0} bytes from {1} to NTFS.' -f $expectedSizes['bulk.bin'], $SourcePath)
        if ($Phase -eq 'Browse') {
            $samples = [F2FSwinTests.Bulk]::Browse($mount.Root, $sidecarPath, $SourcePath, $Destination)
            $copySeconds = $samples[0][0]
            foreach ($i in 1,2) {
                $values = $samples[$i]
                $count = $values.Length
                $metric = @('List', 'Open+4KiB')[$i - 1]
                $p95 = $values[[math]::Ceiling($count * 0.95) - 1]
                if ($PassThru) {
                    $result.Samples = $count
                    $result[@('ListP95ms','OpenP95ms')[$i - 1]] = [math]::Round($p95, 3)
                } else {
                    '{0} n={1} p50={2:F3} ms p95={3:F3} ms max={4:F3} ms' -f $metric, $count,
                        $values[[math]::Ceiling($count * 0.50) - 1], $p95, $values[-1]
                }
            }
            if ((Get-FileHash -LiteralPath $sidecarPath).Hash -ne $expected.files.'sidecar.bin'.sha256) {
                throw 'Sidecar SHA-256 mismatch.'
            }
        } else {
            $copy = [F2FSwinTests.Bulk]::Copy($SourcePath, $Destination)
            $wait = [Diagnostics.Stopwatch]::StartNew()
            while (!$copy.Wait(10000)) {
                Write-Host ('Copy in progress, {0:N0} seconds elapsed.' -f $wait.Elapsed.TotalSeconds)
            }
            $copySeconds = $copy.GetAwaiter().GetResult()
        }
        $length = [IO.FileInfo]::new($Destination).Length
        if ($length -ne $expectedSizes['bulk.bin']) { throw "Copied length mismatch ($length bytes)." }
        Write-Host ('Copy finished in {0:N2}s. Checking destination SHA-256.' -f $copySeconds)
        $hash = (Get-FileHash -LiteralPath $Destination).Hash.ToLowerInvariant()
        if ($hash -cne $expected.files.'bulk.bin'.sha256) { throw "Copied SHA-256 mismatch ($hash)." }

        $result.Bytes = $length
        $result.CopySeconds = [math]::Round($copySeconds, 3)
        $result.CopyMiBPerSecond = [math]::Round($length / (1MB * $copySeconds), 2)
        $result.Sha256 = $hash
        if ($PassThru) { return [pscustomobject]$result }
        [pscustomobject]$result | Format-List
        'PASS full NTFS copy, matching length and SHA-256'
    }

    $dst = Join-Path $lab.FullName ('bulk-' + [guid]::NewGuid().ToString('N'))
    $null = New-Item -ItemType Directory -Path $dst
    $target = Join-Path $dst 'bulk.bin'
    $control = Join-Path $dst 'ntfs-copy.bin'
    try {
        Test-BulkCopy $bulkPath $target
        if ($CompareNtfs) {
            # The source was just hashed and may be cached. This measures
            # another File.Copy on the same NTFS volume, including its writes.
            Test-BulkCopy $target $control
        }
    } finally {
        # File.Copy may preserve the read-only attribute on the NTFS copy.
        if ($CompareNtfs -and (Test-Path -LiteralPath $control)) { Remove-Item -LiteralPath $control -Force }
        if (Test-Path -LiteralPath $target) { Remove-Item -LiteralPath $target -Force }
        Remove-Item -LiteralPath $dst
    }
    return
}

if ($Phase -eq 'Ranges') {
    $samples = [F2FSwinTests.Bulk]::RangeScan($mount.Root, $sidecarPath, $bulkPath, $expectedSizes['bulk.bin'])
    if ((Get-FileHash -LiteralPath $sidecarPath).Hash -ne $expected.files.'sidecar.bin'.sha256) {
        throw 'Sidecar SHA-256 mismatch.'
    }
    [pscustomobject]@{
        ScanMs = [math]::Round($samples[0][0], 3)
        Probes = $samples[1].Length
        ListMaxMs = [math]::Round($samples[1][-1], 3)
        OpenMaxMs = [math]::Round($samples[2][-1], 3)
    }
    return
}
$bulkHashes = [string[]]$expected.files.'bulk.bin'.chunks
if ($Phase -eq 'Mapped') {
    [F2FSwinTests.Bulk]::Mapped($bulkPath, $expectedSizes['bulk.bin'], $bulkHashes)
    'PASS 128 MiB mapped after handle close, 4 GiB crossing, unaligned view and tail SHA-256.'
    return
}
if ($Phase -eq 'Sequential') {
    [F2FSwinTests.Bulk]::Sequential($bulkPath, $expectedSizes['bulk.bin'], $bulkHashes)
    'PASS 5 x 128 MiB, 4 GiB boundary, tail, EOF and write denial.'
    return
}
$sidecarHashes = [string[]]$expected.files.'sidecar.bin'.chunks
Write-Host 'Reading a fixed set of ranges in one thread.'
$serial = [F2FSwinTests.Bulk]::Run($bulkPath, $sidecarPath, $expectedSizes['bulk.bin'],
    $expectedSizes['sidecar.bin'], $bulkHashes, $sidecarHashes, $chunkBytes, $Workers, $ReadsPerWorker, $false)
Write-Host "Reading the same ranges in $Workers concurrent threads with separate handles."
$parallel = [F2FSwinTests.Bulk]::Run($bulkPath, $sidecarPath, $expectedSizes['bulk.bin'],
    $expectedSizes['sidecar.bin'], $bulkHashes, $sidecarHashes, $chunkBytes, $Workers, $ReadsPerWorker, $true)
if ($serial.VerifiedBytes -ne $parallel.VerifiedBytes -or $serial.Ranges -ne $parallel.Ranges) {
    throw 'Serial and parallel runs verified different workloads.'
}
@($serial,$parallel) | Select-Object Workers,Ranges,BoundaryRanges,VerifiedBytes,
    @{Name='Seconds'; Expression={[math]::Round($_.ElapsedSeconds, 3)}},
    @{Name='MiB/s'; Expression={[math]::Round($_.MiBPerSecond, 2)}} | Format-Table -AutoSize
'PASS all reads matched across both files, the 4 GiB boundary and EOF'
