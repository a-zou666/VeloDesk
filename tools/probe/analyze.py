#!/usr/bin/env python3
"""
analyze.py — 把探针数据变成决策报告

用法：
    python analyze.py --indir data --out report.html
    python analyze.py --demo          # 生成示例数据 + 示例报告，先看长什么样

输入：data/*.summary.json + 同名 *.csv
输出：一份自包含的 HTML 报告（含判读结论）
"""

import argparse
import csv
import glob
import json
import os
import random
import statistics
from datetime import datetime

# ---------------------------------------------------------------- 判读规则

THRESHOLDS = {
    "udp_loss_warn": 1.0,      # %
    "udp_loss_bad": 3.0,
    "jitter_warn": 15.0,       # ms
    "jitter_bad": 35.0,
    "burst_warn": 4,           # 连续丢包长度
    "rtt_spread_warn": 2.2,    # 跨网 RTT / 最好 RTT
    "down_mbps_min": 8.0,
    "up_mbps_min": 5.0,
}


def load(indir):
    runs = []
    for p in sorted(glob.glob(os.path.join(indir, "*.summary.json"))):
        try:
            with open(p, encoding="utf-8") as f:
                d = json.load(f)
        except Exception:
            continue
        d["_csv"] = p.replace(".summary.json", ".csv")
        runs.append(d)
    return runs


def series(path):
    xs, ys = [], []
    if not os.path.exists(path):
        return xs, ys
    with open(path, encoding="utf-8") as f:
        for row in csv.DictReader(f):
            try:
                xs.append(float(row["elapsed_s"]))
                ys.append(float(row["rtt_ms"]))
            except (KeyError, ValueError):
                continue
    return xs, ys


def cdf(ys):
    if not ys:
        return [], []
    s = sorted(ys)
    n = len(s)
    return [100.0 * (i + 1) / n for i in range(n)], s


