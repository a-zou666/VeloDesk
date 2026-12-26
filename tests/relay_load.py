"""Local single-relay UDP soak and strict Go forwarding benchmark gate."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SIGNAL = ROOT / "services" / "signal"


def run(args):
    command = ["go", "test", "-mod=readonly", "-timeout=15m", *args, "."]
    print(" ".join(command), flush=True)
    result = subprocess.run(command, cwd=SIGNAL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, errors="replace")
    print(result.stdout, flush=True)
    return result


def main():
    for key in ("HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY"):
        for name in (key, key.lower()):
            if "10808" in os.environ.get(name, ""):
                del os.environ[name]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--count", type=int, default=5)
    parser.add_argument("--benchtime", default="5s")
    parser.add_argument("--race", action="store_true")
    args = parser.parse_args()
    if args.count < 1:
        parser.error("--count must be positive")
    tests = ["-v", f"-count={args.count}", "-run",
             "^Test(RDPT|RoutineSamples|ViewerRoutine|RelayAccountingAndSlotReuse)"]
    checks = run(tests)
    race = run(["-race", *tests]) if args.race else None
    bench = run(["-run", "^$", "-bench", "^BenchmarkRDPT", "-benchmem",
                 "-benchtime=" + args.benchtime, f"-count={args.count}"])
    names = ["BenchmarkRDPTForward", "BenchmarkRDPTForwardBatch/enabled=0"]
    if sys.platform.startswith("linux"):
        names.append("BenchmarkRDPTForwardBatch/enabled=1")
    else:
        print("Linux recvmmsg/sendmmsg comparison unavailable on this OS.")
    failed = bool(checks.returncode or bench.returncode or (race and race.returncode))
    for name in names:
        rows = re.findall("^" + re.escape(name) +
                          r"(?:-\d+)?\s+\d+\s+.*?(\d+)\s+B/op\s+(\d+)\s+allocs/op",
                          bench.stdout, re.MULTILINE)
        if len(rows) != args.count or any(int(b) or int(a) for b, a in rows):
            print(f"FAIL {name} expected {args.count} zero-alloc samples, got {rows}")
            failed = True
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
