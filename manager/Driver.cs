// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

namespace F2FSwin
{
    // The driver service and the control device in native/fsd.h.
    static class Driver
    {
        const string Name = "F2FSwin";
        const uint SystemStart = 1, Disabled = 4, Keep = 0xFFFFFFFF, Delete = 0x10000;
        const uint Query = 0x82000, Pause = 0x82004, Resume = 0x82008;

        [StructLayout(LayoutKind.Sequential)]
        struct Status { public uint Type, State, Accepted, Win32Exit, Exit, Checkpoint, Hint; }
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr OpenSCManagerW(string machine, string database, uint access);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr OpenServiceW(IntPtr manager, string name, uint access);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr CreateServiceW(IntPtr manager, string name, string display, uint access, uint type,
            uint start, uint error, string path, string group, IntPtr tag, string depends, string user, string password);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool ChangeServiceConfigW(IntPtr service, uint type, uint start, uint error, string path,
            string group, IntPtr tag, string depends, string user, string password, string display);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool QueryServiceConfigW(IntPtr service, IntPtr data, int size, out int needed);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool QueryServiceStatus(IntPtr service, out Status status);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool StartServiceW(IntPtr service, int count, IntPtr arguments);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool DeleteService(IntPtr service);
        [DllImport("advapi32.dll")]
        static extern bool CloseServiceHandle(IntPtr handle);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool MoveFileExW(string from, string to, uint flags);

        public static string Image
        {
            get { return Path.Combine(Environment.SystemDirectory, @"drivers\f2fswin.sys"); }
        }

        // Runs the action with the service, or with IntPtr.Zero if there is none.
        static T With<T>(uint access, Func<IntPtr, IntPtr, T> action)
        {
            IntPtr manager = OpenSCManagerW(null, null, 0x3); // Connect and create
            if (manager == IntPtr.Zero) throw new Win32Exception();
            IntPtr service = IntPtr.Zero;
            try
            {
                service = OpenServiceW(manager, Name, access);
                if (service == IntPtr.Zero && Marshal.GetLastWin32Error() != 1060) throw new Win32Exception();
                return action(manager, service);
            }
            finally
            {
                if (service != IntPtr.Zero) CloseServiceHandle(service);
                CloseServiceHandle(manager);
            }
        }

        public static bool Running
        {
            get
            {
                return With(0x4, (manager, service) =>
                {
                    Status status;
                    return service != IntPtr.Zero && QueryServiceStatus(service, out status) && status.State == 4;
                });
            }
        }

        // Registered and allowed to start with Windows. Null without a service.
        public static bool? Enabled
        {
            get
            {
                return With<bool?>(0x1, (manager, service) =>
                {
                    if (service == IntPtr.Zero) return null;
                    IntPtr data = Marshal.AllocHGlobal(8192);
                    try
                    {
                        int needed;
                        if (!QueryServiceConfigW(service, data, 8192, out needed)) throw new Win32Exception();
                        return Marshal.ReadInt32(data, 4) != Disabled;
                    }
                    finally { Marshal.FreeHGlobal(data); }
                });
            }
        }

        static byte[] Embedded()
        {
            using (Stream stream = Assembly.GetExecutingAssembly().GetManifestResourceStream("f2fswin.sys"))
            using (var copy = new MemoryStream())
            {
                stream.CopyTo(copy);
                return copy.ToArray();
            }
        }

        // The file on the disk is the driver inside this program.
        public static bool Current
        {
            get
            {
                if (!File.Exists(Image)) return false;
                using (var sha = SHA256.Create())
                    return sha.ComputeHash(File.ReadAllBytes(Image)).SequenceEqual(sha.ComputeHash(Embedded()));
            }
        }

        // Windows keeps a loaded driver open, but lets it be renamed.
        static void Discard()
        {
            if (!File.Exists(Image)) return;
            if (!Running)
            {
                File.Delete(Image);
                return;
            }
            string old = Image + "." + Guid.NewGuid().ToString("N").Substring(0, 8) + ".old";
            File.Move(Image, old);
            if (!MoveFileExW(old, null, 4)) throw new Win32Exception(); // Delete on the next start.
        }

        // An update replaced the file, but Windows still runs the older driver.
        // It forgets this key when it really restarts, not at a fast startup.
        const string Replaced = @"SOFTWARE\F2FSwin\Replaced";
        public static bool Outdated
        {
            get { using (RegistryKey key = Registry.LocalMachine.OpenSubKey(Replaced)) return key != null; }
        }

