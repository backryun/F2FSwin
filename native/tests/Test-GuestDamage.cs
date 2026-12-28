// SPDX-License-Identifier: GPL-3.0-only
// Damaged volumes behind the real driver. See Test-GuestDamage.ps1. Any
// request may fail. But Windows must not crash, every request and every thread
// has to come to an end, and a volume that the driver has changed must mount again.
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    // Written by test_damage.py --save.
    sealed class DamagedVolumes : IDisposable
    {
        public readonly Dictionary<int, byte[]> Image = new Dictionary<int, byte[]>();
        public readonly int Units;
        readonly BinaryReader reader;

        public DamagedVolumes(string path)
        {
            reader = new BinaryReader(new BufferedStream(new GZipStream(File.OpenRead(path), CompressionMode.Decompress), 1 << 20));
            if (Encoding.ASCII.GetString(reader.ReadBytes(8)) != "F2DAMAGE") throw new InvalidDataException(path);
            Units = reader.ReadInt32();
            var zero = new byte[4096];
            for (int i = 0; i < Units; ++i)
            {
                byte[] unit = reader.ReadBytes(4096);
                if (memcmp(unit, zero, (IntPtr)4096) != 0) Image[i] = unit;
            }
        }

        public bool Next(out int seed, out Dictionary<int, byte[]> changes)
        {
            changes = new Dictionary<int, byte[]>();
            byte[] head = reader.ReadBytes(8);
            seed = head.Length == 8 ? BitConverter.ToInt32(head, 0) : 0;
            for (int i = head.Length == 8 ? BitConverter.ToInt32(head, 4) : 0; i > 0; --i)
            {
                int unit = reader.ReadInt32();
                changes[unit] = reader.ReadBytes(4096);
            }
            return head.Length == 8;
        }

        public void Dispose() { reader.Dispose(); }

        [DllImport("msvcrt.dll", CallingConvention = CallingConvention.Cdecl)] static extern int memcmp(byte[] a, byte[] b, IntPtr bytes);
    }

    public sealed class Damage
    {
        const uint Read = 0x80000000, Write = 0x40000000, Delete = 0x10000;
        const uint Backup = 0x02000000, NoBuffering = 0x20000000, WriteThrough = 0x80000000, Overlapped = 0x40000000, Reparse = 0x00200000;
        const int Workers = 3, Patience = 60000;

        readonly string volume, name;
        readonly int disk, letterless;
        readonly long offset;
        readonly string[] step = new string[Workers + 1];
        readonly SortedDictionary<string, int> results = new SortedDictionary<string, int>();
        readonly List<IntPtr> views = new List<IntPtr>();
        readonly List<IDisposable> kept = new List<IDisposable>();
        volatile string[] files = new string[0];
        volatile bool stop;
        readonly Dictionary<string, long> times = new Dictionary<string, long>();
        readonly System.Diagnostics.Stopwatch clock = new System.Diagnostics.Stopwatch();
        DateTime began;
        int round;

        Damage(string volume, int disk, long offset, string name)
        {
            this.volume = volume;
            this.disk = disk;
            this.offset = offset;
            this.name = name;
            letterless = volume.Length;
        }

        // Try the volumes of one file on one disk. Everything on it is replaced.
        public static void Run(string volume, int disk, long offset, string pack, int skip, int count)
        {
            Enable("SeManageVolumePrivilege");
            var test = new Damage(volume, disk, offset, Path.GetFileName(pack).Replace(".damage.gz", ""));
            var watch = new Thread(test.Watch) { IsBackground = true };
            watch.Start();
            using (var volumes = new DamagedVolumes(pack))
            {
                int seed, mounted = 0, done = 0;
                Dictionary<int, byte[]> changes;
                while (done < count && volumes.Next(out seed, out changes))
                {
                    if (skip-- > 0) continue;
                    if (test.Round(seed, volumes, changes)) ++mounted;
                    ++done;
                }
                test.round = 0;
                Console.WriteLine("PASS {0} damaged versions of {1}, {2} mounted", done, test.name, mounted);
                Console.WriteLine("  time: " + string.Join(", ", test.times.Select(pair => pair.Key + " " + pair.Value / Math.Max(1, done) + " ms")));
            }
            lock (test.results)
                foreach (var pair in test.results) Console.WriteLine("  {0} {1} {2}", test.name, pair.Key, pair.Value);
        }

        // Say where it hangs. The process itself cannot end then.
        void Watch()
        {
            for (int told = 0; ; Thread.Sleep(1000))
            {
                int now = round;
                if (now == 0 || now == told || (DateTime.UtcNow - began).TotalMilliseconds < 2 * Patience) continue;
                told = now;
                Console.WriteLine("HANG {0} seed {1}: {2}", name, now, string.Join(" | ", step));
            }
        }

        bool Round(int seed, DamagedVolumes volumes, Dictionary<int, byte[]> changes)
        {
            var random = new Random(seed * 7919 + name.Length);
            began = DateTime.UtcNow;
            round = seed;
            step[Workers] = "";
            Enter("offline");
            SetOffline(true);
            WaitForEnd();
            Enter("fill");
            Fill(volumes, changes);
            Allow(volumes.Image[0], random.Next(4) != 0);
            Enter("online");
            SetOffline(false);
            Enter("mount");
            if (!IsMounted())
            {
                Note("mount refused", Marshal.GetLastWin32Error());
                Enter("");
                round = 0;
                return false;
            }
            stop = false;
            files = new string[0];
            var threads = new Thread[Workers];
            for (int i = 0; i < Workers; ++i)
            {
                int index = i;
                threads[i] = new Thread(() => Work(index, new Random(seed * 31 + index))) { IsBackground = true };
                threads[i].Start();
            }
            var watched = Notify();
            int end = random.Next(4);
            Enter("work");
            Thread.Sleep(random.Next(20) == 0 ? 12000 : 300 + random.Next(1500)); // Sometimes long enough for the work of a quiet volume.
            if (end == 0)
            {
                // Windows does not ask. Programs find out by their errors.
                Enter("offline in the middle");
                SetOffline(true);
            }
            stop = true;
            Enter("wait for threads");
            foreach (Thread thread in threads)
                if (!thread.Join(Patience)) throw new TimeoutException("seed " + seed + " hangs: " + string.Join(" | ", step));
            Enter("close");
            CloseAll();
            Enter("wait for the notification");
            if (watched != null) watched.End();
            if (end == 1 || end == 2)
            {
                Enter("dismount");
                if (Dismount())
                {
                    Enter("mount again");
                    if (!IsMounted())
                        throw new InvalidOperationException("seed " + seed + " does not mount again, error " + Marshal.GetLastWin32Error());
                    Enter("list again");
                    List(volume + "\\", new List<string>(), 0);
                }
                else Note("lock", Marshal.GetLastWin32Error());
            }
            Enter("");
            round = 0;
            return true;
        }

        // What the main thread does, and how long the last thing took.
        void Enter(string what)
        {
            if (!string.IsNullOrEmpty(step[Workers]))
            {
                long old;
                times.TryGetValue(step[Workers], out old);
                times[step[Workers]] = old + clock.ElapsedMilliseconds;
            }
            clock.Restart();
            step[Workers] = what;
        }

        void Note(string what, int error)
        {
            string key = what + (error == 0 ? " ok" : " error " + error);
            lock (results)
            {
                int old;
                results.TryGetValue(key, out old);
                results[key] = old + 1;
            }
        }

        void NoteStatus(string what, int status) { Note(what, status >= 0 ? 0 : RtlNtStatusToDosError(status)); }

        bool Note(string what, bool worked)
        {
            Note(what, worked ? 0 : Math.Max(1, Marshal.GetLastWin32Error()));
            return worked;
        }

        // The disk.

        SafeFileHandle OpenDisk()
        {
            SafeFileHandle handle = CreateFile(@"\\.\PhysicalDrive" + disk, Read | Write, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
            if (handle.IsInvalid) throw new IOException("disk " + disk + " error " + Marshal.GetLastWin32Error());
            return handle;
        }

        void SetOffline(bool offline)
        {
            var attributes = new byte[40];
            attributes[0] = 40;
            attributes[8] = (byte)(offline ? 1 : 0);
            attributes[16] = 1;
            uint bytes;
            using (SafeFileHandle handle = OpenDisk())
            {
                if (!DeviceIoControl(handle, 0x7C0F4, attributes, 40, null, 0, out bytes, IntPtr.Zero))
                    throw new IOException("offline " + offline + " error " + Marshal.GetLastWin32Error());
                DeviceIoControl(handle, 0x70140, null, 0, null, 0, out bytes, IntPtr.Zero);
            }
        }

        // Only write what is different, to spare the disk.
        void Fill(DamagedVolumes volumes, Dictionary<int, byte[]> changes)
        {
            const int chunk = 1 << 20;
            var now = new byte[chunk];
            var zero = new byte[4096];
            GCHandle pinned = GCHandle.Alloc(now, GCHandleType.Pinned);
            try
            {
                using (SafeFileHandle handle = OpenDisk())
                {
                    for (int first = 0; first < volumes.Units; first += chunk / 4096)
                    {
                        long at = offset + first * 4096L;
                        Move(handle, now, at, false);
                        bool differs = false;
                        for (int i = 0; i < chunk / 4096; ++i)
                        {
                            byte[] want;
                            if (!changes.TryGetValue(first + i, out want) && !volumes.Image.TryGetValue(first + i, out want)) want = zero;
                            if (memcmp(pinned.AddrOfPinnedObject() + i * 4096, want, (IntPtr)4096) == 0) continue;
                            Buffer.BlockCopy(want, 0, now, i * 4096, 4096);
                            differs = true;
                        }
                        if (differs) Move(handle, now, at, true);
                    }
                }
            }
            finally { pinned.Free(); }
        }

        static void Move(SafeFileHandle handle, byte[] data, long at, bool write)
        {
            for (int attempt = 0; ; ++attempt)
            {
                var where = new NativeOverlapped { OffsetLow = (int)at, OffsetHigh = (int)(at >> 32) };
                uint done;
                if ((write ? WriteFile(handle, data, (uint)data.Length, out done, ref where) :
                    ReadFile(handle, data, (uint)data.Length, out done, ref where)) && done == data.Length) return;
                // The volume of a disk that has just gone offline can need a moment.
                if (attempt == 50) throw new IOException((write ? "write" : "read") + " at " + at + " error " + Marshal.GetLastWin32Error());
                Thread.Sleep(200);
            }
        }

        // Two allows writing and to recover a volume that Linux did not unmount.
        static void Allow(byte[] super, bool write)
        {
            string hex = BitConverter.ToString(super, 1024 + 108, 16).Replace("-", "").ToLowerInvariant();
            string uuid = hex.Substring(0, 8) + "-" + hex.Substring(8, 4) + "-" + hex.Substring(12, 4) + "-" + hex.Substring(16, 4) + "-" + hex.Substring(20);
            using (RegistryKey key = Registry.LocalMachine.CreateSubKey(@"SYSTEM\CurrentControlSet\Services\F2FSwin\Writable"))
            {
                if (write) key.SetValue(uuid, 2, RegistryValueKind.DWord);
                else key.DeleteValue(uuid, false);
            }
        }

        // The volume.

        // The disk is offline before Windows has taken the volume down. If it came
        // back too early, the old volume would go on above other contents.
        void WaitForEnd()
        {
            for (int i = 0; i < Patience / 10; ++i)
            {
                using (SafeFileHandle handle = CreateFile(volume, 0, 7, IntPtr.Zero, 3, 0, IntPtr.Zero))
                    if (handle.IsInvalid && Marshal.GetLastWin32Error() <= 3) return;
                Thread.Sleep(10);
            }
            throw new TimeoutException("The volume of an offline disk does not go away.");
        }

        bool IsMounted()
        {
            var label = new StringBuilder(261);
            var system = new StringBuilder(261);
            uint serial, longest, flags;
            int error = 0;
            for (int i = 0, refused = 0; i < 1500 && refused < 5; ++i)
            {
                if (GetVolumeInformation(volume + "\\", label, 261, out serial, out longest, out flags, system, 261))
                {
                    if (system.ToString() == "RAW") { SetLastError(1005); return false; }
                    return true;
                }
                error = Marshal.GetLastWin32Error();
                // Before the volume arrives, there is no such path.
                if (error > 3 && error != 21) ++refused;
                Thread.Sleep(refused == 0 ? 20 : 50);
            }
            SetLastError(error);
            return false;
        }

        bool Dismount()
        {
            uint bytes;
            using (SafeFileHandle handle = CreateFile(volume, Read | Write, 3, IntPtr.Zero, 3, 0, IntPtr.Zero))
            {
                if (handle.IsInvalid) return false;
                bool locked = false;
                // Other programs look at a new volume, too.
                for (int i = 0; i < 50 && !locked; ++i)
                {
                    locked = DeviceIoControl(handle, 0x90018, null, 0, null, 0, out bytes, IntPtr.Zero);
                    if (!locked) Thread.Sleep(100);
                }
                return locked && Note("dismount", DeviceIoControl(handle, 0x90020, null, 0, null, 0, out bytes, IntPtr.Zero));
            }
        }

        sealed class Watched
        {
            public SafeFileHandle Folder;
            public IntPtr Buffer, Request;
            public ManualResetEvent Done;

            public void End()
            {
                Folder.Dispose();
                if (!Done.WaitOne(Patience)) throw new TimeoutException("A directory notification does not end.");
                Marshal.FreeHGlobal(Buffer);
                Marshal.FreeHGlobal(Request);
                Done.Dispose();
            }
        }

        Watched Notify()
        {
            SafeFileHandle folder = CreateFile(volume + "\\", 1, 7, IntPtr.Zero, 3, Backup | Overlapped, IntPtr.Zero);
            if (folder.IsInvalid) return null;
            var watched = new Watched { Folder = folder, Buffer = Marshal.AllocHGlobal(4096), Request = Marshal.AllocHGlobal(64), Done = new ManualResetEvent(false) };
            var request = new NativeOverlapped { EventHandle = watched.Done.SafeWaitHandle.DangerousGetHandle() };
            Marshal.StructureToPtr(request, watched.Request, false);
            if (!Note("notify", ReadDirectoryChanges(folder, watched.Buffer, 4096, true, 0x17f, IntPtr.Zero, watched.Request, IntPtr.Zero)))
                watched.Done.Set();
            return watched;
        }

        void List(string folder, List<string> found, int depth)
        {
            var entry = new FindData();
            IntPtr search = FindFirstFileEx(folder + "*", 1, ref entry, 0, IntPtr.Zero, 2);
            if (search == (IntPtr)(-1)) { Note("list", false); return; }
            do
            {
                if (entry.Name == "." || entry.Name == "..") continue;
                found.Add(folder + entry.Name);
                if ((entry.Attributes & 0x410) == 0x10 && depth < 5 && found.Count < 400) List(folder + entry.Name + "\\", found, depth + 1);
            }
            while (found.Count < 400 && !stop && FindNextFile(search, ref entry));
            Note("list", found.Count >= 400 || stop || Marshal.GetLastWin32Error() == 18);
            FindClose(search);
        }

        void CloseAll()
        {
            lock (kept)
            {
                foreach (IntPtr view in views) UnmapViewOfFile(view);
                foreach (IDisposable handle in kept) handle.Dispose();
                views.Clear();
                kept.Clear();
            }
        }

        // Handles and views that stay open until the end of the volume.
        void Finish(SafeFileHandle handle, Random random)
        {
            if (random.Next(12) != 0) { handle.Dispose(); return; }
            lock (kept) kept.Add(handle);
        }

        void Work(int index, Random random)
        {
            string what = "";
            Func<string, string> now = text => { step[index] = what = text; return text; };
            try
            {
                for (int i = 0; i < 1000 && !stop; ++i)
                {
                    // The others change the names.
                    if (index == 0 && i % 40 == 0)
                    {
                        now("list");
                        var found = new List<string>();
                        List(volume + "\\", found, 0);
                        files = found.ToArray();
                    }
                    string[] all = files;
                    if (all.Length == 0 && i == 0) Thread.Sleep(100);
                    string path = all.Length == 0 ? volume + "\\" : all[random.Next(all.Length)];
                    Do(random.Next(29), path, random, now);
                }
            }
            catch (OutOfMemoryException) { Note("memory", 8); }
            catch (Exception error)
            {
                Console.WriteLine("FAIL {0} seed {1} {2}: {3}", name, round, what, error);
            }
            step[index] = "";
        }

        string NewName(string path, Random random)
        {
            int slash = path.LastIndexOf('\\');
            string folder = random.Next(3) == 0 && (GetFileAttributes(path) & 0x80000410) == 0x10 ? path : path.Substring(0, Math.Max(slash, letterless));
            return folder.TrimEnd('\\') + "\\new " + random.Next(40) + new string('n', random.Next(4) == 0 ? random.Next(240) : 0);
        }

        static byte[] Contents(Random random)
        {
            var data = new byte[random.Next(4) == 0 ? 1 + random.Next(300000) : 1 + random.Next(9000)];
            random.NextBytes(data);
            return data;
        }

        // Mapped files with a size of some TB leave little memory for others.
        static IntPtr Allocate(int bytes)
        {
            IntPtr buffer = VirtualAlloc(IntPtr.Zero, (IntPtr)bytes, 0x3000, 4);
            if (buffer == IntPtr.Zero) throw new OutOfMemoryException();
            return buffer;
        }

        long SizeOf(SafeFileHandle handle)
        {
            long size;
            return GetFileSizeEx(handle, out size) ? size : 0;
        }

        static long Within(long size, Random random) { return size > 0 ? (long)(random.NextDouble() * size) : 0; }

        void Do(int action, string path, Random random, Func<string, string> now)
        {
            uint done;
            switch (action)
            {
                case 0: case 1: case 2: case 3: case 4: case 5:
                {
                    bool direct = action == 5;
                    now((direct ? "read directly " : "read ") + path);
                    SafeFileHandle handle = CreateFile(path, Read, 7, IntPtr.Zero, 3, direct ? NoBuffering : 0, IntPtr.Zero);
                    if (!Note("open", !handle.IsInvalid)) return;
                    long size = SizeOf(handle);
                    for (int i = 0; i < 5; ++i)
                    {
                        long at = i == 0 ? 0 : Within(size, random);
                        int length = 1 + random.Next(random.Next(3) == 0 ? 400000 : 9000);
                        if (direct)
                        {
                            at &= ~4095L;
                            length = (length + 4095) & ~4095;
                        }
                        IntPtr buffer = Allocate(length);
                        var where = new NativeOverlapped { OffsetLow = (int)at, OffsetHigh = (int)(at >> 32) };
                        bool worked = ReadFile(handle, buffer, (uint)length, out done, ref where);
                        Note(direct ? "read directly" : "read", worked || Marshal.GetLastWin32Error() == 38);
                        VirtualFree(buffer, IntPtr.Zero, 0x8000);
                    }
                    Finish(handle, random);
                    return;
                }
                case 6: case 7:
                {
                    now("read mapped " + path);
                    Map(path, false, random);
                    return;
                }
                case 8:
                {
                    now("query " + path);
                    using (SafeFileHandle handle = CreateFile(path, 0x80, 7, IntPtr.Zero, 3, Backup | Reparse, IntPtr.Zero))
                    {
                        if (!Note("open", !handle.IsInvalid)) return;
                        foreach (int kind in new[] { 0, 1, 7, 8, 9, 13, 16, 17, 18, 21 })
                            Note("query " + kind, GetFileInformationByHandleEx(handle, kind, new byte[4096], (uint)(random.Next(3) == 0 ? random.Next(200) : 4096)));
                    }
                    return;
                }
                case 9:
                {
                    now("query more " + path);
                    using (SafeFileHandle handle = CreateFile(path, 0x20089, 7, IntPtr.Zero, 3, Backup | Reparse, IntPtr.Zero))
                    {
                        if (!Note("open", !handle.IsInvalid)) return;
                        var status = new IntPtr[2];
                        var data = new byte[random.Next(3) == 0 ? 1 + random.Next(300) : 70000];
                        NoteStatus("attributes", NtQueryEaFile(handle, status, data, (uint)data.Length, false, IntPtr.Zero, 0, IntPtr.Zero, true));
                        Note("ranges", DeviceIoControl(handle, 0x940CF, BitConverter.GetBytes(0L).Concat(BitConverter.GetBytes(long.MaxValue)).ToArray(), 16, data, (uint)data.Length, out done, IntPtr.Zero));
                        Note("extents", DeviceIoControl(handle, 0x90073, new byte[8], 8, data, (uint)data.Length, out done, IntPtr.Zero));
                        Note("link target", DeviceIoControl(handle, 0x900A8, null, 0, data, (uint)data.Length, out done, IntPtr.Zero));
                        uint needed;
                        Note("security", GetKernelObjectSecurity(handle, 7, data, (uint)data.Length, out needed));
                    }
                    return;
                }
                case 10:
                {
                    now("list in pieces " + path);
                    using (SafeFileHandle handle = CreateFile(path, 1, 7, IntPtr.Zero, 3, Backup, IntPtr.Zero))
                    {
                        if (!Note("open", !handle.IsInvalid)) return;
                        int kind = new[] { 10, 14, 19 }[random.Next(3)], count = 0;
                        while (count++ < 60 && GetFileInformationByHandleEx(handle, kind, new byte[65536], (uint)(700 + random.Next(9000)))) { }
                        Note("list in pieces", Marshal.GetLastWin32Error() == 18 || count > 60);
                    }
                    return;
                }
                case 11: case 12: case 13: case 14:
                {
                    now("write " + path);
                    bool direct = action == 14;
                    SafeFileHandle handle = CreateFile(path, Read | Write, 7, IntPtr.Zero, 3, direct ? NoBuffering : random.Next(5) == 0 ? WriteThrough : 0, IntPtr.Zero);
                    if (!Note("open to write", !handle.IsInvalid)) return;
                    long size = SizeOf(handle);
                    for (int i = 0; i < 3; ++i)
                    {
                        long at = Within(size + 20000, random);
                        byte[] data = Contents(random);
                        if (random.Next(40) == 0) at += (long)random.Next() << random.Next(20);
                        if (direct)
                        {
                            at &= ~4095L;
                            Array.Resize(ref data, (data.Length + 4095) & ~4095);
                        }
                        IntPtr buffer = Allocate(data.Length);
                        Marshal.Copy(data, 0, buffer, data.Length);
                        var where = new NativeOverlapped { OffsetLow = (int)at, OffsetHigh = (int)(at >> 32) };
                        Note(direct ? "write directly" : "write", WriteFile(handle, buffer, (uint)data.Length, out done, ref where));
                        VirtualFree(buffer, IntPtr.Zero, 0x8000);
                    }
                    if (random.Next(4) == 0) Note("flush", FlushFileBuffers(handle));
                    Finish(handle, random);
                    return;
                }
                case 15: case 16:
                {
                    now("write mapped " + path);
                    Map(path, true, random);
                    return;
                }
                case 17:
                {
                    now("resize " + path);
                    using (SafeFileHandle handle = CreateFile(path, Write, 7, IntPtr.Zero, 3, 0, IntPtr.Zero))
                    {
                        if (!Note("open to write", !handle.IsInvalid)) return;
                        long size = random.Next(2) == 0 ? random.Next(100000) : (long)random.Next() << random.Next(16);
                        Note("resize", SetFileInformationByHandle(handle, random.Next(3) == 0 ? 5 : 6, BitConverter.GetBytes(size), 8));
                        Note("zero", DeviceIoControl(handle, 0x980C8, BitConverter.GetBytes((long)random.Next(50000)).Concat(BitConverter.GetBytes(50000L + random.Next(100000))).ToArray(), 16, null, 0, out done, IntPtr.Zero));
                    }
                    return;
                }
                case 18: case 19:
                {
                    string fresh = NewName(path, random);
                    now("create " + fresh);
                    SafeFileHandle handle = CreateFile(fresh, Read | Write | Delete, 7, IntPtr.Zero, (uint)(1 + random.Next(4)), random.Next(6) == 0 ? 0x04000000u : 0, IntPtr.Zero);
                    if (!Note("create", !handle.IsInvalid)) return;
                    byte[] data = Contents(random);
                    var where = new NativeOverlapped();
                    Note("write", WriteFile(handle, data, (uint)data.Length, out done, ref where));
                    Finish(handle, random);
                    return;
                }
                case 20: now("create folder"); Note("create folder", CreateDirectory(NewName(path, random), IntPtr.Zero)); return;
                case 21:
                    now("delete " + path);
                    Note("delete", (GetFileAttributes(path) & 0x80000010) == 0x10 ? RemoveDirectory(path) : DeleteFile(path));
                    return;
                case 22: now("rename " + path); Note("rename", MoveFileEx(path, NewName(path, random), 1)); return;
                case 23:
                    now("link " + path);
                    if (random.Next(2) == 0) Note("link", CreateHardLink(NewName(path, random), path, IntPtr.Zero));
                    else Note("symbolic link", CreateSymbolicLink(NewName(path, random), "some\\file", 0) != 0);
                    return;
                case 24:
                {
                    now("change " + path);
                    uint old = GetFileAttributes(path);
                    Note("change attributes", SetFileAttributes(path, random.Next(2) == 0 ? 1u : 0x80u));
                    using (SafeFileHandle handle = CreateFile(path, 0x110, 7, IntPtr.Zero, 3, Backup | Reparse, IntPtr.Zero))
                    {
                        if (!Note("open", !handle.IsInvalid)) return;
                        long time = DateTime.UtcNow.AddDays(-random.Next(9000)).ToFileTimeUtc();
                        Note("set times", SetFileTime(handle, ref time, ref time, ref time));
                        // One entry: its size, flags, the lengths of name and value, and both.
                        var entry = new byte[8 + 8 + 200];
                        entry[5] = 7;
                        entry[6] = (byte)random.Next(200);
                        Encoding.ASCII.GetBytes("USER.T" + random.Next(10)).CopyTo(entry, 8);
                        NoteStatus("set attribute", NtSetEaFile(handle, new IntPtr[2], entry, 16u + entry[6]));
                    }
                    return;
                }
                case 25:
                {
                    now("ask the volume");
                    ulong free, total, all;
                    Note("free space", GetDiskFreeSpaceEx(volume + "\\", out free, out total, out all));
                    if (random.Next(6) == 0) Note("label", SetVolumeLabel(volume + "\\", "damage" + random.Next(100)));
                    if (random.Next(3) != 0) return;
                    using (SafeFileHandle handle = CreateFile(volume, Read | Write, 3, IntPtr.Zero, 3, 0, IntPtr.Zero))
                    {
                        if (handle.IsInvalid) return;
                        Note("flush the volume", FlushFileBuffers(handle));
                        // Another program works on it, so this may not succeed for long.
                        if (random.Next(3) == 0) Note("dismount without a lock", DeviceIoControl(handle, 0x90020, null, 0, null, 0, out done, IntPtr.Zero));
                    }
                    return;
                }
                case 26:
                {
                    now("open by number");
                    using (SafeFileHandle handle = CreateFile(volume + "\\", 0x80, 7, IntPtr.Zero, 3, Backup, IntPtr.Zero))
                    {
                        if (handle.IsInvalid) return;
                        for (int i = 0; i < 10; ++i)
                        {
                            var id = new byte[24];
                            id[0] = 24;
                            BitConverter.GetBytes((long)random.Next(random.Next(3) == 0 ? int.MaxValue : 300)).CopyTo(id, 8);
                            using (SafeFileHandle file = OpenFileById(handle, id, 0x80, 7, IntPtr.Zero, Backup)) Note("open by number", !file.IsInvalid);
                        }
                    }
                    return;
                }
                case 27:
                {
                    now("lock " + path);
                    using (SafeFileHandle handle = CreateFile(path, Read | Write, 7, IntPtr.Zero, 3, 0, IntPtr.Zero))
                    {
                        if (!Note("open to write", !handle.IsInvalid)) return;
                        var where = new NativeOverlapped { OffsetLow = random.Next(10000) };
                        Note("lock a range", LockFileEx(handle, 3, 0, 5000, 0, ref where));
                    }
                    return;
                }
                default:
                {
                    now("exchange " + path);
                    string[] all = files;
                    if (all.Length != 0) Note("replace", MoveFileEx(path, all[random.Next(all.Length)], 1));
                    return;
                }
            }
        }

        // A page that cannot be read ends a program. These calls return an error.
        void Map(string path, bool write, Random random)
        {
            using (SafeFileHandle handle = CreateFile(path, write ? Read | Write : Read, 7, IntPtr.Zero, 3, 0, IntPtr.Zero))
            {
                if (!Note(write ? "open to write" : "open", !handle.IsInvalid)) return;
                long size = SizeOf(handle);
                if (size == 0) return;
                IntPtr section = CreateFileMapping(handle, IntPtr.Zero, write ? 4u : 2u, 0, 0, null);
                if (!Note("map", section != IntPtr.Zero)) return;
                long at = Within(size, random) & ~65535L;
                long length = Math.Min(size - at, 1 << 20);
                IntPtr view = MapViewOfFile(section, write ? 2u : 4u, (uint)(at >> 32), (uint)at, (IntPtr)length);
                Note("map", view != IntPtr.Zero);
                CloseHandle(section);
                if (view == IntPtr.Zero) return;
                for (int i = 0; i < 6; ++i)
                {
                    int bytes = (int)Math.Min(length, 1 + random.Next(20000));
                    IntPtr place = view + (int)Within(length - bytes, random), moved;
                    var data = new byte[bytes];
                    Note(write ? "write mapped" : "read mapped", write && random.Next(3) != 0 ?
                        WriteProcessMemory((IntPtr)(-1), place, data, (IntPtr)bytes, out moved) :
                        ReadProcessMemory((IntPtr)(-1), place, data, (IntPtr)bytes, out moved));
                }
                if (write && random.Next(3) == 0) Note("flush a view", FlushViewOfFile(view, IntPtr.Zero));
                if (random.Next(5) == 0) lock (kept) views.Add(view);
                else UnmapViewOfFile(view);
            }
        }

        static void Enable(string privilege)
        {
            IntPtr token;
            var state = new byte[16];
            state[0] = 1;
            state[12] = 2;
            long id;
            if (!OpenProcessToken((IntPtr)(-1), 0x28, out token) || !LookupPrivilegeValue(null, privilege, out id)) throw new IOException(privilege);
            BitConverter.GetBytes(id).CopyTo(state, 4);
            if (!AdjustTokenPrivileges(token, false, state, 0, IntPtr.Zero, IntPtr.Zero) || Marshal.GetLastWin32Error() != 0) throw new IOException(privilege);
            CloseHandle(token);
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode, Pack = 4)]
        struct FindData
        {
            public uint Attributes;
            public long Created, Accessed, Written;
            public uint SizeHigh, SizeLow, Tag, Unused;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string Name;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 14)] public string Short;
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool DeviceIoControl(SafeFileHandle handle, uint code, byte[] input, uint inputBytes, [Out] byte[] output, uint outputBytes, out uint done, IntPtr overlapped);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool ReadFile(SafeFileHandle handle, [Out] byte[] data, uint bytes, out uint done, ref NativeOverlapped where);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool ReadFile(SafeFileHandle handle, IntPtr data, uint bytes, out uint done, ref NativeOverlapped where);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool WriteFile(SafeFileHandle handle, byte[] data, uint bytes, out uint done, ref NativeOverlapped where);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool WriteFile(SafeFileHandle handle, IntPtr data, uint bytes, out uint done, ref NativeOverlapped where);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool FlushFileBuffers(SafeFileHandle handle);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool GetFileSizeEx(SafeFileHandle handle, out long size);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool GetVolumeInformation(string root, StringBuilder label, int labelSize, out uint serial, out uint longest, out uint flags, StringBuilder system, int systemSize);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr FindFirstFileEx(string name, int level, ref FindData data, int search, IntPtr filter, uint flags);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool FindNextFile(IntPtr search, ref FindData data);
        [DllImport("kernel32.dll")] static extern bool FindClose(IntPtr search);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int kind, [Out] byte[] data, uint bytes);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool SetFileInformationByHandle(SafeFileHandle handle, int kind, byte[] data, uint bytes);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool SetFileTime(SafeFileHandle handle, ref long created, ref long accessed, ref long written);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern uint GetFileAttributes(string name);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool SetFileAttributes(string name, uint attributes);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool CreateDirectory(string name, IntPtr security);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool RemoveDirectory(string name);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool DeleteFile(string name);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool MoveFileEx(string from, string to, uint flags);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool CreateHardLink(string name, string old, IntPtr security);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern byte CreateSymbolicLink(string name, string target, uint flags);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool SetVolumeLabel(string root, string label);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool GetDiskFreeSpaceEx(string root, out ulong free, out ulong total, out ulong all);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern SafeFileHandle OpenFileById(SafeFileHandle volume, byte[] id, uint access, uint share, IntPtr security, uint flags);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool LockFileEx(SafeFileHandle handle, uint flags, uint reserved, uint low, uint high, ref NativeOverlapped where);
        [DllImport("kernel32.dll", SetLastError = true, EntryPoint = "ReadDirectoryChangesW")]
        static extern bool ReadDirectoryChanges(SafeFileHandle folder, IntPtr data, uint bytes, bool tree, uint filter, IntPtr done, IntPtr overlapped, IntPtr routine);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr CreateFileMapping(SafeFileHandle file, IntPtr security, uint protect, uint high, uint low, string name);
        [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr MapViewOfFile(IntPtr section, uint access, uint high, uint low, IntPtr bytes);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool UnmapViewOfFile(IntPtr view);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool FlushViewOfFile(IntPtr view, IntPtr bytes);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool ReadProcessMemory(IntPtr process, IntPtr from, [Out] byte[] data, IntPtr bytes, out IntPtr done);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool WriteProcessMemory(IntPtr process, IntPtr to, byte[] data, IntPtr bytes, out IntPtr done);
        [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr VirtualAlloc(IntPtr place, IntPtr bytes, uint kind, uint protect);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool VirtualFree(IntPtr place, IntPtr bytes, uint kind);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr handle);
        [DllImport("kernel32.dll", SetLastError = true)] static extern void SetLastError(int error);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool GetKernelObjectSecurity(SafeFileHandle handle, uint what, [Out] byte[] data, uint bytes, out uint needed);
        [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool LookupPrivilegeValue(string system, string name, out long id);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool AdjustTokenPrivileges(IntPtr token, bool disable, byte[] state, int bytes, IntPtr old, IntPtr length);
        [DllImport("ntdll.dll")]
        static extern int NtQueryEaFile(SafeFileHandle handle, [Out] IntPtr[] status, [Out] byte[] data, uint bytes, bool single, IntPtr list, uint listBytes, IntPtr index, bool restart);
        [DllImport("ntdll.dll")] static extern int RtlNtStatusToDosError(int status);
        [DllImport("ntdll.dll")] static extern int NtSetEaFile(SafeFileHandle handle, [Out] IntPtr[] status, byte[] data, uint bytes);
        [DllImport("msvcrt.dll", CallingConvention = CallingConvention.Cdecl)] static extern int memcmp(IntPtr a, byte[] b, IntPtr bytes);
    }
}
