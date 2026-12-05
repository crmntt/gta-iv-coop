// GTA IV Story Co-op launcher (GTAIVCoopLauncher.exe, put in the game folder by the installer).
// Pick solo / host / join (host's IP address or a room code), and it writes GTAIVCoop.ini and starts the game.
// In the game the phone still works too: 2667 host, a room code to join, 53283 leave.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Net;
using System.Net.NetworkInformation;
using System.Net.Sockets;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;

[assembly: AssemblyTitle("GTA IV Story Co-op Launcher")]
[assembly: AssemblyProduct("GTA IV Story Co-op")]
[assembly: AssemblyVersion("0.6.0.0")]

namespace GTAIVCoopLauncher
{
    class LauncherForm : Form
    {
        readonly string game, ini;
        TextBox nameBox = new TextBox(), joinBox = new TextBox();
        RadioButton solo = new RadioButton(), host = new RadioButton(), join = new RadioButton();
        CheckBox writeLog = new CheckBox();
        Label hostInfo = new Label(), joinInfo = new Label(), error = new Label();
        Button play = new Button();

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern int GetPrivateProfileString(string s, string k, string d, StringBuilder r, int n, string f);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool WritePrivateProfileString(string s, string k, string v, string f);

        string Get(string key, string def) { var sb = new StringBuilder(256); GetPrivateProfileString("coop", key, def, sb, 256, ini); return sb.ToString(); }
        void Set(string key, string value) { WritePrivateProfileString("coop", key, value, ini); }

        public LauncherForm(string gameDir)
        {
            game = gameDir; ini = Path.Combine(game, "GTAIVCoop.ini");
            Text = "GTA IV Story Co-op";
            ClientSize = new Size(470, 350);
            FormBorderStyle = FormBorderStyle.FixedDialog; MaximizeBox = false;
            Font = new Font("Segoe UI", 9.5f);
            int y = 14;
            Controls.Add(new Label { Text = "Your name:", Left = 16, Top = y + 3, Width = 90 });
            nameBox.SetBounds(110, y, 200, 24); Controls.Add(nameBox);
            y += 40;
            solo.Text = "Play solo"; solo.SetBounds(16, y, 300, 24); Controls.Add(solo);
            y += 28;
            host.Text = "Host a co-op game (your story, friends join you)"; host.SetBounds(16, y, 440, 24); Controls.Add(host);
            y += 26;
            hostInfo.SetBounds(36, y, 420, 56); hostInfo.ForeColor = Color.DimGray; Controls.Add(hostInfo);
            y += 60;
            join.Text = "Join a friend:"; join.SetBounds(16, y, 120, 24); Controls.Add(join);
            joinBox.SetBounds(140, y, 200, 24); Controls.Add(joinBox);
            y += 28;
            joinInfo.Text = "the host's IP address (like 192.168.1.20) or a 6-digit room code"; joinInfo.ForeColor = Color.DimGray; joinInfo.SetBounds(36, y, 420, 20); Controls.Add(joinInfo);
            y += 28;
            error.SetBounds(16, y, 440, 20); error.ForeColor = Color.Firebrick; Controls.Add(error);
            writeLog.Text = "Write a log file (needed for bug reports)"; writeLog.SetBounds(16, y + 22, 330, 24); Controls.Add(writeLog);
            play.Text = "Play"; play.SetBounds(350, ClientSize.Height - 48, 104, 34); Controls.Add(play);
            AcceptButton = play;

            var ips = LanAddresses();
            hostInfo.Text = (ips.Count > 0 ? "Friends on your network join with: " + string.Join(", ", ips.ToArray()) : "No network address found.") +
                "\nOver the internet: forward UDP port " + Get("port", "27960") + " on your router to this PC and give them your public IP" +
                (Get("lobby", "").Length > 0 ? ", or the room code shown in the game." : ".");

            nameBox.Text = Get("name", Environment.UserName);
            string mode = Get("mode", "off").ToLowerInvariant();
            string code = Get("join_code", "0");
            joinBox.Text = code != "0" && code.Length == 6 ? code : (Get("host", "") == "127.0.0.1" ? "" : Get("host", ""));
            (mode == "host" ? host : mode == "client" ? join : solo).Checked = true;
            writeLog.Checked = Get("log", "1") != "0";
            joinBox.TextChanged += delegate { if (joinBox.Text.Length > 0) join.Checked = true; };
            play.Click += delegate { Play(); };

            status.SetBounds(16, ClientSize.Height - 40, 330, 20); status.ForeColor = Color.DimGray; Controls.Add(status);
            Shown += delegate { StartUpdateCheck(); };
        }

        // ---------------------------------------------------------------- auto update
        // release/update.json in the public repo lists each file with its SHA-256. A file whose hash differs from ours is
        // downloaded, checked and swapped in. The launcher replaces itself by renaming the running exe (Windows allows
        // that) and starting the new one. GTAIVCoop.ini: auto_update=0 turns it off, update_url points elsewhere (tests).
        const string DefaultUpdateUrl = "https://raw.githubusercontent.com/crmntt/gta-iv-coop/main/release/";
        Label status = new Label();
        bool updating;

