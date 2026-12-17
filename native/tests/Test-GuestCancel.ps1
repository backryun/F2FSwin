# SPDX-License-Identifier: GPL-3.0-only
# Exercise the driver with canceled single-request reads of the dedicated sample fixture.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [ValidateRange(1,32)][int]$Attempts = 12,
    [ValidateRange(1,15)][int]$ReadTimeoutSeconds = 5,
    [ValidateRange(2,60)][int]$TrialSeconds = 20
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
if ($mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-RO' -or !$mount.PartitionReadOnly) {
    throw 'Expected the read-only F2FS sample volume.'
}
$path = $mount.Root + 'folder\large.bin'
$length = 13MB
$expected = '327ebca47b0cb611ada6dfcbcae6d404a8f42045c105bee023bb412e589eb291'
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
        private static extern bool ReadFile(SafeFileHandle file, [Out] byte[] buffer,
            uint length, out uint bytes, IntPtr overlapped);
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

        private static void Reader(string path, byte[] buffer, ReadAttempt attempt)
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
                    if (size != buffer.Length)
                        throw new IOException("Unexpected sample size " + size + ".");

                    attempt.ThreadId = GetCurrentThreadId();
                    attempt.Ready = true;
                    SpinWait startup = new SpinWait();
                    while (!attempt.StartRead && !attempt.ControllerFinished)
                        startup.SpinOnce();
                    if (attempt.ControllerFinished)
                        return;

                    uint bytes;
                    attempt.EnteringRead = true;
                    bool read = ReadFile(file, buffer, (uint)buffer.Length, out bytes, IntPtr.Zero);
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

        private static ReadAttempt ReadOnce(string path, byte[] buffer, bool cancel, int timeoutMilliseconds)
        {
            ReadAttempt attempt = new ReadAttempt();
            Thread worker = new Thread(() => Reader(path, buffer, attempt));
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
                            // Start the short retry window just before ReadFile.
                            while (!attempt.EnteringRead && !attempt.ReadReturned &&
                                   RemainingMilliseconds(clock, timeoutMilliseconds) > 0)
                                Thread.Yield();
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
                        throw new TimeoutException("Timed out waiting for ReadFile to finish.");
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
                throw new Win32Exception(attempt.ReadError, "ReadFile failed with Win32 " + attempt.ReadError + ".");
            if (attempt.BytesRead != buffer.Length)
                throw new IOException("Short read of " + attempt.BytesRead + " bytes.");
            using (SHA256 sha = SHA256.Create())
            {
                string digest = BitConverter.ToString(sha.ComputeHash(buffer)).Replace("-", "").ToLowerInvariant();
                if (!String.Equals(digest, expected, StringComparison.OrdinalIgnoreCase))
                    throw new IOException("Sample SHA-256 mismatch: " + digest);
                return digest;
            }
        }

        public static Report Run(string path, int length, string expected, int attempts, int timeout, int trial)
        {
            byte[] buffer = new byte[length];
            Report report = new Report();
            report.RequestedReads = attempts;
            report.BeforeSha256 = CheckRead(ReadOnce(path, buffer, false, timeout), buffer, expected);
            Stopwatch clock = Stopwatch.StartNew();
            for (int i = 0; i < attempts && RemainingMilliseconds(clock, trial) > 0; ++i)
            {
                // An attempt already started can use the rest of its own timeout.
                ReadAttempt read = ReadOnce(path, buffer, true, timeout);
                ++report.IssuedReads;
                if (read.CancellationAccepted)
                    ++report.AcceptedCancels;
                else if (read.NoPendingIoCalls == 0)
                    ++report.ReadsFinishedBeforeCancelCall;
                report.CancelCallsWithNoPendingIo += read.NoPendingIoCalls;
                if (read.ReadError == ErrorOperationAborted)
                {
                    ++report.AbortedReads;
                    if (read.CancellationAccepted)
                        ++report.AbortedAfterAcceptedCancel;
                }
                else
                {
                    CheckRead(read, buffer, expected);
                    ++report.CompletedReads;
                }
            }
            report.TrialMilliseconds = clock.ElapsedMilliseconds;
            report.AfterSha256 = CheckRead(ReadOnce(path, buffer, false, timeout), buffer, expected);
            return report;
        }
    }
}
'@
}
"Cancellation trial on $path with a $length-byte ReadFile request"
$report = [F2FSwinTests.GuestCancelProbe]::Run(
    $path, $length, $expected, $Attempts, $ReadTimeoutSeconds * 1000, $TrialSeconds * 1000)
$report | Format-List
if ($report.AbortedAfterAcceptedCancel -eq 0) {
    throw 'INCONCLUSIVE: no ReadFile returned ERROR_OPERATION_ABORTED after an accepted cancel request.'
}
'PASS cancellation observed in ReadFile, with matching sample SHA-256 before and after'
