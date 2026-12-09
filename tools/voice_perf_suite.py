#!/usr/bin/env python3
"""真实录音批量性能基准：首字、收尾、RTF、相对完整转写的识别保持率。

设计口径：
- 连接预建（等价于当前 prewarm 槽），但 run-task 在“按下”时刻才发；
  因此首字包含 run-task -> task-started 的成本，和产品路径一致。
- pre-roll 变体：按下前已经在 ring 里的音频，在 task-started 后立即突发发出，
  按下之后的音频按 20 ms 实时节奏喂；这不是“把整段录音当离线文件”。
- 参考文本：同一模型对完整音频的转写。它衡量的是管线截断/切点造成的
  内容损失，不是外部人工标注的绝对识别率；报告里会明确区分。
- RTF：
  - rtf_wall = 按下 -> task-finished / 音频时长（含实时喂入，下限约 1）
  - rtf_finalize = 末帧 -> task-finished / 音频时长（服务端收尾）
  - fast 变体：不按实时节奏，尽力发送，得到服务端吞吐上界。

用法：
  set -a && source config/local.env && set +a
  export DASHSCOPE_API_KEY="${QWEN_ASR_API_KEY}"

  # 先看语料
  python3 tools/voice_perf_suite.py --mode corpus --limit 60

  # 跑 60 条真实录音 × full/0/256/512
  python3 tools/voice_perf_suite.py --mode run --limit 60 \
      --out /tmp/voice_perf.jsonl

  # 汇总
  python3 tools/voice_perf_suite.py --mode summarize \
      --out /tmp/voice_perf.jsonl --json /tmp/voice_perf_summary.json
"""
from __future__ import annotations

import argparse
import asyncio
import glob
import json
import os
import random
import statistics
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
SR = 16000
FRAME_MS = 20
FRAME_SAMPLES = SR * FRAME_MS // 1000
FRAME_BYTES = FRAME_SAMPLES * 2
LEAD_MS = 200
LEAD_PAD_MS = 1000
TAIL_PAD_MS = 300
MAX_SENTENCE_SILENCE = 400
PREROLLS = (0, 256, 512)


def now_ms() -> float:
    return time.monotonic() * 1000.0


def make_task(task_id: str) -> str:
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
                    "sample_rate": SR,
                    "intermediate_result_enabled": True,
                    "disfluency_removal_enabled": False,
                    "keep_dialect": False,
                    "vad_model": "far_field_meeting_16k",
                    "language_hints": ["zh"],
                    "max_sentence_silence": MAX_SENTENCE_SILENCE,
                    "heartbeat": False,
                },
            },
        },
        ensure_ascii=False,
    )


def make_finish(task_id: str) -> str:
    return json.dumps(
        {"header": {"action": "finish-task", "task_id": task_id}, "payload": {"input": {}}},
        ensure_ascii=False,
    )


