// TFOC VR mod installer (Windows Forms, .NET Framework 4 - present on every Windows 10/11).
// Built by build_installer.bat in two modes:
//   - default   -> TFOC-VR-Setup.exe             (installs full VR + Multiplayer into BinariesVR)
//   - /d:MP_ONLY-> TFOC-VR-Multiplayer-Setup.exe (installs Flatscreen Multiplayer Companion into BinariesMP)
// It only reads the game's own Binaries folder; Binaries\TFOC.exe is never modified.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Windows.Forms;
using Microsoft.Win32;

#if MP_ONLY
[assembly: AssemblyTitle("TFOC VR Multiplayer Companion setup")]
[assembly: AssemblyProduct("Transformers: Fall of Cybertron Multiplayer Companion")]
#else
[assembly: AssemblyTitle("TFOC VR mod setup")]
[assembly: AssemblyProduct("Transformers: Fall of Cybertron VR mod")]
#endif
[assembly: AssemblyVersion("0.4.2.0")]
[assembly: AssemblyFileVersion("0.4.2.0")]

static class Setup
{
    public const string Version = "0.4.2";
    // The Steam TFOC.exe the mod was made for (PE timestamp 1347326875). Other mods (DLSS feeders...) may patch the
    // one in Binaries: then an existing good target copy is kept.
    public const string KnownExeMd5 = "5c17d8024bc3f09b6f312088f9e7e133";
    public const string SteamAppIdTFOC = "213120";

#if MP_ONLY
    public const string TargetDirName = "BinariesMP";
    public const string ShortcutFileName = "Transformers FOC Multiplayer.lnk";
    public const string ShortcutArgs = "-flat";
    public const string ShortcutDesc = "Transformers: Fall of Cybertron Multiplayer (Flatscreen Crossplay)";
#else
    public const string TargetDirName = "BinariesVR";
    public const string ShortcutFileName = "Transformers FOC VR.lnk";
    public const string ShortcutArgs = "";
    public const string ShortcutDesc = "Transformers: Fall of Cybertron VR";
#endif

    // Game files the isolated copy needs (other mods' DLLs in Binaries - ReShade, dgVoodoo... - are skipped;
    // the mod brings its own D3D9.dll).
    static readonly string[] GameFileNames = {
        "TFOC.exe", "binkw32.dll", "fmodex.dll", "nvtt.dll",
        "Steam.dll", "Steam_api.dll", "Steamclient.dll",
        "steam_api.ini", "steam_emu.ini", "SKIDROW.ini", "ALI213.ini", "3DMGAME.ini"
    };
    static readonly string[] RequiredFiles = { "TFOC.exe", "binkw32.dll", "fmodex.dll" };

    static List<string> GameFiles(string bin)
    {
        var l = new List<string>();
        foreach (var n in GameFileNames)
            if (Array.IndexOf(RequiredFiles, n) >= 0 || File.Exists(Path.Combine(bin, n))) l.Add(n);
        return l;
    }

    // Resource name -> path relative to the game folder
    static readonly string[,] Payload = {
#if MP_ONLY
        { "xinput1_3.dll",           @"BinariesMP\xinput1_3.dll" },
        { "openxr_loader.dll",       @"BinariesMP\openxr_loader.dll" },
        { "D3D9.dll",                @"BinariesMP\D3D9.dll" },
        { "dgVoodoo_mp.conf",        @"BinariesMP\dgVoodoo.conf" },
        { "tfocvr_steam_bridge.exe", @"BinariesMP\steam_bridge\tfocvr_steam_bridge.exe" },
        { "steam_bridge_appid.txt",  @"BinariesMP\steam_bridge\steam_appid.txt" },
        { "Steam_api.dll",           @"BinariesMP\steam_bridge\Steam_api.dll" },
        { "launch_mp.bat",           @"Launch Multiplayer.bat" },
        { "launch_mp.bat",           "\u0417\u0430\u043f\u0443\u0441\u043a \u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440\u0430.bat" },
        { "readme_mp_en.txt",        @"Multiplayer - instructions.txt" },
        { "readme_mp_ru.txt",        "\u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440 \u2014 \u0438\u043d\u0441\u0442\u0440\u0443\u043a\u0446\u0438\u044f.txt" },
#else
        { "xinput1_3.dll",           @"BinariesVR\xinput1_3.dll" },
        { "openxr_loader.dll",       @"BinariesVR\openxr_loader.dll" },
        { "D3D9.dll",                @"BinariesVR\D3D9.dll" },
        { "dgVoodoo.conf",           @"BinariesVR\dgVoodoo.conf" },
        { "tfocvr_steam_bridge.exe", @"BinariesVR\steam_bridge\tfocvr_steam_bridge.exe" },
        { "tfocvr_xrprobe.exe",      @"BinariesVR\tfocvr_xrprobe.exe" },
        { "steam_bridge_appid.txt",  @"BinariesVR\steam_bridge\steam_appid.txt" },
        { "Steam_api.dll",           @"BinariesVR\steam_bridge\Steam_api.dll" },
        { "ark_hangar.jpg",          @"BinariesVR\menu_rooms\ark_hangar.jpg" },
        { "ark_bridge.jpg",          @"BinariesVR\menu_rooms\ark_bridge.jpg" },
        { "cybertron_deck.jpg",      @"BinariesVR\menu_rooms\cybertron_deck.jpg" },
        { "launch_en.bat",           @"Launch VR.bat" },
        { "launch_ru.bat",           "\u0417\u0430\u043f\u0443\u0441\u043a VR.bat" },
        { "readme_en.txt",           @"VR mod - instructions.txt" },
        { "readme_ru.txt",           "VR-\u043c\u043e\u0434 \u2014 \u0438\u043d\u0441\u0442\u0440\u0443\u043a\u0446\u0438\u044f.txt" },
        { "controls_en.png",         @"VR controls.png" },
        { "controls_ru.png",         "VR \u0443\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435.png" },
#endif
    };

