// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Linq;
using System.Reflection;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace F2FSwin
{
    sealed class MainForm : Form
    {
        readonly Label title = new Label(), detail = new Label();
        readonly Label[] facts = new Label[4];
        readonly Button main = new Button(), other = new Button(), remove = new Button();
        readonly ProgressBar progress = new ProgressBar();
        readonly Timer timer = new Timer { Interval = 2000 };
        Action onMain, onOther;
        bool working, offered;
        string letters = "";
        uint counted = UInt32.MaxValue;
        DateTime changed;

        public MainForm(bool startRemoving)
        {
            Text = "F2FSwin";
            Font = SystemFonts.MessageBoxFont;
            AutoScaleMode = AutoScaleMode.Dpi;
            AutoScaleDimensions = new SizeF(96, 96);
            FormBorderStyle = FormBorderStyle.FixedSingle;
            MaximizeBox = false;
            StartPosition = FormStartPosition.CenterScreen;
            ClientSize = new Size(520, 384);
            BackColor = SystemColors.Window;
            Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath);

            title.SetBounds(24, 20, 472, 32);
            title.Font = new Font(Font.FontFamily, 14, FontStyle.Bold);
            detail.SetBounds(24, 58, 472, 92);
            Controls.AddRange(new Control[] { title, detail });

            var names = new[]
            {
                F2FSwin.Text.Get("Driver", "드라이버"), F2FSwin.Text.Get("Mounted F2FS volumes", "연결된 F2FS 볼륨"),
                F2FSwin.Text.Get("Test signing", "테스트 서명"), F2FSwin.Text.Get("Secure Boot", "보안 부팅")
            };
            for (int i = 0; i < facts.Length; ++i)
            {
                var name = new Label { Text = names[i], ForeColor = SystemColors.GrayText };
                name.SetBounds(24, 160 + 24 * i, 190, 22);
                facts[i] = new Label();
                facts[i].SetBounds(220, 160 + 24 * i, 276, 22);
                Controls.AddRange(new Control[] { name, facts[i] });
            }

            progress.SetBounds(24, 262, 472, 6);
            progress.Style = ProgressBarStyle.Marquee;
            progress.Visible = false;
            main.SetBounds(24, 282, 150, 36);
            other.SetBounds(182, 282, 150, 36);
            remove.SetBounds(346, 282, 150, 36);
            remove.Text = F2FSwin.Text.Get("Remove...", "제거하고 되돌리기...");
            main.Click += (s, e) => onMain();
            other.Click += (s, e) => onOther();
            remove.Click += (s, e) => Remove();
            Controls.AddRange(new Control[] { progress, main, other, remove });

            var about = new LinkLabel { TextAlign = ContentAlignment.MiddleLeft };
            about.SetBounds(24, 340, 472, 24);
            string version = "F2FSwin " + Assembly.GetExecutingAssembly().GetName().Version.ToString(3) + "  ·  GPL-3.0  ·  ";
            about.Text = version + F2FSwin.Text.Get("Source code", "소스 코드");
            about.LinkArea = new LinkArea(version.Length, about.Text.Length - version.Length);
            about.LinkClicked += (s, e) => Browse(F2FSwin.Text.Home);
            Controls.Add(about);

            timer.Tick += (s, e) => { if (!working) ShowState(); };
            TopMost = true; // Or it can open behind other windows, as after a SmartScreen prompt.
            Shown += (s, e) =>
            {
                TopMost = false;
                Activate();
                ShowState();
                timer.Start();
                if (startRemoving) Remove();
            };
            FormClosing += (s, e) => e.Cancel = working && e.CloseReason == CloseReason.UserClosing;
        }

        // Do not run a browser with administrator rights.
        public static void Browse(string address) { Process.Start("explorer.exe", "\"" + address + "\""); }

        void Say(string headline, string text)
        {
            if (title.Text != headline) title.Text = headline;
            if (detail.Text != text) detail.Text = text;
        }

        void Offer(Button button, string text, Action action)
        {
            bool appears = text != null && !button.Visible;
            button.Visible = text != null;
            if (text != null && button.Text != text) button.Text = text;
            // An error may have hidden it for a moment, which moved the focus.
            if (appears && button == main && ActiveControl == remove) main.Focus();
            if (button == main) onMain = action; else onOther = action;
            if (button == other) offered = true;
        }

        void ShowState()
        {
            try { ReadState(); }
            catch (Exception e)
            {
                Say(F2FSwin.Text.Get("Cannot read the state", "상태를 읽을 수 없습니다"), e.Message);
                Offer(main, null, null);
                Offer(other, null, null);
            }
        }

        void ReadState()
        {
            Func<string, string, string> get = F2FSwin.Text.Get;
            bool secureBoot = Machine.SecureBoot, testSigning = Machine.TestSigning, running = Driver.Running;
            bool? enabled = Driver.Enabled;
            Driver.Control control = running ? Driver.State : new Driver.Control();
            bool on = running && control.Paused == 0;
            facts[0].Text = !enabled.HasValue ? get("Not installed", "설치되지 않음") : on ? get("On", "켜짐") : get("Off", "꺼짐");
            uint volumes = on ? control.Volumes : 0;
            if (volumes != counted) changed = DateTime.UtcNow;
            // This reads from every disk, so do it only after a change. Drive
            // letters can follow a few seconds later.
            if (volumes != counted || DateTime.UtcNow - changed < TimeSpan.FromSeconds(10))
            {
                List<string> writable = Writing.Allowed();
                letters = String.Join(", ", Disks.Find().Where(p => p.Letters.Length != 0).Select(p => p.Letters +
                    (on && control.Writes && writable.Contains(p.Uuid) && Disks.Mount(p) == Access.Write ? get(" writable", " 쓰기") : "")));
                counted = volumes;
            }
            facts[1].Text = !on ? "-" : volumes == 0 ? "0" :
                volumes + " (" + (letters.Length != 0 ? letters : get("no drive letter", "드라이브 문자 없음")) + ")";
            facts[2].Text = testSigning ? get("On", "켜짐") : get("Off", "꺼짐");
            facts[3].Text = secureBoot ? get("On", "켜짐") : get("Off", "꺼짐");
            remove.Visible = Setup.Installed;
            offered = false;

            if (Setup.Pending && secureBoot)
            {
                Say(get("Secure Boot is still on", "보안 부팅이 아직 켜져 있습니다"),
                    get("Turn it off in the UEFI settings. Setup then continues by itself.",
                        "UEFI 설정에서 보안 부팅을 끄면 설치가 저절로 이어집니다."));
                Offer(main, get("Open settings...", "설정 열기..."), Install);
                Offer(other, get("Cancel setup", "설치 취소"), () => Work(() => { Setup.Cancel(); return null; }));
            }
            else if (Setup.Pending)
            {
                Say(get("Setup is not finished", "설치가 아직 끝나지 않았습니다"),
                    get("Restart Windows to continue.", "Windows를 다시 시작하면 이어집니다."));
                Offer(main, get("Restart...", "다시 시작..."), () => Restart(Setup.After.Restart, Reason.Install));
                Offer(other, get("Cancel setup", "설치 취소"), () => Work(() => { Setup.Cancel(); return null; }));
            }
            else if (Setup.Failed)
            {
                Say(get("Setup could not finish", "설치를 끝내지 못했습니다"),
                    get("Windows restarted, but test signing did not turn on. Company policies can prevent this. Details are in setup.log in the program folder.",
                        "다시 시작했지만 테스트 서명이 켜지지 않았습니다. 회사에서 관리하는 PC라면 정책으로 막혀 있을 수 있습니다. 자세한 내용은 프로그램 폴더의 setup.log에 있습니다."));
                Offer(main, get("Try again...", "다시 시도..."), Install);
            }
            else if (!enabled.HasValue && Machine.Unsupported != null)
            {
                Say(get("F2FSwin does not run on this PC", "이 PC에서는 F2FSwin을 쓸 수 없습니다"), Machine.Unsupported);
                Offer(main, null, null);
            }
            else if (!enabled.HasValue)
            {
                Say(get("F2FSwin is not installed", "F2FSwin이 설치되어 있지 않습니다"),
                    get("The driver lets Windows open F2FS disks. They are read-only unless you allow writing.\n\nThis preview has a test signature. Windows accepts that only with Secure Boot off and test signing on. Setup guides you through both, and removing F2FSwin restores them.",
                        "Windows에서 F2FS 디스크를 열게 해 주는 드라이버입니다. 따로 허용하지 않으면 읽기 전용입니다.\n\n미리 보기 버전은 테스트용 서명을 쓰므로 보안 부팅을 끄고 테스트 서명을 켜야 합니다. 설치 과정에서 안내하고, 제거할 때 되돌립니다."));
                Offer(main, get("Install...", "설치..."), Install);
            }
            else if (!running && SystemInformation.BootMode != BootMode.Normal)
            {
                Say(get("Windows is in safe mode", "Windows가 안전 모드입니다"),
                    get("The driver does not run in safe mode. If it causes trouble, you can remove it here.",
                        "안전 모드에서는 드라이버가 실행되지 않습니다. 드라이버 때문에 문제가 생겼다면 여기에서 제거할 수 있습니다."));
                Offer(main, null, null);
            }
            else if (!testSigning && !running)
            {
                Say(get("Windows does not accept the driver", "Windows가 드라이버를 허용하지 않습니다"),
                    get("Secure Boot or test signing was changed after setup.", "설치한 뒤 보안 부팅이나 테스트 서명 설정이 바뀌었습니다."));
                Offer(main, get("Set up again...", "다시 설정..."), Install);
            }
            else if (!Driver.Current)
            {
                Say(get("Another version is installed", "다른 버전이 설치되어 있습니다"),
                    get("Install the driver that comes with this program. It takes effect after a restart.",
                        "이 프로그램에 든 드라이버로 바꿉니다. 다시 시작한 뒤 적용됩니다."));
                Offer(main, get("Update...", "업데이트..."), Install);
            }
            else if (on && (Driver.Outdated || !control.Writes))
            {
                Say(get("The update is not finished", "업데이트가 아직 끝나지 않았습니다"),
                    get("The older driver keeps working until Windows restarts. Shutting down may not be enough.",
                        "Windows를 다시 시작할 때까지는 이전 드라이버가 동작합니다. PC를 종료했다가 켜는 것으로는 부족할 수 있습니다."));
                Offer(main, get("Restart...", "다시 시작..."), () => Restart(Setup.After.Restart, Reason.Update));
                Offer(other, get("Turn off", "끄기"), () => Work(() => InUse(Driver.TurnOff())));
            }
            else if (Setup.Installed && !Setup.Current)
            {
                Say(get("Another version is installed", "다른 버전이 설치되어 있습니다"),
                    get("This version has the same driver, so Windows does not have to restart.",
                        "설치된 프로그램을 이 버전으로 바꿉니다. 드라이버는 같아서 다시 시작하지 않아도 됩니다."));
                Offer(main, get("Update", "업데이트"), Install);
            }
            else if (on)
            {
                Say(get("F2FSwin is on", "F2FSwin이 켜져 있습니다"),
                    get("F2FS disks open in Explorer. They are read-only unless you allow writing.\n\nTurning the driver off dismounts them, and it stays off after a restart.",
                        "F2FS 디스크가 탐색기에 나타납니다. 쓰기를 허용하기 전에는 읽기 전용입니다.\n\n끄면 볼륨 연결을 해제하고, 다시 시작해도 꺼진 상태로 둡니다."));
                Offer(main, get("Turn off", "끄기"), () => Work(() => InUse(Driver.TurnOff())));
                Offer(other, get("Writing...", "쓰기 설정..."), SetWriting);
            }
            else
            {
                Say(get("F2FSwin is off", "F2FSwin이 꺼져 있습니다"),
                    get("F2FS disks cannot be read. Turn the driver on to use them again.",
                        "지금은 F2FS 디스크를 읽을 수 없습니다. 켜면 바로 다시 연결합니다.") +
                    // Only partitions with a Windows type keep their letter now.
                    (letters.Length == 0 ? "" : "\n\n" + get(
                        "Windows may offer to format " + letters + " if you open it. That would erase the F2FS disk, so choose Cancel.",
                        letters + " 드라이브를 열면 Windows가 포맷하라고 할 수 있습니다. 포맷하면 F2FS 디스크의 데이터가 지워지니 취소하세요.")));
                Offer(main, get("Turn on", "켜기"), () => Work(() => { Driver.TurnOn(); return null; }));
            }
            // Hiding the button any earlier would move the focus on every tick.
            if (!offered) Offer(other, null, null);
        }

        void SetWriting()
        {
            using (var dialog = new VolumesForm()) dialog.ShowDialog(this);
            counted = UInt32.MaxValue;
            ShowState();
        }

        public static string InUse(List<Partition> busy)
        {
            return busy == null || busy.Count == 0 ? null : F2FSwin.Text.Get(
                "Close the programs and folders that use these volumes and try again.\n\n",
                "다음 볼륨을 사용하는 프로그램과 폴더를 닫고 다시 시도하세요.\n\n") + String.Join("\n", busy);
        }

        // Runs outside the window's thread. The result is a message or null.
        async void Work(Func<string> action, Action then = null)
        {
            working = true;
            main.Enabled = other.Enabled = remove.Enabled = false;
            progress.Visible = true;
            string problem;
            try { problem = await Task.Run(action); }
            catch (Exception e) { problem = e.Message; }
            progress.Visible = false;
            main.Enabled = other.Enabled = remove.Enabled = true;
            working = false;
            counted = UInt32.MaxValue;
            if (problem != null) MessageBox.Show(this, problem, "F2FSwin", MessageBoxButtons.OK, MessageBoxIcon.Warning);
            else if (then != null) then();
            if (IsDisposed || !Visible) return;
            ShowState();
            main.Focus(); // Disabling the button moved the focus to the link.
        }

        void Install()
        {
            Step step;
            try { step = Plan.Next(Machine.SecureBoot, Machine.TestSigning, false, 0); }
            catch (Exception e) { MessageBox.Show(this, e.Message, "F2FSwin"); return; }
            if (step != Step.InstallDriver)
                using (var dialog = new RestartForm(step == Step.OpenFirmware ? Setup.After.Firmware : Setup.After.Restart, Reason.Install))
                    if (dialog.ShowDialog(this) != DialogResult.OK) return;
            Setup.After after = Setup.After.Nothing;
            Work(() =>
            {
                after = Setup.Begin();
                if (after != Setup.After.Nothing) Setup.ShowAfterSignIn();
                return null;
            }, () =>
            {
                if (after == Setup.After.Nothing) return;
                if (step == Step.InstallDriver) Restart(after, Reason.Update); // An older driver is loaded.
                else Go(after);
            });
        }

        void Remove()
        {
            bool firmware = Setup.WillRestoreSecureBoot;
            using (var dialog = new RestartForm(firmware ? Setup.After.Firmware : Setup.After.Restart, Reason.Remove))
                if (dialog.ShowDialog(this) != DialogResult.OK) return;
            Setup.After after = Setup.After.Nothing;
            Work(() => { after = Setup.Remove(); return null; }, () =>
            {
                if (after != Setup.After.Nothing) Go(after);
                else Close();
            });
        }

        void Restart(Setup.After after, Reason reason)
        {
            using (var dialog = new RestartForm(after, reason))
                if (dialog.ShowDialog(this) == DialogResult.OK) Go(after);
        }

        void Go(Setup.After after)
        {
            Work(() => { Machine.Restart(after == Setup.After.Firmware && Machine.CanOpenFirmware); return null; }, Close);
        }
    }

    enum Reason { Install, Update, Remove }

    // Says what happens next before Windows restarts.
    sealed class RestartForm : Form
    {
        public RestartForm(Setup.After after, Reason reason)
        {
            bool removing = reason == Reason.Remove;
            Func<string, string, string> get = F2FSwin.Text.Get;
            bool firmware = after == Setup.After.Firmware, opens = firmware && Machine.CanOpenFirmware, locked = Machine.BitLocker;
            Text = "F2FSwin";
            Font = SystemFonts.MessageBoxFont;
            AutoScaleMode = AutoScaleMode.Dpi;
            AutoScaleDimensions = new SizeF(96, 96);
            FormBorderStyle = FormBorderStyle.FixedDialog;
            MaximizeBox = MinimizeBox = ShowInTaskbar = false;
            StartPosition = FormStartPosition.CenterParent;
            BackColor = SystemColors.Window;

            string text = "";
            if (firmware)
            {
                text += opens ?
                    get("Windows restarts and opens the UEFI settings of this PC. Take a photo of these steps first.",
                        "PC를 다시 시작해 UEFI 설정 화면을 엽니다. 이 창은 사라지니 아래 순서를 사진으로 찍어 두세요.") :
                    get("This PC cannot open its UEFI settings from Windows. When it restarts, press the key shown on the screen, often F2, Del or F10. Take a photo of these steps first.",
                        "이 PC는 Windows에서 UEFI 설정을 바로 열 수 없습니다. 다시 시작할 때 화면에 나오는 키(보통 F2, Del, F10)를 눌러 들어가세요. 아래 순서를 사진으로 찍어 두세요.");
                text += "\n\n" + get("1. Find Secure Boot, usually under Boot or Security.", "1. Secure Boot(보안 부팅)를 찾습니다. 보통 Boot나 Security 메뉴에 있습니다.");
                text += "\n" + (removing ? get("2. Set it to Enabled.", "2. Enabled(사용)로 바꿉니다.") : get("2. Set it to Disabled.", "2. Disabled(사용 안 함)로 바꿉니다."));
                text += "\n" + get("3. Save and exit, usually with F10.", "3. 저장하고 나갑니다. 보통 F10 키입니다.");
            }
            else text += get("Windows has to restart.", "Windows를 다시 시작합니다.");
            text += "\n\n" + (removing ?
                get("The driver, the program and the test signing setting are removed.", "드라이버와 프로그램을 제거하고 테스트 서명 설정을 되돌립니다.") :
                firmware ? get("The rest is automatic. Windows restarts once more on its own.", "나머지는 자동입니다. Windows가 스스로 한 번 더 다시 시작한 뒤 설치가 끝납니다.") :
                reason == Reason.Update ? get("The new driver takes over after a restart. Until then the old one keeps working. Shutting down may not be enough.",
                    "새 드라이버는 다시 시작한 뒤 적용됩니다. 그때까지는 이전 드라이버가 계속 동작합니다. PC를 종료했다가 켜는 것으로는 부족할 수 있습니다.") :
                get("Setup finishes by itself.", "설치는 자동으로 끝납니다."));
            if (reason == Reason.Install)
                text += "\n\n" + get("With test signing on, Windows also accepts other drivers with test signatures, and some games refuse to start.",
                    "테스트 서명을 켜면 다른 테스트용 드라이버도 실행될 수 있고, 일부 게임은 실행되지 않습니다.");
            text += "\n\n" + get("Save your work first.", "작업 중인 내용을 먼저 저장하세요.");

            var body = new Label { Text = text, AutoSize = true, MaximumSize = new Size(472, 0), Location = new Point(24, 20) };
            Controls.Add(body);
            int y = 20 + body.GetPreferredSize(new Size(472, 0)).Height + 16;
            var go = new Button { Text = get("Restart", "다시 시작"), DialogResult = DialogResult.OK };
            if (locked)
            {
                var link = new LinkLabel { AutoSize = true, MaximumSize = new Size(472, 0), Location = new Point(24, y) };
                string start = get("BitLocker is on. Setup suspends it during the change, but this PC may still ask for the recovery key. ",
                    "BitLocker가 켜져 있습니다. 바꾸는 동안 잠시 멈추지만, 그래도 복구 키를 물을 수 있습니다. ");
                link.Text = start + get("Find the key", "복구 키 찾기");
                link.LinkArea = new LinkArea(start.Length, link.Text.Length - start.Length);
                link.LinkClicked += (s, e) => MainForm.Browse("https://aka.ms/myrecoverykey");
                Controls.Add(link);
                y += link.GetPreferredSize(new Size(472, 0)).Height + 8;
                var known = new CheckBox { AutoSize = true, Location = new Point(24, y), Text = get("I have the recovery key.", "복구 키를 가지고 있습니다.") };
                known.CheckedChanged += (s, e) => go.Enabled = known.Checked;
                go.Enabled = false;
                Controls.Add(known);
                y += known.GetPreferredSize(Size.Empty).Height + 16;
            }
            var stop = new Button { Text = get("Cancel", "취소"), DialogResult = DialogResult.Cancel };
            go.SetBounds(238, y, 125, 34);
            stop.SetBounds(371, y, 125, 34);
            Controls.AddRange(new Control[] { go, stop });
            CancelButton = stop;
            ClientSize = new Size(520, y + 54);
        }
    }
}
