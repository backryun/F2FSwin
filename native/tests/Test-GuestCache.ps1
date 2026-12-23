# SPDX-License-Identifier: GPL-3.0-only
# Compare a first pass and an immediate repeat on the same open or view.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [Parameter(Mandatory)][string]$Manifest,
    [string]$Letter = 'T',
    [ValidateSet('Both','Mapped','Read','Edges')][string]$Mode = 'Both',
    [ValidateRange(1,5)][int]$Rounds = 1
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$disk = Get-Content -LiteralPath $Manifest -Raw -Encoding UTF8 | ConvertFrom-Json
$file = $disk.files.'bulk.bin'
if ($disk.partition_sha256 -cne '6f6c78308bff4754f868ef3586b121c315c56ca04ba3cd89fc27a27bac98ee0e' -or
    $disk.chunk_bytes -ne 1MB -or $file.size -ne 4GB + 12345 -or $file.chunks.Count -ne 4097 -or
    @($file.chunks -cnotmatch '^[0-9a-f]{64}$').Count) {
    throw 'Use the manifest of the pinned --scattered image.'
}
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Bulk
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-BULK') {
    throw 'Unexpected volume.'
}
if (!('F2FSwinTests.CacheProbe' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Security.Cryptography;

namespace F2FSwinTests {
    public static class CacheProbe {
        const int MiB = 1048576, Step = 128 * 1024;

        [StructLayout(LayoutKind.Sequential)]
        struct Counters {
            public uint Size, PageFaultCount;
            public UIntPtr PeakWorkingSet, WorkingSet, PeakPaged, Paged,
                           PeakNonpaged, Nonpaged, Pagefile, PeakPagefile;
        }
        [DllImport("psapi.dll", SetLastError=true)]
        static extern bool GetProcessMemoryInfo(IntPtr process, out Counters data, uint size);

        static uint Faults() {
            Counters data;
            if (!GetProcessMemoryInfo(new IntPtr(-1), out data, (uint)Marshal.SizeOf(typeof(Counters))))
                throw new Win32Exception();
            return data.PageFaultCount;
        }

        static void Verify(byte[] buf, int count, string[] hashes, int first) {
            using (var sha = SHA256.Create()) {
                for (int i = 0; i < count; ++i) {
                    string hash = BitConverter.ToString(sha.ComputeHash(buf, i * MiB, MiB)).Replace("-", "");
                    if (!String.Equals(hash, hashes[first + i], StringComparison.OrdinalIgnoreCase))
                        throw new IOException("Mismatch at MiB " + (first + i));
                }
            }
        }

        // Time only copies into a pre-touched buffer. Process fault counts
        // include soft faults. Do not use them as physical I/O counts.
        static void Pass(FileStream stream, IntPtr address, byte[] buf, long[] ticks,
                         int first, string[] hashes, string label) {
            if (stream != null) stream.Position = (long)first * MiB;
            long elapsed = 0;
            uint faults = Faults();
            for (int i = 0; i < ticks.Length; ++i) {
                int pos = i * Step;
                long start = Stopwatch.GetTimestamp();
                if (stream != null) {
                    if (stream.Read(buf, pos, Step) != Step) throw new EndOfStreamException();
                } else {
                    Marshal.Copy(IntPtr.Add(address, pos), buf, pos, Step);
                }
                ticks[i] = Stopwatch.GetTimestamp() - start;
                elapsed += ticks[i];
            }
            faults = unchecked(Faults() - faults);
            Verify(buf, buf.Length / MiB, hashes, first);
            Array.Sort(ticks);
            Console.WriteLine("{0,-20} {1,10:F1} {2,10:F1} {3,9}",
                label, (double)buf.Length / MiB * Stopwatch.Frequency / elapsed,
                ticks[(ticks.Length * 95 + 99) / 100 - 1] * 1e6 / Stopwatch.Frequency, faults);
        }

        static FileStream Open(string path) {
            var file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read,
                                      1, FileOptions.RandomAccess);
            if (file.Length == 4096L * MiB + 12345) return file;
            file.Dispose();
            throw new IOException("Unexpected bulk file length.");
        }

        static void Pair(string path, int first, string[] hashes, byte[] buf, long[] ticks,
                         bool mapped, string layout) {
            using (var file = Open(path)) {
                if (!mapped) {
                    Pass(file, IntPtr.Zero, buf, ticks, first, hashes, layout + " read first");
                    Pass(file, IntPtr.Zero, buf, ticks, first, hashes, layout + " read again");
                    return;
                }
                using (var section = MemoryMappedFile.CreateFromFile(file, null, 0,
                           MemoryMappedFileAccess.Read, HandleInheritability.None, true))
                using (var view = section.CreateViewAccessor((long)first * MiB, buf.Length,
                                                            MemoryMappedFileAccess.Read)) {
                    // Exercise paging reads on a cleaned file object.
                    section.Dispose();
                    file.Dispose();
                    if (view.PointerOffset != 0) throw new IOException("Unaligned view.");
                    var handle = view.SafeMemoryMappedViewHandle;
                    IntPtr ptr = handle.DangerousGetHandle();
                    Pass(null, ptr, buf, ticks, first, hashes, layout + " map first");
                    Pass(null, ptr, buf, ticks, first, hashes, layout + " map again");
                    GC.KeepAlive(view);
                }
            }
        }

        static void Edges(string path, string[] hashes) {
            const int tail = 12345, request = 65537;
            long start = 4095L * MiB;
            byte[] buf = new byte[MiB + tail + request];
            // Leave three bytes below 4 GiB for a single unaligned read
            // that crosses the boundary and ends in a short transfer.
            using (var second = Open(path)) {
                using (var first = Open(path)) {
                    first.Position = start;
                    second.Position = start + MiB - 3;
                    int pos = 0;
                    while (pos < MiB - 3) {
                        int n = Math.Min(request, MiB - 3 - pos);
                        if (first.Read(buf, pos, n) != n) throw new EndOfStreamException();
                        pos += n;
                    }
                    if (second.Read(buf, pos, request) != tail + 3 ||
                        second.Position != second.Length || second.Read(buf, 0, 1) != 0)
                        throw new IOException("Wrong length or position at EOF.");
                    Verify(buf, 1, hashes, 4095);
                    using (var sha = SHA256.Create()) {
                        string hash = BitConverter.ToString(sha.ComputeHash(buf, MiB, tail)).Replace("-", "");
                        if (!String.Equals(hash, hashes[4096], StringComparison.OrdinalIgnoreCase))
                            throw new IOException("Wrong tail above 4 GiB.");
                    }
                }
                // The handle that populated the first MiB has been cleaned.
                second.Position = start;
                for (int pos = 0; pos < MiB; pos += Step)
                    if (second.Read(buf, pos, Step) != Step) throw new EndOfStreamException();
                Verify(buf, 1, hashes, 4095);
                if (second.Read(buf, 0, Step) != tail || second.Position != second.Length)
                    throw new IOException("Short tail after closing first handle.");
                for (int i = 0; i < tail; ++i)
                    if (buf[i] != buf[MiB + i]) throw new IOException("Tail changed.");
            }
            Console.WriteLine("PASS two opens, cleanup, unaligned 4 GiB crossing, EOF and tail hashes.");
        }

        public static void Run(string path, string[] hashes, string mode, int rounds) {
            if (IntPtr.Size != 8) throw new PlatformNotSupportedException("Use x64 PowerShell.");
            if (mode == "Edges") {
                for (int r = 0; r < rounds; ++r) Edges(path, hashes);
                return;
            }
            byte[] buf = new byte[128 * MiB];
            long[] ticks = new long[buf.Length / Step];
            for (int i = 0; i < buf.Length; i += 4096) buf[i] = 1;
            Faults();
            for (int r = 1; r <= rounds; ++r) {
                Console.WriteLine("Round {0} (128 KiB)        MiB/s     p95 us    faults", r);
                foreach (bool mapped in new[] {true, false}) {
                    if ((mapped && mode == "Read") || (!mapped && mode == "Mapped")) continue;
                    Pair(path, 512, hashes, buf, ticks, mapped, "linear");
                    Pair(path, 3968, hashes, buf, ticks, mapped, "split");
                }
            }
        }
    }
}
'@
}
[F2FSwinTests.CacheProbe]::Run($mount.Root + 'bulk.bin', [string[]]$file.chunks, $Mode, $Rounds)
if ($Mode -ne 'Edges') { 'PASS first and repeat passes, all MiB digests, read-only volume and write denial.' }
