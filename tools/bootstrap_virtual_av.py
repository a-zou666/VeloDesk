import json
import os
import pathlib
import sys
import tempfile
import urllib.request
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "deps" / "virtual-av"
VBCABLE_DIR = OUT / "vbcable"
OBSCAM_DIR = OUT / "obs-virtualcam"

UA = "RDPPlus-Bootstrap/1.0"


def download(url: str, dest: pathlib.Path, timeout: int = 120) -> None:
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=timeout) as resp, open(dest, "wb") as f:
        total = int(resp.headers.get("Content-Length") or 0)
        read = 0
        while True:
            chunk = resp.read(1024 * 256)
            if not chunk:
                break
            f.write(chunk)
            read += len(chunk)
        if total and read < total:
            raise RuntimeError(f"Incomplete download from {url}: {read}/{total}")


def fetch_vbcable() -> bool:
    if (VBCABLE_DIR / "VBCABLE_Setup_x64.exe").is_file() and any(VBCABLE_DIR.glob("*.inf")):
        print("VB-Cable already present")
        return True
    VBCABLE_DIR.mkdir(parents=True, exist_ok=True)
    urls = [
        "https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack45.zip",
        "https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack43.zip",
    ]
    with tempfile.TemporaryDirectory() as td:
        zpath = pathlib.Path(td) / "vbcable.zip"
        ok = False
        for url in urls:
            try:
                print(f"Downloading {url}...")
                download(url, zpath, timeout=60)
                ok = True
                break
            except Exception as e:
                print(f"Failed {url}: {e}", file=sys.stderr)
        if not ok:
            return False
        with zipfile.ZipFile(zpath) as zf:
            for member in zf.infolist():
                if member.is_dir():
                    continue
                name = pathlib.Path(member.filename).name
                # Keep setup x64 and driver files (.inf/.cat/.sys/.exe); skip unused docs/32-bit setup
                lower = name.lower()
                if lower.endswith((".txt", ".pdf")) or lower == "vbcable_setup.exe":
                    continue
                target = VBCABLE_DIR / name
                with zf.open(member) as src, open(target, "wb") as dst:
                    dst.write(src.read())
    if not (VBCABLE_DIR / "VBCABLE_Setup_x64.exe").is_file():
        raise RuntimeError("VBCABLE_Setup_x64.exe missing after extraction")
    print(f"VB-Cable extracted to {VBCABLE_DIR}")
    return True


def obs_zip_urls() -> list[str]:
    urls = []
    try:
        req = urllib.request.Request(
            "https://api.github.com/repos/obsproject/obs-studio/releases/latest",
            headers={"User-Agent": UA, "Accept": "application/vnd.github+json"},
        )
        with urllib.request.urlopen(req, timeout=20) as resp:
            data = json.loads(resp.read().decode("utf-8"))
        for asset in data.get("assets", []):
            name = asset.get("name", "")
            if name.endswith("-Windows-x64.zip") or (name.endswith("-Windows.zip") and "Full" not in name):
                u = asset.get("browser_download_url", "")
                if u:
                    urls.append(u)
                    # Also try official Fastly CDN mirror
                    urls.append(f"https://cdn-fastly.obsproject.com/downloads/{name}")
    except Exception as e:
        print(f"GitHub release query failed: {e}", file=sys.stderr)
    urls.extend([
        "https://cdn-fastly.obsproject.com/downloads/OBS-Studio-31.0.2-Windows-x64.zip",
        "https://cdn-fastly.obsproject.com/downloads/OBS-Studio-31.0.1-Windows-x64.zip",
        "https://cdn-fastly.obsproject.com/downloads/OBS-Studio-30.2.3-Windows-x64.zip",
    ])
    return urls


def fetch_obscam() -> bool:
    d64 = OBSCAM_DIR / "obs-virtualcam-module64.dll"
    d32 = OBSCAM_DIR / "obs-virtualcam-module32.dll"
    if d64.is_file() and d32.is_file():
        print("OBS VirtualCam DLLs already present")
        return True
    OBSCAM_DIR.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as td:
        zpath = pathlib.Path(td) / "obs.zip"
        ok = False
        for url in obs_zip_urls():
            try:
                print(f"Downloading {url}...")
                download(url, zpath, timeout=180)
                ok = True
                break
            except Exception as e:
                print(f"Failed {url}: {e}", file=sys.stderr)
        if not ok:
            return False
        wanted = {
            "obs-virtualcam-module64.dll": d64,
            "obs-virtualcam-module32.dll": d32,
        }
        with zipfile.ZipFile(zpath) as zf:
            for member in zf.infolist():
                if member.is_dir():
                    continue
                base = pathlib.Path(member.filename).name.lower()
                if base in wanted:
                    with zf.open(member) as src, open(wanted[base], "wb") as dst:
                        dst.write(src.read())
    if not (d64.is_file() and d32.is_file()):
        raise RuntimeError("obs-virtualcam-module DLLs missing after extraction")
    print(f"OBS VirtualCam DLLs extracted to {OBSCAM_DIR}")
    return True


def write_notice() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "NOTICE.txt").write_text(
        "RDPPlus bundled Virtual Audio/Video components (for personal remote video calls):\n"
        "1. VB-Audio Virtual Cable (VB-Cable) - Freeware virtual audio driver by VB-Audio Software.\n"
        "   https://vb-audio.com/Cable/\n"
        "2. OBS Virtual Camera DirectShow module (obs-virtualcam-module64.dll / 32.dll)\n"
        "   Extracted from OBS Studio (GPLv2): https://github.com/obsproject/obs-studio\n",
        encoding="utf-8",
    )


def main() -> int:
    ok1 = fetch_vbcable()
    ok2 = fetch_obscam()
    if not (ok1 and ok2):
        print("ERROR: Could not fetch all virtual-av components", file=sys.stderr)
        return 1
    write_notice()
    print("bootstrap_virtual_av complete")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
