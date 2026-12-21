"""Android-to-Windows media check using a dedicated emulator and synthetic host."""
import argparse
import json
import os
import re
from pathlib import Path
import secrets
import subprocess
import time
import ctypes
import sys
from ctypes import wintypes

ROOT = Path(__file__).resolve().parents[1]
ADB = Path(os.environ["LOCALAPPDATA"]) / "Android/Sdk/platform-tools/adb.exe"


# Host log lines start with HH:MM:SS.mmm; tokens are matched without it.
def host_text(text):
    return re.sub(r'(?m)^\d\d:\d\d:\d\d\.\d{3} ', '', text)


def main():
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser()
    parser.add_argument("--serial", default="emulator-5580")
    parser.add_argument("--release", action="store_true")
    args = parser.parse_args()
    if not args.serial.startswith("emulator-"):
        raise RuntimeError("Use a dedicated test emulator, not a physical device")

    def adb(*arguments, **kwargs):
        return subprocess.run([str(ADB), "-s", args.serial, *arguments], check=True, **kwargs)

    if adb("shell", "getprop", "sys.boot_completed", capture_output=True).stdout.strip() != b"1":
        raise RuntimeError("Wait for the test emulator to finish booting")
    adb("install", "-r", str(ROOT / "apps/android/app/build/outputs/apk/debug/app-debug.apk"), capture_output=True)
    adb("install", "-r", str(ROOT / "apps/android/app/build/outputs/apk/androidTest/debug/app-debug-androidTest.apk"), capture_output=True)
    adb("shell", "settings", "put", "secure", "show_ime_with_hard_keyboard", "1", capture_output=True)
    directory = ROOT / "tmp" / ("android-media-" + secrets.token_hex(8))
    directory.mkdir()
    # Protect the directory before copying the enrollment secret or pairing data.
    quoted = str(directory).replace("'", "''")
    security = "$ErrorActionPreference='Stop';$s=New-Object System.Security.AccessControl.DirectorySecurity;$s.SetAccessRuleProtection($true,$false);$s.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new([System.Security.Principal.WindowsIdentity]::GetCurrent().User,'FullControl','ContainerInherit,ObjectInherit','None','Allow'));Set-Acl -LiteralPath '" + quoted + "' -AclObject $s"
    subprocess.run(["pwsh.exe", "-NoProfile", "-Command", security], check=True, capture_output=True)
    configuration = json.loads((ROOT / "output/server/public-server.json").read_text(encoding="utf-8-sig"))
    config_path = directory / "test-server.json"
    config_path.write_text(json.dumps(configuration), encoding="utf-8")
    signal = host = None
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateEventW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
    kernel.CreateEventW.restype = wintypes.HANDLE
    kernel.SetEvent.argtypes = [wintypes.HANDLE]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    event_name = "Local\\RDPPlus-Media-Test-" + secrets.token_hex(16)
    stop_event = kernel.CreateEventW(None, True, False, event_name)
    if not stop_event:
        raise ctypes.WinError(ctypes.get_last_error())
    signal_log = (directory / "signal.log").open("w", encoding="utf-8")
    host_log = (directory / "host.log").open("w", encoding="utf-8")
    print("Fixture logs:", directory.relative_to(ROOT), flush=True)
    try:
        signal = subprocess.Popen([str(ROOT / "output/windows/rdpplus-signal.exe"), "--public-config", str(config_path), "--session-dir", str(directory)], stdout=signal_log, stderr=signal_log, creationflags=subprocess.CREATE_NO_WINDOW)
        deadline = time.monotonic() + 20
        while not (directory / "pairing.txt").exists():
            if signal.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("Public signal test bridge did not start")
            time.sleep(0.1)
        host_env = dict(os.environ, RDPPLUS_STOP_EVENT=event_name, RDPPLUS_PARENT_PID=str(os.getpid()))
        host = subprocess.Popen([str(ROOT / "build/native/apps/windows-host/rdpplus-media-test-host.exe"), str(directory / "host.conf")], stdout=host_log, stderr=host_log, creationflags=subprocess.CREATE_NO_WINDOW, env=host_env)
        pairing = (directory / "pairing.txt").read_bytes()
        # A run-as pipe puts the short-lived link in app-private storage without
        # putting credentials in command-line arguments or tool output.
        adb("shell", "run-as", "dev.rdpplus.client", "mkdir", "-p", "files", capture_output=True)
        adb("shell", "run-as", "dev.rdpplus.client", "sh", "-c", "'cat > files/media-test-link.txt'", input=pairing, capture_output=True)
        runner="MediaConnectionInstrumentation"
        if args.release:
            # Seed test data while debuggable, then upgrade to the real distribution
            # APK. The signed instrumentation runs without run-as or reflection.
            adb("install", "-r", str(ROOT / "apps/android/app/build/outputs/apk/release/app-release.apk"), capture_output=True)
            runner="ReleaseMediaInstrumentation"
        result = adb("shell", "am", "instrument", "-w", "dev.rdpplus.client.test/dev.rdpplus.client."+runner, capture_output=True, timeout=200)
        output = result.stdout.decode("utf-8", errors="replace")
        (directory / "result.txt").write_text(output, encoding="utf-8")
        print(output, flush=True)
        if "PASS: rendered=" not in output:
            raise RuntimeError("Android media integration failed; see fixture logs")
        host_log.flush()
        host_events = host_text((directory / "host.log").read_text(encoding="utf-8"))
        if "TEST_CURSOR_SUBSCRIBE" not in host_events or "TEST_CURSOR_IMAGE id=" not in host_events:
            raise RuntimeError("Cursor image capability was not negotiated")
        if "CURSOR_IMAGE_INVALID" in output:
            raise RuntimeError("Android rejected a cursor image")
        if not args.release:
            if not re.search(r"TRANSPORT peer_connections=1 topology=relay carrier=(rdpt|webrtc)", output):
                raise RuntimeError("Android did not confirm one relayed connection and one selected video carrier")
        if args.release:
            host_log.flush()
            events=host_text((directory/'host.log').read_text(encoding='utf-8'))
            expected=[]
            for scan in [30,48,46,2,3,4,57,28,14,1]:expected += [(scan,1),(scan,0)]
            expected += [(29,1),(46,1),(46,0),(29,0),(1,1),(1,0)]
            actual=[line for line in events.splitlines() if line.startswith('TEST_KEY ')]
            assert actual==[f'TEST_KEY {scan} {down}' for scan,down in expected],actual
            clicks=[line for line in events.splitlines() if line.startswith('TEST_INPUT 3 ') and line.split()[-2]=='0']
            assert len(clicks)==2 and clicks[0].endswith(' 0 1') and clicks[1].endswith(' 0 0'),clicks
            targets=re.search(r'releasedTargets=([0-9,;]+)',output)
            assert targets,output
            released=[tuple(map(int,value.split(','))) for value in targets[1].strip(';').split(';')]
            assert len(released)==3,released
            # A captured pointer must travel as raw deltas, never as screen
            # positions: an absolute warp is what makes locked game cameras spin.
            relative=[tuple(map(int,line.split()[1:3])) for line in events.splitlines() if line.startswith('TEST_RELATIVE ')]
            assert relative,'captured pointer sent no relative motion'
            assert sum(x for x,_ in relative)==0 and sum(y for _,y in relative)==0,relative
            assert 'TEST_MOUSE_MODE 1' in events and 'TEST_MOUSE_MODE 0' in events,'relative mouse mode was not negotiated'
            assert 'TEST_HOST_INFO ' in events,'client never asked which host build is serving the session'
            moves=[tuple(map(int,line.split()[2:4])) for line in events.splitlines() if line.startswith('TEST_INPUT 2 ')]
            assert moves==released,moves
            print("PASS: distribution APK over public TURN; exact keys and balanced click, relative captured deltas, three release/recapture cycles; 50 idle and 150 hover-exit events sent no movement.",flush=True)
            return
        for name in ("fullscreen", "mouse", "keyboard", "phone-keyboard", "portrait", "tools"):
            filename = "android-013-" + name + ".png"
            screenshot = adb("exec-out", "run-as", "dev.rdpplus.client", "cat", "cache/" + filename, capture_output=True).stdout
            (directory / filename).write_bytes(screenshot)
        host_log.flush()
        events = host_text((directory / "host.log").read_text(encoding="utf-8"))
        if "TEST_CLIPBOARD units=20" not in events:
            raise RuntimeError("Android clipboard text did not reach the synthetic host")
        for x, y in ((0, 0), (639, 0), (0, 359), (639, 359)):
            if f"TEST_INPUT 3 {x} {y} 0 1" not in events:
                raise RuntimeError(f"Synthetic host missed corner input {x},{y}")
        key_events = [line for line in events.splitlines() if line.startswith("TEST_KEY ")]
        expected = [(29, 1), (46, 1), (46, 0), (29, 0), (347, 1), (18, 1), (18, 0), (347, 0), (42, 1), (30, 1), (30, 0), (42, 0), (28, 1), (28, 0), (14, 1), (14, 0), (28, 1), (28, 0)]
        expected += [(29,1),(46,1),(46,0),(29,0),(347,1),(18,1),(18,0),(347,0),(56,1),(15,1),(15,0),(56,0),(87,1),(87,0)]
        for scan in [18,32,30,1,30,48,46,2,3,4,57,28,14,1]:
            expected += [(scan,1),(scan,0)]
        if key_events != [f"TEST_KEY {code} {down}" for code, down in expected]:
            raise RuntimeError("Synthetic host received incorrect plain-key or modifier down/up sequence")
        clicks=[line for line in events.splitlines() if line.startswith('TEST_INPUT 3 320 170 0 ')]
        assert clicks==['TEST_INPUT 3 320 170 0 '+str(v) for v in [1,0,1,0,1,0,1]],clicks
        after_last_down=events.rsplit('TEST_INPUT 3 320 170 0 1',1)[1]
        assert 'TEST_RELEASE_ALL' in after_last_down.split('TEST_KEY 30 1')[0], 'cancel left mouse held remotely'
        def text_event(value):
            payload = value.encode("utf-16le")
            value_hash = 2166136261
            for byte in payload:
                value_hash = ((value_hash ^ byte) * 16777619) & 0xffffffff
            return f"TEST_TEXT units={len(payload) // 2} hash={value_hash}"
        if [line for line in events.splitlines() if line.startswith("TEST_TEXT ")] != [text_event("你好🙂"), text_event("abc")]:
            raise RuntimeError("IME committed text was lost, duplicated, or sent while composing")
        print("PASS: host recorded all four corners, balanced key chords, exact Chinese/emoji/ASCII text only after commit; screenshots saved.", flush=True)
    finally:
        # Let the native peer close its TURN allocations before ending the bridge.
        kernel.SetEvent(stop_event)
        if host is not None:
            try:
                host.wait(timeout=18)
            except subprocess.TimeoutExpired:
                host.terminate()
        for process in (host, signal):
            if process is not None and process.poll() is None:
                process.terminate()
                process.wait(timeout=10)
        kernel.CloseHandle(stop_event)
        signal_log.close()
        host_log.close()
        for name in ("test-server.json", "host.conf", "pairing.txt"):
            path = directory / name
            if path.exists():
                path.unlink()
        # The emulator's data lives in the workspace; leave no usable pairing link.
        if not args.release:
            adb("shell", "run-as", "dev.rdpplus.client", "rm", "-f", "files/media-test-link.txt", capture_output=True)


if __name__ == "__main__":
    main()
