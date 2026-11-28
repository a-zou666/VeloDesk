"""Collect notices for the pinned Go modules; reads the workspace module cache."""
import argparse
import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument("--output", required=True)
args = parser.parse_args()
raw = subprocess.check_output(["go", "list", "-deps", "-json", "."], cwd=ROOT / "services/signal", text=True, encoding="utf-8")
decoder = json.JSONDecoder()
modules = {}
while raw.strip():
    raw = raw.lstrip()
    package, offset = decoder.raw_decode(raw)
    module = package.get("Module")
    if module:
        modules[module["Path"]] = module
    raw = raw[offset:]
notices = ["RDPPlus signaling and TURN dependency notices\n"]
for module in modules.values():
    if module.get("Main"):
        continue
    directory = Path(module["Dir"])
    files = sorted(p for p in directory.iterdir() if p.is_file() and p.name.upper().startswith(("LICENSE", "COPYING", "NOTICE")))
    if not files:
        raise RuntimeError("No license found for " + module["Path"])
    notices.append("\n=== " + module["Path"] + " " + module["Version"] + " ===\n")
    for path in files:
        notices.append(path.read_text(encoding="utf-8", errors="replace") + "\n")
goroot = Path(subprocess.check_output(["go", "env", "GOROOT"], text=True).strip())
notices.append("\n=== Go runtime and standard library ===\n" + (goroot / "LICENSE").read_text())
target = ROOT / args.output
target.parent.mkdir(parents=True, exist_ok=True)
target.write_text("\n".join(notices), encoding="utf-8")
print("Collected Go dependency licenses")
