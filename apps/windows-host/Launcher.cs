using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Threading;
using System.Net;
using System.Windows.Forms;

[assembly: System.Reflection.AssemblyTitle("RDPPlus")]

internal static class Program
{
    [STAThread]
    static void Main(string[] args)
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        bool trayOnly = args.Contains("--tray-only");
        if (!trayOnly && args.Contains("--legacy")) { Application.Run(new HostWindow()); return; }
        try {
            TrayApplication.Run(AppDomain.CurrentDomain.BaseDirectory, trayOnly);
        } catch(Exception e) {
            Environment.ExitCode = 1;
            if (trayOnly) Trace.TraceError("Tray startup failed: {0}", e.Message);
            else MessageBox.Show(e.Message,"RDPPlus",MessageBoxButtons.OK,MessageBoxIcon.Error);
        }
    }
}

internal sealed partial class HostWindow : Form
{
    readonly Color ink = UiPalette.Ink;
    readonly Color muted = UiPalette.Muted;
    readonly Color accent = UiPalette.Accent;
    readonly string packageRoot = AppDomain.CurrentDomain.BaseDirectory;
    readonly Label state = new Label(), detail = new Label(), pairHint = new Label();
    readonly Button start = new ActionButton(), stop = new ActionButton(), copy = new ActionButton(), logs = new ActionButton();
    readonly Button importServer = new ActionButton();
    readonly System.Windows.Forms.Timer timer = new System.Windows.Forms.Timer();
    readonly List<StreamWriter> writers = new List<StreamWriter>();
    Process signal, host;
    EventWaitHandle stopEvent;
    SignalJob job;
    string directory, failure, stopName, pairingLink;
    DateTime deadline, copiedUntil;
    bool closing;
    enum Phase { Stopped, SignalStarting, HostStarting, Running, Stopping }
    Phase phase = Phase.Stopped;

    public HostWindow(float? previewScale = null)
    {
        BuildInterface(previewScale);
        SetStoppedHint();
        UpdateControls(); UpdatePairHint();
        timer.Interval = 200; timer.Tick += delegate { Tick(); }; timer.Start();
        FormClosing += delegate(object sender, FormClosingEventArgs e) {
            if (phase != Phase.Stopped) { e.Cancel = true; closing = true; BeginStop(null); }
        };
        FormClosed += delegate { timer.Dispose(); };
    }

    void SetState(string title, string description, bool active)
    {
        state.Text = (active ? "●  " : "○  ") + title;
        state.ForeColor = active ? accent : ink; detail.Text = description;
    }
    void UpdateControls()
    {
        bool idle = phase == Phase.Stopped;
        start.Enabled = idle && serverConfigured;
        importServer.Enabled = idle;
        start.Visible = phase != Phase.Running && phase != Phase.Stopping;
        start.Text = idle ? "开启远程协助" : "正在准备连接…";
        stop.Visible = !idle;
        stop.Enabled = !idle && phase != Phase.Stopping;
        copy.Enabled = phase == Phase.Running && !String.IsNullOrEmpty(pairingLink);
        logs.Enabled = directory != null;
        UpdateServerDesign();
    }
    void UpdatePairHint()
    {
        if (DateTime.UtcNow < copiedUntil) return;
        copy.Text = "复制手机连接链接";
        pairHint.Text = phase == Phase.Running
            ? "链接已准备好。复制后发送到自己的手机，不用手动填写 IP 或端口。"
            : (phase == Phase.SignalStarting || phase == Phase.HostStarting ? "正在生成连接链接，请稍候…" : "完成第 2 步后，即可复制连接链接。");
    }

    void ImportServer()
    {
        using (var dialog = new OpenFileDialog { Title="选择 public-server.json", Filter="服务器配置 (*.json)|*.json", CheckFileExists=true }) {
            if (dialog.ShowDialog(this)!=DialogResult.OK) return;
            try {
                ServerConfiguration.Import(dialog.FileName,Path.Combine(packageRoot,"public-server.json"));
                ReadServerStatus(); failure=null;SetState("服务器已设置","现在点击“开启远程协助”，继续第 2 步。",false);
                UpdateControls(); UpdatePairHint();
                ShowNextAction(start);
            } catch(Exception e){MessageBox.Show(this,e.Message,"配置未导入",MessageBoxButtons.OK,MessageBoxIcon.Information);}
        }
    }

