// Explorer add-on installer: registers ZrawIcon.dll (an embedded resource of this exe) for the
// current user.
using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using Microsoft.Win32;

// Per-user Explorer icon, thumbnail and preview handlers (ZrawIcon.dll, embedded in this exe). No
// admin needed: everything lives under HKCU and %LOCALAPPDATA%\ZrawTagger. The DLL file name carries
// a content hash, so a newer build never has to overwrite a copy Explorer still has loaded.
static class IconHandler
{
    // The CLSIDs are also in ZrawIcon.cpp. Each handler is (class, registry slot, name). Icons work from
    // SystemFileAssociations, but Windows only looks for thumbnail and preview handlers on the extension key.
    static readonly string[,] Handlers =
    {
        { "{CDB31174-80BF-4A2F-9BCB-BA05B0F22683}", @"Software\Classes\SystemFileAssociations\.mov\ShellEx\IconHandler", "ZRAW Studio icon handler" },
        { "{D2B1645E-FE53-419C-A57A-CB81336F8A26}", @"Software\Classes\.mov\ShellEx\{e357fccd-a995-4576-b01f-234630154e96}", "ZRAW Studio thumbnail handler" },
        { "{0C3C2943-9325-417B-BB2A-C8500E5E0DA3}", @"Software\Classes\.mov\ShellEx\{8895b1c6-b41f-4c1c-a562-0d564250836f}", "ZRAW Studio preview handler" },
        // HEVC ZRAW clips from E2 firmware 1.0.9 are named .ZRAW
        { "{CDB31174-80BF-4A2F-9BCB-BA05B0F22683}", @"Software\Classes\SystemFileAssociations\.zraw\ShellEx\IconHandler", "ZRAW Studio icon handler" },
        { "{D2B1645E-FE53-419C-A57A-CB81336F8A26}", @"Software\Classes\.zraw\ShellEx\{e357fccd-a995-4576-b01f-234630154e96}", "ZRAW Studio thumbnail handler" },
        { "{0C3C2943-9325-417B-BB2A-C8500E5E0DA3}", @"Software\Classes\.zraw\ShellEx\{8895b1c6-b41f-4c1c-a562-0d564250836f}", "ZRAW Studio preview handler" },
        // CinemaDNG frames. Optional: another program's .dng handler is left alone, and the other .dng files go to Windows' own decoder
        { "{D2B1645E-FE53-419C-A57A-CB81336F8A26}", @"Software\Classes\.dng\ShellEx\{e357fccd-a995-4576-b01f-234630154e96}", "ZRAW Studio thumbnail handler" },
        // R3D NE and REDCODE. Optional too, but it takes the place of RED's own handler, which can't read these clips.
        // ZrawIcon.dll passes the .R3D files it doesn't decode to RED's, and Uninstall puts RED's back
        { "{D2B1645E-FE53-419C-A57A-CB81336F8A26}", @"Software\Classes\.r3d\ShellEx\{e357fccd-a995-4576-b01f-234630154e96}", "ZRAW Studio thumbnail handler" },
    };
    const int Preview = 2, Dng = 6, R3d = 7;
    const string RedHandler = "{64FA2597-5059-4BE8-BD4A-3D583E44C629}";   // REDCINE-X PRO's R3DThumbnailProvider.dll, also in ZrawIcon.cpp
    const string PrevHostAppId = "{6d2b5079-2f0b-48dd-ab7f-97cec514d30b}";   // Windows' prevhost.exe surrogate
    const string PreviewList = @"Software\Microsoft\Windows\CurrentVersion\PreviewHandlers";
    const string OldThumbSlot = @"Software\Classes\SystemFileAssociations\.mov\ShellEx\{e357fccd-a995-4576-b01f-234630154e96}"; // the thumbnail slot older builds used
    static readonly string Dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "ZrawTagger");

    [DllImport("shell32.dll")] static extern void SHChangeNotify(int eventId, uint flags, IntPtr a, IntPtr b);
    static void Refresh() { SHChangeNotify(0x08000000, 0x1000, IntPtr.Zero, IntPtr.Zero); } // SHCNE_ASSOCCHANGED, SHCNF_FLUSH

    static string Slot(int i)
    {
        using (var k = Registry.CurrentUser.OpenSubKey(Handlers[i, 1])) return k == null ? null : k.GetValue("") as string;
    }
    static bool Optional(int i) { return i == Dng || i == R3d; }
    // Another program's handler, which stays. RED's doesn't count: ours stands in front of it
    static bool Taken(int i) { return !string.IsNullOrEmpty(Slot(i)) && !Ours(i) && !(i == R3d && RedHandler.Equals(Slot(i), StringComparison.OrdinalIgnoreCase)); }
    static bool Ours(int i) { return Handlers[i, 0].Equals(Slot(i), StringComparison.OrdinalIgnoreCase); }

    // Windows' thumbnail and preview hosts keep the DLL they loaded first until they exit, so a new build (or a removal)
    // would not take effect until sign-out. They are surrogates Windows starts again on demand; Explorer is left alone.
    static void RestartHosts()
    {
        foreach (var name in new[] { "dllhost", "prevhost" })
            foreach (var p in Process.GetProcessesByName(name))
                try { if (p.Modules.Cast<ProcessModule>().Any(m => m.FileName.StartsWith(Dir + @"\", StringComparison.OrdinalIgnoreCase))) { p.Kill(); p.WaitForExit(2000); } }   // gone before Cleanup deletes the old DLL
                catch { }   // another user's or an elevated host: not ours to stop
                finally { p.Dispose(); }
    }

    static void RemoveOldThumbSlot()
    {
        bool ours;
        using (var k = Registry.CurrentUser.OpenSubKey(OldThumbSlot)) ours = k != null && Handlers[1, 0].Equals(k.GetValue("") as string, StringComparison.OrdinalIgnoreCase);
        if (ours) Registry.CurrentUser.DeleteSubKeyTree(OldThumbSlot, false);
    }

    public static bool Installed { get { for (int i = 0; i < Handlers.GetLength(0); i++) if (!Optional(i) && !Ours(i)) return false; return true; } }

    // This exe's add-on and where it goes
    static string Embedded(out byte[] dll)
    {
        using (var rs = typeof(IconHandler).Assembly.GetManifestResourceStream("ZrawIcon.dll"))
        using (var ms = new MemoryStream()) { rs.CopyTo(ms); dll = ms.ToArray(); }
        using (var sha = SHA1.Create()) return Path.Combine(Dir, "ZrawIcon-" + BitConverter.ToString(sha.ComputeHash(dll), 0, 4).Replace("-", "") + ".dll");
    }

    // Installed, but by another build of ZRAW Studio
    public static bool Outdated
    {
        get
        {
            if (!Installed) return false;
            byte[] dll;
            using (var k = Registry.CurrentUser.OpenSubKey(@"Software\Classes\CLSID\" + Handlers[1, 0] + @"\InprocServer32"))
                return k == null || !Embedded(out dll).Equals(k.GetValue("") as string, StringComparison.OrdinalIgnoreCase);
        }
    }

    // update: replacing an older build, so only one line goes to the log
    public static void Install(Action<string> log, bool update = false)
    {
        for (int i = 0; i < Handlers.GetLength(0); i++)
            if (!Optional(i) && Taken(i)) { log(L.F("ERROR: another handler ({0}) is already registered at HKCU\\{1}. ZRAW Studio does not replace it, so the thumbnail engine was not installed.", Slot(i), Handlers[i, 1])); return; }
        byte[] dll;
        string path = Embedded(out dll);
        Directory.CreateDirectory(Dir);
        if (!File.Exists(path)) File.WriteAllBytes(path, dll);
        for (int i = 0; i < Handlers.GetLength(0); i++)
        {
            if (Optional(i) && Taken(i)) continue;
            string cls = @"Software\Classes\CLSID\" + Handlers[i, 0];
            using (var k = Registry.CurrentUser.CreateSubKey(cls))
            {
                k.SetValue("", Handlers[i, 2]);
                if (i == Preview) { k.SetValue("AppID", PrevHostAppId); k.SetValue("DisplayName", Handlers[i, 2]); }
            }
            using (var k = Registry.CurrentUser.CreateSubKey(cls + @"\InprocServer32")) { k.SetValue("", path); k.SetValue("ThreadingModel", "Apartment"); }
            using (var k = Registry.CurrentUser.CreateSubKey(Handlers[i, 1])) k.SetValue("", Handlers[i, 0]);
        }
        if (Ours(R3d)) SetOverlay();
        using (var k = Registry.CurrentUser.CreateSubKey(PreviewList)) k.SetValue(Handlers[Preview, 0], Handlers[Preview, 2]);
        RemoveOldThumbSlot();
        RestartHosts();
        Cleanup(path, log);
        Refresh();
        if (update) { log(L.T("Updated the thumbnail engine to this version.")); return; }
        log(L.F("Installed: Explorer shows ZRAW, CineForm RAW, CinemaDNG, R3D NE and REDCODE with a thumbnail (ProRes clips use their proxy), and ZRAW clips with their own icon ({0})", path));
        log(L.T("If a window still shows old icons, press F5 in it or restart Explorer."));
    }

    public static void Uninstall(Action<string> log)
    {
        for (int i = 0; i < Handlers.GetLength(0); i++)
        {
            if (Ours(i))
            {
                Registry.CurrentUser.DeleteSubKeyTree(Handlers[i, 1], false);
                if (i == R3d) { RestoreRed(); RemoveOverlay(); }
            }
            Registry.CurrentUser.DeleteSubKeyTree(@"Software\Classes\CLSID\" + Handlers[i, 0], false);
        }
        using (var k = Registry.CurrentUser.OpenSubKey(PreviewList, true)) if (k != null) k.DeleteValue(Handlers[Preview, 0], false);
        RemoveOldThumbSlot();
        RestartHosts();
        Refresh();
        Cleanup(null, log);
        log(L.T("Removed: .MOV files show their normal icon, thumbnail and preview again."));
    }

    // RED's handler back on .r3d, when REDCINE-X PRO is still installed
    static void RestoreRed()
    {
        using (var red = Registry.ClassesRoot.OpenSubKey(@"CLSID\" + RedHandler + @"\InprocServer32")) if (red == null) return;
        using (var k = Registry.CurrentUser.CreateSubKey(Handlers[R3d, 1])) k.SetValue("", RedHandler);
    }

    // The small icon on the corner of a thumbnail is the default program's. REDCINE-X PRO opens .R3D with RED Launcher.exe,
    // which has none, so Windows draws a blank program there; the icon RED gives the file type goes there instead
    const string OverlayKey = @"Software\Classes\SystemFileAssociations\.r3d";
    static string RedIcon()
    {
        using (var k = Registry.ClassesRoot.OpenSubKey(@"R3DVideo\DefaultIcon")) { var s = k == null ? null : k.GetValue("") as string; return s == null ? null : s.Replace("\"", ""); }
    }
    static void SetOverlay()
    {
        string icon = RedIcon();
        if (string.IsNullOrEmpty(icon)) return;   // no REDCINE-X PRO: the default program's icon is right
        using (var k = Registry.CurrentUser.CreateSubKey(OverlayKey)) if (k.GetValue("TypeOverlay") == null) k.SetValue("TypeOverlay", icon);
    }
    static void RemoveOverlay()
    {
        bool empty;
        using (var k = Registry.CurrentUser.OpenSubKey(OverlayKey, true))
        {
            if (k == null) return;
            string icon = RedIcon(), now = k.GetValue("TypeOverlay") as string;
            if (now != null && (icon == null || now == icon)) k.DeleteValue("TypeOverlay");
            empty = k.ValueCount == 0 && k.SubKeyCount == 0;
        }
        if (empty) Registry.CurrentUser.DeleteSubKey(OverlayKey, false);
    }

    static void Cleanup(string keep, Action<string> log)
    {
        if (!Directory.Exists(Dir)) return;
        foreach (var f in Directory.GetFiles(Dir, "ZrawIcon-*.dll"))
        {
            if (f.Equals(keep, StringComparison.OrdinalIgnoreCase)) continue;
            try { File.Delete(f); }
            catch { log(L.F("Explorer is still using the old {0}. ZRAW Studio deletes it the next time you install or remove the thumbnail engine.", Path.GetFileName(f))); }
        }
    }
}
