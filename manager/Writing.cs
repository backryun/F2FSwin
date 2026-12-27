// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using Microsoft.Win32;

namespace F2FSwin
{
    enum Outcome { Done, InUse, Refused }

    // Volumes are read-only unless their UUID is on this list. The driver
    // looks at it when it mounts a volume. With 2 instead of 1 it also brings
    // a volume up to date that Linux did not unmount. That is only right if
    // Linux does not sleep with the volume in use, so it never stays.
    static class Writing
    {
        const string List = @"SYSTEM\CurrentControlSet\Services\F2FSwin\Writable";

        public static List<string> Allowed()
        {
            using (RegistryKey key = Registry.LocalMachine.OpenSubKey(List))
                return key == null ? new List<string>() : key.GetValueNames()
                    .Where(name => name.Length == 36 && key.GetValueKind(name) == RegistryValueKind.DWord &&
                        ((int)key.GetValue(name) == 1 || (int)key.GetValue(name) == 2))
                    .Select(name => name.ToLowerInvariant()).ToList();
        }

        static void Set(string uuid, bool allow, bool recover = false)
        {
            if (allow)
                using (RegistryKey key = Registry.LocalMachine.CreateSubKey(List)) key.SetValue(uuid, recover ? 2 : 1, RegistryValueKind.DWord);
            else
                using (RegistryKey key = Registry.LocalMachine.OpenSubKey(List, true))
                    if (key != null) key.DeleteValue(uuid, false);
        }

        // Before the service goes away, so that a later one starts from nothing.
        public static void Forget() { Registry.LocalMachine.DeleteSubKeyTree(List, false); }

        // Mounts the volume again, which needs all of its files closed. If that
        // or writing itself does not work, everything stays as it was. Copies
        // of a disk share the UUID, so there can be more than one partition.
        public static Outcome Change(string uuid, bool allow, bool recover, out List<Partition> busy)
        {
            bool before = Allowed().Contains(uuid);
            try { return Change(uuid, allow, recover, before, out busy); }
            finally { if (recover && Allowed().Contains(uuid)) Set(uuid, true); }
        }

        static Outcome Change(string uuid, bool allow, bool recover, bool before, out List<Partition> busy)
        {
            List<Partition> partitions = Disks.Find().Where(p => p.Uuid == uuid).ToList();
            Set(uuid, allow, recover);
            busy = partitions.Where(p => !Disks.Dismount(p, 30)).ToList();
            if (busy.Count != 0)
            {
                Set(uuid, before);
                foreach (Partition partition in partitions.Except(busy)) Disks.Dismount(partition, 30);
                foreach (Partition partition in partitions) Disks.Touch(partition);
                Log.Write("writing: " + uuid + " in use");
                return Outcome.InUse;
            }
            bool refused = allow && partitions.Count != 0;
            foreach (Partition partition in partitions)
            {
                Access access = Access.None;
                for (int i = 0; i < 30 && access == Access.None; ++i)
                {
                    if (i != 0) Thread.Sleep(100);
                    access = Disks.Mount(partition);
                }
                if (access == Access.Write) refused = false;
            }
            if (refused) Set(uuid, before);
            Log.Write("writing: " + uuid + (recover ? " recovery" : "") + (refused ? " refused" : allow ? " allowed" : " off"));
            return refused ? Outcome.Refused : Outcome.Done;
        }
    }
}
