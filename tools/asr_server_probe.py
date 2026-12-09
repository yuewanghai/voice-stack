#!/usr/bin/env python3
"""ASR 服务端链路能力探针。

回答三个问题，不替代产品回归：
1. 服务端是否协商 WebSocket 压缩；
2. 服务端接受哪些上行帧长，首字是否随帧长变化；
3. 首个 partial 之后，服务端的事件节奏大概是多少。

用法：
  set -a && source config/local.env && set +a
  export DASHSCOPE_API_KEY="$QWEN_ASR_API_KEY"

  python3 tools/asr_server_probe.py --mode caps
  python3 tools/asr_server_probe.py --mode cadence \
      --include 68f89b70-a083-4cf0-ac26-3c0cb6a2a549.wav \
      --include 5b4c0aff-a25c-491c-9d70-e35fbd74d991.wav \
      --repeat 2 --out /tmp/asr_server_probe.jsonl
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import sys
import time
import uuid
from pathlib import Path

import websockets

sys.path.insert(0, str(Path(__file__).resolve().parent))
import voice_perf_suite as vps  # noqa: E402

SR = 16000


def now_ms() -> float:
    return time.monotonic() * 1000.0


async def connect(url: str, key: str, compression):
    return await websockets.connect(
        url,
        additional_headers={"Authorization": f"Bearer {key}"},
        compression=compression,
        open_timeout=10,
        close_timeout=2,
        max_size=None,
        ping_interval=None,
    )


async def recv_json(ws, deadline: float) -> dict:
    while True:
        timeout = deadline - time.monotonic()
        if timeout <= 0:
            raise TimeoutError("等待事件超时")
        raw = await asyncio.wait_for(ws.recv(), timeout=timeout)
        if isinstance(raw, bytes):
            continue
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            continue


async def probe_caps(url: str, key: str) -> list[dict]:
    rows = []
    for label, compression in (("none", None), ("deflate", "deflate")):
        ws = await connect(url, key, compression)
        try:
            headers = dict(ws.response.headers)
            rows.append({
                "kind": "caps",
                "compression_offer": label,
                "status": ws.response.status_code,
                "sec_websocket_extensions": headers.get("sec-websocket-extensions"),
                "server": headers.get("server"),
                "date": headers.get("date"),
                "x_request_id": headers.get("x-request-id"),
            })
        finally:
            await ws.close()
    return rows


async def run_cadence_one(
    url: str,
    key: str,
    pcm: bytes,
    label: str,
    frame_ms: int,
    first_ms: int,
    repeat: int,
) -> dict:
    task_id = f"probe-{uuid.uuid4().hex[:10]}"
    frame_bytes = SR * frame_ms // 1000 * 2
    first_bytes = SR * first_ms // 1000 * 2 if first_ms > 0 else frame_bytes
    ws = None
    row = {
        "kind": "cadence",
        "file": label,
        "frame_ms": frame_ms,
        "first_ms": first_ms,
        "repeat": repeat,
        "audio_ms": round(len(pcm) / 2 / SR * 1000, 1),
        "task_ms": None,
        "first_text_ms": None,
        "finalize_ms": None,
        "partial_events": 0,
        "partial_intervals_ms": [],
        "first_text": "",
        "text": "",
        "error": None,
    }
    try:
        ws = await connect(url, key, None)
        t0 = now_ms()
        await ws.send(vps.make_task(task_id))
        deadline = time.monotonic() + 10
        while True:
            obj = await recv_json(ws, deadline)
            ev = (obj.get("header") or {}).get("event")
            if ev == "task-started":
                break
            if ev == "task-failed":
                raise RuntimeError(f"task-failed: {obj}")
        row["task_ms"] = round(now_ms() - t0, 1)

        finals: dict[int, str] = {}
        partials: dict[int, str] = {}
        first_text_at = None
        first_text = ""
        last_partial_at = None
        intervals: list[float] = []

        def consume(obj: dict) -> None:
            nonlocal first_text_at, first_text, last_partial_at
            if (obj.get("header") or {}).get("event") != "result-generated":
                return
            s = ((obj.get("payload") or {}).get("output") or {}).get("sentence") or {}
            text = s.get("text") or ""
            if not text:
                return
            sid = int(s.get("sentence_id") or 0)
            if s.get("sentence_end"):
                finals[sid] = text
            else:
                partials[sid] = text
                row["partial_events"] += 1
                at = now_ms()
                if last_partial_at is not None:
                    intervals.append(round(at - last_partial_at, 1))
                last_partial_at = at
            if first_text_at is None:
                first_text_at = now_ms()
                first_text = text

        async def drain() -> None:
            deadline = time.monotonic() + 25
            while True:
                obj = await recv_json(ws, deadline)
                ev = (obj.get("header") or {}).get("event")
                if ev == "task-failed":
                    raise RuntimeError(f"task-failed: {obj}")
                if ev == "task-finished":
                    return
                consume(obj)

        reader = asyncio.create_task(drain())
        off = 0
        first = True
        while off < len(pcm):
            n = first_bytes if first else frame_bytes
            chunk = pcm[off:off + n]
            off += n
            first = False
            await ws.send(chunk)
            await asyncio.sleep(max(0.0, len(chunk) / 2 / SR))
        row["feed_done_ms"] = round(now_ms() - t0, 1)

        await ws.send(vps.make_finish(task_id))
        await reader
        row["final_ms"] = round(now_ms() - t0, 1)
        row["finalize_ms"] = round(row["final_ms"] - row["feed_done_ms"], 1)
        if first_text_at is not None:
            row["first_text_ms"] = round(first_text_at - t0, 1)
            row["first_text"] = first_text
        row["partial_intervals_ms"] = intervals
        ordered = [finals[k] for k in sorted(finals)]
        if ordered:
            row["text"] = "".join(ordered)
        elif partials:
            row["text"] = "".join(partials[k] for k in sorted(partials))
        else:
            row["text"] = first_text
        await ws.close()
    except Exception as e:
        row["error"] = f"{type(e).__name__}: {e}"
        try:
            if ws:
                await ws.close()
        except Exception:
            pass
    return row


def summarize(rows: list[dict]) -> dict:
    cadence = [r for r in rows if r.get("kind") == "cadence" and not r.get("error")]
    groups: dict[tuple[int, int], list[dict]] = {}
    for r in cadence:
        groups.setdefault((r["frame_ms"], r["first_ms"]), []).append(r)
    out = {}
    for (frame, first), rs in sorted(groups.items()):
        firsts = [r["first_text_ms"] for r in rs if r["first_text_ms"] is not None]
        tasks = [r["task_ms"] for r in rs if r["task_ms"] is not None]
        intervals = [x for r in rs for x in r["partial_intervals_ms"]]
        out[f"{first}ms+{frame}ms"] = {
            "n": len(rs),
            "task_p50_ms": round(sorted(tasks)[len(tasks) // 2], 1) if tasks else None,
            "first_text_p50_ms": round(sorted(firsts)[len(firsts) // 2], 1) if firsts else None,
            "first_text_min_ms": min(firsts) if firsts else None,
            "partial_event_n": sum(r["partial_events"] for r in rs),
            "partial_interval_p50_ms": round(sorted(intervals)[len(intervals) // 2], 1) if intervals else None,
            "errors": sum(1 for r in rs if r.get("error")),
        }
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["caps", "cadence", "all"], default="all")
    ap.add_argument("--corpus", default=str(Path.home() / ".local/share/OpenLess/recordings"))
    ap.add_argument("--include", action="append", default=[])
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--frames", default="20,100,128")
    ap.add_argument("--first-ms", type=int, default=0,
                    help="首块长度；0 表示与 frame 相同。20+128 这种混合节奏用 20。")
    ap.add_argument("--out", default="/tmp/asr_server_probe.jsonl")
    args = ap.parse_args()

    url = os.environ.get("QWEN_ASR_ENDPOINT")
    key = os.environ.get("QWEN_ASR_API_KEY") or os.environ.get("DASHSCOPE_API_KEY")
    if not url or not key:
        print("缺少 QWEN_ASR_ENDPOINT / QWEN_ASR_API_KEY", file=sys.stderr)
        return 2

    rows: list[dict] = []
    if args.mode in ("caps", "all"):
        rows.extend(asyncio.run(probe_caps(url, key)))

    if args.mode in ("cadence", "all"):
        files = []
        for name in args.include:
            p = Path(args.corpus) / name
            if p.exists():
                files.append(p)
            else:
                print(f"跳过不存在: {p}", file=sys.stderr)
        if not files:
            print("cadence 模式需要 --include 至少一个存在的 wav", file=sys.stderr)
            return 2
        frames = [int(x) for x in args.frames.split(",") if x.strip()]
        for p in files:
            pcm = vps.wav_to_samples(p).tobytes()
            for frame in frames:
                for i in range(args.repeat):
                    rows.append(asyncio.run(run_cadence_one(
                        url, key, pcm, p.name, frame, args.first_ms, i + 1)))
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("w", encoding="utf-8") as f:
        for r in rows:
            f.write(json.dumps(r, ensure_ascii=False) + "\n")
    print(json.dumps({"out": str(out), "summary": summarize(rows)}, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