    // Files the mod writes at runtime (removed on uninstall)
    static readonly string[] RunFiles = {
        "tfocvr.ini", "tfocvr.ini.bak", "tfocvr.log", "tfocvr_2.log", "tfocvr_headset.log", "tfocvr_headset.txt",
        "tfocvr_names.txt", "tfocvr_objects.txt", "tfocvr_cmd.txt", "tfocvr_dump.txt", "tfocvr_guns.txt",
        "tfocvr_perf.csv", "tfocvr_servers.txt", "hud_panel.bmp", "steam_appid.txt", "TFOC.exe.noLAA"
    };

    public static bool Ru;
    public static string T(string en, string ru) { return Ru ? ru : en; }

    // Silent mode: <Setup>.exe /install|/uninstall "<game folder>" [/reset] [/shortcut] [/nocosmetic|/nodlc] [/log:<file>]
    // (exit code 0 = done, 1 = failed)
    [STAThread]
    static int Main(string[] args)
    {
        string lang = CultureInfo.CurrentUICulture.TwoLetterISOLanguageName;
        Ru = lang == "ru" || lang == "uk" || lang == "be";
        if (args.Length >= 2 && (args[0] == "/install" || args[0] == "/uninstall")) {
            string logFile = null;
            foreach (var a in args) if (a.StartsWith("/log:")) logFile = a.Substring(5);
            var sb = new StringBuilder();
            Action<string> log = s => sb.AppendLine(s);
            int rc = 0;
            try {
                string game = Path.GetFullPath(args[1]);
                if (!IsGameDir(game)) throw new DirectoryNotFoundException("no Binaries\\TFOC.exe in " + game);
                if (args[0] == "/install") Install(game, Array.IndexOf(args, "/reset") >= 0, Array.IndexOf(args, "/shortcut") >= 0, Array.IndexOf(args, "/nocosmetic") < 0 && Array.IndexOf(args, "/nodlc") < 0, log);
                else Uninstall(game, log);
            } catch (Exception e) { log("ERROR: " + e.Message); rc = 1; }
            if (logFile != null) File.WriteAllText(logFile, sb.ToString(), Encoding.UTF8);
            return rc;
        }
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        Application.Run(new SetupForm());
        return 0;
    }

    // ---- finding the game ----
    public static bool IsGameDir(string d)
    {
        try { return !string.IsNullOrEmpty(d) && File.Exists(Path.Combine(d, @"Binaries\TFOC.exe")); } catch { return false; }
    }

