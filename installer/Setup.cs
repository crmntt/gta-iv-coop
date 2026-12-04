// GTA IV Story Co-op installer (GTAIVCoopSetup.exe). Built by installer/build.ps1 with the .NET Framework's csc (C# 5).
// Works on a clean Steam / Rockstar GTA IV (1.2.x, "Complete Edition") as well as an already downgraded 1.0.8.0 game:
//   1. downgrade to 1.0.8.0 the way the GTA IV Downgrade Utility does it (gillian-guide): its BaseAssets.zip
//      (1.0.8.0 GTAIV.exe, its script.img and texts, launcher stub, ZolikaPatch; not the optional "full files"), Ultimate ASI Loader's
//      dinput8.dll as xlive.dll, VC++ 2005 runtime if missing. Files are downloaded from their public GitHub releases
//      (pinned versions) and checked against known hashes; nothing of Rockstar's is shipped with this installer.
//   2. the mod (GTAIVCoop.asi, embedded) + GTAIVCoop.ini, commandline.txt, a Windows Firewall rule for co-op.
// Every file it replaces is first moved to <game>\GTAIVCoop-backup; "Restore original" puts them back.
// Files are written as "delete + create" (never overwritten in place) so hard-linked copies are never changed.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;

[assembly: AssemblyTitle("GTA IV Story Co-op Setup")]
[assembly: AssemblyProduct("GTA IV Story Co-op")]
[assembly: AssemblyVersion("0.6.0.0")]

namespace GTAIVCoopSetup
{
    class Download
    {
        public string Name, Url, File; public long Size;
        public Download(string name, string url, string file, long size) { Name = name; Url = url; File = file; Size = size; }
    }

    static class Known
    {
        // pinned sources (what the GTA IV Downgrade Utility uses for 1.0.8.0)
        public static readonly Download BaseAssets = new Download("downgrade base files", "https://github.com/gillian-guide/GTAIVFullDowngradeAssets/releases/download/Base/BaseAssets.zip", "BaseAssets.zip", 35599888);
        public static readonly Download Ual = new Download("Ultimate ASI Loader 10.1.0", "https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.1.0/Ultimate-ASI-Loader-NoPDB.zip", "Ultimate-ASI-Loader-NoPDB.zip", 1105879);
        public static readonly Download Redist = new Download("Visual C++ 2005 runtime", "https://github.com/gillian-guide/GTAIVFullDowngradeAssets/releases/download/Base/Redist.zip", "Redist.zip", 34117684);

        // SHA-256 of the files of a working 1.0.8.0 co-op install (tested)
        public const string Exe1080 = "3D90E7C516FA450CA002E5031E62C0F66B404590F33E6CC9793B0DA4FFFBFD0F";
        public const string UalDll = "8AD504E4047ADE8E7CD2915930B995830D944E3D4B5E80A70D630CFC990E2D4D";

        public const string DefaultLobby = ""; // room-code lobby (server/lobby.js); empty = room codes work on the local network only
        public const string FirewallRule = "GTA IV Story Co-op";
    }

    class SetupForm : Form
    {
        TextBox gameBox = new TextBox(), nameBox = new TextBox(), lobbyBox = new TextBox(), logBox = new TextBox();
        Label versionLabel = new Label();
        CheckBox windowedBox = new CheckBox(), firewallBox = new CheckBox();
        Button browseBtn = new Button(), installBtn = new Button(), restoreBtn = new Button();
        ProgressBar bar = new ProgressBar();
        Thread worker;

