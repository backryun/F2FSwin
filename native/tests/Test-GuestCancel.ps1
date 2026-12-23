# SPDX-License-Identifier: GPL-3.0-only
# Exercise synchronous reads or full allocation scans on the disposable fixtures.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [string]$BulkManifest,
    [switch]$Cached,
    [switch]$Ranges,
    [switch]$Extents,
    [switch]$CountOnly,
    [ValidateRange(1,32)][int]$Attempts = 12,
    [ValidateRange(1,15)][int]$ReadTimeoutSeconds = 5,
    [ValidateRange(2,60)][int]$TrialSeconds = 20
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
if ($Cached -and ($BulkManifest -or $Ranges -or $Extents -or $CountOnly)) {
    throw 'Use -Cached on the sample disk without an allocation query.'
}
if (($Ranges -and $Extents) -or ($CountOnly -and ($Ranges -or $Extents))) {
    throw 'Select one allocation query per trial.'
}
if (($Ranges -or $Extents -or $CountOnly) -and !$BulkManifest) { throw 'Use -BulkManifest for allocation scans.' }
if ($BulkManifest) {
    $manifest = Get-Content -LiteralPath $BulkManifest -Raw -Encoding UTF8 | ConvertFrom-Json
    if (($Extents -or $CountOnly) -and $manifest.partition_sha256 -cne
        '6f6c78308bff4754f868ef3586b121c315c56ca04ba3cd89fc27a27bac98ee0e') {
        throw 'The physical layout trial requires the pinned --scattered bulk image.'
    }
    $file = $manifest.files.'bulk.bin'
    $length = 1MB
    $size = 4GB + 12345L
    $offset = 4GB - $length
    $expected = $file.chunks[4095]
    if ($manifest.chunk_bytes -ne $length -or $file.size -ne $size -or
        $file.chunks.Count -ne 4097 -or $expected -cnotmatch '^[a-f0-9]{64}$') {
        throw 'Unexpected bulk manifest.'
    }
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Bulk
    $label = 'F2FS-BULK'
    $path = $mount.Root + 'bulk.bin'
} else {
    $mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
    $label = 'F2FS-RO'
    $path = $mount.Root + 'folder\large.bin'
    $length = $size = 13MB
    $offset = 0
    $expected = '327ebca47b0cb611ada6dfcbcae6d404a8f42045c105bee023bb412e589eb291'
}
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne $label -or !$mount.PartitionReadOnly) {
    throw 'Expected a read-only F2FS test volume.'
}
if (-not ('F2FSwinTests.GuestCancelProbe' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class GuestCancelProbe
    {
        private const int ErrorOperationAborted = 995;
        private const int ErrorNotFound = 1168;
        private const uint ThreadTerminateAccess = 1;

        [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string name, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool GetFileSizeEx(SafeFileHandle file, out long size);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool SetFilePointerEx(SafeFileHandle file, long offset, out long position, uint origin);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool ReadFile(SafeFileHandle file, [Out] byte[] buffer,
            uint length, out uint bytes, IntPtr overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, long[] input, uint inSize,
            [Out] byte[] output, uint size, out uint used, IntPtr overlapped);
        [DllImport("kernel32.dll")]
        private static extern uint GetCurrentThreadId();
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern SafeWaitHandle OpenThread(uint access, bool inherit, uint threadId);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool CancelSynchronousIo(SafeWaitHandle thread);

        private sealed class ReadAttempt
        {
            public volatile bool Ready;
            public volatile bool StartRead;
            public volatile bool EnteringRead;
            public volatile bool ReadReturned;
            public volatile bool ControllerFinished;
            public uint ThreadId;
            public Exception Failure;
            public uint BytesRead;
            public int ReadError;
            public bool CancellationAccepted;
            public int NoPendingIoCalls;
        }

        public sealed class Report
        {
            public int RequestedReads { get; internal set; }
            public int IssuedReads { get; internal set; }
            public int CompletedReads { get; internal set; }
            public int AbortedReads { get; internal set; }
            public int AbortedAfterAcceptedCancel { get; internal set; }
            public int AcceptedCancels { get; internal set; }
            public int CancelCallsWithNoPendingIo { get; internal set; }
            public int ReadsFinishedBeforeCancelCall { get; internal set; }
            public int UnstartedReads { get { return RequestedReads - IssuedReads; } }
            public string BeforeSha256 { get; internal set; }
            public string AfterSha256 { get; internal set; }
            public long TrialMilliseconds { get; internal set; }
        }

        private static int RemainingMilliseconds(Stopwatch clock, int limit)
        {
            return (int)Math.Max(0, limit - clock.ElapsedMilliseconds);
        }

        private static void Reader(string path, long expectedSize, long offset, byte[] buffer, ReadAttempt attempt, uint code)
        {
            try
            {
                const uint GenericRead = 0x80000000;
                const uint FileShareRead = 1;
                const uint OpenExisting = 3;
                using (SafeFileHandle file = CreateFileW(path, GenericRead, FileShareRead,
                    IntPtr.Zero, OpenExisting, 0, IntPtr.Zero))
                {
                    if (file.IsInvalid)
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "Opening the sample failed.");

                    long size;
                    if (!GetFileSizeEx(file, out size))
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "Getting the sample size failed.");
                    if (size != expectedSize || offset < 0 || offset > size - buffer.Length)
                        throw new IOException("Unexpected sample size " + size + ".");
                    long position;
                    if (!SetFilePointerEx(file, offset, out position, 0) || position != offset)
                        throw new IOException("Cannot seek to cancellation range.");

                    attempt.ThreadId = GetCurrentThreadId();
                    attempt.Ready = true;
                    SpinWait startup = new SpinWait();
                    while (!attempt.StartRead && !attempt.ControllerFinished)
                        startup.SpinOnce();
                    if (attempt.ControllerFinished)
                        return;

                    uint bytes;
                    long[] input = { 0, long.MaxValue };
                    attempt.EnteringRead = true;
                    bool read = code != 0 ?
                        DeviceIoControl(file, code, input, code == 0x940cf ? 16u : 8u,
                                        buffer, (uint)buffer.Length, out bytes, IntPtr.Zero) :
                        ReadFile(file, buffer, (uint)buffer.Length, out bytes, IntPtr.Zero);
                    attempt.ReadError = read ? 0 : Marshal.GetLastWin32Error();
                    attempt.BytesRead = bytes;
                    attempt.ReadReturned = true;

                    // Hold the handle open until the controller stops calling CancelSynchronousIo.
                    // This keeps file cleanup outside the interval being tested.
                    while (!attempt.ControllerFinished)
                        Thread.Sleep(1);
                }
            }
            catch (Exception error)
            {
                attempt.Failure = error;
            }
            finally
            {
                attempt.ReadReturned = true;
            }
        }

        private static ReadAttempt ReadOnce(string path, long size, long offset, byte[] buffer, bool cancel,
                                            int timeoutMilliseconds, uint code)
        {
            ReadAttempt attempt = new ReadAttempt();
            Thread worker = new Thread(() => Reader(path, size, offset, buffer, attempt, code));
            worker.IsBackground = true;
            Stopwatch clock = Stopwatch.StartNew();
            worker.Start();
            try
            {
                while (!attempt.Ready && !attempt.ReadReturned && RemainingMilliseconds(clock, timeoutMilliseconds) > 0)
                    worker.Join(1);
                if (!attempt.Ready && !attempt.ReadReturned)
                    throw new TimeoutException("Timed out preparing the sample read.");
                if (attempt.Ready)
                {
                    if (cancel)
                    {
                        using (SafeWaitHandle thread = OpenThread(ThreadTerminateAccess, false, attempt.ThreadId))
                        {
                            if (thread.IsInvalid)
                                throw new Win32Exception(Marshal.GetLastWin32Error(), "Opening the reader thread failed.");
                            attempt.StartRead = true;
                            // The worker may still be sleeping in its startup spin.
                            // Start the short retry window just before the I/O call.
                            while (!attempt.EnteringRead && !attempt.ReadReturned &&
                                   RemainingMilliseconds(clock, timeoutMilliseconds) > 0)
                                Thread.Yield();
                            if (code != 0) Thread.Sleep(10);
                            long start = clock.ElapsedMilliseconds;
                            SpinWait retry = new SpinWait();
                            while (!attempt.ReadReturned && RemainingMilliseconds(clock, timeoutMilliseconds) > 0)
                            {
                                if (CancelSynchronousIo(thread))
                                {
                                    attempt.CancellationAccepted = true;
                                    break;
                                }

                                int error = Marshal.GetLastWin32Error();
                                if (error != ErrorNotFound)
                                    throw new Win32Exception(error, "CancelSynchronousIo failed.");
                                ++attempt.NoPendingIoCalls;
                                // SpinOnce eventually sleeps for a timer tick, which
                                // can outlast the entire read on a fast disk.
                                if (clock.ElapsedMilliseconds - start < 25)
                                    Thread.SpinWait(256);
                                else
                                    retry.SpinOnce();
                            }
                        }
                    }
                    else
                    {
                        attempt.StartRead = true;
                    }

                    while (!attempt.ReadReturned && RemainingMilliseconds(clock, timeoutMilliseconds) > 0)
                        worker.Join(1);
                    if (!attempt.ReadReturned)
                        throw new TimeoutException("Timed out waiting for synchronous I/O to finish.");
                }
            }
            finally
            {
                attempt.ControllerFinished = true;
            }

            if (!worker.Join(RemainingMilliseconds(clock, timeoutMilliseconds)))
                throw new TimeoutException("Timed out closing the sample handle.");
            if (attempt.Failure != null)
                throw new IOException("Reader failed.", attempt.Failure);
            return attempt;
        }

        private static string CheckRead(ReadAttempt attempt, byte[] buffer, string expected)
        {
            if (attempt.ReadError != 0)
                throw new Win32Exception(attempt.ReadError, "I/O failed with Win32 " + attempt.ReadError + ".");
            if (attempt.BytesRead != buffer.Length)
                throw new IOException("Unexpected result length of " + attempt.BytesRead + " bytes.");
            using (SHA256 sha = SHA256.Create())
            {
                string digest = BitConverter.ToString(sha.ComputeHash(buffer)).Replace("-", "").ToLowerInvariant();
                if (!String.Equals(digest, expected, StringComparison.OrdinalIgnoreCase))
                    throw new IOException("Sample SHA-256 mismatch: " + digest);
                return digest;
            }
        }

        public static Report Run(string path, long size, long offset, int length, string expected, int attempts,
                                 int timeout, int trial, bool ranges, bool extents, bool countOnly, bool cached)
        {
            uint code = countOnly ? 0x9042bu : extents ? 0x90073u : ranges ? 0x940cfu : 0u;
            if (countOnly)
            {
                offset = 0;
                length = 4;
                using (SHA256 sha = SHA256.Create())
                    expected = BitConverter.ToString(sha.ComputeHash(BitConverter.GetBytes(32758))).Replace("-", "");
            }
            if (extents)
            {
                // Header and 32,758 on-disk runs, including the partial EOF block.
                offset = 0;
                length = 16 + 32758 * 16;
                expected = "aeb85a1bd33469406120ea913ab47e1b21eadc820a5ad6f891b27fc365ab6330";
            }
            if (ranges)
            {
                offset = 0;
                length = 16;
                byte[] dense = new byte[16];
                Buffer.BlockCopy(BitConverter.GetBytes(size), 0, dense, 8, 8);
                using (SHA256 sha = SHA256.Create())
                    expected = BitConverter.ToString(sha.ComputeHash(dense)).Replace("-", "");
            }
            byte[] buffer = new byte[length];
            Report report = new Report();
            report.RequestedReads = attempts;
            report.BeforeSha256 = CheckRead(ReadOnce(path, size, offset, buffer, false, timeout, code), buffer, expected);
            // The full sample read bypasses Cc. Choose a different 128 KiB
            // window for each cancellation and check any completed copy
            // against the full, independently verified sample.
            byte[] target = cached ? new byte[128 * 1024] : buffer;
            Stopwatch clock = Stopwatch.StartNew();
            for (int i = 0; i < attempts && RemainingMilliseconds(clock, trial) > 0; ++i)
            {
                // An attempt already started can use the rest of its own timeout.
                if (code != 0 || cached) Array.Clear(target, 0, target.Length);
                int pos = cached ? (i * 37 % (buffer.Length / target.Length)) * target.Length : 0;
                ReadAttempt read = ReadOnce(path, size, offset + pos, target, true, timeout, code);
                ++report.IssuedReads;
                if (read.CancellationAccepted)
                    ++report.AcceptedCancels;
                else if (read.NoPendingIoCalls == 0)
                    ++report.ReadsFinishedBeforeCancelCall;
                report.CancelCallsWithNoPendingIo += read.NoPendingIoCalls;
                if (read.ReadError == ErrorOperationAborted)
                {
                    if ((countOnly || cached) && read.BytesRead != 0)
                        throw new IOException("Cancelled request returned partial data.");
                    ++report.AbortedReads;
                    if (read.CancellationAccepted)
                        ++report.AbortedAfterAcceptedCancel;
                }
                else
                {
                    string digest = expected;
                    if (cached)
                        using (SHA256 sha = SHA256.Create())
                            digest = BitConverter.ToString(sha.ComputeHash(buffer, pos, target.Length)).Replace("-", "");
                    CheckRead(read, target, digest);
                    ++report.CompletedReads;
                }
            }
            report.TrialMilliseconds = clock.ElapsedMilliseconds;
            if (code != 0) Array.Clear(buffer, 0, buffer.Length);
            report.AfterSha256 = CheckRead(ReadOnce(path, size, offset, buffer, false, timeout, code), buffer, expected);
            return report;
        }
    }
}
'@
}
$operation = if ($Ranges) { 'FSCTL_QUERY_ALLOCATED_RANGES' }
             elseif ($Extents) { 'FSCTL_GET_RETRIEVAL_POINTERS' }
             elseif ($CountOnly) { 'FSCTL_GET_RETRIEVAL_POINTER_COUNT' }
             elseif ($Cached) { 'ReadFile (128 KiB buffered)' }
             else { 'ReadFile' }
"Cancellation trial on $path with $operation"
$report = [F2FSwinTests.GuestCancelProbe]::Run(
    $path, $size, $offset, $length, $expected, $Attempts, $ReadTimeoutSeconds * 1000, $TrialSeconds * 1000,
    [bool]$Ranges, [bool]$Extents, [bool]$CountOnly, [bool]$Cached)
$report | Format-List
if ($report.AbortedAfterAcceptedCancel -eq 0) {
    throw "INCONCLUSIVE: no $operation returned ERROR_OPERATION_ABORTED after an accepted cancel request."
}
"PASS cancellation observed in $operation, with matching result SHA-256 before and after"
