// SPDX-License-Identifier: GPL-3.0-only
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Linq;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace F2FSwin
{
    // The connected volumes, and which of them the driver may write to.
    sealed class VolumesForm : Form
    {
        sealed class Entry
        {
            public string Uuid, Name, Size;
            public bool Allowed, Connected, Dirty;
            public Access Access;
        }

        readonly ListView list = new ListView();
        readonly Button change = new Button(), recover = new Button(), close = new Button();
        readonly ProgressBar progress = new ProgressBar();
        bool working;

        public VolumesForm()
        {
            Func<string, string, string> get = F2FSwin.Text.Get;
            Text = get("Writing to F2FS volumes", "F2FS 볼륨 쓰기 설정");
            Font = SystemFonts.MessageBoxFont;
            AutoScaleMode = AutoScaleMode.Dpi;
            AutoScaleDimensions = new SizeF(96, 96);
            FormBorderStyle = FormBorderStyle.FixedDialog;
            MaximizeBox = MinimizeBox = ShowInTaskbar = false;
            StartPosition = FormStartPosition.CenterParent;
            BackColor = SystemColors.Window;
            ClientSize = new Size(560, 330);

            var about = new Label
            {
                Text = get("Volumes are read-only until you allow writing. F2FSwin remembers your choice for each volume.",
                    "볼륨은 기본으로 읽기 전용입니다. 쓰기를 허용한 볼륨은 다음에 연결할 때도 기억합니다.")
            };
            about.SetBounds(20, 16, 520, 40);
            list.SetBounds(20, 62, 520, 190);
            list.View = View.Details;
            list.FullRowSelect = true;
            list.MultiSelect = false;
            list.HideSelection = false;
            list.HeaderStyle = ColumnHeaderStyle.Nonclickable;
            list.Columns.Add(get("Volume", "볼륨"));
            list.Columns.Add(get("Size", "크기"), 0, HorizontalAlignment.Right);
            list.Columns.Add(get("Access", "상태"));
            list.SelectedIndexChanged += (s, e) => ShowChoice();
            progress.SetBounds(20, 262, 520, 6);
            progress.Style = ProgressBarStyle.Marquee;
            progress.Visible = false;
            change.SetBounds(20, 280, 200, 34);
            change.Click += (s, e) => Change(false);
            recover.SetBounds(228, 280, 184, 34);
            recover.Text = get("Recover...", "복구하고 쓰기...");
            recover.Visible = false;
            recover.Click += (s, e) => Change(true);
            close.SetBounds(420, 280, 120, 34);
            close.Text = get("Close", "닫기");
            close.DialogResult = DialogResult.Cancel;
            CancelButton = close;
            Controls.AddRange(new Control[] { about, list, progress, change, recover, close });
            Load += (s, e) =>
            {
                int width = list.ClientSize.Width - SystemInformation.VerticalScrollBarWidth;
                list.Columns[0].Width = width * 54 / 100;
                list.Columns[1].Width = width * 15 / 100;
                list.Columns[2].Width = width * 31 / 100;
                Fill(null);
            };
            FormClosing += (s, e) => e.Cancel = working && e.CloseReason == CloseReason.UserClosing;
        }

        static string Capacity(long bytes)
        {
            return bytes >= 1L << 40 ? (bytes / (double)(1L << 40)).ToString("0.0") + " TB" :
                bytes >= 1L << 30 ? (bytes / (double)(1L << 30)).ToString("0.0") + " GB" : (bytes >> 20) + " MB";
        }

        static List<Entry> Read()
        {
            List<string> allowed = Writing.Allowed();
            var entries = Disks.Find().Select(p => new Entry
            {
                Uuid = p.Uuid, Connected = true, Allowed = allowed.Contains(p.Uuid), Access = Disks.Mount(p), Size = Capacity(p.Length),
                Name = p.Letters.Length == 0 ? (p.Label + " (" + p + ")").Trim() : (p.Letters + " " + p.Label).Trim(),
                Dirty = Disks.NeedsRecovery(p)
            }).ToList();
            // Also those that are not here now, so that a choice can be taken back.
            entries.AddRange(allowed.Where(uuid => entries.All(e => e.Uuid != uuid)).Select(uuid => new Entry
            {
                Uuid = uuid, Allowed = true, Size = "", Name = uuid
            }));
            return entries;
        }

        static string Describe(Entry entry)
        {
            Func<string, string, string> get = F2FSwin.Text.Get;
            if (!entry.Connected) return get("Allowed, not connected", "쓰기 허용, 연결 안 됨");
            if (entry.Access == Access.Write) return get("Writing allowed", "쓰기 허용");
            if (entry.Access == Access.None) return get("Cannot be opened", "열 수 없음");
            if (entry.Dirty) return get("Read-only, not unmounted", "읽기 전용, 복구 필요");
            return entry.Allowed ? get("Read-only for now", "지금은 읽기 전용") : get("Read-only", "읽기 전용");
        }

        Entry Selected { get { return list.SelectedItems.Count == 0 ? null : (Entry)list.SelectedItems[0].Tag; } }

        void ShowChoice()
        {
            Entry entry = Selected;
            change.Text = entry != null && entry.Allowed ? F2FSwin.Text.Get("Make read-only", "읽기 전용으로 바꾸기") :
                F2FSwin.Text.Get("Allow writing...", "쓰기 허용...");
            bool dirty = entry != null && entry.Access == Access.Read && entry.Dirty;
            change.Enabled = !working && entry != null && (entry.Allowed || entry.Access == Access.Read && !dirty);
            recover.Visible = dirty;
            recover.Enabled = !working;
        }

        // Runs outside the window's thread, since disks can be slow.
        async Task<string> Run(Func<string> action)
        {
            working = true;
            progress.Visible = true;
            list.Enabled = close.Enabled = false;
            ShowChoice();
            string problem;
            try { problem = await Task.Run(action); }
            catch (Exception e) { problem = e.Message; }
            working = false;
            progress.Visible = false;
            list.Enabled = close.Enabled = true;
            return problem;
        }

        async void Fill(string uuid)
        {
            List<Entry> entries = null;
            string problem = await Run(() => { entries = Read(); return null; });
            if (IsDisposed) return;
            list.BeginUpdate();
            list.Items.Clear();
            foreach (Entry entry in entries ?? new List<Entry>())
                list.Items.Add(new ListViewItem(new[] { entry.Name, entry.Size, Describe(entry) })
                {
                    Tag = entry, Selected = entry.Uuid == uuid
                });
            if (list.SelectedItems.Count == 0 && list.Items.Count != 0) list.Items[0].Selected = true;
            list.EndUpdate();
            list.Focus();
            ShowChoice();
            if (problem != null) Warn(problem);
        }

        void Warn(string text) { MessageBox.Show(this, text, "F2FSwin", MessageBoxButtons.OK, MessageBoxIcon.Warning); }

        bool Ask(string text)
        {
            return MessageBox.Show(this, text, "F2FSwin", MessageBoxButtons.OKCancel, MessageBoxIcon.Warning,
                MessageBoxDefaultButton.Button2) == DialogResult.OK;
        }

        async void Change(bool recovery)
        {
            Entry entry = Selected;
            if (entry == null) return;
            bool allow = recovery || !entry.Allowed;
            Func<string, string, string> get = F2FSwin.Text.Get;
            if (recovery && !Ask(get("Is Linux shut down?", "Linux를 완전히 종료했나요?") + "\n\n" + entry.Name + "\n\n" + get(
                "Linux did not unmount this volume, for example because of a power failure. F2FSwin can finish what Linux had saved. " +
                "The volume is writable after that.\n\n" +
                "A volume looks the same while Linux is only asleep (hibernated). Do not continue in that case, because Linux would damage " +
                "the volume when it wakes up. Start Linux and shut it down first.",
                "Linux가 이 볼륨을 정상적으로 분리하지 않았습니다. 전원이 끊긴 경우가 그렇습니다. Linux가 저장해 둔 내용까지 F2FSwin이 " +
                "마무리할 수 있고, 그다음부터 이 볼륨에 쓸 수 있습니다.\n\n" +
                "Linux가 최대 절전 모드로 잠들어 있을 때도 똑같이 보입니다. 그런 경우에는 계속하지 마세요. Linux가 깨어나면서 볼륨을 " +
                "망가뜨립니다. 먼저 Linux를 켜서 완전히 종료하세요."))) return;
            if (allow && !entry.Allowed && !Ask(get("Allow writing to this volume?", "이 볼륨에 쓰기를 허용할까요?") + "\n\n" + entry.Name + "\n\n" + get(
                "Writing is new and still being tested. A bug can damage the files on the volume, so make a backup first.\n\n" +
                "• If the power fails or you unplug the disk without ejecting it, the changes of the last seconds are lost.\n" +
                "• Everyone who uses this PC can change every file on the volume. Linux permissions do not apply.",
                "쓰기는 아직 시험 중인 새 기능입니다. 결함이 있으면 볼륨의 파일이 손상될 수 있으니 먼저 백업하세요.\n\n" +
                "• 전원이 끊기거나 디스크를 꺼내기 없이 뽑으면 마지막 몇 초 동안 바꾼 내용이 사라집니다.\n" +
                "• 이 PC를 쓰는 모든 사용자가 볼륨의 모든 파일을 바꿀 수 있습니다. Linux 권한은 적용되지 않습니다."))) return;
            string problem = await Run(() =>
            {
                List<Partition> busy;
                switch (Writing.Change(entry.Uuid, allow, recovery, out busy))
                {
                    case Outcome.InUse: return MainForm.InUse(busy);
                    case Outcome.Refused:
                        return get("The driver cannot write to this volume, so it stays read-only.\n\n" +
                            "The disk may be write-protected or almost full, or the layout of the volume is not supported.",
                            "드라이버가 이 볼륨에는 쓸 수 없어서 읽기 전용으로 두었습니다.\n\n" +
                            "디스크가 쓰기 금지 상태이거나 거의 가득 찼거나, 볼륨이 지원하지 않는 구조입니다.");
                    default: return null;
                }
            });
            if (IsDisposed) return;
            if (problem != null) Warn(problem);
            Fill(entry.Uuid);
        }
    }
}
