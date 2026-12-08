#!/usr/bin/env python3
"""控制面 / GUI 线程耦合的时间模型（纯模拟，不是实测）。

问题：按键事件、ASR 快照消费和 QML 渲染目前共享 GUI 线程。UI 掉帧时，
press -> begin/capture/dispatch 会被排在一个 16.7 ms 帧后面；Phase 2 想把
broker/状态机/后端调用迁到独立控制线程。这个脚本用可复现的帧预算和事件
队列估算收益，先回答“值不值得迁”，不证明真实代码一定通过。

模型参数尽量取已有实测和当前实现：
  - broker -> controller 中位 1 ms（tools/repress_probe.py，8 次）
  - 60 Hz 帧 16.7 ms；常规渲染 6 ms，2% 长帧 28 ms
  - 真实 ASR partial 100/s 为标称，200/s 为压力；GUI 每帧消费一次
  - Phase 1 已把 JSON 解析移到 ASR 回调线程，GUI 只应用最新值

运行：
  python3 tools/ui_coupling_sim.py
  python3 tools/ui_coupling_sim.py --partial-rate 200 --jank-rate 0.05
"""

from __future__ import annotations

import argparse
import bisect
import json
import random
import statistics
from dataclasses import dataclass


def pct(values: list[float], p: float) -> float:
    if not values:
        return float("nan")
    values = sorted(values)
    idx = min(len(values) - 1, max(0, int(round((len(values) - 1) * p))))
    return values[idx]


def frame_busy_intervals(
    duration_s: float,
    frame_ms: float,
    render_ms: float,
    jitter_ms: float,
    jank_rate: float,
    jank_ms: float,
    rng: random.Random,
) -> tuple[list[float], list[float]]:
    starts: list[float] = []
    ends: list[float] = []
    t = 0.0
    while t < duration_s * 1000.0:
        cost = render_ms + rng.uniform(0.0, jitter_ms)
        if rng.random() < jank_rate:
            cost = jank_ms
        # 帧内渲染不能被下一个 vsync 打断；超长帧顺延。
        starts.append(t)
        ends.append(t + cost)
        t += frame_ms
    return starts, ends


@dataclass
class Event:
    arrival: float
    duration: float
    kind: str


def process_gui(
    events: list[Event],
    starts: list[float],
    ends: list[float],
    *,
    coalesce_partials: bool,
    duration_s: float,
    frame_ms: float,
) -> list[float]:
    """返回每个 press 的处理完成时刻。

    简化：GUI 一次处理一个事件；若事件落在渲染忙区间，推到帧结束。
    partial 事件在 coalesce_partials=True 时每个帧最多保留一个最新值。
    """
    press_done: list[float] = []
    gui_free = 0.0
    pending_partial: Event | None = None
    frame_idx = 0
    events = sorted(events, key=lambda e: e.arrival)

    def busy_until(t: float) -> float:
        nonlocal frame_idx
        # 找到 t 所在或之后的第一个渲染忙区间；帧边界前的空档不阻塞。
        i = bisect.bisect_right(ends, t)  # ends[i-1] <= t
        if i < len(starts) and starts[i] <= t < ends[i]:
            return ends[i]
        if i < len(starts) and t < starts[i]:
            return t
        return t

    for ev in events:
        start = max(ev.arrival, gui_free)
        start = max(start, busy_until(start))
        done = start + ev.duration
        gui_free = done
        if ev.kind == "press":
            press_done.append(done)

    return press_done


