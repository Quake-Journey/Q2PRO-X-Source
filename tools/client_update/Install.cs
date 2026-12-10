using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Text;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;

namespace Q2ProX.Update
{
    internal sealed class Change
    {
        public string Name { get; set; }
        public string Before { get; set; }
        public string After { get; set; }
    }

    internal static class Install
    {
        static readonly Regex Payload = new Regex(@"^(?:Q2PRO-X\.exe|(?:Q2PRO-X-dedicated|q2proded)\.exe|(?:avcodec-62|avformat-62|avutil-60|swresample-6|swscale-9|soft_oal|livekit_ffi|libEGL|libGLESv2|q2prox-hdr-codecs)\.dll|baseq2/(?:zzzz-q2pro-x-[a-z0-9-]+\.pak|q2pro-x/(?:utils/Q2PRO-X-Update\.exe|gamex86_64\.dll|q2pro-x(?:-mp)?\.menu2|q2pro-x\.menu(?:\.ru)?|q2pro\.modhelp|otx_bundle/(?:package\.json|[a-z0-9._-]+\.zip))))$", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);

        internal static string Target(string root, string name)
        {
            if (name == null || !Payload.IsMatch(name) || name.Contains("..") || name.IndexOf('\n') >= 0)
                throw new InvalidDataException("Unexpected package entry: " + name);
            string cur = root;
            CheckLink(cur);
            foreach (string part in name.Split('/')) {
                cur = Path.Combine(cur, part);
                CheckLink(cur);
            }
            return cur;
        }

        internal static void CheckLink(string path)
        {
            try {
                if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                    throw new IOException("Unexpected link: " + path);
            } catch (FileNotFoundException) {} catch (DirectoryNotFoundException) {}
        }

        public static List<Change> Prepare(string root, string job, string zip)
        {
            var entries = new List<Change>();
            var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            long total = 0;
            using (ZipArchive archive = ZipFile.OpenRead(zip)) {
                if (archive.Entries.Count > 2048) throw new InvalidDataException("Entry count");
                foreach (ZipArchiveEntry entry in archive.Entries) {
                    string name = entry.FullName;
                    string target = Target(root, name);
                    if (!names.Add(name) || entry.Length <= 0 || entry.Length > 512L << 20 ||
                        (total += entry.Length) > 1024L << 20) throw new InvalidDataException(name);
                    string staged = Target(job, name);
                    Directory.CreateDirectory(Path.GetDirectoryName(staged));
                    using (Stream input = entry.Open())
                    using (var output = new FileStream(staged, FileMode.CreateNew, FileAccess.Write)) {
                        byte[] buf = new byte[65536];
                        long left = entry.Length;
                        while (left > 0) {
                            int n = input.Read(buf, 0, (int)Math.Min(left, buf.Length));
                            if (n == 0) throw new EndOfStreamException(name);
                            output.Write(buf, 0, n);
                            left -= n;
                        }
                        if (input.ReadByte() != -1) throw new InvalidDataException(name);
                        output.Flush(true);
                    }
                    entries.Add(new Change { Name = name, Before = File.Exists(target) ? Feed.HashFile(target) : null,
                                             After = Feed.HashFile(staged) });
                }
            }
            if (!names.Contains("Q2PRO-X.exe")) throw new InvalidDataException("Missing Q2PRO-X.exe");
            return entries;
        }

        static string Backup(string job, int i) { return Path.Combine(job, "original-" + i); }

        // Every rename is atomic on the installation volume. A durable plan is
        // present before the first replacement, including newly created files.
        public static void Apply(string root, string job, List<Change> entries)
        {
            string plan = Path.Combine(job, "pending.json");
            for (int i = 0; i < entries.Count; i++) {
                Change c = entries[i];
                string file = Target(root, c.Name);
                if ((File.Exists(file) ? Feed.HashFile(file) : null) != c.Before)
                    throw new IOException("Installation changed: " + c.Name);
            }
            string temp = plan + ".new";
            byte[] data = Encoding.UTF8.GetBytes(new JavaScriptSerializer().Serialize(entries));
            using (var f = new FileStream(temp, FileMode.CreateNew, FileAccess.Write)) {
                f.Write(data, 0, data.Length);
                f.Flush(true);
            }
            File.Move(temp, plan);
            try {
                for (int i = 0; i < entries.Count; i++) {
                    Change c = entries[i];
                    if (c.Before == c.After) continue;
                    string file = Target(root, c.Name);
                    Directory.CreateDirectory(Path.GetDirectoryName(file));
                    if (c.Before == null) File.Move(Target(job, c.Name), file);
                    else File.Replace(Target(job, c.Name), file, Backup(job, i), true);
                }
                File.Delete(plan);
            } catch { Recover(root, job); throw; }
        }

        public static void Recover(string root, string job)
        {
            string plan = Path.Combine(job, "pending.json");
            CheckLink(plan);
            if (!File.Exists(plan)) return;
            if (new FileInfo(plan).Length > 1024 * 1024) throw new InvalidDataException(plan);
            var entries = new JavaScriptSerializer().Deserialize<List<Change>>(File.ReadAllText(plan));
            for (int i = entries.Count - 1; i >= 0; i--) {
                Change c = entries[i];
                string file = Target(root, c.Name);
                string now = File.Exists(file) ? Feed.HashFile(file) : null;
                if (now == c.Before) continue;
                if (now != c.After) throw new IOException("File changed during recovery: " + c.Name);
                if (c.Before == null) File.Delete(file);
                else {
                    string backup = Backup(job, i);
                    CheckLink(backup);
                    if (Feed.HashFile(backup) != c.Before) throw new InvalidDataException(backup);
                    File.Replace(backup, file, null);
                }
            }
            File.Delete(plan);
        }

        // Do not traverse reparse points, even when cleaning our own staging tree.
        public static void Clean(string dir)
        {
            CheckLink(dir);
            foreach (string path in Directory.GetFileSystemEntries(dir)) {
                CheckLink(path);
                if (Directory.Exists(path)) Clean(path);
                else File.Delete(path);
            }
            Directory.Delete(dir);
        }
    }
}
