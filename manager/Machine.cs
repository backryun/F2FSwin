// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Management;
using System.Runtime.InteropServices;

namespace F2FSwin
{
    // Boot settings of this PC. Nothing here changes Secure Boot itself.
    static class Machine
    {
        [DllImport("ntdll.dll")]
        static extern int NtQuerySystemInformation(int type, byte[] data, int size, out int used);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern uint GetFirmwareEnvironmentVariableW(string name, string guid, byte[] data, uint size);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool SetFirmwareEnvironmentVariableW(string name, string guid, byte[] data, uint size);
        [DllImport("kernel32.dll")]
        static extern IntPtr GetCurrentProcess();
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool IsWow64Process2(IntPtr process, out ushort emulated, out ushort native);

        // Null if the driver can run here. Ask before changing any boot setting.
        public static string Unsupported
        {
            get
            {
                int build = Environment.OSVersion.Version.Build;
                ushort emulated, native = 0;
                // Windows on Arm runs this program, but could not load the driver.
                if (build >= 10586 && !IsWow64Process2(GetCurrentProcess(), out emulated, out native)) throw new Win32Exception();
                return Plan.Supports(build, native) ? null : Text.Get(
                    "F2FSwin needs Windows 11 24H2 or later on a PC with a 64-bit Intel or AMD processor.",
                    "64비트 인텔 또는 AMD 프로세서와 Windows 11 24H2 이상이 필요합니다.");
            }
        }

        public static bool SecureBoot
        {
            get
            {
                var data = new byte[2]; // SYSTEM_SECUREBOOT_INFORMATION
                int used;
                return NtQuerySystemInformation(145, data, data.Length, out used) >= 0 && data[0] != 0;
            }
        }

        // Whether Windows started with it, not whether it is set for the next start.
        public static bool TestSigning
        {
            get
            {
                var data = new byte[8]; // SYSTEM_CODEINTEGRITY_INFORMATION
                data[0] = 8;
                int used;
                int status = NtQuerySystemInformation(103, data, data.Length, out used);
                if (status < 0) throw new IOException("Code integrity state: 0x" + status.ToString("X8"));
                return (data[4] & 2) != 0; // CODEINTEGRITY_OPTION_TESTSIGN
            }
        }

        // Whether "shutdown /fw" can open the UEFI settings. It fails with error
        // 203 until OsIndications exists, so create the variable empty.
        public static bool CanOpenFirmware
        {
            get
            {
                const string global = "{8be4df61-93ca-11d2-aa0d-00e098032b8c}", request = "OsIndications";
                Privilege.Enable("SeSystemEnvironmentPrivilege");
                var data = new byte[8];
                if (GetFirmwareEnvironmentVariableW("OsIndicationsSupported", global, data, 8) != 8 || (data[0] & 1) == 0)
                    return false;
                return GetFirmwareEnvironmentVariableW(request, global, data, 8) == 8 ||
                    (Marshal.GetLastWin32Error() == 203 && SetFirmwareEnvironmentVariableW(request, global, new byte[8], 8));
            }
        }

        static ManagementObject SystemVolume()
        {
            var scope = new ManagementScope(@"\\.\root\cimv2\Security\MicrosoftVolumeEncryption");
            string drive = Path.GetPathRoot(Environment.SystemDirectory).Substring(0, 2);
            var query = new ObjectQuery("SELECT * FROM Win32_EncryptableVolume WHERE DriveLetter='" + drive + "'");
            using (var found = new ManagementObjectSearcher(scope, query))
                foreach (ManagementObject volume in found.Get()) return volume;
            return null;
        }

        // Home editions without device encryption do not have the class.
        public static bool BitLocker
        {
            get
            {
                try
                {
                    using (ManagementObject volume = SystemVolume())
                        return volume != null && (uint)volume["ProtectionStatus"] == 1;
                }
                catch (ManagementException) { return false; }
                catch (COMException) { return false; }
            }
        }

        static void Protect(string method, object[] arguments)
        {
            using (ManagementObject volume = SystemVolume())
            {
                uint status = volume == null ? 0 : Convert.ToUInt32(volume.InvokeMethod(method, arguments));
                if (status != 0) throw new IOException("BitLocker " + method + ": 0x" + status.ToString("X8"));
            }
        }

