using System;
using System.IO;
using System.IO.Compression;
using System.Collections.Generic;
using System.Text;
using System.Web.Script.Serialization;

namespace Q2ProX.Update
{
    internal static class Check
    {
        static void Require(bool ok, string why) { if (!ok) throw new Exception(why); }
        static void Put(ZipArchive z, string name, string text)
        {
            using (var s = new StreamWriter(z.CreateEntry(name).Open())) s.Write(text);
        }
        static void Main(string[] args)
        {
            string root = Path.GetFullPath(args[0]);
            if (Directory.Exists(root)) throw new IOException("Fresh directory required");
            Directory.CreateDirectory(root);
            string job = Path.Combine(root, "transaction"), zip = Path.Combine(root, "fixture.zip");
            Directory.CreateDirectory(job);
            string exe = Path.Combine(root, "Q2PRO-X.exe");
            const string updater = "baseq2/q2pro-x/utils/Q2PRO-X-Update.exe";
            string installedUpdater = Install.Target(root, updater);
            Directory.CreateDirectory(Path.GetDirectoryName(installedUpdater));
            File.WriteAllText(installedUpdater, "previous updater");
            File.WriteAllText(exe, "previous client");
            File.WriteAllText(Path.Combine(root, "player.cfg"), "player settings");
            using (var z = ZipFile.Open(zip, ZipArchiveMode.Create)) {
                Put(z, "Q2PRO-X.exe", "updated client");
                Put(z, "baseq2/q2pro-x/q2pro-x.menu2", "updated menu");
                Put(z, updater, "updated updater");
            }
            try {
                Install.Target(root, "Q2PRO-X-Update.exe");
                throw new Exception("old updater location accepted");
            } catch (InvalidDataException) {}
            Require(Feed.VersionOf("v1.6.1-HF10") > Feed.VersionOf("1.6.1-hf9"), "version order");
            Require(Feed.VersionOf("1.6.2") > Feed.VersionOf("1.6.1 HF11"), "point release order");
            var r = new Release { assets = new[] {new Asset {name="changes-ru.txt"},new Asset {name="changes-en.txt"}} };
            Require(r.Find("changes-ru.txt") != r.Find("changes-en.txt"), "separate release notes");
            var plan = Install.Prepare(root, job, zip);
            // Same transactional boundary as an interruption immediately after the first replace.
            File.WriteAllText(Path.Combine(job, "pending.json"), new JavaScriptSerializer().Serialize(plan));
            File.Replace(Install.Target(job, plan[0].Name), exe, Path.Combine(job, "original-0"));
            Install.Recover(root, job);
            Require(File.ReadAllText(exe) == "previous client", "recovery");
            Install.Clean(job); Directory.CreateDirectory(job);
            plan = Install.Prepare(root, job, zip);
            Install.Apply(root, job, plan);
            Require(File.ReadAllText(exe) == "updated client" &&
                File.ReadAllText(Install.Target(root, plan[1].Name)) == "updated menu", "apply");
            Require(File.ReadAllText(Path.Combine(root, "player.cfg")) == "player settings", "settings preserved");
            Require(File.ReadAllText(installedUpdater) == "updated updater", "updater replaced in utils");
            Console.WriteLine("PASS version order, notes selection, transaction recovery, file update and player settings");
        }
    }
}
