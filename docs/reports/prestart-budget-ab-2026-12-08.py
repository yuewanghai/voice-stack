#!/usr/bin/env python3
"""A/B: prestart 首包预算（unlimited vs 4帧）对首字与 task-started 的影响。"""
import argparse, asyncio, json, os, time, uuid
from pathlib import Path
import websockets

MODEL = "qwen-audio-3.1-asr-flash-message"
FRAME_BYTES = 4096  # 128 ms @ 16k mono s16le
FRAME_MS = 128
INITIAL_FRAMES = 2  # 256 ms pre-roll


def now_ms():
    return time.monotonic() * 1000.0


def make_task(task_id):
    return json.dumps({
        "header": {"action": "run-task", "task_id": task_id, "streaming": "duplex"},
        "payload": {
            "input": {},
            "task_group": "audio", "task": "asr", "function": "recognition",
            "model": MODEL,
            "parameters": {
                "format": "pcm", "sample_rate": 16000,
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


async def run_one(url, key, pcm, mode, budget, initial_frames, timeout_s=8.0):
    task_id = f"budget-{mode}-{uuid.uuid4().hex[:8]}"
    t0 = now_ms()
    ws = await websockets.connect(url, additional_headers={"Authorization": f"Bearer {key}"},
                                  open_timeout=10, close_timeout=2, max_size=None,
                                  ping_interval=None)
    await ws.send(make_task(task_id))
    t_run = now_ms()
    result = {"mode": mode, "budget": budget, "task_started_ms": None,
              "first_text_ms": None, "first_text": None,
              "frames_before_started": 0, "sent_frames": 0, "error": None}
    started = False
    first_text = asyncio.Event()
    close_evt = asyncio.Event()

    async def recv():
        nonlocal started
        while not close_evt.is_set():
            try:
                raw = await asyncio.wait_for(ws.recv(), timeout=0.2)
            except asyncio.TimeoutError:
                continue
            except websockets.ConnectionClosed:
                return
            if isinstance(raw, bytes):
                continue
            try:
                obj = json.loads(raw)
            except Exception:
                continue
            h = obj.get("header") or {}
            ev = h.get("event")
            if ev == "task-started":
                started = True
                result["task_started_ms"] = now_ms() - t_run
            elif ev == "result-generated":
                s = ((obj.get("payload") or {}).get("output") or {}).get("sentence") or {}
                text = s.get("text")
                if text and result["first_text"] is None:
                    result["first_text"] = text
                    result["first_text_ms"] = now_ms() - t_run
                    first_text.set()
                    return
            elif ev == "task-failed":
                result["error"] = json.dumps(obj, ensure_ascii=False)[:300]
                first_text.set()
                return

    async def send():
        total = (len(pcm) + FRAME_BYTES - 1) // FRAME_BYTES
        for i in range(total):
            # 前 initial_frames 帧视为 t0 已积压；其余按 128 ms 实时到达。
            due = t_run if i < initial_frames else t_run + (i - initial_frames + 1) * FRAME_MS
            wait = (due - now_ms()) / 1000.0
            if wait > 0:
                await asyncio.sleep(wait)
            # 预算模式：超过预算就等 task-started；已开始时不再等。
            while (mode == "budget" and result["sent_frames"] >= budget and not started):
                await asyncio.sleep(0.005)
            await ws.send(pcm[i*FRAME_BYTES:(i+1)*FRAME_BYTES])
            result["sent_frames"] += 1
            if not started:
                result["frames_before_started"] += 1

    rtask = asyncio.create_task(recv())
    stask = asyncio.create_task(send())
    try:
        await asyncio.wait_for(first_text.wait(), timeout=timeout_s)
    except asyncio.TimeoutError:
        result["error"] = result["error"] or "timeout"
    finally:
        close_evt.set()
        stask.cancel()
        rtask.cancel()
        try:
            await ws.close()
        except Exception:
            pass
    return result


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jsonl", default="/tmp/qwen_only_p256_2026-12-08.jsonl")
    ap.add_argument("--raw-dir", default="/tmp/preroll_raw")
    ap.add_argument("--limit", type=int, default=55)
    ap.add_argument("--budget", type=int, default=4)
    ap.add_argument("--initial-frames", type=int, default=INITIAL_FRAMES)
    ap.add_argument("--out", default="/tmp/prestart_budget_ab.jsonl")
    args = ap.parse_args()

    root = Path("/home/yuewanghai/Documents/Voice stack/work/vs300")
    env = {}
    for line in (root / "config/local.env").read_text().splitlines():
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            env[k.strip()] = v.strip().strip('"').strip("'")
    key = env.get("QWEN_ASR_API_KEY") or env.get("DASHSCOPE_API_KEY")
    url = env.get("QWEN_ASR_ENDPOINT", "wss://dashscope.aliyuncs.com/api-ws/v1/inference")
    assert key, "missing API key"

    rows = [json.loads(x) for x in Path(args.jsonl).read_text().splitlines() if x.strip()][:args.limit]
    raw_dir = Path(args.raw_dir)
    out = Path(args.out)
    done = 0
    with out.open("w") as f:
        for row in rows:
            stem = Path(row["file"]).stem
            raw = raw_dir / f"{stem}.raw"
            if not raw.exists():
                print("skip", stem)
                continue
            pcm = raw.read_bytes()
            for mode, budget in (("unlimited", 0), ("budget", args.budget)):
                try:
                    r = await run_one(url, key, pcm, mode, budget, args.initial_frames)
                except Exception as e:
                    r = {"mode": mode, "budget": budget, "error": repr(e)}
                r.update({"file": row["file"], "ref_text": row.get("ref_text"),
                          "audio_ms": row.get("audio_ms")})
                f.write(json.dumps(r, ensure_ascii=False) + "\n")
                f.flush()
                done += 1
                if done % 10 == 0:
                    print(done)
    print("done", done)


if __name__ == "__main__":
    asyncio.run(main())
