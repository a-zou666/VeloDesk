using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.IO;
using System.Runtime.InteropServices;
using System.Windows.Forms;

// Shared RDPPlus light theme. Mirrors style.css (desktop) and UiTheme.kt (Android).
internal static class UiPalette
{
    public static readonly Color Ink = Color.FromArgb(20, 40, 60);
    public static readonly Color Muted = Color.FromArgb(107, 129, 148);
    public static readonly Color Accent = Color.FromArgb(11, 124, 115);
    public static readonly Color AccentDeep = Color.FromArgb(7, 97, 88);
    public static readonly Color Bg = Color.FromArgb(243, 247, 250);
    public static readonly Color Line = Color.FromArgb(224, 233, 240);
    public static readonly Color Soft = Color.FromArgb(232, 245, 242);
    public static readonly Color SoftText = Color.FromArgb(247, 252, 250);
    public static readonly Color Success = Color.FromArgb(27, 156, 118);
    public static readonly Color Danger = Color.FromArgb(193, 80, 74);
    public static readonly Color Disabled = Color.FromArgb(238, 242, 246);
}
internal enum UiVariant { Primary, Soft, Ghost, Danger, Chip }
internal enum UiIcon { None, Cloud, Lan, Monitor, Chevron, Shield, Copy }

internal sealed partial class HostWindow
{
    Label modeDescription, serverSummary, addressLabel;
    Button lanChoice, cloudChoice;
    Panel advanced, serverSetup, pageScroll;
    Panel step1Card, step2Card, step3Card;
    bool serverConfigured;
    string serverAddress;
    float uiScale, fontScale;
    readonly ToolTip tips = new ToolTip();