        public SetupForm()
        {
            Text = "GTA IV Story Co-op - Setup";
            ClientSize = new Size(620, 520);
            FormBorderStyle = FormBorderStyle.FixedDialog; MaximizeBox = false;
            Font = new Font("Segoe UI", 9f);
            int y = 14;
            Add(new Label { Text = "Story mode co-op for GTA IV. Installs on a clean game: downgrades it to 1.0.8.0 (needed for mods), then adds the mod.", Left = 14, Top = y, Width = 590, Height = 34 });
            y += 40;
            Add(new Label { Text = "Game folder (the one with GTAIV.exe):", Left = 14, Top = y, Width = 400 });
            y += 20;
            gameBox.SetBounds(14, y, 500, 24); Add(gameBox);
            browseBtn.Text = "Browse..."; browseBtn.SetBounds(520, y - 1, 86, 26); Add(browseBtn);
            y += 28;
            versionLabel.SetBounds(14, y, 590, 20); Add(versionLabel);
            y += 28;
            Add(new Label { Text = "Your name in co-op:", Left = 14, Top = y + 3, Width = 140 });
            nameBox.SetBounds(160, y, 200, 24); nameBox.Text = Environment.UserName; Add(nameBox);
            y += 30;
            Add(new Label { Text = "Room-code server:", Left = 14, Top = y + 3, Width = 140 });
            lobbyBox.SetBounds(160, y, 250, 24); lobbyBox.Text = Known.DefaultLobby; Add(lobbyBox);
            Add(new Label { Text = "(empty = local network only)", Left = 418, Top = y + 3, Width = 190, ForeColor = Color.DimGray });
            y += 32;
            windowedBox.Text = "Windowed mode"; windowedBox.SetBounds(14, y, 200, 22); Add(windowedBox);
            firewallBox.Text = "Allow co-op through Windows Firewall"; firewallBox.Checked = true; firewallBox.SetBounds(220, y, 300, 22); Add(firewallBox);
            y += 32;
            installBtn.Text = "Install"; installBtn.SetBounds(14, y, 130, 32); Add(installBtn);
            restoreBtn.Text = "Restore original game"; restoreBtn.SetBounds(154, y, 170, 32); Add(restoreBtn);
            bar.SetBounds(334, y + 4, 272, 24); Add(bar);
            y += 42;
            logBox.Multiline = true; logBox.ReadOnly = true; logBox.ScrollBars = ScrollBars.Vertical; logBox.BackColor = Color.White;
            logBox.SetBounds(14, y, 592, ClientSize.Height - y - 14); Add(logBox);

            browseBtn.Click += delegate
            {
                using (var d = new FolderBrowserDialog { Description = "Pick the GTA IV folder (with GTAIV.exe)" })
                    if (d.ShowDialog(this) == DialogResult.OK) { gameBox.Text = d.SelectedPath; Check(); }
            };
            gameBox.Leave += delegate { Check(); };
            installBtn.Click += delegate { Run(true); };
            restoreBtn.Click += delegate { Run(false); };

            gameBox.Text = Detect.FindGame() ?? "";
            Check();
            Log("Ready. The game must be closed while installing.");
        }

        void Add(Control c) { Controls.Add(c); }

        public void Log(string s)
        {
            if (InvokeRequired) { BeginInvoke((Action)(() => Log(s))); return; }
            logBox.AppendText(s + Environment.NewLine);
        }
        public void Progress(int pct)
        {
            if (InvokeRequired) { BeginInvoke((Action)(() => Progress(pct))); return; }
            bar.Value = Math.Max(0, Math.Min(100, pct));
        }

        string GameDir()
        {
            string d = gameBox.Text.Trim().Trim('"');
            if (d.Length == 0) return null;
            if (File.Exists(Path.Combine(d, "GTAIV.exe"))) return d;
            if (File.Exists(Path.Combine(d, "GTAIV", "GTAIV.exe"))) return Path.Combine(d, "GTAIV");
            return null;
        }

        void Check()
        {
            string d = GameDir();
            if (d == null) { versionLabel.Text = "GTAIV.exe not found there."; versionLabel.ForeColor = Color.Firebrick; return; }
            gameBox.Text = d;
            string v = Installer.GameVersion(d);
            bool mod = File.Exists(Path.Combine(d, "GTAIVCoop.asi"));
            versionLabel.ForeColor = Color.DarkGreen;
            versionLabel.Text = "Found GTA IV " + v + (v == "1.0.8.0" ? " (already downgraded)" : " - will be downgraded to 1.0.8.0") + (mod ? ", co-op mod installed" : "");
        }

