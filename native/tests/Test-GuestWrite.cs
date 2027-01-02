// SPDX-License-Identifier: GPL-3.0-only
// C# 5, for the compiler of Windows PowerShell. See Test-GuestWrite.ps1.
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests {
public static class Writes {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool MoveFileExW(string from, string to, uint flags);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr security,
                                             uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool GetVolumeInformationW(string root, StringBuilder label, int size, out uint serial,
                                             out uint component, out uint flags, StringBuilder name, int nameSize);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetVolumeLabelW(string root, string label);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool FlushFileBuffers(SafeFileHandle handle);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool GetDiskFreeSpaceW(string root, out uint sectors, out uint bytes, out uint free, out uint total);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool CreateHardLinkW(string name, string file, IntPtr security);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    [return: MarshalAs(UnmanagedType.I1)]
    static extern bool CreateSymbolicLinkW(string name, string target, uint flags);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool GetFileInformationByHandle(SafeFileHandle handle, [Out] uint[] information);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern IntPtr FindFirstFileNameW(string file, uint flags, ref uint size, StringBuilder name);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool FindNextFileNameW(IntPtr find, ref uint size, StringBuilder name);
    [DllImport("kernel32.dll")]
    static extern bool FindClose(IntPtr find);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool ReadFile(SafeFileHandle file, IntPtr buffer, int size, IntPtr read, IntPtr overlapped);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool WriteFile(SafeFileHandle file, IntPtr buffer, int size, IntPtr written, IntPtr overlapped);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool CancelIoEx(SafeFileHandle file, IntPtr overlapped);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr VirtualAlloc(IntPtr address, IntPtr size, uint type, uint protect);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool VirtualFree(IntPtr address, IntPtr size, uint type);

    [DllImport("ntdll.dll")]
    static extern int NtSetEaFile(SafeFileHandle file, long[] status, byte[] data, int size);
    [DllImport("ntdll.dll")]
    static extern int NtQueryEaFile(SafeFileHandle file, long[] status, [Out] byte[] data, int size, bool single,
                                    byte[] list, int listSize, IntPtr index, bool restart);
    [StructLayout(LayoutKind.Sequential)]
    struct ObjectAttributes { public int Size; public IntPtr Root, Name; public uint Flags; public IntPtr Security, Quality; }
    [DllImport("ntdll.dll")]
    static extern int NtCreateFile(out SafeFileHandle file, uint access, ref ObjectAttributes attributes, long[] status, IntPtr size,
                                   uint flags, uint share, uint disposition, uint options, byte[] list, int listSize);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool CreateDirectoryExW(string template, string path, IntPtr security);

    static string step = "";
    static Stopwatch clock = Stopwatch.StartNew();
    static void Begin(string name) { step = name; }
    static void Done() { Console.WriteLine("PASS {0,6:F1}s {1}", clock.Elapsed.TotalSeconds, step); }
    static void Is(bool ok, string what) { if (!ok) throw new Exception(step + ": " + what); }

    // The Win32 error of a call that must fail.
    static int Fails(Action action) {
        try { action(); }
        catch (Exception e) {
            Win32Exception w = e as Win32Exception;
            return w != null ? w.NativeErrorCode : Marshal.GetHRForException(e) & 0xFFFF;
        }
        throw new Exception(step + ": succeeded, but should fail");
    }
    static void Move(string from, string to, bool replace) {
        if (!MoveFileExW(from, to, replace ? 1u : 0u)) throw new Win32Exception();
    }
    static byte[] Data(int seed, int length) {
        byte[] data = new byte[length];
        new Random(seed).NextBytes(data);
        return data;
    }
    static void Same(string path, byte[] expected) {
        byte[] data = File.ReadAllBytes(path);
        Is(data.Length == expected.Length, path + " has " + data.Length + " bytes, not " + expected.Length);
        for (int i = 0; i < data.Length; ++i) Is(data[i] == expected[i], path + " differs at " + i);
    }
    static string Hash(string path) {
        using (SHA256 sha = SHA256.Create())
        using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            return BitConverter.ToString(sha.ComputeHash(f)).Replace("-", "");
    }

    // Everything below a folder: kind, size, time, hash.
    static void Link(string file, string name) {
        if (!CreateHardLinkW(name, file, IntPtr.Zero)) throw new Win32Exception();
    }
    static void Point(string name, string target, bool folder) {
        if (!CreateSymbolicLinkW(name, target, folder ? 1u : 0u)) throw new Win32Exception();
    }
    static uint Links(string path) {
        uint[] information = new uint[13];
        using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            Is(GetFileInformationByHandle(f.SafeFileHandle, information), "information " + Marshal.GetLastWin32Error());
        return information[10];
    }
    static string[] LinkNames(string path) {
        List<string> names = new List<string>();
        StringBuilder name = new StringBuilder(1000);
        uint size = 1000;
        IntPtr find = FindFirstFileNameW(path, 0, ref size, name);
        Is(find != new IntPtr(-1), "first name " + Marshal.GetLastWin32Error());
        do { names.Add(name.ToString()); size = 1000; } while (FindNextFileNameW(find, ref size, name));
        Is(Marshal.GetLastWin32Error() == 38, "next name " + Marshal.GetLastWin32Error());
        FindClose(find);
        return names.OrderBy(n => n, StringComparer.Ordinal).ToArray();
    }
    static SortedDictionary<string, string> Tree(string top) {
        SortedDictionary<string, string> result = new SortedDictionary<string, string>(StringComparer.Ordinal);
        foreach (FileSystemInfo item in new DirectoryInfo(top).EnumerateFileSystemInfos("*", SearchOption.AllDirectories)) {
            FileInfo file = item as FileInfo;
            string text = file == null ? "folder" : file.Length + " " + file.LastWriteTimeUtc.Ticks + " " +
                (item.Attributes & FileAttributes.ReadOnly) + " " + Hash(file.FullName);
            if (item.Name.StartsWith("ea")) text += " " + Attributes(item.FullName);
            result.Add(item.FullName.Substring(top.Length).TrimStart('\\'), text);
        }
        return result;
    }

    public static void Compare(string root, string work) {
        Begin("files from before");
        SortedDictionary<string, string> now = Tree(root + "test");
        string[] before = File.ReadAllLines(work + "\\tree.txt");
        Is(now.Count == before.Length, now.Count + " entries, not " + before.Length);
        foreach (string line in before) {
            string[] parts = line.Split('\t');
            string found;
            Is(now.TryGetValue(parts[0], out found), "missing " + parts[0]);
            Is(found == parts[1], parts[0] + ": " + found + " instead of " + parts[1]);
        }
        string label = File.ReadAllText(work + "\\label.txt");
        Is(Label(root) == label, "the volume is called " + Label(root) + " instead of " + label);
        Done();
    }

    static string Label(string root) {
        uint serial, component, flags;
        StringBuilder label = new StringBuilder(64), name = new StringBuilder(64);
        Is(GetVolumeInformationW(root, label, 64, out serial, out component, out flags, name, 64), "volume information");
        return label.ToString();
    }

    // Names and values one after the other. An empty value deletes.
    static byte[] List(object[] all) {
        MemoryStream s = new MemoryStream();
        for (int i = 0; i < all.Length; i += 2) {
            byte[] name = Encoding.ASCII.GetBytes((string)all[i]), value = (byte[])all[i + 1];
            int bytes = 9 + name.Length + value.Length, step = (bytes + 3) & ~3;
            bool more = i + 2 < all.Length;
            s.Write(BitConverter.GetBytes(more ? step : 0), 0, 4);
            s.WriteByte(0);
            s.WriteByte((byte)name.Length);
            s.Write(BitConverter.GetBytes((ushort)value.Length), 0, 2);
            s.Write(name, 0, name.Length);
            s.WriteByte(0);
            s.Write(value, 0, value.Length);
            s.Write(new byte[4], 0, more ? step - bytes : 0);
        }
        return s.ToArray();
    }
    static int SetEa(string path, params object[] all) {
        byte[] list = List(all);
        using (SafeFileHandle h = CreateFileW(path, 0x10, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
            if (h.IsInvalid) throw new Win32Exception();
            return NtSetEaFile(h, new long[2], list, list.Length);
        }
    }
    static string Short(string name, byte[] data, int start, int count) {
        using (SHA256 sha = SHA256.Create())
            return name.ToUpperInvariant() + "=" + count + ":" + BitConverter.ToString(sha.ComputeHash(data, start, count), 0, 4) + ";";
    }
    static string Attributes(string path) {
        byte[] data = new byte[65536];
        using (SafeFileHandle h = CreateFileW(path, 8, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero)) {
            if (h.IsInvalid) throw new Win32Exception();
            int status = NtQueryEaFile(h, new long[2], data, data.Length, false, null, 0, IntPtr.Zero, true);
            if (status == unchecked((int)0xC0000052)) return ""; // None.
            Is(status == 0, "attributes of " + path + ": " + status.ToString("X"));
        }
        string text = "";
        for (int at = 0, next = 1; next != 0; at += next) {
            int name = data[at + 5];
            next = BitConverter.ToInt32(data, at);
            text += Short(Encoding.ASCII.GetString(data, at + 8, name), data, at + 9 + name, BitConverter.ToUInt16(data, at + 6));
        }
        return text;
    }

    static string Text(object[] all) {
        string result = "";
        for (int i = 0; i < all.Length; i += 2) result += Short((string)all[i], (byte[])all[i + 1], 0, ((byte[])all[i + 1]).Length);
        return result;
    }

    // What NtCreateFile returns. When it opens the file, the second half tells
    // how: 0 replaced it, 1 opened it, 2 made a new one, and 3 emptied it.
    static string Create(string path, uint disposition, uint options, params object[] all) {
        path = "\\??\\" + path;
        IntPtr text = Marshal.StringToHGlobalUni(path), name = Marshal.AllocHGlobal(2 * IntPtr.Size);
        try {
            Marshal.WriteInt32(name, path.Length * 0x20002);
            Marshal.WriteIntPtr(name, IntPtr.Size, text);
            ObjectAttributes attributes = new ObjectAttributes { Size = Marshal.SizeOf(typeof(ObjectAttributes)), Name = name, Flags = 0x40 };
            byte[] list = List(all);
            long[] result = new long[2];
            SafeFileHandle h;
            int status = NtCreateFile(out h, 0x100002, ref attributes, result, IntPtr.Zero, 0x80, 7, disposition, options | 0x20, list, list.Length);
            using (h) return status.ToString("X") + (status == 0 ? " " + result[1] : "");
        } finally {
            Marshal.FreeHGlobal(name);
            Marshal.FreeHGlobal(text);
        }
    }

    // A new file gets its attributes together with its name.
    static void NewAttributes(string t, bool ntfs) {
        Begin("attributes of new files" + (ntfs ? ", on NTFS" : ""));
        t += "ea new\\";
        Directory.CreateDirectory(t);
        object[] two = { "user.one", Data(1, 5), "USER.TWO", Data(2, 300) }, large = { "USER.LARGE", Data(3, 3500) };
        object[] some = { "USER.KEPT", Data(4, 9), "$KERNEL.X", Data(5, 5), "USER.EMPTY", new byte[0] }, kept = { "USER.KEPT", Data(4, 9) };
        const uint file = 0x40, folder = 1, through = 2, blind = 0x200;
        int number = 0;
        foreach (uint kind in new[] { file, folder, file | through }) {
            foreach (uint disposition in kind == folder ? new uint[] { 2, 3 } : new uint[] { 0, 2, 3, 5 }) {
                foreach (object[] all in new[] { two, large, some }) {
                    string path = t + "ea " + ++number, made = Create(path, disposition, kind, all);
                    Is(made == "0 2" && Attributes(path) == Text(all == some ? kept : all), made + ", new " + Attributes(path));
                    Is(Create(path, 1, kind, "A:B", Data(6, 6)) == "0 1" && Create(path, 3, kind, two) == "0 1", "open");
                    Is(Create(path, 2, kind, two) == "C0000035", "create again");
                    Is(Attributes(path) == Text(all == some ? kept : all), "an open changed attributes");
                }
            }
        }
        // Those of the old contents go with them.
        string old = t + "ea old";
        File.WriteAllText(old, "old contents");
        Is(SetEa(old, "USER.OLD", Data(7, 7)) == 0, "set");
        string before = Attributes(old);
        Is(Create(old, 4, file | blind, two) == "C0000022" && Create(t + "ea blind", 2, file | blind, two) == "C0000022", "a blind program");
        Is(!File.Exists(t + "ea blind"), "a refused file is there");
        if (!ntfs) {
            // Copies try again without attributes after this status.
            foreach (object[] all in new[] { new object[] { "FOO", Data(1, 1) }, new object[] { "USER.A", Data(1, 1), "$CI.X", Data(1, 1) },
                                             new object[] { "USER.A", Data(1, 1), "USER.B", new byte[40000] }, new object[] { "A:B", Data(1, 1) } }) {
                Is(Create(t + "ea bad", 2, file, all) == "C000004F" && Create(t + "ea bad", 3, folder, all) == "C000004F", "a new file with " + all[0]);
                Is(Create(old, 4, file, all) == "C000004F" && Create(old, 0, file, all) == "C000004F", "an old file with " + all[0]);
            }
            Is(!File.Exists(t + "ea bad") && !Directory.Exists(t + "ea bad"), "a refused name is there");
        }
        Same(old, Encoding.UTF8.GetBytes("old contents"));
        Is(Attributes(old) == before, "a refused request changed attributes");
        Is(Create(old, 4, file, two) == "0 3" && Attributes(old) == Text(two) && new FileInfo(old).Length == 0, "overwrite: " + Attributes(old));
        File.WriteAllText(old, "old contents");
        Is(Create(old, 5, file | through, large) == "0 3" && Attributes(old) == Text(large) && new FileInfo(old).Length == 0, "overwrite with a large one");
        Is(Create(old, 0, file, some) == "0 0" && Attributes(old) == Text(kept), "replace: " + Attributes(old));
        for (int i = 0; i < number; i += 3) {
            if (File.Exists(t + "ea " + i)) File.Delete(t + "ea " + i);
            else if (Directory.Exists(t + "ea " + i)) Directory.Delete(t + "ea " + i);
        }
        Done();
    }

    // Programs copy the attributes along, and all contents in any case.
    static void CopiedAttributes(string t, string work) {
        Begin("copies of files with attributes");
        string ntfs = work + "\\ea source", here = t + "ea new\\ea copy", folder = work + "\\ea folder";
        object[] all = { "USER.NOTE", Data(1, 20), "USER.~C3~A9", Data(2, 900) };
        foreach (int size in new[] { 0, 100, 300000 }) {
            File.WriteAllBytes(ntfs, Data(size, size));
            Is(SetEa(ntfs, all) == 0, "set");
            File.Copy(ntfs, here + size);
            File.Copy(here + size, here + size + " again");
            // Over a file that has others.
            Is(SetEa(here + size + " again", "USER.OTHER", Data(3, 3000)) == 0, "set another");
            File.Copy(here + size, here + size + " again", true);
            File.Copy(here + size + " again", ntfs + " back", true);
            foreach (string path in new[] { here + size, here + size + " again", ntfs + " back" }) {
                Same(path, Data(size, size));
                Is(Attributes(path) == Text(all), path + " has " + Attributes(path));
            }
            // Linux has no place for this one.
            Is(SetEa(ntfs, "FOO", Data(4, 4)) == 0, "a name of Windows");
            File.Copy(ntfs, here + size + " plain");
            Same(here + size + " plain", Data(size, size));
            Is(Attributes(here + size + " plain") == "", "a part of the attributes");
            Is(SetEa(ntfs, "FOO", new byte[0], "USER.BIG", Data(5, 20000)) == 0, "a big one");
            File.Copy(ntfs, here + size + " big");
            Same(here + size + " big", Data(size, size));
            Is(Attributes(here + size + " big") == "", "a part of the big attributes");
        }
        Directory.CreateDirectory(folder);
        Is(SetEa(folder, all) == 0, "set on a folder");
        foreach (string path in new[] { work + "\\ea second", here + " folder" }) {
            if (Directory.Exists(path)) Directory.Delete(path);
            if (!CreateDirectoryExW(folder, path, IntPtr.Zero)) throw new Win32Exception();
        }
        Is(Attributes(here + " folder") == Attributes(work + "\\ea second"), "folder: " + Attributes(here + " folder"));
        Done();
    }

    static void ExtendedAttributes(string t) {
        Begin("extended attributes");
        string file = t + "ea.txt", folder = t + "ea folder";
        File.WriteAllText(file, "contents");
        Directory.CreateDirectory(folder);
        Func<object[], string> text = Text;
        foreach (string path in new[] { file, folder }) {
            DateTime time = File.GetLastWriteTimeUtc(path);
            Is(Attributes(path) == "", "a new one has attributes");
            object[] two = { "user.one", Data(1, 5), "USER.TWO", Data(2, 300) };
            Is(SetEa(path, two) == 0 && Attributes(path) == text(two), "two: " + Attributes(path));
            // One is too large for the inode. A name with a capital letter.
            Is(SetEa(path, "USER.ONE", Data(3, 3000), "USER.~41", Data(4, 1)) == 0, "set again");
            string before = text(new object[] { "USER.TWO", Data(2, 300), "USER.ONE", Data(3, 3000), "USER.~41", Data(4, 1) });
            Is(Attributes(path) == before, "three: " + Attributes(path));
            Is(SetEa(path, "USER.THREE", Data(1, 1), "OTHER", Data(1, 1)) == unchecked((int)0x80000013), "a name without USER.");
            Is(SetEa(path, "USER.THREE", Data(1, 1), "USER.BIG", new byte[40000]) == unchecked((int)0xC0000050), "a value that is too large");
            Is(Attributes(path) == before, "a refused request changed something");
            Is(SetEa(path, "USER.TWO", new byte[0], "USER.ONE", new byte[0], "USER.NONE", new byte[0]) == 0, "delete");
            Is(Attributes(path) == text(new object[] { "USER.~41", Data(4, 1) }), "one: " + Attributes(path));
            for (int i = 0; i < 40; ++i) Is(SetEa(path, "USER.N" + i % 7, Data(i, 10 * i)) == 0, "change " + i);
            Is(File.GetLastWriteTimeUtc(path) == time, "the time of the contents changed");
        }
        Same(file, Encoding.UTF8.GetBytes("contents"));
        // They go with the file, and Compare looks at the others again.
        File.WriteAllText(t + "ea gone", "x");
        Is(SetEa(t + "ea gone", "USER.A", Data(1, 3500)) == 0, "one more");
        File.Delete(t + "ea gone");
        Done();
    }

    static void Labels(string root, string work) {
        Begin("the name of the volume");
        string old = Label(root);
        foreach (string label in new[] { "a", "\uB0B4 \uB514\uC2A4\uD06C 1", new string('x', 32), "\uD83D\uDCBE\uD83D\uDCBE", "" }) {
            if (!SetVolumeLabelW(root, label)) throw new Win32Exception();
            Is(Label(root) == label && new DriveInfo(root).VolumeLabel == label, "named " + Label(root) + " instead of " + label);
        }
        Is(Fails(() => { if (!SetVolumeLabelW(root, new string('x', 33))) throw new Win32Exception(); }) == 154, "33 characters");
        Is(Label(root) == "", "a refused name changed something");
        // Compare finds it after another mount.
        if (!SetVolumeLabelW(root, "\uC4F0\uAE30 " + old.Length)) throw new Win32Exception();
        File.WriteAllText(work + "\\label.txt", "\uC4F0\uAE30 " + old.Length);
        Done();
    }

    // The disk forgets a file soon after it is gone. device is the whole disk,
    // and the volume starts at this offset. FALSE if the disk does not discard,
    // or if the volume is too full to tell.
    public static bool Discards(string root, string device, long start) {
        Begin("the disk discards a deleted file");
        string path = root + "discard.bin";
        IntPtr memory = Marshal.AllocHGlobal(65536);
        try {
            using (SafeFileHandle disk = CreateFileW(device, 0x80000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
                int got;
                Is(!disk.IsInvalid, "open the disk, error " + Marshal.GetLastWin32Error());
                Marshal.WriteInt32(memory, 8); // StorageDeviceTrimProperty
                Marshal.WriteInt32(memory, 4, 0);
                if (!DeviceIoControl(disk, 0x2D1400, memory, 12, memory, 65536, out got, IntPtr.Zero) || got < 9 ||
                    Marshal.ReadByte(memory, 8) == 0) return false;
                uint sectors, bytes, unused, total;
                Is(GetDiskFreeSpaceW(root, out sectors, out bytes, out unused, out total), "block size");
                long block = sectors * bytes;
                // Large enough to fill some segments as a whole.
                int size = (int)Math.Min(40 << 20, new DriveInfo(root).AvailableFreeSpace / 2 / block * block);
                if (size < 3 * 512 * block) return false;
                byte[] data = Data(77, size), found = new byte[size];
                File.WriteAllBytes(path, data);
                List<long> places = new List<long>();
                using (SafeFileHandle h = CreateFileW(path, 0x40000000, 7, IntPtr.Zero, 3, 0, IntPtr.Zero)) Is(FlushFileBuffers(h), "flush");
                using (SafeFileHandle h = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
                    Marshal.WriteInt64(memory, 0);
                    Is(DeviceIoControl(h, 0x90073, memory, 8, memory, 65536, out got, IntPtr.Zero), "places");
                    long next = Marshal.ReadInt64(memory, 8);
                    for (int i = 0, n = Marshal.ReadInt32(memory); i < n; ++i) {
                        long end = Marshal.ReadInt64(memory, 16 + 16 * i), at = Marshal.ReadInt64(memory, 24 + 16 * i);
                        for (; next < end; ++next, ++at) places.Add(at);
                    }
                }
                Is(places.Count == size / block, places.Count + " blocks");
                Func<int> same = () => {
                    int count = 0;
                    byte[] raw = new byte[block];
                    using (FileStream s = new FileStream(device, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, (int)block))
                        for (int i = 0; i < places.Count; ++i) {
                            s.Position = start + places[i] * block;
                            for (int done = 0; done < block;) done += s.Read(raw, done, (int)block - done);
                            bool equal = true;
                            for (int k = 0; k < block && equal; ++k) equal = raw[k] == data[i * block + k];
                            count += equal ? 1 : 0;
                        }
                    return count;
                };
                int before = same();
                Is(before == places.Count, "only " + before + " of " + places.Count + " blocks are on the disk");
                File.Delete(path);
                int left = 0;
                for (int i = 0; i < 20; ++i) {
                    Thread.Sleep(1000);
                    left = same();
                    if (left < places.Count / 4) break;
                }
                // Both ends of the file share a segment with others.
                Is(left < places.Count / 4, left + " of " + places.Count + " blocks are still there");
            }
        } finally {
            Marshal.FreeHGlobal(memory);
            File.Delete(path);
        }
        Done();
        return true;
    }

    // Whole segments that hold zeros, in pieces of 4 KiB. They are free, except
    // for the six that the last checkpoint goes on with. The test changes them
    // behind the driver's back.
    public static long[] Empty(string device, long start, long size) {
        List<long> all = new List<long>();
        using (FileStream s = Raw(device, FileAccess.Read)) {
            byte[] super = Read(s, start, 4096);
            int block = 1 << BitConverter.ToInt32(super, 1024 + 16), segment = 512 * block;
            long first = BitConverter.ToUInt32(super, 1024 + 76) * (long)block, main = BitConverter.ToUInt32(super, 1024 + 92) * (long)block;
            byte[] one = Read(s, start + first, 4096), two = Read(s, start + first + segment, 4096);
            byte[] newest = BitConverter.ToUInt64(one, 0) > BitConverter.ToUInt64(two, 0) ? one : two;
            int[] logs = new[] {36, 40, 44, 84, 88, 92}.Select(i => BitConverter.ToInt32(newest, i)).ToArray();
            for (int n = 0; main + (n + 1L) * segment <= size && all.Count < 5 * 2048; ++n)
                if (!logs.Contains(n) && Read(s, start + main + n * (long)segment, segment).All(b => b == 0))
                    for (int i = 0; i < segment; i += 4096) all.Add(start + main + n * (long)segment + i);
        }
        return all.ToArray();
    }
    public static void Fill(string device, long[] places) {
        byte[] data = Enumerable.Repeat((byte)0xA5, 4096).ToArray();
        using (FileStream s = Raw(device, FileAccess.ReadWrite)) {
            foreach (long at in places) { s.Position = at; s.Write(data, 0, data.Length); }
            s.Flush(true);
        }
    }
    public static int Filled(string device, long[] places) {
        using (FileStream s = Raw(device, FileAccess.Read)) return places.Count(at => Read(s, at, 4096).All(b => b == 0xA5));
    }
    // Whether Linux left something behind that belongs into the volume.
    public static bool IsDirty(string root) {
        IntPtr memory = Marshal.AllocHGlobal(4);
        try {
            using (SafeFileHandle h = CreateFileW("\\\\.\\" + root.Substring(0, 2), 0x80000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
                int got;
                Is(!h.IsInvalid && DeviceIoControl(h, 0x90078, IntPtr.Zero, 0, memory, 4, out got, IntPtr.Zero), "dirty query");
                return (Marshal.ReadInt32(memory) & 1) != 0;
            }
        } finally { Marshal.FreeHGlobal(memory); }
    }
    static FileStream Raw(string device, FileAccess access) {
        return new FileStream(device, FileMode.Open, access, FileShare.ReadWrite, 4096);
    }
    static byte[] Read(FileStream s, long at, int size) {
        byte[] data = new byte[size];
        s.Position = at;
        for (int done = 0, got; done < size; done += got) Is((got = s.Read(data, done, size - done)) != 0, "end of the disk");
        return data;
    }

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern uint GetCompressedFileSizeW(string name, out uint high);

    // Files that Linux compressed. Every kind of change unpacks what it
    // touches, and they can go. FALSE if there are none.
    public static bool Compressed(string root) {
        Begin("changing compressed files");
        int count = 0;
        foreach (FileInfo file in new DirectoryInfo(root).GetFiles("*", SearchOption.AllDirectories)) {
            uint high, low = GetCompressedFileSizeW(file.FullName, out high);
            string path = file.FullName;
            if (path.StartsWith(root + "test\\") || path.StartsWith(root + "System") || file.Length < 20000 || high != 0 || low >= file.Length) continue;
            if ((file.Attributes & FileAttributes.ReadOnly) != 0) {
                Is(Fails(() => File.OpenWrite(path).Dispose()) == 5, path + " is read-only");
                continue; // Protected by fs-verity.
            }
            byte[] data = File.ReadAllBytes(path);
            using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.Read, 1)) {
                Action<int, byte[]> write = (at, bytes) => {
                    f.Position = at;
                    f.Write(bytes, 0, bytes.Length);
                    if (at + bytes.Length > data.Length) Array.Resize(ref data, at + bytes.Length);
                    Array.Copy(bytes, 0, data, at, bytes.Length);
                };
                write(data.Length / 2, Data(count, 3));
                write(0, Data(count + 1, 9000));
                write(data.Length, Data(count + 2, 70000));
            }
            Same(path, data);
            GetCompressedFileSizeW(path, out high);
            using (MemoryMappedFile map = MemoryMappedFile.CreateFromFile(path, FileMode.Open))
            using (MemoryMappedViewAccessor view = map.CreateViewAccessor(0, data.Length)) {
                byte[] bytes = Data(count + 3, 5000);
                view.WriteArray(data.Length / 3, bytes, 0, bytes.Length);
                Array.Copy(bytes, 0, data, data.Length / 3, bytes.Length);
            }
            Same(path, data);
            using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.Write)) f.SetLength(data.Length / 5);
            Array.Resize(ref data, data.Length / 5);
            Same(path, data);
            if (++count % 3 == 0) {
                File.WriteAllBytes(path, Data(count, 100000));
                Same(path, Data(count, 100000));
            } else if (count % 3 == 1) {
                File.Delete(path);
                Is(!File.Exists(path), path + " is still there");
            }
        }
        if (count == 0) return false;
        Console.WriteLine("       {0} files", count);
        Done();
        return true;
    }

    public static void Change(string root, string work) {
        uint serial, component, flags;
        StringBuilder label = new StringBuilder(64), name = new StringBuilder(64);
        Is(GetVolumeInformationW(root, label, 64, out serial, out component, out flags, name, 64), "volume information");
        Is((flags & 0x80000) == 0, "the volume is read-only");
        string t = root + "test\\";
        Labels(root, work);
        Sizes(t);
        Ends(t);
        ExtendedAttributes(t);
        if (Directory.Exists(work + "\\ea new")) Directory.Delete(work + "\\ea new", true);
        NewAttributes(work + "\\", true);
        NewAttributes(t, false);
        CopiedAttributes(t, work);
        Holes(t);
        Folders(t);
        Names(t);
        Deleting(t);
        Linking(t);
        Pointing(t);
        Status(t);
        Sharing(t);
        Mapping(t);
        Program(t);
        Watching(t);
        Waiting(t);
        MappedWrites(work + "\\", "changes through mappings, on NTFS");
        MappedWrites(t, "changes through mappings");
        MappedHoles(root, t);
        Database(t);
        Growing(t);
        Enormous(t);
        Cached(work + "\\", "cached reads of a changing file, on NTFS");
        Cached(t, "cached reads of a changing file");
        Versions(t, "no reader sees an older version", 512, 4, FileOptions.None);
        // More threads than the driver has readers.
        Versions(t, "no unbuffered reader sees an older version", 4096, 40, (FileOptions)0x20000000);
        Overlapping(work + "\\", "reads that nobody waits for, on NTFS");
        Overlapping(t, "reads that nobody waits for");
        Versions(t, "no asynchronous reader sees an older version", 512, 8, FileOptions.Asynchronous);
        Versions(t, "no asynchronous unbuffered reader sees an older version", 4096, 40, (FileOptions)0x20000000 | FileOptions.Asynchronous);
        Versions(t, "no reader sees an older version of what is saved in place", 512, 4, FileOptions.None, true);
        Versions(t, "no unbuffered reader sees an older version of it either", 4096, 40, (FileOptions)0x20000000, true);
        Versions(t, "no asynchronous reader sees one", 4096, 40, (FileOptions)0x20000000 | FileOptions.Asynchronous, true);
        Behind(t);
        Space(root, t);
        Fragments(root, t);
        Quiet(root, t);
        Copies(t, work);
        Threads(t, work);
        Random(t, work);
        LargeFolders(t, work);
        // A program that asks for it gets its data onto the disk right away.
        Begin("flush");
        using (FileStream f = File.Create(t + "flushed.bin")) {
            f.Write(Data(99, 70000), 0, 70000);
            f.Flush(true);
        }
        new FileStream(t + "through.bin", FileMode.CreateNew, FileAccess.Write, FileShare.None, 4096, FileOptions.WriteThrough).Dispose();
        Same(t + "through.bin", new byte[0]);
        using (SafeFileHandle volume = CreateFileW("\\\\.\\" + root.TrimEnd('\\'), 0x40000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero))
            Is(!volume.IsInvalid && FlushFileBuffers(volume), "volume flush " + Marshal.GetLastWin32Error());
        Done();
        File.WriteAllLines(work + "\\tree.txt", Tree(root + "test").Select(p => p.Key + "\t" + p.Value).ToArray());
    }

    static readonly int[] sizes = {0, 1, 100, 3451, 3452, 3453, 4095, 4096, 4097, 15740, 15741, 16384, 70000, 1000000, 9000001};
    static void Sizes(string t) {
        Begin("files of many sizes");
        Directory.CreateDirectory(t + "sizes");
        foreach (int size in sizes) {
            string path = t + "sizes\\" + size + ".bin";
            File.WriteAllBytes(path, Data(size, size));
            Same(path, Data(size, size));
            Is(new FileInfo(path).Length == size, "size of " + path);
        }
        Is(Fails(() => new FileStream(t + "sizes\\1.bin", FileMode.CreateNew).Dispose()) == 80, "CreateNew over a file");
        // Shorter contents, and the same name again.
        File.WriteAllBytes(t + "sizes\\70000.bin", Data(5, 5000));
        Same(t + "sizes\\70000.bin", Data(5, 5000));
        Done();
    }

    static void Ends(string t) {
        Begin("append, cut and overwrite");
        Directory.CreateDirectory(t + "ends");
        string path = t + "ends\\log.txt";
        MemoryStream model = new MemoryStream();
        for (int i = 0; i < 300; ++i) {
            byte[] part = Data(i, 1 + i * 7 % 900);
            using (FileStream f = new FileStream(path, FileMode.Append, FileAccess.Write)) f.Write(part, 0, part.Length);
            model.Write(part, 0, part.Length);
        }
        Same(path, model.ToArray());
        using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.ReadWrite)) {
            foreach (int size in new[] {100000, 50001, 50000, 4096, 4095, 1, 200000, 3000, 20000}) {
                f.SetLength(size);
                model.SetLength(size);
                f.Position = model.Position = size / 2;
                byte[] part = Data(size, 777);
                f.Write(part, 0, part.Length);
                model.Write(part, 0, part.Length);
                f.Flush();
                f.Position = 0;
                byte[] all = new byte[f.Length];
                int got = 0;
                while (got < all.Length) got += f.Read(all, got, all.Length - got);
                Is(all.SequenceEqual(model.ToArray()), "contents after size " + size);
            }
        }
        Same(path, model.ToArray());
        Done();
    }

    static void Holes(string t) {
        Begin("files with holes");
        string path = t + "hole.bin";
        long far = 6L << 30;
        using (FileStream f = new FileStream(path, FileMode.CreateNew, FileAccess.ReadWrite)) {
            f.Position = far;
            f.Write(Data(1, 5000), 0, 5000);
            byte[] middle = new byte[100000];
            f.Position = 3L << 30;
            Is(f.Read(middle, 0, middle.Length) == middle.Length && middle.All(b => b == 0), "hole");
            f.Position = far;
            Is(f.Read(middle, 0, 5000) == 5000 && middle.Take(5000).SequenceEqual(Data(1, 5000)), "end");
            f.SetLength((3L << 30) + 5);
        }
        Is(new FileInfo(path).Length == (3L << 30) + 5, "size");
        File.Delete(path);
        Is(!File.Exists(path), "deleted");
        Done();
    }

    static void Folders(string t) {
        Begin("folders with many files");
        string many = t + "many";
        Directory.CreateDirectory(many);
        for (int i = 0; i < 1200; ++i) File.WriteAllText(many + "\\file number " + i + ".txt", "contents " + i);
        Is(Directory.GetFiles(many).Length == 1200, "1200 files");
        for (int i = 0; i < 1200; i += 3) File.Delete(many + "\\file number " + i + ".txt");
        Is(Directory.GetFiles(many).Length == 800, "800 files");
        for (int i = 1; i < 1200; i += 3) Is(File.ReadAllText(many + "\\FILE NUMBER " + i + ".TXT") == "contents " + i, "file " + i);
        Is(Fails(() => Directory.Delete(many, false)) == 145, "folder with files");
        string deep = t + "deep";
        for (int i = 0; i < 12; ++i) {
            deep += "\\level " + i;
            Directory.CreateDirectory(deep);
            File.WriteAllText(deep + "\\here.txt", deep.Substring(2));
        }
        Directory.Delete(t + "deep\\level 0\\level 1", true);
        Is(Directory.GetFileSystemEntries(t + "deep\\level 0").Length == 1, "folder deleted with its contents");
        Done();
    }

    static void Names(string t) {
        Begin("names and moves");
        string a = t + "names", b = t + "elsewhere";
        Directory.CreateDirectory(a);
        Directory.CreateDirectory(b);
        foreach (string n in new[] {"\u00fcber stra\u00dfe.txt", "\ud55c\uae00 \uc774\ub984.txt", "\ud83d\ude00.txt", new string('n', 235), ".hidden", "a b  c"}) {
            File.WriteAllText(a + "\\" + n, n);
            Is(Directory.GetFiles(a).Contains(a + "\\" + n), "listed " + n);
        }
        Is(Fails(() => File.WriteAllText(a + "\\" + new string('\ud55c', 86), "x")) != 0, "name longer than 255 bytes");
        File.WriteAllText(a + "\\one", "1");
        File.WriteAllText(b + "\\two", "2");
        Move(a + "\\one", a + "\\three", false);
        Is(!File.Exists(a + "\\one") && File.ReadAllText(a + "\\three") == "1", "rename");
        Move(a + "\\three", b + "\\three", false);
        Is(!File.Exists(a + "\\three") && File.ReadAllText(b + "\\three") == "1", "move");
        Is(Fails(() => Move(b + "\\three", b + "\\two", false)) == 183, "existing name");
        Move(b + "\\three", b + "\\TWO", true);
        Is(Directory.GetFiles(b).Length == 1 && File.ReadAllText(b + "\\two") == "1", "replace with another spelling");
        Move(b + "\\two", b + "\\Two", false);
        Is(Path.GetFileName(Directory.GetFiles(b)[0]) == "Two", "only the case changes");
        Directory.CreateDirectory(a + "\\inner");
        File.WriteAllText(a + "\\inner\\file", "inside");
        Move(a + "\\inner", b + "\\moved", false);
        Is(File.ReadAllText(b + "\\moved\\file") == "inside", "folder moved");
        Is(Fails(() => Move(b, b + "\\moved\\loop", false)) != 0, "folder below itself");
        using (File.OpenRead(b + "\\moved\\file")) Is(Fails(() => Move(b + "\\moved", a + "\\busy", false)) == 5, "folder with an open file");
        Is(Fails(() => Move(b + "\\Two", b + "\\moved", true)) == 5, "file over a folder");
        File.Replace(b + "\\Two", a + "\\.hidden", b + "\\backup");
        Is(File.ReadAllText(a + "\\.hidden") == "1" && File.ReadAllText(b + "\\backup") == ".hidden", "ReplaceFile");
        Done();
    }

    // One file with several names.
    static void Linking(string t) {
        Begin("hard links");
        string folder = t + "linked\\", first = folder + "first.bin";
        Directory.CreateDirectory(folder + "other");
        byte[] data = Data(8, 300000);
        File.WriteAllBytes(first, data);
        List<string> names = new List<string> {first, folder + "second.bin", folder + "other\\third.bin", folder + "\uB137\uC9F8.bin"};
        for (int i = 1; i < 4; ++i) { Link(first, names[i]); Same(names[i], data); }
        Is(Links(names[2]) == 4, "links " + Links(names[2]));
        Func<string[]> paths = () => names.Select(n => n.Substring(2)).OrderBy(n => n, StringComparer.Ordinal).ToArray();
        Is(LinkNames(names[3]).SequenceEqual(paths()), "names " + string.Join(", ", LinkNames(names[3])));
        // A change under one name shows under the others, also in open files.
        using (FileStream reader = new FileStream(names[2], FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete, 1)) {
            byte[] part = new byte[60000];
            for (int turn = 0; turn < 5; ++turn) {
                byte[] change = Data(50 + turn, 5000);
                using (FileStream f = new FileStream(names[turn % 4], FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete, 1)) {
                    f.Position = 100000;
                    f.Write(change, 0, change.Length);
                    f.SetLength(data.Length - 10000);
                }
                Buffer.BlockCopy(change, 0, data, 100000, change.Length);
                Array.Resize(ref data, data.Length - 10000);
                Is(reader.Length == data.Length, "length " + reader.Length);
                reader.Position = 90000;
                Is(reader.Read(part, 0, part.Length) == part.Length, "short read");
                for (int i = 0; i < part.Length; ++i) Is(part[i] == data[90000 + i], "old contents at " + (90000 + i));
            }
            // Take away the name that this handle was opened with.
            Is(Fails(() => Link(first, names[1])) == 183, "a taken name");
            File.Delete(names[1]);
            names.RemoveAt(1);
        }
        Is(Links(first) == 3 && Fails(() => Link(folder + "other", folder + "x")) == 5, "a folder");
        Is(Fails(() => Link(folder + "missing", folder + "x")) == 2 && Fails(() => Link(first, folder + "missing\\x")) == 3, "nothing there");
        Is(Fails(() => Link(first, Path.GetTempPath() + "f2fswin link")) == 17, "another volume");
        Move(names[1], folder + "moved.bin", false);
        names[1] = folder + "moved.bin";
        Is(LinkNames(first).SequenceEqual(paths()), "names after moving");
        for (int i = 0; i < 200; ++i) { Link(names[2], folder + "many " + i); names.Add(folder + "many " + i); }
        Is(Links(first) == 203, "many links " + Links(first));
        while (names.Count > 1) { File.Delete(names[0]); names.RemoveAt(0); }
        Is(Links(names[0]) == 1, "the last one");
        Same(names[0], data);
        Directory.Delete(folder, true);
        // Some names of one file stay for the comparison after the next mount.
        File.WriteAllBytes(t + "link a", data);
        Link(t + "link a", t + "link b");
        Link(t + "link a", t + "link c");
        File.Delete(t + "link a");
        Done();
    }

    static void Pointing(string t) {
        Begin("symbolic links");
        string top = t + "pointing\\";
        Directory.CreateDirectory(top + "sub\\deep");
        byte[] data = Data(9, 200000), small = Data(10, 77);
        File.WriteAllBytes(top + "file", data);
        File.WriteAllBytes(top + "sub\\small", small);
        Point(top + "same folder", "file", false);
        Point(top + "sub\\deep\\up", "..\\..\\file", false);
        Point(top + "down", "sub/small", false);
        Point(top + "from the root", top.Substring(2) + "file", false);
        Point(top + "again", "same folder", false);
        Point(top + "folder", "sub", true);
        Point(top + "sub\\back", "..", true);
        string longest = string.Join("\\", Enumerable.Repeat(".", 1900).ToArray()) + "\\file";
        Point(top + "long", longest, false);
        Same(top + "same folder", data);
        Same(top + "sub\\deep\\up", data);
        Same(top + "down", small);
        Same(top + "from the root", data);
        Same(top + "again", data);
        Same(top + "folder\\small", small);
        Same(top + "folder\\back\\folder\\deep\\up", data);
        Same(top + "long", data);
        FileAttributes both = FileAttributes.ReparsePoint | FileAttributes.Directory;
        Is((File.GetAttributes(top + "again") & both) == FileAttributes.ReparsePoint && (File.GetAttributes(top + "folder") & both) == both, "attributes");
        // A change through a link reaches the file, and the link stays one.
        File.WriteAllBytes(top + "same folder", small);
        Same(top + "file", small);
        Is((File.GetAttributes(top + "same folder") & both) == FileAttributes.ReparsePoint, "still a link");
        File.WriteAllText(top + "folder\\new", "text");
        Is(File.ReadAllText(top + "sub\\new") == "text", "a new file through a link");
        Move(top + "folder\\new", top + "folder\\deep\\newer", false);
        Link(top + "folder\\deep\\newer", top + "folder\\twin");
        Is(File.ReadAllText(top + "sub\\deep\\newer") == "text" && File.ReadAllText(top + "sub\\twin") == "text", "moved and linked through a link");
        File.Delete(top + "folder\\deep\\newer");
        Directory.CreateDirectory(top + "folder\\made");
        Directory.Delete(top + "sub\\made");
        Is(!File.Exists(top + "sub\\deep\\newer"), "deleted through a link");
        // Moving a file over a link replaces the link.
        Point(top + "sub\\old", "small", false);
        Move(top + "sub\\twin", top + "sub\\old", true);
        Is(File.ReadAllText(top + "sub\\old") == "text" && (File.GetAttributes(top + "sub\\old") & both) == 0, "a replaced link");
        Same(top + "sub\\small", small);
        // Linux has no drives, and a link does not replace anything.
        Is(Fails(() => Point(top + "drive", top + "file", false)) == 50 && !File.Exists(top + "drive"), "a target with a drive");
        Is(Fails(() => Point(top + "file", "sub", false)) == 183, "a taken name");
        Is(Fails(() => Point(top + "bad", "a|b", false)) == 123, "a bad target");
        Is(Directory.GetFileSystemEntries(top).Length == 8, "left over: " + string.Join(", ", Directory.GetFileSystemEntries(top)));
        // Without a target, or in a circle.
        Point(top + "later", "not yet", false);
        Is(!File.Exists(top + "later") || Fails(() => File.ReadAllBytes(top + "later")) != 0, "no target");
        File.WriteAllBytes(top + "not yet", small);
        Same(top + "later", small);
        Point(top + "nowhere", "missing folder", true);
        Directory.Delete(top + "nowhere");
        Point(top + "round", "circle", false);
        Point(top + "circle", "round", false);
        Is(Fails(() => File.ReadAllBytes(top + "circle")) != 0, "a circle");
        // Moving and deleting a link leaves the target alone.
        Move(top + "again", top + "sub\\moved", false);
        Is(Fails(() => File.ReadAllBytes(top + "sub\\moved")) == 2, "a moved link looks somewhere else");
        File.Delete(top + "sub\\moved");
        Directory.Delete(top + "folder");
        Directory.Delete(top + "sub\\back");
        File.Delete(top + "same folder");
        File.Delete(top + "circle");
        Same(top + "file", small);
        Same(top + "sub\\small", small);
        Is(Process.Start(new ProcessStartInfo("cmd.exe", "/c mklink \"" + top + "cmd\" file >nul && mklink /d \"" + top + "cmd folder\" sub >nul") { UseShellExecute = false }).WaitForExit(10000), "mklink");
        Same(top + "cmd", small);
        Same(top + "cmd folder\\small", small);
        // The target of the folder link goes first.
        Point(top + "z folder", "sub", true);
        Is(Process.Start(new ProcessStartInfo("cmd.exe", "/c rd /s /q \"" + top.TrimEnd('\\') + "\"") { UseShellExecute = false }).WaitForExit(10000), "rd");
        Is(!Directory.Exists(top), "everything gone");
        Done();
    }

    static void Deleting(string t) {
        Begin("deleting");
        string path = t + "gone.txt";
        File.WriteAllText(path, "contents");
        FileStream f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        File.Delete(path);
        byte[] data = new byte[8];
        Is(f.Read(data, 0, 8) == 8 && Encoding.ASCII.GetString(data) == "contents", "still readable");
        f.Dispose();
        Is(!File.Exists(path), "gone with the last handle");
        using (new FileStream(path, FileMode.Create, FileAccess.Write, FileShare.None, 4096, FileOptions.DeleteOnClose))
            Is(File.Exists(path) || Directory.GetFiles(t).Contains(path), "exists while open");
        Is(!File.Exists(path), "delete on close");
        File.WriteAllText(path, "x");
        using (new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read)) Is(Fails(() => File.Delete(path)) == 32, "no FILE_SHARE_DELETE");
        File.SetAttributes(path, FileAttributes.ReadOnly);
        Is(Fails(() => File.Delete(path)) == 5 && Fails(() => File.WriteAllText(path, "y")) == 5, "read-only file");
        File.SetAttributes(path, FileAttributes.Normal);
        File.Delete(path);
        // Numbers come back. Old handles and caches must not show up again.
        for (int i = 0; i < 200; ++i) {
            File.WriteAllText(path, "round " + i);
            Is(File.ReadAllText(path) == "round " + i, "round " + i);
            File.Delete(path);
        }
        Done();
    }

    static void Status(string t) {
        Begin("times and attributes");
        string path = t + "times.txt";
        File.WriteAllText(path, "x");
        Is(Math.Abs((DateTime.UtcNow - File.GetLastWriteTimeUtc(path)).TotalSeconds) < 5, "time of a write");
        DateTime made = new DateTime(2001, 2, 3, 4, 5, 6, DateTimeKind.Utc).AddTicks(1234567), wrote = made.AddYears(20).AddTicks(1);
        File.SetCreationTimeUtc(path, made);
        File.SetLastWriteTimeUtc(path, wrote);
        File.SetLastAccessTimeUtc(path, wrote.AddDays(1));
        Is(File.GetCreationTimeUtc(path) == made && File.GetLastWriteTimeUtc(path) == wrote &&
           File.GetLastAccessTimeUtc(path) == wrote.AddDays(1), "times set");
        File.SetAttributes(path, FileAttributes.ReadOnly);
        Is(File.GetAttributes(path) == FileAttributes.ReadOnly && File.GetLastWriteTimeUtc(path) == wrote, "read-only");
        Directory.SetLastWriteTimeUtc(t + "names", wrote);
        Is(Directory.GetLastWriteTimeUtc(t + "names") == wrote && File.GetAttributes(t + "names") == FileAttributes.Directory, "folder");
        Done();
    }

    static void Sharing(string t) {
        Begin("two handles on one file");
        string path = t + "shared.bin";
        using (FileStream a = new FileStream(path, FileMode.Create, FileAccess.ReadWrite, FileShare.ReadWrite, 1))
        using (FileStream b = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite, 1)) {
            byte[] data = Data(3, 300000), back = new byte[300000];
            a.Write(data, 0, data.Length);
            Is(b.Length == data.Length && b.Read(back, 0, back.Length) == data.Length && back.SequenceEqual(data), "seen by the other handle");
            b.SetLength(10);
            a.Position = 0;
            Is(a.Length == 10 && a.Read(back, 0, 100) == 10, "shorter for the first handle");
            a.Lock(0, 5);
            Is(Fails(() => { b.Position = 0; b.Write(data, 0, 3); }) == 33, "locked range");
            a.Unlock(0, 5);
            b.Position = 0;
            b.Write(data, 0, 3);
        }
        using (new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read))
            Is(Fails(() => new FileStream(path, FileMode.Open, FileAccess.Write).Dispose()) == 32, "sharing violation");
        Done();
    }

    static void Mapping(string t) {
        Begin("mapped files");
        string path = t + "mapped.bin";
        byte[] data = Data(8, 200000);
        File.WriteAllBytes(path, data);
        using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite))
        using (MemoryMappedFile map = MemoryMappedFile.CreateFromFile(f, null, 0, MemoryMappedFileAccess.Read, null, HandleInheritability.None, true)) {
            using (MemoryMappedViewAccessor view = map.CreateViewAccessor(0, 0, MemoryMappedFileAccess.Read)) {
                byte[] back = new byte[data.Length];
                view.ReadArray(0, back, 0, back.Length);
                Is(back.SequenceEqual(data), "mapped contents");
                byte[] change = Data(80, 5000);
                f.Position = 70000;
                f.Write(change, 0, change.Length);
                f.Flush();
                Buffer.BlockCopy(change, 0, data, 70000, change.Length);
                view.ReadArray(0, back, 0, back.Length);
                Is(back.SequenceEqual(data), "a write below a view");
                Is(Fails(() => f.SetLength(5)) == 1224, "cut below a view");
            }
        }
        // A view outlives its handles and keeps the file.
        string other = t + "mapped.new";
        File.WriteAllBytes(other, Data(9, 70000));
        MemoryMappedFile alone = MemoryMappedFile.CreateFromFile(new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete), null, 0, MemoryMappedFileAccess.Read, null, HandleInheritability.None, false);
        MemoryMappedViewStream last = alone.CreateViewStream(0, data.Length, MemoryMappedFileAccess.Read);
        alone.Dispose();
        Is(Fails(() => Move(other, path, true)) == 5, "replace below a view");
        byte[] kept = new byte[data.Length];
        Is(last.Read(kept, 0, kept.Length) == kept.Length && kept.SequenceEqual(data), "view without handles");
        last.Dispose();
        Move(other, path, true);
        Is(File.ReadAllBytes(path).SequenceEqual(Data(9, 70000)), "replaced after the view");
        // Without a view, new contents replace what Windows has in memory.
        for (int i = 0; i < 20; ++i) {
            File.WriteAllBytes(path, Data(i, 150000 + i));
            using (MemoryMappedFile map = MemoryMappedFile.CreateFromFile(new FileStream(path, FileMode.Open, FileAccess.Read), null, 0, MemoryMappedFileAccess.Read, null, HandleInheritability.None, false))
            using (MemoryMappedViewStream view = map.CreateViewStream(0, 150000 + i, MemoryMappedFileAccess.Read)) {
                byte[] back = new byte[150000 + i];
                Is(view.Read(back, 0, back.Length) == back.Length && back.SequenceEqual(Data(i, 150000 + i)), "mapped round " + i);
            }
        }
        Done();
    }

    static void Program(string t) {
        Begin("programs");
        string path = t + "program.exe", source = Environment.SystemDirectory + "\\ping.exe";
        for (int i = 0; i < 3; ++i) {
            File.Copy(source, path, true);
            ProcessStartInfo info = new ProcessStartInfo(path, "-n 3 127.0.0.1");
            info.UseShellExecute = false;
            info.CreateNoWindow = true;
            using (Process p = Process.Start(info)) {
                Thread.Sleep(300);
                Is(Fails(() => File.WriteAllText(path, "x")) == 32 && Fails(() => File.Delete(path)) == 5, "running program");
                File.Copy(source, path + ".new", true);
                Is(Fails(() => Move(path + ".new", path, true)) == 5, "replace a running program");
                Is(p.WaitForExit(20000) && p.ExitCode == 0, "exit code");
            }
            // Installers do this as soon as the program has ended.
            Move(path + ".new", path, true);
        }
        Is(Hash(path) == Hash(source), "copy of a program");
        File.Delete(path);
        Done();
    }

    static void Watching(string t) {
        Begin("change notifications");
        string folder = t + "watched";
        Directory.CreateDirectory(folder);
        List<string> seen = new List<string>();
        using (FileSystemWatcher w = new FileSystemWatcher(folder)) {
            w.Created += (s, e) => { lock (seen) seen.Add("+" + e.Name); };
            w.Deleted += (s, e) => { lock (seen) seen.Add("-" + e.Name); };
            w.Changed += (s, e) => { lock (seen) seen.Add("*" + e.Name); };
            w.Renamed += (s, e) => { lock (seen) seen.Add(e.OldName + ">" + e.Name); };
            w.EnableRaisingEvents = true;
            File.WriteAllText(folder + "\\a", "1");
            Move(folder + "\\a", folder + "\\b", false);
            File.Delete(folder + "\\b");
            Directory.CreateDirectory(folder + "\\c");
            for (int i = 0; i < 50; ++i) { Thread.Sleep(50); lock (seen) if (seen.Contains("+c")) break; }
        }
        foreach (string want in new[] {"+a", "*a", "a>b", "-b", "+c"}) Is(seen.Contains(want), want + " missing in " + string.Join(" ", seen.ToArray()));
        Done();
    }

    // Small writes go to the disk later, in larger pieces. Nobody may read
    // what is there until then.
    static void Waiting(string t) {
        Begin("reading what still waits for the disk");
        string top = t + "waiting";
        Directory.CreateDirectory(top);
        Random r = new Random(7);
        string[] paths = {top + "\\a", top + "\\b"};
        byte[][] data = {Data(1, 700000), Data(2, 700000)};
        byte[] still = Data(3, 900000);
        for (int k = 0; k < 2; ++k) File.WriteAllBytes(paths[k], data[k]);
        File.WriteAllBytes(top + "\\still", still);
        ManualResetEvent stop = new ManualResetEvent(false);
        Exception error = null;
        Thread reader = new Thread(() => {
            try { while (!stop.WaitOne(0)) Same(top + "\\still", still); }
            catch (Exception e) { error = e; }
        });
        reader.Start();
        try {
            int[] next = new int[2];
            using (FileStream first = new FileStream(paths[0], FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite, 1))
            using (FileStream second = new FileStream(paths[1], FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite, 1))
            for (int i = 0; i < 6000; ++i) {
                int k = r.Next(2), kind = r.Next(8);
                FileStream f = k == 0 ? first : second;
                if (kind < 4) {
                    int length = r.Next(3) == 0 ? 1 + r.Next(9000) : 4096;
                    if (kind == 0 || next[k] + length > data[k].Length) next[k] = r.Next(data[k].Length - length);
                    byte[] part = Data(i, length);
                    f.Position = next[k];
                    f.Write(part, 0, length);
                    Buffer.BlockCopy(part, 0, data[k], next[k], length);
                    next[k] += length;
                } else if (kind == 4) {
                    string path = top + "\\new " + i;
                    byte[] part = Data(i, r.Next(9000));
                    File.WriteAllBytes(path, part);
                    Same(path, part);
                    if (i % 3 != 0) File.Delete(path);
                } else {
                    int length = kind == 5 ? 1 + r.Next(4096) : kind == 6 ? 1 + r.Next(60000) : 150000 + r.Next(400000);
                    int at = r.Next(data[k].Length - length);
                    byte[] part = new byte[length];
                    f.Position = at;
                    Is(f.Read(part, 0, length) == length, "short read");
                    for (int j = 0; j < length; ++j) Is(part[j] == data[k][at + j], paths[k] + " differs at " + (at + j) + " in step " + i);
                }
            }
        } finally { stop.Set(); reader.Join(); }
        if (error != null) throw error;
        for (int k = 0; k < 2; ++k) Same(paths[k], data[k]);
        foreach (string path in Directory.GetFiles(top, "new *")) File.Delete(path);
        Done();
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle handle, uint code, IntPtr input, int size, IntPtr output, int capacity, out int got, IntPtr overlapped);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool ReadFile(SafeFileHandle handle, IntPtr buffer, int length, out int read, IntPtr overlapped);
    static byte[] Unbuffered(string path) {
        byte[] result = new byte[4096];
        IntPtr memory = Marshal.AllocHGlobal(8192), aligned = new IntPtr((memory.ToInt64() + 4095) & ~4095L);
        try {
            using (SafeFileHandle h = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, 0x20000000, IntPtr.Zero)) {
                int read;
                Is(!h.IsInvalid && ReadFile(h, aligned, 4096, out read, IntPtr.Zero) && read == 4096, "error " + Marshal.GetLastWin32Error() + " in an unbuffered read");
            }
            Marshal.Copy(aligned, result, 0, 4096);
        } finally {
            Marshal.FreeHGlobal(memory);
        }
        return result;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr CreateFileMappingW(SafeFileHandle file, IntPtr security, uint protection, uint high, uint low, string name);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr MapViewOfFile(IntPtr section, uint access, uint high, uint low, IntPtr bytes);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool FlushViewOfFile(IntPtr address, IntPtr bytes);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool UnmapViewOfFile(IntPtr address);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool CloseHandle(IntPtr handle);

    // A writable view of a whole file. The one of .NET flushes when it is
    // closed, but most programs do not.
    sealed class View : IDisposable {
        IntPtr address;
        public View(FileStream f, long size) {
            IntPtr section = CreateFileMappingW(f.SafeFileHandle, IntPtr.Zero, 4, (uint)(size >> 32), (uint)size, null);
            if (section == IntPtr.Zero) throw new Win32Exception();
            address = MapViewOfFile(section, 2, 0, 0, IntPtr.Zero);
            int error = Marshal.GetLastWin32Error();
            CloseHandle(section);
            if (address == IntPtr.Zero) throw new Win32Exception(error);
        }
        public void Write(long at, byte[] data, int length) { Marshal.Copy(data, 0, new IntPtr(address.ToInt64() + at), length); }
        public void Read(long at, byte[] data, int length) { Marshal.Copy(new IntPtr(address.ToInt64() + at), data, 0, length); }
        public void Flush() { if (!FlushViewOfFile(address, IntPtr.Zero)) throw new Win32Exception(); }
        public void Dispose() {
            if (address != IntPtr.Zero && !UnmapViewOfFile(address)) throw new Win32Exception();
            address = IntPtr.Zero;
        }
    }

    // Views, ReadFile and WriteFile of several handles change and read one
    // file. A copy in memory says what is right. Small files matter as much
    // as large ones, since the driver usually keeps them elsewhere.
    static void MappedWrites(string t, string name) {
        Begin(name);
        string path = t + "views.bin";
        Random r = new Random(12);
        Func<FileStream> open = () => new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite | FileShare.Delete, 1);
        foreach (int start in new[] {100, 3000, 20000, 700000}) {
            List<byte> model = new List<byte>(Data(start, start));
            File.WriteAllBytes(path, model.ToArray());
            FileStream[] files = {open(), open()};
            View[] views = new View[2];
            int[] sizes = new int[2];
            Action<int> unmap = k => { if (views[k] != null) { views[k].Dispose(); views[k] = null; } };
            try {
                for (int i = 0; i < 900; ++i) {
                    int k = r.Next(2), kind = r.Next(16);
                    FileStream f = files[k];
                    if (views[k] == null && kind < 9) {
                        // A mapping can be larger than the file, which then grows.
                        int size = r.Next(4) == 0 && model.Count < 1200000 ? model.Count + r.Next(1, 50000) : model.Count;
                        views[k] = new View(f, size == model.Count ? 0 : size);
                        sizes[k] = size;
                        model.AddRange(new byte[size - model.Count]);
                    } else if (kind < 5) {
                        int length = Math.Min(sizes[k], r.Next(5) == 0 ? 1 + r.Next(60000) : 1 + r.Next(5000)), at = r.Next(sizes[k] - length + 1);
                        byte[] part = Data(i, length);
                        views[k].Write(at, part, length);
                        for (int j = 0; j < length; ++j) model[at + j] = part[j];
                    } else if (kind < 7) {
                        int length = Math.Min(sizes[k], 1 + r.Next(60000)), at = r.Next(sizes[k] - length + 1);
                        byte[] part = new byte[length];
                        views[k].Read(at, part, length);
                        for (int j = 0; j < length; ++j) Is(part[j] == model[at + j], "the view differs at " + (at + j) + " in step " + i + " from " + start);
                    } else if (kind == 7) {
                        views[k].Flush();
                        if (r.Next(3) == 0) f.Flush(true);
                    } else if (kind == 8) {
                        if (r.Next(3) == 0) unmap(k);
                    } else if (kind < 12) {
                        int length = r.Next(4) == 0 ? 1 + r.Next(200000) : 1 + r.Next(6000), at = r.Next(model.Count + 1);
                        byte[] part = new byte[length];
                        f.Position = at;
                        int count = f.Read(part, 0, length);
                        Is(count == Math.Min(length, model.Count - at), "read " + count + " bytes in step " + i);
                        for (int j = 0; j < count; ++j) Is(part[j] == model[at + j], "differs at " + (at + j) + " in step " + i + " from " + start);
                    } else if (kind < 14) {
                        int length = 1 + r.Next(r.Next(4) == 0 ? 150000 : 5000), at = r.Next(5) == 0 ? model.Count : r.Next(model.Count + 1);
                        if (at + length > 1300000) continue;
                        byte[] part = Data(i, length);
                        f.Position = at;
                        f.Write(part, 0, length);
                        int over = Math.Min(length, model.Count - at);
                        for (int j = 0; j < over; ++j) model[at + j] = part[j];
                        model.AddRange(part.Skip(over));
                    } else if (kind == 14) {
                        int size = r.Next(2) == 0 ? model.Count + r.Next(5000) : Math.Max(1, model.Count - r.Next(5000));
                        if (size < model.Count && (views[0] != null || views[1] != null)) {
                            Is(Fails(() => f.SetLength(size)) == 1224, "cut below a view");
                            continue;
                        }
                        f.SetLength(size);
                        if (size < model.Count) model.RemoveRange(size, model.Count - size);
                        else model.AddRange(new byte[size - model.Count]);
                    } else if (r.Next(3) == 0) {
                        // Without any handle, what the view changed has to stay.
                        unmap(0);
                        unmap(1);
                        foreach (FileStream old in files) old.Dispose();
                        if (r.Next(2) == 0) Same(path, model.ToArray());
                        files[0] = open();
                        files[1] = open();
                    }
                }
            } finally {
                unmap(0);
                unmap(1);
                foreach (FileStream f in files) f.Dispose();
            }
            Same(path, model.ToArray());
        }
        // A view outlives every handle and still changes the file.
        byte[] data = Data(3, 300000);
        File.WriteAllBytes(path, data);
        FileStream alone = open();
        View view = new View(alone, 0);
        alone.Dispose();
        byte[] late = Data(4, 100000);
        view.Write(50000, late, late.Length);
        Buffer.BlockCopy(late, 0, data, 50000, late.Length);
        Is(Fails(() => File.ReadAllBytes(path)) == 32, "opened without write sharing below a writable view");
        using (FileStream f = open()) {
            byte[] back = new byte[data.Length];
            Is(f.Read(back, 0, back.Length) == back.Length && back.SequenceEqual(data), "changed without a handle");
        }
        view.Dispose();
        Same(path, data);
        // What a view changed stays when the file is cut in the same page.
        using (FileStream f = open()) {
            using (View v = new View(f, 0)) v.Write(200000, Data(5, 50000), 50000);
            f.SetLength(230001);
        }
        Buffer.BlockCopy(Data(5, 50000), 0, data, 200000, 50000);
        Array.Resize(ref data, 230001);
        Same(path, data);
        // Unbuffered reads see what a view changed just before. A time that a
        // program sets is not overwritten by earlier changes.
        DateTime when = new DateTime(2021, 2, 3, 4, 5, 6, DateTimeKind.Utc);
        using (FileStream f = open()) {
            using (View v = new View(f, 0)) {
                v.Write(7, new byte[] {7}, 1);
                Is(Unbuffered(path)[7] == 7, "unbuffered read");
                v.Write(5000, new byte[] {8}, 1);
            }
            File.SetLastWriteTimeUtc(path, when);
            data[7] = 7;
            data[5000] = 8;
        }
        Same(path, data);
        Is(File.GetLastWriteTimeUtc(path) == when, "last write time " + File.GetLastWriteTimeUtc(path));
        File.Delete(path);
        Done();
    }

    // What a program writes to a view cannot be refused any more, so its
    // blocks have to be there even when others fill the volume.
    static void MappedHoles(string root, string t) {
        DriveInfo drive = new DriveInfo(root);
        if (drive.AvailableFreeSpace > 200 << 20) return; // Takes too long to fill.
        Begin("mapped holes on a full volume");
        string path = t + "holes.bin";
        int size = (int)(drive.AvailableFreeSpace / 3) & ~65535;
        // This one has all its blocks. Changing them still takes new ones.
        FileStream solid = new FileStream(t + "solid.bin", FileMode.Create, FileAccess.ReadWrite, FileShare.ReadWrite, 1);
        solid.Write(Data(7, 3000000), 0, 3000000);
        View solidView = new View(solid, 0);
        using (FileStream f = new FileStream(path, FileMode.Create, FileAccess.ReadWrite, FileShare.ReadWrite, 1)) {
            Is(Fails(() => new View(f, drive.TotalSize * 2).Dispose()) == 112, "a mapping that does not fit");
            f.SetLength(size);
            long before = drive.AvailableFreeSpace;
            using (View view = new View(f, 0)) {
                long kept = before - drive.AvailableFreeSpace;
                Is(kept >= size && kept < size + (2 << 20), "kept " + kept + " bytes for " + size);
                byte[] fill = Data(5, 1 << 20);
                using (FileStream other = new FileStream(t + "other.bin", FileMode.Create, FileAccess.Write, FileShare.None, 1))
                    Is(Fails(() => { for (int i = 0; i < 1000; ++i) other.Write(fill, 0, fill.Length); }) == 112, "the volume fills up");
                byte[] data = Data(6, size);
                view.Write(0, data, size);
                solidView.Write(0, Data(8, 3000000), 3000000);
                view.Flush();
                f.Flush(true);
                byte[] back = new byte[size];
                f.Position = 0;
                Is(f.Read(back, 0, size) == size && back.SequenceEqual(data), "contents");
            }
        }
        Same(path, Data(6, size));
        // A request that does not fit changes neither the file nor its pages.
        solid.Position = 3000000;
        Is(Fails(() => { for (int i = 0; i < 1000; ++i) solid.Write(Data(9, 1 << 20), 0, 1 << 20); }) == 112, "appending to a mapped file on a full volume");
        long length = solid.Length;
        Is((length - 3000000) % (1 << 20) == 0, "length " + length);
        solidView.Dispose();
        solid.Dispose();
        byte[] all = File.ReadAllBytes(t + "solid.bin");
        Is(all.Length == length && all.Take(3000000).SequenceEqual(Data(8, 3000000)), "the changed file");
        for (int at = 3000000; at < length; at += 1 << 20) Is(all.Skip(at).Take(1 << 20).SequenceEqual(Data(9, 1 << 20)), "appended at " + at);
        File.Delete(t + "solid.bin");
        File.Delete(path);
        File.Delete(t + "other.bin");
        using (SafeFileHandle volume = CreateFileW("\\\\.\\" + root.TrimEnd('\\'), 0x40000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) FlushFileBuffers(volume);
        Done();
    }

    [DllImport("winsqlite3.dll")]
    static extern int sqlite3_open(byte[] name, out IntPtr database);
    [DllImport("winsqlite3.dll")]
    static extern int sqlite3_close(IntPtr database);
    [DllImport("winsqlite3.dll")]
    static extern int sqlite3_busy_timeout(IntPtr database, int milliseconds);
    delegate int Row(IntPtr context, int columns, IntPtr values, IntPtr names);
    [DllImport("winsqlite3.dll")]
    static extern int sqlite3_exec(IntPtr database, byte[] text, Row row, IntPtr context, out IntPtr error);
    static string Sql(IntPtr database, string text) {
        string result = "";
        IntPtr error;
        Row row = (context, columns, values, names) => {
            result += Marshal.PtrToStringAnsi(Marshal.ReadIntPtr(values)) + ";";
            return 0;
        };
        int code = sqlite3_exec(database, Encoding.UTF8.GetBytes(text + "\0"), row, IntPtr.Zero, out error);
        Is(code == 0, "SQLite error " + code + " " + (error == IntPtr.Zero ? "" : Marshal.PtrToStringAnsi(error)) + " in " + text);
        return result;
    }

    // SQLite keeps the index of its write-ahead log in a writable mapping
    // that several connections share, and can read the database through one.
    static void Database(string t) {
        Begin("a database with a shared memory file");
        string path = t + "data.db";
        byte[] name = Encoding.UTF8.GetBytes(path + "\0");
        IntPtr first;
        Is(sqlite3_open(name, out first) == 0, "open");
        Is(Sql(first, "PRAGMA journal_mode=WAL") == "wal;", "write-ahead log");
        Sql(first, "PRAGMA mmap_size=268435456; CREATE TABLE t(id INTEGER PRIMARY KEY, worker INT, text BLOB); CREATE INDEX i ON t(worker, id);");
        List<Exception> errors = new List<Exception>();
        Thread[] threads = Enumerable.Range(0, 4).Select(id => new Thread(() => {
            try {
                IntPtr mine;
                Is(sqlite3_open(name, out mine) == 0, "open");
                sqlite3_busy_timeout(mine, 60000);
                Sql(mine, "PRAGMA mmap_size=268435456; PRAGMA wal_autocheckpoint=50;");
                for (int i = 0; i < 30; ++i) {
                    Sql(mine, "BEGIN IMMEDIATE; WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM n WHERE x < 20) INSERT INTO t(worker, text) SELECT " + id + ", randomblob(900) FROM n; " +
                        (i % 7 == 6 ? "DELETE FROM t WHERE id IN (SELECT id FROM t WHERE worker = " + id + " LIMIT 20); " : "") + "COMMIT;");
                    string count = Sql(mine, "SELECT count(*) FROM t WHERE worker = " + id);
                    Is(count == (i + 1 - (i + 1) / 7) * 20 + ";", "rows " + count + " in round " + i);
                }
                sqlite3_close(mine);
            } catch (Exception e) { lock (errors) errors.Add(e); }
        })).ToArray();
        foreach (Thread thread in threads) thread.Start();
        foreach (Thread thread in threads) thread.Join();
        if (errors.Count != 0) throw new Exception(step + ": " + errors[0]);
        Is(File.Exists(path + "-shm"), "no shared memory file");
        Is(Sql(first, "PRAGMA integrity_check") == "ok;", "integrity");
        Is(Sql(first, "SELECT count(*) FROM t") == 4 * 26 * 20 + ";", "all rows " + Sql(first, "SELECT count(*) FROM t"));
        Sql(first, "PRAGMA wal_checkpoint(TRUNCATE)");
        Is(sqlite3_close(first) == 0, "close");
        Is(sqlite3_open(name, out first) == 0 && Sql(first, "PRAGMA integrity_check") == "ok;" && Sql(first, "SELECT count(*) FROM t") == 4 * 26 * 20 + ";", "after opening again");
        sqlite3_close(first);
        Done();
    }

    // Windows keeps its own tables for each cached file and extends them when
    // the file grows. What they look like depends on the size at the start.
    static void Growing(string t) {
        Begin("growing files that are in the cache");
        foreach (int start in new[] {200000, 1500000, 2200000, 9000000}) {
            string path = t + "grow" + start;
            byte[] data = Data(start, start + 4000000), back = new byte[4096];
            using (FileStream f = new FileStream(path, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.ReadWrite, 1)) f.Write(data, 0, start);
            using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite, 1)) {
                Is(f.Read(back, 0, 4096) == 4096, "first read");
                for (int size = start; size < data.Length; size += 500000) {
                    f.Position = size;
                    f.Write(data, size, 500000);
                    f.Position = size - 2000;
                    Is(f.Read(back, 0, 4096) == 4096 && back.SequenceEqual(data.Skip(size - 2000).Take(4096)), "after growing from " + size);
                }
            }
            Same(path, data);
            File.Delete(path);
        }
        Done();
    }

    // Windows needs memory for all pages of a mapped file, even in a hole. When
    // that is too much, the file keeps its size, and everything goes on.
    static void Enormous(string t) {
        Begin("a mapped file that gets too large");
        string path = t + "enormous.bin";
        byte[] data = Data(41, 1000000), back = new byte[4096];
        File.WriteAllBytes(path, data);
        using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite, 1)) {
            Is(f.Read(back, 0, 4096) == 4096, "first read");
            using (MemoryMappedFile map = MemoryMappedFile.CreateFromFile(f, null, 0, MemoryMappedFileAccess.ReadWrite, null, HandleInheritability.None, true))
            using (MemoryMappedViewAccessor view = map.CreateViewAccessor(0, 65536)) {
                long size = data.Length;
                for (int bits = 36; bits <= 41; ++bits) {
                    try { f.SetLength(size = 1L << bits); }
                    catch (IOException) { size = f.Length; Is(size < 1L << bits, "length after an error"); }
                    // A write behind the end does the same.
                    long end = (1L << bits) + 5000;
                    try {
                        f.Position = end - 5000;
                        f.Write(data, 0, 5000);
                        size = end;
                    } catch (IOException) { }
                    Is(f.Length == size, "length " + f.Length + " instead of " + size);
                    byte now = (byte)bits;
                    view.Write(100 + bits, data[100 + bits] = now);
                    f.Position = 200 + bits;
                    f.Write(new[] {data[200 + bits] = now}, 0, 1);
                    f.Flush();
                    Is(view.ReadByte(200 + bits) == now, "the view shows the write");
                    f.Position = 0;
                    Is(f.Read(back, 0, 4096) == 4096 && back.SequenceEqual(data.Take(4096)), "read after " + bits + " bits");
                }
            }
            f.SetLength(data.Length);
        }
        Same(path, data);
        File.Delete(path);
        Done();
    }

    // Several handles read a file through the Windows cache, directly and
    // mapped, while it changes in every way. A copy in memory says what is right.
    static void Cached(string t, string name) {
        Begin(name);
        string path = t + "cached.bin";
        Random r = new Random(11);
        List<byte> model = new List<byte>(Data(21, 1500000));
        File.WriteAllBytes(path, model.ToArray());
        Func<FileStream> open = () => new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite | FileShare.Delete, 1);
        FileStream[] files = {open(), open(), open()};
        try {
            for (int i = 0; i < 5000; ++i) {
                FileStream f = files[r.Next(3)];
                int kind = r.Next(20);
                if (kind < 7) {
                    int length = r.Next(4) == 0 ? 1 + r.Next(9000) : r.Next(12) == 0 ? 1 + r.Next(300000) : 4096;
                    int at = r.Next(5) == 0 ? model.Count + r.Next(3) * r.Next(9000) : r.Next(model.Count + 1);
                    if (length == 4096 && r.Next(4) != 0) at &= ~4095;
                    if (at + length > 2600000) continue;
                    byte[] part = Data(i, length);
                    f.Position = at;
                    f.Write(part, 0, length);
                    if (at > model.Count) model.AddRange(new byte[at - model.Count]);
                    int over = Math.Min(length, model.Count - at);
                    for (int j = 0; j < over; ++j) model[at + j] = part[j];
                    model.AddRange(part.Skip(over));
                } else if (kind == 7) {
                    int size = r.Next(3) == 0 ? 200000 + r.Next(2300000) : Math.Max(200000, model.Count - r.Next(9000));
                    f.SetLength(size);
                    if (size < model.Count) model.RemoveRange(size, model.Count - size);
                    else model.AddRange(new byte[size - model.Count]);
                } else if (kind == 8 && r.Next(4) == 0) {
                    int k = r.Next(3);
                    files[k].Dispose();
                    files[k] = open();
                } else if (kind == 9 && r.Next(6) == 0) {
                    f.Flush(true);
                } else if (kind == 10 && r.Next(3) == 0) {
                    using (MemoryMappedFile map = MemoryMappedFile.CreateFromFile(f, null, 0, MemoryMappedFileAccess.Read, HandleInheritability.None, true))
                    using (MemoryMappedViewAccessor view = map.CreateViewAccessor(0, model.Count, MemoryMappedFileAccess.Read)) {
                        int length = 1 + r.Next(100000), at = r.Next(model.Count - length);
                        byte[] part = new byte[length];
                        view.ReadArray(at, part, 0, length);
                        for (int j = 0; j < length; ++j) Is(part[j] == model[at + j], "the view differs at " + (at + j) + " in step " + i);
                    }
                } else {
                    int length = kind < 16 ? 4096 : kind < 18 ? 1 + r.Next(131072) : 1 + r.Next(700000);
                    int at = r.Next(6) == 0 ? Math.Max(0, model.Count - r.Next(9000)) : r.Next(model.Count);
                    byte[] part = new byte[length];
                    f.Position = at;
                    int count = f.Read(part, 0, length);
                    Is(count == Math.Min(length, model.Count - at), "read " + count + " bytes at " + at + " of " + model.Count + " in step " + i);
                    for (int j = 0; j < count; ++j) Is(part[j] == model[at + j], "differs at " + (at + j) + " in step " + i);
                }
            }
        } finally { foreach (FileStream f in files) f.Dispose(); }
        Same(path, model.ToArray());
        File.Delete(path);
        Done();
    }

    // The driver sends 1 MiB at a time and does not wait for it. Each of these
    // threads ends right after its write. Others read that part at once, and some
    // pages change again while the disk takes them.
    static void Behind(string t) {
        Begin("large writes of threads that are gone");
        const int Page = 4096, Pages = 4096;
        string path = t + "behind.bin";
        byte[] data = Data(51, Pages * Page), buffer = new byte[64 * Page];
        File.WriteAllBytes(path, data);
        Random r = new Random(52);
        foreach (FileOptions options in new[] {FileOptions.None, (FileOptions)0x20000000})
        using (FileStream read = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1, options))
        using (FileStream write = new FileStream(path, FileMode.Open, FileAccess.Write, FileShare.ReadWrite, 1, options))
        for (int i = 0; i < 40; ++i) {
            int count = 256 + r.Next(1024), first = r.Next(Pages - count);
            byte[] part = Data(1000 + i, count * Page);
            Exception error = null;
            Action<int, byte[]> put = (page, bytes) => {
                write.Position = (long)page * Page;
                write.Write(bytes, 0, bytes.Length);
                Buffer.BlockCopy(bytes, 0, data, page * Page, bytes.Length);
            };
            Thread thread = new Thread(() => { try { put(first, part); } catch (Exception e) { error = e; } });
            thread.Start();
            thread.Join();
            if (error != null) throw new Exception(step + ": " + error);
            for (int k = 0; k < 30; ++k) {
                if (k % 3 == 0) put(first + r.Next(count), Data(5000 + 30 * i + k, Page));
                int pages = 1 + r.Next(64), from = first + r.Next(count - pages);
                read.Position = (long)from * Page;
                Is(read.Read(buffer, 0, pages * Page) == pages * Page, "short read");
                for (int j = 0; j < pages * Page; ++j) if (buffer[j] != data[from * Page + j]) throw new Exception(step + ": page " + (from + j / Page) + " differs in round " + i);
            }
            if (i % 10 == 9) write.Flush(true);
        }
        Same(path, data);
        File.Delete(path);
        Done();
    }

    // Each page repeats one number, which grows with every write, and has its
    // own number in front. A read that starts after a write has finished must
    // not see an older number. Unbuffered reads of single pages run beside each
    // other, every write moves the pages to other blocks, and frequent commits
    // replace the tables that lead there. If these reads are asynchronous, the
    // disk can write to their buffers, which begin on a page then.
    static void Versions(string t, string name, int pages, int readers, FileOptions options, bool saving = false) {
        Begin(name);
        const int Page = 4096;
        string path = t + "versions.bin";
        File.WriteAllBytes(path, new byte[pages * Page]);
        if (saving) using (FileStream f = new FileStream(path, FileMode.Open, FileAccess.Write)) Is(FlushFileBuffers(f.SafeFileHandle), "flush");
        int[] started = new int[pages], finished = new int[pages];
        List<Exception> errors = new List<Exception>();
        int writing = 2;
        long reads = 0;
        Func<FileAccess, FileStream> open = access => new FileStream(path, FileMode.Open, access, FileShare.ReadWrite, 1, access == FileAccess.Read ? options : saving ? FileOptions.WriteThrough : FileOptions.None);
        List<Thread> threads = new List<Thread>();
        for (int n = 0; n < 2 + readers; ++n) {
            int id = n;
            threads.Add(new Thread(() => {
                try {
                    Random r = new Random(100 + id);
                    byte[] buffer = new byte[100 * Page];
                    if (id < 2) {
                        using (FileStream f = open(FileAccess.ReadWrite))
                        for (int i = 0; i < (saving ? 1500 : 4000); ++i) {
                            int count = r.Next(8) == 0 ? 1 + r.Next(40) : 1, first = id * pages / 2 + r.Next(r.Next(2) == 0 ? 8 : pages / 2 - count);
                            for (int p = 0; p < count; ++p) {
                                int value = ++started[first + p];
                                for (int j = 4; j < Page; j += 4) Buffer.BlockCopy(BitConverter.GetBytes(value), 0, buffer, p * Page + j, 4);
                                Buffer.BlockCopy(BitConverter.GetBytes(first + p), 0, buffer, p * Page, 4);
                            }
                            f.Position = (long)first * Page;
                            f.Write(buffer, 0, count * Page);
                            for (int p = 0; p < count; ++p) Volatile.Write(ref finished[first + p], started[first + p]);
                            if (options != FileOptions.None && i % 20 == 0) f.Flush(true);
                        }
                    } else {
                        int[] least = new int[100];
                        // .NET would take the ends of these requests for those of its own, so not with its handles.
                        Request own = options == ((FileOptions)0x20000000 | FileOptions.Asynchronous) ? new Request() : null;
                        Func<SafeFileHandle> plain = () => { SafeFileHandle h = CreateFileW(path, 0x80000000, 3, IntPtr.Zero, 3, 0x60000000, IntPtr.Zero); Is(!h.IsInvalid, "open " + Marshal.GetLastWin32Error()); return h; };
                        FileStream f = own == null ? open(FileAccess.Read) : null;
                        SafeFileHandle handle = own == null ? null : plain();
                        try {
                            for (int i = 0; Volatile.Read(ref writing) != 0; ++i) {
                                int count = r.Next(10) == 0 ? 1 + r.Next(100) : r.Next(4) == 0 ? 16 : 1;
                                int first = r.Next(2) * pages / 2 + r.Next(r.Next(2) == 0 ? 8 : pages / 2 - count);
                                for (int p = 0; p < count; ++p) least[p] = Volatile.Read(ref finished[first + p]);
                                if (own != null) {
                                    own.Start(handle, (long)first * Page, count * Page, 0);
                                    int status = own.End();
                                    Is(status == 0, "status " + status.ToString("X8"));
                                    own.Copy(buffer, count * Page);
                                } else {
                                    f.Position = (long)first * Page;
                                    Is(f.Read(buffer, 0, count * Page) == count * Page, "short read");
                                }
                                for (int p = 0; p < count; ++p) {
                                    int value = BitConverter.ToInt32(buffer, p * Page + 4), page = BitConverter.ToInt32(buffer, p * Page);
                                    if (value != 0 && page != first + p) throw new Exception("page " + (first + p) + " shows page " + page + " in a read of " + count + " from " + first);
                                    if (value < least[p]) throw new Exception("page " + (first + p) + " shows version " + value + " after " + least[p] + " in a read of " + count + " from " + first);
                                    if (value > Volatile.Read(ref started[first + p])) throw new Exception("page " + (first + p) + " shows a wrong version " + value);
                                    for (int j = 8; j < Page; j += 4) if (BitConverter.ToInt32(buffer, p * Page + j) != value) throw new Exception("page " + (first + p) + " is torn");
                                }
                                Interlocked.Increment(ref reads);
                                if (i % 500 != 499) continue;
                                if (own == null) { f.Dispose(); f = open(FileAccess.Read); }
                                else { handle.Dispose(); handle = plain(); }
                            }
                        } finally { if (f != null) f.Dispose(); if (handle != null) handle.Dispose(); if (own != null) own.Dispose(); }
                    }
                } catch (Exception e) { lock (errors) errors.Add(e); }
                finally { if (id < 2) Interlocked.Decrement(ref writing); }
            }));
        }
        foreach (Thread thread in threads) thread.Start();
        foreach (Thread thread in threads) thread.Join();
        if (errors.Count != 0) throw new Exception(step + ": " + errors[0]);
        Is(reads > 1000, "only " + reads + " reads");
        File.Delete(path);
        Done();
    }

    // One request on a handle for asynchronous I/O, with a buffer that Windows can write to at any time.
    sealed class Request : IDisposable {
        public const int Room = 1 << 20, Ended = unchecked((int)0xC0000011), Cancelled = unchecked((int)0xC0000120), Locked = unchecked((int)0xC0000054), Closed = unchecked((int)0xC0000128);
        readonly ManualResetEvent done = new ManualResetEvent(false);
        readonly IntPtr memory = VirtualAlloc(IntPtr.Zero, (IntPtr)(Room + 8192), 0x3000, 4);
        public long At;
        public int Length, Error, Skip;
        public void Start(SafeFileHandle file, long at, int length, int skip) {
            Skip = skip;
            Error = ReadFile(file, memory + skip, length, IntPtr.Zero, Prepare(at, length)) ? 0 : Marshal.GetLastWin32Error();
        }
        // At the end of the file if at is -1.
        public void Write(SafeFileHandle file, long at, byte[] data) {
            Marshal.Copy(data, 0, memory, data.Length);
            Error = WriteFile(file, memory, data.Length, IntPtr.Zero, Prepare(at, data.Length)) ? 0 : Marshal.GetLastWin32Error();
        }
        IntPtr Prepare(long at, int length) {
            At = at; Length = length;
            done.Reset();
            IntPtr where = memory + Room + 4096;
            for (int i = 0; i < 32; i += 8) Marshal.WriteInt64(where, i, i == 0 ? 0x103 : i == 16 ? at : i == 24 ? done.SafeWaitHandle.DangerousGetHandle().ToInt64() : 0);
            return where;
        }
        public bool IsWhole { get { return Marshal.ReadInt64(memory, Room + 4096 + 8) == Length; } }
        public bool IsDone { get { return (Error != 0 && Error != 997) || done.WaitOne(0); } }
        public int End() {
            if (Error != 0 && Error != 997) return Error == 38 ? Ended : Error == 33 ? Locked : Error == 995 ? Cancelled : unchecked((int)0xC0070000) | Error;
            Is(done.WaitOne(60000), "a request at " + At + " does not end");
            return Marshal.ReadInt32(memory, Room + 4096);
        }
        public void Copy(byte[] to, int count) {
            Is(Marshal.ReadInt64(memory, Room + 4096 + 8) == count, "short read");
            Marshal.Copy(memory + Skip, to, 0, count);
        }
        // As End, and compares what it has read.
        public int Finish(byte[] data) {
            int status = End(), count = (int)Marshal.ReadInt64(memory, Room + 4096 + 8);
            if (status < 0) return status;
            Is(count == Math.Min(Length, data.Length - At), "read " + count + " of " + Length + " bytes at " + At + " of " + data.Length);
            byte[] part = new byte[count];
            Marshal.Copy(memory + Skip, part, 0, count);
            for (int i = 0; i < count; ++i) if (part[i] != data[At + i]) Is(false, "differs at " + (At + i) + " in a read of " + Length + " from " + At);
            return 0;
        }
        public void Dispose() { done.Dispose(); VirtualFree(memory, IntPtr.Zero, 0x8000); }
    }

    // The checkpoints on the disk itself. One counts once its last block is there,
    // which has the same number as the first.
    sealed class Checkpoints : IDisposable {
        readonly FileStream disk;
        readonly int block;
        readonly long first, volume;
        readonly IntPtr memory = Marshal.AllocHGlobal(4096);
        public Checkpoints(string device, long start) {
            volume = start;
            disk = Raw(device, FileAccess.Read);
            byte[] super = Read(disk, start, 4096);
            block = 1 << BitConverter.ToInt32(super, 1024 + 16);
            first = start + BitConverter.ToUInt32(super, 1024 + 76) * (long)block;
        }
        long Look() {
            long newest = 0;
            for (int i = 0; i < 2; ++i) {
                long at = first + i * 512L * block;
                byte[] head = Read(disk, at, 4096);
                int count = BitConverter.ToInt32(head, 136);
                long number = BitConverter.ToInt64(head, 0);
                if (count > 1 && count <= 512 && BitConverter.ToInt64(Read(disk, at + (count - 1L) * block, 4096), 0) == number) newest = Math.Max(newest, number);
            }
            return newest;
        }
        // The driver may write both of them while this reads.
        public long Newest() {
            for (long last = Look(), now;; last = now) if ((now = Look()) == last && now != 0) return now;
        }
        // Whether the disk has this part of a file, in the blocks that the file has now.
        public bool Holds(SafeFileHandle file, long at, byte[] part) {
            for (int done = 0, count; done < part.Length; done += count) {
                int got;
                long cluster = (at + done) / block, within = (at + done) % block;
                count = (int)Math.Min(part.Length - done, block - within);
                Marshal.WriteInt64(memory, cluster);
                Is(DeviceIoControl(file, 0x90073, memory, 8, memory, 4096, out got, IntPtr.Zero) || Marshal.GetLastWin32Error() == 234, "places " + Marshal.GetLastWin32Error());
                long from = Marshal.ReadInt64(memory, 8), place = Marshal.ReadInt64(memory, 24);
                if (place < 0) return false;
                byte[] raw = Read(disk, volume + (place + cluster - from) * block, block);
                for (int i = 0; i < count; ++i) if (raw[within + i] != part[done + i]) return false;
            }
            return true;
        }
        public void Dispose() { disk.Dispose(); Marshal.FreeHGlobal(memory); }
    }

    // When a request to save something ends, it has to be on the disk. New contents
    // for blocks that the last checkpoint has go there at once. Everything else
    // takes a checkpoint, and requests that are open at the same time share it.
    public static void Saves(string root, string device, long start) {
        Begin("what programs save is on the disk, with few checkpoints");
        const uint Direct = 0x20000000, Async = 0x40000000, Through = 0x80000000;
        const int Threads = 16, Each = 40, Open = 32, Room = 32 * 4096;
        string path = root + "saves.bin", log = root + "saves.log";
        byte[] data = Data(41, Threads * Room);
        File.WriteAllBytes(path, data);
        File.WriteAllBytes(log, new byte[0]);
        Action<FileStream> flush = file => Is(FlushFileBuffers(file.SafeFileHandle), "flush " + Marshal.GetLastWin32Error());
        using (FileStream file = new FileStream(path, FileMode.Open, FileAccess.Write, FileShare.ReadWrite, 1)) flush(file);
        Func<string, uint, SafeFileHandle> open = (name, flags) => {
            SafeFileHandle file = CreateFileW(name, 0xC0000000, 7, IntPtr.Zero, 3, flags, IntPtr.Zero);
            Is(!file.IsInvalid, "open " + Marshal.GetLastWin32Error());
            return file;
        };
        // Returns the number of checkpoints that the threads needed.
        Func<int, Action<int, Checkpoints>, long> run = (threads, work) => {
            Exception error = null;
            using (Checkpoints disk = new Checkpoints(device, start)) {
                long before = disk.Newest();
                Thread[] all = Enumerable.Range(0, threads).Select(id => new Thread(() => {
                    try { using (Checkpoints own = new Checkpoints(device, start)) work(id, own); } catch (Exception e) { error = e; }
                })).ToArray();
                foreach (Thread thread in all) thread.Start();
                foreach (Thread thread in all) thread.Join();
                if (error != null) throw new Exception(error.Message, error);
                return disk.Newest() - before;
            }
        };
        // Every thread has a part of the file for itself, or a file that grows.
        Action<int, Checkpoints, bool, bool> save = (id, disk, through, grows) => {
            Random r = new Random(id);
            string own = path + id;
            MemoryStream all = new MemoryStream();
            using (FileStream file = new FileStream(grows ? own : path, grows ? FileMode.Create : FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete, 1, through ? FileOptions.WriteThrough : FileOptions.None))
            for (int i = 0; i < Each; ++i) {
                byte[] part = new byte[1 + r.Next(9000)];
                r.NextBytes(part);
                int at = grows ? (int)all.Length : id * Room + r.Next(Room - part.Length);
                if (grows) all.Write(part, 0, part.Length);
                else Buffer.BlockCopy(part, 0, data, at, part.Length);
                long before = disk.Newest();
                file.Position = at;
                file.Write(part, 0, part.Length);
                if (!through) flush(file);
                Is(disk.Newest() > before || (!grows && disk.Holds(file.SafeFileHandle, at, part)), (through ? "a write" : "a flush") + " ended before the checkpoint " + (before + 1));
            }
            if (!grows) return;
            Same(own, all.ToArray());
            File.Delete(own);
        };
        Request[] all32 = Enumerable.Range(0, Open).Select(x => new Request()).ToArray();
        int pending = 0;
        byte[][] parts = null;
        Action<SafeFileHandle, int> begin = (file, seed) => {
            parts = Enumerable.Range(0, Open).Select(k => Data(seed + k, 4096)).ToArray();
            for (int k = 0; k < Open; ++k) {
                int at = (k * 16 + seed % 16) * 4096;
                Buffer.BlockCopy(parts[k], 0, data, at, 4096);
                all32[k].Write(file, at, parts[k]);
                Is(all32[k].Error == 0 || all32[k].Error == 997, "an asynchronous write returned " + all32[k].Error);
                if (all32[k].Error == 997) ++pending;
            }
        };
        try {
            long alone = run(1, (id, disk) => save(id, disk, true, true));
            long written = run(Threads, (id, disk) => save(id, disk, true, true));
            long flushed = run(Threads, (id, disk) => save(id, disk, false, true));
            long placed = run(1, (id, disk) => save(id, disk, true, false)) + run(1, (id, disk) => save(id, disk, false, false)) +
                run(Threads, (id, disk) => save(id, disk, true, false)) + run(Threads, (id, disk) => save(id, disk, false, false));
            long open32 = run(1, (id, disk) => {
                for (int i = 0; i < 20; ++i) using (SafeFileHandle file = open(path, Async | Through | (i % 2 == 0 ? Direct : 0))) {
                    long before = disk.Newest();
                    begin(file, 10000 + 100 * i + i % 16);
                    for (int k = 0; k < Open; ++k) {
                        Request q = all32[k];
                        Is(q.End() == 0 && q.IsWhole, "status " + q.End().ToString("X8") + " of an asynchronous write");
                        Is(disk.Newest() > before || disk.Holds(file, q.At, parts[k]), "an asynchronous write ended before the checkpoint " + (before + 1));
                    }
                }
            });
            // At the end of a file, each finds its own place.
            long longer = run(1, (id, disk) => {
                using (SafeFileHandle file = open(log, Async | Through)) for (int i = 0; i < 10; ++i) {
                    long before = disk.Newest();
                    for (int k = 0; k < Open; ++k) all32[k].Write(file, -1, BitConverter.GetBytes(i * Open + k));
                    foreach (Request q in all32) {
                        Is(q.End() == 0 && q.IsWhole, "status " + q.End().ToString("X8") + " at the end of the file");
                        Is(disk.Newest() > before, "a write at the end of a file ended before the checkpoint " + (before + 1));
                    }
                }
            });
            byte[] numbers = File.ReadAllBytes(log);
            Is(numbers.Length == 40 * Open && Enumerable.Range(0, 10 * Open).Select(i => BitConverter.ToInt32(numbers, 4 * i)).Distinct().Count() == 10 * Open, "writes at the end of the file are missing");
            Console.WriteLine("       {0} checkpoints for {1} writes to a file that grows, {2} and {3} for {4} of {5} threads, {6} for {7} that change in place, {8} and {9} for {10} and {11} asynchronous ones, {12} of them pending",
                alone, Each, written, flushed, Threads * Each, Threads, placed, 2 * (Threads + 1) * Each, open32, longer, 20 * Open, 10 * Open, pending);
            Is(written < Threads * Each / 4 && flushed < Threads * Each / 4, "the threads do not share checkpoints");
            Is(longer < 10 * Open / 4 && pending > 10 * Open, "asynchronous writes do not share checkpoints");
            // There is one every few seconds for the times of the file.
            Is(placed < 2 * (Threads + 1) * Each / 20 && open32 < 20, "contents do not change in place");
            // A flush saves all that was there before, also what a program changed through memory.
            using (Checkpoints disk = new Checkpoints(device, start))
            using (FileStream file = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite, 1)) {
                byte[] part = Data(77, 5000);
                flush(file);
                for (int i = 0; i < 10; ++i) {
                    long before = disk.Newest();
                    string other = root + "saves of another file";
                    if (i % 2 == 0) File.WriteAllBytes(other, part);
                    else File.Delete(other);
                    file.Position = 12345 * i;
                    file.Write(part, 0, part.Length);
                    Buffer.BlockCopy(part, 0, data, 12345 * i, part.Length);
                    flush(file);
                    Is(disk.Newest() > before, "a flush leaves out another file");
                }
                using (MemoryMappedFile map = MemoryMappedFile.CreateFromFile(file, null, 0, MemoryMappedFileAccess.ReadWrite, null, HandleInheritability.None, true))
                using (MemoryMappedViewAccessor view = map.CreateViewAccessor()) for (int i = 0; i < 20; ++i) {
                    int at = 9999 * i;
                    part = Data(200 + i, 1 + 700 * i);
                    long before = disk.Newest();
                    view.WriteArray(at, part, 0, part.Length);
                    Buffer.BlockCopy(part, 0, data, at, part.Length);
                    flush(file);
                    Is(disk.Newest() > before || disk.Holds(file.SafeFileHandle, at, part), "a flush leaves out what changed in memory");
                }
            }
            Same(path, data);
            // Whoever waits for them can disappear, and other changes need the disk, too.
            bool end = false;
            Exception wrong = null;
            Thread others = new Thread(() => {
                try {
                    for (int i = 0; !end; ++i) {
                        string one = root + "saves " + i % 5, two = one + " moved";
                        File.WriteAllBytes(one, Data(i, 5000));
                        File.Move(one, two);
                        using (FileStream file = new FileStream(two, FileMode.Open, FileAccess.Write, FileShare.None, 1, FileOptions.WriteThrough)) file.SetLength(i % 9000);
                        File.Delete(two);
                    }
                } catch (Exception e) { wrong = e; }
            });
            others.Start();
            try {
                for (int i = 0; i < 30; ++i) {
                    SafeFileHandle file = open(path, Async | Through | (i % 2 == 0 ? Direct : 0));
                    if (i % 3 == 0) {
                        begin(file, 20000 + 100 * i);
                        file.Dispose();
                    } else if (i % 3 == 1) {
                        begin(file, 20000 + 100 * i);
                        CancelIoEx(file, IntPtr.Zero);
                    } else {
                        Thread thread = new Thread(() => { try { begin(file, 20000 + 100 * i); } catch (Exception e) { wrong = e; } });
                        thread.Start();
                        thread.Join();
                    }
                    // The data is in the volume already, so it does not stop any more.
                    foreach (Request q in all32) Is(q.End() == 0 && q.IsWhole, "status " + q.End().ToString("X8") + " of a write that nobody waited for");
                    file.Dispose();
                }
            } finally { end = true; others.Join(); }
            if (wrong != null) throw new Exception(wrong.Message, wrong);
            // A range that somebody else has locked.
            using (SafeFileHandle file = open(path, Async | Through))
            using (FileStream owner = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite | FileShare.Delete, 1)) {
                owner.Lock(4096, 4096);
                all32[0].Write(file, 4096, new byte[4096]);
                Is(all32[0].End() == Request.Locked, "status " + all32[0].End().ToString("X8") + " for a locked range");
                owner.Unlock(4096, 4096);
            }
            Same(path, data);
        } finally {
            foreach (Request q in all32) q.Dispose();
            File.Delete(path);
            File.Delete(log);
        }
        Done();
    }

    static void Overlapping(string t, string name) {
        Begin(name);
        const uint Direct = 0x20000000, Async = 0x40000000;
        string path = t + "overlapping.bin";
        byte[] data = Data(31, 9000001);
        Random r = new Random(5);
        File.WriteAllBytes(path, data);
        Func<uint, SafeFileHandle> open = flags => {
            SafeFileHandle file = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, Async | flags, IntPtr.Zero);
            Is(!file.IsInvalid, "open " + Marshal.GetLastWin32Error());
            return file;
        };
        // Whole sectors without the cache. Not every buffer begins on a page.
        Action<Request, SafeFileHandle, bool> start = (q, file, direct) => {
            int length = r.Next(6) == 0 ? 1 + r.Next(Request.Room) : r.Next(3) == 0 ? 65536 : 4096, at = r.Next(20) == 0 ? data.Length - r.Next(9000) : r.Next(data.Length);
            if (direct) { length = (length + 4095) & ~4095; at &= ~4095; }
            q.Start(file, at, length, r.Next(4) == 0 ? direct ? 512 : 1 + r.Next(4095) : 0);
        };
        Request[] all = Enumerable.Range(0, 64).Select(x => new Request()).ToArray();
        int pending = 0, ready = 0, still = 0, cancelled = 0;
        try {
            using (SafeFileHandle cached = open(0), direct = open(Direct))
            using (FileStream writer = new FileStream(path, FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete, 1))
            for (int i = 0; i < 150; ++i) {
                // Some blocks move, and some of them still wait in memory.
                for (int k = 0; k < 6; ++k) {
                    byte[] part = Data(1000 + i * 6 + k, 1 + r.Next(9000));
                    int at = r.Next(data.Length - part.Length);
                    writer.Position = at;
                    writer.Write(part, 0, part.Length);
                    Buffer.BlockCopy(part, 0, data, at, part.Length);
                }
                int count = i % 3 == 0 ? 64 : 1 + r.Next(64), fresh = 0;
                bool whole = i % 2 == 0;
                // The first 256 of these blocks go to the disk, and the rest waits. Single reads need both.
                if (whole) {
                    byte[] part = Data(5000 + i, 300 * 4096);
                    fresh = r.Next((data.Length - part.Length) / 4096) * 4096;
                    writer.Position = fresh;
                    writer.Write(part, 0, part.Length);
                    Buffer.BlockCopy(part, 0, data, fresh, part.Length);
                }
                for (int k = 0; k < count; ++k) {
                    if (whole && k < 16) all[k].Start(direct, fresh + 4096 * r.Next(300 - 64), 4096 * (1 + r.Next(64)), 0);
                    else start(all[k], whole ? direct : cached, whole);
                    if (!whole) continue;
                    // What still waits to be written is in memory, and its reader gets it at once.
                    Is(all[k].Error == 997 || all[k].Error == 0, "a request at " + all[k].At + " returned " + all[k].Error);
                    if (all[k].Error == 0) ++ready; else ++pending;
                }
                still += all.Take(count).Count(q => !q.IsDone);
                for (int k = 0; k < count; ++k) Is(all[k].Finish(data) == 0, "status " + all[k].Finish(data).ToString("X8"));
                all[0].Start(whole ? direct : cached, (data.Length + 4096L * r.Next(3) + 4095) & ~4095, 4096, 0);
                Is(all[0].Finish(data) == Request.Ended, "a read behind the end returned " + all[0].Finish(data).ToString("X8"));
            }
            Is(pending > ready && still > pending / 20, pending + " requests were pending, " + ready + " were not, and only " + still + " were still open after the last one was made");
            // Cancelled requests end soon, and the handle still works.
            using (SafeFileHandle file = open(Direct)) for (int i = 0; i < 60; ++i) {
                foreach (Request q in all) start(q, file, true);
                if (i % 2 == 0) CancelIoEx(file, IntPtr.Zero); else for (int k = 0; k < 64; k += 2) Is(CancelIoEx(file, IntPtr.Zero) || Marshal.GetLastWin32Error() == 1168, "cancel");
                foreach (Request q in all) { int status = q.Finish(data); Is(status == 0 || status == Request.Cancelled, "status " + status.ToString("X8") + " after a cancel"); if (status != 0) ++cancelled; }
            }
            // A handle that is closed meanwhile, where NTFS does not finish all of them either, and a thread that ends.
            for (int i = 0; i < 60; ++i) {
                SafeFileHandle file = open(i % 2 == 0 ? Direct : 0);
                foreach (Request q in all) start(q, file, i % 2 == 0);
                file.Dispose();
                foreach (Request q in all) { int status = q.Finish(data); Is(status == 0 || status == Request.Closed, "status " + status.ToString("X8") + " after the handle was closed"); }
            }
            for (int i = 0; i < 30; ++i) using (SafeFileHandle file = open(Direct)) {
                Exception error = null;
                Thread thread = new Thread(() => { try { foreach (Request q in all) start(q, file, true); } catch (Exception e) { error = e; } });
                thread.Start(); thread.Join();
                if (error != null) throw error;
                foreach (Request q in all) { int status = q.Finish(data); Is(status == 0 || status == Request.Cancelled, "status " + status.ToString("X8") + " after the thread ended"); }
            }
            // A range that somebody else has locked.
            using (SafeFileHandle cached = open(0), direct = open(Direct))
            using (FileStream owner = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite | FileShare.Delete, 1)) {
                owner.Lock(1048576, 8192);
                for (int i = 0; i < 64; ++i) all[i].Start(i % 2 == 0 ? cached : direct, 1048576 - 65536 + 4096 * i, 4096, 0);
                for (int i = 0; i < 64; ++i) Is(all[i].Finish(data) == (i == 16 || i == 17 ? Request.Locked : 0), "status " + all[i].Finish(data).ToString("X8") + " at block " + i + " around a lock");
                owner.Unlock(1048576, 8192);
            }
            // The file gets shorter meanwhile. Each read ends with data or behind the end.
            using (SafeFileHandle cached = open(0), direct = open(Direct))
            using (FileStream writer = new FileStream(path, FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete, 1))
            for (int i = 0; i < 60; ++i) {
                long size = data.Length / 64 * (64 - i);
                for (int k = 0; k < 64; ++k) all[k].Start(k % 2 == 0 ? cached : direct, Math.Max(0, size / 4096 - 1 - k) * 4096, 4096, 0);
                writer.SetLength(data.Length / 64 * (63 - i));
                foreach (Request q in all) {
                    int status = q.End();
                    Is(status >= 0 || status == Request.Ended, "status " + status.ToString("X8") + " while the file gets shorter");
                }
            }
            // All of that did not keep the file.
            new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.None).Dispose();
            File.Delete(path);
            Is(!File.Exists(path), "the file is still there");
        } finally { foreach (Request q in all) q.Dispose(); }
        Console.WriteLine("       {0} pending, {1} at once, {2} still open after the last, {3} cancelled", pending, ready, still, cancelled);
        Done();
    }

    static void Space(string root, string t) {
        Begin("free space");
        DriveInfo drive = new DriveInfo(root);
        long before = drive.AvailableFreeSpace;
        Is(before > 0 && before < drive.TotalSize, "free space " + before);
        File.WriteAllBytes(t + "space.bin", new byte[8 << 20]);
        long used = before - drive.AvailableFreeSpace;
        Is(used >= 8 << 20 && used < 24 << 20, "used " + used);
        File.Delete(t + "space.bin");
        // The space of deleted files comes back with the next checkpoint.
        using (SafeFileHandle volume = CreateFileW("\\\\.\\" + root.TrimEnd('\\'), 0x40000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) FlushFileBuffers(volume);
        Is(before - drive.AvailableFreeSpace <= 16 << 20, "not given back " + (before - drive.AvailableFreeSpace));
        // Fill the volume. The files that fit stay whole.
        int n = 0;
        byte[] data = Data(77, 4 << 20);
        try { for (; n < 2000; ++n) File.WriteAllBytes(t + "fill" + n, data); }
        catch (IOException e) { Is((Marshal.GetHRForException(e) & 0xFFFF) == 112, "disk full: " + e.Message); }
        Is(n > 0 && n < 2000, "files until full: " + n);
        Is(((long)n + 2) * data.Length > before * 9 / 10, "only " + n + " files, free before " + before);
        // Files still change on a full volume, as a whole and in small parts.
        byte[] other = Data(78, 4 << 20);
        for (int i = 0; i < n; i += 3) File.WriteAllBytes(t + "fill" + i, other);
        Random r = new Random(7);
        byte[] parts = (byte[])data.Clone();
        using (FileStream f = new FileStream(t + "fill1", FileMode.Open, FileAccess.ReadWrite, FileShare.None, 1))
            for (int i = 0; i < 3000 && n > 1; ++i) {
                byte[] part = Data(i, r.Next(1, 9000));
                int at = r.Next(parts.Length - part.Length);
                f.Position = at;
                f.Write(part, 0, part.Length);
                Buffer.BlockCopy(part, 0, parts, at, part.Length);
            }
        for (int i = 0; i < n; ++i) Same(t + "fill" + i, i % 3 == 0 ? other : i == 1 ? parts : data);
        for (int i = 0; i <= n; ++i) File.Delete(t + "fill" + i);
        using (SafeFileHandle volume = CreateFileW("\\\\.\\" + root.TrimEnd('\\'), 0x40000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) FlushFileBuffers(volume);
        Is(drive.AvailableFreeSpace > before / 2, "after deleting " + drive.AvailableFreeSpace + " of " + before);
        Done();
    }

    // Free blocks everywhere between those in use, but no free segment. New
    // files need nodes, which cannot go to segments with data. The driver has
    // to move blocks together first.
    static void Fragments(string root, string t) {
        DriveInfo drive = new DriveInfo(root);
        if (drive.AvailableFreeSpace > 200 << 20) return; // Takes too long to fill.
        Begin("a fragmented volume takes new files");
        string folder = t + "pieces\\";
        Directory.CreateDirectory(folder);
        int n = 0;
        try { for (; n < 5000; ++n) File.WriteAllBytes(folder + n, Data(n, 60000)); }
        catch (IOException e) { Is((Marshal.GetHRForException(e) & 0xFFFF) == 112, "disk full: " + e.Message); }
        Is(n > 300 && n < 5000, "files until full: " + n);
        for (int i = 0; i <= n; ++i) if (i % 3 != 0 || i == n) File.Delete(folder + i);
        using (SafeFileHandle volume = CreateFileW("\\\\.\\" + root.TrimEnd('\\'), 0x40000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) FlushFileBuffers(volume);
        // Each of these files is one node.
        uint sectors, bytes, unused, total;
        Is(GetDiskFreeSpaceW(root, out sectors, out bytes, out unused, out total), "block size");
        long free = drive.AvailableFreeSpace;
        Is(free > (long)n * 30000, "only " + free + " free after deleting files");
        int small = (int)(free / 4 / (sectors * bytes));
        for (int i = 0; i < small; ++i) File.WriteAllBytes(folder + "small" + i, Data(i, 100));
        byte[] large = Data(5, (int)(drive.AvailableFreeSpace / 2));
        File.WriteAllBytes(folder + "large", large);
        for (int i = 0; i < n; i += 3) Same(folder + i, Data(i, 60000));
        for (int i = 0; i < small; ++i) Same(folder + "small" + i, Data(i, 100));
        Same(folder + "large", large);
        Directory.Delete(folder, true);
        using (SafeFileHandle volume = CreateFileW("\\\\.\\" + root.TrimEnd('\\'), 0x40000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) FlushFileBuffers(volume);
        Done();
    }

    // In how many places on the volume the contents of a file are.
    static int Pieces(string path) {
        int count = 0;
        long next = 0, last = -1;
        IntPtr memory = Marshal.AllocHGlobal(65536);
        try {
            using (SafeFileHandle h = CreateFileW(path, 0x80000000, 7, IntPtr.Zero, 3, 0, IntPtr.Zero))
            for (bool more = true; more;) {
                int got;
                Marshal.WriteInt64(memory, next);
                more = !DeviceIoControl(h, 0x90073, memory, 8, memory, 65536, out got, IntPtr.Zero);
                Is(!more || Marshal.GetLastWin32Error() == 234, "error " + Marshal.GetLastWin32Error() + " for the places of " + path);
                long start = Marshal.ReadInt64(memory, 8);
                for (int i = 0, n = Marshal.ReadInt32(memory); i < n; ++i) {
                    next = Marshal.ReadInt64(memory, 16 + 16 * i);
                    long at = Marshal.ReadInt64(memory, 24 + 16 * i);
                    if (at != last) ++count;
                    last = at + next - start;
                    start = next;
                }
            }
        } finally {
            Marshal.FreeHGlobal(memory);
        }
        return count;
    }

    // Once nobody has used the volume for ten seconds, the driver empties
    // segments. After that, a large file needs only a few places. Windows
    // opens the volume itself in the meantime, which does not use it. Without
    // the right to write attributes, that would not reach the file system.
    static void Quiet(string root, string t) {
        DriveInfo drive = new DriveInfo(root);
        if (drive.AvailableFreeSpace > 200 << 20) return; // Takes too long to fill.
        Begin("a quiet volume is cleaned");
        string folder = t + "quiet\\";
        Directory.CreateDirectory(folder);
        Action flush = () => {
            using (SafeFileHandle volume = CreateFileW("\\\\.\\" + root.TrimEnd('\\'), 0x40000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) FlushFileBuffers(volume);
        };
        int n = 0;
        try { for (; n < 5000; ++n) File.WriteAllBytes(folder + n, Data(n, 60000)); }
        catch (IOException e) { Is((Marshal.GetHRForException(e) & 0xFFFF) == 112, "disk full: " + e.Message); }
        for (int i = 0; i <= n; ++i) if (i % 4 != 0 || i == n) File.Delete(folder + i);
        flush();
        uint sectors, bytes, unused, total;
        Is(GetDiskFreeSpaceW(root, out sectors, out bytes, out unused, out total), "block size");
        byte[] large = Data(6, (int)Math.Min(4 * 512 * sectors * bytes, drive.AvailableFreeSpace / 4)); // Four segments.
        File.WriteAllBytes(folder + "large", large);
        int before = Pieces(folder + "large"), after = before;
        // With larger blocks, a volume this small has too few segments for that.
        Func<bool> clean = () => sectors * bytes > 4096 || (before > 3 * after && after <= 8);
        // The driver rests longer than it works, so a busy PC needs more time.
        for (int i = 0; i < 3 && (i == 0 || !clean()); ++i) {
            File.Delete(folder + "large");
            flush();
            for (int s = 0; s < 10; ++s) {
                using (SafeFileHandle volume = CreateFileW("\\\\.\\" + root.TrimEnd('\\'), 0x180, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) Is(!volume.IsInvalid, "open the volume");
                Thread.Sleep(3000);
            }
            File.WriteAllBytes(folder + "large", large);
            after = Pieces(folder + "large");
        }
        Is(clean(), "a large file is in " + before + " places before and in " + after + " after a pause");
        Same(folder + "large", large);
        for (int i = 0; i < n; i += 4) Same(folder + i, Data(i, 60000));
        Directory.Delete(folder, true);
        flush();
        Done();
    }

    static void Copies(string t, string work) {
        Begin("copies of real files");
        string source = Environment.SystemDirectory + "\\WindowsPowerShell\\v1.0", target = t + "copy";
        int copied = 0;
        long bytes = 0, limit = Math.Min(40 << 20, new DriveInfo(t.Substring(0, 3)).AvailableFreeSpace / 3);
        foreach (string file in Directory.GetFiles(source, "*", SearchOption.AllDirectories)) {
            string to = target + file.Substring(source.Length);
            if (bytes > limit) break;
            Directory.CreateDirectory(Path.GetDirectoryName(to));
            File.Copy(file, to);
            Is(Hash(file) == Hash(to) && File.GetLastWriteTimeUtc(file) == File.GetLastWriteTimeUtc(to), to);
            bytes += new FileInfo(to).Length;
            ++copied;
        }
        Is(copied > 50, copied + " files");
        Done();
    }

    static void Threads(string t, string work) {
        Begin("eight threads");
        string top = t + "threads";
        Directory.CreateDirectory(top);
        List<Exception> errors = new List<Exception>();
        Thread[] threads = new Thread[8];
        for (int n = 0; n < threads.Length; ++n) {
            int id = n;
            threads[n] = new Thread(() => {
                try {
                    Random r = new Random(id);
                    string mine = top + "\\" + id;
                    Directory.CreateDirectory(mine);
                    for (int i = 0; i < 150; ++i) {
                        string path = mine + "\\" + r.Next(20);
                        int size = r.Next(4) == 0 ? r.Next(400000) : r.Next(6000);
                        byte[] data = Data(id * 1000 + i, size);
                        File.WriteAllBytes(path, data);
                        // The shared folder changes under everybody.
                        string common = top + "\\common " + id + " " + i;
                        File.WriteAllBytes(common, data);
                        if (!File.ReadAllBytes(path).SequenceEqual(data)) throw new Exception("read back " + path);
                        if (r.Next(3) == 0) { Move(common, common + "x", false); common += "x"; }
                        if (!File.ReadAllBytes(common).SequenceEqual(data)) throw new Exception("read back " + common);
                        if (r.Next(5) != 0) File.Delete(common);
                        if (i % 30 == 0) Directory.GetFiles(top);
                    }
                } catch (Exception e) { lock (errors) errors.Add(e); }
            });
            threads[n].Start();
        }
        foreach (Thread thread in threads) thread.Join();
        if (errors.Count != 0) throw new Exception(step + ": " + errors[0]);
        Done();
    }

    // The same requests on this volume and on NTFS must leave the same files.
    static void Random(string t, string work) {
        Begin("random requests like on NTFS");
        string[] tops = {t + "random", work + "\\random"};
        foreach (string top in tops) { if (Directory.Exists(top)) Directory.Delete(top, true); Directory.CreateDirectory(top); }
        Random r = new Random(42);
        int done = 0, refused = 0;
        for (int i = 0; i < 2500; ++i) {
            int kind = r.Next(11), a = r.Next(40), b = r.Next(40), size = r.Next(3) == 0 ? r.Next(200000) : r.Next(5000), at = r.Next(90000);
            string x = "\\" + (a % 7 == 0 ? "" : "folder " + a % 7 + "\\") + "Item " + a, y = "\\" + (b % 7 == 0 ? "" : "folder " + b % 7 + "\\") + (r.Next(2) == 0 ? "ITEM " : "Item ") + b;
            int[] results = new int[2];
            for (int k = 0; k < 2; ++k) {
                string p = tops[k] + x, q = tops[k] + y;
                try {
                    if (kind < 3) File.WriteAllBytes(p, Data(i, size));
                    else if (kind == 3) Directory.CreateDirectory(Path.GetDirectoryName(p));
                    else if (kind == 4) File.Delete(p);
                    else if (kind == 5) Move(p, q, i % 2 == 0);
                    else if (kind == 6) using (FileStream f = new FileStream(p, FileMode.Open)) { f.Position = at; f.Write(Data(i, 1000), 0, 1000); }
                    else if (kind == 7) using (FileStream f = new FileStream(p, FileMode.Open)) f.SetLength(at);
                    else if (kind == 8) File.Copy(p, q, i % 2 == 0);
                    else if (kind == 9) Link(p, q);
                    else Directory.Delete(tops[k] + "\\folder " + a % 7, i % 4 == 0);
                } catch (Exception e) {
                    Win32Exception w = e as Win32Exception;
                    results[k] = w != null ? w.NativeErrorCode : Marshal.GetHRForException(e) & 0xFFFF;
                }
            }
            Is(results[0] == results[1], "request " + i + " kind " + kind + " " + x + " " + y + ": error " + results[0] + ", on NTFS " + results[1]);
            if (results[0] == 0) ++done; else ++refused;
        }
        Is(done > 500 && refused > 100, done + " done, " + refused + " refused");
        string[] trees = tops.Select(top => string.Join("\n", Tree(top).Select(p => p.Key + " " + System.Text.RegularExpressions.Regex.Replace(p.Value, " [0-9]+ ", " ")).ToArray())).ToArray();
        Is(trees[0] == trees[1], "different files");
        Directory.Delete(tops[1], true);
        Done();
    }

    // The driver remembers all names of a large folder and changes single ones.
    // Names that differ only in case show whether it still knows the others.
    static void LargeFolders(string t, string work) {
        Begin("names in two large folders like on NTFS");
        const int Files = 1300;
        string[] tops = {t + "large", work + "\\large"};
        Random r = new Random(77);
        Func<int, int, string> name = (i, spelling) => {
            string s = "\\" + (i % 2 == 0 ? "one" : "two") + "\\Entry " + i + (i % 5 == 0 ? " \u00e9t\u00e9" : " of many");
            return spelling == 0 ? s : spelling == 1 ? s.ToUpperInvariant() : s.ToLowerInvariant();
        };
        foreach (string top in tops) {
            if (Directory.Exists(top)) Directory.Delete(top, true);
            foreach (string folder in new[] {"\\one", "\\two"}) Directory.CreateDirectory(top + folder);
            for (int i = 0; i < 2 * Files; ++i) File.WriteAllBytes(top + name(i, 0), Data(i, i % 7 * 100));
        }
        IEnumerator<string>[] lists = new IEnumerator<string>[2];
        int done = 0, refused = 0;
        for (int step = 0; step < 6000; ++step) {
            int kind = r.Next(12), a = r.Next(2 * Files + 300), b = r.Next(2 * Files + 300), from = r.Next(3), to = r.Next(3);
            string x = name(a, from), y = kind == 5 ? name(a, to) : name(b, to);
            int[] results = new int[2];
            for (int k = 0; k < 2; ++k) {
                string p = tops[k] + x, q = tops[k] + y;
                try {
                    if (kind < 2) using (FileStream f = new FileStream(p, FileMode.CreateNew)) f.Write(Data(step, 50), 0, 50);
                    else if (kind < 4) { if (!File.Exists(p)) throw new FileNotFoundException(); File.Delete(p); }
                    else if (kind < 7) Move(p, q, step % 2 == 0);
                    else if (kind == 7) Link(p, q);
                    else if (kind == 8 && step % 3 == 0) {
                        // Go on with a listing while the folder changes.
                        if (lists[k] == null) lists[k] = Directory.EnumerateFiles(tops[k] + "\\one").GetEnumerator();
                        for (int n = 0; lists[k] != null && n < 400; ++n) if (!lists[k].MoveNext()) { lists[k].Dispose(); lists[k] = null; }
                    } else results[k] = File.Exists(p) ? (int)new FileInfo(p).Length + 100000 : 1;
                } catch (Exception e) {
                    Win32Exception w = e as Win32Exception;
                    results[k] = w != null ? w.NativeErrorCode : Marshal.GetHRForException(e) & 0xFFFF;
                }
            }
            Is(results[0] == results[1], "step " + step + " kind " + kind + " " + x + " " + y + ": " + results[0] + ", on NTFS " + results[1]);
            if (results[0] == 0) ++done; else ++refused;
        }
        foreach (IEnumerator<string> list in lists) if (list != null) list.Dispose();
        Is(done > 1500 && refused > 1000, done + " done, " + refused + " refused");
        string[] trees = tops.Select(top => string.Join("\n", Tree(top).Select(p => p.Key + " " + System.Text.RegularExpressions.Regex.Replace(p.Value, " [0-9]+ ", " ")).ToArray())).ToArray();
        Is(trees[0] == trees[1], "different files");
        foreach (string top in tops) Directory.Delete(top, true);
        Done();
    }
}
}
