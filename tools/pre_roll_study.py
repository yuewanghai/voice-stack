#!/usr/bin/env python3
"""离线验证 pre-roll 与多读指针的收益/代价。

不经过 voice-ui、不依赖实时麦克风。输入一段已有录音，按固定场景切片后
直接送 Qwen-ASR，比较转写结果。

场景：
  pre-roll  用一段“按键前已经开始说话”的音频，比较 0/128/256/512 ms
            回捞对首字和整句 CER 的影响。
  multi     模拟旧会话 release、新会话 press，旧 tail 与新 pre-roll 重叠；
            分别送两个 ASR 任务，观察旧尾字是否保留、新句是否重复。

用法：
  set -a && source config/local.env && set +a
  export DASHSCOPE_API_KEY="${QWEN_ASR_API_KEY}"
  python3 tools/pre_roll_study.py --wav /tmp/cap.wav --mode all \
    --lead-ms 200 --prerolls 0,128,256,512 --tail-ms 256 --release-at-ms 2500

注意：每次切片都会真实占用一次云端 ASR 配额。脚本默认按 20 ms 实时喂帧，
所以一段 3 s 音频约需 3 s；不要把整段长录音直接塞进去。
"""
from __future__ import annotations

import argparse
import asyncio
import difflib
import json
import os
import subprocess
import sys
import tempfile
import time
import uuid
import wave
from array import array
from dataclasses import asdict, dataclass
from pathlib import Path

import websockets


MODEL = "qwen-audio-3.1-asr-flash-message"
SAMPLE_RATE = 16000
FRAME_MS = 20
FRAME_SAMPLES = SAMPLE_RATE * FRAME_MS // 1000


def now_ms() -> float:
    return time.monotonic() * 1000.0


def make_task(task_id: str) -> str:
    return json.dumps(
        {
            "header": {
                "action": "run-task",
                "task_id": task_id,
                "streaming": "duplex",
            },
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
                    "keep_dialect": False,
                    "vad_model": "far_field_meeting_16k",
                    "language_hints": ["zh"],
                    "max_sentence_silence": 400,
                    "heartbeat": False,
                },
            },
        },
        ensure_ascii=False,
    )


def make_finish(task_id: str) -> str:
    return json.dumps(
        {
            "header": {"action": "finish-task", "task_id": task_id},
            "payload": {"input": {}},
        },
        ensure_ascii=False,
    )


async def connect(url: str, key: str):
    return await websockets.connect(
        url,
        additional_headers={"Authorization": f"Bearer {key}"},
        open_timeout=10,
        close_timeout=2,
        max_size=None,
        ping_interval=None,
    )


def pcm_from_wav(path: Path, out_raw: Path) -> array:
    """用 ffmpeg 转 16k/mono/s16le；返回样本数组。"""
    subprocess.run(
        [
            "ffmpeg",
            "-v",
            "error",
            "-y",
            "-i",
            str(path),
            "-ac",
            "1",
            "-ar",
            str(SAMPLE_RATE),
            "-f",
            "s16le",
            str(out_raw),
        ],
        check=True,
    )
    data = out_raw.read_bytes()
    samples = array("h")
    samples.frombytes(data)
    return samples


def frame_rms(samples: array, start: int, length: int) -> float:
    end = min(len(samples), start + length)
    if end <= start:
        return 0.0
    total = 0
    for i in range(start, end):
        v = samples[i]
        total += v * v
    return (total / (end - start)) ** 0.5


