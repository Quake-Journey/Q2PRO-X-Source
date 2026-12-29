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
    // Each installation retains one exclusive writer. The lock handle doubles as a
    // read-only progress snapshot. Old helpers deny reads and have no progress data.
    internal sealed class UpdateChannel : IDisposable
    {
        internal const int Preparing = -1, Checking = -2, Ready = -3, Applying = -4, Recovering = -5;
        readonly FileStream writer;
        internal string Tag { get; private set; }
        internal int Step { get; private set; }
        UpdateChannel(FileStream stream) { writer = stream; Step = Preparing; }

        static string Guard(string root)
        {
            string folder = Path.Combine(root, ".q2prox-update");
            Install.CheckLink(folder);
            string guard = Path.Combine(folder, "writer.lock");
            Install.CheckLink(guard);
            return guard;
        }

        static bool Busy(IOException error)
        {
            return error.HResult == unchecked((int)0x80070020) || error.HResult == unchecked((int)0x80070021);
        }

        internal static UpdateChannel Claim(string root)
        {
            string guard = Guard(root);
            Directory.CreateDirectory(Path.GetDirectoryName(guard));
            for (int attempt = 0; ; attempt++) {
                try {
                    return new UpdateChannel(new FileStream(guard, FileMode.OpenOrCreate,
                        FileAccess.ReadWrite, FileShare.Read));
                } catch (IOException e) {
                    if (!Busy(e)) throw;
                    // An idle check may hold a read handle for the duration of a single open.
                    if (attempt == 2) return null;
                    Thread.Sleep(20);
                }
            }
        }

        internal static UpdateChannel Read(string root)
        {
            string guard = Guard(root);
            try {
                using (File.Open(guard, FileMode.Open, FileAccess.Read, FileShare.Read)) return null;
            } catch (FileNotFoundException) { return null; }
              catch (DirectoryNotFoundException) { return null; }
              catch (IOException ex) { if (!Busy(ex)) throw; }

            var busy = new UpdateChannel(null);
            try {
                using (var stream = File.Open(guard, FileMode.Open, FileAccess.Read, FileShare.ReadWrite)) {
                    byte[] data = new byte[96];
                    int count = stream.Read(data, 0, data.Length);
                    string line = System.Text.Encoding.ASCII.GetString(data, 0, count);
                    var m = System.Text.RegularExpressions.Regex.Match(line,
                        @"^(-?\d{1,3})\|(v?\d+\.\d+\.\d+(?:[ -]hf\d+)?)?\n$",
                        System.Text.RegularExpressions.RegexOptions.IgnoreCase);
                    if (m.Success) {
                        int step = Int32.Parse(m.Groups[1].Value, System.Globalization.CultureInfo.InvariantCulture);
                        if (step >= Recovering && step <= 100) {
                            busy.Step = step;
                            if (m.Groups[2].Success) {
                                try {
                                    Feed.VersionOf(m.Groups[2].Value);
                                    busy.Tag = m.Groups[2].Value;
                                } catch (ArgumentException) {} catch (OverflowException) {}
                            }
                        }
                    }
                }
            } catch (IOException ex) { if (!Busy(ex) && !(ex is FileNotFoundException)) throw; }
            return busy;
        }

        internal void Publish(string tag, int step)
        {
            if (Step == step && Tag == tag && writer.Position > 0) return;
            Tag = tag;
            Step = step;
            byte[] data = System.Text.Encoding.ASCII.GetBytes(step.ToString(System.Globalization.CultureInfo.InvariantCulture) + "|" + tag + "\n");
            writer.Position = 0;
            writer.Write(data, 0, data.Length);
            writer.SetLength(data.Length);
            writer.Flush();
        }

        internal string Text(bool russian)
        {
            string title = Tag == null ? "" : Tag + "   ";
            switch (Step) {
            case Preparing: return title + (russian ? "Обновление уже выполняется…" : "Update in progress…");
            case Checking: return title + (russian ? "Проверка файлов…" : "Verifying files…");
            case Ready: return title + (russian ? "Готово. Закрой Q2PRO-X для установки." : "Ready. Close Q2PRO-X to install.");
            case Applying: return title + (russian ? "Установка…" : "Installing…");
            case Recovering: return russian ? "Закрой Q2PRO-X для восстановления файлов." : "Close Q2PRO-X to finish recovery.";
            default: return title + (russian ? "Загрузка " : "Downloading ") + Step + "%";
            }
        }

        public void Dispose()
        {
            if (writer != null) {
                try { writer.SetLength(0); } finally { writer.Dispose(); }
            }
        }
    }


    internal static class Program
    {
        static bool ru;
        static string root, cache, originalClient;
        static Version current;
        static string T(string en, string russian) { return ru ? russian : en; }
        static string Quote(string arg) { return "\"" + arg + "\""; }

        [System.Runtime.InteropServices.DllImport("kernel32.dll", SetLastError=true)]
        static extern IntPtr OpenProcess(int access, bool inherit, int processId);
        [System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet=System.Runtime.InteropServices.CharSet.Unicode, SetLastError=true)]
        static extern bool QueryFullProcessImageName(IntPtr process, int flags, System.Text.StringBuilder path, ref int length);
        [System.Runtime.InteropServices.DllImport("kernel32.dll")]
        static extern bool CloseHandle(IntPtr handle);

        static bool Running()
        {
            string target = Path.Combine(root, "Q2PRO-X.exe");
            foreach (Process proc in Process.GetProcessesByName("Q2PRO-X")) using (proc) {
                // A higher-integrity client may deny MainModule and HasExited. Only ask for its image path.
                IntPtr handle = OpenProcess(0x1000 /* PROCESS_QUERY_LIMITED_INFORMATION */, false, proc.Id);
                if (handle == IntPtr.Zero) {
                    if (System.Runtime.InteropServices.Marshal.GetLastWin32Error() == 87) continue; // already exited
                    return true;
                }
                try {
                    int length = 32768;
                    var image = new System.Text.StringBuilder(length);
                    if (!QueryFullProcessImageName(handle, 0, image, ref length)) return true;
                    if (String.Equals(image.ToString(), target, StringComparison.OrdinalIgnoreCase)) return true;
                } finally { CloseHandle(handle); }
            }
            return false;
        }


        static void Log(string message)
        {
            try { File.AppendAllText(Path.Combine(cache, "last-update.log"), DateTimeOffset.Now + " " + message + Environment.NewLine); }
            catch (IOException) {}
        }

        static bool Update(Release release, Action<string> status)
        {
            using (var channel = UpdateChannel.Claim(root)) {
                if (channel == null) return false;
                string tag = release == null ? null : release.tag_name;
                Action<int> publish = step => {
                    channel.Publish(tag, step);
                    status(channel.Text(ru));
                };
                publish(UpdateChannel.Preparing);
                string job = Path.Combine(root, ".q2prox-update", "transaction");
                Install.CheckLink(job);
                if (Directory.Exists(job)) {
                    if (File.Exists(Path.Combine(job, "pending.json"))) {
                        publish(UpdateChannel.Recovering);
                        while (Running()) Thread.Sleep(1000);
                        Install.Recover(root, job);
                    }
                    Install.Clean(job);
                }
                if (release == null) return true;
                if (Feed.HashFile(Path.Combine(root, "Q2PRO-X.exe")) != originalClient)
                    throw new IOException(T("The installed client changed. Check again.", "Версия клиента изменилась. Проверь обновления ещё раз."));
                Directory.CreateDirectory(job);
                try {
                    string zip = Path.Combine(job, "update.zip");
                    var asset = release.Find("q2pro-x-win64-update.zip");
                    publish(0);
                    using (var f = new FileStream(zip, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.None))
                        Feed.Download(release, asset, f, 512L << 20, percent =>
                            channel.Publish(tag, percent == 100 ? UpdateChannel.Checking : percent));
                    publish(UpdateChannel.Checking);
                    var changes = Install.Prepare(root, job, zip);
                    publish(UpdateChannel.Ready);
                    while (Running()) Thread.Sleep(1000);
                    publish(UpdateChannel.Applying);
                    Install.Apply(root, job, changes);
                    status(T("Installed ", "Установлена версия ") + tag);
                    return true;
                } finally {
                    if (!File.Exists(Path.Combine(job, "pending.json"))) Install.Clean(job);
                }
            }
        }


        static void Manual()
        {
            // A second click brings back the existing window for this installation only.
            string key;
            using (var id = new MemoryStream(System.Text.Encoding.UTF8.GetBytes(root.TrimEnd('\\').ToUpperInvariant())))
                key = @"Local\Q2ProX.Updates." + Feed.Hash(id);
            bool first;
            using (var focus = new EventWaitHandle(false, EventResetMode.AutoReset, key, out first)) {
                if (!first) { focus.Set(); return; }
                Application.EnableVisualStyles();
                using (var form = new Form { Text = T("Q2PRO-X updates", "Обновление Q2PRO-X"), Width = 690, Height = 470,
                    MinimumSize = new Size(480, 320), StartPosition = FormStartPosition.CenterScreen }) {
                    ShowUpdates(form, focus);
                    Application.Run(form);
                }
            }
        }

        static void ShowUpdates(Form form, EventWaitHandle focus)
        {
            var status = new Label { Dock = DockStyle.Top, AutoSize = false, Height = 52,
                Font = new Font("Segoe UI", 10, FontStyle.Bold), Padding = new Padding(10,8,4,0) };
            var progress = new ProgressBar { Dock = DockStyle.Top, Height = 9, Visible = false };
            var notes = new TextBox { Dock = DockStyle.Fill, ReadOnly = true, Multiline = true,
                ScrollBars = ScrollBars.Vertical, Font = new Font("Segoe UI", 10), AccessibleName = T("Changes", "Изменения") };
            string action = T("Download and install after closing the game", "Скачать и установить после выхода из игры");
            string retry = T("Check again", "Проверить ещё раз");
            var install = new Button { Dock = DockStyle.Bottom, Height = 38, Enabled = false, Text = action };
            form.Controls.Add(notes); form.Controls.Add(install); form.Controls.Add(progress); form.Controls.Add(status);
            var timer = new System.Windows.Forms.Timer { Interval = 300 };
            Release offer = null;
            bool pending = false, observing = false, complete = false;
            int request = 0;
            string client = Path.Combine(root, "Q2PRO-X.exe");
            string actual = null;
            Action<string> finish = text => {
                complete = true;
                status.Text = text;
                progress.Visible = false;
                install.Text = T("Close", "Закрыть");
                install.Enabled = true;
            };
            Action<string, Exception> error = (title, ex) => {
                request++;
                observing = false;
                offer = null;
                progress.Visible = false;
                status.Text = title + ex.Message;
                Log(status.Text);
                install.Text = retry;
                install.Enabled = true;
            };
            // Notes must describe the running download, even if Latest changed in the meantime.
            Action<string, int> showNotes = async (tag, id) => {
                try {
                    string text = await Task.Run(() => {
                        var active = Feed.Published(tag);
                        return active == null ? null : Feed.Notes(active, ru);
                    });
                    if (!form.IsDisposed && id == request && actual == tag && observing && text != null)
                        notes.Text += "\r\n\r\n" + text.Replace("\r\n", "\n").Replace("\n", "\r\n");
                } catch (Exception ex) {
                    Log("Release notes: " + ex.GetType().Name);
                }
            };
            Func<bool> observe = () => {
                if (complete) return true;
                var state = UpdateChannel.Read(root);
                if (state != null) {
                    if (!observing) {
                        request++;
                        observing = true;
                        actual = null;
                        install.Enabled = false;
                    }
                    bool tagChanged = state.Tag != null && state.Tag != actual;
                    if (tagChanged) actual = state.Tag;
                    status.Text = state.Text(ru);
                    bool downloading = state.Step >= 0;
                    progress.Visible = downloading;
                    if (downloading) progress.Value = state.Step;
                    install.Text = T("Update in progress", "Обновление выполняется");
                    if ((tagChanged || actual == null) &&
                        (offer == null || offer.tag_name != actual || notes.Text.Length == 0)) {
                        string info = T("An update is already running. A second download is not needed.",
                            "Обновление уже запущено. Скачивать его повторно не нужно.");
                        if (offer != null && actual != null && offer.tag_name != actual &&
                            Feed.VersionOf(offer.tag_name) > Feed.VersionOf(actual))
                            info += Environment.NewLine + Environment.NewLine +
                                T("Also available: ", "Также доступна версия ") + offer.tag_name +
                                T(". Check again after restarting Q2PRO-X.", ". Проверь обновления после перезапуска Q2PRO-X.");
                        if (notes.Text != info) notes.Text = info;
                        if (actual != null) showNotes(actual, request);
                    }
                    return true;
                }
                if (pending) return true;
                if (observing) {
                    observing = false;
                    if (Feed.HashFile(client) != originalClient) {
                        finish(T("Client updated. Start Q2PRO-X again.", "Клиент обновлён. Запусти Q2PRO-X снова."));
                    } else {
                        offer = null;
                        status.Text = T("Update stopped. Check again.", "Обновление остановлено. Повтори проверку.");
                        notes.Clear();
                        progress.Visible = false;
                        install.Text = retry;
                        install.Enabled = true;
                    }
                    return true;
                }
                return false;
            };

            Func<Task> check = async () => {
                try {
                    if (observe()) return;
                    install.Enabled = false;
                    offer = null;
                    notes.Clear();
                    int id = ++request;
                    if (File.Exists(Path.Combine(root, ".q2prox-update", "transaction", "pending.json"))) {
                        pending = true;
                        try { await Task.Run(() => Update(null, Log)); }
                        finally { pending = false; }
                        if (observe() || id != request) return;
                        if (Feed.HashFile(client) != originalClient) {
                            finish(T("Recovery complete. Restart Q2PRO-X.", "Восстановление завершено. Перезапусти Q2PRO-X."));
                            return;
                        }
                    }
                    status.Text = T("Checking for updates…", "Проверка обновлений…");
                    Release found;
                    string text;
                    try {
                        found = await Task.Run(() => Feed.Latest());
                        if (form.IsDisposed || id != request || observe()) return;
                        offer = found;
                        text = found == null ? "" : await Task.Run(() => Feed.Notes(found, ru));
                    } catch {
                        if (form.IsDisposed || id != request || observe()) return;
                        throw;
                    }
                    if (form.IsDisposed || id != request || observe()) return;
                    if (found == null) {
                        status.Text = T("No releases available.", "Пока нет опубликованных обновлений.");
                        install.Text = retry; install.Enabled = true;
                        return;
                    }
                    notes.Text = text.Replace("\r\n","\n").Replace("\n","\r\n");
                    bool newer = Feed.VersionOf(found.tag_name) > current;
                    status.Text = (newer ? T("Available: ", "Доступно обновление ") : T("Latest release: ", "Последний выпуск ")) + found.tag_name;
                    install.Text = newer ? action : retry;
                    install.Enabled = true;
                    if (!newer) offer = null;
                } catch (Exception ex) { if (!form.IsDisposed) error(T("Check failed. ", "Не удалось проверить обновления. "), ex); }
            };
            form.FormClosing += (sender, e) => { if (pending) { e.Cancel = true; form.WindowState = FormWindowState.Minimized; } };
            form.FormClosed += (sender, e) => { timer.Dispose(); };
            timer.Tick += (sender, e) => {
                if (focus.WaitOne(0)) {
                    if (form.WindowState == FormWindowState.Minimized) form.WindowState = FormWindowState.Normal;
                    form.Activate();
                }
                try { observe(); }
                catch (Exception ex) { timer.Stop(); error(T("Update status unavailable. ", "Статус обновления недоступен. "), ex); }
            };
            form.Shown += async (sender, e) => { timer.Start(); await check(); };
            install.Click += async (sender, e) => {
                if (complete) { form.Close(); return; }
                if (pending || observing) return;
                timer.Start();
                if (offer == null) { await check(); return; }
                install.Enabled = false;
                pending = true;
                try {
                    var next = offer;
                    if (await Task.Run(() => Update(next, Log))) {
                        finish(T("Installed ", "Установлена версия ") + next.tag_name);
                    } else {
                        observing = true;
                        actual = null;
                    }
                } catch (Exception ex) { error(T("Update failed. ", "Не удалось обновить клиент. "), ex); }
                finally { pending = false; }
            };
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
                    if (UpdateChannel.Read(root) != null) return 0;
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