        // Restarts until suspended protection comes back by itself.
        static int Left
        {
            get
            {
                try
                {
                    using (ManagementObject volume = SystemVolume())
                    using (ManagementBaseObject result = volume == null ? null : volume.InvokeMethod("GetSuspendCount", null, null))
                        return result == null || Convert.ToUInt32(result["ReturnValue"]) != 0 ? 0 : Convert.ToInt32(result["SuspendCount"]);
                }
                catch (ManagementException) { return 0; }
                catch (COMException) { return 0; }
            }
        }

        // Boot changes would otherwise make Windows ask for the recovery key.
        // Protection comes back by itself after the given number of restarts.
        // Returns false if it is off for long enough already.
        public static bool SuspendBitLocker(int restarts)
        {
            int left = Left; // Read this first, since protection may come back in between.
            if (!Plan.Suspend(BitLocker, left, restarts)) return false;
            // While it is suspended, Windows accepts a new number but ignores it.
            if (left != 0) ResumeBitLocker();
            Protect("DisableKeyProtectors", new object[] { (uint)restarts });
            Log.Write("BitLocker suspended for " + restarts);
            return true;
        }
        public static void ResumeBitLocker() { Protect("EnableKeyProtectors", null); }

        public static void SetTestSigning(bool on)
        {
            if (on) Run("bcdedit.exe", "/set {current} testsigning on");
            // Windows drops the setting by itself when it starts with Secure Boot on.
            else if (Run("bcdedit.exe", "/enum {current}").IndexOf("testsigning", StringComparison.OrdinalIgnoreCase) >= 0)
                Run("bcdedit.exe", "/deletevalue {current} testsigning");
        }

        // A nonzero delay also closes programs that do not respond.
        public static void Restart(bool firmware, int seconds = 0, string message = null)
        {
            Run("shutdown.exe", (firmware ? "/r /fw /t " : "/r /t ") + seconds + (message == null ? "" : " /c \"" + message + "\""));
        }

        public static string Run(string tool, string arguments)
        {
            var start = new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, tool), arguments)
            {
                UseShellExecute = false, CreateNoWindow = true,
                RedirectStandardOutput = true, RedirectStandardError = true
            };
            using (Process process = Process.Start(start))
            {
                string output = process.StandardOutput.ReadToEnd() + process.StandardError.ReadToEnd();
                process.WaitForExit();
                Log.Write(tool + " " + arguments + " = " + process.ExitCode);
                if (process.ExitCode != 0) throw new IOException(tool + ": " + output.Trim());
                return output;
            }
        }
    }

    static class Privilege
    {
        [StructLayout(LayoutKind.Sequential, Pack = 4)]
        struct State { public int Count; public long Luid; public int Attributes; }
        [DllImport("kernel32.dll")]
        static extern IntPtr GetCurrentProcess();
        [DllImport("kernel32.dll")]
        static extern bool CloseHandle(IntPtr handle);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);
        [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool LookupPrivilegeValueW(string system, string name, out long luid);
        [DllImport("advapi32.dll", SetLastError = true)]
        static extern bool AdjustTokenPrivileges(IntPtr token, bool none, ref State state, int size, IntPtr old, IntPtr used);

        public static void Enable(string name)
        {
            IntPtr token;
            if (!OpenProcessToken(GetCurrentProcess(), 0x28, out token)) throw new Win32Exception();
            try
            {
                var state = new State { Count = 1, Attributes = 2 };
                if (!LookupPrivilegeValueW(null, name, out state.Luid) ||
                    !AdjustTokenPrivileges(token, false, ref state, 0, IntPtr.Zero, IntPtr.Zero) ||
                    Marshal.GetLastWin32Error() != 0) throw new Win32Exception();
            }
            finally { CloseHandle(token); }
        }
    }

    static class Log
    {
        // Only administrators can write here, unlike in ProgramData.
        public static readonly string Folder = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "F2FSwin");

        public static bool Off;

        public static void Write(string text)
        {
            if (Off) return;
            try
            {
                if (Directory.Exists(Folder))
                    File.AppendAllText(Path.Combine(Folder, "setup.log"),
                        DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss ") + text.Replace("\r", "").Replace("\n", " ") + "\r\n",
                        new System.Text.UTF8Encoding(true));
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
    }
}
