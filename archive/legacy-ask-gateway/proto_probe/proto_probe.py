#!/usr/bin/env python3
"""协议探针：验证两件事，只花几分钟额度。

  A. 云端是否接受**非整帧**的 append（例如 61 ms 一块，而不是 100/128/160/192）。
  B. `finish-task` 之前追加一段**不足一帧的尾巴**（例如 59 ms），会不会被吞。

做法：同一段音频跑两遍，只差切块方式，然后比对文本。
  A 组：100 ms 整块 + 无尾巴（对齐的对照组）
  B 组：61 ms 整块 + 59 ms 尾巴（非对齐 + 残尾）

判据：
  B 组出现 task-failed            → §13.2 回退"丢弃 + tail_dropped_bytes"
  B 组文本与 A 组一致（去标点）   → 直发成立，§13.2 可定"直发"
  文本长度明显短于 A              → 结尾被吞，需人工看时间戳再判

用法（key 从环境变量读，不落盘、不回显）：
  set -a; . demo/run.sh; set +a
  python3 tools/proto_probe/proto_probe.py --source tests/data/speech_16k.raw --seconds 5

依赖：websockets（本机 17.4）。
"""

import argparse
import asyncio
import hashlib
import json
import os
import sys
import time
import uuid

import websockets

ENDPOINT = os.environ.get("QWEN_ASR_ENDPOINT", "wss://dashscope.aliyuncs.com/api-ws/v1/inference")
MODEL = "qwen-audio-3.1-asr-flash-message"
SAMPLE_RATE = 16000


def build_run_task(task_id: str) -> str:
    return json.dumps(
        {
            "header": {"action": "run-task", "task_id": task_id, "streaming": "duplex"},
            "payload": {
                "input": {},
                "task_group": "audio",
                "task": "asr",
                "function": "recognition",
                "model": MODEL,
                "parameters": {
                    "format": "pcm",
                    "sample_rate": SAMPLE_RATE,
                    "intermediate_result_enabled": True,
                    "disfluency_removal_enabled": False,
                    "max_sentence_silence": 800,
                    "heartbeat": False,
                },
            },
        }
    )


def build_finish(task_id: str) -> str:
    return json.dumps(
        {"header": {"action": "finish-task", "task_id": task_id}, "payload": {"input": {}}}
    )


async def pump(ws, state, ev_started, ev_finished, started_at):
    """持续读服务端消息，直到 task-finished / task-failed / 超时。"""
    deadline = time.monotonic() + 20
    try:
        while time.monotonic() < deadline:
            raw = await asyncio.wait_for(ws.recv(), timeout=10)
            if isinstance(raw, bytes):
                continue
            msg = json.loads(raw)
            name = msg.get("header", {}).get("event", "")
            state["events"].append(name)
            if name == "task-started":
                ev_started.set()
            elif name == "result-generated":
                s = (msg.get("payload") or {}).get("output", {}).get("sentence")
                if s and s.get("text"):
                    if state["first_text_ms"] is None:
                        state["first_text_ms"] = int((time.monotonic() - started_at) * 1000)
                    state["text"][s.get("sentence_id", 0)] = s["text"]
            elif name == "task-failed":
                state["error"] = (msg.get("payload") or {}).get("error")
                ev_finished.set()
                return
            elif name == "task-finished":
                ev_finished.set()
                return
    except (asyncio.TimeoutError, websockets.ConnectionClosed):
        pass


