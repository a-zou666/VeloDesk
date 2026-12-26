"""Run the real host and Windows viewer across the loopback RDPT test relay.

Default release gate: NVENC (unforced) and Media Foundation, ten minutes
of settled idle per encoder and 40 independent wakes of each kind.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def run(binary, env, args, timeout):
    result = subprocess.run([binary, *args], cwd=ROOT, env=env, timeout=timeout,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, errors="replace")
    print(result.stdout, flush=True)
    if result.returncode:
        raise RuntimeError(f"{args} exited with {result.returncode}")
    return result.stdout


def verify(text, mode, seconds, repeats):
    initialized = re.findall(r"RDPT_ENCODER initialized=(\S+)", text)
    if not initialized or any(label not in ({"nvenc"} if mode == "nvenc"
                              else {"mf_hw", "mf_sw"}) for label in initialized):
        raise RuntimeError(f"requested {mode}, observed {initialized}")
    idle = re.findall(r"IDLE seconds=(\d+) media_frames=(\d+) wire_bytes=(\d+) "
                      r"fec_bytes=(\d+) key_requests=(\d+) warnings=(\d+)", text)
    if len(idle) != 1:
        raise RuntimeError("missing unique IDLE measurement")
    duration, frames, wire, parity, requests, warnings = map(int, idle[0])
    if duration != seconds or not 0 < wire <= 1500 * seconds or any(
            (frames, parity, requests, warnings)):
        raise RuntimeError(f"idle gate failed {idle}")
    rows = re.findall(r"WAKE kind=(\w+) n=(\d+) p95_us=(\d+)", text)
    if len(rows) != 4 or {k for k, _, _ in rows} != {"pixel", "chroma", "cursor", "input"}:
        raise RuntimeError(f"incomplete wake measurements {rows}")
    for kind, n, latency in rows:
        if int(n) != repeats or int(latency) >= 16000:
            raise RuntimeError(f"{kind} n={n} p95={latency}us")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=ROOT / "build/native/apps/windows-host/rdpt_host_tests.exe")
    parser.add_argument("--encoder", choices=("nvenc", "mf", "both"), default="both")
    parser.add_argument("--seconds", type=int, default=600)
    parser.add_argument("--repeats", type=int, default=40)
    args = parser.parse_args()
    if args.seconds < 1 or args.repeats < 1:
        parser.error("positive duration and repetitions required")
    failed = False
    for mode in (["nvenc", "mf"] if args.encoder == "both" else [args.encoder]):
        env = os.environ.copy()
        for key in list(env):
            if key.upper() in {"HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY"} and "10808" in env[key]:
                env.pop(key)
        env.pop("RDPPLUS_RDPT_ENCODER", None)
        if mode == "mf":
            env["RDPPLUS_RDPT_ENCODER"] = "software"
        print(f"encoder={mode} seconds={args.seconds} repeats={args.repeats}", flush=True)
        try:
            text = run(args.binary, env, ["--idle", str(args.seconds), str(args.repeats)],
                       args.seconds + 45 + 16 * args.repeats)
            verify(text, mode, args.seconds, args.repeats)
        except (RuntimeError, subprocess.TimeoutExpired) as exc:
            print(f"FAIL negotiated {mode} {exc}", file=sys.stderr)
            failed = True
        try:
            text = run(args.binary, env, ["--legacy"], 90)
            observed = re.search(r"RDPT_HOST_PRESSURE .*?idle_frames=(\d+)", text)
            if not observed or not 1 <= int(observed[1]) <= 7 or "Legacy keepalive checks passed" not in text:
                raise RuntimeError("legacy keepalive result absent or out of range")
        except (RuntimeError, subprocess.TimeoutExpired) as exc:
            print(f"FAIL legacy {mode} {exc}", file=sys.stderr)
            failed = True
    if args.seconds < 600 or args.repeats < 40 or args.encoder != "both":
        print("Partial smoke run only. Full gate requires both encoders, 600s and 40 wakes per kind.")
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