    void StartSharing()
    {
        if (phase != Phase.Stopped) return;
        if (!serverConfigured) { SetStoppedHint(); return; }
        failure = null; copiedUntil = DateTime.MinValue; pairingLink = null;
        try {
            foreach (var name in new[] { "rdpplus-host.exe", "rdpplus-signal.exe" })
                if (!File.Exists(Path.Combine(packageRoot, name))) throw new IOException("缺少程序文件。请重新安装或完整解压便携包。");
            var id = Guid.NewGuid().ToString("N");
            directory = Path.Combine(packageRoot, "session-" + id);
            var security = new DirectorySecurity();
            security.SetAccessRuleProtection(true, false);
            security.AddAccessRule(new FileSystemAccessRule(WindowsIdentity.GetCurrent().User, FileSystemRights.FullControl,
                InheritanceFlags.ContainerInherit | InheritanceFlags.ObjectInherit, PropagationFlags.None, AccessControlType.Allow));
            Directory.CreateDirectory(directory, security);
            stopName = "Local\\RDPPlus-" + id;
            stopEvent = new EventWaitHandle(false, EventResetMode.ManualReset, stopName);
            job = new SignalJob();
            string configuration=Path.Combine(packageRoot,"public-server.json");
            if(!File.Exists(configuration))throw new IOException("请先在第 1 步选择服务器配置文件 public-server.json。");
            string arguments="--session-dir "+Quote(directory)+" --public-config "+Quote(configuration);
            signal = Launch("rdpplus-signal.exe", arguments, false);
            job.Add(signal);
            phase = Phase.SignalStarting; deadline = DateTime.UtcNow.AddSeconds(30);
            SetState("正在启动", "正在准备安全连接，请稍候…", false); UpdateControls(); UpdatePairHint();
        } catch (Exception e) { BeginStop(e.Message); }
    }

    Process Launch(string executable, string arguments, bool controlled)
    {
        var info = new ProcessStartInfo(Path.Combine(packageRoot, executable), arguments) {
            WorkingDirectory = packageRoot, UseShellExecute = false, CreateNoWindow = true,
            RedirectStandardOutput = true, RedirectStandardError = true
        };
        if (controlled) {
            info.EnvironmentVariables["RDPPLUS_STOP_EVENT"] = stopName;
            info.EnvironmentVariables["RDPPLUS_PARENT_PID"] = Process.GetCurrentProcess().Id.ToString();
            info.EnvironmentVariables["RDPPLUS_STATUS_FILE"] = Path.Combine(directory, "host-status.txt");
        }
        var writer = new StreamWriter(Path.Combine(directory, executable + ".log"), true) { AutoFlush = true };
        writers.Add(writer);
        var process = new Process { StartInfo = info };
        DataReceivedEventHandler record = delegate(object sender, DataReceivedEventArgs e) {
            if (e.Data != null) lock (writer) { try { writer.WriteLine(e.Data); } catch (ObjectDisposedException) {} }
        };
        process.OutputDataReceived += record; process.ErrorDataReceived += record;
        try { process.Start(); process.BeginOutputReadLine(); process.BeginErrorReadLine(); }
        catch { process.Dispose(); throw; }
        return process;
    }
    static string Quote(string value) { return "\"" + value + "\""; }
    static bool Exited(Process process) { return process == null || process.HasExited; }

    void ReadPairingLink(string[] links)
    {
        if (links.Length != 1) throw new IOException("服务器配对信息无效，请重新启动。");
        var uri = new Uri(links[0]);
        if (uri.Scheme != "rdpplus" || uri.Host != "pair") throw new IOException("配对信息无效，请重新启动。");
        pairingLink = links[0];
    }