    void BuildInterface(float? previewScale)
    {
        // GDI point fonts already follow system DPI. Scale geometry once;
        // the optional scale is only used by the offscreen regression harness.
        float systemScale;
        using(var graphics=Graphics.FromHwnd(IntPtr.Zero))systemScale=graphics.DpiX/96F;
        uiScale=previewScale??systemScale;fontScale=uiScale/systemScale;
        AutoScaleMode=AutoScaleMode.None;Font=UiFont(10.5F,false);
        Text="RDPPlus · 让手机控制这台电脑";
        BackColor=UiPalette.Bg;Icon=SystemIcons.Application;
        StartPosition=FormStartPosition.CenterScreen;
        var work=Screen.PrimaryScreen.WorkingArea;
        ClientSize=new Size(Math.Min(D(760),work.Width-D(40)),Math.Min(D(780),work.Height-D(60)));
        MinimumSize=new Size(Math.Min(D(520),work.Width-20),Math.Min(D(420),work.Height-20));
        var scroll=new Panel { Dock=DockStyle.Fill,AutoScroll=true,BackColor=UiPalette.Bg };pageScroll=scroll;Controls.Add(scroll);
        var root=Column();root.Padding=Pad(24,20,24,20);scroll.Controls.Add(root);

        // ---- Header with clickable step navigation ----
        var header=new RoundedSurface { Dock=DockStyle.Top,AutoSize=true,AutoSizeMode=AutoSizeMode.GrowAndShrink,
            BackColor=Color.White,SurfaceColor=Color.White,SurfaceColor2=Color.FromArgb(240,250,247),
            BorderColor=UiPalette.Line,Radius=D(18),Padding=Pad(18,15,18,13),Margin=Padding.Empty };
        var head=Column();header.Controls.Add(head);
        var brand=Strip(2);brand.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute,D(44)));
        brand.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,100));
        var mark=new BrandMark { Width=D(38),Height=D(38),Margin=Pad(0,2,6,0) };brand.Controls.Add(mark,0,0);
        var brandText=Column();
        Row(brandText,Paragraph("让手机控制这台电脑",16,true,ink),0,2);
        Row(brandText,Paragraph("RDPPlus  /  Windows 被控端  ·  三步完成连接",9.5F,false,muted),0,0);
        brand.Controls.Add(brandText,1,0);Row(head,brand,0,14);
        var stepper=Strip(3);
        for(int i=0;i<3;i++)stepper.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,33.33F));
        string[] chipText={"1   选择方式","2   开启连接","3   复制链接"};
        Panel[] cards=new Panel[3];
        for(int i=0;i<3;i++) {
            var chip=new ActionButton();StyleChip(chip,chipText[i]);
            chip.Margin=Pad(i==0?0:4,0,i==2?0:4,0);
            int index=i;chip.Click+=delegate { ScrollToStep(cards[index]); };
            stepper.Controls.Add(chip,i,0);
        }
        Row(head,stepper,0,0);Row(root,header,0,16);

        // ---- Step 1 ----
        TableLayoutPanel network;step1Card=Step("1","选择连接方式",out network);Row(root,step1Card,0,12);cards[0]=step1Card;
        var modes=TwoColumns();cloudChoice=new ActionButton();lanChoice=new ActionButton();
        StyleButton(cloudChoice,"公网连接 / 移动数据",false);StyleButton(lanChoice,"同一 Wi-Fi / 局域网",false);
        Mode((ActionButton)cloudChoice,UiIcon.Cloud);Mode((ActionButton)lanChoice,UiIcon.Lan);
        cloudChoice.Margin=Pad(0,0,5,0);lanChoice.Margin=Pad(5,0,0,0);
        modes.Controls.Add(cloudChoice,0,0);modes.Controls.Add(lanChoice,1,0);Row(network,modes,12,8);
        modeDescription=Paragraph("",10,false,muted);Row(network,modeDescription,0,0);
        serverSetup=new Panel { Dock=DockStyle.Top,AutoSize=true,AutoSizeMode=AutoSizeMode.GrowAndShrink,BackColor=Color.Transparent,Margin=Padding.Empty };
        var setup=Column();serverSetup.Controls.Add(setup);
        serverSummary=Paragraph("",10,true,ink);Row(setup,serverSummary,12,8);
        StyleButton(importServer,"选择服务器配置文件…",false);Row(setup,importServer,0,6);
        Row(setup,Paragraph("选择提供的 public-server.json 文件，只需设置一次。",9.5F,false,muted),0,0);Row(network,serverSetup,0,0);
        importServer.Click+=delegate { ImportServer(); };
        ReadServerStatus();publicMode.Checked=true;
        cloudChoice.Click+=delegate { publicMode.Checked=true; };lanChoice.Click+=delegate { publicMode.Checked=false; };
        publicMode.CheckedChanged+=delegate { if(phase==Phase.Stopped && failure==null)SetStoppedHint();UpdateControls();UpdatePairHint(); };

        // ---- Step 2 ----
        TableLayoutPanel enable;step2Card=Step("2","开启电脑端连接",out enable);Row(root,step2Card,0,12);cards[1]=step2Card;
        PrepareLabel(state,12,true,ink);Row(enable,state,12,5);PrepareLabel(detail,10,false,muted);Row(enable,detail,0,10);
        StyleButton(start,"开启远程协助",true);Row(enable,start,0,0);
        StyleButton(stop,"断开手机并停止连接",false);SetVariant(stop,UiVariant.Danger);Row(enable,stop,0,0);
        start.Click+=delegate { StartSharing(); };stop.Click+=delegate { BeginStop(null); };

        // ---- Step 3 ----
        TableLayoutPanel pairing;step3Card=Step("3","把连接链接复制到手机",out pairing);Row(root,step3Card,0,12);cards[2]=step3Card;
        addressLabel=Paragraph("电脑地址（已优先选择常用网络）",9.5F,false,muted);Row(pairing,addressLabel,10,5);
        StyleCombo(addresses);addresses.AccessibleName="手机可以访问的电脑地址";Row(pairing,addresses,0,8);
        PrepareLabel(pairHint,10,false,muted);Row(pairing,pairHint,10,10);
        StyleButton(copy,"复制手机连接链接",true);Row(pairing,copy,0,8);
        Row(pairing,Paragraph("手机打开 RDPPlus → 粘贴链接 → 连接电脑。",10,true,ink),0,0);
        copy.Click+=delegate {
            var item=addresses.SelectedItem as AddressChoice;if(item==null || phase!=Phase.Running)return;
            try { Clipboard.SetText(item.Link);copiedUntil=DateTime.UtcNow.AddSeconds(4);copy.Text="已复制 ✓";pairHint.Text="把完整链接发到自己的手机，再在 RDPPlus 中粘贴。"; }
            catch(ExternalException) { pairHint.Text="剪贴板暂时忙，请再点一次复制。"; }
        };
        addresses.SelectedIndexChanged+=delegate { copiedUntil=DateTime.MinValue;UpdatePairHint(); };

        // ---- Advanced ----
        var toggle=new ActionButton();StyleButton(toggle,"高级设置（可选）  ▾",false);SetVariant(toggle,UiVariant.Ghost);
        Row(root,toggle,4,8);
        advanced=new Panel { Dock=DockStyle.Top,AutoSize=true,AutoSizeMode=AutoSizeMode.GrowAndShrink,BackColor=Color.Transparent,Visible=false,Margin=Padding.Empty };
        var settings=Column();settings.Padding=Pad(12,6,12,12);advanced.Controls.Add(settings);Row(root,advanced,0,0);
        Row(settings,Paragraph("局域网端口：仅在提示端口被占用时修改。",9.5F,false,muted),0,6);
        port.Minimum=1024;port.Maximum=65535;port.Value=8443;StyleNumber(port);port.AccessibleName="局域网连接端口";Row(settings,port,0,10);
        StyleButton(logs,"查看本次运行日志",false);Row(settings,logs,0,0);
        logs.Click+=delegate { if(directory!=null && Directory.Exists(directory))System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(directory) { UseShellExecute=true }); };
        toggle.Click+=delegate { advanced.Visible=!advanced.Visible;toggle.Text=advanced.Visible?"收起高级设置  ▴":"高级设置（可选）  ▾"; };
        Row(root,Paragraph("此为旧版窗口，关闭会停止远程协助；默认主界面关闭后仍在托盘运行。",9.5F,false,muted),4,0);
        tips.OwnerDraw=true;tips.BackColor=Color.White;tips.ForeColor=ink;
        tips.Draw+=delegate(object sender,DrawToolTipEventArgs e) {
            var g=e.Graphics;g.Clear(UiPalette.Bg);g.SmoothingMode=SmoothingMode.AntiAlias;
            var r=new RectangleF(e.Bounds.X,e.Bounds.Y,e.Bounds.Width-1,e.Bounds.Height-1);
            using(var path=RoundedSurface.Round(r,D(8))) {
                using(var brush=new SolidBrush(Color.White))g.FillPath(brush,path);
                using(var pen=new Pen(UiPalette.Line))g.DrawPath(pen,path);
            }
            TextRenderer.DrawText(g,e.ToolTipText,Font,new Rectangle(e.Bounds.X+D(10),e.Bounds.Y,e.Bounds.Width-D(20),e.Bounds.Height),UiPalette.Ink,TextFormatFlags.VerticalCenter|TextFormatFlags.WordBreak|TextFormatFlags.NoPrefix);
        };
        tips.SetToolTip(copy,"每次重新开启连接后，请使用新链接。");FormClosed+=delegate { tips.Dispose(); };
    }
    void ScrollToStep(Panel card)
    {
        if(card!=null && IsHandleCreated && card.Visible)pageScroll.ScrollControlIntoView(card);
    }
    void SetStoppedHint()
    {
        SetState("尚未开启",publicMode.Checked && !serverConfigured?"先完成第 1 步：选择服务器配置文件。":"点击“开启远程协助”，然后继续第 3 步。",false);
    }
    void ShowNextAction(Control action)
    {
        if(!IsHandleCreated || !Visible)return;
        BeginInvoke((Action)delegate {
            if(IsDisposed || !action.Visible || !action.Enabled)return;
            pageScroll.ScrollControlIntoView(action);action.Focus();
        });
    }
    void ReadServerStatus()
    {
        serverConfigured=false;serverAddress=null;var path=Path.Combine(packageRoot,"public-server.json");if(!File.Exists(path))return;
        try { var uri=ServerConfiguration.ParseAddress(File.ReadAllText(path));serverAddress=uri.IsDefaultPort?uri.Host:uri.Host+":"+uri.Port;serverConfigured=true; }
        catch(Exception) { serverAddress="配置文件无效，请重新选择。"; }
    }
    void UpdateModeDesign()
    {
        foreach(var button in new[]{cloudChoice,lanChoice}) {
            bool selected=(button==cloudChoice)==publicMode.Checked;
            var a=button as ActionButton;if(a!=null)a.Selected=selected;
            button.ForeColor=selected?accent:muted;button.AccessibleDescription=selected?"已选择":"未选择";
        }
        modeDescription.Text=publicMode.Checked?"手机用移动数据，或与电脑不在同一个网络时选这一项。":"手机和电脑需要连接同一个 Wi-Fi，或能互相访问的局域网。";
        serverSetup.Visible=publicMode.Checked;
        serverSummary.Text=serverConfigured?"服务器已设置："+serverAddress:(serverAddress??"还没有设置服务器，请点击下面的按钮。");
        importServer.Text=serverConfigured?"更换服务器配置…":"选择服务器配置文件…";
    }
    int D(int value) { return (int)Math.Round(value*uiScale); }
    Padding Pad(int l,int t,int r,int b) { return new Padding(D(l),D(t),D(r),D(b)); }
    Font UiFont(float points,bool bold) { return new Font("Microsoft YaHei UI",points*fontScale,bold?FontStyle.Bold:FontStyle.Regular); }
    TableLayoutPanel Column()
    {
        var c=new TableLayoutPanel { Dock=DockStyle.Top,AutoSize=true,AutoSizeMode=AutoSizeMode.GrowAndShrink,ColumnCount=1,Margin=Padding.Empty,BackColor=Color.Transparent };
        c.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,100));return c;
    }
    TableLayoutPanel TwoColumns()
    {
        var c=Strip(2);c.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,50));c.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,50));return c;
    }
    TableLayoutPanel Strip(int count)
    {
        var c=new TableLayoutPanel { Dock=DockStyle.Top,AutoSize=true,AutoSizeMode=AutoSizeMode.GrowAndShrink,ColumnCount=count,RowCount=1,Margin=Padding.Empty,BackColor=Color.Transparent };
        c.RowStyles.Add(new RowStyle(SizeType.AutoSize));return c;
    }
    void Row(TableLayoutPanel parent,Control child,int top,int bottom)
    {
        child.Margin=Pad(0,top,0,bottom);child.Dock=DockStyle.Top;int index=parent.RowCount++;parent.RowStyles.Add(new RowStyle(SizeType.AutoSize));parent.Controls.Add(child,0,index);
    }
    Panel Step(string number,string title,out TableLayoutPanel content)
    {
        var card=new RoundedSurface { Dock=DockStyle.Top,AutoSize=true,AutoSizeMode=AutoSizeMode.GrowAndShrink,BackColor=Color.White,
            SurfaceColor=Color.White,BorderColor=UiPalette.Line,Padding=Pad(18,15,18,15),Margin=Padding.Empty,Radius=D(16) };
        var body=Column();card.Controls.Add(body);
        var head=Strip(2);head.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute,D(30)));head.ColumnStyles.Add(new ColumnStyle(SizeType.Percent,100));
        head.Controls.Add(new StepBadge(number) { Width=D(22),Height=D(22),Margin=Pad(0,1,8,0) },0,0);
        head.Controls.Add(Paragraph(title,12,true,ink),1,0);
        Row(body,head,0,2);
        content=Column();Row(body,content,0,0);return card;
    }
    Label Paragraph(string text,float size,bool bold,Color color) { var label=new Label { Text=text };PrepareLabel(label,size,bold,color);return label; }
    void PrepareLabel(Label label,float size,bool bold,Color color)
    {
        label.AutoSize=true;label.AutoEllipsis=false;label.UseMnemonic=false;label.Dock=DockStyle.Top;label.Font=UiFont(size,bold);label.ForeColor=color;label.BackColor=Color.Transparent;label.Margin=Padding.Empty;
    }
    void StyleButton(Button button,string text,bool primary)
    {
        button.Text=text;button.AccessibleName=text;button.AutoSize=true;button.AutoSizeMode=AutoSizeMode.GrowAndShrink;button.Dock=DockStyle.Top;
        button.Font=UiFont(10.5F,true);button.MinimumSize=new Size(0,D(44));button.Padding=Pad(14,9,14,9);button.Margin=Padding.Empty;
        button.FlatStyle=FlatStyle.Flat;button.FlatAppearance.BorderSize=primary?0:1;button.FlatAppearance.BorderColor=UiPalette.Line;
        button.BackColor=primary?UiPalette.Accent:Color.White;button.ForeColor=primary?Color.White:ink;button.Cursor=Cursors.Hand;
        SetVariant(button,primary?UiVariant.Primary:UiVariant.Soft);
    }
    void StyleChip(Button button,string text)
    {
        button.Text=text;button.AccessibleName=text;button.AutoSize=true;button.AutoSizeMode=AutoSizeMode.GrowAndShrink;button.Dock=DockStyle.Top;
        button.Font=UiFont(9.5F,true);button.MinimumSize=new Size(0,D(34));button.Padding=Pad(8,6,8,6);button.Margin=Padding.Empty;
        button.FlatStyle=FlatStyle.Flat;button.FlatAppearance.BorderSize=0;button.BackColor=UiPalette.Soft;button.ForeColor=UiPalette.Accent;button.Cursor=Cursors.Hand;
        SetVariant(button,UiVariant.Chip);
    }
    void SetVariant(Button button,UiVariant value) { var a=button as ActionButton;if(a!=null)a.Variant=value; }
    void SetIcon(Button button,UiIcon value) { var a=button as ActionButton;if(a!=null)a.Icon=value; }
    void Mode(ActionButton button,UiIcon icon) { button.Icon=icon;button.Variant=UiVariant.Soft; }
    // Native-looking ComboBox / NumericUpDown still need the shared light palette.
    void StyleCombo(ComboBox combo)
    {
        combo.DropDownStyle=ComboBoxStyle.DropDownList;combo.Dock=DockStyle.Top;combo.FlatStyle=FlatStyle.Flat;
        combo.Font=UiFont(10,false);combo.BackColor=Color.White;combo.ForeColor=ink;
        combo.DrawMode=DrawMode.OwnerDrawFixed;combo.ItemHeight=D(28);
        combo.DrawItem+=delegate(object sender,DrawItemEventArgs e) {
            if(e.Index<0)return;
            var g=e.Graphics;var bounds=e.Bounds;bool selected=(e.State & DrawItemState.Selected)!=0;
            using(var brush=new SolidBrush(selected?UiPalette.Soft:Color.White))g.FillRectangle(brush,bounds);
            using(var pen=new Pen(UiPalette.Line))g.DrawRectangle(pen,bounds.X,bounds.Y,bounds.Width-1,bounds.Height-1);
            var rect=new Rectangle(bounds.X+D(10),bounds.Y,Math.Max(1,bounds.Width-D(20)),bounds.Height);
            TextRenderer.DrawText(g,combo.Items[e.Index].ToString(),combo.Font,rect,selected?UiPalette.Accent:UiPalette.Ink,TextFormatFlags.VerticalCenter|TextFormatFlags.NoPrefix|TextFormatFlags.EndEllipsis);
        };
    }
    void StyleNumber(NumericUpDown field)
    {
        field.Font=UiFont(10,false);field.BackColor=Color.White;field.ForeColor=ink;field.BorderStyle=BorderStyle.FixedSingle;
    }
}