        // Returns false if an older version stays loaded until the next start.
        public static bool Install()
        {
            bool loaded = Running, same = Current;
            if (!same)
            {
                Discard();
                using (var file = new FileStream(Image, FileMode.CreateNew, FileAccess.Write))
                {
                    byte[] data = Embedded();
                    file.Write(data, 0, data.Length);
                    file.Flush(true);
                }
            }
            const string path = @"\SystemRoot\System32\drivers\f2fswin.sys";
            With(0x2, (manager, service) =>
            {
                if (service != IntPtr.Zero)
                {
                    if (!ChangeServiceConfigW(service, 2, SystemStart, 1, path, "File System", IntPtr.Zero, null, null, null, Name))
                        throw new Win32Exception();
                    return true;
                }
                IntPtr created = CreateServiceW(manager, Name, Name, 0x2, 2, SystemStart, 1, path,
                    "File System", IntPtr.Zero, null, null, null);
                if (created == IntPtr.Zero) throw new Win32Exception();
                CloseServiceHandle(created);
                return true;
            });
            Log.Write("driver installed, replaced=" + !same + " loaded=" + loaded);
            if (loaded && !same)
                Registry.LocalMachine.CreateSubKey(Replaced, RegistryKeyPermissionCheck.Default, RegistryOptions.Volatile).Dispose();
            // Also when setup already replaced the file and runs again.
            if (loaded && Outdated) return false;
            TurnOn();
            return true;
        }

        static void SetStart(uint start)
        {
            With(0x2, (manager, service) =>
            {
                if (service == IntPtr.Zero) throw new Win32Exception(1060);
                if (!ChangeServiceConfigW(service, Keep, start, Keep, null, null, IntPtr.Zero, null, null, null, null))
                    throw new Win32Exception();
                return true;
            });
        }

        public struct Control
        {
            public uint Paused, Volumes;
            public bool Writes; // After an update, an older driver can still be loaded.
        }

        static Control Send(uint code)
        {
            Privilege.Enable("SeLoadDriverPrivilege");
            using (SafeFileHandle device = Disks.Open(@"\\?\GLOBALROOT\FileSystem\F2FSwinControl", 0))
            {
                if (device.IsInvalid) throw new Win32Exception();
                var data = new byte[16];
                uint used;
                if (!Disks.DeviceIoControl(device, code, IntPtr.Zero, 0, data, data.Length, out used, IntPtr.Zero)) throw new Win32Exception();
                if (used < 12 || BitConverter.ToUInt32(data, 0) != 1) throw new IOException("Unknown driver interface.");
                return new Control
                {
                    Paused = BitConverter.ToUInt32(data, 4), Volumes = BitConverter.ToUInt32(data, 8),
                    Writes = used >= 16 && (BitConverter.ToUInt32(data, 12) & 1) != 0
                };
            }
        }

        public static Control State { get { return Send(Query); } }

        public static void TurnOn()
        {
            SetStart(SystemStart);
            if (Running) Send(Resume);
            else
                With(0x10, (manager, service) =>
                {
                    if (!StartServiceW(service, 0, IntPtr.Zero) && Marshal.GetLastWin32Error() != 1056) throw new Win32Exception();
                    return true;
                });
            // Windows gave these volumes to another file system meanwhile.
            foreach (Partition partition in Disks.Find())
            {
                Disks.Dismount(partition, 5);
                Disks.Touch(partition);
            }
            Log.Write("driver on");
        }

        // Returns the partitions that are still in use. The driver stays on then.
        public static List<Partition> TurnOff()
        {
            var busy = new List<Partition>();
            if (Running)
            {
                Send(Pause);
                foreach (Partition partition in Disks.Find())
                    if (!Disks.Dismount(partition, 30)) busy.Add(partition);
                // The last file can close a moment after its volume went away.
                for (int i = 0; i < 20 && busy.Count == 0 && State.Volumes != 0; ++i) Thread.Sleep(100);
                if (busy.Count != 0 || State.Volumes != 0)
                {
                    Send(Resume);
                    foreach (Partition partition in Disks.Find()) Disks.Touch(partition);
                    Log.Write("driver busy: " + String.Join(", ", busy));
                    if (busy.Count == 0) throw new IOException("A volume is still mounted.");
                    return busy;
                }
            }
            SetStart(Disabled);
            Log.Write("driver off");
            return busy;
        }

        // A loaded driver stays until the next start.
        public static void Remove()
        {
            Discard();
            Writing.Forget();
            With(Delete, (manager, service) =>
            {
                if (service != IntPtr.Zero && !DeleteService(service)) throw new Win32Exception();
                return true;
            });
            Log.Write("driver removed");
        }
    }
}
