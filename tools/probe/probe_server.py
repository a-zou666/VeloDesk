#!/usr/bin/env python3
"""
probe_server.py — RDPPlus 链路探针服务端

只做网络质量测量，不含任何业务逻辑。部署在你的国内公网服务器上。

用法：
    sudo python3 probe_server.py --port 443 --tcp-port 443
    # 443 需要 root。测试阶段可先用 8443 对比端口是否有 QoS 差异。

依赖：仅标准库，Python 3.8+
"""

import argparse
import asyncio
import struct
import time
import sys

MAGIC = b"RDPP"

# 请求：magic(4) mode(1) seq(4) client_ts_ns(8) arg(4) = 21 字节
REQ = struct.Struct("!4s B I Q I")
# 回显：magic(4) mode(1) seq(4) client_ts_ns(8) server_ts_ns(8) = 25 字节
RSP = struct.Struct("!4s B I Q Q")
# 统计：magic(4) mode(1) seq(4) client_ts_ns(8) bytes(8) pkts(8) = 33 字节
STAT = struct.Struct("!4s B I Q Q Q")

MODE_ECHO = 0
MODE_SINK = 2
MODE_SOURCE = 3
MODE_STATS = 4
MODE_DATA = 200

CHUNK = 1200


class UdpServer(asyncio.DatagramProtocol):
    def __init__(self, verbose=False):
        self.transport = None
        self.verbose = verbose
        self.sink_bytes = 0
        self.sink_pkts = 0
        self.t_start = time.monotonic()

    def connection_made(self, transport):
        self.transport = transport
        sock = transport.get_extra_info("socket")
        if sock is not None:
            try:
                sock.setsockopt(__import__("socket").SOL_SOCKET,
                                __import__("socket").SO_RCVBUF, 4 * 1024 * 1024)
            except OSError:
                pass

    def datagram_received(self, data, addr):
        if len(data) < REQ.size:
            # 可能是吞吐测试的数据包，只计数
            self.sink_bytes += len(data)
            self.sink_pkts += 1
            return

        magic, mode, seq, cts, arg = REQ.unpack_from(data, 0)
        if magic != MAGIC:
            self.sink_bytes += len(data)
            self.sink_pkts += 1
            return

        now = time.perf_counter_ns()

        if mode == MODE_ECHO:
            body = RSP.pack(MAGIC, MODE_ECHO, seq, cts, now)
            if arg > len(body):
                body += b"\x00" * (arg - len(body))
            self.transport.sendto(body, addr)

        elif mode == MODE_SINK:
            self.sink_bytes += len(data)
            self.sink_pkts += 1

        elif mode == MODE_STATS:
            elapsed = time.monotonic() - self.t_start
            body = STAT.pack(MAGIC, MODE_STATS, seq, cts,
                             self.sink_bytes, self.sink_pkts)
            self.transport.sendto(body, addr)
            if self.verbose:
                print(f"[stats] {addr[0]} bytes={self.sink_bytes} "
                      f"pkts={self.sink_pkts} uptime={elapsed:.1f}s", flush=True)

        elif mode == MODE_SOURCE:
            total = max(1, arg) * 1024
            asyncio.create_task(self._blast(addr, total, seq))

    async def _blast(self, addr, total, seq):
        pkt = bytearray(CHUNK)
        struct.pack_into("!4sBI", pkt, 0, MAGIC, MODE_DATA, seq)
        payload = bytes(pkt)
        sent = 0
        n = 0
        while sent < total:
            self.transport.sendto(payload, addr)
            sent += CHUNK
            n += 1
            if n % 64 == 0:
                await asyncio.sleep(0)


async def run_tcp_echo(host, port):
    """TCP 回显：用于对比 TCP 与 UDP 在同一路径上的 RTT 差异。"""

    async def handle(reader, writer):
        try:
            while True:
                data = await reader.read(4096)
                if not data:
                    break
                writer.write(data)
                await writer.drain()
        except (ConnectionResetError, asyncio.IncompleteReadError):
            pass
        finally:
            writer.close()

    server = await asyncio.start_server(handle, host, port)
    return server


async def main_async(args):
    loop = asyncio.get_running_loop()
    sock = __import__("socket").socket(
        __import__("socket").AF_INET, __import__("socket").SOCK_DGRAM)
    sock.setsockopt(__import__("socket").SOL_SOCKET,
                    __import__("socket").SO_REUSEADDR, 1)
    sock.bind((args.bind, args.port))

    transport, _ = await loop.create_datagram_endpoint(
        lambda: UdpServer(verbose=args.verbose), sock=sock)

    print(f"[probe] UDP 监听 {args.bind}:{args.port}", flush=True)

    tcp_server = None
    if args.tcp_port:
        tcp_server = await run_tcp_echo(args.bind, args.tcp_port)
        print(f"[probe] TCP 监听 {args.bind}:{args.tcp_port}", flush=True)

    print("[probe] 就绪。Ctrl+C 停止。", flush=True)
    try:
        await asyncio.Event().wait()
    except asyncio.CancelledError:
        pass
    finally:
        transport.close()
        if tcp_server:
            tcp_server.close()


def main():
    p = argparse.ArgumentParser(description="RDPPlus 链路探针服务端")
    p.add_argument("--bind", default="0.0.0.0")
    p.add_argument("--port", type=int, default=8443, help="UDP 端口（443 需 root）")
    p.add_argument("--tcp-port", type=int, default=0, help="TCP 回显端口，0 表示不开")
    p.add_argument("--verbose", action="store_true")
    args = p.parse_args()

    try:
        asyncio.run(main_async(args))
    except KeyboardInterrupt:
        print("\n[probe] 已停止")


if __name__ == "__main__":
    main()