        class UpdFile { public string Name, Sha; public long Size; }

        void StartUpdateCheck()
        {
            if (Get("auto_update", "1") == "0") { status.Text = "Auto update is off (auto_update=0)."; return; }
            string baseUrl = Get("update_url", DefaultUpdateUrl);
            if (!baseUrl.EndsWith("/")) baseUrl += "/";
            updating = true; play.Enabled = false; status.Text = "Checking for updates...";
            var t = new System.Threading.Thread(delegate ()
            {
                string msg; bool restart = false;
                try { msg = RunUpdate(baseUrl, out restart); }
                catch (Exception ex) { msg = "Couldn't check for updates (" + ex.Message + ")"; }
                BeginInvoke((MethodInvoker)delegate
                {
                    updating = false; play.Enabled = true; status.Text = msg;
                    if (restart)
                    {
                        try { Process.Start(new ProcessStartInfo(Path.Combine(game, "GTAIVCoopLauncher.exe")) { WorkingDirectory = game, UseShellExecute = true }); } catch { }
                        Close();
                    }
                });
            });
            t.IsBackground = true; t.Start();
        }

        static string Sha256File(string path)
        {
            if (!File.Exists(path)) return "";
            using (var s = File.OpenRead(path)) using (var h = System.Security.Cryptography.SHA256.Create())
                return BitConverter.ToString(h.ComputeHash(s)).Replace("-", "").ToLowerInvariant();
        }

        static byte[] Fetch(string url)
        {
            var wc = new WebClient();
            wc.Headers[HttpRequestHeader.UserAgent] = "GTAIVCoopLauncher";
            wc.Headers[HttpRequestHeader.CacheControl] = "no-cache";
            return wc.DownloadData(url);
        }

        string RunUpdate(string baseUrl, out bool restart)
        {
            restart = false;
            ServicePointManager.SecurityProtocol |= (SecurityProtocolType)3072; // TLS 1.2 (GitHub needs it, .NET 4.0 doesn't default to it)
            string json = Encoding.UTF8.GetString(Fetch(baseUrl + "update.json"));
            string version = JsonStr(json, "version");
            var files = new List<UpdFile>();
            foreach (Match m in Regex.Matches(json, "\\{[^{}]*\"name\"[^{}]*\\}"))
            {
                var f = new UpdFile { Name = JsonStr(m.Value, "name"), Sha = JsonStr(m.Value, "sha256").ToLowerInvariant() };
                long.TryParse(Regex.Match(m.Value, "\"size\"\\s*:\\s*(\\d+)").Groups[1].Value, out f.Size);
                if (f.Name.Length == 0 || f.Sha.Length != 64 || f.Name.IndexOfAny(new[] { '/', '\\', ':' }) >= 0 || f.Name.StartsWith(".")) continue;
                files.Add(f);
            }
            var todo = files.FindAll(f => Sha256File(Path.Combine(game, f.Name)) != f.Sha);
            if (todo.Count == 0) return "Up to date" + (version.Length > 0 ? " (version " + version + ")" : "") + ".";

            bool gameRunning = Process.GetProcessesByName("GTAIV").Length > 0;
            var done = new List<string>(); var skipped = new List<string>();
            foreach (var f in todo)
            {
                bool self = f.Name.Equals("GTAIVCoopLauncher.exe", StringComparison.OrdinalIgnoreCase);
                if (!self && gameRunning && (f.Name.EndsWith(".asi", StringComparison.OrdinalIgnoreCase) || f.Name.EndsWith(".dll", StringComparison.OrdinalIgnoreCase)))
                { skipped.Add(f.Name); continue; } // loaded by the running game: next time
                Status("Downloading " + f.Name + "...");
                byte[] data = Fetch(baseUrl + f.Name);
                string sha; using (var h = System.Security.Cryptography.SHA256.Create()) sha = BitConverter.ToString(h.ComputeHash(data)).Replace("-", "").ToLowerInvariant();
                if (sha != f.Sha || (f.Size > 0 && data.Length != f.Size)) throw new Exception(f.Name + " download was damaged, try again later");
                string dest = Path.Combine(game, f.Name), tmp = dest + ".new", old = dest + ".old";
                try
                {
                    File.WriteAllBytes(tmp, data);
                    if (File.Exists(old)) File.Delete(old);
                    if (File.Exists(dest)) File.Move(dest, old); // works on the running launcher too
                    File.Move(tmp, dest);
                }
                catch (UnauthorizedAccessException)
                {
                    try { File.Delete(tmp); } catch { }
                    return NeedsAdmin();
                }
                done.Add(f.Name);
                if (self) restart = true;
            }
            if (version.Length > 0 && skipped.Count == 0) Set("installed_version", version);
            string msg = done.Count > 0 ? "Updated " + string.Join(", ", done.ToArray()) + (version.Length > 0 ? " to version " + version : "") + "." : "";
            if (skipped.Count > 0) msg += (msg.Length > 0 ? " " : "") + "Close GTA IV to update " + string.Join(", ", skipped.ToArray()) + ".";
            return msg;
        }

