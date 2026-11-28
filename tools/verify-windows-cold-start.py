"""Cold-start the packaged app in an isolated workspace profile; no desktop input."""
import ctypes as c
from ctypes import wintypes as w
import json, os, secrets, shutil, subprocess, time
from pathlib import Path

ROOT=Path(__file__).resolve().parents[1]
directory=ROOT/'tmp'/('cold-start-'+secrets.token_hex(6));directory.mkdir()
for name in ('RDPPlus.exe','rdpplus-signal.exe'):
    shutil.copy2(ROOT/'output/windows'/name,directory/name)
u=c.WinDLL('user32',use_last_error=True)
callback=c.WINFUNCTYPE(w.BOOL,w.HWND,w.LPARAM)
u.EnumWindows.argtypes=[callback,w.LPARAM]
u.GetWindowThreadProcessId.argtypes=[w.HWND,c.POINTER(w.DWORD)]
u.IsWindowVisible.argtypes=[w.HWND]
u.GetWindowTextW.argtypes=[w.HWND,w.LPWSTR,c.c_int]
u.GetClassNameW.argtypes=[w.HWND,w.LPWSTR,c.c_int]
u.GetWindowRect.argtypes=[w.HWND,c.POINTER(w.RECT)]
def app_windows():
    # Query only process ids for this unique test profile; never print URLs.
    pattern=str(directory/'client/browser').replace("'","''")
    launcher=str(directory/'RDPPlus.exe').replace("'","''")
    backend=str(directory/'rdpplus-signal.exe').replace("'","''")
    query="Get-CimInstance Win32_Process | Where-Object { ($_.Name -match '^(chrome|msedge)\\.exe$' -and $_.CommandLine -like '*"+pattern+"*') -or $_.ExecutablePath -eq '"+launcher+"' -or $_.ExecutablePath -eq '"+backend+"' } | ForEach-Object { $_.ProcessId }"
    pids={int(x) for x in subprocess.check_output(['pwsh.exe','-NoProfile','-Command',query],text=True).split()}
    found=[]
    @callback
    def visit(hwnd,_):
        pid=w.DWORD();u.GetWindowThreadProcessId(hwnd,c.byref(pid))
        if pid.value in pids and u.IsWindowVisible(hwnd):
            title=c.create_unicode_buffer(256);kind=c.create_unicode_buffer(256);rect=w.RECT()
            u.GetWindowTextW(hwnd,title,256);u.GetClassNameW(hwnd,kind,256);u.GetWindowRect(hwnd,c.byref(rect))
            if rect.right-rect.left>200 and rect.bottom-rect.top>200:
                found.append(dict(title=title.value,kind=kind.value,width=rect.right-rect.left,height=rect.bottom-rect.top))
        return True
    u.EnumWindows(visit,0)
    return found

print('Fixture:',directory.relative_to(ROOT),flush=True)
child=subprocess.Popen([str(directory/'RDPPlus.exe')],cwd=directory,creationflags=subprocess.CREATE_NO_WINDOW)
try:
    windows=[]
    for _ in range(15):
        time.sleep(1)
        if child.poll() is not None:raise RuntimeError('Launcher exited before showing the app')
        windows=app_windows()
        if len(windows)==1 and windows[0]['title']=='RDPPlus':break
    report={'first_launch':windows}
    (directory/'startup.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
    print(json.dumps(report),flush=True)
    assert len(windows)==1 and windows[0]['title']=='RDPPlus','First launch did not produce one complete app window'
    subprocess.run([str(directory/'RDPPlus.exe')],cwd=directory,check=True,timeout=10,creationflags=subprocess.CREATE_NO_WINDOW)
    time.sleep(2)
    windows=app_windows();report['second_launch']=windows
    (directory/'startup.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
    assert len(windows)==1 and windows[0]['title']=='RDPPlus','Second launch left duplicate/blank windows'
    print('PASS: fresh profile opens one RDPPlus window; second launch keeps one window.',flush=True)
finally:
    subprocess.run([str(directory/'rdpplus-signal.exe'),'--desktop-command','shutdown','--session-dir',str(directory/'client')],cwd=directory,timeout=40,check=True,creationflags=subprocess.CREATE_NO_WINDOW)
    child.wait(timeout=15)
    time.sleep(1)
    assert not app_windows(),'Fixture browser window survived graceful exit'
