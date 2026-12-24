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
                try { return Quiet(arguments.Length > 1 ? arguments[1].ToLowerInvariant() : "", arguments.Length > 2 && arguments[2] == "/restart"); }
                catch (Exception e)
                {
                    Console.Error.WriteLine(e.Message);
                    return Error;
                }
            }
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            if (command == "/result") Setup.AwaitResult();
            Application.Run(new MainForm(command == "/remove", command == "/result"));
            return Success;
        }

        // The same operations without a window, for scripts.
        static int Quiet(string command, bool restart)
        {
            Setup.After after = Setup.After.Nothing;
            List<Partition> busy = null;
            switch (command)
            {
                case "install": after = Setup.Begin(); break;
                case "remove": after = Setup.Remove(); break;
                case "on": Driver.TurnOn(); break;
                case "off": busy = Driver.TurnOff(); break;
                case "status":
                    Console.WriteLine("Secure Boot: {0}", Machine.SecureBoot);
                    Console.WriteLine("Test signing: {0}", Machine.TestSigning);
                    Console.WriteLine("BitLocker: {0}", Machine.BitLocker);
                    Console.WriteLine("UEFI settings: {0}", Machine.CanOpenFirmware);
                    Console.WriteLine("Service: {0}", Driver.Enabled.HasValue ? Driver.Enabled.Value ? "enabled" : "disabled" : "none");
                    Console.WriteLine("Driver: {0}", !Driver.Running ? "not loaded" : Driver.State.Paused != 0 ? "paused" :
                        "running, volumes " + Driver.State.Volumes);
                    foreach (Partition partition in Disks.Find()) Console.WriteLine("F2FS: {0}", partition);
                    Console.WriteLine("Setup: {0}", Setup.Pending ? "pending, " + Setup.NextStep : Setup.Failed ? "failed" : "idle");
                    break;
                default:
                    Console.Error.WriteLine("F2FSwin.exe /quiet install|remove|on|off|status [/restart]");
                    return Error;
            }
            if (busy != null && busy.Count != 0)
            {
                Console.Error.WriteLine("In use: " + String.Join(", ", busy));
                return Busy;
            }
            if (after == Setup.After.Nothing) return Success;
            Console.WriteLine(after == Setup.After.Firmware ? "Restart and change Secure Boot in the UEFI settings." : "Restart needed.");
            if (restart) Machine.Restart(after == Setup.After.Firmware && Machine.CanOpenFirmware);
            return RestartNeeded;
        }
    }
}
