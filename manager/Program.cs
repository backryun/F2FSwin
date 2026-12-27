// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace F2FSwin
{
    static class Program
    {
        const int Success = 0, Error = 1, Busy = 170, RestartNeeded = 3010;

        [DllImport("kernel32.dll")]
        static extern bool AttachConsole(int process);

        [STAThread]
        static int Main(string[] arguments)
        {
            string command = arguments.Length == 0 ? "" : arguments[0].ToLowerInvariant();
            if (command == "/continue")
            {
                try { Setup.Continue(); }
                catch (Exception) { return Error; } // In the log
                return Success;
            }
            if (command == "/quiet")
            {
                AttachConsole(-1);
                try
                {
                    return Quiet(arguments.Length > 1 ? arguments[1].ToLowerInvariant() : "", arguments.Length > 2 ? arguments[2] : "",
                        arguments.Length > 3 && arguments[3].ToLowerInvariant() == "/recover");
                }
                catch (Exception e)
                {
                    Console.Error.WriteLine(e.Message);
                    return Error;
                }
            }
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            if (command == "/result") Setup.AwaitResult();
            Application.Run(new MainForm(command == "/remove"));
            return Success;
        }

        // The same operations without a window, for scripts.
        static int Quiet(string command, string option, bool recover)
        {
            Setup.After after = Setup.After.Nothing;
            List<Partition> busy = null;
            switch (command)
            {
                case "install": after = Setup.Begin(); break;
                case "remove": after = Setup.Remove(); break;
                case "on": Driver.TurnOn(); break;
                case "off": busy = Driver.TurnOff(); break;
                case "write":
                case "read-only":
                    string uuid = FindVolume(option);
                    if (uuid == null)
                    {
                        Console.Error.WriteLine("Name one F2FS volume by its drive letter or UUID.");
                        return Error;
                    }
                    if (command == "write" && (!Driver.Running || !Driver.State.Writes || Driver.State.Paused != 0))
                    {
                        Console.Error.WriteLine("The driver is off or too old.");
                        return Error;
                    }
                    if (Writing.Change(uuid, command == "write", recover, out busy) == Outcome.Refused)
                    {
                        bool dirty = !recover && Disks.Find().Exists(p => p.Uuid == uuid && Disks.Mount(p) == Access.Read && Disks.NeedsRecovery(p));
                        Console.Error.WriteLine(dirty ? "Linux did not unmount this volume. If Linux is shut down and not just asleep, add /recover." :
                            "The driver cannot write to this volume.");
                        return Error;
                    }
                    break;
                case "status":
                    Console.WriteLine("Secure Boot: {0}", Machine.SecureBoot);
                    Console.WriteLine("Test signing: {0}", Machine.TestSigning);
                    Console.WriteLine("BitLocker: {0}", Machine.BitLocker);
                    Console.WriteLine("UEFI settings: {0}", Machine.CanOpenFirmware);
                    Console.WriteLine("Service: {0}", Driver.Enabled.HasValue ? Driver.Enabled.Value ? "enabled" : "disabled" : "none");
                    Console.WriteLine("Driver: {0}", !Driver.Running ? "not loaded" : Driver.State.Paused != 0 ? "paused" :
                        "running, volumes " + Driver.State.Volumes + (Driver.Outdated ? ", restart to finish the update" : ""));
                    bool on = Driver.Running && Driver.State.Paused == 0;
                    foreach (Partition partition in Disks.Find())
                        Console.WriteLine("F2FS: {0}, {1}, {2}", partition, partition.Uuid, !on ? "driver off" :
                            Disks.Mount(partition) == Access.Write ? "writable" :
                            Disks.NeedsRecovery(partition) ? "read-only, needs recovery" : "read-only");
                    Console.WriteLine("Setup: {0}", Setup.Pending ? "pending, " + Setup.NextStep : Setup.Failed ? "failed" : "idle");
                    break;
                default:
                    Console.Error.WriteLine("F2FSwin.exe /quiet install|remove|on|off|status [/restart]");
                    Console.Error.WriteLine("F2FSwin.exe /quiet write <drive letter or UUID> [/recover]");
                    Console.Error.WriteLine("F2FSwin.exe /quiet read-only <drive letter or UUID>");
                    return Error;
            }
            if (busy != null && busy.Count != 0)
            {
                Console.Error.WriteLine("In use: " + String.Join(", ", busy));
                return Busy;
            }
            if (after == Setup.After.Nothing) return Success;
            Console.WriteLine(after == Setup.After.Firmware ? "Restart and change Secure Boot in the UEFI settings." : "Restart needed.");
            if (option == "/restart") Machine.Restart(after == Setup.After.Firmware && Machine.CanOpenFirmware);
            return RestartNeeded;
        }

        // Also a volume that is not connected, if it may be written to.
        static string FindVolume(string name)
        {
            name = name.TrimEnd('\\').ToLowerInvariant();
            if (name.Length == 1) name += ":";
            Partition found = Disks.Find().Find(p => p.Uuid == name || Array.IndexOf(p.Letters.ToLowerInvariant().Split(',', ' '), name) >= 0);
            return found != null ? found.Uuid : Writing.Allowed().Contains(name) ? name : null;
        }
    }
}
