#!/usr/bin/env python3
"""
probe_client.py — RDPPlus 链路探针客户端

在平板 / PC 上运行，测量到公网服务器（或被控端）的链路质量。

用法：
    # 1) 基础 RTT / 丢包 / 抖动（最常用，跑 60 秒）
    python probe_client.py --host 1.2.3.4 --port 8443 --mode echo --duration 60 \
        --rate 50 --tag unicom-wifi-2100

    # 2) 上行带宽（客户端 -> 服务器）
    python probe_client.py --host 1.2.3.4 --port 8443 --mode up --duration 15

    # 3) 下行带宽（服务器 -> 客户端，这是远程桌面真正吃紧的方向）
    python probe_client.py --host 1.2.3.4 --port 8443 --mode down --duration 15

    # 4) TCP 对照（同端口，看 TCP 是否也被限速）
    python probe_client.py --host 1.2.3.4 --port 8443 --mode echo --proto tcp --duration 60

输出：data/<tag>-<timestamp>.csv 与同名 .summary.json

依赖：仅标准库，Python 3.8+
"""

import argparse
import csv
import json
import os
import select
import socket
import struct
import sys
import time
import uuid
from datetime import datetime, timezone

MAGIC = b"RDPP"
REQ = struct.Struct("!4s B I Q I")
RSP = struct.Struct("!4s B I Q Q")
STAT = struct.Struct("!4s B I Q Q Q")

MODE_ECHO = 0
MODE_SINK = 2
MODE_SOURCE = 3
MODE_STATS = 4


class Collector:
    """逐包记录，最后统一分析。"""

    def __init__(self):
        self.t0 = None
        self.rows = []          # (seq, elapsed_s, rtt_ms, jitter_ms, nbytes)
        self.sent = 0
        self.recv = 0
        self.sent_seqs = []
        self.recv_seqs = []
        self.jitter = 0.0
        self._last_arrival = None
        self._last_rtt_pair = None

    def on_send(self, seq):
        if self.t0 is None:
            self.t0 = time.perf_counter_ns()
        self.sent += 1
        self.sent_seqs.append(seq)

    def on_recv(self, seq, send_ns, recv_ns, nbytes):
        rtt_ns = recv_ns - send_ns
        self.recv += 1
        self.recv_seqs.append(seq)

        # RFC 3550 抖动估计：D = (到达间隔) - (发送间隔)
        if self._last_arrival is not None:
            prev_recv, prev_send = self._last_arrival
            D = (recv_ns - prev_recv) - (send_ns - prev_send)
            self.jitter += (abs(D) / 1e6 - self.jitter) / 16.0
        self._last_arrival = (recv_ns, send_ns)

        elapsed = (recv_ns - self.t0) / 1e9 if self.t0 else 0.0
        self.rows.append((seq, elapsed, rtt_ns / 1e6, self.jitter, nbytes))

    def analyze(self, duration_s):
        rtts = sorted(r[2] for r in self.rows)
        n = len(rtts)

        def pct(p):
            if not n:
                return None
            k = min(n - 1, max(0, int(round(p / 100.0 * (n - 1)))))
            return round(rtts[k], 2)

        loss = 0.0
        if self.sent:
            loss = round(100.0 * (self.sent - self.recv) / self.sent, 3)

        # 突发丢包：连续丢失的最大长度与分布
        recv_set = set(self.recv_seqs)
        bursts = []
        run = 0
        for s in self.sent_seqs:
            if s in recv_set:
                if run:
                    bursts.append(run)
                    run = 0
            else:
                run += 1
        if run:
            bursts.append(run)

        burst_hist = {}
        for b in bursts:
            burst_hist[b] = burst_hist.get(b, 0) + 1

        return {
            "sent": self.sent,
            "recv": self.recv,
            "loss_pct": loss,
            "rtt_p50_ms": pct(50),
            "rtt_p95_ms": pct(95),
            "rtt_p99_ms": pct(99),
            "rtt_min_ms": round(rtts[0], 2) if n else None,
            "rtt_max_ms": round(rtts[-1], 2) if n else None,
            "rtt_mean_ms": round(sum(rtts) / n, 2) if n else None,
            "jitter_ms": round(self.jitter, 2),
            "burst_loss_count": len(bursts),
            "burst_loss_max": max(bursts) if bursts else 0,
            "burst_hist": burst_hist,
            "duration_s": round(duration_s, 1),
            "pps": round(self.recv / duration_s, 1) if duration_s else 0,
        }


