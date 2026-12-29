// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Security;
using System.Security.Principal;
using System.Threading;
using Microsoft.Win32;

namespace F2FSwin
{
    // Installs and removes the program and the driver. What is still to do
    // after a restart is kept in the registry, and a task picks it up.
    static class Setup
    {
        const string Settings = @"SOFTWARE\F2FSwin";
        const string Uninstall = @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\F2FSwin";
        const string BootTask = "F2FSwin Setup", ResultTask = "F2FSwin Result";

        public static readonly string Program = Path.Combine(Log.Folder, "F2FSwin.exe");
        static readonly string Shortcut = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.CommonPrograms), "F2FSwin.lnk");

        static int Get(string name)
        {
            using (RegistryKey key = Registry.LocalMachine.OpenSubKey(Settings))
                return key == null ? 0 : Convert.ToInt32(key.GetValue(name, 0));
        }

        static void Set(string name, int value)
        {
            using (RegistryKey key = Registry.LocalMachine.CreateSubKey(Settings)) key.SetValue(name, value, RegistryValueKind.DWord);
        }

        public static bool Installed { get { return File.Exists(Program); } }
        // A new version can come with the same driver.
        public static bool Current
        {
            get
            {
                Assembly self = Assembly.GetExecutingAssembly();
                return String.Equals(self.Location, Program, StringComparison.OrdinalIgnoreCase) ||
                    FileVersionInfo.GetVersionInfo(Program).FileVersion == self.GetName().Version.ToString();
            }
        }
        // The user asked for the driver, and a restart is still ahead.
        public static bool Pending { get { return Get("Pending") != 0; } }
        // Setup stopped because a restart did not have the expected effect.
        public static bool Failed { get { return Get("Failed") != 0; } }

        public static bool WillRestoreSecureBoot { get { return Get("SecureBootWasOn") != 0 && !Machine.SecureBoot; } }

        public static Step NextStep
        {
            get { return Plan.Next(Machine.SecureBoot, Machine.TestSigning, Get("AwaitTestSigning") != 0, Get("Boots")); }
        }

        // One operation at a time, across the window and the task.
        static T Alone<T>(Func<T> action)
        {
            using (var mutex = new Mutex(false, @"Global\F2FSwinSetup"))
            {
                bool owned;
                try { owned = mutex.WaitOne(60000); }
                catch (AbandonedMutexException) { owned = true; }
                if (!owned) throw new TimeoutException(Text.Get("Setup is already running.", "설치가 이미 진행 중입니다."));
                try { return action(); }
                catch (Exception e)
                {
                    Log.Write("error: " + e);
                    throw;
                }
                finally { mutex.ReleaseMutex(); }
            }
        }

        // Returns whether the caller has to restart Windows, and to where.
        public enum After { Nothing, Restart, Firmware }

        public static After Begin()
        {
            return Alone(() =>
            {
                string problem = Machine.Unsupported;
                if (problem != null) throw new PlatformNotSupportedException(problem);
                CopyProgram();
                if (Get("Installed") == 0)
                {
                    // To put things back the way they were, not to a fixed state.
                    Set("SecureBootWasOn", Machine.SecureBoot ? 1 : 0);
                    Set("Installed", 1);
                }
                Set("Failed", 0);
                Set("Boots", 0);
                Set("AwaitTestSigning", 0);
                return Advance();
            });
        }

        static After Advance()
        {
            Step step = NextStep;
            Log.Write("step " + step + " secureboot=" + Machine.SecureBoot + " testsigning=" + Machine.TestSigning);
            if (step == Step.InstallDriver)
            {
                bool active = Driver.Install();
                Finish(false);
                return active ? After.Nothing : After.Restart;
            }
            if (step == Step.GiveUp)
            {
                Finish(true);
                return After.Nothing;
            }
            if (Machine.SuspendBitLocker(Plan.Restarts(step))) Set("Suspended", 1);
            if (step == Step.SetTestSigning)
            {
                Machine.SetTestSigning(true);
                Set("SetTestSigning", 1);
                Set("AwaitTestSigning", 1);
            }
            Set("Pending", 1);
            AddTask(BootTask, "<BootTrigger><Enabled>true</Enabled></BootTrigger>",
                "<UserId>S-1-5-18</UserId><RunLevel>HighestAvailable</RunLevel>", "/continue");
            return step == Step.OpenFirmware ? After.Firmware : After.Restart;
        }

        static void Finish(bool failed)
        {
            Set("Pending", 0);
            Set("AwaitTestSigning", 0);
            Set("Failed", failed ? 1 : 0);
            RemoveTask(BootTask);
            if (Get("Suspended") != 0)
            {
                // It also resumes by itself after the restarts.
                try { Machine.ResumeBitLocker(); }
                catch (Exception e) { Log.Write("BitLocker: " + e.Message); }
                Set("Suspended", 0);
            }
            Log.Write(failed ? "setup failed" : "setup finished");
        }

        // Runs as SYSTEM when Windows starts, usually before anyone signs in.
        public static void Continue()
        {
            After after = Alone(() =>
            {
                if (!Pending) return After.Nothing;
                Set("Boots", Get("Boots") + 1);
                // With Secure Boot still on, leave the choice to the user.
                return NextStep == Step.OpenFirmware ? After.Nothing : Advance();
            });
            if (after == After.Nothing) return;
            // This normally runs seconds after the start, before anyone could
            // open a file. Give notice if it was late.
            if (Environment.TickCount >= 0 && Environment.TickCount < 60000) Machine.Restart(false);
            else Machine.Restart(false, 60, Text.Get("F2FSwin setup restarts Windows to turn on test signing. Save your work.",
                "F2FSwin 설치를 이어가기 위해 1분 뒤 다시 시작합니다. 작업을 저장하세요."));
        }

        // Show the result once after the next sign-in, without asking for elevation again.
        public static void ShowAfterSignIn()
        {
            string user = WindowsIdentity.GetCurrent().User.Value;
            AddTask(ResultTask, "<LogonTrigger><Enabled>true</Enabled><UserId>" + user + "</UserId></LogonTrigger>",
                "<UserId>" + user + "</UserId><LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel>", "/result");
        }

        // Someone can sign in while the other task still works, even before it
        // restarts Windows. Show the window once there is something to say.
        public static void AwaitResult()
        {
            for (int i = 0; i < 120 && Pending && NextStep != Step.OpenFirmware; ++i) Thread.Sleep(1000);
            RemoveTask(ResultTask);
        }

        public static void Cancel()
        {
            Alone(() =>
            {
                if (Get("AwaitTestSigning") != 0 && Get("SetTestSigning") != 0)
                {
                    Machine.SetTestSigning(false);
                    Set("SetTestSigning", 0);
                }
                Finish(false);
                RemoveTask(ResultTask);
                return true;
            });
        }

        // A loaded driver keeps working until the restart, so nothing has to be
        // closed first.
        public static After Remove()
        {
            return Alone(() =>
            {
                bool loaded = Driver.Running;
                Driver.Remove();
                bool unsign = Get("SetTestSigning") != 0, firmware = WillRestoreSecureBoot;
                if (unsign || firmware)
                {
                    Machine.SuspendBitLocker(1);
                    if (unsign) Machine.SetTestSigning(false);
                }
                RemoveTask(BootTask);
                RemoveTask(ResultTask);
                RemoveProgram();
                return firmware ? After.Firmware : unsign || loaded ? After.Restart : After.Nothing;
            });
        }

        static void CopyProgram()
        {
            string self = Assembly.GetExecutingAssembly().Location;
            Directory.CreateDirectory(Path.Combine(Log.Folder, "licenses"));
            if (!String.Equals(self, Program, StringComparison.OrdinalIgnoreCase))
            {
                Later.MakeRoom(Program);
                // Copy the contents only. A download carries a mark that would
                // bring up a warning on every start, a CD the read-only flag.
                File.WriteAllBytes(Program, File.ReadAllBytes(self));
            }
            foreach (string name in Assembly.GetExecutingAssembly().GetManifestResourceNames())
            {
                if (!name.StartsWith("licenses/")) continue;
                using (Stream from = Assembly.GetExecutingAssembly().GetManifestResourceStream(name))
                using (FileStream to = File.Create(Path.Combine(Log.Folder, "licenses", Path.GetFileName(name))))
                    from.CopyTo(to);
            }
            using (RegistryKey key = Registry.LocalMachine.CreateSubKey(Uninstall))
            {
                key.SetValue("DisplayName", "F2FSwin");
                key.SetValue("DisplayVersion", Assembly.GetExecutingAssembly().GetName().Version.ToString(3));
                key.SetValue("DisplayIcon", Program);
                key.SetValue("Publisher", "F2FSwin");
                key.SetValue("URLInfoAbout", Text.Home);
                key.SetValue("InstallLocation", Log.Folder);
                key.SetValue("UninstallString", "\"" + Program + "\" /remove");
                key.SetValue("NoModify", 1, RegistryValueKind.DWord);
                key.SetValue("NoRepair", 1, RegistryValueKind.DWord);
            }
            Type type = Type.GetTypeFromProgID("WScript.Shell");
            dynamic shell = Activator.CreateInstance(type);
            dynamic link = shell.CreateShortcut(Shortcut);
            link.TargetPath = Program;
            link.Description = Text.Get("Turn the F2FS driver on or off", "F2FS 드라이버 켜기와 끄기");
            link.Save();
            Log.Write("program " + Assembly.GetExecutingAssembly().GetName().Version + " copied");
        }

        static void RemoveProgram()
        {
            Registry.LocalMachine.DeleteSubKeyTree(Uninstall, false);
            Registry.LocalMachine.DeleteSubKeyTree(Settings, false);
            File.Delete(Shortcut);
            Log.Off = true; // Or the next line would bring the file back.
            foreach (string file in Directory.Exists(Log.Folder) ?
                     Directory.GetFiles(Log.Folder, "*", SearchOption.AllDirectories) : new string[0]) Later.Delete(file);
            Later.Delete(Path.Combine(Log.Folder, "licenses"));
            Later.Delete(Log.Folder);
        }

        static void AddTask(string name, string trigger, string principal, string argument)
        {
            string xml = "<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n" +
                "<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">" +
                "<Triggers>" + trigger + "</Triggers>" +
                "<Principals><Principal id=\"A\">" + principal + "</Principal></Principals>" +
                "<Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>" +
                "<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>" +
                "<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>" +
                "<ExecutionTimeLimit>PT0S</ExecutionTimeLimit><Priority>4</Priority></Settings>" +
                "<Actions Context=\"A\"><Exec><Command>" + SecurityElement.Escape(Program) + "</Command>" +
                "<Arguments>" + argument + "</Arguments></Exec></Actions></Task>";
            string file = Path.Combine(Log.Folder, "task.xml");
            File.WriteAllText(file, xml, System.Text.Encoding.Unicode);
            try { Machine.Run("schtasks.exe", "/Create /F /TN \"" + name + "\" /XML \"" + file + "\""); }
            finally { File.Delete(file); }
        }

        static void RemoveTask(string name)
        {
            try { Machine.Run("schtasks.exe", "/Delete /F /TN \"" + name + "\""); }
            catch (IOException) { } // There was none.
        }
    }

    static class Later
    {
        [System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
        static extern bool MoveFileExW(string from, string to, uint flags);

        // A program that is running can be renamed, but not replaced.
        public static void MakeRoom(string file)
        {
            if (!File.Exists(file)) return;
            File.SetAttributes(file, FileAttributes.Normal);
            try { File.Delete(file); }
            catch (UnauthorizedAccessException)
            {
                string old = file + "." + Guid.NewGuid().ToString("N").Substring(0, 8) + ".old";
                File.Move(file, old);
                MoveFileExW(old, null, 4);
            }
        }

        // A running program cannot delete itself. Windows does it on the next start.
        public static void Delete(string path)
        {
            try
            {
                if (File.Exists(path))
                {
                    File.SetAttributes(path, FileAttributes.Normal);
                    File.Delete(path);
                }
                else if (Directory.Exists(path)) Directory.Delete(path);
            }
            catch (IOException) { MoveFileExW(path, null, 4); }
            catch (UnauthorizedAccessException) { MoveFileExW(path, null, 4); }
        }
    }
}