    public static string FindGame()
    {
        var c = new List<string>();
        string self = Path.GetDirectoryName(Application.ExecutablePath);
        c.Add(self); c.Add(Path.GetDirectoryName(self) ?? "");
        foreach (var root in new[] { Registry.CurrentUser, Registry.LocalMachine })
            foreach (var key in new[] { @"Software\Valve\Steam", @"Software\WOW6432Node\Valve\Steam" })
                try {
                    using (var k = root.OpenSubKey(key)) {
                        if (k == null) continue;
                        foreach (var v in new[] { "SteamPath", "InstallPath" }) {
                            var p = k.GetValue(v) as string;
                            if (string.IsNullOrEmpty(p)) continue;
                            p = p.Replace('/', '\\');
                            AddSteamLib(c, p);
                            var vdf = Path.Combine(p, @"steamapps\libraryfolders.vdf");
                            if (File.Exists(vdf))
                                foreach (Match m in Regex.Matches(File.ReadAllText(vdf), "\"path\"\\s+\"([^\"]+)\""))
                                    AddSteamLib(c, m.Groups[1].Value.Replace(@"\\", @"\"));
                        }
                    }
                } catch { }
        foreach (var root in new[] { Registry.LocalMachine, Registry.CurrentUser })
            foreach (var key in new[] { @"Software\Microsoft\Windows\CurrentVersion\Uninstall", @"Software\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall" })
                try {
                    using (var k = root.OpenSubKey(key)) {
                        if (k == null) continue;
                        foreach (var n in k.GetSubKeyNames())
                            using (var s = k.OpenSubKey(n)) {
                                var name = s == null ? null : s.GetValue("DisplayName") as string;
                                if (name == null || name.IndexOf("Fall of Cybertron", StringComparison.OrdinalIgnoreCase) < 0) continue;
                                var loc = s.GetValue("InstallLocation") as string;
                                if (!string.IsNullOrEmpty(loc)) c.Add(loc.Trim('"'));
                            }
                    }
                } catch { }
        foreach (var drive in Directory.GetLogicalDrives())
            foreach (var sub in new[] { "Games", @"Program Files (x86)\Steam\steamapps\common", @"SteamLibrary\steamapps\common", "" })
                foreach (var name in new[] { "Transformers Fall of Cybertron", "Transformers - Fall of Cybertron" })
                    c.Add(Path.Combine(Path.Combine(drive, sub), name));
        foreach (var d in c) if (IsGameDir(d)) return Path.GetFullPath(d);
        return "";
    }

    static void AddSteamLib(List<string> c, string lib)
    {
        try {
            var common = Path.Combine(lib, @"steamapps\common");
            if (!Directory.Exists(common)) return;
            foreach (var d in Directory.GetDirectories(common))
                if (d.IndexOf("Fall of Cybertron", StringComparison.OrdinalIgnoreCase) >= 0) c.Add(d);
        } catch { }
    }

    // ---- install / uninstall ----
    static byte[] Res(string name)
    {
        using (var s = Assembly.GetExecutingAssembly().GetManifestResourceStream(name)) {
            if (s == null) return null;
            var b = new byte[s.Length]; int o = 0;
            while (o < b.Length) { int r = s.Read(b, o, b.Length - o); if (r <= 0) break; o += r; }
            return b;
        }
    }

    public static string Md5(string path)
    {
        using (var md5 = MD5.Create()) using (var f = File.OpenRead(path))
            return BitConverter.ToString(md5.ComputeHash(f)).Replace("-", "").ToLowerInvariant();
    }

    // Sets IMAGE_FILE_LARGE_ADDRESS_AWARE (the Steam exe already has it; a copy without it gets it)
    static bool SetLargeAddressAware(string exe)
    {
        using (var f = new FileStream(exe, FileMode.Open, FileAccess.ReadWrite)) {
            var br = new BinaryReader(f);
            f.Position = 0x3C; int pe = br.ReadInt32();
            f.Position = pe; if (br.ReadUInt32() != 0x00004550) throw new InvalidDataException("TFOC.exe: not a PE file");
            f.Position = pe + 4 + 18; ushort ch = br.ReadUInt16();
            if ((ch & 0x20) != 0) return false;
            var bw = new BinaryWriter(f);
            f.Position = pe + 4 + 18; bw.Write((ushort)(ch | 0x20)); bw.Flush();
            int sumAt = pe + 24 + 64;
            f.Position = 0;
            var data = new byte[f.Length]; int o = 0;
            while (o < data.Length) { int r = f.Read(data, o, data.Length - o); if (r <= 0) break; o += r; }
            data[sumAt] = data[sumAt + 1] = data[sumAt + 2] = data[sumAt + 3] = 0;
            ulong sum = 0;
            for (int i = 0; i + 1 < data.Length; i += 2) { sum += (uint)(data[i] | data[i + 1] << 8); sum = (sum & 0xFFFF) + (sum >> 16); }
            if ((data.Length & 1) != 0) { sum += data[data.Length - 1]; sum = (sum & 0xFFFF) + (sum >> 16); }
            sum = (sum & 0xFFFF) + (sum >> 16);
            f.Position = sumAt; bw.Write((uint)(sum + (ulong)data.Length)); bw.Flush();
            return true;
        }
    }

    // The exe in Binaries is not the known Steam one, but the target copy already is: keep the target copy
    public static bool KeepTargetExe(string game)
    {
        try {
            string targetExe = Path.Combine(game, TargetDirName + @"\TFOC.exe");
            return Md5(Path.Combine(game, @"Binaries\TFOC.exe")) != KnownExeMd5 && File.Exists(targetExe) && Md5(targetExe) == KnownExeMd5;
        } catch { return false; }
    }

    static readonly string[] CosmeticRelPaths = {
        @"TransGame\Config\PC\Cooked\Coalesced.ini",
        @"TransGame\Localization\Cooked\PC\Coalesced.int",
    };

    static string CosmeticRelForEntry(string entryName)
    {
        if (string.Equals(entryName, "Coalesced.ini", StringComparison.OrdinalIgnoreCase)) return CosmeticRelPaths[0];
        if (string.Equals(entryName, "Coalesced.int", StringComparison.OrdinalIgnoreCase)) return CosmeticRelPaths[1];
        return null;
    }

    public static void Install(string game, bool resetSettings, bool shortcut, bool installCosmetic, Action<string> log)
    {
        string bin = Path.Combine(game, "Binaries"), dstDir = Path.Combine(game, TargetDirName);
        Directory.CreateDirectory(dstDir);
        string srcExe = Path.Combine(bin, "TFOC.exe");
        try { log("Binaries\\TFOC.exe: md5 " + Md5(srcExe)); } catch { }
        bool keepExe = KeepTargetExe(game);
        foreach (var f in GameFiles(bin)) {
            string src = Path.Combine(bin, f);
            if (f == "TFOC.exe" && keepExe) {
                log(T("Binaries\\TFOC.exe is changed (another mod?): keeping the original Steam exe in " + TargetDirName,
                      "Binaries\\TFOC.exe \u0438\u0437\u043c\u0435\u043d\u0451\u043d (\u0434\u0440\u0443\u0433\u043e\u0439 \u043c\u043e\u0434?): \u043e\u0440\u0438\u0433\u0438\u043d\u0430\u043b\u044c\u043d\u044b\u0439 exe \u0432 " + TargetDirName + " \u0441\u043e\u0445\u0440\u0430\u043d\u0451\u043d"));
                continue;
            }
            if (!File.Exists(src)) throw new FileNotFoundException(T("Game file not found: ", "\u041d\u0435 \u043d\u0430\u0439\u0434\u0435\u043d \u0444\u0430\u0439\u043b \u0438\u0433\u0440\u044b: ") + src);
            File.Copy(src, Path.Combine(dstDir, f), true);
            log("Binaries\\" + f + " -> " + TargetDirName);
        }
        // Guarantee Steam_api.dll & nvtt.dll exist right next to TFOC.exe in BinariesVR / BinariesMP
        // (some installs keep them in the game root or omit Steam_api.dll from Binaries\)
        string dstSteamApi = Path.Combine(dstDir, "Steam_api.dll");
        if (!File.Exists(dstSteamApi)) {
            string rootSteamApi = Path.Combine(game, "Steam_api.dll");
            if (File.Exists(rootSteamApi)) {
                File.Copy(rootSteamApi, dstSteamApi, true);
                log(@"Steam_api.dll -> " + TargetDirName);
            } else {
                var bundledSteamApi = Res("Steam_api.dll");
                if (bundledSteamApi != null) {
                    File.WriteAllBytes(dstSteamApi, bundledSteamApi);
                    log(@"Steam_api.dll (bundled) -> " + TargetDirName);
                }
            }
        }
        string dstNvtt = Path.Combine(dstDir, "nvtt.dll");
        if (!File.Exists(dstNvtt)) {
            string rootNvtt = Path.Combine(game, "nvtt.dll");
            if (File.Exists(rootNvtt)) {
                File.Copy(rootNvtt, dstNvtt, true);
                log(@"nvtt.dll -> " + TargetDirName);
            }
        }
        // The setup carries Valve's Steam_api.dll for the Spacewar 480 bridge (Payload); the game's own is only a fallback
        string steamApiSrc = Path.Combine(bin, "Steam_api.dll");
        if (Res("Steam_api.dll") == null && File.Exists(steamApiSrc)) {
            string bridgeDir = Path.Combine(dstDir, "steam_bridge");
            Directory.CreateDirectory(bridgeDir);
            File.Copy(steamApiSrc, Path.Combine(bridgeDir, "Steam_api.dll"), true);
            log(@"Binaries\Steam_api.dll -> " + TargetDirName + @"\steam_bridge");
        }
        string exe = Path.Combine(dstDir, "TFOC.exe");
        File.WriteAllText(Path.Combine(dstDir, "steam_appid.txt"), SteamAppIdTFOC);
        log(T(TargetDirName + @"\steam_appid.txt written (app " + SteamAppIdTFOC + ") - keep Steam running when you play",
              "\u0417\u0430\u043f\u0438\u0441\u0430\u043d " + TargetDirName + @"\steam_appid.txt (app " + SteamAppIdTFOC + ") - Steam \u0434\u043e\u043b\u0436\u0435\u043d \u0431\u044b\u0442\u044c \u0437\u0430\u043f\u0443\u0449\u0435\u043d \u0432\u043e \u0432\u0440\u0435\u043c\u044f \u0438\u0433\u0440\u044b"));
        if (!keepExe) {
            File.Copy(exe, exe + ".noLAA", true);
            if (SetLargeAddressAware(exe)) log(T("TFOC.exe (" + TargetDirName + "): 4 GB memory flag set", "TFOC.exe (" + TargetDirName + "): \u0432\u043a\u043b\u044e\u0447\u0451\u043d \u0444\u043b\u0430\u0433 \u043f\u0430\u043c\u044f\u0442\u0438 4 \u0413\u0411"));
            else File.Delete(exe + ".noLAA");
        }
        for (int i = 0; i < Payload.GetLength(0); i++) {
            var data = Res(Payload[i, 0]);
            if (data == null) continue;
            string dstPath = Path.Combine(game, Payload[i, 1]);
            string parent = Path.GetDirectoryName(dstPath);
            if (!string.IsNullOrEmpty(parent)) Directory.CreateDirectory(parent);
            File.WriteAllBytes(dstPath, data);
            log(Payload[i, 1]);
        }
        var iconsZip = Res("vr_icons.zip");
        if (iconsZip != null) {
            string iconsRoot = Path.Combine(dstDir, "vr_icons");
            Directory.CreateDirectory(iconsRoot);
            int iconCount = 0;
            using (var ms = new MemoryStream(iconsZip))
            using (var za = new ZipArchive(ms, ZipArchiveMode.Read)) {
                foreach (var entry in za.Entries) {
                    if (string.IsNullOrEmpty(entry.Name)) continue;
                    string rel = entry.FullName.Replace('/', '\\').TrimStart('\\');
                    string outFile = Path.Combine(iconsRoot, rel);
                    string outDir = Path.GetDirectoryName(outFile);
                    if (!string.IsNullOrEmpty(outDir)) Directory.CreateDirectory(outDir);
                    using (var es = entry.Open())
                    using (var fs = File.Create(outFile))
                        es.CopyTo(fs);
                    iconCount++;
                }
            }
            log(TargetDirName + @"\vr_icons\ (" + iconCount + " icons)");
        }
        string ini = Path.Combine(dstDir, "tfocvr.ini");
        if (File.Exists(ini)) {
            if (resetSettings) {
                File.Copy(ini, ini + ".bak", true); File.Delete(ini);
                log(T("Settings reset (old ones: " + TargetDirName + @"\tfocvr.ini.bak)",
                      "\u041d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 \u0441\u0431\u0440\u043e\u0448\u0435\u043d\u044b (\u0441\u0442\u0430\u0440\u044b\u0435: " + TargetDirName + @"\tfocvr.ini.bak)"));
            } else {
                log(T("Your settings (tfocvr.ini) kept", "\u0412\u0430\u0448\u0438 \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 (tfocvr.ini) \u0441\u043e\u0445\u0440\u0430\u043d\u0435\u043d\u044b"));
            }
        }
#if MP_ONLY
        if (!File.Exists(ini)) {
            var mpIni = Res("tfocvr_mp.ini");
            if (mpIni != null) {
                File.WriteAllBytes(ini, mpIni);
                log(TargetDirName + @"\tfocvr.ini (Flatscreen Multiplayer defaults)");
            }
        }
#endif
        if (installCosmetic) {
            var cosmZip = Res("cosmetic_dlc.zip");
            if (cosmZip != null) {
                using (var ms = new MemoryStream(cosmZip))
                using (var za = new ZipArchive(ms, ZipArchiveMode.Read)) {
                    foreach (var entry in za.Entries) {
                        string rel = CosmeticRelForEntry(entry.Name);
                        if (rel == null) continue;
                        string dst = Path.Combine(game, rel);
                        string dstParent = Path.GetDirectoryName(dst);
                        if (!string.IsNullOrEmpty(dstParent)) Directory.CreateDirectory(dstParent);
                        string bak = dst + ".orig.bak";
                        if (File.Exists(dst) && !File.Exists(bak)) {
                            File.Copy(dst, bak, false);
                            log("backup -> " + rel + ".orig.bak");
                        }
                        using (var es = entry.Open())
                        using (var fs = File.Create(dst))
                            es.CopyTo(fs);
                        log(rel + " (All-DLC Unlocker)");
                    }
                }
            }
        }
        if (shortcut) {
            CreateShortcut(ShortcutPath(), exe, dstDir, ShortcutArgs, ShortcutDesc);
            log(T("Desktop shortcut created", "\u042f\u0440\u043b\u044b\u043a \u043d\u0430 \u0440\u0430\u0431\u043e\u0447\u0435\u043c \u0441\u0442\u043e\u043b\u0435 \u0441\u043e\u0437\u0434\u0430\u043d"));
        }
    }

    static void TryDeleteFile(string path, string game, Action<string> log)
    {
        if (!File.Exists(path)) return;
        File.Delete(path);
        log(T("deleted ", "\u0443\u0434\u0430\u043b\u0451\u043d ") + path.Substring(game.Length).TrimStart('\\'));
    }

    static void TryDeleteEmptyDir(string dir)
    {
        try { if (Directory.Exists(dir) && Directory.GetFileSystemEntries(dir).Length == 0) Directory.Delete(dir); } catch { }
    }

    public static void Uninstall(string game, Action<string> log)
    {
        string dstDir = Path.Combine(game, TargetDirName);
        foreach (var f in GameFileNames) TryDeleteFile(Path.Combine(dstDir, f), game, log);
        foreach (var f in RunFiles) TryDeleteFile(Path.Combine(dstDir, f), game, log);
        TryDeleteFile(Path.Combine(dstDir, @"steam_bridge\Steam_api.dll"), game, log);
        TryDeleteFile(Path.Combine(dstDir, @"steam_bridge\steam_bridge.log"), game, log);
        for (int i = 0; i < Payload.GetLength(0); i++) TryDeleteFile(Path.Combine(game, Payload[i, 1]), game, log);
        string iconsDir = Path.Combine(dstDir, "vr_icons");
        if (Directory.Exists(iconsDir)) {
            Directory.Delete(iconsDir, true);
            log(T("deleted ", "\u0443\u0434\u0430\u043b\u0451\u043d ") + TargetDirName + @"\vr_icons\");
        }
        TryDeleteEmptyDir(Path.Combine(dstDir, "steam_bridge"));
        TryDeleteEmptyDir(Path.Combine(dstDir, "menu_rooms"));
        TryDeleteEmptyDir(dstDir);
        string siblingDir = TargetDirName == "BinariesVR" ? "BinariesMP" : "BinariesVR";
        bool siblingInstalled = File.Exists(Path.Combine(game, siblingDir + @"\xinput1_3.dll"));
        if (!siblingInstalled) {
            foreach (var rel in CosmeticRelPaths) {
                string dst = Path.Combine(game, rel);
                string bak = dst + ".orig.bak";
                if (File.Exists(bak)) {
                    File.Copy(bak, dst, true);
                    File.Delete(bak);
                    log(T("restored ", "\u0432\u043e\u0441\u0441\u0442\u0430\u043d\u043e\u0432\u043b\u0435\u043d ") + rel);
                }
            }
        }
        if (File.Exists(ShortcutPath())) { File.Delete(ShortcutPath()); log(T("Desktop shortcut deleted", "\u042f\u0440\u043b\u044b\u043a \u0443\u0434\u0430\u043b\u0451\u043d")); }
    }

    static string ShortcutPath()
    {
        return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), ShortcutFileName);
    }

    static void CreateShortcut(string lnk, string target, string workDir, string arguments, string description)
    {
        var t = Type.GetTypeFromProgID("WScript.Shell");
        object sh = Activator.CreateInstance(t);
        object sc = t.InvokeMember("CreateShortcut", BindingFlags.InvokeMethod, null, sh, new object[] { lnk });
        var st = sc.GetType();
        st.InvokeMember("TargetPath", BindingFlags.SetProperty, null, sc, new object[] { target });
        if (!string.IsNullOrEmpty(arguments)) st.InvokeMember("Arguments", BindingFlags.SetProperty, null, sc, new object[] { arguments });
        st.InvokeMember("WorkingDirectory", BindingFlags.SetProperty, null, sc, new object[] { workDir });
        st.InvokeMember("Description", BindingFlags.SetProperty, null, sc, new object[] { description });
        st.InvokeMember("Save", BindingFlags.InvokeMethod, null, sc, null);
    }

    public static bool GameRunning()
    {
        try { return Process.GetProcessesByName("TFOC").Length > 0; } catch { return false; }
    }

    public static bool BridgeRunning()
    {
        try { return Process.GetProcessesByName("tfocvr_steam_bridge").Length > 0; } catch { return false; }
    }
}

class SetupForm : Form
{
    TextBox path = new TextBox(), logBox = new TextBox();
    CheckBox reset = new CheckBox(), shortcut = new CheckBox(), cosmetic = new CheckBox();
    Button install = new Button(), remove = new Button(), browse = new Button();

