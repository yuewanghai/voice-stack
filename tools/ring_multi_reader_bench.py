#!/usr/bin/env python3
"""环形缓冲单读/多读的离线成本代理基准。

目的不是替代 Rust capture 的微基准，而是先回答三个产品问题：
  1. 常开流 + ring 持续写入，本身有多少 CPU/内存开销；
  2. 两个 cursor 共享同一块 ring，是否会因为最慢 cursor 拖住写指针；
  3. 每个 consumer 独立队列（fan-out）需要多少额外拷贝和内存。

实现是 Python 的字节级模拟，数字只能看相对关系和数量级；真实 Rust
capture 的绝对值应以 cargo bench / perf 为准。

用法：
  python3 tools/ring_multi_reader_bench.py --seconds 120 --ring-ms 8192
  python3 tools/ring_multi_reader_bench.py --seconds 120 --json-out /tmp/ring.json
"""
from __future__ import annotations

import argparse
import json
import time
import tracemalloc
from array import array
from collections import deque
from dataclasses import asdict, dataclass


SAMPLE_RATE = 16000
FRAME_MS = 10
FRAME_SAMPLES = SAMPLE_RATE * FRAME_MS // 1000
BYTES_PER_SAMPLE = 2


@dataclass
class Row:
    mode: str
    audio_seconds: float
    wall_ms: float
    frames: int
    ring_bytes: int
    bytes_written: int
    bytes_read: int
    bytes_copied: int
    peak_python_bytes: int
    us_per_audio_second: float
    drop_frames: int


def make_frame(i: int) -> bytes:
    # 近似语音的低幅噪声，避免全零被后续 VAD 特判；这里只关心拷贝成本。
    a = array("h", ((i * 37 + j * 11) % 2000 - 1000 for j in range(FRAME_SAMPLES)))
    return a.tobytes()


def run_mode(mode: str, seconds: float, ring_ms: int) -> Row:
    frames = int(seconds * 1000 / FRAME_MS)
    ring_frames = max(1, ring_ms // FRAME_MS)
    ring = deque(maxlen=ring_frames)
    # 两个 consumer 的独立队列，容量取 256 ms；用于 fan-out 对照。
    q_a = deque(maxlen=256 // FRAME_MS)
    q_b = deque(maxlen=256 // FRAME_MS)

    tracemalloc.start()
    t0 = time.perf_counter()
    written = read_a = read_b = copied = 0
    drop = 0

    for i in range(frames):
        frame = make_frame(i)
        ring.append(frame)
        written += len(frame)

        if mode == "baseline":
            continue

        if mode == "single":
            if ring:
                frame = ring.popleft()
                read_a += len(frame)
        elif mode == "dual_shared":
            # 两个 cursor 读同一块 ring 的同一帧：数据只存一份，但每个
            # consumer 都要做一次 peek/copy；commit 只推进一次。
            if ring:
                frame = ring[0]
                read_a += len(frame)
                read_b += len(frame)
                ring.popleft()
        elif mode == "dual_queues":
            # 生产者把同一帧复制到两个独立队列，消费者各取各的。
            q_a.append(frame)
            q_b.append(frame)
            copied += len(frame) * 2
            if q_a:
                read_a += len(q_a.popleft())
            if q_b:
                read_b += len(q_b.popleft())
        else:
            raise ValueError(mode)

    wall_ms = (time.perf_counter() - t0) * 1000
    current, peak = tracemalloc.get_traced_memory()
    tracemalloc.stop()

    return Row(
        mode=mode,
        audio_seconds=seconds,
        wall_ms=round(wall_ms, 2),
        frames=frames,
        ring_bytes=ring_frames * FRAME_SAMPLES * BYTES_PER_SAMPLE,
        bytes_written=written,
        bytes_read=read_a + read_b,
        bytes_copied=copied,
        peak_python_bytes=peak,
        us_per_audio_second=round(wall_ms * 1000 / seconds, 1),
        drop_frames=drop,
    )


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--seconds", type=float, default=120.0)
    p.add_argument("--ring-ms", type=int, default=8192)
    p.add_argument("--json-out", default="")
    args = p.parse_args()

    rows = [
        run_mode("baseline", args.seconds, args.ring_ms),
        run_mode("single", args.seconds, args.ring_ms),
        run_mode("dual_shared", args.seconds, args.ring_ms),
        run_mode("dual_queues", args.seconds, args.ring_ms),
    ]
    payload = {
        "note": "Python byte-level proxy; relative only, not Rust capture absolute cost",
        "ring_ms": args.ring_ms,
        "frame_ms": FRAME_MS,
        "rows": [asdict(r) for r in rows],
    }
    for r in rows:
        print(json.dumps(asdict(r), ensure_ascii=False))
    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as f:
            json.dump(payload, f, ensure_ascii=False, indent=2)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