        void Run(bool install)
        {
            string d = GameDir();
            if (d == null) { MessageBox.Show(this, "Pick the GTA IV folder first (the one with GTAIV.exe).", Text); return; }
            if (Process.GetProcessesByName("GTAIV").Length > 0) { MessageBox.Show(this, "Close GTA IV first.", Text); return; }
            if (!install && MessageBox.Show(this, "Put back the original game files from GTAIVCoop-backup and remove the mod?", Text, MessageBoxButtons.YesNo) != DialogResult.Yes) return;
            installBtn.Enabled = restoreBtn.Enabled = browseBtn.Enabled = false;
            var opt = new Options { Game = d, Name = nameBox.Text.Trim(), Lobby = lobbyBox.Text.Trim(), Windowed = windowedBox.Checked, Firewall = firewallBox.Checked };
            worker = new Thread(() =>
            {
                bool ok = false;
                try
                {
                    var inst = new Installer(opt, Log, Progress);
                    if (install) inst.Install(); else inst.Restore();
                    ok = true;
                }
                catch (Exception ex) { Log("FAILED: " + ex.Message); }
                BeginInvoke((Action)(() =>
                {
                    installBtn.Enabled = restoreBtn.Enabled = browseBtn.Enabled = true; Check();
                    if (ok && install) MessageBox.Show(this, "Installed.\n\nStart \"GTA IV Co-op\" (desktop / Start menu) to play solo, host, or join a friend by IP or room code.\nOr start GTA IV normally and take out the phone in the game, then dial:\n  2667  to host - you get a room code\n  the room code  to join a friend\n  53283  to leave\n\nF10 shows the co-op status texts.", Text);
                    else if (ok) MessageBox.Show(this, "Original game files restored.", Text);
                    else MessageBox.Show(this, "Something went wrong - see the log. Nothing is lost: replaced files are in GTAIVCoop-backup.", Text);
                }));
            });
            worker.IsBackground = true;
            worker.Start();
        }

        [STAThread]
        static int Main(string[] args)
        {
            ServicePointManager.SecurityProtocol = (SecurityProtocolType)3072; // TLS 1.2 (GitHub)
            // unattended use (testing): GTAIVCoopSetup.exe /install "<game dir>" [/name X] [/lobby host] [/windowed] [/nofirewall]  or  /restore "<game dir>"
            if (args.Length >= 2 && (args[0] == "/install" || args[0] == "/restore"))
            {
                AttachConsole(-1);
                var opt = new Options { Game = args[1], Name = Environment.UserName, Lobby = Known.DefaultLobby, Firewall = true };
                for (int i = 2; i < args.Length; i++)
                {
                    if (args[i] == "/name" && i + 1 < args.Length) opt.Name = args[++i];
                    else if (args[i] == "/lobby" && i + 1 < args.Length) opt.Lobby = args[++i];
                    else if (args[i] == "/windowed") opt.Windowed = true;
                    else if (args[i] == "/nofirewall") opt.Firewall = false;
                }
                var logFile = Path.Combine(Path.GetTempPath(), "GTAIVCoopSetup.log");
                Action<string> log = s => { Console.WriteLine(s); File.AppendAllText(logFile, s + Environment.NewLine); };
                try
                {
                    var inst = new Installer(opt, log, p => { });
                    if (args[0] == "/install") inst.Install(); else inst.Restore();
                    log("OK");
                    return 0;
                }
                catch (Exception ex) { log("FAILED: " + ex); return 1; }
            }
            Application.EnableVisualStyles();
            Application.Run(new SetupForm());
            return 0;
        }
        [DllImport("kernel32.dll")] static extern bool AttachConsole(int pid);
    }

