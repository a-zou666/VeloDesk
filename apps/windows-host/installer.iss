#define VersionSource FileOpen("..\windows-rust\VERSION")
#define AppVersion Trim(FileRead(VersionSource))
#define NumericVersion Copy(AppVersion, 1, Pos("-", AppVersion + "-") - 1) + ".0"
#expr FileClose(VersionSource)
#ifndef Arch
#define Arch "x64"
#endif
#if Arch == "arm64"
#define WinOutDir "..\..\output\windows-arm64"
#define InstallerArch "arm64"
#define OutputName "VeloDesk-Windows-" + AppVersion + "-arm64-Setup"
#else
#define WinOutDir "..\..\output\windows"
#define InstallerArch "x64compatible"
#define OutputName "VeloDesk-Windows-" + AppVersion + "-Setup"
#endif
[Setup]
#ifdef LifecycleTest
AppId=RDPPlus.LifecycleFixture
Uninstallable=no
CreateUninstallRegKey=no
#else
AppId={{7EDEB7AC-55D5-419B-940F-66A5BCA051D4}
#endif
AppName=VeloDesk
AppVersion={#AppVersion}
VersionInfoVersion={#NumericVersion}
VersionInfoTextVersion={#AppVersion}
VersionInfoProductName=VeloDesk
VersionInfoProductTextVersion={#AppVersion}
; Per-machine: the SYSTEM helper must only run files that administrators control.
DefaultDirName={autopf}\RDPPlus
#ifndef LifecycleTest
DisableDirPage=yes
UsePreviousAppDir=no
#endif
DefaultGroupName=VeloDesk
PrivilegesRequired=admin
ArchitecturesAllowed={#InstallerArch}
ArchitecturesInstallIn64BitMode={#InstallerArch}
OutputDir=..\..\output
OutputBaseFilename={#OutputName}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
SetupIconFile=..\windows-rust\VeloDesk.ico
UninstallDisplayIcon={app}\RDPPlus.exe
CloseApplications=no
RestartApplications=no

[Files]
Source: "{#WinOutDir}\rdpplus-signal.exe"; DestName: "rdpplus-shutdown.exe"; Flags: dontcopy
Source: "{#WinOutDir}\rdpplus-service.exe"; DestName: "rdpplus-control.exe"; Flags: dontcopy
Source: "{#WinOutDir}\RDPPlus.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#WinOutDir}\rdpplus-host.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#WinOutDir}\rdpplus-signal.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#WinOutDir}\start-host.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#WinOutDir}\WebRTC-NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#WinOutDir}\Signal-NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#WinOutDir}\NVENC-NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#WinOutDir}\Rust-NOTICE.txt"; DestDir: "{app}"; Flags: ignoreversion

#ifndef LifecycleTest
#if (Arch == "x64") && FileExists("..\..\deps\virtual-av\NOTICE.txt")
Source: "..\..\deps\virtual-av\NOTICE.txt"; DestDir: "{app}"; DestName: "VirtualAV-NOTICE.txt"; Flags: ignoreversion
Source: "..\..\deps\virtual-av\obs-virtualcam\*"; DestDir: "{app}\virtual-av\obs-virtualcam"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: virtualav
Source: "..\..\deps\virtual-av\vbcable\*"; DestDir: "{app}\virtual-av\vbcable"; Flags: onlyifdoesntexist uninsrestartdelete; Tasks: virtualav
#endif
#endif

#ifdef LifecycleTest
Source: "{#WinOutDir}\rdpplus-service.exe"; DestDir: "{app}"; Flags: ignoreversion
#else
; Register only after every executable has been installed, while [Files]
; failures can still abort installation and trigger rollback.
Source: "{#WinOutDir}\rdpplus-service.exe"; DestDir: "{app}"; Flags: ignoreversion; AfterInstall: InstallService
#endif

#ifndef LifecycleTest
#if Arch == "x64"
[Tasks]
Name: "virtualav"; Description: "自动安装虚拟麦克风（VB-Cable）与虚拟摄像头（用于远程视频通话）"; GroupDescription: "附加组件："
#endif
#endif

#ifndef LifecycleTest
[Registry]
Root: HKLM; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "VeloDesk"; ValueData: """{app}\RDPPlus.exe"" --tray-only"; Flags: uninsdeletevalue

[InstallDelete]
; Retire only the original default Start menu group and desktop shortcut.
Type: files; Name: "{autoprograms}\RDPPlus\RDPPlus.lnk"
Type: files; Name: "{autoprograms}\RDPPlus\Uninstall RDPPlus.lnk"
Type: dirifempty; Name: "{autoprograms}\RDPPlus"
Type: files; Name: "{group}\RDPPlus.lnk"
Type: files; Name: "{group}\Uninstall RDPPlus.lnk"
Type: files; Name: "{autodesktop}\RDPPlus.lnk"

[Icons]
Name: "{group}\VeloDesk"; Filename: "{app}\RDPPlus.exe"; WorkingDir: "{app}"
Name: "{autodesktop}\VeloDesk"; Filename: "{app}\RDPPlus.exe"; WorkingDir: "{app}"
Name: "{group}\Uninstall VeloDesk"; Filename: "{uninstallexe}"
#endif

#ifndef LifecycleTest
[UninstallRun]
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""RDPPlus Host"""; Flags: runhidden waituntilterminated; RunOnceId: "RemoveHostFirewallRule"
Filename: "{sys}\netsh.exe"; Parameters: "advfirewall firewall delete rule name=""RDPPlus Signal"""; Flags: runhidden waituntilterminated; RunOnceId: "RemoveSignalFirewallRule"
#if (Arch == "x64") && FileExists("..\..\deps\virtual-av\obs-virtualcam\obs-virtualcam-module64.dll")
Filename: "{sys}\regsvr32.exe"; Parameters: "/u /s ""{app}\virtual-av\obs-virtualcam\obs-virtualcam-module64.dll"""; Flags: runhidden waituntilterminated; RunOnceId: "UnregisterObsCam64"
Filename: "{syswow64}\regsvr32.exe"; Parameters: "/u /s ""{app}\virtual-av\obs-virtualcam\obs-virtualcam-module32.dll"""; Flags: runhidden waituntilterminated; RunOnceId: "UnregisterObsCam32"
#endif

[UninstallDelete]
Type: files; Name: "{commonappdata}\VeloDesk\Host\enrollment.dat.corrupt"
Type: files; Name: "{commonappdata}\VeloDesk\Host\enrollment.dat.corrupt.*"
#endif

#ifndef LifecycleTest
[Run]
Filename: "{app}\RDPPlus.exe"; Description: "安装完成后立即启动 VeloDesk"; Flags: nowait postinstall skipifsilent runasoriginaluser
#endif

[Code]
const
  StillRunning = 'VeloDesk 仍在运行。请关闭旧窗口或从托盘菜单退出，然后重试。';
  HelperKey = 'SYSTEM\CurrentControlSet\Services\RDPPlusHelper';
  RemoteUnconfirmed = $20000001;
var
  PreviousStart: Cardinal;
  RestorePending, ServiceReady: Boolean;

procedure InitializeWizard();
begin
  { Inno remembers the old group on upgrade. Keep custom groups intact. }
  if CompareText(WizardForm.GroupEdit.Text, 'RDPPlus') = 0 then
    WizardForm.GroupEdit.Text := 'VeloDesk';
end;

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

function DesktopCommand(const Helper, Command, SessionDir: String): Boolean;
var ResultCode: Integer;
begin
  Result := Exec(Helper, '--desktop-command ' + Command + ' --session-dir "' + SessionDir + '"',
    ExtractFileDir(Helper), SW_HIDE, ewWaitUntilTerminated, ResultCode) and (ResultCode = 0);
end;

function DesktopControl(const Control, Command, Directory: String): Boolean;
var Code: Integer;
begin
  Result := Exec(Control, Command + ' "' + Directory + '"', ExtractFileDir(Control),
    SW_HIDE, ewWaitUntilTerminated, Code) and (Code = 0);
end;

function DesktopStopped(const Helper, Directory, SessionDir: String): Boolean;
var TrayMutex: String;
begin
  TrayMutex := 'Local\RDPPlus-Tray-' + Uppercase(GetSHA256OfString(Uppercase(RemoveBackslashUnlessRoot(Directory))));
  Result := not CheckForMutexes(TrayMutex) and DesktopCommand(Helper, 'installer-state', SessionDir);
end;

function StopDesktop(const Helper, Control: String): String;
var Directory, LegacyDirectory: String;
begin
  Result := StillRunning;
  Directory := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  LegacyDirectory := RemoveBackslashUnlessRoot(OldDir());
  { Signal all tray owners before addressing any bridge they could respawn. }
  if not DesktopControl(Control, '--shutdown-tray', Directory) then Exit;
  if DirExists(LegacyDirectory) then
    if not DesktopControl(Control, '--shutdown-tray', LegacyDirectory) then Exit;
  if not DesktopCommand(Helper, 'shutdown', ClientDir()) then
    Log('Desktop bridge did not confirm shutdown, waiting for process exit');
  if DirExists(LegacyDirectory) then
    if not DesktopCommand(Helper, 'shutdown', LegacyDirectory + '\client') then
      Log('Legacy bridge did not confirm shutdown, waiting for process exit');
  { Native wait covers both images before terminating pinned stragglers. }
  if not DesktopControl(Control, '--wait-desktop', Directory) then Exit;
  if DirExists(LegacyDirectory) then
    if not DesktopControl(Control, '--wait-desktop', LegacyDirectory) then Exit;
  if not DesktopStopped(Helper, Directory, ClientDir()) then Exit;
  if DirExists(LegacyDirectory) then
    if not DesktopStopped(Helper, LegacyDirectory, LegacyDirectory + '\client') then Exit;
  Result := '';
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var ResultCode: Integer;
begin
#ifndef LifecycleTest
  if CompareText(RemoveBackslashUnlessRoot(ExpandConstant('{app}')), ExpandConstant('{autopf}\RDPPlus')) <> 0 then begin
    Result := '无人值守服务只能安装在系统 Program Files 下的 RDPPlus 目录。';
    Exit;
  end;
#endif
  ExtractTemporaryFile('rdpplus-shutdown.exe');
  ExtractTemporaryFile('rdpplus-control.exe');
  Result := StopDesktop(ExpandConstant('{tmp}\rdpplus-shutdown.exe'), ExpandConstant('{tmp}\rdpplus-control.exe'));
  if Result <> '' then Exit;
#ifndef LifecycleTest
  { --stop snapshots both the Start value and prior running state in upgrade.dat.
    Upgrade must never call --uninstall or delete enrollment.dat. }
  if RestorePending then Exit;
  PreviousStart := 0;
  if RegKeyExists(HKLM, HelperKey) then begin
    if not RegQueryDWordValue(HKLM, HelperKey, 'Start', PreviousStart) or
       (PreviousStart < 2) or (PreviousStart > 4) then begin
      Result := '无法读取 VeloDesk 服务的启动配置。';
      Exit;
    end;
  end;
  if not Exec(ExpandConstant('{tmp}\rdpplus-control.exe'), '--stop', ExpandConstant('{tmp}'), SW_HIDE, ewWaitUntilTerminated, ResultCode) or (ResultCode <> 0) then begin
    Result := '无法停止 VeloDesk 服务，错误代码 ' + IntToStr(ResultCode);
    Exit;
  end;
  RestorePending := True;
#endif
end;

#ifndef LifecycleTest
procedure InstallService();
var ResultCode: Integer;
begin
  ServiceReady := Exec(ExpandConstant('{app}\rdpplus-service.exe'), '--install ' + IntToStr(PreviousStart),
    ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, ResultCode) and (ResultCode = 0);
  if not ServiceReady then
    RaiseException('无法注册或启动 VeloDesk 服务，错误代码 ' + IntToStr(ResultCode));
end;

function GetCustomSetupExitCode(): Integer;
begin
  Result := 0;
  if not ServiceReady then Result := 1;
end;

procedure DeinitializeSetup();
var Code: Integer;
begin
  if not RestorePending then Exit;
  if not Exec(ExpandConstant('{tmp}\rdpplus-control.exe'), '--rollback ' + IntToStr(PreviousStart),
      ExpandConstant('{tmp}'), SW_HIDE, ewWaitUntilTerminated, Code) or (Code <> 0) then begin
    Log('VeloDesk service rollback failed, code ' + IntToStr(Code));
    SuppressibleMsgBox('无法恢复 VeloDesk 服务启动配置，错误代码 ' + IntToStr(Code), mbError, MB_OK, IDOK);
  end;
end;
#endif

procedure CurStepChanged(CurStep: TSetupStep);
var
  ResultCode: Integer;
begin
  if CurStep <> ssPostInstall then Exit;
#ifndef LifecycleTest
  if not ServiceReady then Abort;
  RestorePending := False;
#if (Arch == "x64") && FileExists("..\..\deps\virtual-av\NOTICE.txt")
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

{ The built-in uninstaller asks for confirmation first. Never erase the
  enrollment from InitializeUninstall, where the user can still cancel. }
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var ResultCode: Integer;
begin
  if CurUninstallStep <> usUninstall then Exit;
  if StopDesktop(ExpandConstant('{app}\rdpplus-signal.exe'), ExpandConstant('{app}\rdpplus-service.exe')) <> '' then
    RaiseException(StillRunning);
  if not Exec(ExpandConstant('{app}\rdpplus-service.exe'), '--uninstall', ExpandConstant('{app}'), SW_HIDE, ewWaitUntilTerminated, ResultCode) then
    RaiseException('无法启动服务卸载程序，错误代码 ' + IntToStr(ResultCode));
  if ResultCode = RemoteUnconfirmed then begin
    Log('Local enrollment removed. Server revocation was not confirmed.');
    SuppressibleMsgBox('本机服务和凭据已移除，但未能确认服务器已撤销无人值守授权。请联网后使用原账号检查该设备，必要时撤销授权。', mbError, MB_OK, IDOK);
  end else if ResultCode <> 0 then
    RaiseException('无法移除服务和无人值守授权，错误代码 ' + IntToStr(ResultCode));
end;
