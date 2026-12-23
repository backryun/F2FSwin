# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding(DefaultParameterSetName='Links')]
param(
    [Parameter(Mandatory)][guid]$VMId,
    [string]$Letter = 'T',
    [Parameter(ParameterSetName='Modern')][switch]$Modern,
    [Parameter(ParameterSetName='Combined')][switch]$Combined,
    [Parameter(ParameterSetName='Sample')][switch]$Sample,
    [Parameter(ParameterSetName='Links')][switch]$WaitForRemoval
)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mode = if ($Modern) { @{} } elseif ($Combined) { @{ Combined = $true } }
        elseif ($Sample) { @{ Sample = $true } } else { @{ Links = $true } }
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter @mode
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS') { throw 'Wrong volume.' }
if (!('F2FSwinTests.Locks' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests {
    public static class Locks {
        const uint NoWait = 1, Exclusive = 2, Async = 0x40000000;
        const int LockViolation = 33, NotLocked = 158, Pending = 997, Cancelled = 995;
        [StructLayout(LayoutKind.Sequential)]
        struct Op {
            public IntPtr Status, Info;
            public long Offset;
            public IntPtr Event;
        }
        [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr security,
                                                 uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool LockFileEx(SafeFileHandle file, uint flags, uint reserved, uint low, uint high, IntPtr op);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool UnlockFileEx(SafeFileHandle file, uint reserved, uint low, uint high, IntPtr op);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool SetFilePointerEx(SafeFileHandle file, long offset, out long position, uint origin);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool ReadFile(SafeFileHandle file, [Out] byte[] data, uint size, out uint count, IntPtr op);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool GetOverlappedResult(SafeFileHandle file, IntPtr op, out uint count, bool wait);
        [DllImport("kernel32.dll", SetLastError=true)]
        static extern bool CancelIoEx(SafeFileHandle file, IntPtr op);

        static SafeFileHandle Open(string path, uint flags = 0) {
            SafeFileHandle h = CreateFile(path, 0x80000000, 7, IntPtr.Zero, 3, flags, IntPtr.Zero);
            if (h.IsInvalid) throw new Win32Exception();
            return h;
        }
        static void Expect(bool success, int expected, string what) {
            int code = success ? 0 : Marshal.GetLastWin32Error();
            if (code != expected) throw new IOException(what + ": Win32 " + code + ", expected " + expected);
        }
        static IntPtr Request(long offset, IntPtr signal) {
            IntPtr op = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(Op)));
            Marshal.StructureToPtr(new Op { Offset = offset, Event = signal }, op, false);
            return op;
        }
        static void Change(SafeFileHandle h, long offset, uint bytes, uint flags, int error = 0) {
            IntPtr op = Request(offset, IntPtr.Zero);
            try {
                if (flags == 0) Expect(UnlockFileEx(h, 0, bytes, 0, op), error, "unlock");
                else Expect(LockFileEx(h, flags, 0, bytes, 0, op), error, "lock");
            } finally { Marshal.FreeHGlobal(op); }
        }
        static byte Read(SafeFileHandle h, long offset, uint bytes, int error = 0) {
            long pos;
            if (!SetFilePointerEx(h, offset, out pos, 0) || pos != offset) throw new IOException("Seek failed.");
            byte[] data = new byte[bytes];
            uint used;
            Expect(ReadFile(h, data, bytes, out used, IntPtr.Zero), error, "read at " + offset);
            if (error == 0 && used != bytes) throw new IOException("Short read.");
            return data[0];
        }
        public static void Check(string path, string alias, long offset, uint bytes) {
            using (var a = Open(path))
            using (var b = Open(alias)) {
                byte expected = Read(a, offset, bytes);
                Change(a, offset, 1, NoWait | Exclusive);
                if (Read(a, offset, bytes) != expected) throw new IOException("Owner data changed.");
                Read(b, offset, bytes, LockViolation);
                Read(b, offset - 1, 2, LockViolation);
                Read(b, offset - 1, 1);
                Read(b, offset + 1, 1);
                Change(b, offset, 1, NoWait, LockViolation);
                Change(b, offset, 1, NoWait | Exclusive, LockViolation);
                Change(b, offset, 1, 0, NotLocked);
                Read(b, offset, 1, LockViolation);
                Change(a, offset, 1, 0);
                Change(a, offset, 3, NoWait);
                Change(b, offset, 2, NoWait);
                Read(b, offset, 2);
                Change(a, offset, 3, 0);
                Change(a, offset, 2, NoWait | Exclusive, LockViolation);
                Change(b, offset, 2, 0);
                Change(a, offset, 1, NoWait | Exclusive);
                a.Dispose();
                if (Read(b, offset, bytes) != expected) throw new IOException("Cleanup failed.");
                Change(b, 1L << 36, 4, NoWait | Exclusive);
                Change(b, 1L << 36, 4, 0);
            }
        }
        public static void Mapped(string path, string alias) {
            using (var owner = Open(path))
            using (var reader = File.OpenRead(alias)) {
                Change(owner, 0, 14, NoWait | Exclusive);
                using (var map = MemoryMappedFile.CreateFromFile(reader, null, 0, MemoryMappedFileAccess.Read,
                           HandleInheritability.None, true))
                using (var view = map.CreateViewAccessor(0, 14, MemoryMappedFileAccess.Read)) {
                    if (view.ReadByte(0) != 70 || view.ReadByte(13) != 10) throw new IOException("Mapped data.");
                }
                Read(reader.SafeFileHandle, 0, 1, LockViolation);
                Change(owner, 0, 14, 0);
            }
        }
        public static void Child(string path, string alias) {
            using (var owner = Open(path)) {
                Change(owner, 0, 7, NoWait | Exclusive);
                // A second process uses the other hard link and its own handle.
                string probe = "$ErrorActionPreference='Stop'; $file=[IO.File]::OpenRead('" +
                    alias.Replace("'", "''") + "'); try { $null=$file.ReadByte(); exit 2 } catch {" +
                    "if (($_.Exception.GetBaseException().HResult -band 65535) -ne 33) {exit 3}" +
                    "} finally { $file.Dispose() }; exit 0";
                string arg = Convert.ToBase64String(System.Text.Encoding.Unicode.GetBytes(probe));
                var start = new System.Diagnostics.ProcessStartInfo(
                    Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe"),
                    "-NoProfile -NonInteractive -EncodedCommand " + arg);
                start.UseShellExecute = false;
                start.CreateNoWindow = true;
                using (var child = System.Diagnostics.Process.Start(start)) {
                    if (!child.WaitForExit(15000) || child.ExitCode != 0)
                        throw new IOException("Second process did not observe the lock.");
                }
            }
        }
        public static void Waiter(string path, string alias, string action) {
            using (var owner = Open(path))
            using (var waiter = Open(alias, Async))
            using (var signal = new ManualResetEvent(false)) {
                Change(owner, 0, 7, NoWait | Exclusive);
                IntPtr op = Request(0, signal.SafeWaitHandle.DangerousGetHandle());
                bool pending = false;
                try {
                    Expect(LockFileEx(waiter, Exclusive, 0, 7, 0, op), Pending, "queue");
                    pending = true;
                    if (signal.WaitOne(20)) throw new IOException("Conflict granted prematurely.");
                    switch (action) {
                        case "cancel": Expect(CancelIoEx(waiter, op), 0, "cancel"); break;
                        case "close": owner.Dispose(); break;
                        case "unlock": Change(owner, 0, 7, 0); break;
                        case "remove": Console.WriteLine("READY: pending lock, detach the links copy"); break;
                    }
                    if (!signal.WaitOne(action == "remove" ? 60000 : 5000))
                        throw new TimeoutException("Pending lock did not complete.");
                    uint count;
                    bool ok = GetOverlappedResult(waiter, op, out count, false);
                    int error = ok ? 0 : Marshal.GetLastWin32Error();
                    pending = false;
                    if (action == "remove") {
                        if (ok) throw new IOException("Removal granted a waiting lock.");
                        Console.WriteLine("Removal completed waiter with Win32 " + error);
                    } else if (action == "cancel") {
                        if (error != Cancelled) throw new IOException("Cancel status " + error);
                        Change(owner, 0, 7, 0);
                    } else {
                        if (!ok) throw new Win32Exception(error);
                        using (var other = Open(path)) Read(other, 0, 1, LockViolation);
                    }
                } finally {
                    if (pending) {
                        CancelIoEx(waiter, op);
                        owner.Dispose();
                        uint ignored;
                        GetOverlappedResult(waiter, op, out ignored, true);
                    }
                    Marshal.FreeHGlobal(op);
                }
            }
        }
    }
}
'@
}
$root = $mount.Root
if ($Modern) {
    [F2FSwinTests.Locks]::Check($root+'sparse.bin', $root+'sparse.bin', 5GB, 12)
    'PASS byte-range locks beyond 4 GiB on a sparse file.'
} elseif ($Sample) {
    [F2FSwinTests.Locks]::Check($root+'folder\large.bin', $root+'folder\large.bin', 1MB, 128KB)
    'PASS byte-range locks on private reads.'
} elseif ($Combined) {
    [F2FSwinTests.Locks]::Check($root+'zstd.cmp', $root+'zstd.cmp', 16383, 4096)
    'PASS byte-range locks across verified compressed blocks.'
} elseif ($WaitForRemoval) {
    [F2FSwinTests.Locks]::Waiter($root+'data.bin', $root+'alias.bin', 'remove')
    'PASS waiting lock released after disk removal.'
} else {
    foreach ($other in 'data.bin','alias.bin','sub\hard.bin','rel','data.bin::$DATA') {
        [F2FSwinTests.Locks]::Check($root+'data.bin', $root+$other, 2, 7)
    }
    'PASS shared and exclusive ranges, partial overlap, owner reads, cleanup, links and past EOF.'
    [F2FSwinTests.Locks]::Mapped($root+'data.bin', $root+'alias.bin')
    'PASS read-only mapped view and normal read conflict.'
    [F2FSwinTests.Locks]::Child($root+'data.bin', $root+'alias.bin')
    'PASS lock conflict from a separate process.'
    foreach ($action in 'unlock','close','cancel') {
        [F2FSwinTests.Locks]::Waiter($root+'data.bin', $root+'alias.bin', $action)
        "PASS queued lock and $action."
    }
}