        // the game folder needs admin rights (e.g. under Program Files): start a copy as admin that only updates
        string NeedsAdmin()
        {
            if (Environment.GetCommandLineArgs().Length > 1 && Environment.GetCommandLineArgs()[1] == "/update") return "Couldn't write to the game folder, even as admin.";
            bool ok = (bool)Invoke((Func<bool>)delegate
            {
                return MessageBox.Show(this, "An update for the co-op mod is ready, but the game folder needs admin rights to change it.\n\nUpdate as admin now?", Text, MessageBoxButtons.YesNo) == DialogResult.Yes;
            });
            if (!ok) return "Update skipped (needs admin rights).";
            try
            {
                var p = Process.Start(new ProcessStartInfo(Application.ExecutablePath, "/update") { Verb = "runas", UseShellExecute = true, WorkingDirectory = game });
                p.WaitForExit();
                return p.ExitCode == 0 ? "Updated (as admin). Restart the launcher if it changed." : "Admin update failed.";
            }
            catch { return "Update skipped (admin rights not given)."; }
        }

        void Status(string s) { if (IsHandleCreated) BeginInvoke((MethodInvoker)delegate { status.Text = s; }); }

        static string JsonStr(string json, string key)
        {
            var m = Regex.Match(json, "\"" + Regex.Escape(key) + "\"\\s*:\\s*\"([^\"]*)\"");
            return m.Success ? m.Groups[1].Value : "";
        }

        static void CleanupOld(string dir)
        {
            foreach (var f in Directory.GetFiles(dir, "*.old")) { try { if (Path.GetFileName(f).StartsWith("GTAIVCoop")) File.Delete(f); } catch { } }
        }

        static List<string> LanAddresses()
        {
            var l = new List<string>();
            try
            {
                foreach (var ni in NetworkInterface.GetAllNetworkInterfaces())
                {
                    if (ni.OperationalStatus != OperationalStatus.Up || ni.NetworkInterfaceType == NetworkInterfaceType.Loopback) continue;
                    if (ni.GetIPProperties().GatewayAddresses.Count == 0) continue; // virtual adapters (VPN/Hyper-V) usually have no gateway
                    foreach (var a in ni.GetIPProperties().UnicastAddresses)
                        if (a.Address.AddressFamily == AddressFamily.InterNetwork) l.Add(a.Address.ToString());
                }
            }
            catch { }
            return l;
        }

        void Play()
        {
            error.Text = "";
            string name = nameBox.Text.Trim().Replace("=", "");
            if (name.Length == 0) name = "Niko";
            Set("name", name);
            Set("log", writeLog.Checked ? "1" : "0");
            if (solo.Checked) { Set("mode", "off"); Set("join_code", "0"); }
            else if (host.Checked) { Set("mode", "host"); Set("join_code", "0"); }
            else
            {
                string t = joinBox.Text.Trim();
                if (Regex.IsMatch(t, "^[1-9][0-9]{5}$")) { Set("mode", "client"); Set("join_code", t); }
                else
                {
                    var m = Regex.Match(t, "^([A-Za-z0-9.\\-]+)(?::([0-9]{1,5}))?$");
                    if (!m.Success) { error.Text = "Type the host's IP address (like 192.168.1.20) or a 6-digit room code."; return; }
                    Set("mode", "client"); Set("join_code", "0"); Set("host", m.Groups[1].Value);
                    if (m.Groups[2].Success) Set("port", m.Groups[2].Value);
                }
            }
            if (Process.GetProcessesByName("GTAIV").Length > 0)
            {
                MessageBox.Show(this, "GTA IV is already running. The new setting is saved: press F11 in the game to apply it.", Text);
                Close(); return;
            }
            try { Process.Start(new ProcessStartInfo(Path.Combine(game, "GTAIV.exe")) { WorkingDirectory = game, UseShellExecute = true }); Close(); }
            catch (Exception ex) { error.Text = "Couldn't start GTAIV.exe: " + ex.Message; }
        }

        [STAThread]
        static void Main()
        {
            string dir = AppDomain.CurrentDomain.BaseDirectory.TrimEnd('\\');
            if (!File.Exists(Path.Combine(dir, "GTAIV.exe")))
            {
                MessageBox.Show("Put GTAIVCoopLauncher.exe in the GTA IV folder (next to GTAIV.exe) - the installer does this.", "GTA IV Story Co-op");
                return;
            }
            CleanupOld(dir);
            var args = Environment.GetCommandLineArgs();
            if (args.Length > 1 && args[1] == "/update") // started as admin by NeedsAdmin: update only, no window
            {
                var f = new LauncherForm(dir);
                bool restart; string msg;
                try { msg = f.RunUpdate(f.Get("update_url", DefaultUpdateUrl).TrimEnd('/') + "/", out restart); }
                catch (Exception ex) { msg = ex.Message; Environment.Exit(1); }
                Environment.Exit(msg.StartsWith("Couldn't") ? 1 : 0);
            }
            Application.EnableVisualStyles();
            Application.Run(new LauncherForm(dir));
        }
    }
}
