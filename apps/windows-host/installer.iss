#define VersionSource FileOpen("..\windows-rust\VERSION")
#define AppVersion Trim(FileRead(VersionSource))
#expr FileClose(VersionSource)
[Setup]
#ifdef LifecycleTest
AppId=RDPPlus.LifecycleFixture
Uninstallable=no
CreateUninstallRegKey=no
#else
AppId={{7EDEB7AC-55D5-419B-940F-66A5BCA051D4}
#endif
AppName=RDPPlus
AppVersion={#AppVersion}
; Per-machine: the SYSTEM helper must only run files that administrators control.
DefaultDirName={autopf}\RDPPlus
DefaultGroupName=RDPPlus
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\..\output
OutputBaseFilename=RDPPlus-Windows-{#AppVersion}-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\RDPPlus.exe
CloseApplications=no
RestartApplications=no

[Files]
Source: "..\..\output\windows\rdpplus-signal.exe"; DestName: "rdpplus-shutdown.exe"; Flags: dontcopy
Source: "..\..\output\windows\RDPPlus.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\output\windows\rdpplus-host.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\output\windows\rdpplus-service.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\output\windows\rdpplus-signal.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\output\windows\start-host.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\output\windows\WebRTC-NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\output\windows\Signal-NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\output\windows\NVENC-NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\output\windows\Rust-NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion
#ifndef LifecycleTest
#if FileExists("..\..\deps\virtual-av\NOTICE.txt")
Source: "..\..\deps\virtual-av\NOTICE.txt"; DestDir: "{app}"; DestName: "VirtualAV-NOTICE.txt"; Flags: ignoreversion
Source: "..\..\deps\virtual-av\obs-virtualcam\*"; DestDir: "{app}\virtual-av\obs-virtualcam"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: virtualav
Source: "..\..\deps\virtual-av\vbcable\*"; DestDir: "{app}\virtual-av\vbcable"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: virtualav
#endif

[Tasks]
Name: "virtualav"; Description: "自动安装虚拟麦克风（VB-Cable）与虚拟摄像头（用于远程视频通话）"; GroupDescription: "附加组件："
#endif

[Icons]
#ifndef LifecycleTest
Name: "{group}\RDPPlus"; Filename: "{app}\RDPPlus.exe"; WorkingDir: "{app}"
Name: "{autodesktop}\RDPPlus"; Filename: "{app}\RDPPlus.exe"; WorkingDir: "{app}"
Name: "{group}\Uninstall RDPPlus"; Filename: "{uninstallexe}"
#endif

[UninstallRun]
Filename: "{app}\rdpplus-service.exe"; Parameters: "--uninstall"; Flags: runhidden waituntilterminated; RunOnceId: "RemoveHelperService"
#ifndef LifecycleTest
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""RDPPlus Host"""; Flags: runhidden waituntilterminated; RunOnceId: "RemoveHostFirewallRule"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""RDPPlus Signal"""; Flags: runhidden waituntilterminated; RunOnceId: "RemoveSignalFirewallRule"
#if FileExists("..\..\deps\virtual-av\obs-virtualcam\obs-virtualcam-module64.dll")
Filename: "{sys}\regsvr32.exe"; Parameters: "/u /s ""{app}\virtual-av\obs-virtualcam\obs-virtualcam-module64.dll"""; Flags: runhidden waituntilterminated; RunOnceId: "UnregisterObsCam64"
Filename: "{syswow64}\regsvr32.exe"; Parameters: "/u /s ""{app}\virtual-av\obs-virtualcam\obs-virtualcam-module32.dll"""; Flags: runhidden waituntilterminated; RunOnceId: "UnregisterObsCam32"
#endif
#endif

#ifndef LifecycleTest
[Run]
Filename: "{app}\RDPPlus.exe"; Description: "安装完成后立即启动 RDPPlus"; Flags: nowait postinstall skipifsilent runasoriginaluser
#endif

[Code]
const
  StillRunning = 'RDPPlus 仍在运行。请关闭旧窗口或右键托盘图标选择“退出 RDPPlus”，然后重试。';

{ Per-user state of the installed copy; see TrayApplication.ClientDirectory. }
function ClientDir(): String;
begin
  Result := ExpandConstant('{localappdata}\RDPPlus\client');
end;

{ Versions up to 0.3.6 installed per user under LocalAppData\Programs. }
function OldDir(): String;
begin
  Result := ExpandConstant('{localappdata}\Programs\RDPPlus');
end;

function CheckStopped(const SessionDir: String): String;
var ResultCode: Integer;
begin
  Result := '';
  if not Exec(ExpandConstant('{tmp}\rdpplus-shutdown.exe'),
    '--desktop-command installer-state --session-dir "' + SessionDir + '"',
    ExpandConstant('{tmp}'), SW_HIDE, ewWaitUntilTerminated, ResultCode) or (ResultCode <> 0) then
    Result := StillRunning;
end;

procedure StopRunningRDPPlus(const UseShutdownHelper: Boolean);
var
  ResultCode: Integer;
begin
  if UseShutdownHelper then begin
    Exec(ExpandConstant('{tmp}\rdpplus-shutdown.exe'),
      '--desktop-command shutdown --session-dir "' + ClientDir() + '"',
      ExpandConstant('{tmp}'), SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Exec(ExpandConstant('{tmp}\rdpplus-shutdown.exe'),
      '--desktop-command shutdown --session-dir "' + OldDir() + '\client"',
      ExpandConstant('{tmp}'), SW_HIDE, ewWaitUntilTerminated, ResultCode);
  end;
  Exec(ExpandConstant('{sys}\sc.exe'), 'stop RDPPlusHelper', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec(ExpandConstant('{sys}\taskkill.exe'),
    '/F /T /IM RDPPlus.exe /IM rdpplus-host.exe /IM rdpplus-signal.exe /IM rdpplus-service.exe',
    '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(500);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  TrayMutex: String;
  Tries: Integer;
begin
  Result := '';
  ExtractTemporaryFile('rdpplus-shutdown.exe');
  StopRunningRDPPlus(True);
  for Tries := 1 to 4 do begin
    Result := CheckStopped(ClientDir());
    if Result = '' then Result := CheckStopped(OldDir() + '\client');
    TrayMutex := 'Local\RDPPlus-Tray-' + Uppercase(GetSHA256OfString(Uppercase(RemoveBackslashUnlessRoot(ExpandConstant('{app}')))));
    if (Result = '') and CheckForMutexes(TrayMutex) then
      Result := StillRunning;
    if Result = '' then Exit;
    Sleep(500);
  end;
end;

{ The rule covers every protocol of rdpplus-host.exe: WebRTC media and the RDPT UDP socket
  (dual-stack, random port). The host logs RDPT_GATHERED firewall=allowed|missing|off.
  The host runs as SYSTEM, where Windows cannot ask the user to allow network
  access, so without a rule the firewall drops direct connections and every
  session falls back to the relay. The old rule is removed first so upgrades
  don't stack copies. }
function AllowInbound(Name, Exe: String): Boolean;
var
  ResultCode: Integer;
begin
  Exec(ExpandConstant('{sys}\netsh.exe'), 'advfirewall firewall delete rule name="' + Name + '"', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Result := Exec(ExpandConstant('{sys}\netsh.exe'),
    'advfirewall firewall add rule name="' + Name + '" dir=in action=allow enable=yes profile=any program="' + Exe + '"',
    '', SW_HIDE, ewWaitUntilTerminated, ResultCode) and (ResultCode = 0);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  ResultCode: Integer;
begin
  if CurStep <> ssPostInstall then Exit;
#ifndef LifecycleTest
  { Media connects directly to the host; LAN pairing reaches the signal service. }
  if not AllowInbound('RDPPlus Host', ExpandConstant('{app}\rdpplus-host.exe')) or
     not AllowInbound('RDPPlus Signal', ExpandConstant('{app}\rdpplus-signal.exe')) then
    MsgBox('防火墙规则未能添加。远程控制仍可经服务器中转连接，但无法直连，抗丢包传输（RDPT）也只能走中转。可稍后在 Windows 防火墙中允许 rdpplus-host.exe。', mbInformation, MB_OK);
  if not Exec(ExpandConstant('{app}\rdpplus-service.exe'), '--install', ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, ResultCode) or (ResultCode <> 0) then
    MsgBox('管理员控制助手未能注册。普通远程控制不受影响，但无法操作 UAC 提示和锁屏。', mbInformation, MB_OK);
#if FileExists("..\..\deps\virtual-av\NOTICE.txt")
  if WizardIsTaskSelected('virtualav') then begin
    if FileExists(ExpandConstant('{app}\virtual-av\obs-virtualcam\obs-virtualcam-module64.dll')) then begin
      Exec(ExpandConstant('{sys}\regsvr32.exe'), '/s "' + ExpandConstant('{app}\virtual-av\obs-virtualcam\obs-virtualcam-module64.dll') + '"', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
      Exec(ExpandConstant('{syswow64}\regsvr32.exe'), '/s "' + ExpandConstant('{app}\virtual-av\obs-virtualcam\obs-virtualcam-module32.dll') + '"', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    end;
    if FileExists(ExpandConstant('{app}\virtual-av\vbcable\VBCABLE_Setup_x64.exe')) and
       not RegKeyExists(HKEY_LOCAL_MACHINE, 'SYSTEM\CurrentControlSet\Services\VBAudioVACWDM') then begin
      Exec(ExpandConstant('{app}\virtual-av\vbcable\VBCABLE_Setup_x64.exe'), '-i -h', ExpandConstant('{app}\virtual-av\vbcable'), SW_HIDE, ewWaitUntilTerminated, ResultCode);
    end;
  end;
#endif
  { Earlier per-user binaries and state remain available; first native start copies missing profile files. }
#endif
end;

function InitializeUninstall(): Boolean;
begin
  Result := MsgBox('确认卸载 RDPPlus？卸载时会自动关闭正在运行的 RDPPlus，并保留账号和偏好设置。', mbConfirmation, MB_OKCANCEL) = IDOK;
  if Result then
    StopRunningRDPPlus(False);
end;
