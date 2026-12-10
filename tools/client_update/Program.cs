using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Net;
using System.Reflection;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace Q2ProX.Update
{
    internal static class Program
    {
        static bool ru;
        static string root, cache, originalClient;
        static Version current;
        static string T(string en, string russian) { return ru ? russian : en; }
        static string Quote(string arg) { return "\"" + arg + "\""; }

        static bool Running()
        {
            string target = Path.Combine(root, "Q2PRO-X.exe");
            foreach (Process proc in Process.GetProcessesByName("Q2PRO-X")) using (proc) {
                try { if (String.Equals(proc.MainModule.FileName, target, StringComparison.OrdinalIgnoreCase)) return true; }
                catch (InvalidOperationException) {}
                catch (System.ComponentModel.Win32Exception) { if (!proc.HasExited) return true; }
            }
            return false;
        }

        static void Log(string message)
        {
            try { File.AppendAllText(Path.Combine(cache, "last-update.log"), DateTimeOffset.Now + " " + message + Environment.NewLine); }
            catch (IOException) {}
        }

        static void Update(Release release, Action<string> status)
        {
            string stage = Path.Combine(root, ".q2prox-update");
            Install.CheckLink(stage);
            Directory.CreateDirectory(stage);
            string guard = Path.Combine(stage, "writer.lock");
            Install.CheckLink(guard);
            using (var handle = new FileStream(guard, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None)) {
                string job = Path.Combine(stage, "transaction");
                Install.CheckLink(job);
                if (Directory.Exists(job)) {
                    if (File.Exists(Path.Combine(job, "pending.json"))) {
                        status(T("Close Q2PRO-X to finish recovery.", "Закрой Q2PRO-X для восстановления файлов."));
                        while (Running()) Thread.Sleep(1000);
                        Install.Recover(root, job);
                    }
                    Install.Clean(job);
                }
                if (release == null) return;
                if (Feed.HashFile(Path.Combine(root, "Q2PRO-X.exe")) != originalClient)
                    throw new IOException(T("The installed client changed. Check again.", "Клиент изменился. Повтори проверку."));
                Directory.CreateDirectory(job);
                try {
                    string zip = Path.Combine(job, "update.zip");
                    status(T("Downloading and verifying the update…", "Загрузка и проверка обновления…"));
                    using (var f = new FileStream(zip, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.None))
                        Feed.Download(release, release.Find("q2pro-x-win64-update.zip"), f, 512L << 20);
                    var changes = Install.Prepare(root, job, zip);
                    status(T("Ready. Close Q2PRO-X to install.", "Готово. Закрой Q2PRO-X для установки."));
                    while (Running()) Thread.Sleep(1000);
                    Install.Apply(root, job, changes);
                    status(T("Installed ", "Установлена версия ") + release.tag_name);
                } finally {
                    if (!File.Exists(Path.Combine(job, "pending.json"))) Install.Clean(job);
                }
            }
        }

        static void Manual()
        {
            Application.EnableVisualStyles();
            var form = new Form { Text = T("Q2PRO-X updates", "Обновление Q2PRO-X"), Width = 690, Height = 470,
                MinimumSize = new Size(420, 300), StartPosition = FormStartPosition.CenterScreen };
            var status = new Label { Dock = DockStyle.Top, AutoSize = false, Height = 42, Padding = new Padding(10,8,4,0) };
            var notes = new TextBox { Dock = DockStyle.Fill, ReadOnly = true, Multiline = true,
                ScrollBars = ScrollBars.Vertical, Font = new Font("Segoe UI", 10), AccessibleName = T("Changes", "Изменения") };
            var install = new Button { Dock = DockStyle.Bottom, Height = 36, Enabled = false,
                                       Text = T("Download and install after closing the game", "Скачать и установить после выхода из игры") };
            form.Controls.Add(notes); form.Controls.Add(install); form.Controls.Add(status);
            Release release = null;
            bool pending = false;
            form.FormClosing += (sender, e) => { if (pending) { e.Cancel = true; form.WindowState = FormWindowState.Minimized; } };
            form.Shown += async (sender, e) => {
                try {
                    status.Text = T("Checking for updates…", "Проверка обновлений…");
                    release = await Task.Run(() => Feed.Latest());
                    if (release == null) {
                        status.Text = T("There are no published updates yet.", "Опубликованных обновлений пока нет.");
                        return;
                    }
                    bool newer = Feed.VersionOf(release.tag_name) > current;
                    status.Text = (newer ? T("Available: ", "Доступно обновление ") : T("Latest release: ", "Последний выпуск ")) + release.tag_name;
                    notes.Text = (await Task.Run(() => Feed.Notes(release, ru))).Replace("\r\n","\n").Replace("\n","\r\n");
                    install.Enabled = newer;
                } catch (Exception ex) { status.Text = T("Update check failed. ", "Не удалось проверить обновления. ") + ex.Message; }
            };
            install.Click += async (sender, e) => {
                install.Enabled = false; pending = true;
                try { await Task.Run(() => Update(release, m => { Log(m); form.BeginInvoke(new Action(() => status.Text = m)); })); }
                catch (Exception ex) { status.Text = T("Update failed. ", "Не удалось обновить клиент. ") + ex.Message; Log(status.Text); install.Enabled = true; }
                finally { pending = false; }
            };
            Application.Run(form);
        }

        [STAThread]
        static int Main(string[] args)
        {
            bool silent = args.Length > 0 && args[0] != "manual";
            try {
                string self = Assembly.GetExecutingAssembly().Location;
                cache = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Q2PRO-X", "updater");
                Directory.CreateDirectory(cache);
                if (args.Length != 3 && args.Length != 4) return 2;
                if (args[0] != "manual" && args[0] != "auto" && args[0] != "recover") return 2;
                ru = args[1] == "ru";
                current = Feed.VersionOf(args[2]);
                if (args.Length == 3) {
                    // Run a cached copy so the update can replace its own installed EXE.
                    string sha = Feed.HashFile(self);
                    string shadow = Path.Combine(cache, sha + ".exe");
                    if (!File.Exists(shadow)) {
                        string temp = Path.Combine(cache, Guid.NewGuid().ToString("N") + ".tmp");
                        try {
                            File.Copy(self, temp);
                            try { File.Move(temp, shadow); } catch (IOException) { if (!File.Exists(shadow)) throw; }
                        } finally { if (File.Exists(temp)) File.Delete(temp); }
                    }
                    if (Feed.HashFile(shadow) != sha) throw new InvalidDataException(shadow);
                    // The installed helper lives in baseq2\q2pro-x\utils.
                    string gameRoot = Path.Combine(Path.GetDirectoryName(self), @"..\..\..");
                    var psi = new ProcessStartInfo(shadow, args[0] + " " + args[1] + " " + Quote(args[2]) + " " +
                                                    Quote(gameRoot)) { UseShellExecute = false };
                    using (Process child = Process.Start(psi)) {}
                    return 0;
                }
                root = Path.GetFullPath(args[3]);
                if (!File.Exists(Path.Combine(root, "Q2PRO-X.exe"))) throw new DirectoryNotFoundException(root);
                originalClient = Feed.HashFile(Path.Combine(root, "Q2PRO-X.exe"));
                ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
                if (args[0] == "recover") Update(null, Log);
                else if (silent) {
                    var r = Feed.Latest();
                    if (r != null && Feed.VersionOf(r.tag_name) > current) Update(r, Log);
                } else Manual();
                return 0;
            } catch (Exception ex) {
                Log(ex.Message);
                if (!silent) MessageBox.Show(ex.Message, "Q2PRO-X");
                return 1;
            }
        }
    }
}