async def one_pass(api_key: str, pcm: bytes, chunk_bytes: int, tail_bytes: int, realtime: bool):
    task_id = uuid.uuid4().hex
    started = time.monotonic()
    state = {"events": [], "text": {}, "first_text_ms": None, "error": None}
    ev_started = asyncio.Event()
    ev_finished = asyncio.Event()

    async with websockets.connect(
        ENDPOINT, additional_headers={"Authorization": f"Bearer {api_key}"}, max_size=8 << 20
    ) as ws:
        reader = asyncio.create_task(pump(ws, state, ev_started, ev_finished, started))
        try:
            await ws.send(build_run_task(task_id))
            try:
                await asyncio.wait_for(ev_started.wait(), timeout=10)
            except asyncio.TimeoutError:
                return {"error": "no task-started", "events": state["events"]}

            body = pcm[: len(pcm) - tail_bytes] if tail_bytes else pcm
            t0 = time.monotonic()
            sent = 0
            for k in range(0, len(body), chunk_bytes):
                c = body[k : k + chunk_bytes]
                if realtime:
                    target = t0 + sent / 2 / SAMPLE_RATE
                    sleep = target - time.monotonic()
                    if sleep > 0:
                        await asyncio.sleep(sleep)
                await ws.send(c)
                sent += len(c)

            if tail_bytes:
                await ws.send(pcm[len(pcm) - tail_bytes :])
            await ws.send(build_finish(task_id))

            try:
                await asyncio.wait_for(ev_finished.wait(), timeout=15)
            except asyncio.TimeoutError:
                state["error"] = "no task-finished"
        finally:
            reader.cancel()

    final = state["text"]
    text = "".join(final[k] for k in sorted(final))
    return {
        "text": text,
        "sentences": len(final),
        "first_text_ms": state["first_text_ms"],
        "error": state["error"],
        "events": state["events"],
        "elapsed_ms": int((time.monotonic() - started) * 1000),
    }


def norm(s: str) -> str:
    drop = set("，。！？、；：,.!?;: \n\t“”\"'（）()…—")
    return "".join(ch for ch in s if ch not in drop)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", default="tests/data/speech_16k.raw")
    ap.add_argument("--seconds", type=float, default=5.0)
    ap.add_argument("--no-realtime", dest="realtime", action="store_false")
    ap.add_argument("--single", action="store_true", help="只跑一组，用 --chunk-ms/--body-ms/--tail-ms 指定")
    ap.add_argument("--chunk-ms", type=float, default=61.0)
    ap.add_argument("--body-ms", type=float, default=4800.0)
    ap.add_argument("--tail-ms", type=float, default=200.0)
    ap.set_defaults(realtime=True)
    args = ap.parse_args()

    api_key = os.environ.get("QWEN_ASR_API_KEY", "")
    if not api_key:
        print("缺少 QWEN_ASR_API_KEY（set -a; . demo/run.sh; set +a）", file=sys.stderr)
        return 2

    with open(args.source, "rb") as f:
        pcm = f.read()
    pcm = pcm[: int(args.seconds * SAMPLE_RATE) * 2]
    pcm = pcm[: (len(pcm) // 2) * 2]
    print(
        f"源 {args.source} 取 {len(pcm)/2/SAMPLE_RATE:.3f}s，{len(pcm)} 字节，"
        f"sha1={hashlib.sha1(pcm).hexdigest()[:12]}"
    )

    if args.single:
        chunk = int(args.chunk_ms * 32)
        tail = int(args.tail_ms * 32)
        body_ms = int(args.body_ms)
        head = pcm[: (body_ms + int(args.tail_ms)) * 32]
        r = asyncio.run(one_pass(api_key, head, chunk, tail, args.realtime))
        print(
            f"single chunk={args.chunk_ms}ms body={body_ms}ms tail={args.tail_ms}ms ->",
            json.dumps(r, ensure_ascii=False),
        )
        return 0 if not r.get("error") else 1

    a = asyncio.run(one_pass(api_key, pcm, 100 * 32, 0, args.realtime))
    print("A(100ms 对齐)      :", json.dumps(a, ensure_ascii=False))

    b = asyncio.run(one_pass(api_key, pcm, 61 * 32, 59 * 32, args.realtime))
    print("B(61ms + 59ms 尾)  :", json.dumps(b, ensure_ascii=False))

    ta, tb = norm(a.get("text", "")), norm(b.get("text", ""))
    print()
    print(f"A 文本 {len(ta)} 字，B 文本 {len(tb)} 字，完全一致={ta == tb}")
    if a.get("error"):
        print(f"A 组失败：{a['error']}")
        return 1
    if b.get("error"):
        print(f"结论：B 组失败（{b['error']}）→ §13.2 回退为丢弃 + tail_dropped_bytes")
        return 1
    if ta == tb:
        print("结论：非整块 append 与残尾直发都被接受 → §13.2 可定“直发”")
    elif len(tb) < len(ta):
        print("结论：B 文本变短，怀疑尾巴被吞 → 需看 sentence 时间戳再判")
        return 1
    else:
        print("结论：B 文本更长或不同，需人工比对（不排除断句差异）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
