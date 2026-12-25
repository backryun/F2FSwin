// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Text;

namespace F2FSwin
{
    // What a partition says about itself in its first 8 KiB.
    public static class Superblock
    {
        public const int Bytes = 8192;
        const uint Magic = 0xF2F52010;

        // Two copies, 1 KiB into each 4 KiB block. Returns -1 without F2FS.
        public static int Find(byte[] data)
        {
            for (int at = 1024; at < Bytes; at += 4096)
                if (BitConverter.ToUInt32(data, at) == Magic) return at;
            return -1;
        }

        // The driver compares names in this form, which blkid shows as well.
        public static string Uuid(byte[] data, int at)
        {
            var text = new StringBuilder(36);
            for (int i = 0; i < 16; ++i)
            {
                if (i == 4 || i == 6 || i == 8 || i == 10) text.Append('-');
                text.Append(data[at + 108 + i].ToString("x2"));
            }
            return text.ToString();
        }

        public static string Label(byte[] data, int at)
        {
            var text = new StringBuilder();
            for (int i = 0; i < 32; ++i)
            {
                char c = (char)BitConverter.ToUInt16(data, at + 124 + 2 * i);
                if (c == 0) break;
                text.Append(Char.IsControl(c) || Char.IsSurrogate(c) ? '?' : c);
            }
            return text.ToString().Trim();
        }
    }
}
