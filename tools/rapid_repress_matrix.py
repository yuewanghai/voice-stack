#!/usr/bin/env python3
"""快速重按的三方案对照：normal / split / bridge。

对每条录音模拟同一次快速重按：
  release = key + 2000 ms
  press   = release + 60 ms

normal: 旧 tail=256，新 pre=256
split:  旧 tail=0，  新 pre=0
bridge: 旧 tail=0，  新 pre=press-release（60 ms）

旧会话上下文固定取 release 前 5000 ms；三者共用同一次 full 转写作为参考。
只做离线验证，不改生产代码。
"""
from __future__ import annotations

import argparse
import asyncio
import difflib
import json
import os
import sys
import tempfile
from dataclasses import asdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from pre_roll_study import (  # noqa: E402
    SAMPLE_RATE,
    find_speech_span,
    make_scene,
    normalize_text,
    pcm_from_wav,
    slice_ms,
    text_metrics,
    transcribe,
)

CONFIGS = {
    "normal": {"tail_ms": 256, "pre_ms": 256},
    "split": {"tail_ms": 0, "pre_ms": 0},
    "bridge": {"tail_ms": 0, "pre_ms": None},
}


def edit_metrics(ref: str, hyp: str) -> dict:
    ref_n, hyp_n = normalize_text(ref), normalize_text(hyp)
    matcher = difflib.SequenceMatcher(None, ref_n, hyp_n)
    matched = sum(b.size for b in matcher.get_matching_blocks())
    err = len(ref_n) + len(hyp_n) - 2 * matched
    return {
        "norm_err": round(err / max(1, len(ref_n), len(hyp_n)), 4),
        "coverage": round(matched / max(1, len(ref_n)), 4),
        "ref_chars": len(ref_n),
        "hyp_chars": len(hyp_n),
    }


def seam_overlap(old: str, new: str) -> dict:
    old_n, new_n = normalize_text(old), normalize_text(new)
    longest = 0
    for k in range(1, min(len(old_n), len(new_n)) + 1):
        if old_n[-k:] == new_n[:k]:
            longest = k
    matcher = difflib.SequenceMatcher(None, old_n, new_n)
    common = sum(b.size for b in matcher.get_matching_blocks())
    return {
        "suffix_prefix_chars": longest,
        "common_chars": common,
        "common_ratio_of_new": round(common / max(1, len(new_n)), 4),
    }


async def limited(sem, *args):
    async with sem:
        return await transcribe(*args)


async def eval_file(path: Path, url: str, key: str, sem) -> dict:
    with tempfile.TemporaryDirectory(prefix="rapid-repress-") as td:
        samples = pcm_from_wav(path, Path(td) / "src.raw")
        first, last = find_speech_span(samples)
        trimmed = samples[first:last]
        speech_ms = len(trimmed) * 1000 // SAMPLE_RATE
        if speech_ms < 400:
            return {"wav": str(path), "skipped": f"speech too short: {speech_ms} ms"}
        scene, key_ms = make_scene(trimmed, 1000, 100)
        full = await limited(sem, url, key, scene.tobytes(), "full")
        if full.error or not full.text.strip():
            return {"wav": str(path), "skipped": f"full ASR failed/empty: {full.error or ''}"}

        release = key_ms + 2000
        press = release + 60
        old_start = max(0, release - 5000)
        rows = {}
        for name, cfg in CONFIGS.items():
            tail = cfg["tail_ms"]
            pre = press - release if cfg["pre_ms"] is None else cfg["pre_ms"]
            old_clip = slice_ms(scene, old_start, release + tail)
            new_clip = slice_ms(scene, press - pre, len(scene) * 1000 // SAMPLE_RATE)
            old, new = await asyncio.gather(
                limited(sem, url, key, old_clip.tobytes(), f"{name}-old"),
                limited(sem, url, key, new_clip.tobytes(), f"{name}-new"),
            )
            concat = old.text + new.text
            rows[name] = {
                "tail_ms": tail,
                "pre_ms": pre,
                "old_text": old.text,
                "new_text": new.text,
                "old_ms": [old_start, release + tail],
                "new_ms": [press - pre, len(scene) * 1000 // SAMPLE_RATE],
                "edit": edit_metrics(full.text, concat),
                "seam": seam_overlap(old.text, new.text),
                "old_error": old.error,
                "new_error": new.error,
            }
        return {
            "wav": str(path),
            "speech_ms": speech_ms,
            "key_ms": key_ms,
            "reference": full.text,
            "rows": rows,
        }


async def run(args) -> int:
    key = os.environ.get("DASHSCOPE_API_KEY") or os.environ.get("QWEN_ASR_API_KEY")
    url = os.environ.get("QWEN_ASR_ENDPOINT")
    if not key or not url:
        print("需要 DASHSCOPE_API_KEY 和 QWEN_ASR_ENDPOINT", file=sys.stderr)
        return 2
    sem = asyncio.Semaphore(args.concurrency)
    files = [Path(p).expanduser() for p in args.wavs]
    results = await asyncio.gather(*(eval_file(p, url, key, sem) for p in files))

    ok = [r for r in results if "rows" in r]
    summary = {}
    for name in CONFIGS:
        vals = [r["rows"][name]["edit"] for r in ok if name in r["rows"]]
        if not vals:
            continue
        normal_errs = [r["rows"]["normal"]["edit"]["norm_err"] for r in ok if "normal" in r["rows"] and name in r["rows"]]
        errs = [v["norm_err"] for v in vals]
        summary[name] = {
            "n": len(vals),
            "mean_norm_err": round(sum(errs) / len(errs), 4),
            "mean_coverage": round(sum(v["coverage"] for v in vals) / len(vals), 4),
            "wins_vs_normal": sum(1 for a, b in zip(errs, normal_errs) if a < b - 0.005),
            "losses_vs_normal": sum(1 for a, b in zip(errs, normal_errs) if a > b + 0.005),
            "ties_vs_normal": sum(1 for a, b in zip(errs, normal_errs) if abs(a - b) <= 0.005),
            "mean_seam_chars": round(
                sum(r["rows"][name]["seam"]["suffix_prefix_chars"] for r in ok if name in r["rows"]) / len(vals), 3
            ),
        }

    payload = {"summary": summary, "results": results}
    Path(args.json_out).write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    for r in ok:
        print(f"\n{r['wav']}  ref={r['reference']}")
        for name in CONFIGS:
            row = r["rows"][name]
            print(f"  {name:6s} err={row['edit']['norm_err']:.3f} cov={row['edit']['coverage']:.3f} "
                  f"seam={row['seam']['suffix_prefix_chars']}  {row['old_text']} | {row['new_text']}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--wavs", nargs="+", required=True)
    parser.add_argument("--json-out", default="/tmp/rapid_repress_matrix.json")
    parser.add_argument("--concurrency", type=int, default=6)
    return asyncio.run(run(parser.parse_args()))


if __name__ == "__main__":
    raise SystemExit(main())