def find_speech_span(samples: array) -> tuple[int, int]:
    """用 20 ms RMS 找有声段；保留 100 ms 余量。"""
    n = FRAME_SAMPLES
    frames = [(i, frame_rms(samples, i, n)) for i in range(0, len(samples), n)]
    if not frames:
        return 0, 0
    peak = max(r for _, r in frames)
    threshold = max(300.0, peak * 0.04)
    voiced = [i for i, r in frames if r >= threshold]
    if not voiced:
        return 0, len(samples)
    first = max(0, voiced[0] - SAMPLE_RATE // 10)
    last = min(len(samples), voiced[-1] + n + SAMPLE_RATE // 10)
    return first, last


def make_scene(samples: array, onset_ms: int, lead_ms: int) -> tuple[array, int]:
    """前面加 1 s 静音，按键时刻 = 语音起点 + lead_ms。"""
    pad = SAMPLE_RATE
    scene = array("h", [0]) * pad
    scene.extend(samples)
    scene.extend(array("h", [0]) * pad)
    key_ms = 1000 + onset_ms + lead_ms
    return scene, key_ms


def slice_ms(samples: array, start_ms: int, end_ms: int) -> array:
    a = max(0, start_ms) * SAMPLE_RATE // 1000
    b = min(len(samples), end_ms * SAMPLE_RATE // 1000)
    return samples[a:b]


def normalize_text(text: str) -> str:
    drop = set(" \t\r\n，。！？、；：,.!?;:\"'“”‘’（）()[]【】{}…—-_")
    return "".join(ch for ch in text if ch not in drop).lower()


def text_metrics(ref: str, hyp: str) -> dict:
    ref_n = normalize_text(ref)
    hyp_n = normalize_text(hyp)
    if not ref_n:
        return {"ref_chars": 0, "hyp_chars": len(hyp_n), "cer": None, "similarity": None}
    matcher = difflib.SequenceMatcher(None, ref_n, hyp_n)
    matched = sum(block.size for block in matcher.get_matching_blocks())
    return {
        "ref_chars": len(ref_n),
        "hyp_chars": len(hyp_n),
        "cer": round(1.0 - matched / len(ref_n), 4),
        "similarity": round(matcher.ratio(), 4),
    }


@dataclass
class AsrResult:
    label: str
    text: str = ""
    error: str | None = None
    first_text_ms: float | None = None
    total_ms: float | None = None
    raw_events: int = 0


async def transcribe(url: str, key: str, pcm: bytes, label: str) -> AsrResult:
    task_id = f"study-{uuid.uuid4().hex[:10]}"
    result = AsrResult(label=label)
    sentences: dict[int, str] = {}
    last_text = ""
    ws = None
    try:
        t0 = now_ms()
        ws = await connect(url, key)
        await ws.send(make_task(task_id))
        deadline = time.monotonic() + 10.0
        while True:
            raw = await asyncio.wait_for(ws.recv(), timeout=deadline - time.monotonic())
            if isinstance(raw, bytes):
                continue
            obj = json.loads(raw)
            ev = (obj.get("header") or {}).get("event")
            if ev == "task-started":
                break
            if ev == "task-failed":
                raise RuntimeError(f"task-failed: {obj}")
        t_press = now_ms()

        async def sender():
            for off in range(0, len(pcm), FRAME_SAMPLES * 2):
                await ws.send(pcm[off : off + FRAME_SAMPLES * 2])
                await asyncio.sleep(FRAME_MS / 1000.0)

        send_task = asyncio.create_task(sender())
        await send_task
        await ws.send(make_finish(task_id))

        end_deadline = time.monotonic() + 5.0
        while True:
            raw = await asyncio.wait_for(ws.recv(), timeout=end_deadline - time.monotonic())
            if isinstance(raw, bytes):
                continue
            obj = json.loads(raw)
            result.raw_events += 1
            ev = (obj.get("header") or {}).get("event")
            if ev == "task-failed":
                raise RuntimeError(f"task-failed: {obj}")
            if ev == "result-generated":
                sentence = ((obj.get("payload") or {}).get("output") or {}).get("sentence") or {}
                text = sentence.get("text") or ""
                if text:
                    sid = int(sentence.get("sentence_id") or sentence.get("sid") or 0)
                    sentences[sid] = text
                    last_text = text
                    if result.first_text_ms is None:
                        result.first_text_ms = now_ms() - t_press
            if ev == "task-finished":
                break
        result.total_ms = now_ms() - t0
        await ws.close()
    except Exception as e:
        result.error = f"{type(e).__name__}: {e}"
        try:
            await ws.close()
        except Exception:
            pass
    result.text = "".join(sentences.values()) if sentences else last_text
    return result


def write_report(payload: dict, path: Path) -> None:
    path.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")


async def run(args) -> int:
    key = os.environ.get("DASHSCOPE_API_KEY") or os.environ.get("QWEN_ASR_API_KEY")
    url = os.environ.get("QWEN_ASR_ENDPOINT")
    if not key or not url:
        print("需要 DASHSCOPE_API_KEY（或 QWEN_ASR_API_KEY）和 QWEN_ASR_ENDPOINT", file=sys.stderr)
        return 2

    wav = Path(args.wav)
    if not wav.exists():
        print(f"找不到音频：{wav}", file=sys.stderr)
        return 2

    prerolls = [int(x) for x in args.prerolls.split(",") if x.strip()]

    with tempfile.TemporaryDirectory(prefix="pre-roll-study-") as td:
        samples = pcm_from_wav(wav, Path(td) / "src.raw")
        first, last = find_speech_span(samples)
        trimmed = samples[first:last]
        onset_ms = 1000
        scene, key_ms = make_scene(trimmed, onset_ms, args.lead_ms)
        speech_ms = len(trimmed) * 1000 // SAMPLE_RATE
        scene_ms = len(scene) * 1000 // SAMPLE_RATE

        print(
            f"wav={wav} duration={len(samples) / SAMPLE_RATE:.2f}s "
            f"speech={speech_ms}ms scene={scene_ms}ms key={key_ms}ms"
        )

        full_pcm = scene.tobytes()
        full = await transcribe(url, key, full_pcm, "full")
        print(json.dumps({"ref": asdict(full)}, ensure_ascii=False))
        rows = []

        if args.mode in ("pre-roll", "all"):
            for p in prerolls:
                start = key_ms - p
                clip = slice_ms(scene, start, scene_ms)
                r = await transcribe(url, key, clip.tobytes(), f"preroll_{p}")
                metrics = text_metrics(full.text, r.text)
                row = {
                    "kind": "pre-roll",
                    "preroll_ms": p,
                    "clip_ms": (start, scene_ms),
                    "asr": asdict(r),
                    "metrics": metrics,
                }
                rows.append(row)
                print(json.dumps(row, ensure_ascii=False))

        if args.mode in ("multi", "all"):
            release = key_ms + args.release_at_ms
            press = release + args.press_gap_ms
            old_end = release + args.tail_ms
            old_start = max(0, release - args.old_context_ms)
            new_start = press - (prerolls[-1] if prerolls else 256)
            old_clip = slice_ms(scene, old_start, old_end)
            new_clip = slice_ms(scene, new_start, scene_ms)
            old = await transcribe(url, key, old_clip.tobytes(), f"old_tail_{args.tail_ms}")
            new = await transcribe(url, key, new_clip.tobytes(), f"new_preroll_{press - new_start}")
            old_n, new_n = normalize_text(old.text), normalize_text(new.text)
            sm = difflib.SequenceMatcher(None, old_n, new_n)
            common = sum(b.size for b in sm.get_matching_blocks())
            concatenated = old.text + new.text
            row = {
                "kind": "multi-reader",
                "release_ms": release,
                "press_ms": press,
                "old_window_ms": (old_start, old_end),
                "new_window_ms": (new_start, scene_ms),
                "old": asdict(old),
                "new": asdict(new),
                "concatenated_text": concatenated,
                "combined_metrics_vs_reference": text_metrics(full.text, concatenated),
                "overlap_chars": common,
                "overlap_ratio_of_old": round(common / max(1, len(old_n)), 4),
                "overlap_ratio_of_new": round(common / max(1, len(new_n)), 4),
                "reference": full.text,
            }
            rows.append(row)
            print(json.dumps(row, ensure_ascii=False))

        payload = {
            "wav": str(wav),
            "mode": args.mode,
            "lead_ms": args.lead_ms,
            "speech_ms": speech_ms,
            "key_ms": key_ms,
            "reference": asdict(full),
            "rows": rows,
        }
        if args.json_out:
            write_report(payload, Path(args.json_out))
        return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--wav", required=True)
    parser.add_argument("--mode", choices=("pre-roll", "multi", "all"), default="all")
    parser.add_argument("--lead-ms", type=int, default=200, help="按键落后于语音起点的毫秒数")
    parser.add_argument("--prerolls", default="0,128,256,512")
    parser.add_argument("--tail-ms", type=int, default=256)
    parser.add_argument("--release-at-ms", type=int, default=2500)
    parser.add_argument("--press-gap-ms", type=int, default=50)
    parser.add_argument("--old-context-ms", type=int, default=1000)
    parser.add_argument("--json-out", default="")
    return asyncio.run(run(parser.parse_args()))


if __name__ == "__main__":
    raise SystemExit(main())