def judge(runs):
    """返回 [(等级, 标题, 说明)]，等级 ∈ good/warn/bad"""
    out = []
    echo = [r for r in runs if r.get("mode") == "echo"]
    udp = [r for r in echo if r.get("proto") == "udp"]
    tcp = [r for r in echo if r.get("proto") == "tcp"]

    # 1. UDP 丢包
    for r in udp:
        loss = r.get("loss_pct", 0) or 0
        if loss >= THRESHOLDS["udp_loss_bad"]:
            out.append(("bad", f"{r['tag']} UDP 丢包 {loss}%",
                        "运营商对该路径的 UDP 做了限速或丢弃。视频流必须重设 FEC 冗余（≥1/3）并准备 TCP 兜底。"))
        elif loss >= THRESHOLDS["udp_loss_warn"]:
            out.append(("warn", f"{r['tag']} UDP 丢包 {loss}%",
                        "可接受但需 FEC。建议块大小 ≤ 5、冗余 1/4。"))
        else:
            out.append(("good", f"{r['tag']} UDP 丢包 {loss}%",
                        "UDP 主路径可行，不需要激进 FEC。"))

    # 2. 抖动
    for r in udp:
        j = r.get("jitter_ms", 0) or 0
        if j >= THRESHOLDS["jitter_bad"]:
            out.append(("bad", f"{r['tag']} 抖动 {j}ms",
                        "必须启用输入时间戳排程（窗口 20-40ms），否则手感会一阵一阵地抖。"))
        elif j >= THRESHOLDS["jitter_warn"]:
            out.append(("warn", f"{r['tag']} 抖动 {j}ms",
                        "启用 10-20ms 的排程窗口，客户端 jitter buffer 保持 0-1 帧。"))

    # 3. 突发丢包
    for r in udp:
        b = r.get("burst_loss_max", 0) or 0
        if b >= THRESHOLDS["burst_warn"]:
            out.append(("warn", f"{r['tag']} 最长连续丢包 {b} 个",
                        "随机丢包为主但存在突发。FEC 块要小（≤5），并依赖 LTR 跳跃恢复，不要指望重传。"))

    # 4. UDP vs TCP（按 host:port 聚合，每次只报一条）
    pairs = {}
    for u in udp:
        k = (u.get("host"), u.get("port"))
        cur = pairs.setdefault(k, {"udp": [], "tcp": []})
        cur["udp"].append(u)
    for t in tcp:
        k = (t.get("host"), t.get("port"))
        if k in pairs:
            pairs[k]["tcp"].append(t)

    for k, g in pairs.items():
        if not g["udp"] or not g["tcp"]:
            continue
        u = max(g["udp"], key=lambda r: r.get("loss_pct") or 0)
        t = min(g["tcp"], key=lambda r: r.get("loss_pct") or 0)
        du = u.get("loss_pct", 0) or 0
        dt = t.get("loss_pct", 0) or 0
        ru = u.get("rtt_p50_ms") or 0
        rt = t.get("rtt_p50_ms") or 0
        if du - dt > 0.8:
            out.append(("bad", f"{k[1]} 端口：UDP 明显劣于 TCP",
                        f"UDP 丢包 {du}%（{u['tag']}）vs TCP {dt}%（{t['tag']}）："
                        "运营商在对 UDP 做差异化处理。这种情况下 UDP 主路径会周期性崩坏，"
                        "必须做「双栈自动探测 + 快速回落」，并且回落要快（< 2 秒），不能等超时。"))
        elif ru and rt and ru - rt > 8:
            out.append(("warn", f"{k[1]} 端口：UDP 比 TCP 慢（异常）",
                        f"UDP {ru}ms vs TCP {rt}ms。通常 UDP 不会更慢，"
                        "怀疑路径不同或被中间设备做了整形。"))

    # 5. 跨网离散度
    if len(udp) >= 2:
        best = min((r.get("rtt_p50_ms") or 9e9) for r in udp)
        worst = max((r.get("rtt_p50_ms") or 0) for r in udp)
        if best and worst / best >= THRESHOLDS["rtt_spread_warn"]:
            out.append(("bad", f"跨网 RTT 离散 {worst / best:.1f}×",
                        f"最好 {best}ms，最差 {worst}ms。单线服务器无法服务所有运营商，"
                        "必须上 BGP 多线中继，或按用户运营商做就近接入。"))

    # 6. 带宽
    for r in runs:
        if r.get("mode") == "down" and r.get("throughput_mbps", 99) < THRESHOLDS["down_mbps_min"]:
            out.append(("bad", f"下行仅 {r['throughput_mbps']} Mbps",
                        "1080p60 需要 8-15 Mbps，4K 需要 25-40 Mbps。当前带宽下必须锁 1080p 并使用 COPY/RECT_FILL 省带宽。"))
        if r.get("mode") == "up" and r.get("throughput_mbps", 99) < THRESHOLDS["up_mbps_min"]:
            out.append(("bad", f"上行仅 {r['throughput_mbps']} Mbps",
                        "注意：远程桌面的视频流方向是「被控端上行 → 客户端下行」。"
                        "被控端上行不足 5 Mbps 时，必须启用区域混合编码与静止补偿，否则画面必然糊。"))

    if not out:
        out.append(("good", "未发现明显问题", "链路质量良好，可以按默认参数推进。"))
    return out


# ---------------------------------------------------------------- 示例数据

DEMO = [
    ("cu-wifi-443", "udp", 27.4, 0.32, 5.1, 2, 0.28),
    ("cu-wifi-8443", "udp", 28.9, 0.41, 5.8, 2, 0.30),
    ("ct-wifi-443", "udp", 61.2, 2.15, 18.4, 6, 0.55),
    ("cm-5g-443", "udp", 45.8, 1.24, 22.7, 8, 0.48),
    ("cu-wifi-443-tcp", "tcp", 26.9, 0.05, 3.2, 1, 0.27),
    ("ct-wifi-443-tcp", "tcp", 60.4, 0.08, 4.0, 1, 0.54),
]


