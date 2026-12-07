#!/usr/bin/env python3
"""宿主视角端到端首字延迟（3.0.6 T3h）。

和 T3 的 FTL 不是一回事：T3 的 FTL 是 `TaskStarted → 首个 partial`，把建链与
`task-started` 往返都排除在外了；宿主要关心的是"用户开口 → 屏幕上出现第一个字"，
它包含：建链/握手（冷启动时）、run-task 往返、上行聚合、云端首帧、回调落到宿主线程。

模拟宿主：按 10 ms 一块（320 B @16 kHz）用真实时钟喂 `feed_pcm_frame`，这正是声卡
回调的节奏；同时记录每次 feed 的耗时，看宿主回调预算（10 ms）还剩多少。

用法：python3 tools/host_e2e_latency.py --rounds 3 [--prewarm]
输出每个用例一行 JSON + 汇总 p50/p90。
"""
import argparse
import importlib.util
import json
import statistics
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("acc", HERE / "accept_3_0_6.py")
acc = importlib.util.module_from_spec(spec)
sys.modules["acc"] = acc
spec.loader.exec_module(acc)


def run_once(lib, key, raw_path, seconds, frame_ms=128, prewarm=False):
    s = acc.new_session(lib, key, acc.os.environ.get("QWEN_ASR_ENDPOINT", acc.DEFAULT_ENDPOINT),
                        audio_frame_ms=frame_ms, intermediate_result_enabled=True,
                        prewarm_connection=prewarm)
    data = Path(raw_path).read_bytes()
    # 3.0.6 的 feed_pcm_frame 只收整帧（audio_frame_ms × 32 B），不接受零散文火片；
    # 所以模拟宿主按整帧节奏喂（真实宿主同样先聚帧再调）。
    block = frame_ms * 32  # 16 kHz s16le：1 ms = 32 B
    block_ms = frame_ms
    n = int(seconds * 1000 / block_ms)
    rejected = 0
    s.start()
    t_start = time.perf_counter()
    t_first_feed = None
    per_feed = []
    t_next = t_start
    for i in range(n):
        off = i * block
        chunk = data[off:off + block]
        if len(chunk) < block:
            break
        if t_first_feed is None:
            t_first_feed = time.perf_counter()
        t = time.perf_counter()
        if s.feed(chunk) != 0:
            rejected += 1
        per_feed.append((time.perf_counter() - t) * 1000.0)
        t_next += block_ms / 1000.0
        delay = t_next - time.perf_counter()
        if delay > 0:
            time.sleep(delay)
    s.finish()
    ended = s.wait_end(20)
    tl = s.timeline()
    ev_started = next((e for e in tl if e["type"] == 0), None)
    first_text = next((e for e in tl if e["type"] == 6 and e["text_len"] > 0), None)
    first_any = next((e for e in tl if e["type"] in (5, 6)), None)
    res = {
        "seconds": seconds,
        "rejected": rejected,
        "frame_ms": frame_ms,
        "prewarm": prewarm,
        "ended": ended,
        "task_started_ms": round((ev_started["t"] - t_start) * 1000, 1) if ev_started else None,
        "first_partial_ms": round((first_any["t"] - t_start) * 1000, 1) if first_any else None,
        "first_text_ms": round((first_text["t"] - t_first_feed) * 1000, 1) if first_text else None,
        "feed_ms_p50": round(statistics.median(per_feed), 3),
        "feed_ms_p99": round(sorted(per_feed)[int(len(per_feed) * 0.99) - 1], 3),
        "feed_ms_max": round(max(per_feed), 3),
        "stats": s.stats(),
    }
    s.close()
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lib", default="target/release/libqwen_asr.so.3")
    ap.add_argument("--raw", default=acc.RAW_16K)
    ap.add_argument("--seconds", type=float, default=8.0)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--prewarm", action="store_true")
    args = ap.parse_args()
    key = acc.os.environ.get("QWEN_ASR_API_KEY") or ""
    if not key:
        sys.exit("需要 QWEN_ASR_API_KEY")
    lib = acc.Lib(args.lib)
    rows = [run_once(lib, key, args.raw, args.seconds, prewarm=args.prewarm)
            for _ in range(args.rounds)]
    for r in rows:
        print(json.dumps(r, ensure_ascii=False))
    lat = [r["first_text_ms"] for r in rows if r["first_text_ms"]]
    if lat:
        srt = sorted(lat)
        print(json.dumps({"mode": "prewarm" if args.prewarm else "cold",
                          "n": len(lat), "p50": srt[len(srt) // 2],
                          "p90": srt[max(0, int(len(srt) * 0.9) - 1)],
                          "min": srt[0], "max": srt[-1]}, ensure_ascii=False))


if __name__ == "__main__":
    main()