def simulate(
    *,
    seed: int,
    duration_s: float,
    press_rate: float,
    partial_rate: float,
    frame_ms: float,
    render_ms: float,
    jitter_ms: float,
    jank_rate: float,
    jank_ms: float,
    control_ms: float,
    parse_ms: float,
    apply_ms: float,
) -> dict:
    rng = random.Random(seed)
    starts, ends = frame_busy_intervals(
        duration_s, frame_ms, render_ms, jitter_ms, jank_rate, jank_ms, rng
    )

    presses = []
    t = 0.0
    while t < duration_s * 1000.0:
        t += rng.expovariate(press_rate / 1000.0)
        if t < duration_s * 1000.0:
            presses.append(t)

    # 基线：每个 partial 都进 GUI 队列，解析 + 应用都在 GUI。
    base_events = [Event(p, parse_ms + apply_ms, "partial") for p in
                   [i * (1000.0 / partial_rate) for i in range(int(duration_s * partial_rate))]]
    base_events += [Event(p, control_ms, "press") for p in presses]

    # Phase 1：解析在 ASR 线程；partial 合并为每帧最多一个最新值，GUI 只应用。
    phase1_events = []
    last_frame = -1.0
    for p in [i * (1000.0 / partial_rate) for i in range(int(duration_s * partial_rate))]:
        # 只有跨过帧边界才需要给 GUI 一帧；同一帧内后来的 partial 覆盖前面的。
        frame_idx = int(p // frame_ms)
        if frame_idx != last_frame:
            phase1_events.append(Event(p, apply_ms, "partial"))
            last_frame = frame_idx
    phase1_events += [Event(p, control_ms, "press") for p in presses]

    base_press_done = process_gui(
        base_events, starts, ends, coalesce_partials=False,
        duration_s=duration_s, frame_ms=frame_ms
    )
    # 基线 press 的完成时刻减去 arrival，得到按键 -> 开始采集/发 start 的等待。
    base_start = [d - p for d, p in zip(base_press_done, presses)]

    p1_press_done = process_gui(
        phase1_events, starts, ends, coalesce_partials=True,
        duration_s=duration_s, frame_ms=frame_ms
    )
    p1_start = [d - p for d, p in zip(p1_press_done, presses)]

    # Phase 2：控制线程不受 GUI 帧影响；press 到达后 control_ms 即开始。
    p2_start = [control_ms for _ in presses]

    # 上屏时刻：控制/快照完成后，等下一个 vsync 帧 + 渲染。
    def to_visible(start_latencies: list[float]) -> list[float]:
        out = []
        for p, lat in zip(presses, start_latencies):
            t = p + lat
            idx = bisect.bisect_right(ends, t)
            frame_end = ends[idx] if idx < len(ends) else t
            out.append(frame_end - p)
        return out

    base_visible = to_visible(base_start)
    p1_visible = to_visible(p1_start)
    p2_visible = to_visible(p2_start)

    def summary(values: list[float]) -> dict:
        return {
            "p50": round(pct(values, 0.50), 1),
            "p90": round(pct(values, 0.90), 1),
            "p99": round(pct(values, 0.99), 1),
            "max": round(max(values), 1) if values else None,
            "mean": round(statistics.fmean(values), 1) if values else None,
        }

    return {
        "params": {
            "seed": seed,
            "duration_s": duration_s,
            "presses": len(presses),
            "press_rate_per_s": press_rate,
            "partial_rate_per_s": partial_rate,
            "frame_ms": frame_ms,
            "render_ms": render_ms,
            "jank_rate": jank_rate,
            "jank_ms": jank_ms,
            "control_ms": control_ms,
            "parse_ms": parse_ms,
            "apply_ms": apply_ms,
        },
        "press_to_start_ms": {
            "shared_gui": summary(base_start),
            "phase1_coalesced": summary(p1_start),
            "phase2_control_thread": summary(p2_start),
        },
        "press_to_visible_ms": {
            "shared_gui": summary(base_visible),
            "phase1_coalesced": summary(p1_visible),
            "phase2_control_thread": summary(p2_visible),
        },
    }


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--seed", type=int, default=20261208)
    parser.add_argument("--duration-s", type=float, default=600.0)
    parser.add_argument("--press-rate", type=float, default=0.2)
    parser.add_argument("--partial-rate", type=float, default=100.0)
    parser.add_argument("--frame-ms", type=float, default=16.7)
    parser.add_argument("--render-ms", type=float, default=6.0)
    parser.add_argument("--jitter-ms", type=float, default=4.0)
    parser.add_argument("--jank-rate", type=float, default=0.02)
    parser.add_argument("--jank-ms", type=float, default=28.0)
    parser.add_argument("--control-ms", type=float, default=1.0)
    parser.add_argument("--parse-ms", type=float, default=0.12)
    parser.add_argument("--apply-ms", type=float, default=0.08)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()

    result = simulate(
        seed=args.seed,
        duration_s=args.duration_s,
        press_rate=args.press_rate,
        partial_rate=args.partial_rate,
        frame_ms=args.frame_ms,
        render_ms=args.render_ms,
        jitter_ms=args.jitter_ms,
        jank_rate=args.jank_rate,
        jank_ms=args.jank_ms,
        control_ms=args.control_ms,
        parse_ms=args.parse_ms,
        apply_ms=args.apply_ms,
    )

    if args.json:
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return

    print("控制面 / GUI 耦合模拟（不是实测）")
    print(f"presses={result['params']['presses']}  "
          f"partial={args.partial_rate}/s  jank={args.jank_rate:.0%}@{args.jank_ms:.0f}ms")
    print()
    print("按键 -> begin/capture/dispatch 等待（ms）")
    print(f"{'model':<24} {'P50':>6} {'P90':>6} {'P99':>6} {'max':>6}")
    for name, s in result["press_to_start_ms"].items():
        print(f"{name:<24} {s['p50']:>6.1f} {s['p90']:>6.1f} {s['p99']:>6.1f} {s['max']:>6.1f}")
    print()
    print("按键 -> 首字可见（ms）")
    print(f"{'model':<24} {'P50':>6} {'P90':>6} {'P99':>6} {'max':>6}")
    for name, s in result["press_to_visible_ms"].items():
        print(f"{name:<24} {s['p50']:>6.1f} {s['p90']:>6.1f} {s['p99']:>6.1f} {s['max']:>6.1f}")
    print()
    base = result["press_to_start_ms"]["shared_gui"]
    p2 = result["press_to_start_ms"]["phase2_control_thread"]
    print(f"Phase 2 对控制段的最大收益：P50 {base['p50'] - p2['p50']:.1f} ms，"
          f"P99 {base['p99'] - p2['p99']:.1f} ms，max {base['max'] - p2['max']:.1f} ms")
    print("注意：这只改变按键后的本地控制等待，不包含云端 ASR 的首字时间。")


if __name__ == "__main__":
    main()
