// SPDX-License-Identifier: GPL-3.0-only
// Use a writable volume while the driver gets no memory now and then. See
// Test-GuestMemory.ps1. A request may only fail for that reason, and must not
// have changed anything then: the same request works later, and all files are
// what they would have been without any failure.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace F2FSwinTests
{
    public sealed class Memory
    {
        const uint Read = 0x80000000, Write = 0x40000000, Delete = 0x10000, Attributes = 0x80;
        const uint Backup = 0x02000000, NoBuffering = 0x20000000, Overlapped = 0x40000000, Reparse = 0x00200000, AtClose = 0x04000000, WriteThrough = 0x80000000;
        const uint New = 1, Existing = 3;

        readonly string volume, root;
        readonly Random random;
        readonly SortedDictionary<string, byte[]> files = new SortedDictionary<string, byte[]>(StringComparer.Ordinal);
        static readonly Dictionary<string, string> before = new Dictionary<string, string>();
        public readonly SortedDictionary<string, int> Failures = new SortedDictionary<string, int>();
        public int Failed;

        public Memory(string volume, int seed)
        {
            this.volume = volume;
            root = volume + "\\memory " + seed + "\\";
            random = new Random(seed);
        }

        // Not enough memory (8, 14), or no system resources, working set, page
        // file or quota.
        static bool IsShortage(int error)
        {
            return error == 8 || error == 14 || error == 1450 || error == 1453 || error == 1455 || error == 1816;
        }

        // Repeat a request until it works.
        T Try<T>(string what, Func<T> request, Func<T, bool> worked)
        {
            for (int i = 1; ; ++i)
            {
                SetLastError(0);
                T result = request();
                int error = Marshal.GetLastWin32Error();
                if (worked(result)) return result;
                if (!IsShortage(error)) throw new IOException(what + ": error " + error + (i > 1 ? " after " + (i - 1) + " failures" : ""));
                lock (Failures)
                {
                    ++Failed;
                    int old;
                    Failures.TryGetValue(what.Split(' ')[0], out old);
                    Failures[what.Split(' ')[0]] = old + 1;
                }
                if (i > 5000) throw new IOException(what + ": never works again, error " + error);
                if (i > 20) Thread.Sleep(2);
            }
        }

        void Do(string what, Func<bool> request) { Try(what, request, delegate(bool ok) { return ok; }); }

        SafeFileHandle Open(string name, uint access, uint disposition, uint flags = 0, uint share = 7)
        {
            return Try("open " + name, () => CreateFile(name, access, share, IntPtr.Zero, disposition, flags, IntPtr.Zero), h => !h.IsInvalid);
        }

        static void Is(bool right, string what) { if (!right) throw new InvalidDataException(what); }

        byte[] Bytes(int count)
        {
            var data = new byte[count];
            random.NextBytes(data);
            return data;
        }

        static NativeOverlapped At(long offset) { return new NativeOverlapped { OffsetLow = (int)offset, OffsetHigh = (int)(offset >> 32) }; }

        void Put(SafeFileHandle handle, string name, long offset, byte[] data)
        {
            Do("write " + name, delegate
            {
                NativeOverlapped at = At(offset);
                uint done;
                bool ok = WriteFile(handle, data, (uint)data.Length, out done, ref at);
                Is(!ok || done == data.Length, "wrote " + done + " of " + data.Length + " bytes to " + name);
                return ok;
            });
            byte[] all = files[name];
            if (all.Length < offset + data.Length) Array.Resize(ref all, (int)offset + data.Length);
            Buffer.BlockCopy(data, 0, all, (int)offset, data.Length);
            files[name] = all;
        }

        void Resize(SafeFileHandle handle, string name, int size)
        {
            Do("resize " + name, () => SetFileInformationByHandle(handle, 6, BitConverter.GetBytes((long)size), 8));
            byte[] all = files[name];
            Array.Resize(ref all, size);
            files[name] = all;
        }

        byte[] Get(SafeFileHandle handle, string name, long offset, int count)
        {
            var data = new byte[count];
            uint done = 0;
            Do("read " + name, delegate
            {
                NativeOverlapped at = At(offset);
                return ReadFile(handle, data, (uint)count, out done, ref at) || Marshal.GetLastWin32Error() == 38;
            });
            if (done < count) Array.Resize(ref data, (int)done);
            return data;
        }

        void Check(string name)
        {
            byte[] expected = files[name];
            using (SafeFileHandle handle = Open(root + name, Read, Existing))
            {
                int piece = 1 + random.Next(300000);
                for (int at = 0; at <= expected.Length; at += piece)
                {
                    byte[] now = Get(handle, name, at, piece);
                    int count = Math.Min(piece, expected.Length - at);
                    Is(now.Length == count && Equal(now, expected, at, count), "wrong contents in " + name + " at " + at);
                }
            }
        }

        static bool Equal(byte[] now, byte[] expected, int at, int count)
        {
            for (int i = 0; i < count; ++i) if (now[i] != expected[at + i]) return false;
            return true;
        }

        SafeFileHandle Create(string name, byte[] data, uint flags = 0)
        {
            SafeFileHandle handle = Open(root + name, Read | Write | Delete, New, flags);
            files.Add(name, new byte[0]);
            if (data.Length != 0) Put(handle, name, 0, data);
            return handle;
        }

        void Rename(SafeFileHandle handle, string from, string to, bool replace)
        {
            byte[] name = Encoding.Unicode.GetBytes(root + to), info = new byte[20 + name.Length + 2];
            info[0] = (byte)(replace ? 1 : 0);
            BitConverter.GetBytes(name.Length).CopyTo(info, 16);
            name.CopyTo(info, 20);
            Do("rename " + from, () => SetFileInformationByHandle(handle, 3, info, (uint)info.Length));
            files[to] = files[from];
            files.Remove(from);
        }

        void Remove(SafeFileHandle handle, string name)
        {
            Do("delete " + name, () => SetFileInformationByHandle(handle, 4, new byte[] { 1 }, 1));
            files.Remove(name);
        }

        // Every step leaves files, or none.

        void Sizes()
        {
            foreach (int size in new[] { 0, 90, 3000, 5000, 70000, 300000 })
            {
                string name = "size " + size;
                using (SafeFileHandle handle = Create(name, Bytes(size)))
                {
                    Put(handle, name, size + random.Next(9000), Bytes(1 + random.Next(20000)));
                    Resize(handle, name, random.Next(size + 1));
                    Resize(handle, name, size + 1 + random.Next(30000));
                    if (size % 100 == 0) Do("flush " + name, () => FlushFileBuffers(handle));
                }
                Check(name);
                // Without the cache.
                using (SafeFileHandle handle = Open(root + name, Read | Write, Existing, NoBuffering))
                {
                    IntPtr buffer = VirtualAlloc(IntPtr.Zero, (IntPtr)65536, 0x3000, 4);
                    uint done;
                    NativeOverlapped at = At(0);
                    Do("read directly", () => ReadFile(handle, buffer, 65536, out done, ref at) || Marshal.GetLastWin32Error() == 38);
                    var now = new byte[Math.Min(65536, files[name].Length)];
                    Marshal.Copy(buffer, now, 0, now.Length);
                    Is(Equal(now, files[name], 0, now.Length), "wrong contents without the cache in " + name);
                    VirtualFree(buffer, IntPtr.Zero, 0x8000);
                }
            }
        }

        // A handle has to know what its file is called now. Otherwise it would
        // change the next file with the old name.
        void Names()
        {
            Do("create folder", () => CreateDirectory(root + "other", IntPtr.Zero));
            using (SafeFileHandle first = Create("draft", Bytes(500)))
            using (SafeFileHandle second = Open(root + "draft", Read | Delete, Existing))
            {
                string saved = "saved " + new string('s', 100 + random.Next(100)), moved = "other\\moved " + new string('m', 220);
                Rename(first, "draft", saved, false);
                Create("draft", Bytes(700)).Dispose();
                Create("other\\draft", Bytes(800)).Dispose();
                Rename(first, saved, moved, false);
                Create(saved, Bytes(900)).Dispose();
                Create("other\\" + saved, Bytes(300)).Dispose();
                Is(NameOf(second) == Path.GetFileName(moved), "the other handle has the name " + NameOf(second));
                Remove(second, moved);
            }
            foreach (string name in files.Keys.ToArray()) if (name.Contains("draft") || name.Contains("saved")) Check(name);
            using (SafeFileHandle handle = Create("newer", Bytes(4000))) Rename(handle, "newer", "draft", true);
            Check("draft");
            // Nothing is left of this one.
            Create("temporary", Bytes(100), AtClose).Dispose();
            files.Remove("temporary");
        }

        string NameOf(SafeFileHandle handle)
        {
            var data = new byte[70000];
            Do("name", () => GetFileInformationByHandleEx(handle, 2, data, (uint)data.Length));
            return Path.GetFileName(Encoding.Unicode.GetString(data, 4, BitConverter.ToInt32(data, 0)));
        }

        void Links()
        {
            Create("linked", Bytes(6000)).Dispose();
            Do("link", () => CreateHardLink(root + "other\\second name", root + "linked", IntPtr.Zero));
            files["other\\second name"] = files["linked"];
            var names = Try("names", delegate
            {
                var found = new List<string>();
                var text = new StringBuilder(33000);
                uint length = 33000;
                IntPtr search = FindFirstFileName(root + "linked", 0, ref length, text);
                if (search == (IntPtr)(-1)) return null;
                do { found.Add(Path.GetFileName(text.ToString())); length = 33000; } while (FindNextFileName(search, ref length, text));
                bool whole = Marshal.GetLastWin32Error() == 38;
                int error = Marshal.GetLastWin32Error();
                FindClose(search);
                SetLastError(error);
                return whole ? found : null;
            }, found => found != null);
            Is(string.Join(",", names.OrderBy(n => n, StringComparer.Ordinal)) == "linked,second name", "names: " + string.Join(",", names));
            using (SafeFileHandle handle = Open(root + "linked", Read | Delete, Existing)) Remove(handle, "linked");
            Check("other\\second name");
            // Windows makes a file first and turns it into a link then. What is
            // left of that after a failure is not a matter of this driver.
            Try("symbolic", delegate
            {
                if (CreateSymbolicLink(root + "pointer", "other\\second name", 0) != 0) return true;
                int error = Marshal.GetLastWin32Error();
                if (IsShortage(error)) Try("delete", () => DeleteFile(root + "pointer") || Marshal.GetLastWin32Error() == 2, ok => ok);
                SetLastError(error);
                return false;
            }, ok => ok);
            using (SafeFileHandle handle = Open(root + "pointer", Read, Existing))
                Is(Get(handle, "pointer", 0, 6001).Length == 6000, "another file behind the link");
            Do("delete link", () => DeleteFile(root + "pointer"));
        }

        void Status()
        {
            string name = "status";
            Create(name, Bytes(2000)).Dispose();
            using (SafeFileHandle handle = Open(root + name, 0x118 | Attributes, Existing))
            {
                for (int i = 0; i < 6; ++i)
                {
                    // One entry: its size, flags, the lengths of name and value, and both.
                    var entry = new byte[16 + 100 * i + 8];
                    entry[5] = 7;
                    BitConverter.GetBytes((ushort)(100 * i + 8)).CopyTo(entry, 6);
                    Encoding.ASCII.GetBytes("USER.T" + i).CopyTo(entry, 8);
                    entry[16] = (byte)(i + 1);
                    Do("attribute", () => Works(NtSetEaFile(handle, new IntPtr[2], entry, (uint)entry.Length)));
                }
                var all = new byte[70000];
                Do("attributes", () => Works(NtQueryEaFile(handle, new IntPtr[2], all, (uint)all.Length, false, IntPtr.Zero, 0, IntPtr.Zero, true)));
                int count = 0;
                for (int at = 0; ; at += BitConverter.ToInt32(all, at))
                {
                    int size = BitConverter.ToUInt16(all, at + 6);
                    Is(all[at + 16] == (size - 8) / 100 + 1, "a wrong attribute");
                    ++count;
                    if (BitConverter.ToInt32(all, at) == 0) break;
                }
                Is(count == 6, count + " attributes");
                long time = new DateTime(2001 + random.Next(20), 2, 3, 4, 5, 6, DateTimeKind.Utc).ToFileTimeUtc(), a, b, now = 0;
                Do("times", () => SetFileTime(handle, ref time, ref time, ref time));
                Do("times", () => GetFileTime(handle, out a, out b, out now));
                Is(now == time, "a wrong time");
            }
            Do("copy", () => CopyFile(root + name, root + "copy", false));
            files["copy"] = files[name];
            using (SafeFileHandle handle = Open(root + "copy", 0x8, Existing))
            {
                // Windows copies a file without the attributes if it could not read them.
                const int none = unchecked((int)0xC0000052);
                var all = new byte[70000];
                int status = 0;
                Do("attributes", () => Works(status = NtQueryEaFile(handle, new IntPtr[2], all, (uint)all.Length, true, IntPtr.Zero, 0, IntPtr.Zero, true)) || status == none);
            }
            Do("change", () => SetFileAttributes(root + name, 1));
            Is((Try("ask", () => GetFileAttributes(root + name), v => v != 0xffffffff) & 1) == 1, "not read-only");
            Do("change", () => SetFileAttributes(root + name, 0x80));
        }

        static bool Works(int status)
        {
            SetLastError(status >= 0 ? 0 : RtlNtStatusToDosError(status));
            Marshal.GetLastWin32Error();
            return status >= 0;
        }

        void Folders()
        {
            var expected = new SortedSet<string>(StringComparer.Ordinal);
            Do("create folder", () => CreateDirectory(root + "many", IntPtr.Zero));
            for (int i = 0; i < 25; ++i)
            {
                string name = "many\\entry " + i + new string('e', random.Next(150)) + (i % 5 == 0 ? ".txt" : ".bin");
                Create(name, Bytes(random.Next(200))).Dispose();
                expected.Add(name.Substring(5));
            }
            Is(string.Join("|", List(root + "many\\*").Keys) == string.Join("|", expected), "a wrong list");
            Is(List(root + "many\\entry*.t?t").Count == 5, "a wrong list for a pattern");
            Do("create folder", () => CreateDirectory(root + "many\\empty", IntPtr.Zero));
            Do("remove folder", () => RemoveDirectory(root + "many\\empty"));
            Is(!RemoveDirectory(root + "many"), "a folder with files is gone");
        }

        SortedDictionary<string, FindData> List(string pattern)
        {
            return Try("list", delegate
            {
                var names = new SortedDictionary<string, FindData>(StringComparer.Ordinal);
                var entry = new FindData();
                IntPtr search = FindFirstFileEx(pattern, 1, ref entry, 0, IntPtr.Zero, 2);
                if (search == (IntPtr)(-1)) return null;
                do { if (entry.Name != "." && entry.Name != "..") names[entry.Name] = entry; } while (FindNextFile(search, ref entry));
                int error = Marshal.GetLastWin32Error();
                FindClose(search);
                SetLastError(error);
                return error == 18 ? names : null;
            }, names => names != null);
        }

        // Programs change this file in memory, and through a handle meanwhile.
        void Mapping()
        {
            string name = "mapped";
            using (SafeFileHandle handle = Create(name, Bytes(200000)))
            {
                IntPtr section = Try("map", () => CreateFileMapping(handle, IntPtr.Zero, 4, 0, 260000, null), s => s != IntPtr.Zero);
                byte[] all = files[name];
                Array.Resize(ref all, 260000);
                files[name] = all;
                IntPtr view = Try("map", () => MapViewOfFile(section, 2, 0, 0, IntPtr.Zero), v => v != IntPtr.Zero);
                for (int i = 0; i < 4; ++i)
                {
                    byte[] data = Bytes(1 + random.Next(30000));
                    int at = random.Next(260000 - data.Length);
                    Marshal.Copy(data, 0, view + at, data.Length);
                    Buffer.BlockCopy(data, 0, all, at, data.Length);
                    if (i % 2 == 0) Do("save the view", () => FlushViewOfFile(view, IntPtr.Zero));
                    Put(handle, name, random.Next(230000), Bytes(1 + random.Next(30000)));
                    all = files[name];
                    var now = new byte[all.Length];
                    Marshal.Copy(view, now, 0, 260000);
                    Is(Equal(now, all, 0, 260000), "the view shows something else");
                }
                Put(handle, name, 260000, Bytes(9000)); // It grows behind the view.
                Do("save the view", () => FlushViewOfFile(view, IntPtr.Zero));
                Do("flush " + name, () => FlushFileBuffers(handle));
                UnmapViewOfFile(view);
                CloseHandle(section);
            }
            Check(name);
        }

        void Locks()
        {
            using (SafeFileHandle first = Create("locked", Bytes(150000)))
            using (SafeFileHandle second = Open(root + "locked", Read, Existing))
            {
                NativeOverlapped at = At(1000);
                Do("lock", () => LockFileEx(first, 3, 0, 5000, 0, ref at));
                var data = new byte[100];
                uint done;
                Do("read a locked range", delegate
                {
                    NativeOverlapped there = At(2000);
                    Is(!ReadFile(second, data, 100, out done, ref there), "read a locked range");
                    return Marshal.GetLastWin32Error() == 33;
                });
                Get(second, "locked", 7000, 100);
                Do("unlock", () => UnlockFileEx(first, 0, 5000, 0, ref at));
                Is(Get(second, "locked", 2000, 100).Length == 100, "still locked");
            }
        }

        void Numbers()
        {
            Create("number", Bytes(100)).Dispose();
            var id = new byte[24];
            using (SafeFileHandle handle = Open(root + "number", Attributes, Existing))
                Do("number", () => GetFileInformationByHandleEx(handle, 18, id, 24));
            var wanted = new byte[24];
            wanted[0] = 24;
            Buffer.BlockCopy(id, 8, wanted, 8, 8);
            using (SafeFileHandle folder = Open(volume + "\\", Attributes, Existing, Backup))
            using (SafeFileHandle handle = Try("open by number", () => OpenFileById(folder, wanted, Read, 7, IntPtr.Zero, 0), h => !h.IsInvalid))
            {
                Is(NameOf(handle) == "number", "number opens " + NameOf(handle));
                Is(Equal(Get(handle, "number", 0, 200), files["number"], 0, 100), "number opens another file");
            }
        }

        void Watching()
        {
            using (SafeFileHandle folder = Open(root + "many", 1, Existing, Backup | Overlapped))
            using (var done = new ManualResetEvent(false))
            {
                IntPtr buffer = Marshal.AllocHGlobal(4096), request = Marshal.AllocHGlobal(64);
                var how = new NativeOverlapped { EventHandle = done.SafeWaitHandle.DangerousGetHandle() };
                Marshal.StructureToPtr(how, request, false);
                Do("watch", () => ReadDirectoryChanges(folder, buffer, 4096, true, 0x17f, IntPtr.Zero, request, IntPtr.Zero));
                Create("many\\watched", new byte[0]).Dispose();
                Is(done.WaitOne(20000), "nobody noticed a new file");
                Marshal.FreeHGlobal(buffer);
                Marshal.FreeHGlobal(request);
            }
        }

        void Places()
        {
            string name = "holes";
            using (SafeFileHandle handle = Create(name, Bytes(100)))
            {
                for (int i = 1; i < 6; ++i) Put(handle, name, i * 1500000, Bytes(9000));
                var data = new byte[4096];
                uint done = 0;
                Do("ranges", () => DeviceIoControl(handle, 0x940CF, BitConverter.GetBytes(0L).Concat(BitConverter.GetBytes(long.MaxValue)).ToArray(), 16, data, 4096, out done, IntPtr.Zero));
                Is(done == 6 * 16, "ranges: " + done);
                Do("extents", () => DeviceIoControl(handle, 0x90073, new byte[8], 8, data, 4096, out done, IntPtr.Zero));
            }
            Check(name);
        }

        void Volume()
        {
            ulong free = 0, total, all;
            string label = "memory " + random.Next(1000);
            Do("label", () => SetVolumeLabel(volume + "\\", label));
            Do("free space", () => GetDiskFreeSpaceEx(volume + "\\", out free, out total, out all));
            var text = new StringBuilder(261);
            uint serial, longest, flags;
            Do("label", () => GetVolumeInformation(volume + "\\", text, 261, out serial, out longest, out flags, new StringBuilder(261), 261));
            Is(text.ToString() == label, "label " + text);
            using (SafeFileHandle handle = Open(volume, Read | Write, Existing, 0, 3)) Do("flush the volume", () => FlushFileBuffers(handle));
        }

        // Far more threads read one file than the driver has readers, while blocks
        // of another one wait to be written. The disk writes to the buffers of
        // every fourth thread itself. Those of the next one do not begin on a
        // page. The others use the cache, some of them from start to end. Half of
        // all threads use handles for asynchronous I/O.
        void Together()
        {
            const int Pages = 900, Most = 250;
            string name = "together", beside = "beside";
            byte[] data = Bytes(Pages * 4096);
            using (Create(name, data)) { }
            var errors = new List<Exception>();
            int seed = random.Next(1000000);
            Thread[] threads = Enumerable.Range(0, 72).Select(id => new Thread(delegate()
            {
                IntPtr memory = Marshal.AllocHGlobal((Most + 2) * 4096 + 64), where = memory + (Most + 2) * 4096 + 16;
                var ended = new ManualResetEvent(false);
                uint how = id % 8 < 4 ? 0 : Overlapped;
                try
                {
                    var own = new Random(seed + id);
                    var buffer = new IntPtr(((memory.ToInt64() + 4095) & ~4095L) + (id % 4 == 1 ? 512 : 0));
                    using (SafeFileHandle handle = Open(root + name, Read, Existing, how | (id % 4 < 2 ? NoBuffering : 0)))
                        for (int i = 0; i < 12; ++i)
                        {
                            int count = id % 4 == 3 ? 16 : own.Next(4) == 0 ? 1 + own.Next(Most) : 1 + own.Next(4);
                            int at = id % 4 == 3 ? i * 16 : own.Next(Pages - count + 1);
                            uint done = 0;
                            Do("read " + name, delegate
                            {
                                NativeOverlapped place = At(at * 4096L);
                                if (how == 0) return ReadFile(handle, buffer, (uint)count * 4096, out done, ref place);
                                place.EventHandle = ended.SafeWaitHandle.DangerousGetHandle();
                                Marshal.StructureToPtr(place, where, false);
                                return (ReadFile(handle, buffer, (uint)count * 4096, IntPtr.Zero, where) || Marshal.GetLastWin32Error() == 997) &&
                                    GetOverlappedResult(handle, where, out done, true);
                            });
                            var now = new byte[count * 4096];
                            Marshal.Copy(buffer, now, 0, now.Length);
                            Is(done == now.Length && Equal(now, data, at * 4096, now.Length), "wrong contents in " + name + " at page " + at + " of thread " + id);
                        }
                }
                catch (Exception error) { lock (errors) errors.Add(error); }
                finally { Marshal.FreeHGlobal(memory); ended.Dispose(); }
            })).ToArray();
            foreach (Thread thread in threads) { thread.IsBackground = true; thread.Start(); }
            try
            {
                using (SafeFileHandle handle = Create(beside, Bytes(100)))
                    for (int i = 0; i < 25; ++i) Put(handle, beside, random.Next(files[beside].Length + 1), Bytes(1 + random.Next(9000)));
            }
            finally { foreach (Thread thread in threads) Is(thread.Join(120000), "a reader hangs"); }
            if (errors.Count != 0) throw new IOException(errors.Count + " readers: " + errors[0].Message);
            Check(name);
            Check(beside);
            // Not every round cleans up, and these would fill a small volume.
            foreach (string each in new[] { name, beside })
            {
                string path = root + each;
                Do("delete " + each, () => DeleteFile(path));
                files.Remove(each);
            }
        }

        // Threads that save small pieces share checkpoints. If there is no memory
        // for one, or for the thread that writes it, all of them have to hear it.
        void Saving()
        {
            const int Pages = 8;
            string name = "saved", path = root + name;
            byte[] data = Bytes(12 * Pages * 4096);
            using (Create(name, data)) { }
            var errors = new List<Exception>();
            int seed = random.Next(1000000);
            Thread[] threads = Enumerable.Range(0, 12).Select(id => new Thread(delegate()
            {
                IntPtr memory = Marshal.AllocHGlobal(4096 + 64), where = memory + 4096 + 16;
                var ended = new ManualResetEvent(false);
                int how = id % 3; // At once, later, or with a flush.
                try
                {
                    var own = new Random(seed + id);
                    using (SafeFileHandle handle = Open(path, Write, Existing, how == 0 ? WriteThrough : how == 1 ? WriteThrough | Overlapped : 0))
                        for (int i = 0; i < 8; ++i)
                        {
                            var part = new byte[4096];
                            own.NextBytes(part);
                            long at = (id * Pages + own.Next(Pages)) * 4096L;
                            Marshal.Copy(part, 0, memory, part.Length);
                            Buffer.BlockCopy(part, 0, data, (int)at, part.Length);
                            uint done = 0;
                            Do("save " + name, delegate
                            {
                                NativeOverlapped place = At(at);
                                place.EventHandle = ended.SafeWaitHandle.DangerousGetHandle();
                                Marshal.StructureToPtr(place, where, false);
                                return (WriteFile(handle, memory, 4096, IntPtr.Zero, where) || Marshal.GetLastWin32Error() == 997) &&
                                    GetOverlappedResult(handle, where, out done, true);
                            });
                            Is(done == 4096, "saved " + done + " bytes");
                            if (how == 2) Do("flush " + name, () => FlushFileBuffers(handle));
                        }
                }
                catch (Exception error) { lock (errors) errors.Add(error); }
                finally { Marshal.FreeHGlobal(memory); ended.Dispose(); }
            })).ToArray();
            foreach (Thread thread in threads) { thread.IsBackground = true; thread.Start(); }
            foreach (Thread thread in threads) Is(thread.Join(120000), "a writer hangs");
            if (errors.Count != 0) throw new IOException(errors.Count + " writers: " + errors[0].Message);
            files[name] = data;
            Check(name);
            Do("delete " + name, () => DeleteFile(path));
            files.Remove(name);
        }

        // What Linux has written. Compressed and verified files need more memory.
        IEnumerable<string> Walk(string folder)
        {
            foreach (var entry in List(folder + "*"))
            {
                if ((entry.Value.Attributes & 0x10) == 0) yield return folder + entry.Key;
                else if ((entry.Value.Attributes & 0x400) == 0)
                    foreach (string inner in Walk(folder + entry.Key + "\\")) yield return inner;
            }
        }

        public void Survey()
        {
            if (before.Count != 0) return;
            foreach (string name in Walk(volume + "\\"))
            {
                if (before.Count == 400 || name.Contains("\\memory ") || name.Contains("\\System Volume Information\\")) continue;
                try { before[name] = Hash(name); }
                catch (IOException error) { if (!error.Message.Contains(": error ")) throw; } // Not all are readable.
            }
        }

        string Hash(string name)
        {
            using (var hash = System.Security.Cryptography.SHA256.Create())
            using (SafeFileHandle handle = Open(name, Read, Existing))
            {
                for (long at = 0; at < 20000000; )
                {
                    byte[] data = Get(handle, "old file", at, 100000);
                    hash.TransformBlock(data, 0, data.Length, null, 0);
                    at += data.Length;
                    if (data.Length != 100000) break;
                }
                hash.TransformFinalBlock(new byte[0], 0, 0);
                return BitConverter.ToString(hash.Hash);
            }
        }

        public void Old(int count)
        {
            if (before.Count == 0) return;
            string[] names = before.Keys.ToArray();
            for (int i = 0; i < count; ++i)
            {
                string name = names[random.Next(names.Length)];
                Is(Hash(name) == before[name], "wrong contents in " + name);
            }
        }

        public void Mount()
        {
            Do("dismount", delegate
            {
                uint done;
                using (SafeFileHandle handle = Open(volume, Read, Existing, 0, 3))
                {
                    // Other programs look at the volume, too.
                    for (int i = 0; !DeviceIoControl(handle, 0x90018, null, 0, null, 0, out done, IntPtr.Zero); ++i)
                    {
                        if (IsShortage(Marshal.GetLastWin32Error())) return false;
                        if (i == 100) throw new IOException("lock: error " + Marshal.GetLastWin32Error());
                        Thread.Sleep(100);
                    }
                    return DeviceIoControl(handle, 0x90020, null, 0, null, 0, out done, IntPtr.Zero);
                }
            });
            var text = new StringBuilder(261);
            var system = new StringBuilder(261);
            uint serial, longest, flags;
            Do("mount", () => GetVolumeInformation(volume + "\\", text, 261, out serial, out longest, out flags, system, 261));
            Is(system.ToString() == "F2FS", "mounted as " + system);
        }

        // One round. Everything is there afterwards.
        public void Round()
        {
            Do("create folder", () => CreateDirectory(root, IntPtr.Zero));
            Sizes();
            Names();
            Links();
            Status();
            Folders();
            Mapping();
            Locks();
            Numbers();
            Watching();
            Places();
            Together();
            Saving();
            Volume();
            Old(6);
        }

        public void CheckAll()
        {
            foreach (string name in files.Keys.ToArray()) Check(name);
            var found = new SortedSet<string>(Walk(root).Select(n => n.Substring(root.Length)), StringComparer.Ordinal);
            Is(found.SetEquals(files.Keys), "files: " + string.Join(", ", found.Except(files.Keys).Concat(files.Keys.Except(found)).Take(5)));
        }

        public void Clean()
        {
            foreach (string name in files.Keys.ToArray())
            {
                string path = root + name;
                Do("delete " + name, () => DeleteFile(path));
                files.Remove(name);
            }
            foreach (string folder in new[] { "other", "many", "" })
            {
                string path = root + folder;
                Do("remove folder " + folder, () => RemoveDirectory(path));
            }
        }

        // The driver gets no memory for some of its requests, see "verifier /faults".
        public static void Run(string volume, int first, int rounds)
        {
            Enable("SeManageVolumePrivilege");
            var failures = new SortedDictionary<string, int>();
            int failed = 0;
            for (int seed = first; seed < first + rounds; ++seed)
            {
                var test = new Memory(volume, seed);
                try
                {
                    test.Survey();
                    test.Round();
                    test.CheckAll();
                    test.Mount();
                    test.CheckAll();
                    if (seed % 4 != 0) test.Clean();
                }
                catch (Exception error)
                {
                    Console.WriteLine("FAIL round {0} after {1} failures: {2}", seed, test.Failed, error);
                    throw;
                }
                failed += test.Failed;
                foreach (var pair in test.Failures)
                {
                    int old;
                    failures.TryGetValue(pair.Key, out old);
                    failures[pair.Key] = old + pair.Value;
                }
            }
            if (failed == 0) throw new InvalidOperationException("No request failed. This tested nothing.");
            Console.WriteLine("PASS {0} rounds, {1} requests failed for lack of memory and worked later", rounds, failed);
            Console.WriteLine("  " + string.Join(", ", failures.Select(pair => pair.Key + " " + pair.Value)));
        }

        public static void Enable(string privilege)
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
        static extern bool ReadFile(SafeFileHandle handle, IntPtr data, uint bytes, IntPtr done, IntPtr where);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool GetOverlappedResult(SafeFileHandle handle, IntPtr where, out uint done, bool wait);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool WriteFile(SafeFileHandle handle, byte[] data, uint bytes, out uint done, ref NativeOverlapped where);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool WriteFile(SafeFileHandle handle, IntPtr data, uint bytes, IntPtr done, IntPtr where);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool FlushFileBuffers(SafeFileHandle handle);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool GetVolumeInformation(string root, StringBuilder label, int labelSize, out uint serial, out uint longest, out uint flags, StringBuilder system, int systemSize);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr FindFirstFileEx(string name, int level, ref FindData data, int search, IntPtr filter, uint flags);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool FindNextFile(IntPtr search, ref FindData data);
        [DllImport("kernel32.dll", EntryPoint = "FindFirstFileNameW", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr FindFirstFileName(string name, uint flags, ref uint length, StringBuilder link);
        [DllImport("kernel32.dll", EntryPoint = "FindNextFileNameW", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool FindNextFileName(IntPtr search, ref uint length, StringBuilder link);
        [DllImport("kernel32.dll")] static extern bool FindClose(IntPtr search);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool GetFileInformationByHandleEx(SafeFileHandle handle, int kind, [Out] byte[] data, uint bytes);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool SetFileInformationByHandle(SafeFileHandle handle, int kind, byte[] data, uint bytes);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool SetFileTime(SafeFileHandle handle, ref long created, ref long accessed, ref long written);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool GetFileTime(SafeFileHandle handle, out long created, out long accessed, out long written);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern uint GetFileAttributes(string name);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool SetFileAttributes(string name, uint attributes);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool CreateDirectory(string name, IntPtr security);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool RemoveDirectory(string name);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool DeleteFile(string name);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool CopyFile(string from, string to, bool mustBeNew);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool CreateHardLink(string name, string old, IntPtr security);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern byte CreateSymbolicLink(string name, string target, uint flags);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool SetVolumeLabel(string root, string label);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool GetDiskFreeSpaceEx(string root, out ulong free, out ulong total, out ulong all);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern SafeFileHandle OpenFileById(SafeFileHandle volume, byte[] id, uint access, uint share, IntPtr security, uint flags);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool LockFileEx(SafeFileHandle handle, uint flags, uint reserved, uint low, uint high, ref NativeOverlapped where);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool UnlockFileEx(SafeFileHandle handle, uint reserved, uint low, uint high, ref NativeOverlapped where);
        [DllImport("kernel32.dll", SetLastError = true, EntryPoint = "ReadDirectoryChangesW")]
        static extern bool ReadDirectoryChanges(SafeFileHandle folder, IntPtr data, uint bytes, bool tree, uint filter, IntPtr done, IntPtr overlapped, IntPtr routine);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr CreateFileMapping(SafeFileHandle file, IntPtr security, uint protect, uint high, uint low, string name);
        [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr MapViewOfFile(IntPtr section, uint access, uint high, uint low, IntPtr bytes);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool UnmapViewOfFile(IntPtr view);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool FlushViewOfFile(IntPtr view, IntPtr bytes);
        [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr VirtualAlloc(IntPtr place, IntPtr bytes, uint kind, uint protect);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool VirtualFree(IntPtr place, IntPtr bytes, uint kind);
        [DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr handle);
        [DllImport("kernel32.dll", SetLastError = true)] static extern void SetLastError(int error);
        [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool LookupPrivilegeValue(string system, string name, out long id);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool AdjustTokenPrivileges(IntPtr token, bool disable, byte[] state, int bytes, IntPtr old, IntPtr length);
        [DllImport("ntdll.dll")]
        static extern int NtQueryEaFile(SafeFileHandle handle, [Out] IntPtr[] status, [Out] byte[] data, uint bytes, bool single, IntPtr list, uint listBytes, IntPtr index, bool restart);
        [DllImport("ntdll.dll")] static extern int RtlNtStatusToDosError(int status);
        [DllImport("ntdll.dll")] static extern int NtSetEaFile(SafeFileHandle handle, [Out] IntPtr[] status, byte[] data, uint bytes);
    }
}