    void Tick()
    {
        try {
            if (phase == Phase.Stopped) return;
            if (phase == Phase.Stopping) {
                if (Exited(host)) FinishStop();
                else if (DateTime.UtcNow > deadline) detail.Text = "仍在等待被控端释放输入，请稍候。";
                return;
            }
            if (Exited(signal)) { BeginStop("服务器连接失败。请确认服务器配置和网络，详情可查看运行日志。"); return; }
            if (phase == Phase.SignalStarting) {
                string config = Path.Combine(directory,"host.conf"), pairing = Path.Combine(directory,"pairing.txt");
                if (File.Exists(config) && File.Exists(pairing)) {
                    string[] lines = File.ReadAllLines(config), links = File.ReadAllLines(pairing);
                    if (lines.Length >= 2 && lines[1].Length == 43 && links.Length > 0) {
                        ReadPairingLink(links);
                        host = Launch("rdpplus-host.exe",Quote(config),true);
                        phase = Phase.HostStarting; deadline = DateTime.UtcNow.AddSeconds(20);
                    }
                }
            } else {
                if (Exited(host)) { BeginStop("被控端已退出。请确认 Windows 桌面可用后重试，详情可查看运行日志。"); return; }
                var statusFile = Path.Combine(directory,"host-status.txt");
                if (File.Exists(statusFile)) {
                    string value = File.ReadAllText(statusFile).Trim();
                    if (value == "waiting" || value == "connecting" || value == "connected") {
                        bool justReady = phase != Phase.Running;
                        phase = Phase.Running;
                        if (value == "connected") SetState("设备已连接", "手机正在控制这台电脑。点击下方按钮可断开。",true);
                        else if (value == "connecting") SetState("设备正在连接", "正在建立桌面和键鼠通道…",true);
                        else SetState("等待设备连接", "请继续第 3 步，把连接链接发送到手机。",true);
                        UpdateControls(); UpdatePairHint();
                        if (justReady) ShowNextAction(copy);
                    }
                }
            }
            if ((phase == Phase.SignalStarting || phase == Phase.HostStarting) && DateTime.UtcNow > deadline)
                BeginStop("启动超时。请查看运行日志后重试。");
        } catch (IOException) {
            // A short status/config write can overlap a poll; retry while bounded
            // by the startup deadline, without treating a partial file as ready.
            if ((phase == Phase.SignalStarting || phase == Phase.HostStarting) && DateTime.UtcNow > deadline)
                BeginStop("无法读取运行状态，请查看日志后重试。");
        } catch (Exception e) { BeginStop(e.Message); }
    }
    void BeginStop(string error)
    {
        if (error != null) failure = error;
        if (phase == Phase.Stopping) return;
        phase = Phase.Stopping; deadline = DateTime.UtcNow.AddSeconds(10);
        if (stopEvent != null) stopEvent.Set();
        copiedUntil = DateTime.MinValue; pairingLink = null;
        SetState("正在停止", "正在释放键鼠并关闭连接…",false); UpdateControls(); UpdatePairHint();
        if (Exited(host)) FinishStop();
    }
    void FinishStop()
    {
        // Give the local signal service one bounded chance to persist its final diagnostics.
        if (signal != null && !signal.HasExited) {
            try {
                string localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
                string windowPath = Path.Combine(localAppData, "VeloDesk", "window.json");
                if (!File.Exists(windowPath)) goto SkipDiagnosticUpload;
                var json = new System.Web.Script.Serialization.JavaScriptSerializer();
                var window = json.Deserialize<Dictionary<string, string>>(File.ReadAllText(windowPath));
                string address;
                if (window == null || !window.TryGetValue("url", out address) || String.IsNullOrEmpty(address)) goto SkipDiagnosticUpload;
                Uri uri;
                if (!Uri.TryCreate(address, UriKind.Absolute, out uri) || uri.Scheme != "http" || uri.Host != "127.0.0.1" || uri.AbsolutePath != "/" || uri.Query != "") goto SkipDiagnosticUpload;
                string token = window.ContainsKey("token") ? window["token"] : uri.Fragment.TrimStart('#');
                string origin = window.ContainsKey("origin") ? window["origin"] : uri.GetLeftPart(UriPartial.Authority);
                int port = uri.Port;
                if (window.ContainsKey("port") && (!Int32.TryParse(window["port"], out port) || port != uri.Port)) goto SkipDiagnosticUpload;
                if (String.IsNullOrEmpty(token) || token.Length != 43 || String.IsNullOrEmpty(origin) || origin != uri.GetLeftPart(UriPartial.Authority)) goto SkipDiagnosticUpload;
                var request = (HttpWebRequest)WebRequest.Create(origin + "/api");
                request.Proxy = null; request.Method = "POST"; request.Timeout = request.ReadWriteTimeout = 1500;
                request.Headers["Origin"] = origin;
                request.Headers["Authorization"] = "Bearer " + token;
                request.ContentType = "application/json";
                byte[] body = System.Text.Encoding.UTF8.GetBytes("{\"action\":\"upload-diagnostics\"}");
                request.ContentLength = body.Length;
                using (var stream = request.GetRequestStream()) stream.Write(body, 0, body.Length);
                using (request.GetResponse()) {}
            } catch (WebException) {} catch (IOException) {} catch (InvalidOperationException) {}
            SkipDiagnosticUpload:;
        }
        // Wait for native graceful shutdown before ending the signal service.
        if (host != null) { host.WaitForExit(); host.Dispose(); host = null; }
        if (job != null) { job.Dispose(); job = null; }
        if (signal != null) { if (!signal.HasExited) signal.Kill(); signal.WaitForExit(); signal.Dispose(); signal = null; }
        if (stopEvent != null) { stopEvent.Dispose(); stopEvent = null; }
        foreach (var writer in writers) lock (writer) writer.Dispose(); writers.Clear();
        if (directory != null) foreach (string name in new[] { "host.conf", "pairing.txt" }) {
            try { File.Delete(Path.Combine(directory,name)); } catch (IOException) {} catch (UnauthorizedAccessException) {}
        }
        phase = Phase.Stopped;
        SetState(failure == null ? "已停止连接" : "启动或运行失败",failure ?? "这台电脑当前没有通过 RDPPlus 接受远程控制。",false);
        UpdateControls(); UpdatePairHint();
        if (closing) Close();
    }
}

