# SPDX-License-Identifier: GPL-3.0-only
# Pause and resume the driver through its control device, with the --sample
# disk mounted. A paused driver keeps serving mounted volumes and refuses new
# ones, so Windows then finds no file system on the disk.
[CmdletBinding()]
param([Parameter(Mandatory)][guid]$VMId, [string]$Letter = 'T', [ValidateRange(1,1000)][int]$Rounds = 20)
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
$mount = & "$PSScriptRoot\Test-GuestMount.ps1" -VMId $VMId -Letter $Letter -Sample
if (!$mount.PartitionReadOnly -or $mount.FileSystem -cne 'F2FS' -or $mount.Label -cne 'F2FS-RO') {
    throw 'Expected the disposable read-only sample volume.'
}
if (!('F2FSwinTests.Pause' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public static class Pause
    {
        private const uint Query = 0x82000, Hold = 0x82004, Resume = 0x82008;
        private const int InvalidFunction = 1, InvalidParameter = 87, BufferTooSmall = 122, UnrecognizedVolume = 1005, PrivilegeNotHeld = 1314;
        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        private struct Privilege { public int Count; public long Luid; public int Attributes; }
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFileW(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint inSize,
            [Out] uint[] output, uint size, out uint used, IntPtr overlapped);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern uint GetFileAttributesW(string path);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool OpenProcessToken(IntPtr process, uint access, out SafeFileHandle token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool LookupPrivilegeValueW(string system, string name, out long luid);
        [DllImport("advapi32.dll", SetLastError = true)]
        private static extern bool AdjustTokenPrivileges(SafeFileHandle token, bool disableAll, ref Privilege state,
            uint length, IntPtr previous, IntPtr returned);

        private static void Check(bool condition, string what)
        {
            if (!condition) throw new IOException(what + ", last error " + Marshal.GetLastWin32Error());
        }

        private static void Allow(string name, bool on)
        {
            SafeFileHandle token;
            Check(OpenProcessToken(Process.GetCurrentProcess().Handle, 0x28, out token), "Token");
            using (token)
            {
                var state = new Privilege { Count = 1, Attributes = on ? 2 : 0 };
                Check(LookupPrivilegeValueW(null, name, out state.Luid) &&
                    AdjustTokenPrivileges(token, false, ref state, 0, IntPtr.Zero, IntPtr.Zero) &&
                    Marshal.GetLastWin32Error() == 0, name);
            }
        }

        private static SafeFileHandle Open(string path, uint access)
        {
            return CreateFileW(path, access, 7, IntPtr.Zero, 3, 0, IntPtr.Zero);
        }

        private static SafeFileHandle Control() { return Open(@"\\?\GLOBALROOT\FileSystem\F2FSwinControl", 0); }

        private static uint[] Send(uint code, uint paused)
        {
            using (SafeFileHandle device = Control())
            {
                Check(!device.IsInvalid, "Control device");
                var state = new uint[3];
                uint used;
                Check(DeviceIoControl(device, code, IntPtr.Zero, 0, state, 12, out used, IntPtr.Zero) && used == 12, "Request");
                Check(state[0] == 1 && state[1] == paused, "Unexpected state " + String.Join(" ", state));
                return state;
            }
        }

        // An attempt to mount counts until it fails. Windows may just be
        // looking at a damaged disk of another test.
        private static void Settle(uint paused, uint volumes, string what)
        {
            uint now = 0;
            for (int i = 0; i < 100; ++i)
            {
                now = Send(Query, paused)[2];
                if (now == volumes) return;
                Thread.Sleep(50);
            }
            Check(false, what + ", " + now + " instead of " + volumes);
        }

        private static void Dismount(string volume)
        {
            using (SafeFileHandle handle = Open(volume, 0x80000000))
            {
                Check(!handle.IsInvalid, "Volume");
                uint used;
                bool locked = false;
                for (int i = 0; i < 100 && !locked; ++i)
                {
                    locked = DeviceIoControl(handle, 0x00090018, IntPtr.Zero, 0, null, 0, out used, IntPtr.Zero);
                    if (!locked) Thread.Sleep(50);
                }
                Check(locked, "Lock");
                Check(DeviceIoControl(handle, 0x00090020, IntPtr.Zero, 0, null, 0, out used, IntPtr.Zero), "Dismount");
            }
        }

        private static string Digest(string root)
        {
            using (var sha = SHA256.Create())
            {
                foreach (string path in Directory.GetFiles(root, "*", SearchOption.AllDirectories).OrderBy(p => p, StringComparer.Ordinal))
                {
                    byte[] data = File.ReadAllBytes(path);
                    sha.TransformBlock(data, 0, data.Length, null, 0);
                }
                sha.TransformFinalBlock(new byte[0], 0, 0);
                return BitConverter.ToString(sha.Hash);
            }
        }

        public static void Run(string root, int rounds)
        {
            string volume = @"\\.\" + root.Substring(0, 2), digest = Digest(root);
            Allow("SeLoadDriverPrivilege", false);
            using (SafeFileHandle refused = Control())
                Check(refused.IsInvalid && Marshal.GetLastWin32Error() == PrivilegeNotHeld, "Opened without the privilege");
            Allow("SeLoadDriverPrivilege", true);
            Allow("SeManageVolumePrivilege", true);
            uint before = Send(Query, 0)[2];
            Check(before != 0, "No mounted volume");
            using (SafeFileHandle device = Control())
            {
                uint used;
                Check(!DeviceIoControl(device, Hold, IntPtr.Zero, 0, new uint[2], 8, out used, IntPtr.Zero) &&
                    Marshal.GetLastWin32Error() == BufferTooSmall, "Short buffer");
                // Older programs do not know the last number.
                var state = new uint[4];
                Check(DeviceIoControl(device, Query, IntPtr.Zero, 0, state, 15, out used, IntPtr.Zero) && used == 12 &&
                    state[0] == 1 && state[3] == 0, "Short answer");
                Check(DeviceIoControl(device, Query, IntPtr.Zero, 0, state, 16, out used, IntPtr.Zero) && used == 16 &&
                    state[0] == 1 && state[3] == 1, "Features");
                Check(!DeviceIoControl(device, 0x8200C, IntPtr.Zero, 0, new uint[3], 12, out used, IntPtr.Zero) &&
                    Marshal.GetLastWin32Error() == InvalidFunction, "Unknown request");
            }
            Send(Query, 0);
            try
            {
                for (int i = 0; i < rounds; ++i)
                {
                    uint mounted = Send(Hold, 1)[2];
                    if (i == 0) Check(Digest(root) == digest, "A paused driver has to keep serving mounted volumes");
                    Dismount(volume);
                    // It is the other error while another program has the
                    // volume device open.
                    Check(GetFileAttributesW(root) == UInt32.MaxValue, "Mounted while paused");
                    int error = Marshal.GetLastWin32Error();
                    Check(error == UnrecognizedVolume || error == InvalidParameter, "Unexpected error");
                    Settle(1, mounted - 1, "The volume still counts");
                    Send(Resume, 0);
                    Dismount(volume); // Take it away from the raw file system.
                    Check(GetFileAttributesW(root) != UInt32.MaxValue, "Not mounted after resuming");
                    Settle(0, mounted, "Wrong count after resuming");
                }
            }
            finally { Send(Resume, 0); }
            Check(Digest(root) == digest, "Other contents after resuming");
        }
    }
}
'@
}
[F2FSwinTests.Pause]::Run($mount.Root, $Rounds)
"PASS control device, and $Rounds rounds of pausing, dismounting and resuming."
