using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Reflection;
using System.Windows.Forms;

// Compile with the production DPI manifest. No window is shown, no network is
// contacted, and no sharing process is started by these layout/state fixtures.
internal static class WindowsUiLayout
{
    static readonly BindingFlags Fields=BindingFlags.NonPublic|BindingFlags.Instance;
    static int checks;
    [STAThread] static void Main()
    {
        Application.EnableVisualStyles();Application.SetCompatibleTextRenderingDefault(false);
        using(var graphics=Graphics.FromHwnd(IntPtr.Zero))Console.WriteLine("System DPI: "+graphics.DpiX);
        Directory.CreateDirectory("output/ui-preview");
        foreach(float scale in new[]{1F,1.25F,1.5F,2F})foreach(int width in new[]{760,560}) {
            using(var form=new HostWindow(scale)) {
                var surface=form.Controls[0];form.Controls.Remove(surface);surface.Font=form.Font;surface.BackColor=form.BackColor;surface.Dock=DockStyle.None;
                surface.Size=new Size((int)(width*scale),(int)(780*scale));surface.Visible=true;
                Assert(!Get<Button>(form,"start").Enabled,"Unconfigured public mode must not start");
                Assert(Get<Button>(form,"importServer").Enabled,"First-step configuration action must be available");
                Assert(!Get<ComboBox>(form,"addresses").Visible,"No empty address selector before pairing");
                Stable(surface);Check(surface);
                if(width==760)Save(surface,"windows-flow-"+(int)(scale*100)+".png");
                if(width==560 && scale==1.5F)Save(surface,"windows-flow-narrow-150.png");
                Set(form,"serverConfigured",true);Set(form,"serverAddress","203.0.113.10:25565");Call(form,"SetStoppedHint");Call(form,"UpdateControls");
                Assert(Get<Button>(form,"start").Enabled,"Configured host should offer its start action");
                Get<CheckBox>(form,"publicMode").Checked=false;
                Assert(Get<Button>(form,"start").Enabled,"LAN must not require server configuration");
                Assert(!Get<Panel>(form,"serverSetup").Visible,"LAN hides irrelevant server setup");
                var phaseType=typeof(HostWindow).GetNestedType("Phase",BindingFlags.NonPublic);
                Set(form,"phase",Enum.Parse(phaseType,"Running"));
                Get<ComboBox>(form,"addresses").Items.Add(new AddressChoice { Label="示例电脑地址  192.168.1.20",Link="rdpplus://pair?example-only" });
                Get<ComboBox>(form,"addresses").SelectedIndex=0;Call(form,"UpdateControls");Call(form,"UpdatePairHint");
                Assert(Get<Button>(form,"copy").Enabled && Get<Button>(form,"stop").Visible,"Running host offers copy and stop");
                Assert(Get<ComboBox>(form,"addresses").Visible,"LAN pairing retains network selection");
                Get<Label>(form,"detail").Text="测试长提示：连接未完成。请确认服务器配置文件正确，并检查电脑网络后重试。此提示需要完整换行显示。";
                Get<Panel>(form,"advanced").Visible=true;Stable(surface);Check(surface);
                if(width==760 && scale==1.5F)Save(surface,"windows-flow-ready-150.png");
                // Do not invoke shutdown against the synthetic Running fixture.
                Set(form,"phase",Enum.Parse(phaseType,"Stopped"));Get<System.Windows.Forms.Timer>(form,"timer").Dispose();surface.Dispose();
            }
        }
        Console.WriteLine("PASS: "+checks+" checks across 100/125/150/200% DPI, normal/narrow widths, missing configuration, configured, LAN and running states.");
    }
    static T Get<T>(object target,string name) { return (T)target.GetType().GetField(name,Fields).GetValue(target); }
    static void Set(object target,string name,object value) { target.GetType().GetField(name,Fields).SetValue(target,value); }
    static void Call(object target,string name) { target.GetType().GetMethod(name,Fields).Invoke(target,null); }
    static void Assert(bool value,string text) { checks++;if(!value)throw new Exception(text); }
    static void Stable(Control c) { for(int i=0;i<4;i++)Layout(c); }
    static void Layout(Control c) { c.CreateControl();c.PerformLayout();foreach(Control child in c.Controls)Layout(child);c.PerformLayout(); }
    static void Check(Control c)
    {
        if(!c.Visible)return;
        if(c is Label || c is Button) {
            var wanted=c.GetPreferredSize(new Size(c.Width,0));
            Assert(c.Height>=wanted.Height,"Text clipped: "+c.Text+" actual="+c.Size+" wanted="+wanted);
            Assert(c.Left>=0 && c.Right<=c.Parent.ClientSize.Width,"Horizontal overflow: "+c.Text);
            Assert(c.Top>=0 && c.Bottom<=c.Parent.ClientSize.Height,"Vertical overflow: "+c.Text);
            if(c is Label)Assert(!((Label)c).AutoEllipsis,"Instruction should wrap, not ellipsize");
        }
        foreach(Control child in c.Controls)Check(child);
    }
    static void Save(Control c,string name)
    {
        // Render the entire scrollable layout so its footer can be inspected too.
        var content=c.Controls[0];var background=content.BackColor;var dock=content.Dock;var size=content.Size;
        c.Controls.Remove(content);content.Dock=DockStyle.None;content.Size=size;content.BackColor=c.BackColor;
        using(var bitmap=new Bitmap(content.Width,content.Height)) {
            content.DrawToBitmap(bitmap,new Rectangle(Point.Empty,content.Size));bitmap.Save(Path.Combine("output/ui-preview",name),ImageFormat.Png);
        }
        content.BackColor=background;c.Controls.Add(content);content.Dock=dock;Stable(c);
    }
}