def drain_echo(sock, collector, proto="udp", deadline_ns=None):
    """把当前可读的包全部读掉。"""
    while True:
        try:
            data = sock.recv(4096)
        except (BlockingIOError, socket.timeout):
            return
        except OSError:
            return
        if not data:
            return
        if proto == "tcp":
            # TCP 回显：数据包本身不含时间戳，用 seq 反查
            if len(data) >= RSP.size:
                magic, mode, seq, cts, sts = RSP.unpack_from(data, 0)
            else:
                return
        else:
            if len(data) < RSP.size:
                continue
            magic, mode, seq, cts, sts = RSP.unpack_from(data, 0)
            if magic != MAGIC or mode != MODE_ECHO:
                continue
        recv_ns = time.perf_counter_ns()
        if cts:
            collector.on_recv(seq, cts, recv_ns, len(data))


def run_echo_udp(host, port, rate, duration, size, timeout, collector, verbose):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setblocking(False)
    sock.connect((host, port))

    interval = 1.0 / rate
    start = time.perf_counter()
    start_ns = time.perf_counter_ns()
    next_send = start
    seq = 0
    last_report = start

    while True:
        now = time.perf_counter()
        if now - start >= duration:
            break

        if now >= next_send:
            cts = time.perf_counter_ns()
            pkt = REQ.pack(MAGIC, MODE_ECHO, seq, cts, size)
            try:
                sock.send(pkt)
                collector.on_send(seq)
            except OSError:
                pass
            seq += 1
            next_send += interval
            if next_send < now - interval * 5:
                next_send = now + interval

        r, _, _ = select.select([sock], [], [], 0.002)
        if r:
            drain_echo(sock, collector)

        if verbose and now - last_report >= 5:
            print(f"  [{now - start:5.1f}s] sent={collector.sent} recv={collector.recv} "
                  f"loss={100.0*(collector.sent-collector.recv)/max(1,collector.sent):.1f}% "
                  f"jitter={collector.jitter:.1f}ms", flush=True)
            last_report = now

    # 收尾：等一个 timeout 把在途的包收完
    tail = time.perf_counter() + timeout
    while time.perf_counter() < tail:
        r, _, _ = select.select([sock], [], [], 0.01)
        if r:
            drain_echo(sock, collector)
        else:
            break

    sock.close()
    return time.perf_counter() - start


def run_echo_tcp(host, port, rate, duration, size, timeout, collector, verbose):
    sock = socket.create_connection((host, port), timeout=timeout)
    sock.setblocking(False)

    interval = 1.0 / rate
    start = time.perf_counter()
    next_send = start
    seq = 0

    while time.perf_counter() - start < duration:
        now = time.perf_counter()
        if now >= next_send:
            cts = time.perf_counter_ns()
            pkt = RSP.pack(MAGIC, MODE_ECHO, seq, cts, 0)
            if size > len(pkt):
                pkt = pkt + b"\x00" * (size - len(pkt))
            try:
                sock.sendall(pkt)
                collector.on_send(seq)
            except OSError:
                break
            seq += 1
            next_send += interval

        r, _, _ = select.select([sock], [], [], 0.002)
        if r:
            drain_echo(sock, collector, proto="tcp")

    sock.close()
    return time.perf_counter() - start


def udp_stats(sock, seq=0):
    pkt = REQ.pack(MAGIC, MODE_STATS, seq, time.perf_counter_ns(), 0)
    sock.send(pkt)
    deadline = time.perf_counter() + 2.0
    while time.perf_counter() < deadline:
        r, _, _ = select.select([sock], [], [], 0.05)
        if not r:
            continue
        try:
            data = sock.recv(4096)
        except OSError:
            continue
        if len(data) >= STAT.size:
            magic, mode, s, cts, nbytes, npkts = STAT.unpack_from(data, 0)
            if magic == MAGIC and mode == MODE_STATS:
                return nbytes, npkts
    return None, None


def run_uplink(host, port, duration, size, timeout):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(timeout)
    sock.connect((host, port))

    b0, p0 = udp_stats(sock)
    t0 = time.perf_counter()

    payload = REQ.pack(MAGIC, MODE_SINK, 0, 0, size)
    if size > len(payload):
        payload = payload + b"\x00" * (size - len(payload))

    sent = 0
    while time.perf_counter() - t0 < duration:
        try:
            sock.send(payload)
            sent += len(payload)
        except OSError:
            break

    elapsed = time.perf_counter() - t0
    b1, p1 = udp_stats(sock)
    sock.close()

    if b0 is None or b1 is None:
        return {"error": "stats 未返回", "sent_bytes": sent, "duration_s": round(elapsed, 2)}

    db = b1 - b0
    return {
        "direction": "up",
        "duration_s": round(elapsed, 2),
        "sent_bytes": sent,
        "recv_bytes_at_server": db,
        "throughput_mbps": round(db * 8 / elapsed / 1e6, 2),
        "packet_loss_pct": round(100.0 * (1 - db / max(1, sent)), 2),
    }


