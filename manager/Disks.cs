// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwin
{
    enum Access { None, Read, Write }

    sealed class Partition
    {
        public int Disk, Number;
        public long Length;
        public string Letters = "", Uuid = "", Label = "";
        public string Device { get { return @"\\?\GLOBALROOT\Device\Harddisk" + Disk + @"\Partition" + Number; } }
        public override string ToString()
        {
            return Text.Get("Disk " + Disk + " partition " + Number, "디스크 " + Disk + " 파티션 " + Number) +
                (Letters.Length == 0 ? "" : " (" + Letters + ")");
        }
    }

    // Finds F2FS partitions by their superblock, whichever file system has
    // them mounted, and dismounts them. Never writes to a disk.
    static class Disks
    {
        const uint Read = 0x80000000, Layout = 0x70050, DeviceNumber = 0x2D1080, Lock = 0x90018, DismountVolume = 0x90020,
            IsDirty = 0x90078;

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFileW(string path, uint access, uint share, IntPtr security,
            uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        public static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, int inSize,
            [Out] byte[] output, int size, out uint used, IntPtr overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool SetFilePointerEx(SafeFileHandle file, long distance, IntPtr position, uint method);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool ReadFile(SafeFileHandle file, byte[] data, int size, out int read, IntPtr overlapped);
        [DllImport("kernel32.dll")]
        static extern uint GetLogicalDrives();
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool GetVolumeInformationByHandleW(SafeFileHandle file, IntPtr label, int labelSize, IntPtr serial,
            IntPtr component, out uint flags, StringBuilder name, int nameSize);

        public static SafeFileHandle Open(string path, uint access)
        {
            const uint shareAll = 7, existing = 3, backup = 0x02000000;
            return CreateFileW(path, access, shareAll, IntPtr.Zero, existing, backup, IntPtr.Zero);
        }

        // Reads whole 4 KiB sectors. Returns null without F2FS.
        static Partition Look(SafeFileHandle disk, long start)
        {
            var data = new byte[Superblock.Bytes];
            int read;
            if (!SetFilePointerEx(disk, start, IntPtr.Zero, 0) || !ReadFile(disk, data, data.Length, out read, IntPtr.Zero) ||
                read != data.Length) return null;
            int at = Superblock.Find(data);
            return at < 0 ? null : new Partition { Uuid = Superblock.Uuid(data, at), Label = Superblock.Label(data, at) };
        }

        public static List<Partition> Find()
        {
            var found = new List<Partition>();
            for (int number = 0; number < 64; ++number)
                using (SafeFileHandle disk = Open(@"\\.\PhysicalDrive" + number, Read))
                {
                    if (disk.IsInvalid) continue;
                    var layout = new byte[48 + 144 * 128]; // DRIVE_LAYOUT_INFORMATION_EX
                    uint used;
                    if (!DeviceIoControl(disk, Layout, IntPtr.Zero, 0, layout, layout.Length, out used, IntPtr.Zero)) continue;
                    int count = Math.Min(BitConverter.ToInt32(layout, 4), 128);
                    for (int i = 0; i < count && 48 + 144 * (i + 1) <= used; ++i)
                    {
                        int at = 48 + 144 * i; // PARTITION_INFORMATION_EX
                        long start = BitConverter.ToInt64(layout, at + 8), length = BitConverter.ToInt64(layout, at + 16);
                        Partition partition = length < Superblock.Bytes ? null : Look(disk, start);
                        if (partition == null) continue;
                        partition.Disk = number;
                        partition.Number = BitConverter.ToInt32(layout, at + 24);
                        partition.Length = length;
                        found.Add(partition);
                    }
                }
            if (found.Count != 0) FindLetters(found);
            return found;
        }

        static void FindLetters(List<Partition> partitions)
        {
            uint drives = GetLogicalDrives();
            for (int i = 0; i < 26; ++i)
            {
                if ((drives & 1u << i) == 0) continue;
                string letter = (char)('A' + i) + ":";
                using (SafeFileHandle volume = Open(@"\\.\" + letter, 0))
                {
                    var data = new byte[12]; // STORAGE_DEVICE_NUMBER
                    uint used;
                    if (volume.IsInvalid ||
                        !DeviceIoControl(volume, DeviceNumber, IntPtr.Zero, 0, data, 12, out used, IntPtr.Zero) ||
                        BitConverter.ToInt32(data, 0) != 7) continue; // FILE_DEVICE_DISK
                    foreach (Partition partition in partitions)
                        if (partition.Disk == BitConverter.ToInt32(data, 4) && partition.Number == BitConverter.ToInt32(data, 8))
                            partition.Letters += (partition.Letters.Length == 0 ? "" : ", ") + letter;
                }
            }
        }

        // Only a volume without open files can be locked, so nothing is lost.
        // Explorer closes its own handles when it hears of the attempt.
        public static bool Dismount(Partition partition, int tries)
        {
            const int accessDenied = 5;
            Privilege.Enable("SeManageVolumePrivilege");
            using (SafeFileHandle volume = Open(partition.Device, Read))
            {
                if (volume.IsInvalid) return Marshal.GetLastWin32Error() == 2; // Unplugged by now
                uint used;
                while (!DeviceIoControl(volume, Lock, IntPtr.Zero, 0, null, 0, out used, IntPtr.Zero))
                {
                    if (Marshal.GetLastWin32Error() != accessDenied) throw new Win32Exception();
                    if (--tries <= 0) return false;
                    Thread.Sleep(100);
                }
                if (!DeviceIoControl(volume, DismountVolume, IntPtr.Zero, 0, null, 0, out used, IntPtr.Zero)) throw new Win32Exception();
                return true;
            }
        }

        // Whether Linux left something behind that belongs into the volume.
        public static bool NeedsRecovery(Partition partition)
        {
            using (SafeFileHandle volume = Open(partition.Device, Read))
            {
                var data = new byte[4];
                uint used;
                return !volume.IsInvalid && DeviceIoControl(volume, IsDirty, IntPtr.Zero, 0, data, 4, out used, IntPtr.Zero) &&
                    (data[0] & 1) != 0;
            }
        }

        // Opening the root makes Windows look for a file system again.
        public static void Touch(Partition partition)
        {
            using (Open(partition.Device + @"\", 0)) { }
        }

        // The same, and tells what the driver allows.
        public static Access Mount(Partition partition)
        {
            const uint readOnlyVolume = 0x80000;
            using (SafeFileHandle root = Open(partition.Device + @"\", 0))
            {
                uint flags;
                var name = new StringBuilder(32);
                if (root.IsInvalid || !GetVolumeInformationByHandleW(root, IntPtr.Zero, 0, IntPtr.Zero, IntPtr.Zero,
                    out flags, name, name.Capacity) || name.ToString() != "F2FS") return Access.None;
                return (flags & readOnlyVolume) != 0 ? Access.Read : Access.Write;
            }
        }
    }
}