async def connect(url: str, key: str):
    # 产品端 tungstenite 没有启用 permessage-deflate；测试必须显式关闭，
    # 否则 websockets 默认会协商压缩，测出来的不是产品链路。
    return await websockets.connect(
        url,
        additional_headers={"Authorization": f"Bearer {key}"},
        compression=None,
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


def wav_to_samples(path: Path) -> array:
    """优先直接读 16k/mono/s16；其他格式用 ffmpeg 转。"""
    try:
        with wave.open(str(path), "rb") as w:
            if w.getframerate() == SR and w.getnchannels() == 1 and w.getsampwidth() == 2:
                data = w.readframes(w.getnframes())
                s = array("h")
                s.frombytes(data)
                return s
    except Exception:
        pass
    with tempfile.TemporaryDirectory(prefix="perf-wav-") as td:
        raw = Path(td) / "a.raw"
        subprocess.run(
            ["ffmpeg", "-v", "error", "-y", "-i", str(path), "-ac", "1", "-ar", str(SR), "-f", "s16le", str(raw)],
            check=True,
        )
        s = array("h")
        s.frombytes(raw.read_bytes())
        return s


def frame_rms(s: array, start: int, n: int) -> float:
    end = min(len(s), start + n)
    if end <= start:
        return 0.0
    total = 0.0
    for i in range(start, end):
        v = s[i]
        total += v * v
    return (total / (end - start)) ** 0.5


def speech_span(s: array) -> tuple[int, int, float]:
    """20 ms RMS 找有声段，保留 100 ms 余量。返回 (start, end, peak)。"""
    frames = [(i, frame_rms(s, i, FRAME_SAMPLES)) for i in range(0, len(s), FRAME_SAMPLES)]
    if not frames:
        return 0, 0, 0.0
    peak = max(r for _, r in frames)
    threshold = max(300.0, peak * 0.04)
    voiced = [i for i, r in frames if r >= threshold]
    if not voiced:
        # 近静音录音没有“有声段”。旧实现返回整段，导致 2 s 底噪被当成
        # 2 s speech 参与筛选，既污染语料统计，也会让 full 参考变成空转写。
        return 0, 0, peak
    first = max(0, voiced[0] - SR // 10)
    last = min(len(s), voiced[-1] + FRAME_SAMPLES + SR // 10)
    return first, last, peak


def first_voiced_ms(s: array, start_ms: int, end_ms: int) -> int | None:
    """在 [start_ms, end_ms) 内找第一个超过局部阈值的 20 ms 帧，返回帧起点毫秒。"""
    a = max(0, start_ms) * SR // 1000
    b = min(len(s), end_ms * SR // 1000)
    frames = [(i, frame_rms(s, i, FRAME_SAMPLES)) for i in range(a, b, FRAME_SAMPLES)]
    if not frames:
        return None
    peak = max(r for _, r in frames)
    threshold = max(300.0, peak * 0.05)
    for i, r in frames:
        if r >= threshold:
            return max(0, i * 1000 // SR - 160)
    return None


def normalize_text(text: str) -> str:
    drop = set(" \t\r\n，。！？、；：,.!?;:\"'“”‘’（）()[]【】{}…—-_·")
    return "".join(ch for ch in text if ch not in drop).lower()


def levenshtein(a: str, b: str) -> int:
    if len(a) < len(b):
        a, b = b, a
    prev = list(range(len(b) + 1))
    for i, ca in enumerate(a, 1):
        cur = [i]
        for j, cb in enumerate(b, 1):
            cur.append(min(prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (ca != cb)))
        prev = cur
    return prev[-1]


def text_metrics(ref: str, hyp: str) -> dict:
    r = normalize_text(ref)
    h = normalize_text(hyp)
    if not r:
        return {"ref_chars": 0, "hyp_chars": len(h), "cer": None, "char_acc": None,
                "exact": False, "prefix4": False, "prefix2": False}
    dist = levenshtein(r, h)
    return {
        "ref_chars": len(r),
        "hyp_chars": len(h),
        "cer": round(dist / len(r), 4),
        "char_acc": round(max(0.0, 1.0 - dist / len(r)), 4),
        "exact": r == h,
        "prefix4": len(r) >= 4 and h.startswith(r[:4]),
        "prefix2": len(r) >= 2 and h.startswith(r[:2]),
    }


@dataclass
class Result:
    label: str
    audio_ms: float
    press_to_task_ms: float | None
    press_to_first_text_ms: float | None
    press_to_feed_done_ms: float | None
    press_to_final_ms: float | None
    finalize_ms: float | None
    rtf_wall: float | None
    rtf_finalize: float | None
    text: str = ""
    sentences: int = 0
    first_text: str = ""
    error: str | None = None
    prekey_ms: float = 0.0
    post_ms: float = 0.0


async def run_one(
    url: str,
    key: str,
    pcm: bytes,
    label: str,
    prekey_pcm: bytes | None,
    realtime: bool,
    timeout_s: float = 20.0,
    total_audio_ms: float | None = None,
) -> Result:
    task_id = f"perf-{uuid.uuid4().hex[:10]}"
    if total_audio_ms is None:
        total_audio_ms = (len(pcm) + (len(prekey_pcm) if prekey_pcm else 0)) / 2 / SR * 1000
    audio_ms = total_audio_ms
    r = Result(label=label, audio_ms=round(audio_ms, 1), press_to_task_ms=None,
               press_to_first_text_ms=None, press_to_feed_done_ms=None,
               press_to_final_ms=None, finalize_ms=None, rtf_wall=None,
               rtf_finalize=None)
    ws = None
    try:
        ws = await connect(url, key)
        t_press = now_ms()
        await ws.send(make_task(task_id))
        deadline = time.monotonic() + 10.0
        while True:
            obj = await recv_json(ws, deadline)
            ev = (obj.get("header") or {}).get("event")
            if ev == "task-started":
                break
            if ev == "task-failed":
                raise RuntimeError(f"task-failed: {obj}")
        r.press_to_task_ms = round(now_ms() - t_press, 1)

        finals: dict[int, str] = {}
        partials: dict[int, str] = {}
        first_text_at = None
        first_text = ""

        def consume(obj: dict) -> None:
            nonlocal first_text_at, first_text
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
            if first_text_at is None:
                first_text_at = now_ms()
                first_text = text

        async def drain_results() -> None:
            deadline = time.monotonic() + timeout_s
            while True:
                obj = await recv_json(ws, deadline)
                ev = (obj.get("header") or {}).get("event")
                if ev == "task-failed":
                    raise RuntimeError(f"task-failed: {obj}")
                if ev == "task-finished":
                    return
                consume(obj)

        read_task = asyncio.create_task(drain_results())

        if prekey_pcm:
            for off in range(0, len(prekey_pcm), FRAME_BYTES):
                await ws.send(prekey_pcm[off:off + FRAME_BYTES])

        for off in range(0, len(pcm), FRAME_BYTES):
            await ws.send(pcm[off:off + FRAME_BYTES])
            if realtime:
                await asyncio.sleep(FRAME_MS / 1000.0)
            else:
                # 极速模式只让出事件循环，避免把发送完全串行化。
                await asyncio.sleep(0)
        r.press_to_feed_done_ms = round(now_ms() - t_press, 1)

        await ws.send(make_finish(task_id))
        await read_task
        r.press_to_final_ms = round(now_ms() - t_press, 1)
        if first_text_at is not None:
            r.press_to_first_text_ms = round(first_text_at - t_press, 1)
            r.first_text = first_text
        if r.press_to_feed_done_ms is not None:
            r.finalize_ms = round(r.press_to_final_ms - r.press_to_feed_done_ms, 1)
        r.rtf_wall = round(r.press_to_final_ms / audio_ms, 4) if audio_ms else None
        r.rtf_finalize = round(r.finalize_ms / audio_ms, 4) if audio_ms else None
        r.sentences = len(finals)
        r.prekey_ms = round((len(prekey_pcm) if prekey_pcm else 0) / 2 / SR * 1000, 1)
        r.post_ms = round(len(pcm) / 2 / SR * 1000, 1)
        ordered = [finals[k] for k in sorted(finals)]
        if ordered:
            r.text = "".join(ordered)
        elif partials:
            r.text = "".join(partials[k] for k in sorted(partials))
        else:
            r.text = first_text
        await ws.close()
    except Exception as e:
        r.error = f"{type(e).__name__}: {e}"
        try:
            if ws:
                await ws.close()
        except Exception:
            pass
    return r


def read_jsonl(path: Path) -> list[dict]:
    rows = []
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if line:
                try:
                    rows.append(json.loads(line))
                except json.JSONDecodeError:
                    pass
    return rows


def append_jsonl(path: Path, obj: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a", encoding="utf-8") as f:
        f.write(json.dumps(obj, ensure_ascii=False) + "\n")
        f.flush()


def select_corpus(paths: list[Path], limit: int, min_dur: float, max_dur: float,
                  seed: int, include: list[str]) -> list[dict]:
    items = []
    for p in paths:
        try:
            s = wav_to_samples(p)
        except Exception:
            continue
        dur = len(s) / SR
        first, last, peak = speech_span(s)
        speech = (last - first) / SR
        if dur < min_dur or dur > max_dur or speech < 0.5:
            continue
        items.append({"path": str(p), "dur_s": round(dur, 3), "speech_s": round(speech, 3), "peak": round(peak, 1)})

    by_name = {Path(x["path"]).name: x for x in items}
    picked = []
    for name in include:
        hit = by_name.get(Path(name).name)
        if hit and hit not in picked:
            picked.append(hit)
    rest = [x for x in items if x not in picked]
    rest.sort(key=lambda x: x["dur_s"])
    if limit <= len(picked) or not rest:
        return picked[:limit] if limit else picked

    # 按时长分层抽样：短、中、长都覆盖，避免只测 2 s 片段。
    buckets = [(1.5, 2.5), (2.5, 4.0), (4.0, 6.0), (6.0, 10.0), (10.0, max_dur + 0.01)]
    quota = max(1, (limit - len(picked)) // len(buckets))
    rng = random.Random(seed)
    for lo, hi in buckets:
        group = [x for x in rest if lo <= x["dur_s"] < hi and x not in picked]
        if group:
            picked.extend(rng.sample(group, min(quota, len(group))))
    # 不足补满，优先中等长度
    remaining = [x for x in rest if x not in picked]
    remaining.sort(key=lambda x: abs(x["dur_s"] - 4.0))
    picked.extend(remaining[: max(0, limit - len(picked))])
    picked.sort(key=lambda x: x["dur_s"])
    return picked[:limit]


def percentile(vals: list[float], q: float) -> float | None:
    if not vals:
        return None
    s = sorted(vals)
    if len(s) == 1:
        return round(s[0], 1)
    idx = (len(s) - 1) * q
    lo = int(idx)
    hi = min(lo + 1, len(s) - 1)
    w = idx - lo
    return round(s[lo] * (1 - w) + s[hi] * w, 1)


def summarize(rows: list[dict], out_json: Path | None = None) -> dict:
    # 每个 (file, variant) 只保留最后一条成功记录
    latest: dict[tuple[str, str], dict] = {}
    for row in rows:
        latest[(row["file"], row["variant"])] = row

    files = sorted({k[0] for k in latest})
    variants = ["full"] + sorted({k[1] for k in latest if k[1] not in ("full", "fast")},
                                 key=lambda x: (len(x), x)) + ["fast"]
    variants = [v for v in variants if any(k[1] == v for k in latest)]

    def get(file: str, variant: str) -> dict | None:
        return latest.get((file, variant))

    summary: dict = {
        "model": MODEL, "lead_ms": LEAD_MS, "max_sentence_silence": MAX_SENTENCE_SILENCE, "frame_ms": FRAME_MS,
        "files": len(files), "variants": {},
        "reference_note": "CER/准确率以同一模型完整转写为参考，衡量管线截断损失，不是人工标注绝对准确率",
    }

    ref_text = {}
    empty_reference = []
    for f in files:
        r = get(f, "full")
        if r and not r.get("error") and normalize_text(r.get("text", "")):
            ref_text[f] = r.get("text", "")
        else:
            empty_reference.append(f)
    files = sorted(ref_text)
    summary["files"] = len(files)
    summary["files_total"] = len(ref_text) + len(empty_reference)
    summary["empty_reference_n"] = len(empty_reference)
    summary["empty_reference_files"] = empty_reference
    summary["valid_reference_note"] = "仅完整转写非空的录音进入质量统计；空参考单独计数，不静默丢弃"

    for v in variants:
        rs = [get(f, v) for f in files if get(f, v) and not get(f, v).get("error")]
        if not rs:
            continue
        first = [x["press_to_first_text_ms"] for x in rs if x.get("press_to_first_text_ms") is not None]
        task = [x["press_to_task_ms"] for x in rs if x.get("press_to_task_ms") is not None]
        finalize = [x["finalize_ms"] for x in rs if x.get("finalize_ms") is not None]
        rtf_wall = [x["rtf_wall"] for x in rs if x.get("rtf_wall") is not None]
        rtf_fin = [x["rtf_finalize"] for x in rs if x.get("rtf_finalize") is not None]
        metrics = []
        exact = 0
        prefix4 = 0
        prefix2 = 0
        for x in rs:
            ref = ref_text.get(x["file"])
            if ref is None or v == "full":
                continue
            m = text_metrics(ref, x.get("text", ""))
            metrics.append(m)
            exact += int(m["exact"])
            prefix4 += int(m["prefix4"])
            prefix2 += int(m["prefix2"])
        n = len(rs)
        summary["variants"][v] = {
            "n": n,
            "errors": len([x for f in files if get(f, v) for x in [get(f, v)] if x.get("error")]),
            "first_text_p50_ms": percentile(first, 0.5),
            "first_text_p90_ms": percentile(first, 0.9),
            "first_text_missing": len(rs) - len(first),
            "first_text_le_300_rate": round(sum(1 for x in first if x <= 300) / len(rs), 4) if rs else None,
            "first_text_le_500_rate": round(sum(1 for x in first if x <= 500) / len(rs), 4) if rs else None,
            "first_text_le_800_rate": round(sum(1 for x in first if x <= 800) / len(rs), 4) if rs else None,
            "task_start_p50_ms": percentile(task, 0.5),
            "task_start_p90_ms": percentile(task, 0.9),
            "finalize_p50_ms": percentile(finalize, 0.5),
            "finalize_p90_ms": percentile(finalize, 0.9),
            "rtf_wall_p50": round(statistics.median(rtf_wall), 4) if rtf_wall else None,
            "rtf_wall_p90": round(percentile(rtf_wall, 0.9), 4) if rtf_wall else None,
            "rtf_finalize_p50": round(statistics.median(rtf_fin), 4) if rtf_fin else None,
            "audio_ms_mean": round(statistics.mean([x["audio_ms"] for x in rs]), 1),
            "cer_mean": round(statistics.mean([m["cer"] for m in metrics]), 4) if metrics else None,
            "cer_p50": round(percentile([m["cer"] for m in metrics], 0.5), 4) if metrics else None,
            "cer_p90": round(percentile([m["cer"] for m in metrics], 0.9), 4) if metrics else None,
            "char_acc_mean": round(statistics.mean([m["char_acc"] for m in metrics]), 4) if metrics else None,
            "exact_rate": round(exact / len(metrics), 4) if metrics else None,
            "prefix4_rate": round(prefix4 / len(metrics), 4) if metrics else None,
            "prefix2_rate": round(prefix2 / len(metrics), 4) if metrics else None,
            "text_eval_n": len(metrics),
        }

    # 配对差：同一文件，pX - full；用于报告显著性方向
    for v in variants:
        if v == "full":
            continue
        deltas = []
        for f in files:
            a = get(f, v)
            b = get(f, "full")
            if not a or not b or a.get("error") or b.get("error"):
                continue
            if a.get("press_to_first_text_ms") is not None and b.get("press_to_first_text_ms") is not None:
                deltas.append(a["press_to_first_text_ms"] - b["press_to_first_text_ms"])
        if deltas:
            wins = sum(1 for d in deltas if d < -20)
            losses = sum(1 for d in deltas if d > 20)
            summary["variants"][v]["first_text_delta_vs_full_p50_ms"] = percentile(deltas, 0.5)
            summary["variants"][v]["first_text_wins_vs_full"] = wins
            summary["variants"][v]["first_text_losses_vs_full"] = losses

    if out_json:
        out_json.write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
    return summary


async def cmd_run(args) -> int:
    global LEAD_MS, MAX_SENTENCE_SILENCE
    LEAD_MS = args.lead_ms
    MAX_SENTENCE_SILENCE = args.max_sentence_silence
    paths = [Path(p) for p in glob.glob(args.root)]
    corpus = select_corpus(paths, args.limit, args.min_dur, args.max_dur, args.seed, args.include)
    print(f"语料 {len(corpus)} 条，时长 {corpus[0]['dur_s'] if corpus else 0}–{corpus[-1]['dur_s'] if corpus else 0}s")
    for c in corpus:
        print(f"  {c['dur_s']:6.2f}s speech={c['speech_s']:5.2f}s {Path(c['path']).name}")
    if args.mode == "corpus":
        return 0

    key = os.environ.get("DASHSCOPE_API_KEY") or os.environ.get("QWEN_ASR_API_KEY")
    url = os.environ.get("QWEN_ASR_ENDPOINT")
    if not key or not url:
        print("需要 DASHSCOPE_API_KEY（或 QWEN_ASR_API_KEY）和 QWEN_ASR_ENDPOINT", file=sys.stderr)
        return 2

    out = Path(args.out)
    done = {(r.get("file"), r.get("variant")) for r in read_jsonl(out) if not r.get("error")}
    variants = ["full"]
    specs = []
    for token in args.variants.split(","):
        token = token.strip()
        if not token:
            continue
        gated = token.endswith("g")
        p = int(token[:-1] if gated else token)
        specs.append((f"p{p}{'g' if gated else ''}", p, gated))
    variants += [x[0] for x in specs]
    if args.fast_n:
        variants.append("fast")

    for ci, c in enumerate(corpus, 1):
        path = Path(c["path"])
        try:
            s = wav_to_samples(path)
        except Exception as e:
            print(f"[{ci}/{len(corpus)}] 读取失败 {path.name}: {e}", file=sys.stderr)
            continue
        first, last, _ = speech_span(s)
        trimmed = s[first:last]
        scene = array("h", [0]) * (SR * LEAD_PAD_MS // 1000)
        scene.extend(trimmed)
        scene.extend(array("h", [0]) * (SR * TAIL_PAD_MS // 1000))
        key_ms = LEAD_PAD_MS + LEAD_MS
        ref_start = LEAD_PAD_MS
        scene_ms = len(scene) * 1000 // SR

        ref_pcm = scene[ref_start:].tobytes()
        need_full = ("full", str(path.name)) not in done
        if need_full:
            print(f"[{ci}/{len(corpus)}] full {c['dur_s']:.2f}s {path.name}", flush=True)
            r = await run_one(url, key, ref_pcm, "full", None, realtime=True,
                              timeout_s=args.timeout, total_audio_ms=len(ref_pcm) / 2 / SR * 1000)
            append_jsonl(out, {**asdict(r), "file": path.name, "variant": "full", "source": str(path)})
            if r.error:
                print("  ERROR", r.error, flush=True)

        for v, p, gated in specs:
            if (v, str(path.name)) in done:
                continue
            start_ms = max(0, key_ms - p)
            if gated:
                voiced = first_voiced_ms(scene, start_ms, key_ms)
                # 窗口内完全没有语音时，pre-roll 应退化为 0，而不是把整窗静音送上去。
                start_ms = min(max(start_ms, voiced), key_ms) if voiced is not None else key_ms
            clip = scene[start_ms * SR // 1000: scene_ms * SR // 1000]
            prekey_ms = max(0, key_ms - start_ms)
            prekey = clip[: prekey_ms * SR // 1000].tobytes()
            post = clip[prekey_ms * SR // 1000:].tobytes()
            print(f"[{ci}/{len(corpus)}] {v} audio={len(clip)/SR:.2f}s pre={prekey_ms}ms {path.name}", flush=True)
            r = await run_one(url, key, post, v, prekey if prekey else None, realtime=True,
                              timeout_s=args.timeout, total_audio_ms=len(clip) / SR * 1000)
            append_jsonl(out, {**asdict(r), "file": path.name, "variant": v, "source": str(path),
                               "preroll_ms": p, "gated": gated, "clip_ms": [start_ms, scene_ms]})
            if r.error:
                print("  ERROR", r.error, flush=True)

        if args.fast_n and ci <= args.fast_n and ("fast", str(path.name)) not in done:
            print(f"[{ci}/{len(corpus)}] fast {c['dur_s']:.2f}s {path.name}", flush=True)
            r = await run_one(url, key, ref_pcm, "fast", None, realtime=False,
                              timeout_s=args.timeout, total_audio_ms=len(ref_pcm) / 2 / SR * 1000)
            append_jsonl(out, {**asdict(r), "file": path.name, "variant": "fast", "source": str(path),
                               "preroll_ms": 0, "clip_ms": [ref_start, scene_ms]})
            if r.error:
                print("  ERROR", r.error, flush=True)

    summary = summarize(read_jsonl(out), Path(args.summary_json) if args.summary_json else None)
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


async def cmd_summarize(args) -> int:
    global LEAD_MS, MAX_SENTENCE_SILENCE
    LEAD_MS = args.lead_ms
    MAX_SENTENCE_SILENCE = args.max_sentence_silence
    rows = read_jsonl(Path(args.out))
    summary = summarize(rows, Path(args.json) if args.json else None)
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("corpus", "run", "summarize"), default="run")
    ap.add_argument("--root", default="/home/yuewanghai/.local/share/OpenLess/recordings/*.wav")
    ap.add_argument("--limit", type=int, default=60)
    ap.add_argument("--min-dur", type=float, default=1.5)
    ap.add_argument("--lead-ms", type=int, default=200, help="按键落后于语音起点；负值表示先按键再说话")
    ap.add_argument("--max-sentence-silence", type=int, default=400, help="ASR 句末静默阈值，产品当前为 1200")
    ap.add_argument("--variants", default="0,256,512", help="逗号分隔；p512g 表示 512 窗口内按能量门控截掉前导静音")
    ap.add_argument("--max-dur", type=float, default=15.0)
    ap.add_argument("--seed", type=int, default=20261208)
    ap.add_argument("--include", nargs="*", default=[
        "08d2b1d0-6ef7-4420-89ca-007d4d68c43a.wav",
        "e2668b1c-144f-46a2-bf93-ee52726bf4d2.wav",
        "56a38f6d-bc0f-49f9-b668-431e2b9efe79.wav",
        "8386851c-9660-4c3f-9c96-71254a121fa0.wav",
        "1c44a265-15fa-44ae-adfd-c22276e623b9.wav",
        "f29df4d9-bfe5-4b69-aa37-94e66b216b4e.wav",
        "9ec03681-b34c-4f63-900f-0e0278b51b6a.wav",
    ])
    ap.add_argument("--out", default="/tmp/voice_perf.jsonl")
    ap.add_argument("--json", default="")
    ap.add_argument("--summary-json", default="")
    ap.add_argument("--fast-n", type=int, default=0)
    ap.add_argument("--timeout", type=float, default=20.0)
    args = ap.parse_args()
    if args.mode == "summarize":
        return asyncio.run(cmd_summarize(args))
    return asyncio.run(cmd_run(args))


if __name__ == "__main__":
    raise SystemExit(main())