    class Options { public string Game, Name, Lobby; public bool Windowed, Firewall; }

    static class Detect
    {
        public static string FindGame()
        {
            var tries = new List<string>();
            foreach (string lib in SteamLibraries())
            {
                tries.Add(Path.Combine(lib, @"steamapps\common\Grand Theft Auto IV\GTAIV"));
                tries.Add(Path.Combine(lib, @"steamapps\common\Grand Theft Auto IV"));
            }
            foreach (string key in new[] { @"SOFTWARE\WOW6432Node\Rockstar Games\Grand Theft Auto IV", @"SOFTWARE\Rockstar Games\Grand Theft Auto IV" })
            {
                try { using (var k = Registry.LocalMachine.OpenSubKey(key)) if (k != null) { var v = k.GetValue("InstallFolder") as string; if (v != null) tries.Add(v); } } catch { }
            }
            foreach (string t in tries)
            {
                if (File.Exists(Path.Combine(t, "GTAIV.exe"))) return t;
                if (File.Exists(Path.Combine(t, "GTAIV", "GTAIV.exe"))) return Path.Combine(t, "GTAIV");
            }
            return null;
        }

        static IEnumerable<string> SteamLibraries()
        {
            var libs = new List<string>();
            string steam = null;
            try { using (var k = Registry.CurrentUser.OpenSubKey(@"Software\Valve\Steam")) if (k != null) steam = k.GetValue("SteamPath") as string; } catch { }
            if (steam == null) try { using (var k = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\WOW6432Node\Valve\Steam")) if (k != null) steam = k.GetValue("InstallPath") as string; } catch { }
            if (steam == null) return libs;
            steam = steam.Replace('/', '\\');
            libs.Add(steam);
            string vdf = Path.Combine(steam, @"steamapps\libraryfolders.vdf");
            if (File.Exists(vdf))
                foreach (Match m in Regex.Matches(File.ReadAllText(vdf), "\"path\"\\s*\"([^\"]+)\""))
                    libs.Add(m.Groups[1].Value.Replace(@"\\", @"\"));
            return libs;
        }
    }

    class Installer
    {
        readonly Options o;
        readonly Action<string> log;
        readonly Action<int> progress;
        readonly string work = Path.Combine(Path.GetTempPath(), "GTAIVCoopSetup");
        readonly string backup;
        readonly HashSet<string> added = new HashSet<string>(StringComparer.OrdinalIgnoreCase);

        public Installer(Options opt, Action<string> l, Action<int> p) { o = opt; log = l; progress = p; backup = Path.Combine(o.Game, "GTAIVCoop-backup"); }

        public static string GameVersion(string dir)
        {
            try
            {
                var v = FileVersionInfo.GetVersionInfo(Path.Combine(dir, "GTAIV.exe"));
                return v.FileMajorPart + "." + v.FileMinorPart + "." + v.FileBuildPart + "." + v.FilePrivatePart;
            }
            catch { return "?"; }
        }

        static string Sha256(string file)
        {
            using (var s = File.OpenRead(file)) using (var h = SHA256.Create())
                return BitConverter.ToString(h.ComputeHash(s)).Replace("-", "");
        }

        public void Install()
        {
            Directory.CreateDirectory(work);
            Directory.CreateDirectory(backup);
            LoadAdded();
            string ver = GameVersion(o.Game);
            log("Game: " + o.Game + " (version " + ver + ")");
            if (ver != "1.0.8.0") Downgrade(); else log("Already 1.0.8.0 - no downgrade needed.");
            Runtime();
            Mod();
            if (o.Firewall) Firewall(true);
            SaveAdded();
            progress(100);
            log("Done.");
        }

        public void Restore()
        {
            if (!Directory.Exists(backup)) throw new Exception("there's no GTAIVCoop-backup folder in the game folder - nothing to restore");
            LoadAdded();
            int n = 0;
            foreach (string f in Directory.GetFiles(backup, "*", SearchOption.AllDirectories))
            {
                string rel = f.Substring(backup.Length + 1);
                if (rel.Equals("added.txt", StringComparison.OrdinalIgnoreCase)) continue;
                string dst = Path.Combine(o.Game, rel);
                if (File.Exists(dst)) File.Delete(dst);
                Directory.CreateDirectory(Path.GetDirectoryName(dst));
                File.Move(f, dst);
                n++;
            }
            foreach (string rel in added) { string p = Path.Combine(o.Game, rel); if (File.Exists(p)) File.Delete(p); }
            log("Put back " + n + " original files, removed " + added.Count + " added files.");
            Shortcuts(false);
            Firewall(false);
            Directory.Delete(backup, true);
            log("Restored. The co-op settings and logs (GTAIVCoop*.ini / .log) were left in the game folder.");
        }

        // ---- downgrade (as the GTA IV Downgrade Utility does it for 1.0.8.0, without the optional radio downgrade)
        void Downgrade()
        {
            log("Downgrading to 1.0.8.0 (about 35 MB to download)...");
            string baseDir = Unzip(Fetch(Known.BaseAssets, 0, 50), "Base");
            string ualDir = Unzip(Fetch(Known.Ual, 50, 60), "UAL");

            string exe = FindFile(baseDir, "GTAIV.exe", "1080");
            if (exe == null) throw new Exception("the 1.0.8.0 GTAIV.exe isn't in BaseAssets.zip");
            if (Sha256(exe) != Known.Exe1080) throw new Exception("the downloaded GTAIV.exe isn't the expected 1.0.8.0 file (hash mismatch)");
            string shared = FindDir(baseDir, "Shared");
            string zolika = FindDir(baseDir, "ZolikaPatch");
            string ual = FindFile(ualDir, "dinput8.dll", null);
            if (shared == null || zolika == null || ual == null) throw new Exception("unexpected contents in the downloaded files");
            if (Sha256(ual) != Known.UalDll) throw new Exception("the downloaded Ultimate ASI Loader isn't the expected file (hash mismatch)");

            log("Copying files (originals go to GTAIVCoop-backup)...");
            // the Steam / Rockstar launcher stays as LaunchGTAIV.exe; PlayGTAIV.exe becomes a stub that starts the 1.0.8.0 exe
            string play = Path.Combine(o.Game, "PlayGTAIV.exe"), launch = Path.Combine(o.Game, "LaunchGTAIV.exe");
            if (File.Exists(play) && !File.Exists(launch) && new FileInfo(play).Length > 100000) { File.Copy(play, launch); added.Add("LaunchGTAIV.exe"); }
            CopyTree(shared, o.Game);
            Put(exe, "GTAIV.exe");
            Put(ual, "xlive.dll");
            Put(Path.Combine(zolika, "ZolikaPatch.asi"), "ZolikaPatch.asi");
            Put(Path.Combine(zolika, "ZolikaPatch.ini"), "ZolikaPatch.ini");
            foreach (string old in new[] { "dsound.dll", "dinput8.dll" }) // other ASI loaders would load mods twice
                if (File.Exists(Path.Combine(o.Game, old))) { BackupFile(old); log("  moved " + old + " to the backup"); }
            string zp = Path.Combine(o.Game, "ZolikaPatch.ini");
            Ini.Set(zp, "SkipIntro", "1");
            Ini.Set(zp, "SkipMenu", "1"); // straight into the last save
            if (Sha256(Path.Combine(o.Game, "GTAIV.exe")) != Known.Exe1080) throw new Exception("GTAIV.exe didn't end up as 1.0.8.0");
            log("Game is now 1.0.8.0.");
            progress(80);
        }

        void Runtime()
        {
            string sxs = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "WinSxS");
            bool have = Directory.Exists(sxs) && Directory.GetDirectories(sxs, "x86_microsoft.vc80.crt*").Length > 0;
            if (have) { log("Visual C++ 2005 runtime: installed."); return; }
            log("Installing the Visual C++ 2005 runtime...");
            string dir = Unzip(Fetch(Known.Redist, 80, 90), "Redist");
            string vc = FindFile(dir, "vcredist_x86.exe", null);
            if (vc == null) throw new Exception("vcredist_x86.exe not found in Redist.zip");
            var p = Process.Start(new ProcessStartInfo(vc, "/Q") { UseShellExecute = false });
            p.WaitForExit();
            log("  done (exit code " + p.ExitCode + ")");
        }

        // ---- the mod
        void Mod()
        {
            log("Installing the co-op mod...");
            string tmp = Path.Combine(work, "GTAIVCoop.asi");
            using (var r = Assembly.GetExecutingAssembly().GetManifestResourceStream("GTAIVCoop.asi"))
            using (var f = File.Create(tmp)) r.CopyTo(f);
            Put(tmp, "GTAIVCoop.asi");
            tmp = Path.Combine(work, "GTAIVCoopLauncher.exe");
            using (var r = Assembly.GetExecutingAssembly().GetManifestResourceStream("GTAIVCoopLauncher.exe"))
            using (var f = File.Create(tmp)) r.CopyTo(f);
            Put(tmp, "GTAIVCoopLauncher.exe");
            Shortcuts(true);

            string ini = Path.Combine(o.Game, "GTAIVCoop.ini");
            if (!File.Exists(ini))
            {
                File.WriteAllText(ini,
                    "; GTA IV Story Co-op settings. F11 in game reloads this file, F10 shows the status texts.\r\n" +
                    "[coop]\r\n" +
                    "; off = solo until you dial on the phone: 2667 to host, a room code to join, 53283 to leave\r\n" +
                    "mode=off\r\n" +
                    "; room-code server (host[:port]); empty = room codes only work on the local network\r\n" +
                    "lobby=\r\n" +
                    "; for mode=client without a room code: the host's address\r\n" +
                    "host=127.0.0.1\r\n" +
                    "port=27960\r\n" +
                    "name=Niko\r\n" +
                    "show_overlay=0\r\n" +
                    "debug=1\r\n");
                added.Add("GTAIVCoop.ini");
            }
            Ini.Set(ini, "name", o.Name.Length > 0 ? o.Name.Replace("=", "") : "Niko", "coop");
            Ini.Set(ini, "lobby", o.Lobby, "coop");

            // commandline.txt: what 1.0.8.0 needs on today's PCs, plus windowed if asked
            string cl = Path.Combine(o.Game, "commandline.txt");
            var lines = new List<string>();
            if (File.Exists(cl)) { BackupFile("commandline.txt", true); lines.AddRange(File.ReadAllLines(cl)); } else added.Add("commandline.txt");
            lines.RemoveAll(l => l.Trim().Length == 0);
            foreach (string need in new[] { "-norestrictions", "-nomemrestrict" })
                if (!lines.Exists(l => l.Trim().Equals(need, StringComparison.OrdinalIgnoreCase))) lines.Add(need);
            lines.RemoveAll(l => l.Trim().Equals("-windowed", StringComparison.OrdinalIgnoreCase));
            if (o.Windowed) lines.Add("-windowed");
            File.WriteAllLines(cl, lines.ToArray());
            log("  GTAIVCoop.asi, GTAIVCoop.ini (name " + o.Name + (o.Lobby.Length > 0 ? ", lobby " + o.Lobby : ", local network") + "), commandline.txt");
            progress(95);
        }

        static string[] ShortcutPaths()
        {
            return new[] {
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.CommonDesktopDirectory), "GTA IV Co-op.lnk"),
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.CommonPrograms), "GTA IV Co-op.lnk"),
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), "GTA IV Co-op.lnk"),
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Programs), "GTA IV Co-op.lnk") };
        }

        // "GTA IV Co-op" on the desktop and in the Start menu -> the launcher (solo / host / join)
        void Shortcuts(bool add)
        {
            string[] paths = ShortcutPaths();
            bool[] made = new bool[paths.Length];
            for (int i = 0; i < paths.Length; i++)
            {
                string lnk = paths[i];
                try
                {
                    if (File.Exists(lnk)) File.Delete(lnk);
                    if (!add) continue;
                    if (i >= 2 && made[i - 2]) continue; // the all-users one worked: no per-user copy
                    Type t = Type.GetTypeFromProgID("WScript.Shell");
                    object shell = Activator.CreateInstance(t);
                    object sc = t.InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, shell, new object[] { lnk });
                    Type st = sc.GetType();
                    st.InvokeMember("TargetPath", BindingFlags.SetProperty, null, sc, new object[] { Path.Combine(o.Game, "GTAIVCoopLauncher.exe") });
                    st.InvokeMember("WorkingDirectory", BindingFlags.SetProperty, null, sc, new object[] { o.Game });
                    st.InvokeMember("IconLocation", BindingFlags.SetProperty, null, sc, new object[] { Path.Combine(o.Game, "GTAIV.exe") + ",0" });
                    st.InvokeMember("Description", BindingFlags.SetProperty, null, sc, new object[] { "GTA IV Story Co-op: play solo, host or join" });
                    st.InvokeMember("Save", BindingFlags.InvokeMethod, null, sc, null);
                    made[i] = true;
                }
                catch (Exception ex) { if (i >= 2) log("  shortcut " + lnk + ": " + (ex.InnerException ?? ex).Message); }
            }
            if (add && (made[0] || made[2])) log("  shortcut 'GTA IV Co-op' on the desktop and in the Start menu");
        }

        void Firewall(bool add)
        {
            try
            {
                Netsh("advfirewall firewall delete rule name=\"" + Known.FirewallRule + "\"");
                if (!add) { log("Firewall rule removed."); return; }
                string exe = Path.Combine(o.Game, "GTAIV.exe");
                int rc = Netsh("advfirewall firewall add rule name=\"" + Known.FirewallRule + "\" dir=in action=allow protocol=UDP program=\"" + exe + "\" enable=yes profile=any");
                log(rc == 0 ? "Firewall: co-op allowed (UDP, GTAIV.exe)." : "Firewall: couldn't add the rule (code " + rc + ") - Windows may ask when you first host.");
            }
            catch (Exception ex) { log("Firewall: " + ex.Message); }
        }

        static int Netsh(string args)
        {
            var p = Process.Start(new ProcessStartInfo("netsh", args) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true });
            p.StandardOutput.ReadToEnd(); p.WaitForExit();
            return p.ExitCode;
        }

        // ---- files
        string Fetch(Download d, int pctFrom, int pctTo)
        {
            string path = Path.Combine(work, d.File);
            if (File.Exists(path) && new FileInfo(path).Length == d.Size) { log("  " + d.Name + ": already downloaded"); progress(pctTo); return path; }
            log("  downloading " + d.Name + " (" + (d.Size / 1048576) + " MB) from " + new Uri(d.Url).Host + "...");
            string part = path + ".part";
            var req = (HttpWebRequest)WebRequest.Create(d.Url);
            req.UserAgent = "GTAIVCoopSetup";
            using (var resp = req.GetResponse())
            using (var src = resp.GetResponseStream())
            using (var dst = File.Create(part))
            {
                var buf = new byte[1 << 16]; long got = 0; int n, lastPct = -1;
                while ((n = src.Read(buf, 0, buf.Length)) > 0)
                {
                    dst.Write(buf, 0, n); got += n;
                    int pct = pctFrom + (int)((pctTo - pctFrom) * Math.Min(1.0, got / (double)d.Size));
                    if (pct != lastPct) { progress(pct); lastPct = pct; }
                }
            }
            if (new FileInfo(part).Length != d.Size) throw new Exception(d.Name + ": download incomplete or changed (" + new FileInfo(part).Length + " bytes, expected " + d.Size + ")");
            if (File.Exists(path)) File.Delete(path);
            File.Move(part, path);
            return path;
        }

        string Unzip(string zip, string name)
        {
            string dir = Path.Combine(work, name);
            if (Directory.Exists(dir)) Directory.Delete(dir, true);
            ZipFile.ExtractToDirectory(zip, dir);
            return dir;
        }

        static string FindFile(string root, string file, string parentDirName)
        {
            foreach (string f in Directory.GetFiles(root, file, SearchOption.AllDirectories))
                if (parentDirName == null || Path.GetFileName(Path.GetDirectoryName(f)).Equals(parentDirName, StringComparison.OrdinalIgnoreCase)) return f;
            return null;
        }

        static string FindDir(string root, string name)
        {
            foreach (string d in Directory.GetDirectories(root, name, SearchOption.AllDirectories)) return d;
            return null;
        }

        void CopyTree(string src, string dstRoot)
        {
            foreach (string f in Directory.GetFiles(src, "*", SearchOption.AllDirectories))
                Put(f, f.Substring(src.Length + 1));
        }

        // move the game's own file into the backup once (keepCopy: copy instead, the caller rewrites it)
        void BackupFile(string rel, bool keepCopy = false)
        {
            string cur = Path.Combine(o.Game, rel), bak = Path.Combine(backup, rel);
            if (!File.Exists(cur) || added.Contains(rel) || File.Exists(bak)) return;
            Directory.CreateDirectory(Path.GetDirectoryName(bak));
            if (keepCopy) { File.Copy(cur, bak); string t = cur + ".tmp"; File.Copy(cur, t, true); File.Delete(cur); File.Move(t, cur); }
            else File.Move(cur, bak);
        }

        // install one file: back up the original (or remember it's new), then delete + create (hard-link safe)
        void Put(string src, string rel)
        {
            string dst = Path.Combine(o.Game, rel);
            if (File.Exists(dst)) { if (!added.Contains(rel)) BackupFile(rel); }
            else added.Add(rel);
            if (File.Exists(dst)) File.Delete(dst);
            Directory.CreateDirectory(Path.GetDirectoryName(dst));
            File.Copy(src, dst);
        }

        void LoadAdded()
        {
            string f = Path.Combine(backup, "added.txt");
            if (File.Exists(f)) foreach (string l in File.ReadAllLines(f)) if (l.Trim().Length > 0) added.Add(l.Trim());
        }
        void SaveAdded()
        {
            var l = new List<string>(added); l.Sort();
            File.WriteAllLines(Path.Combine(backup, "added.txt"), l.ToArray());
        }
    }

    static class Ini
    {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern bool WritePrivateProfileString(string section, string key, string val, string file);

        // set key=value wherever the key already is (any section); otherwise add it to `section` (or the first one)
        public static void Set(string file, string key, string value, string section = null)
        {
            var lines = new List<string>(File.ReadAllLines(file));
            var re = new Regex("^\\s*" + Regex.Escape(key) + "\\s*=", RegexOptions.IgnoreCase);
            bool done = false;
            for (int i = 0; i < lines.Count; i++) if (re.IsMatch(lines[i])) { lines[i] = key + "=" + value; done = true; }
            if (!done)
            {
                int at = -1;
                for (int i = 0; i < lines.Count; i++)
                    if (lines[i].Trim().StartsWith("[") && (section == null || lines[i].Trim().Equals("[" + section + "]", StringComparison.OrdinalIgnoreCase))) { at = i + 1; break; }
                if (at < 0) { if (section != null) lines.Add("[" + section + "]"); at = lines.Count; }
                lines.Insert(at, key + "=" + value);
            }
            string tmp = file + ".tmp";
            File.WriteAllLines(tmp, lines.ToArray());
            File.Delete(file); File.Move(tmp, file);
        }
    }
}