    static string T(string en, string ru) { return Setup.T(en, ru); }

    public SetupForm()
    {
#if MP_ONLY
        Text = T("TFOC VR Multiplayer Companion setup ", "\u0423\u0441\u0442\u0430\u043d\u043e\u0432\u043a\u0430 \u043c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440\u0430 TFOC (\u0434\u043b\u044f \u041f\u041a \u0431\u0435\u0437 VR) ") + Setup.Version;
        string headerText = "Transformers: Fall of Cybertron \u2014 " + T("Multiplayer Companion", "\u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440 (\u0431\u0435\u0437 VR)") + " " + Setup.Version;
        string infoText = T(
            "For NON-VR PC players: installs into BinariesMP without touching Binaries or BinariesVR.\n" +
            "Lets you join VR servers (Spacewar 480 / LAN, Boss Mode 1v4 Bruticus) via F9 and see VR players' live\n" +
            "head, hand, finger, and weapon movements in third person. No headset or OpenXR required; Steam required.",
            "\u0414\u043b\u044f \u0438\u0433\u0440\u043e\u043a\u043e\u0432 \u0411\u0415\u0417 VR-\u0448\u043b\u0435\u043c\u0430: \u0441\u0442\u0430\u0432\u0438\u0442\u0441\u044f \u0432 \u043e\u0442\u0434\u0435\u043b\u044c\u043d\u0443\u044e \u043f\u0430\u043f\u043a\u0443 BinariesMP (\u043d\u0435 \u0442\u0440\u043e\u0433\u0430\u044f Binaries \u0438 BinariesVR).\n" +
            "\u041f\u043e\u0437\u0432\u043e\u043b\u044f\u0435\u0442 \u0437\u0430\u0445\u043e\u0434\u0438\u0442\u044c \u043d\u0430 VR-\u0441\u0435\u0440\u0432\u0435\u0440\u044b (\u043a\u043b\u0430\u0432\u0438\u0448\u0430 F9, \u0411\u043e\u0441\u0441 1v4 \u0411\u0440\u0443\u0442\u0438\u043a\u0443\u0441) \u0438 \u0432\u0438\u0434\u0435\u0442\u044c \u0436\u0438\u0432\u044b\u0435 \u0434\u0432\u0438\u0436\u0435\u043d\u0438\u044f VR-\u0438\u0433\u0440\u043e\u043a\u043e\u0432.\n" +
            "VR-\u0448\u043b\u0435\u043c \u0438 OpenXR \u043d\u0435 \u043d\u0443\u0436\u043d\u044b; \u0442\u0440\u0435\u0431\u0443\u0435\u0442\u0441\u044f \u0437\u0430\u043f\u0443\u0449\u0435\u043d\u043d\u044b\u0439 Steam.");
        string resetText = T("Reset multiplayer settings to defaults (yours stay as tfocvr.ini.bak)",
            "\u0421\u0431\u0440\u043e\u0441\u0438\u0442\u044c \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 \u043c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440\u0430 (\u0432\u0430\u0448\u0438 \u043e\u0441\u0442\u0430\u043d\u0443\u0442\u0441\u044f \u043a\u0430\u043a tfocvr.ini.bak)");
        string shortcutText = T("Desktop shortcut \"Transformers FOC Multiplayer\"", "\u042f\u0440\u043b\u044b\u043a \u00abTransformers FOC Multiplayer\u00bb \u043d\u0430 \u0440\u0430\u0431\u043e\u0447\u0435\u043c \u0441\u0442\u043e\u043b\u0435");
        string removeText = T("Uninstall", "\u0423\u0434\u0430\u043b\u0438\u0442\u044c");
#else
        Text = T("TFOC VR mod setup ", "\u0423\u0441\u0442\u0430\u043d\u043e\u0432\u043a\u0430 VR-\u043c\u043e\u0434\u0430 TFOC ") + Setup.Version;
        string headerText = "Transformers: Fall of Cybertron \u2014 VR " + T("mod", "\u043c\u043e\u0434") + " " + Setup.Version;
        string infoText = T(
            "Installs full VR + Multiplayer + Boss Mode 1v4 into BinariesVR next to Binaries. Original game files stay\n" +
            "untouched. Requires a PC VR headset with an OpenXR runtime (SteamVR, Virtual Desktop, Meta Link...)\n" +
            "and the Steam version of the game.",
            "\u0421\u0442\u0430\u0432\u0438\u0442 VR-\u043c\u043e\u0434, 360\u00b0-\u043a\u043e\u043c\u043d\u0430\u0442\u044b \u0438 Steam-\u043c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440 \u0432 BinariesVR \u0440\u044f\u0434\u043e\u043c \u0441 Binaries. \u0424\u0430\u0439\u043b\u044b \u0438\u0433\u0440\u044b \u043d\u0435 \u043c\u0435\u043d\u044f\u044e\u0442\u0441\u044f:\n" +
            "\u043e\u0431\u044b\u0447\u043d\u0430\u044f \u0438\u0433\u0440\u0430 \u0437\u0430\u043f\u0443\u0441\u043a\u0430\u0435\u0442\u0441\u044f \u043a\u0430\u043a \u0440\u0430\u043d\u044c\u0448\u0435. \u041d\u0443\u0436\u0435\u043d \u041f\u041a VR-\u0448\u043b\u0435\u043c \u0441 OpenXR\n" +
            "(SteamVR, Virtual Desktop, Meta Link...) \u0438 \u0432\u0435\u0440\u0441\u0438\u044f \u0438\u0433\u0440\u044b \u0438\u0437 Steam.");
        string resetText = T("Reset VR settings to defaults (yours stay as tfocvr.ini.bak)",
            "\u0421\u0431\u0440\u043e\u0441\u0438\u0442\u044c \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 VR \u043a \u0441\u0442\u0430\u043d\u0434\u0430\u0440\u0442\u043d\u044b\u043c (\u0432\u0430\u0448\u0438 \u043e\u0441\u0442\u0430\u043d\u0443\u0442\u0441\u044f \u043a\u0430\u043a tfocvr.ini.bak)");
        string shortcutText = T("Desktop shortcut \"Transformers FOC VR\"", "\u042f\u0440\u043b\u044b\u043a \u00abTransformers FOC VR\u00bb \u043d\u0430 \u0440\u0430\u0431\u043e\u0447\u0435\u043c \u0441\u0442\u043e\u043b\u0435");
        string removeText = T("Uninstall mod", "\u0423\u0434\u0430\u043b\u0438\u0442\u044c \u043c\u043e\u0434");
#endif
        Font = new Font("Segoe UI", 9f);
        ClientSize = new Size(640, 468);
        FormBorderStyle = FormBorderStyle.FixedDialog; MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        try { Icon = Icon.ExtractAssociatedIcon(Application.ExecutablePath); } catch { }

        var title = new Label { Left = 12, Top = 10, Width = 616, Height = 24, Font = new Font("Segoe UI", 11f, FontStyle.Bold), Text = headerText };
        var info = new Label { Left = 12, Top = 38, Width = 616, Height = 52, Text = infoText };
        var pl = new Label { Left = 12, Top = 96, Width = 616, Text = T("Game folder (the one with Binaries\\TFOC.exe):", "\u041f\u0430\u043f\u043a\u0430 \u0438\u0433\u0440\u044b (\u0442\u0430, \u0433\u0434\u0435 Binaries\\TFOC.exe):") };
        path.SetBounds(12, 118, 520, 24);
        browse.SetBounds(538, 117, 90, 26); browse.Text = T("Browse...", "\u041e\u0431\u0437\u043e\u0440...");
        reset.SetBounds(12, 150, 616, 22); reset.Text = resetText;
        shortcut.SetBounds(12, 174, 616, 22); shortcut.Text = shortcutText;
        shortcut.Checked = true;
        cosmetic.SetBounds(12, 198, 616, 22);
        cosmetic.Text = T("Install All-DLC Unlocker (keeps MP progression; backs up originals)",
            "\u0423\u0441\u0442\u0430\u043d\u043e\u0432\u0438\u0442\u044c \u0440\u0430\u0437\u0431\u043b\u043e\u043a\u0438\u0440\u043e\u0432\u043a\u0443 \u0432\u0441\u0435\u0445 DLC (\u043f\u0440\u043e\u0433\u0440\u0435\u0441\u0441\u0438\u044f \u0441\u043e\u0445\u0440\u0430\u043d\u044f\u0435\u0442\u0441\u044f, \u0431\u044d\u043a\u0430\u043f \u043e\u0440\u0438\u0433\u0438\u043d\u0430\u043b\u043e\u0432)");
        cosmetic.Checked = true;
        install.SetBounds(12, 228, 150, 32); install.Text = T("Install", "\u0423\u0441\u0442\u0430\u043d\u043e\u0432\u0438\u0442\u044c");
        remove.SetBounds(170, 228, 150, 32); remove.Text = removeText;
        logBox.SetBounds(12, 270, 616, 186); logBox.Multiline = true; logBox.ReadOnly = true; logBox.ScrollBars = ScrollBars.Vertical;
        Controls.AddRange(new Control[] { title, info, pl, path, browse, reset, shortcut, cosmetic, install, remove, logBox });

        browse.Click += delegate {
            using (var d = new FolderBrowserDialog { Description = pl.Text, SelectedPath = path.Text })
                if (d.ShowDialog(this) == DialogResult.OK) { path.Text = d.SelectedPath; Refresh2(); }
        };
        path.TextChanged += delegate { Refresh2(); };
        install.Click += delegate { Run(true); };
        remove.Click += delegate { Run(false); };

        path.Text = Setup.FindGame();
        if (path.Text == "") Log(T("The game was not found automatically: choose its folder.", "\u0418\u0433\u0440\u0430 \u043d\u0435 \u043d\u0430\u0439\u0434\u0435\u043d\u0430 \u0430\u0432\u0442\u043e\u043c\u0430\u0442\u0438\u0447\u0435\u0441\u043a\u0438: \u0443\u043a\u0430\u0436\u0438\u0442\u0435 \u0435\u0451 \u043f\u0430\u043f\u043a\u0443."));
        Refresh2();
    }

