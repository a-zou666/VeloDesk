using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Management;
using System.Net;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;
using System.Windows.Forms;

// The launcher owns the application lifetime; the browser is only a view.
internal sealed class TrayApplication : ApplicationContext
{
    readonly string root, client;
    readonly bool trayOnly;
    readonly Process backend;
    readonly NotifyIcon tray;
    readonly Icon icon;
    readonly Control dispatcher = new Control();
    readonly System.Windows.Forms.Timer timer = new System.Windows.Forms.Timer();
    readonly RegisteredWaitHandle wakeRegistration;
    readonly DateTime started = DateTime.UtcNow;
    internal readonly ToolStripMenuItem StatusItem = new ToolStripMenuItem("正在启动…");
    internal readonly ToolStripMenuItem OpenItem = new ToolStripMenuItem("打开主界面");
    internal readonly ToolStripMenuItem StopItem = new ToolStripMenuItem("停止远程协助");
    internal readonly ToolStripMenuItem ExitItem = new ToolStripMenuItem("退出 RDPPlus");
    bool polling, busy, exiting, finished, ready, shown, openPending, remotelyControlled;
    internal Func<bool> ConfirmRemoteExit = () => MessageBox.Show("有人正在远程控制这台电脑。退出会立即断开，确定退出 RDPPlus？", "退出 RDPPlus", MessageBoxButtons.YesNo, MessageBoxIcon.Question) == DialogResult.Yes;
    internal bool Ready { get { return ready; } }
    internal bool Finished { get { return finished; } }
    internal int BackendId { get { return backend.Id; } }

    internal static string InstanceName(string root)
    {
        using (var hash = SHA256.Create())
            return "Local\\RDPPlus-Tray-" + BitConverter.ToString(hash.ComputeHash(Encoding.UTF8.GetBytes(
                Path.GetFullPath(root).TrimEnd('\\', '/').ToUpperInvariant()))).Replace("-", "");
    }
    internal static void Run(string root, bool trayOnly = false)
    {
        string name = InstanceName(root);
        // Create the wake event before publishing the singleton so a second launch cannot miss it.
        using (var wake = new EventWaitHandle(false, EventResetMode.AutoReset, name + "-Open"))
        using (var singleton = new Mutex(false, name)) {
            bool owned;
            try { owned = singleton.WaitOne(0); } catch (AbandonedMutexException) { owned = true; }
            if (!owned) { if (!trayOnly) wake.Set(); return; }
            try { using (var context = new TrayApplication(root, wake, true, trayOnly)) Application.Run(context); }
            finally { singleton.ReleaseMutex(); }
        }
    }

    internal TrayApplication(string packageRoot, EventWaitHandle wake, bool visible, bool trayOnly = false)
    {
        this.trayOnly = trayOnly;
        root = Path.GetFullPath(packageRoot);
        client = ClientDirectory(root);
        // An invisible window supplies an STA dispatcher without putting an empty form on the taskbar.
        IntPtr ignored = dispatcher.Handle;
        icon = CreateIcon();
        var menu = new ContextMenuStrip();
        StatusItem.Enabled = false;
        menu.Items.AddRange(new ToolStripItem[] { StatusItem, new ToolStripSeparator(), OpenItem, StopItem, new ToolStripSeparator(), ExitItem });
        tray = new NotifyIcon { Icon = icon, Text = "RDPPlus · 正在启动", ContextMenuStrip = menu, Visible = visible };
        OpenItem.Enabled = StopItem.Enabled = false;
        OpenItem.Click += delegate { OpenWindow(); };
        StopItem.Click += delegate { StopSharing(); };
        ExitItem.Click += delegate { Shutdown(); };
        tray.MouseClick += delegate(object sender, MouseEventArgs e) { HandleTrayClick(e.Button); };
        wakeRegistration = ThreadPool.RegisterWaitForSingleObject(wake, delegate {
            // Older desktop bridges signal Open as soon as they publish window.json.
            Post(delegate { if (!trayOnly || ready) OpenWindow(); });
        }, null, Timeout.Infinite, false);
        string arguments = "--desktop --session-dir \"" + client + "\"";
        string config = Path.Combine(root, "public-server.json");
        if (File.Exists(config)) arguments += " --public-config \"" + config + "\"";
        var info = new ProcessStartInfo(Path.Combine(root, "rdpplus-signal.exe"), arguments) {
            WorkingDirectory = root, UseShellExecute = false, CreateNoWindow = true, RedirectStandardError = true
        };
        info.EnvironmentVariables["RDPPLUS_DESKTOP_TRAY"] = "1";
        info.EnvironmentVariables["RDPPLUS_TRAY_ONLY"] = trayOnly ? "1" : "0";
        info.EnvironmentVariables["RDPPLUS_DESKTOP_PARENT"] = Process.GetCurrentProcess().Id.ToString();
        try {
            backend = Process.Start(info);
            // Drain stderr without exposing private loopback URLs or accumulating unbounded logs.
            backend.ErrorDataReceived += delegate { };
            backend.BeginErrorReadLine();
        } catch { Dispose(); throw; }
        timer.Interval = 500;
        timer.Tick += delegate { Poll(); };
        timer.Start();
    }