def run_downlink(host, port, duration, timeout):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(0.3)
    sock.connect((host, port))

    # arg = 让服务器发多少 KB。按 400 Mbps 上限预留，客户端到时间/断流即停。
    kb = max(1, int(duration * 50000))
    pkt = REQ.pack(MAGIC, MODE_SOURCE, 0, time.perf_counter_ns(), kb)
    sock.send(pkt)

    t0 = time.perf_counter()
    total = 0
    pkts = 0
    first_byte_t = None
    last_rx = t0
    while time.perf_counter() - t0 < duration:
        try:
            data = sock.recv(65535)
        except socket.timeout:
            break
        except OSError:
            break
        now = time.perf_counter()
        if first_byte_t is None:
            first_byte_t = now - t0
        total += len(data)
        pkts += 1
        last_rx = now
    elapsed = max(0.001, last_rx - t0)
    sock.close()

    return {
        "direction": "down",
        "duration_s": round(elapsed, 2),
        "recv_bytes": total,
        "packets": pkts,
        "throughput_mbps": round(total * 8 / elapsed / 1e6, 2),
        "first_byte_ms": round(first_byte_t * 1000, 2) if first_byte_t else None,
    }


def main():
    p = argparse.ArgumentParser(description="RDPPlus 链路探针客户端")
    p.add_argument("--host", required=True)
    p.add_argument("--port", type=int, default=8443)
    p.add_argument("--mode", choices=["echo", "up", "down"], default="echo")
    p.add_argument("--proto", choices=["udp", "tcp"], default="udp")
    p.add_argument("--duration", type=float, default=60)
    p.add_argument("--rate", type=float, default=50, help="每秒探测包数")
    p.add_argument("--size", type=int, default=64, help="探测包字节数")
    p.add_argument("--timeout", type=float, default=1.0)
    p.add_argument("--tag", default="", help="本次测量的标签，如 unicom-wifi-2100")
    p.add_argument("--outdir", default="data")
    p.add_argument("--verbose", "-v", action="store_true")
    args = p.parse_args()

    tag = args.tag or f"{args.mode}-{args.proto}"
    run_id = uuid.uuid4().hex[:8]
    ts = datetime.now().strftime("%Y%m%d-%H%M%S")

    print(f"[probe] {tag} → {args.host}:{args.port} mode={args.mode} proto={args.proto}", flush=True)

    result = {"run_id": run_id, "tag": tag, "host": args.host, "port": args.port,
              "mode": args.mode, "proto": args.proto,
              "started_at": datetime.now(timezone.utc).isoformat()}

    if args.mode == "up":
        result.update(run_uplink(args.host, args.port, args.duration, args.size, args.timeout))
        print(json.dumps(result, ensure_ascii=False, indent=2))
    elif args.mode == "down":
        result.update(run_downlink(args.host, args.port, args.duration, args.timeout))
        print(json.dumps(result, ensure_ascii=False, indent=2))
    else:
        collector = Collector()
        if args.proto == "tcp":
            elapsed = run_echo_tcp(args.host, args.port, args.rate, args.duration,
                                   args.size, args.timeout, collector, args.verbose)
        else:
            elapsed = run_echo_udp(args.host, args.port, args.rate, args.duration,
                                   args.size, args.timeout, collector, args.verbose)

        stats = collector.analyze(elapsed)
        result.update(stats)

        os.makedirs(args.outdir, exist_ok=True)
        base = os.path.join(args.outdir, f"{tag}-{ts}")
        with open(base + ".csv", "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["seq", "elapsed_s", "rtt_ms", "jitter_ms", "bytes"])
            for row in collector.rows:
                w.writerow([row[0], round(row[1], 4), round(row[2], 3),
                            round(row[3], 3), row[4]])

        print(json.dumps(result, ensure_ascii=False, indent=2))
        print(f"\n[probe] 明细已写入 {base}.csv", flush=True)

    os.makedirs(args.outdir, exist_ok=True)
    sp = os.path.join(args.outdir, f"{tag}-{ts}.summary.json")
    with open(sp, "w", encoding="utf-8") as f:
        json.dump(result, f, ensure_ascii=False, indent=2)
    print(f"[probe] 摘要已写入 {sp}", flush=True)


if __name__ == "__main__":
    main()