def gen_demo(outdir):
    os.makedirs(outdir, exist_ok=True)
    random.seed(7)
    runs = []
    for tag, proto, p50, loss, jit, burst, scale in DEMO:
        n = 1200
        xs, ys = [], []
        t = 0.0
        for i in range(n):
            t += 0.02
            if random.random() < loss / 100.0:
                if random.random() < 0.35:
                    for _ in range(random.randint(2, burst)):
                        t += 0.02
                continue
            base = p50 * (1 + 0.08 * random.gauss(0, 1))
            bursty = 1 + (0.5 if random.random() < 0.02 else 0)
            xs.append(round(t, 4))
            ys.append(round(max(1.0, base * bursty), 3))
        path = os.path.join(outdir, f"{tag}-demo.csv")
        with open(path, "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["seq", "elapsed_s", "rtt_ms", "jitter_ms", "bytes"])
            for i, (x, y) in enumerate(zip(xs, ys)):
                w.writerow([i, x, y, 0.0, 64])

        s = sorted(ys)
        rec = {
            "run_id": f"demo{len(runs):02d}", "tag": tag,
            "host": "203.0.113.10", "port": 443 if "443" in tag else 8443,
            "mode": "echo", "proto": proto,
            "sent": n, "recv": len(ys), "loss_pct": round(100 * (n - len(ys)) / n, 2),
            "rtt_p50_ms": round(statistics.median(s), 2),
            "rtt_p95_ms": round(s[int(0.95 * (len(s) - 1))], 2),
            "rtt_p99_ms": round(s[int(0.99 * (len(s) - 1))], 2),
            "rtt_min_ms": round(s[0], 2), "rtt_max_ms": round(s[-1], 2),
            "rtt_mean_ms": round(sum(s) / len(s), 2),
            "jitter_ms": round(jit, 2),
            "burst_loss_count": 12, "burst_loss_max": burst, "burst_hist": {},
            "duration_s": round(t, 1), "pps": round(len(ys) / t, 1),
        }
        with open(path.replace(".csv", ".summary.json"), "w", encoding="utf-8") as f:
            json.dump(rec, f, ensure_ascii=False, indent=2)
        runs.append(rec)

    for tag, mbps in [("cu-wifi-down", 42.3), ("cu-wifi-up", 11.8)]:
        rec = {"run_id": tag, "tag": tag, "host": "203.0.113.10", "port": 443,
               "mode": "down" if "down" in tag else "up", "proto": "udp",
               "throughput_mbps": mbps, "duration_s": 15.0}
        with open(os.path.join(outdir, f"{tag}-demo.summary.json"), "w", encoding="utf-8") as f:
            json.dump(rec, f, ensure_ascii=False, indent=2)
        runs.append(rec)
    return runs


# ---------------------------------------------------------------- 报告

CSS = """
*{box-sizing:border-box}
body{margin:0;padding:32px 24px 64px;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","PingFang SC","Microsoft YaHei",sans-serif;
background:#fafaf8;color:#2c2c2a;line-height:1.65;font-size:14px}
.wrap{max-width:960px;margin:0 auto}
h1{font-size:22px;font-weight:600;margin:0 0 4px}
.sub{color:#888780;font-size:13px;margin-bottom:28px}
h2{font-size:16px;font-weight:600;margin:36px 0 14px;padding-bottom:8px;border-bottom:1px solid #e5e3dd}
.card{background:#fff;border:1px solid #e5e3dd;border-radius:12px;padding:14px 16px;margin-bottom:10px}
.card .tag{display:inline-block;font-size:11px;padding:1px 8px;border-radius:99px;margin-right:8px;vertical-align:1px}
.good .tag{background:#e1f5ee;color:#0f6e56}
.warn .tag{background:#faeeda;color:#854f0b}
.bad .tag{background:#fcebeb;color:#a32d2d}
.card b{font-weight:600}
.card p{margin:6px 0 0;color:#5f5e5a;font-size:13px}
table{width:100%;border-collapse:collapse;font-size:13px;background:#fff;border:1px solid #e5e3dd;border-radius:10px;overflow:hidden}
th,td{padding:8px 10px;text-align:right;border-bottom:1px solid #f1efe8}
th:first-child,td:first-child{text-align:left}
th{background:#f7f6f2;font-weight:600;font-size:12px;color:#5f5e5a}
tr:last-child td{border-bottom:none}
.num{font-variant-numeric:tabular-nums}
.chart{background:#fff;border:1px solid #e5e3dd;border-radius:12px;padding:16px;margin-bottom:12px}
.legend{display:flex;flex-wrap:wrap;gap:14px;margin-bottom:10px;font-size:12px;color:#5f5e5a}
.legend span{display:flex;align-items:center;gap:5px}
.dot{width:10px;height:10px;border-radius:2px;display:inline-block}
.meta{color:#888780;font-size:12px;margin-top:24px}
"""

JS = """
const D = window.__REPORT__;
const palette = ['#378add','#d85a30','#1d9e75','#7f77dd','#ba7517','#d4537e'];

new Chart(document.getElementById('ts'), {
  type:'line',
  data:{ datasets: D.series.map((s,i)=>({
      label:s.label, data:s.points.map(p=>({x:p[0],y:p[1]})),
      borderColor:palette[i%palette.length], backgroundColor:palette[i%palette.length],
      borderWidth:1.4, pointRadius:0, tension:0
  }))},
  options:{responsive:true,maintainAspectRatio:false,animation:false,
    scales:{x:{type:'linear',title:{display:true,text:'时间 (秒)'},grid:{color:'#f1efe8'},
              ticks:{color:'#888780'}},
            y:{title:{display:true,text:'RTT (ms)'},grid:{color:'#f1efe8'},ticks:{color:'#888780'}}},
    plugins:{legend:{display:false}}}
});

new Chart(document.getElementById('cdf'), {
  type:'line',
  data:{ datasets: D.cdf.map((s,i)=>({
      label:s.label, data:s.points.map(p=>({x:p[1],y:p[0]})),
      borderColor:palette[i%palette.length], borderWidth:1.6, pointRadius:0, tension:0
  }))},
  options:{responsive:true,maintainAspectRatio:false,animation:false,
    scales:{x:{type:'linear',title:{display:true,text:'RTT (ms)'},grid:{color:'#f1efe8'},
              ticks:{color:'#888780'}},
            y:{title:{display:true,text:'累计占比 (%)'},min:0,max:100,grid:{color:'#f1efe8'},
              ticks:{color:'#888780'}}},
    plugins:{legend:{display:false}}}
});
"""


def build_html(runs, verdicts):
    echo = [r for r in runs if r.get("mode") == "echo"]
    payload = {"series": [], "cdf": []}
    legend_ts, legend_cdf = [], []

    for i, r in enumerate(echo):
        xs, ys = series(r["_csv"])
        if not xs:
            continue
        color = ["#378add", "#d85a30", "#1d9e75", "#7f77dd", "#ba7517", "#d4537e"][i % 6]
        payload["series"].append({"label": r["tag"], "points": list(zip(xs, ys))})
        p, y = cdf(ys)
        payload["cdf"].append({"label": r["tag"], "points": list(zip(p, y))})
        legend_ts.append(f'<span><i class="dot" style="background:{color}"></i>{r["tag"]}</span>')
        legend_cdf.append(f'<span><i class="dot" style="background:{color}"></i>{r["tag"]}</span>')

    rows = []
    for r in echo:
        def n(k, d="-"):
            v = r.get(k)
            return f"{v:.2f}" if isinstance(v, (int, float)) else d
        rows.append(
            f"<tr><td>{r['tag']}</td><td>{r.get('proto','?')}</td>"
            f"<td class='num'>{r.get('port','-')}</td>"
            f"<td class='num'>{n('rtt_p50_ms')}</td><td class='num'>{n('rtt_p95_ms')}</td>"
            f"<td class='num'>{n('rtt_p99_ms')}</td><td class='num'>{n('jitter_ms')}</td>"
            f"<td class='num'>{n('loss_pct')}</td>"
            f"<td class='num'>{r.get('burst_loss_max','-')}</td></tr>")

    bw = []
    for r in runs:
        if r.get("mode") in ("up", "down"):
            d = "上行" if r["mode"] == "up" else "下行"
            bw.append(f"<tr><td>{r['tag']}</td><td>{d}</td>"
                      f"<td class='num'>{r.get('throughput_mbps','-')}</td></tr>")

    cards = []
    for lvl, title, desc in verdicts:
        label = {"good": "正常", "warn": "注意", "bad": "问题"}[lvl]
        cards.append(f"<div class='card {lvl}'><span class='tag'>{label}</span>"
                     f"<b>{title}</b><p>{desc}</p></div>")

    bw_html = ""
    if bw:
        bw_html = f"""
<h2>带宽</h2>
<table><thead><tr><th>测量</th><th>方向</th><th>Mbps</th></tr></thead>
<tbody>{''.join(bw)}</tbody></table>"""

    html = f"""<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>RDPPlus 链路实测报告</title>
<style>{CSS}</style>
<script src="https://cdnjs.cloudflare.com/ajax/libs/Chart.js/4.4.1/chart.umd.js"></script>
</head><body><div class="wrap">
<h1>链路实测报告</h1>
<div class="sub">生成于 {datetime.now().strftime('%Y-%m-%d %H:%M')} · 共 {len(runs)} 次测量</div>

<h2>判读</h2>
{''.join(cards)}

<h2>明细</h2>
<table><thead><tr><th>标签</th><th>协议</th><th>端口</th><th>p50</th><th>p95</th><th>p99</th>
<th>抖动</th><th>丢包%</th><th>最长突发</th></tr></thead>
<tbody>{''.join(rows)}</tbody></table>
{bw_html}

<h2>RTT 时间序列</h2>
<div class="legend">{''.join(legend_ts)}</div>
<div class="chart" style="height:300px"><canvas id="ts" role="img"
aria-label="各测量标签的 RTT 随时间变化"></canvas></div>

<h2>RTT 累计分布</h2>
<div class="legend">{''.join(legend_cdf)}</div>
<div class="chart" style="height:300px"><canvas id="cdf" role="img"
aria-label="各测量标签的 RTT 累计分布曲线"></canvas></div>

<div class="meta">RDPPlus probe toolchain · 判读阈值为初值，需按实测校准</div>
</div>
<script>window.__REPORT__ = {json.dumps(payload)};</script>
<script>{JS}</script>
</body></html>"""
    return html


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--indir", default="data")
    ap.add_argument("--out", default="report.html")
    ap.add_argument("--demo", action="store_true", help="生成示例数据并出报告")
    args = ap.parse_args()

    if args.demo:
        runs = gen_demo(os.path.join(args.indir, "demo"))
        # demo 的 csv 路径需要回填
        for r in runs:
            if r.get("mode") == "echo":
                tag = r["tag"]
                r["_csv"] = os.path.join(args.indir, "demo", f"{tag}-demo.csv")
    else:
        runs = load(args.indir)

    if not runs:
        print(f"[analyze] {args.indir} 下没有找到 summary.json，先跑 probe_client.py")
        return

    v = judge(runs)
    html = build_html(runs, v)
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(html)

    print(f"[analyze] 已生成 {args.out}（{len(runs)} 次测量，{len(v)} 条判读）")
    for lvl, title, _ in v:
        print(f"  [{'!' if lvl=='bad' else '+' if lvl=='warn' else ' '}] {title}")


if __name__ == "__main__":
    main()