    internal void HandleTrayClick(MouseButtons button) { if (button == MouseButtons.Left) OpenWindow(); }

    // An installed copy sits in Program Files, which only administrators may change, because the
    // SYSTEM helper runs its host. Per-user state then lives in LocalAppData; portable copies keep it beside them.
    internal static string ClientDirectory(string root)
    {
        string programs = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles).TrimEnd('\\') + "\\";
        if (!Path.GetFullPath(root).StartsWith(programs, StringComparison.OrdinalIgnoreCase)) return Path.Combine(root, "client");
        string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        string client = Path.Combine(local, "RDPPlus", "client");
        // Keep the sign-in and server settings of the earlier per-user install.
        string old = Path.Combine(local, "Programs", "RDPPlus", "client");
        if (!Directory.Exists(client) && Directory.Exists(old)) {
            Directory.CreateDirectory(client);
            foreach (string name in new[] { "profile.dat", "server.json" })
                if (File.Exists(Path.Combine(old, name))) File.Copy(Path.Combine(old, name), Path.Combine(client, name));
        }
        return client;
    }
    void Post(Action action)
    {
        try { if (!dispatcher.IsDisposed && dispatcher.IsHandleCreated) dispatcher.BeginInvoke(action); }
        catch (InvalidOperationException) { }
    }
    internal static Uri ValidateAddress(string value)
    {
        Uri uri;
        if (!Uri.TryCreate(value, UriKind.Absolute, out uri) || uri.Scheme != "http" || uri.Host != "127.0.0.1" ||
            uri.Port <= 0 || uri.UserInfo != "" || uri.Query != "" || uri.AbsolutePath != "/" ||
            !Regex.IsMatch(uri.Fragment, @"^#[A-Za-z0-9_-]{43}$"))
            throw new InvalidDataException("客户端状态无效，请重新打开 RDPPlus。");
        return uri;
    }
    Dictionary<string, object> Call(string action)
    {
        var json = new JavaScriptSerializer();
        var window = json.Deserialize<Dictionary<string, string>>(File.ReadAllText(Path.Combine(client, "window.json")));
        var uri = ValidateAddress(window["url"]);
        string origin = uri.GetLeftPart(UriPartial.Authority);
        var request = (HttpWebRequest)WebRequest.Create(origin + "/api");
        request.Proxy = null;
        request.Method = "POST";
        request.Timeout = request.ReadWriteTimeout = 55000;
        request.AllowAutoRedirect = false;
        request.Headers["Origin"] = origin;
        request.Headers["Authorization"] = "Bearer " + uri.Fragment.Substring(1);
        request.ContentType = "application/json";
        byte[] body = Encoding.UTF8.GetBytes(json.Serialize(new { action = action }));
        request.ContentLength = body.Length;
        using (var stream = request.GetRequestStream()) stream.Write(body, 0, body.Length);
        using (var response = request.GetResponse())
        using (var reader = new StreamReader(response.GetResponseStream()))
            return json.Deserialize<Dictionary<string, object>>(reader.ReadToEnd());
    }
    void SetStatus(string text)
    {
        StatusItem.Text = text;
        tray.Text = "RDPPlus · " + text;
    }
    async void Poll()
    {
        if (finished) return;
        if (backend.HasExited) { Finish(); return; }
        if (polling || busy || exiting) return;
        polling = true;
        try {
            var status = await Task.Run(() => Call("tray-status"));
            if (finished || exiting || busy) return;
            ready = true;
            if (status.ContainsKey("exiting") && (bool)status["exiting"]) {
                exiting = true; OpenItem.Enabled = StopItem.Enabled = ExitItem.Enabled = false;
                SetStatus("正在退出…"); return;
            }
            string phase = (string)status["phase"];
            remotelyControlled = phase == "connected";
            SetStatus(phase == "connected" ? "正在被远程控制" : phase == "sharing" ? "共享中 · 等待连接" : "后台运行 · 未共享");
            OpenItem.Enabled = true;
            StopItem.Enabled = phase != "idle";
            if (openPending) { openPending = false; OpenWindow(); }
            if (!shown) {
                shown = true;
                if (tray.Visible && !trayOnly) tray.ShowBalloonTip(4000, "RDPPlus 已在托盘运行", "关闭窗口后继续运行；右键此图标可停止远程协助或退出。", ToolTipIcon.Info);
            }
        } catch {
            if (!finished && !exiting && DateTime.UtcNow - started > TimeSpan.FromSeconds(15))
                SetStatus("服务响应中，请稍候");
        } finally { polling = false; }
    }
    async void OpenWindow()
    {
        if (finished || exiting) return;
        if (busy || !ready) { openPending = true; return; }
        busy = true; OpenItem.Enabled = false;
        try {
            if (!ActivateAppWindow(Path.Combine(client, "browser")))
                await Task.Run(() => Call("open-window"));
        }
        catch { Notify("暂时无法打开主界面，请稍后重试。"); }
        finally { busy = false; if (!finished && !exiting) OpenItem.Enabled = true; }
    }
    async void StopSharing()
    {
        if (finished || exiting || busy) return;
        busy = true; StopItem.Enabled = false; SetStatus("正在停止远程协助…");
        try { await Task.Run(() => Call("stop")); }
        catch { Notify("正在等待共享停止，请稍后重试。"); }
        finally { busy = false; }
        Poll();
    }
    async void Shutdown()
    {
        if (finished || exiting) return;
        if (remotelyControlled && !ConfirmRemoteExit()) return;
        exiting = true;
        OpenItem.Enabled = StopItem.Enabled = ExitItem.Enabled = false;
        SetStatus("正在退出…");
        try {
            await Task.Run(() => {
                for (int attempt = 0; ; attempt++) {
                    try { Call("shutdown"); return; }
                    catch (IOException) { if (attempt >= 20) throw; Thread.Sleep(100); }
                }
            });
            bool stopped = await Task.Run(() => backend.WaitForExit(45000));
            if (stopped) { Finish(); return; }
        } catch { if (finished) return; if (backend.HasExited) { Finish(); return; } }
        if (finished) return;
        exiting = false; ExitItem.Enabled = true;
        SetStatus("退出尚未完成，请重试");
        Notify("后台仍在运行，请再次点击“退出 RDPPlus”。");
    }
    void Notify(string text) { if (!finished && tray.Visible) tray.ShowBalloonTip(5000, "RDPPlus", text, ToolTipIcon.Warning); }
    void Finish()
    {
        if (finished) return;
        finished = true; timer.Stop(); tray.Visible = false;
        // Closing only our dedicated profile avoids touching the user's ordinary browser.
        CloseAppWindows(Path.Combine(client, "browser"));
        if (backend.ExitCode != 0 && !exiting && trayOnly) Environment.ExitCode = backend.ExitCode;
        if (backend.ExitCode != 0 && !exiting && !trayOnly && tray.ContextMenuStrip != null)
            MessageBox.Show("RDPPlus 后台已退出，请重新打开应用。", "RDPPlus", MessageBoxButtons.OK, MessageBoxIcon.Warning);
        ExitThread();
    }
    protected override void Dispose(bool disposing)
    {
        if (disposing) {
            if (wakeRegistration != null) wakeRegistration.Unregister(null);
            timer.Dispose();
            if (tray != null) { tray.Visible = false; var menu = tray.ContextMenuStrip; tray.Dispose(); if (menu != null) menu.Dispose(); }
            if (icon != null) icon.Dispose();
            dispatcher.Dispose();
            // Parent death is watched by Go so it can release native input before exiting.
            if (backend != null) backend.Dispose();
        }
        base.Dispose(disposing);
    }
    static Icon CreateIcon()
    {
        using (var stream = typeof(TrayApplication).Assembly.GetManifestResourceStream("RDPPlus.ico")) {
            if (stream == null) throw new InvalidDataException("缺少 RDPPlus 图标资源");
            using (var source = new Icon(stream, SystemInformation.SmallIconSize)) return (Icon)source.Clone();
        }
    }
    internal static bool UsesProfile(string commandLine, string profile)
    {
        int count;
        IntPtr argv = CommandLineToArgvW(commandLine ?? "", out count);
        if (argv == IntPtr.Zero) return false;
        try {
            for (int i = 1; i < count; i++) {
                string arg = Marshal.PtrToStringUni(Marshal.ReadIntPtr(argv, i * IntPtr.Size));
                string value = null;
                if (arg.StartsWith("--user-data-dir=", StringComparison.Ordinal)) value = arg.Substring(16);
                else if (arg == "--user-data-dir" && i + 1 < count) value = Marshal.PtrToStringUni(Marshal.ReadIntPtr(argv, ++i * IntPtr.Size));
                if (value != null) return string.Equals(Path.GetFullPath(value).TrimEnd('\\', '/'), Path.GetFullPath(profile).TrimEnd('\\', '/'), StringComparison.OrdinalIgnoreCase);
            }
        } catch (ArgumentException) { } catch (NotSupportedException) { }
        finally { LocalFree(argv); }
        return false;
    }
    static void CloseAppWindows(string profile)
    {
        foreach (IntPtr window in AppWindows(profile)) PostMessage(window, 0x0010, IntPtr.Zero, IntPtr.Zero);
    }
    static bool ActivateAppWindow(string profile)
    {
        foreach (IntPtr window in AppWindows(profile)) if (IsWindowVisible(window) && IsAppView(window)) {
            if (IsIconic(window)) ShowWindow(window, 9);
            SetForegroundWindow(window); return true;
        }
        return false;
    }
    static bool IsAppView(IntPtr window)
    {
        var title = new StringBuilder(256);
        GetWindowText(window, title, title.Capacity);
        return title.ToString().IndexOf("RDPPlus", StringComparison.OrdinalIgnoreCase) >= 0;
    }
    static List<IntPtr> AppWindows(string profile)
    {
        var windows = new List<IntPtr>();
        try {
            var pids = new HashSet<uint>();
            int session = Process.GetCurrentProcess().SessionId;
            using (var search = new ManagementObjectSearcher("SELECT ProcessId, CommandLine FROM Win32_Process WHERE SessionId=" + session + " AND (Name='msedge.exe' OR Name='chrome.exe')"))
            using (var result = search.Get())
                foreach (ManagementObject process in result) using (process)
                    if (UsesProfile((string)process["CommandLine"], profile)) pids.Add((uint)process["ProcessId"]);
            EnumWindows(delegate(IntPtr window, IntPtr unused) {
                uint processId; GetWindowThreadProcessId(window, out processId);
                if (pids.Contains(processId)) windows.Add(window);
                return true;
            }, IntPtr.Zero);
        } catch (ManagementException) { } catch (UnauthorizedAccessException) { }
        return windows;
    }
    delegate bool EnumWindowProc(IntPtr window, IntPtr parameter);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumWindowProc callback, IntPtr parameter);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);
    [DllImport("user32.dll")] static extern bool PostMessage(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll")] static extern bool DestroyIcon(IntPtr handle);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] static extern bool IsIconic(IntPtr window);
    [DllImport("user32.dll")] static extern bool ShowWindow(IntPtr window, int command);
    [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr window);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowText(IntPtr window, StringBuilder text, int capacity);
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)] static extern IntPtr CommandLineToArgvW(string commandLine, out int count);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr pointer);
}