internal class RoundedSurface : Panel
{
    public Color SurfaceColor=Color.White;
    public Color? SurfaceColor2;
    public Color? BorderColor;
    public int Radius=12;
    public RoundedSurface() { DoubleBuffered=true; }
    internal static Color BackgroundOf(Control c) { while(c!=null) { if(c.BackColor.A==255)return c.BackColor;c=c.Parent; }return SystemColors.Control; }
    internal static GraphicsPath Round(RectangleF r,float radius)
    {
        float d=Math.Max(1,Math.Min(radius*2,Math.Min(r.Width,r.Height)));var p=new GraphicsPath();
        p.AddArc(r.X,r.Y,d,d,180,90);p.AddArc(r.Right-d,r.Y,d,d,270,90);p.AddArc(r.Right-d,r.Bottom-d,d,d,0,90);p.AddArc(r.X,r.Bottom-d,d,d,90,90);p.CloseFigure();return p;
    }
    protected override void OnPaintBackground(PaintEventArgs e)
    {
        var g=e.Graphics;g.Clear(BackgroundOf(Parent));g.SmoothingMode=SmoothingMode.AntiAlias;if(Width<2 || Height<2)return;
        var rect=new RectangleF(0,0,Width-1,Height-1);
        using(var shadow=Round(new RectangleF(rect.X+1,rect.Y+2,rect.Width,rect.Height),Radius))
        using(var shade=new SolidBrush(Color.FromArgb(14,20,40,60)))g.FillPath(shade,shadow);
        using(var path=Round(rect,Radius)) {
            if(SurfaceColor2.HasValue) { using(var brush=new LinearGradientBrush(rect,SurfaceColor,SurfaceColor2.Value,LinearGradientMode.Horizontal))g.FillPath(brush,path); }
            else using(var brush=new SolidBrush(SurfaceColor))g.FillPath(brush,path);
            if(BorderColor.HasValue)using(var pen=new Pen(BorderColor.Value))g.DrawPath(pen,path);
        }
    }
}

