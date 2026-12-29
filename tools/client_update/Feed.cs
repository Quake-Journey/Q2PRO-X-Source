using System;
using System.Collections.Generic;
using System.IO;
using System.Net;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;

namespace Q2ProX.Update
{
    internal sealed class Asset
    {
        public string name { get; set; }
        public string digest { get; set; }
        public string browser_download_url { get; set; }
        public long size { get; set; }
    }

    internal sealed class Release
    {
        public string tag_name { get; set; }
        public bool prerelease { get; set; }
        public bool draft { get; set; }
        public Asset[] assets { get; set; }

        public Asset Find(string name)
        {
            Asset found = null;
            foreach (Asset asset in assets ?? new Asset[0]) {
                if (!String.Equals(asset.name, name, StringComparison.OrdinalIgnoreCase)) continue;
                if (found != null) throw new InvalidDataException(name);
                found = asset;
            }
            if (found == null) throw new FileNotFoundException(name);
            return found;
        }
    }

    internal static class Feed
    {
        internal const string Repo = "Quake-Journey/Q2PRO-X-Updates";
        internal const string Api = "https://api.github.com/repos/" + Repo + "/releases/latest";

        internal static Version VersionOf(string text)
        {
            Match m = Regex.Match(text, @"^v?(\d+)\.(\d+)\.(\d+)(?:[ -]hf(\d+))?$", RegexOptions.IgnoreCase);
            if (!m.Success) throw new InvalidDataException(text);
            return new Version(Int32.Parse(m.Groups[1].Value), Int32.Parse(m.Groups[2].Value),
                Int32.Parse(m.Groups[3].Value), m.Groups[4].Success ? Int32.Parse(m.Groups[4].Value) : 0);
        }

        static HttpWebResponse Open(Uri url)
        {
            for (int i = 0; i < 6; i++) {
                string host = url.Host;
                if (url.Scheme != "https" || !url.IsDefaultPort || url.UserInfo.Length != 0 ||
                    !(host == "api.github.com" || host == "github.com" ||
                      host.EndsWith(".githubusercontent.com", StringComparison.OrdinalIgnoreCase)))
                    throw new InvalidDataException("URL");
                HttpWebRequest req = (HttpWebRequest)WebRequest.Create(url);
                req.UserAgent = "Q2PRO-X Client Updater";
                req.AllowAutoRedirect = false;
                req.Timeout = req.ReadWriteTimeout = 30000;
                HttpWebResponse res = (HttpWebResponse)req.GetResponse();
                if ((int)res.StatusCode == 200) return res;
                using (res) {
                    if ((int)res.StatusCode < 300 || (int)res.StatusCode >= 400)
                        throw new IOException(res.StatusDescription);
                    url = new Uri(url, res.Headers["Location"]);
                }
            }
            throw new IOException("HTTP redirects");
        }

        static long Copy(Stream input, Stream output, long max, Action<int> progress = null)
        {
            byte[] buf = new byte[65536];
            long total = 0;
            int last = -1;
            int n;
            while ((n = input.Read(buf, 0, buf.Length)) > 0) {
                total += n;
                if (total > max) throw new InvalidDataException("Size limit");
                output.Write(buf, 0, n);
                if (progress != null) {
                    int percent = (int)(total * 100 / max);
                    if (percent != last) progress(last = percent);
                }
            }
            return total;
        }

        public static Release Latest() { return Fetch(Api); }

        public static Release Published(string tag)
        {
            VersionOf(tag);
            var found = Fetch("https://api.github.com/repos/" + Repo + "/releases/tags/" + Uri.EscapeDataString(tag));
            if (found != null && found.tag_name != tag) throw new InvalidDataException("Release tag");
            return found;
        }

        static Release Fetch(string uri)
        {
            try {
                using (HttpWebResponse response = Open(new Uri(uri)))
                using (MemoryStream data = new MemoryStream()) {
                    Copy(response.GetResponseStream(), data, 1024 * 1024);
                    Release r = new JavaScriptSerializer().Deserialize<Release>(Encoding.UTF8.GetString(data.ToArray()));
                    if (r == null || r.draft || r.prerelease) throw new InvalidDataException("Release");
                    VersionOf(r.tag_name);
                    return r;
                }
            } catch (WebException e) {
                using (HttpWebResponse response = e.Response as HttpWebResponse) {
                    if (response != null && response.StatusCode == HttpStatusCode.NotFound) return null;
                }
                throw;
            }
        }

        public static string Hash(Stream stream)
        {
            using (SHA256 h = SHA256.Create())
                return BitConverter.ToString(h.ComputeHash(stream)).Replace("-", "").ToLowerInvariant();
        }

        public static string HashFile(string path)
        {
            using (Stream f = File.OpenRead(path)) return Hash(f);
        }

        public static void Download(Release r, Asset a, Stream dest, long limit, Action<int> progress = null)
        {
            Uri url = new Uri(a.browser_download_url);
            string expected = "/" + Repo + "/releases/download/" + r.tag_name + "/" + a.name;
            if (url.Host != "github.com" || url.AbsolutePath != expected || url.Query.Length != 0 ||
                a.size <= 0 || a.size > limit || a.digest == null ||
                !Regex.IsMatch(a.digest, "^sha256:[a-f0-9]{64}$")) throw new InvalidDataException(a.name);
            using (HttpWebResponse res = Open(url)) {
                if (Copy(res.GetResponseStream(), dest, a.size, progress) != a.size) throw new EndOfStreamException(a.name);
            }
            dest.Position = 0;
            if ("sha256:" + Hash(dest) != a.digest) throw new InvalidDataException("SHA-256: " + a.name);
            dest.Position = 0;
        }

        public static string Notes(Release r, bool ru)
        {
            using (MemoryStream mem = new MemoryStream()) {
                Download(r, r.Find(ru ? "changes-ru.txt" : "changes-en.txt"), mem, 512 * 1024);
                using (StreamReader reader = new StreamReader(mem, new UTF8Encoding(false, true), true))
                    return reader.ReadToEnd();
            }
        }
    }
}