// Only the signal child belongs to this job. The native input host observes the
// launcher's process handle and releases held input before exiting on GUI loss.
internal sealed class SignalJob : IDisposable
{
    IntPtr handle;
    [StructLayout(LayoutKind.Sequential)] struct BasicLimit {
        public long PerProcessUserTimeLimit, PerJobUserTimeLimit;
        public uint LimitFlags; public UIntPtr MinimumWorkingSetSize, MaximumWorkingSetSize;
        public uint ActiveProcessLimit; public UIntPtr Affinity; public uint PriorityClass, SchedulingClass;
    }
    [StructLayout(LayoutKind.Sequential)] struct IoCounters { public ulong ReadOperations, WriteOperations, OtherOperations, ReadBytes, WriteBytes, OtherBytes; }
    [StructLayout(LayoutKind.Sequential)] struct ExtendedLimit {
        public BasicLimit Basic; public IoCounters Io;
        public UIntPtr ProcessMemoryLimit, JobMemoryLimit, PeakProcessMemoryUsed, PeakJobMemoryUsed;
    }
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr CreateJobObject(IntPtr security, string name);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool SetInformationJobObject(IntPtr job, int type, ref ExtendedLimit info, uint size);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    public SignalJob() {
        handle = CreateJobObject(IntPtr.Zero,null);
        var limits = new ExtendedLimit(); limits.Basic.LimitFlags = 0x2000;
        if (handle == IntPtr.Zero || !SetInformationJobObject(handle,9,ref limits,(uint)Marshal.SizeOf(typeof(ExtendedLimit)))) {
            Dispose(); throw new IOException("无法创建连接服务进程组。");
        }
    }
    public void Add(Process process) {
        if (!AssignProcessToJobObject(handle,process.Handle)) throw new IOException("无法管理连接服务生命周期。");
    }
    public void Dispose() { if (handle != IntPtr.Zero) { CloseHandle(handle); handle = IntPtr.Zero; } }
}