// A compact R+ brand tile and a numbered step badge. Both are pure GDI shapes,
// so they render identically at 100/125/150/200% DPI.
internal sealed class BrandMark : Control
{
    public BrandMark() { DoubleBuffered=true;SetStyle(ControlStyles.AllPaintingInWmPaint|ControlStyles.UserPaint,true); }
    protected override void OnPaint(PaintEventArgs e)
    {
        var g=e.Graphics;g.Clear(RoundedSurface.BackgroundOf(Parent));g.SmoothingMode=SmoothingMode.AntiAlias;
        var r=new RectangleF(0,0,Width-1,Height-1);
        using(var path=RoundedSurface.Round(r,Math.Max(6,Width/4F)))
        using(var brush=new LinearGradientBrush(r,Color.FromArgb(18,160,140),UiPalette.AccentDeep,LinearGradientMode.ForwardDiagonal))g.FillPath(brush,path);
        using(var font=new Font("Segoe UI",Math.Max(9,Height*0.44F),FontStyle.Bold,GraphicsUnit.Pixel))
            TextRenderer.DrawText(g,"R",font,new Rectangle(0,0,Width,Height),Color.White,TextFormatFlags.HorizontalCenter|TextFormatFlags.VerticalCenter|TextFormatFlags.NoPrefix);
        using(var font=new Font("Segoe UI",Math.Max(7,Height*0.26F),FontStyle.Bold,GraphicsUnit.Pixel))
            TextRenderer.DrawText(g,"+",font,new Rectangle((int)(Width*0.58F),0,(int)(Width*0.42F),(int)(Height*0.62F)),Color.FromArgb(190,245,232),TextFormatFlags.HorizontalCenter|TextFormatFlags.VerticalCenter|TextFormatFlags.NoPrefix);
    }
}
internal sealed class StepBadge : Control
{
    readonly string number;
    public StepBadge(string value) { number=value;DoubleBuffered=true;SetStyle(ControlStyles.AllPaintingInWmPaint|ControlStyles.UserPaint,true); }
    protected override void OnPaint(PaintEventArgs e)
    {
        var g=e.Graphics;g.Clear(RoundedSurface.BackgroundOf(Parent));g.SmoothingMode=SmoothingMode.AntiAlias;
        var r=new RectangleF(0,0,Width-1,Height-1);
        using(var path=RoundedSurface.Round(r,Math.Min(r.Width,r.Height)/2F)) {
            using(var brush=new SolidBrush(UiPalette.Soft))g.FillPath(brush,path);
            using(var pen=new Pen(Color.FromArgb(178,222,213)))g.DrawPath(pen,path);
        }
        using(var font=new Font("Microsoft YaHei UI",Math.Max(8,Height*0.46F),FontStyle.Bold,GraphicsUnit.Pixel))
            TextRenderer.DrawText(g,number,font,new Rectangle(Point.Empty,Size),UiPalette.Accent,TextFormatFlags.HorizontalCenter|TextFormatFlags.VerticalCenter|TextFormatFlags.NoPrefix);
    }
}
internal sealed class ActionButton : Button
{
    bool hover;
    public UiVariant Variant=UiVariant.Soft;
    public UiIcon Icon=UiIcon.None;
    public bool Selected;
    public ActionButton() { DoubleBuffered=true;SetStyle(ControlStyles.AllPaintingInWmPaint|ControlStyles.UserPaint,true); }
    protected override void OnMouseEnter(EventArgs e) { hover=true;Invalidate();base.OnMouseEnter(e); }
    protected override void OnMouseLeave(EventArgs e) { hover=false;Invalidate();base.OnMouseLeave(e); }
    public override Size GetPreferredSize(Size proposed)
    {
        int width=proposed.Width>Padding.Horizontal+4?proposed.Width-Padding.Horizontal:10000;
        var size=TextRenderer.MeasureText(Text,Font,new Size(width,int.MaxValue),TextFormatFlags.WordBreak|TextFormatFlags.NoPrefix);
        int extra=(Icon!=UiIcon.None?Dp(20):0)+(Selected?Dp(16):0);
        return new Size(Math.Max(MinimumSize.Width,size.Width+Padding.Horizontal+extra),Math.Max(MinimumSize.Height,size.Height+Padding.Vertical));
    }
    int Dp(int v) { return Math.Max(1,(int)Math.Round(v*Font.Height/14F)); }
    protected override void OnPaint(PaintEventArgs e)
    {
        var g=e.Graphics;g.Clear(RoundedSurface.BackgroundOf(Parent));g.SmoothingMode=SmoothingMode.AntiAlias;if(Width<4 || Height<4)return;
        Color fill=Color.White,border=UiPalette.Line,text=ForeColor;
        bool gradient=false,outline=true;
        if(!Enabled) { fill=UiPalette.Disabled;border=UiPalette.Line;text=UiPalette.Muted; }
        else switch(Variant) {
            case UiVariant.Primary: fill=UiPalette.Accent;border=UiPalette.Accent;text=Color.White;gradient=true;outline=false;break;
            case UiVariant.Danger: fill=Color.White;border=Color.FromArgb(230,190,186);text=UiPalette.Danger;break;
            case UiVariant.Ghost: fill=Color.White;border=UiPalette.Line;text=UiPalette.Muted;break;
            case UiVariant.Chip: fill=UiPalette.Soft;border=Color.FromArgb(206,232,225);text=UiPalette.Accent;break;
            default: fill=Color.White;border=UiPalette.Line;text=UiPalette.Ink;break;
        }
        if(Enabled && Selected && Variant!=UiVariant.Primary) { fill=UiPalette.Soft;border=UiPalette.Accent;text=UiPalette.Accent; }
        if(Enabled && hover && Variant!=UiVariant.Primary)fill=ControlPaint.Light(fill,.35f);
        var rect=new RectangleF(1,1,Width-3,Height-3);
        using(var path=RoundedSurface.Round(rect,Math.Max(6,Font.Height/3F))) {
            if(gradient) { using(var brush=new LinearGradientBrush(rect,fill,UiPalette.AccentDeep,LinearGradientMode.ForwardDiagonal))g.FillPath(brush,path); }
            else using(var brush=new SolidBrush(fill))g.FillPath(brush,path);
            if(outline || (border!=UiPalette.Line))using(var pen=new Pen(border))g.DrawPath(pen,path);
        }
        int padL=Padding.Left,padR=Padding.Right;
        if(Icon!=UiIcon.None && Enabled) { DrawIcon(g,padL,Height/2F,text);padL+=Dp(20); }
        if(Selected && Enabled)padR+=Dp(16);
        var box=new Rectangle(padL,Padding.Top,Math.Max(1,Width-padL-padR),Math.Max(1,Height-Padding.Vertical));
        TextRenderer.DrawText(g,Text,Font,box,Enabled?text:UiPalette.Muted,TextFormatFlags.HorizontalCenter|TextFormatFlags.VerticalCenter|TextFormatFlags.WordBreak|TextFormatFlags.NoPrefix);
        if(Selected && Enabled) {
            float x=Width-Padding.Right-Dp(11),y=Height/2F,s=Dp(5);
            using(var pen=new Pen(text,Math.Max(1.6F,Font.Height/12F))) { g.DrawLines(pen,new[]{new PointF(x-s,y),new PointF(x-s/3,y+s*0.7F),new PointF(x+s,y-s*0.8F)}); }
        }
        if(Focused && ShowFocusCues)ControlPaint.DrawFocusRectangle(g,new Rectangle(5,5,Width-10,Height-10));
    }
    void DrawIcon(Graphics g,float x,float cy,Color color)
    {
        float s=Math.Max(9,Font.Height*0.78F),top=cy-s/2F;
        using(var pen=new Pen(color,Math.Max(1.4F,Font.Height/13F)))
        using(var brush=new SolidBrush(color)) {
            switch(Icon) {
                case UiIcon.Cloud:
                    g.DrawEllipse(pen,x+2,top+s*0.35F,s*0.42F,s*0.42F);
                    g.DrawEllipse(pen,x+s*0.3F,top+s*0.15F,s*0.5F,s*0.5F);
                    g.DrawLine(pen,x+2,top+s*0.78F,x+s*0.9F,top+s*0.78F);break;
                case UiIcon.Lan:
                case UiIcon.Monitor:
                    g.DrawRectangle(pen,x+1,top+s*0.12F,s*0.86F,s*0.56F);
                    g.DrawLine(pen,x+s*0.43F,top+s*0.68F,x+s*0.43F,top+s*0.85F);
                    g.DrawLine(pen,x+s*0.22F,top+s*0.86F,x+s*0.66F,top+s*0.86F);break;
                case UiIcon.Chevron:
                    g.DrawLines(pen,new[]{new PointF(x+s*0.25F,top+s*0.4F),new PointF(x+s*0.5F,top+s*0.62F),new PointF(x+s*0.75F,top+s*0.4F)});break;
                case UiIcon.Shield:
                    g.DrawLines(pen,new[]{new PointF(x+s*0.5F,top+s*0.1F),new PointF(x+s*0.85F,top+s*0.25F),new PointF(x+s*0.8F,top+s*0.62F),new PointF(x+s*0.5F,top+s*0.9F),new PointF(x+s*0.2F,top+s*0.62F),new PointF(x+s*0.15F,top+s*0.25F),new PointF(x+s*0.5F,top+s*0.1F)});break;
                case UiIcon.Copy:
                    g.DrawRectangle(pen,x+1,top+s*0.2F,s*0.56F,s*0.68F);
                    g.DrawLines(pen,new[]{new PointF(x+s*0.3F,top+s*0.08F),new PointF(x+s*0.88F,top+s*0.08F),new PointF(x+s*0.88F,top+s*0.68F)});break;
            }
        }
    }
}
