using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;
using System.Windows.Forms;

internal static class WindowsTrayLifecycle
{
    static int checks;
    static void Assert(bool condition,string message){checks++;if(!condition)throw new Exception(message);}
    static void Wait(Func<bool> predicate,string label){var end=DateTime.UtcNow.AddSeconds(15);while(!predicate()){Application.DoEvents();Thread.Sleep(10);if(DateTime.UtcNow>end)throw new Exception("Timeout: "+label);}}
    [STAThread] static void Main(string[] args)
    {
        try { Run(args); }
        catch(Exception e) {Console.Error.WriteLine("FAIL: "+e.GetType().Name+" "+e.Message);Environment.ExitCode=1;}
    }
    static void Run(string[] args)
    {
        Application.EnableVisualStyles();Application.SetCompatibleTextRenderingDefault(false);
        string root=Path.GetFullPath(args[0]),helper=Path.GetFullPath(args[1]);
        string profile=Path.Combine(root,"client","browser");
        Assert(TrayApplication.UsesProfile("msedge.exe --app=http://127.0.0.1 --user-data-dir=\""+profile+"\"",profile),"own profile not matched");
        Assert(!TrayApplication.UsesProfile("msedge.exe --user-data-dir=\""+profile+"-other\"",profile),"ordinary browser selected for close");
        Assert(!TrayApplication.UsesProfile("chrome.exe --profile-directory=Default",profile),"default browser selected for close");
        Assert(TrayApplication.InstanceName(root)==TrayApplication.InstanceName(root.ToUpperInvariant()+"\\"),"singleton root is case-sensitive");
        foreach(string url in new[]{"https://example.com/", "http://127.0.0.1:8000/#bad", "http://user@127.0.0.1:8000/#"+new string('a',43)}) {
            bool rejected=false;try{TrayApplication.ValidateAddress(url);}catch(InvalidDataException){rejected=true;}Assert(rejected,"unsafe bootstrap accepted");
        }
        string name=TrayApplication.InstanceName(root);
        using(var wake=new EventWaitHandle(false,EventResetMode.AutoReset,name+"-Open"))
        using(var singleton=new Mutex(true,name)) {
            try {
                using(var context=new TrayApplication(root,wake,false)) {
                    try {
                        Wait(()=>context.Ready,"tray startup");
                        Assert(File.ReadAllText(Path.Combine(root,"client","fixture-env.txt"))=="1:"+Process.GetCurrentProcess().Id,"parent watch not configured");
                        Assert(context.StatusItem.Text.Contains("等待连接")&&context.StopItem.Enabled,"sharing status missing");
                        File.WriteAllText(Path.Combine(root,"client","connected"),"");
                        Wait(()=>context.StatusItem.Text.Contains("正在被远程控制"),"connected status");
                        int confirmations=0;
                        context.ConfirmRemoteExit=()=>{confirmations++;return false;};
                        context.ExitItem.PerformClick();Application.DoEvents();
                        Assert(confirmations==1&&!context.Finished&&Actions(root,"shutdown")==0,"remote exit confirmation was bypassed");
                        context.HandleTrayClick(MouseButtons.Right);Application.DoEvents();
                        Assert(Actions(root,"open-window")==0,"right click opened main window");
                        context.HandleTrayClick(MouseButtons.Left);Wait(()=>Actions(root,"open-window")==1,"single click opens main window");
                        Wait(()=>context.OpenItem.Enabled,"single click complete");
                        context.OpenItem.PerformClick();Wait(()=>Actions(root,"open-window")==2,"open from menu");
                        using(var second=Process.Start(new ProcessStartInfo(Path.Combine(root,"RDPPlus.exe")){UseShellExecute=false,CreateNoWindow=true})) {
                            Wait(()=>second.HasExited,"second launch");Assert(second.ExitCode==0,"second launch failed");
                        }
                        Wait(()=>Actions(root,"open-window")==3,"second launch should raise existing app");
                        Wait(()=>context.OpenItem.Enabled,"open action complete");
                        context.StopItem.PerformClick();context.StopItem.PerformClick();
                        Wait(()=>context.StatusItem.Text.Contains("未共享"),"stop sharing");
                        Assert(Actions(root,"stop")==1,"duplicate stop submitted");
                        Assert(!context.StopItem.Enabled&&context.OpenItem.Enabled,"idle controls incorrect");
                        {
                            var menu=context.StopItem.Owner;
                            menu.Size=menu.PreferredSize;
                            using(var bitmap=new System.Drawing.Bitmap(menu.Width,menu.Height)){menu.DrawToBitmap(bitmap,new System.Drawing.Rectangle(0,0,bitmap.Width,bitmap.Height));bitmap.Save(Path.Combine(root,"tray-menu.png"));}
                            context.ExitItem.PerformClick();Wait(()=>context.Finished,"explicit exit");
                        }
                        Assert(Actions(root,"shutdown")==1,"explicit exit not sent");
                    } finally {
                        try {using(var child=Process.GetProcessById(context.BackendId)) {if(!child.HasExited){child.Kill();child.WaitForExit();}}}catch(ArgumentException){}
                    }
                }
            } finally {singleton.ReleaseMutex();}
        }
        // Replacing the running executable would fail. A successful write proves it was released.
        using(File.Open(Path.Combine(root,"rdpplus-signal.exe"),FileMode.Open,FileAccess.ReadWrite,FileShare.None)){}
        using(var wake=new EventWaitHandle(false,EventResetMode.AutoReset))
        using(var context=new TrayApplication(root,wake,false)) {
            int backendId=context.BackendId;
            try {
                Wait(()=>context.Ready,"upgrade fixture startup");
                using(var shutdown=Process.Start(new ProcessStartInfo(helper,"--desktop-command shutdown --session-dir \""+Path.Combine(root,"client")+"\""){UseShellExecute=false,CreateNoWindow=true})) {
                    Wait(()=>context.Finished&&shutdown.HasExited,"installer-triggered shutdown");
                    Assert(shutdown.ExitCode==0,"installer helper failed");
                }
            } finally {try {using(var child=Process.GetProcessById(backendId)){if(!child.HasExited){child.Kill();child.WaitForExit();}}}catch(ArgumentException){}}
        }
        using(File.Open(Path.Combine(root,"rdpplus-signal.exe"),FileMode.Open,FileAccess.ReadWrite,FileShare.None)){}
        Console.WriteLine("PASS: "+checks+" tray checks; open, singleton, status, stop, explicit exit and installer shutdown.");
    }
    static int Actions(string root,string action){
        string file=Path.Combine(root,"client","fixture-actions.txt");
        if(!File.Exists(file))return 0;
        // The fixture is still appending actions while the UI polls. Share its
        // writer rather than turning a normal concurrent read into a test race.
        using(var stream=new FileStream(file,FileMode.Open,FileAccess.Read,FileShare.ReadWrite))
        using(var reader=new StreamReader(stream))return reader.ReadToEnd().Split(new[]{'\r','\n'},StringSplitOptions.RemoveEmptyEntries).Count(s=>s==action);
    }
}
