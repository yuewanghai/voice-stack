#!/usr/bin/env python3
"""独立 ASR WebSocket 连接基准。

不经过 voice-ui、不经过 qwen_asr 库，直接按 DashScope duplex 协议建链，
用来回答一个具体问题：把“新建 WS + run-task”拆开看，握手占多少、
run-task -> task-started 占多少；预连接（只握手、不发 run-task）能省多少。

模式：
  cold     新建连接 -> 发 run-task -> 等 task-started
  prewarm  先建连并空闲 hold_ms -> 再发 run-task -> 等 task-started
  hotspare 先跑 A 任务；A 运行期间预连接 B；A finish 后，B 发 run-task
  ready    预连接 + 已 run-task + task-started；按下后才开始喂音，测首字

用法：
  export DASHSCOPE_API_KEY=...
  export QWEN_ASR_ENDPOINT=wss://dashscope.aliyuncs.com/api-ws/v1/inference
  python3 tools/asr_ws_probe.py --mode cold --runs 5
  python3 tools/asr_ws_probe.py --mode prewarm --runs 5 --hold-ms 300
  python3 tools/asr_ws_probe.py --mode hotspare --runs 3
  python3 tools/asr_ws_probe.py --mode ready --pcm tests/data/speech_16k.raw --runs 3

注意：只测控制面时序，不发音频、不评测识别质量。每次 run-task 都会真实
占用一次云端任务配额；脚本在拿到 task-started 后立即 finish-task 收尾。
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import sys
import time
import uuid
from dataclasses import dataclass, asdict

import websockets

MODEL = "qwen-audio-3.1-asr-flash-message"


def now_ms() -> float:
    return time.monotonic() * 1000.0


def make_task(task_id: str) -> str:
    return json.dumps({
        "header": {"action": "run-task", "task_id": task_id, "streaming": "duplex"},
        "payload": {
            "input": {},
            "task_group": "audio",
            "task": "asr",
            "function": "recognition",
            "model": MODEL,
            "parameters": {
                "format": "pcm",
                "sample_rate": 16000,
                "intermediate_result_enabled": True,
                "disfluency_removal_enabled": False,
                "keep_dialect": False,
                "vad_model": "far_field_meeting_16k",
                "language_hints": ["zh"],
                "max_sentence_silence": 400,
                "heartbeat": False,
            },
        },
    }, ensure_ascii=False)


def make_finish(task_id: str) -> str:
    return json.dumps({
        "header": {"action": "finish-task", "task_id": task_id},
        "payload": {"input": {}},
    }, ensure_ascii=False)


async def connect(url: str, key: str):
    return await websockets.connect(
        url,
        additional_headers={"Authorization": f"Bearer {key}"},
        open_timeout=10,
        close_timeout=2,
        max_size=None,
        ping_interval=None,
    )


async def wait_event(ws, event: str, timeout_s: float = 10.0) -> float:
    """等到指定 header.event，返回到达时刻（ms）。"""
    deadline = time.monotonic() + timeout_s
    while True:
        timeout = deadline - time.monotonic()
        if timeout <= 0:
            raise TimeoutError(f"等待 {event} 超时")
        raw = await asyncio.wait_for(ws.recv(), timeout=timeout)
        if isinstance(raw, bytes):
            continue
        try:
            obj = json.loads(raw)
        except json.JSONDecodeError:
            continue
        header = obj.get("header") or {}
        ev = header.get("event")
        if ev == "task-failed":
            raise RuntimeError(f"task-failed: {obj}")
        if ev == event:
            return now_ms()


async def finish_task(ws, task_id: str) -> None:
    try:
        await ws.send(make_finish(task_id))
        await wait_event(ws, "task-finished", timeout_s=5.0)
    except Exception:
        # 收尾失败不影响本次测量；B 连接仍会单独关闭。
        pass
    try:
        await ws.close()
    except Exception:
        pass


@dataclass
class Row:
    mode: str
    run: int
    handshake_ms: float | None = None
    hold_ms: float | None = None
    run_to_task_started_ms: float | None = None
    total_to_task_started_ms: float | None = None
    finish_ms: float | None = None
    b_handshake_ms: float | None = None
    a_finish_to_b_started_ms: float | None = None
    press_to_first_text_ms: float | None = None
    ready_to_press_ms: float | None = None
    error: str | None = None


async def run_cold(url: str, key: str, run: int) -> Row:
    row = Row("cold", run)
    task_id = f"probe-{uuid.uuid4().hex[:10]}"
    t0 = now_ms()
    try:
        ws = await connect(url, key)
        row.handshake_ms = now_ms() - t0
        t1 = now_ms()
        await ws.send(make_task(task_id))
        t2 = await wait_event(ws, "task-started")
        row.run_to_task_started_ms = t2 - t1
        row.total_to_task_started_ms = t2 - t0
        t3 = now_ms()
        await finish_task(ws, task_id)
        row.finish_ms = now_ms() - t3
    except Exception as e:
        row.error = f"{type(e).__name__}: {e}"
    return row


async def run_prewarm(url: str, key: str, run: int, hold_ms: int) -> Row:
    row = Row("prewarm", run)
    task_id = f"probe-{uuid.uuid4().hex[:10]}"
    t0 = now_ms()
    try:
        ws = await connect(url, key)
        row.handshake_ms = now_ms() - t0
        t_hold0 = now_ms()
        await asyncio.sleep(hold_ms / 1000.0)
        row.hold_ms = now_ms() - t_hold0
        t1 = now_ms()
        await ws.send(make_task(task_id))
        t2 = await wait_event(ws, "task-started")
        row.run_to_task_started_ms = t2 - t1
        row.total_to_task_started_ms = t2 - t0
        t3 = now_ms()
        await finish_task(ws, task_id)
        row.finish_ms = now_ms() - t3
    except Exception as e:
        row.error = f"{type(e).__name__}: {e}"
    return row


async def wait_first_text(ws) -> float:
    deadline = time.monotonic() + 10.0
    while True:
        timeout = deadline - time.monotonic()
        if timeout <= 0:
            raise TimeoutError("等待首字超时")
        raw = await asyncio.wait_for(ws.recv(), timeout=timeout)
        if isinstance(raw, bytes):
            continue
        try:
            obj = json.loads(raw)
        except json.JSONDecodeError:
            continue
        header = obj.get("header") or {}
        ev = header.get("event")
        if ev == "task-failed":
            raise RuntimeError(f"task-failed: {obj}")
        if ev == "result-generated":
            sentence = ((obj.get("payload") or {}).get("output") or {}).get("sentence") or {}
            if sentence.get("text"):
                return now_ms()


async def send_pcm(ws, pcm: bytes, frame_ms: int) -> None:
    """按 10 ms 一帧实时喂，模拟用户按下后才开口。"""
    frame = 16000 * frame_ms // 1000 * 2
    for off in range(0, len(pcm), frame):
        await ws.send(pcm[off:off + frame])
        await asyncio.sleep(frame_ms / 1000.0)


async def run_ready(url: str, key: str, run: int, hold_ms: int, pcm_path: str) -> Row:
    row = Row("ready", run)
    task_id = f"probe-ready-{uuid.uuid4().hex[:8]}"
    try:
        with open(pcm_path, "rb") as f:
            pcm = f.read()
        t0 = now_ms()
        ws = await connect(url, key)
        row.handshake_ms = now_ms() - t0
        await ws.send(make_task(task_id))
        await wait_event(ws, "task-started")
        await asyncio.sleep(hold_ms / 1000.0)
        t_press = now_ms()
        row.ready_to_press_ms = t_press - t0
        sender = asyncio.create_task(send_pcm(ws, pcm, 10))
        try:
            t_first = await wait_first_text(ws)
            row.press_to_first_text_ms = t_first - t_press
        finally:
            sender.cancel()
            try:
                await sender
            except asyncio.CancelledError:
                pass
        await finish_task(ws, task_id)
    except Exception as e:
        row.error = f"{type(e).__name__}: {e}"
    return row


async def run_hotspare(url: str, key: str, run: int, hold_ms: int) -> Row:
    """A 任务运行中预连接 B；A 收尾后 B 直接 run-task。"""
    row = Row("hotspare", run)
    a_id = f"probe-a-{uuid.uuid4().hex[:8]}"
    b_id = f"probe-b-{uuid.uuid4().hex[:8]}"
    try:
        # A：新建连接并启动任务
        t0 = now_ms()
        a = await connect(url, key)
        row.handshake_ms = now_ms() - t0
        await a.send(make_task(a_id))
        await wait_event(a, "task-started")
        # A 运行期间预连接 B（只握手，不发 run-task）
        t_b0 = now_ms()
        b = await connect(url, key)
        b_handshake = now_ms() - t_b0
        t_hold0 = now_ms()
        await asyncio.sleep(hold_ms / 1000.0)
        row.hold_ms = now_ms() - t_hold0
        row.b_handshake_ms = b_handshake
        # A 收尾
        t_fin0 = now_ms()
        await finish_task(a, a_id)
        row.finish_ms = now_ms() - t_fin0
        # B 直接发 run-task；B 的握手已经在 A 运行期间完成
        t1 = now_ms()
        await b.send(make_task(b_id))
        t2 = await wait_event(b, "task-started")
        row.run_to_task_started_ms = t2 - t1
        # 对热备路径，有意义的“按下到就绪”是 B 的 run-task -> task-started，
        # 不是从 A 启动算起；A 的耗时放在 finish_ms / a_finish_to_b_started_ms。
        row.total_to_task_started_ms = row.run_to_task_started_ms
        row.a_finish_to_b_started_ms = t2 - t_fin0
        await finish_task(b, b_id)
    except Exception as e:
        row.error = f"{type(e).__name__}: {e}"
    return row


async def main_async(args) -> int:
    key = os.environ.get("DASHSCOPE_API_KEY") or os.environ.get("QWEN_ASR_API_KEY")
    url = os.environ.get("QWEN_ASR_ENDPOINT")
    if not key or not url:
        print("需要 DASHSCOPE_API_KEY（或 QWEN_ASR_API_KEY）和 QWEN_ASR_ENDPOINT", file=sys.stderr)
        return 2

    rows: list[Row] = []
    for i in range(args.runs):
        if args.mode == "cold":
            row = await run_cold(url, key, i)
        elif args.mode == "prewarm":
            row = await run_prewarm(url, key, i, args.hold_ms)
        elif args.mode == "ready":
            row = await run_ready(url, key, i, args.hold_ms, args.pcm)
        else:
            row = await run_hotspare(url, key, i, args.hold_ms)
        rows.append(row)
        print(json.dumps(asdict(row), ensure_ascii=False), flush=True)

    ok = [r for r in rows if r.error is None]
    if ok:
        def med(name: str):
            vals = sorted(getattr(r, name) for r in ok if getattr(r, name) is not None)
            return vals[len(vals) // 2] if vals else None

        summary = {
            "mode": args.mode,
            "runs": len(rows),
            "ok": len(ok),
            "failed": len(rows) - len(ok),
            "handshake_median_ms": med("handshake_ms"),
            "run_to_task_started_median_ms": med("run_to_task_started_ms"),
            "total_to_task_started_median_ms": med("total_to_task_started_ms"),
            "finish_median_ms": med("finish_ms"),
        }
        print(json.dumps(summary, ensure_ascii=False))
        if args.json_out:
            with open(args.json_out, "w", encoding="utf-8") as f:
                json.dump({"rows": [asdict(r) for r in rows], "summary": summary}, f, ensure_ascii=False, indent=2)
    return 0 if ok else 1


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=("cold", "prewarm", "hotspare", "ready"), default="cold")
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--hold-ms", type=int, default=300, help="预连接后空闲等待（prewarm/hotspare）")
    parser.add_argument("--json-out", default="")
    parser.add_argument("--pcm", default="tests/data/speech_16k.raw")
    args = parser.parse_args()
    return asyncio.run(main_async(args))


if __name__ == "__main__":
    sys.exit(main())