    void Refresh2()
    {
        bool ok = Setup.IsGameDir(path.Text);
        install.Enabled = ok;
        remove.Enabled = ok && File.Exists(Path.Combine(path.Text, Setup.TargetDirName + @"\xinput1_3.dll"));
        reset.Enabled = ok && File.Exists(Path.Combine(path.Text, Setup.TargetDirName + @"\tfocvr.ini"));
        if (!reset.Enabled) reset.Checked = false;
    }

    void Log(string s) { logBox.AppendText(s + "\r\n"); }

    void Run(bool doInstall)
    {
        string game = Path.GetFullPath(path.Text.Trim());
        if (Setup.GameRunning() || Setup.BridgeRunning()) {
            MessageBox.Show(this, T("Close the game (and Steam bridge) first.", "\u0421\u043d\u0430\u0447\u0430\u043b\u0430 \u0437\u0430\u043a\u0440\u043e\u0439\u0442\u0435 \u0438\u0433\u0440\u0443 \u0438 Steam-\u043c\u043e\u0441\u0442."), Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return;
        }
        if (doInstall) {
            string md5 = "";
            try { md5 = Setup.Md5(Path.Combine(game, @"Binaries\TFOC.exe")); } catch { }
            if (md5 != Setup.KnownExeMd5 && !Setup.KeepTargetExe(game) &&
                MessageBox.Show(this, T("Binaries\\TFOC.exe is not the Steam exe the mod was made for (another mod may have changed it;\n" +
                    "Steam's \"Verify integrity of game files\" restores it). Install anyway?",
                    "Binaries\\TFOC.exe \u2014 \u043d\u0435 \u0442\u043e\u0442 exe \u0438\u0437 Steam, \u043f\u043e\u0434 \u043a\u043e\u0442\u043e\u0440\u044b\u0439 \u0441\u0434\u0435\u043b\u0430\u043d \u043c\u043e\u0434.\n\u0412\u0441\u0451 \u0440\u0430\u0432\u043d\u043e \u0443\u0441\u0442\u0430\u043d\u043e\u0432\u0438\u0442\u044c?"),
                    Text, MessageBoxButtons.YesNo, MessageBoxIcon.Warning) != DialogResult.Yes) return;
        } else if (MessageBox.Show(this, T("Remove files from " + Setup.TargetDirName + " and its launchers/instructions?\nThe game itself stays.",
                    "\u0423\u0434\u0430\u043b\u0438\u0442\u044c \u0444\u0430\u0439\u043b\u044b \u0438\u0437 " + Setup.TargetDirName + ", \u0431\u0430\u0442\u043d\u0438\u043a\u0438 \u0438 \u0438\u043d\u0441\u0442\u0440\u0443\u043a\u0446\u0438\u0438?\n\u0421\u0430\u043c\u0430 \u0438\u0433\u0440\u0430 \u043e\u0441\u0442\u0430\u043d\u0435\u0442\u0441\u044f."),
                    Text, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;

        logBox.Clear();
        Cursor = Cursors.WaitCursor;
        try {
            if (doInstall) {
                Setup.Install(game, reset.Checked, shortcut.Checked, cosmetic.Checked, Log);
                Log("");
#if MP_ONLY
                Log(T("Done. Keep Steam open and start \"Launch Multiplayer.bat\" (or Desktop shortcut).",
                      "\u0413\u043e\u0442\u043e\u0432\u043e. \u0417\u0430\u043f\u0443\u0441\u0442\u0438\u0442\u0435 Steam \u0438 \u043e\u0442\u043a\u0440\u043e\u0439\u0442\u0435 \u00ab\u0417\u0430\u043f\u0443\u0441\u043a \u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440\u0430.bat\u00bb (\u0438\u043b\u0438 \u044f\u0440\u043b\u044b\u043a)."));
                Log(T("Press F9 in the menu or in-game to open the Server Browser & Host panel.",
                      "\u041d\u0430\u0436\u043c\u0438\u0442\u0435 F9 \u0432 \u043c\u0435\u043d\u044e \u0438\u043b\u0438 \u0438\u0433\u0440\u0435 \u0434\u043b\u044f \u043f\u043e\u0438\u0441\u043a\u0430/\u0441\u043e\u0437\u0434\u0430\u043d\u0438\u044f VR-\u0441\u0435\u0440\u0432\u0435\u0440\u0430."));
#else
                Log(T("Done. Start Steam and your OpenXR runtime (SteamVR / Virtual Desktop / Link), then \"Launch VR.bat\"",
                      "\u0413\u043e\u0442\u043e\u0432\u043e. \u0417\u0430\u043f\u0443\u0441\u0442\u0438\u0442\u0435 Steam \u0438 OpenXR (SteamVR / Virtual Desktop / Link), \u0437\u0430\u0442\u0435\u043c \u00ab\u0417\u0430\u043f\u0443\u0441\u043a VR.bat\u00bb"));
                Log(T("or the desktop shortcut. Controls: \"VR controls.png\" and the instructions in the game folder.",
                      "\u0438\u043b\u0438 \u044f\u0440\u043b\u044b\u043a. \u0423\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435: \u00abVR \u0443\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435.png\u00bb \u0438 \u0438\u043d\u0441\u0442\u0440\u0443\u043a\u0446\u0438\u044f \u0432 \u043f\u0430\u043f\u043a\u0435 \u0438\u0433\u0440\u044b."));
#endif
            } else {
                Setup.Uninstall(game, Log);
                Log(T("Removed cleanly.", "\u0423\u0434\u0430\u043b\u0435\u043d\u043e."));
            }
        } catch (UnauthorizedAccessException) {
            Log(T("No permission to write to the game folder.", "\u041d\u0435\u0442 \u043f\u0440\u0430\u0432 \u043d\u0430 \u0437\u0430\u043f\u0438\u0441\u044c \u0432 \u043f\u0430\u043f\u043a\u0443 \u0438\u0433\u0440\u044b."));
            if (MessageBox.Show(this, T("No permission to write to the game folder. Restart the setup as administrator?",
                    "\u041d\u0435\u0442 \u043f\u0440\u0430\u0432 \u043d\u0430 \u0437\u0430\u043f\u0438\u0441\u044c \u0432 \u043f\u0430\u043f\u043a\u0443 \u0438\u0433\u0440\u044b. \u041f\u0435\u0440\u0435\u0437\u0430\u043f\u0443\u0441\u0442\u0438\u0442\u044c \u0443\u0441\u0442\u0430\u043d\u043e\u0432\u043a\u0443 \u043e\u0442 \u0438\u043c\u0435\u043d\u0438 \u0430\u0434\u043c\u0438\u043d\u0438\u0441\u0442\u0440\u0430\u0442\u043e\u0440\u0430?"),
                    Text, MessageBoxButtons.YesNo, MessageBoxIcon.Warning) == DialogResult.Yes) {
                try { Process.Start(new ProcessStartInfo(Application.ExecutablePath) { Verb = "runas", UseShellExecute = true }); Close(); } catch { }
            }
        } catch (Exception e) {
            Log(T("ERROR: ", "\u041e\u0428\u0418\u0411\u041a\u0410: ") + e.Message);
        } finally {
            Cursor = Cursors.Default;
            Refresh2();
        }
    }
}
