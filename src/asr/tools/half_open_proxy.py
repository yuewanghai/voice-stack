#!/usr/bin/env python3
"""本地注入代理（3.0.6 T2b）：把库的明文 ws:// 接到真云 wss://，并在中间选择性做手脚。

为什么需要它：`nft` 只能"整条链路砍掉"，而半开、服务端主动 close、上行变慢这三种故障
必须"只坏一个方向/只坏一类帧"，网络层工具做不到（DROP 还会被内核发送缓冲吸收）。

用法（每个用例起一个进程，控制面全走命令行参数）：

    python3 tools/half_open_proxy.py --port 8790 \
        --pause-down-at 1.6 --pause-down-for 8 \
        --stats-file /tmp/px.json

客户端把 endpoint 换成 `ws://127.0.0.1:8790/api-ws/v1/inference` 即可，库本身不需要改
（tungstenite 对 ws:// 走明文 TcpStream，对 wss:// 走 TLS）。

支持三种注入：
1. `--pause-down-at/--pause-down-for`：到点后**停止转发服务端→客户端**，上行照常。
   这是真正的半开：我方以为链在、能继续发，但收不到任何入站消息。
2. `--close-at/--close-code/--close-reason`：到点向客户端注入一个 close 帧。
   用来端到端验 close 归类（1008/1011/4xxx 一次 fatal、不重连不续跑）。
3. `--throttle-x`：上行按倍率限速（x<1 即慢于实时），让积压真实增长。
"""
import argparse
import asyncio
import json
import os
import signal
import sys
import time

try:
    from websockets.asyncio.client import connect
    from websockets.asyncio.server import serve
except ImportError:  # pragma: no cover
    print("需要 websockets：pip3 install --user websockets", file=sys.stderr)
    raise


class State:
    def __init__(self, args):
        self.args = args
        self.t0 = None
        self.conn_count = 0
        self.up_frames = 0
        self.up_bytes = 0
        self.down_frames = 0
        self.dropped_down = 0
        self.close_sent = 0
        self.throttle_waits = 0

    def elapsed(self):
        return 0.0 if self.t0 is None else time.monotonic() - self.t0

    def dump(self, path):
        if not path:
            return
        payload = {
            "conn_count": self.conn_count,
            "up_frames": self.up_frames,
            "up_bytes": self.up_bytes,
            "down_frames": self.down_frames,
            "dropped_down": self.dropped_down,
            "close_sent": self.close_sent,
            "throttle_waits": self.throttle_waits,
            "elapsed": round(self.elapsed(), 3),
        }
        try:
            with open(path, "w") as f:
                json.dump(payload, f)
        except OSError:
            pass


def parse_args():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8790)
    ap.add_argument("--upstream", default="wss://dashscope.aliyuncs.com/api-ws/v1/inference")
    ap.add_argument("--pause-down-at", type=float, default=None)
    ap.add_argument("--pause-down-for", type=float, default=0.0)
    ap.add_argument("--close-at", type=float, default=None)
    ap.add_argument("--close-code", type=int, default=1008)
    ap.add_argument("--close-reason", default="injected by half_open_proxy")
    ap.add_argument("--throttle-x", type=float, default=1.0)
    ap.add_argument("--stats-file", default=None)
    ap.add_argument("--verbose", action="store_true")
    return ap.parse_args()


async def handle(client, st: State, args):
    st.conn_count += 1
    started = time.monotonic()
    if st.t0 is None:
        st.t0 = started
    auth = None
    try:
        auth = client.request.headers.get("Authorization")
    except Exception:
        pass
    path = "/api-ws/v1/inference"
    try:
        path = client.request.path or path
    except Exception:
        pass
    uri = args.upstream.rstrip("/")
    # upstream 已含路径时以它为准，否则拼客户端路径
    if not uri.endswith("/inference"):
        uri = uri + path

    headers = {"Authorization": auth} if auth else {}
    if args.verbose:
        print(f"[px] conn#{st.conn_count} -> {uri}", flush=True)

    try:
        async with connect(uri, additional_headers=headers,
                           max_size=None, ping_interval=None, open_timeout=10) as up:
            async def c2u():
                async for msg in client:
                    if st.args.throttle_x < 1.0 and isinstance(msg, (bytes, bytearray)):
                        # 16 kHz / s16le = 32000 B/s；按倍率把“允许累计的字节”当作实时预算
                        budget = st.args.throttle_x * 32000.0
                        elapsed = time.monotonic() - started
                        ahead = st.up_bytes + len(msg) - budget * elapsed
                        if ahead > 0:
                            st.throttle_waits += 1
                            await asyncio.sleep(ahead / budget)
                    st.up_frames += 1
                    st.up_bytes += len(msg)
                    await up.send(msg)

            async def u2c():
                async for msg in up:
                    t = time.monotonic() - started
                    if args.close_at is not None and t >= args.close_at:
                        st.close_sent += 1
                        await client.close(args.close_code, args.close_reason)
                        return
                    if args.pause_down_at is not None and t >= args.pause_down_at:
                        if t < args.pause_down_at + args.pause_down_for:
                            st.dropped_down += 1
                            continue  # 半开：不转发，也不告诉客户端任何事
                    st.down_frames += 1
                    await client.send(msg)

            tasks = [asyncio.create_task(c2u()), asyncio.create_task(u2c())]
            done, pending = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            for p in pending:
                p.cancel()
            for d in done:
                exc = d.exception()
                if exc and args.verbose:
                    print(f"[px] task ended: {exc!r}", flush=True)
    except Exception as e:  # 上游/客户端任一侧断开都正常收场
        if args.verbose:
            print(f"[px] conn#{st.conn_count} closed: {e!r}", flush=True)


async def main():
    args = parse_args()
    st = State(args)

    def on_term(*_):
        st.dump(args.stats_file)
        os._exit(0)

    signal.signal(signal.SIGTERM, on_term)
    signal.signal(signal.SIGINT, on_term)

    async with serve(lambda ws: handle(ws, st, args), "127.0.0.1", args.port,
                     max_size=None, ping_interval=None):
        print(f"[px] listening ws://127.0.0.1:{args.port} -> {args.upstream}", flush=True)
        try:
            while True:
                await asyncio.sleep(0.2)
                st.dump(args.stats_file)
        except asyncio.CancelledError:
            pass


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
