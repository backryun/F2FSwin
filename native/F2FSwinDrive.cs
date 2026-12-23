// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace F2FSwin
{
    // Used by F2FSwinDrive.ps1. Keep the original root open for the whole session.
    public sealed class Drive : IDisposable
    {
        public static readonly Guid LinuxData = new Guid("0fc63daf-8483-4772-8e79-3d69d8477de4");
        const string GlobalRoot = @"\\?\GLOBALROOT";
        const uint RawTarget = 1, RemoveDefinition = 2, ExactMatch = 4;
        const uint ReadOnlyVolume = 0x80000, PartitionInfoEx = 0x70048, IsVolumeDirty = 0x90078;
        const uint Traverse = 0x20;
        readonly SafeFileHandle root;
        readonly string device;
        readonly Guid id;
        readonly uint number;
        readonly ulong offset, length;
        string mapped;
        public string Label { get; private set; }
        public bool Dirty { get; private set; }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFile(string path, uint access, uint share, IntPtr security,
            uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool GetVolumeInformationByHandleW(SafeFileHandle handle, StringBuilder label,
            int labelSize, out uint serial, out uint maxLength, out uint flags, StringBuilder fs, int fsSize);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern uint GetFinalPathNameByHandle(SafeFileHandle handle, StringBuilder path, int size, uint flags);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool DeviceIoControl(SafeFileHandle handle, uint code, IntPtr input, int inputSize,
            [Out] byte[] output, int size, out uint returned, IntPtr overlapped);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool DefineDosDevice(uint flags, string name, string target);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern uint QueryDosDevice(string name, [Out] char[] buffer, int size);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern uint GetLogicalDrives();

        [StructLayout(LayoutKind.Sequential)]
        public struct LinuxStat
        {
            public long Inode, Created, Accessed, Written, Changed, AllocationSize, EndOfFile;
            public uint Attributes, ReparseTag, Links, EffectiveAccess;
            public uint Flags, Uid, Gid, Mode, Major, Minor;
        }

        [StructLayout(LayoutKind.Sequential)]
        struct IoStatus { public IntPtr Status, Information; }

        [DllImport("ntdll.dll")]
        static extern int NtQueryInformationFile(SafeFileHandle handle, out IoStatus io,
            out LinuxStat result, uint length, int infoClass);

        [DllImport("ntdll.dll")]
        static extern uint RtlNtStatusToDosError(int status);

        static LinuxStat ReadStat(SafeFileHandle handle)
        {
            const int fileStatLxInformation = 70;
            IoStatus io;
            LinuxStat result;
            uint size = (uint)Marshal.SizeOf(typeof(LinuxStat));
            int status = NtQueryInformationFile(handle, out io, out result, size, fileStatLxInformation);
            if (status < 0) throw new Win32Exception((int)RtlNtStatusToDosError(status));
            if (io.Information.ToInt64() != size || (result.Flags & 7) != 7)
                throw new IOException("Incomplete F2FS inode metadata.");
            return result;
        }

        public static LinuxStat Stat(string path, bool noFollow)
        {
            const uint readAttributes = 0x80, readEa = 0x8, backup = 0x02000000, openReparse = 0x00200000;
            using (var handle = CreateFile(path, readAttributes | readEa, 7, IntPtr.Zero, 3,
                                          backup | (noFollow ? openReparse : 0), IntPtr.Zero))
            {
                if (handle.IsInvalid) throw new Win32Exception();
                ReadLabel(handle);
                return ReadStat(handle);
            }
        }

        [StructLayout(LayoutKind.Sequential)]
        struct VolumeSize
        {
            public long Total, Available;
            public uint Sectors, SectorBytes;
        }

        [DllImport("ntdll.dll")]
        static extern int NtQueryVolumeInformationFile(SafeFileHandle handle, out IoStatus io,
            out VolumeSize result, uint length, int infoClass);

        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool DeviceIoControl(SafeFileHandle handle, uint code, ref long input, int inputSize,
            [Out] byte[] output, int size, out uint returned, IntPtr overlapped);

        public sealed class Layout
        {
            public string Path { get; internal set; }
            public long Length { get; internal set; }
            public long BlockSize { get; internal set; }
            public long DataRuns { get; internal set; }
            public long HoleRuns { get; internal set; }
            public long HoleBytes { get; internal set; }
            public long DataBlocks { get; internal set; }
            public bool Inline { get; internal set; }
        }

        public sealed class Extent
        {
            public string Path { get; internal set; }
            public long FileOffset { get; internal set; }
            public long Length { get; internal set; }
            public long? VolumeOffset { get; internal set; }
            public bool Hole { get { return !VolumeOffset.HasValue; } }
        }

        static LinuxStat LayoutStat(SafeFileHandle file)
        {
            ReadLabel(file);
            LinuxStat stat = ReadStat(file);
            if ((stat.Mode & 0xf000) != 0x8000 || stat.EndOfFile < 0)
                throw new IOException("Expected a regular F2FS file.");
            return stat;
        }

        public static uint CountExtents(string path)
        {
            const uint retrievalPointerCount = 0x9042b;
            using (var file = Open(path, 0x88))
            {
                LayoutStat(file);
                byte[] result = new byte[4];
                long start = 0;
                uint used;
                if (!DeviceIoControl(file, retrievalPointerCount, ref start, 8,
                                     result, result.Length, out used, IntPtr.Zero))
                {
                    int error = Marshal.GetLastWin32Error();
                    if (error == 38) return 0; // EOF for empty and resident files
                    if (error == 50) throw new NotSupportedException("Layout unavailable for compressed or fs-verity files.");
                    throw new Win32Exception(error);
                }
                if (used != 4) throw new IOException("Invalid extent count response.");
                return BitConverter.ToUInt32(result, 0);
            }
        }

        // Keep the same handle for filesystem identity, geometry, EOF and
        // every continuation. Only a single response buffer is retained.
        public static IEnumerator<object> GetLayout(string path, bool extents)
        {
            const uint retrievalPointers = 0x90073;
            const int endOfFile = 38, moreData = 234;
            using (var file = Open(path, 0x88)) // FILE_READ_ATTRIBUTES | FILE_READ_EA
            {
                LinuxStat stat = LayoutStat(file);
                VolumeSize size;
                IoStatus io;
                uint bytes = (uint)Marshal.SizeOf(typeof(VolumeSize));
                int status = NtQueryVolumeInformationFile(file, out io, out size, bytes, 3);
                if (status < 0) throw new Win32Exception((int)RtlNtStatusToDosError(status));
                long block = checked((long)size.Sectors * size.SectorBytes);
                if (io.Information.ToInt64() != bytes || (block != 4096 && block != 16384))
                    throw new IOException("Invalid filesystem block size.");
                var summary = new Layout { Path = path, BlockSize = block, Length = stat.EndOfFile };
                byte[] result = new byte[16 + 256 * 16];
                long limit = stat.EndOfFile == 0 ? 0 : 1 + (stat.EndOfFile - 1) / block;
                long at = 0;
                for (;;)
                {
                    long request = at;
                    uint used;
                    bool ok = DeviceIoControl(file, retrievalPointers, ref request, 8,
                                              result, result.Length, out used, IntPtr.Zero);
                    int error = ok ? 0 : Marshal.GetLastWin32Error();
                    if (error == endOfFile && at == 0)
                    {
                        summary.Inline = stat.EndOfFile != 0;
                        break;
                    }
                    if (error == 50) throw new NotSupportedException("Layout unavailable for compressed or fs-verity files.");
                    if (!ok && error != moreData) throw new Win32Exception(error);
                    if (used < 32 || used > result.Length || used % 16 != 0 ||
                        BitConverter.ToUInt32(result, 0) != used / 16 - 1 || BitConverter.ToInt64(result, 8) != at)
                        throw new IOException("Invalid extent response.");
                    for (int pos = 16; pos < used; pos += 16)
                    {
                        long next = BitConverter.ToInt64(result, pos);
                        long lcn = BitConverter.ToInt64(result, pos + 8);
                        if (next <= at || next > limit || lcn < -1 || lcn > uint.MaxValue)
                            throw new IOException("Invalid extent coordinates.");
                        long start = checked(at * block);
                        long length = (next == limit ? stat.EndOfFile : checked(next * block)) - start;
                        if (lcn == -1) { ++summary.HoleRuns; summary.HoleBytes += length; }
                        else { ++summary.DataRuns; summary.DataBlocks += next - at; }
                        if (extents) yield return new Extent {
                            Path = path, FileOffset = start, Length = length,
                            VolumeOffset = lcn == -1 ? (long?)null : checked(lcn * block)
                        };
                        at = next;
                    }
                    if (ok != (at == limit)) throw new IOException("Incomplete extent response.");
                    if (ok) break;
                }
                if (!extents) yield return summary;
            }
        }

        static SafeFileHandle Open(string path, uint access = 0)
        {
            // Share read/write/delete, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS.
            var handle = CreateFile(path, access, 7, IntPtr.Zero, 3, 0x02000000, IntPtr.Zero);
            if (handle.IsInvalid) throw new Win32Exception();
            return handle;
        }

        static string RootDevice(SafeFileHandle handle)
        {
            var path = new StringBuilder(512);
            // FILE_NAME_OPENED | VOLUME_NAME_NT works even without a volume GUID path.
            uint n = GetFinalPathNameByHandle(handle, path, path.Capacity, 0xA);
            if (n == 0) throw new Win32Exception();
            string value = path.ToString().TrimEnd('\\');
            if (n >= path.Capacity ||
                !System.Text.RegularExpressions.Regex.IsMatch(value, @"\A\\Device\\HarddiskVolume[0-9]+\z"))
                throw new IOException("Unexpected NT volume name.");
            return value;
        }

        static string ReadLabel(SafeFileHandle handle)
        {
            var fs = new StringBuilder(64);
            var label = new StringBuilder(512);
            uint serial, maxLength, flags;
            if (!GetVolumeInformationByHandleW(handle, label, label.Capacity, out serial, out maxLength,
                                              out flags, fs, fs.Capacity)) throw new Win32Exception();
            if (fs.ToString() != "F2FS" || (flags & ReadOnlyVolume) == 0)
                throw new IOException("Expected a read-only F2FS volume.");
            return label.ToString();
        }

        static Guid GuidAt(byte[] data, int index)
        {
            var bytes = new byte[16];
            Buffer.BlockCopy(data, index, bytes, 0, 16);
            return new Guid(bytes);
        }

        void CheckPartition(bool readState)
        {
            // PARTITION_INFORMATION_EX, GPT union at byte 32.
            var info = new byte[144];
            uint size;
            // Zero-access volume opens can bypass the filesystem. FILE_TRAVERSE
            // routes the FSCTL through it without requesting sector reads.
            using (var raw = Open(GlobalRoot + device, readState ? Traverse : 0))
            {
                if (!DeviceIoControl(raw, PartitionInfoEx, IntPtr.Zero, 0, info, info.Length,
                                     out size, IntPtr.Zero)) throw new Win32Exception();
                if (size != info.Length || BitConverter.ToUInt32(info, 0) != 1 ||
                    BitConverter.ToUInt64(info, 8) != offset || BitConverter.ToUInt64(info, 16) != length ||
                    BitConverter.ToUInt32(info, 24) != number || GuidAt(info, 32) != LinuxData || GuidAt(info, 48) != id)
                    throw new IOException("The opened device does not match the selected GPT partition.");
                if (readState)
                {
                    var flags = new byte[4];
                    if (!DeviceIoControl(raw, IsVolumeDirty, IntPtr.Zero, 0, flags, flags.Length,
                                         out size, IntPtr.Zero)) throw new Win32Exception();
                    if (size != flags.Length) throw new IOException("Incomplete volume state.");
                    Dirty = (BitConverter.ToUInt32(flags, 0) & 1) != 0;
                }
            }
        }

        public Drive(uint disk, uint partition, Guid partitionId, ulong start, ulong size)
        {
            if (partition == 0 || size == 0 || partitionId == Guid.Empty)
                throw new ArgumentException("Invalid GPT partition.");
            number = partition;
            id = partitionId;
            offset = start;
            length = size;
            root = Open(GlobalRoot + @"\Device\Harddisk" + disk + @"\Partition" + number + @"\");
            try
            {
                device = RootDevice(root);
                Label = ReadLabel(root);
                CheckPartition(true);
            }
            catch
            {
                root.Dispose();
                throw;
            }
        }

        static string Target(string name)
        {
            var paths = new char[4096];
            uint count = QueryDosDevice(name, paths, paths.Length);
            if (count == 0)
            {
                int error = Marshal.GetLastWin32Error();
                if (error == 2) return null; // ERROR_FILE_NOT_FOUND
                throw new Win32Exception(error);
            }
            // Also reject stacked definitions if a competing assignment raced our own.
            return new string(paths, 0, (int)count).TrimEnd('\0');
        }

        public void Connect(char letter)
        {
            if (letter < 'A' || letter > 'Z') throw new ArgumentOutOfRangeException("letter");
            if (mapped != null || root.IsClosed) throw new InvalidOperationException();
            string name = letter + ":";
            uint mask = GetLogicalDrives();
            if (mask == 0) throw new Win32Exception();
            if ((mask & (1u << (letter - 'A'))) != 0 || Target(name) != null)
                throw new IOException("Drive letter " + name + " is already in use.");
            if (!DefineDosDevice(RawTarget, name, device)) throw new Win32Exception();
            mapped = name;
            CheckConnection();
            using (var check = Open(@"\\?\" + name + @"\"))
            {
                if (RootDevice(check) != device || ReadLabel(check) != Label)
                    throw new IOException("Drive letter resolved to a different volume.");
            }
        }

        public void CheckConnection()
        {
            if (mapped == null || Target(mapped) != device)
                throw new IOException("Drive letter mapping changed.");
            CheckPartition(false);
        }

        public void Dispose()
        {
            try
            {
                if (mapped != null && !DefineDosDevice(RawTarget | RemoveDefinition | ExactMatch, mapped, device))
                {
                    int error = Marshal.GetLastWin32Error();
                    if (error != 2) throw new Win32Exception(error);
                }
                mapped = null;
            }
            finally { root.Dispose(); }
        }
    }
}
