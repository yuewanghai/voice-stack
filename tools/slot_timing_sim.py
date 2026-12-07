#!/usr/bin/env python3
"""快速重按的槽位池时序模拟（纯时间模型，不改产品代码）。

用途：
  在决定是否把 A/B 两槽扩成 A/B/C 或四槽之前，先用可复现的时间模型比较：
    - 2 / 3 / 4 个 ASR 槽位；
    - 固定 m_spareReadyAfter=250ms、固定 60ms、事件驱动 ready；
    - 无队列（当前单 pending）、单 pending、有限队列。

这不是实测。它只回答“在给定 final/prewarm/按住/间隔分布下，槽位容量和等待策略
是否能把 3-5 段都接住”，不证明真实 broker 一定通过。

默认参数取自当前实现和已有实测：
  release 去抖 60ms（不直接进入本模型，间隔是“松手到下一次按下”）
  prewarm 约 65ms（/tmp/prewarm_probe.py 的实测点）
  final 取 120ms 为基线，另跑 200/300ms 敏感性
  m_spareReadyAfter 250ms（当前代码）

运行：
  python3 tools/slot_timing_sim.py
  python3 tools/slot_timing_sim.py --final 200 --prewarm 65
"""

from __future__ import annotations

import argparse
import statistics
from dataclasses import dataclass, field


@dataclass
class Task:
    idx: int
    press: float
    release: float
    start: float | None = None

    @property
    def latency(self) -> float | None:
        return None if self.start is None else self.start - self.press

    @property
    def queued(self) -> bool:
        return self.start is not None and self.start > self.release + 1e-9


@dataclass
class Slot:
    ready_at: float = 0.0


@dataclass
class Result:
    lost: int = 0
    starts: list[Task] = field(default_factory=list)
    max_queue: int = 0
    max_busy: int = 0


def task_end(task: Task, hold_ms: float, final_ms: float, ready_ms: float) -> float:
    """任务从 start 到槽位再次 ready 的时间。"""
    return task.start + hold_ms + final_ms + ready_ms  # type: ignore[operator]


def simulate(
    *,
    slots_n: int,
    taps: int,
    hold_ms: float,
    gap_ms: float,
    final_ms: float,
    prewarm_ms: float,
    gate_ms: float,
    mode: str = "pending",
    queue_cap: int = 0,
) -> Result:
    """mode:
      drop    — 按下时没有 ready 槽位就立即丢（悲观上界）
      pending — 当前 Controller 的单 pending：松手前槽位没 ready 就丢
      queue   — 有界队列：槽位 ready 后再启动，音频需被缓冲
    """
    slots = [Slot() for _ in range(slots_n)]
    tasks: list[Task] = []
    pending: list[Task] = []
    result = Result()

    # 固定 gate 与真实 prewarm 取较大者；事件驱动时 gate=0。
    ready_ms = max(prewarm_ms, gate_ms)

    def free_slot(now: float) -> Slot | None:
        ready = [s for s in slots if s.ready_at <= now + 1e-9]
        return min(ready, key=lambda s: s.ready_at) if ready else None

    def start(task: Task, now: float, slot: Slot) -> None:
        task.start = max(now, slot.ready_at)
        slot.ready_at = task_end(task, hold_ms, final_ms, ready_ms)
        result.starts.append(task)
        result.max_busy = max(result.max_busy, sum(1 for s in slots if s.ready_at > task.start))

    def advance(now: float, allow_after_release: bool) -> None:
        nonlocal pending
        while pending:
            slot = free_slot(now)
            if slot is None:
                break
            candidate = pending[0]
            if not allow_after_release and slot.ready_at > candidate.release + 1e-9:
                break
            pending.pop(0)
            start(candidate, now, slot)

    next_press = 0.0
    for i in range(taps):
        release = next_press + hold_ms
        task = Task(i, next_press, release)

        # 先处理已经能启动的 pending。
        advance(next_press, allow_after_release=(mode == "queue"))

        slot = free_slot(next_press)
        if slot is not None:
            start(task, next_press, slot)
        elif mode == "drop":
            result.lost += 1
        elif mode == "pending":
            # 单 pending：已有 pending 时，新段直接丢。
            if pending:
                result.lost += 1
            else:
                pending.append(task)
                result.max_queue = max(result.max_queue, 1)
        elif mode == "queue":
            if len(pending) < queue_cap:
                pending.append(task)
                result.max_queue = max(result.max_queue, len(pending))
            else:
                result.lost += 1
        else:
            raise ValueError(f"unknown mode {mode}")

        # 松手时：单 pending 若槽位还没 ready，就会被 discardPrearm。
        if mode == "pending":
            advance(release, allow_after_release=False)
            if pending:
                result.lost += 1
                pending.clear()

        tasks.append(task)
        next_press = release + gap_ms

    # 收尾：队列可以继续等槽位；pending 不能跨过 release，前面已清。
    if mode == "queue":
        now = next_press
        advance(now, allow_after_release=True)
        while pending:
            slot = free_slot(now)
            if slot is None:
                break
            candidate = pending.pop(0)
            start(candidate, now, slot)
            now = candidate.start
        # 理论上 queue 容量足够则 pending 为空；剩余视为丢。
        result.lost += len(pending)

    return result


def summarize(label: str, r: Result, taps: int) -> str:
    lat = [t.latency for t in r.starts if t.latency is not None]
    queued = sum(1 for t in r.starts if t.queued)
    return (
        f"{label:<34} lost={r.lost}/{taps}  started={len(r.starts)}/{taps}  "
        f"queued={queued}  maxQ={r.max_queue}  "
        f"lat_med={statistics.median(lat):.0f}ms  lat_max={max(lat):.0f}ms"
        if lat
        else f"{label:<34} lost={r.lost}/{taps}  started=0/{taps}  maxQ={r.max_queue}"
    )


def run_matrix(
    taps: int, hold_ms: float, gap_ms: float, final_ms: float, prewarm_ms: float
) -> None:
    print(
        f"\n=== taps={taps} hold={hold_ms:.0f}ms gap={gap_ms:.0f}ms "
        f"final={final_ms:.0f}ms prewarm={prewarm_ms:.0f}ms ==="
    )
    cases = [
        ("2槽 + 固定250 + 单pending", 2, 250, "pending", 0),
        ("2槽 + 固定250 + 队列3", 2, 250, "queue", 3),
        ("2槽 + 事件ready + 队列3", 2, 0, "queue", 3),
        ("3槽 + 固定250 + 单pending", 3, 250, "pending", 0),
        ("3槽 + 固定250 + 队列3", 3, 250, "queue", 3),
        ("3槽 + 事件ready + 单pending", 3, 0, "pending", 0),
        ("3槽 + 事件ready + 队列3", 3, 0, "queue", 3),
        ("4槽 + 事件ready + 单pending", 4, 0, "pending", 0),
        ("3槽 + 固定60 + 单pending", 3, 60, "pending", 0),
    ]
    for label, n, gate, mode, cap in cases:
        r = simulate(
            slots_n=n,
            taps=taps,
            hold_ms=hold_ms,
            gap_ms=gap_ms,
            final_ms=final_ms,
            prewarm_ms=prewarm_ms,
            gate_ms=gate,
            mode=mode,
            queue_cap=cap,
        )
        print(summarize(label, r, taps))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--taps", type=int, default=5)
    ap.add_argument("--hold", type=float, default=150.0)
    ap.add_argument("--gap", type=float, default=None, help="只跑一个间隔")
    ap.add_argument("--final", type=float, default=120.0)
    ap.add_argument("--prewarm", type=float, default=65.0)
    args = ap.parse_args()

    gaps = [args.gap] if args.gap is not None else [60, 100, 120, 150, 180, 250]
    for gap in gaps:
        run_matrix(args.taps, args.hold, gap, args.final, args.prewarm)

    print("\n=== final 敏感性：gap=180ms, 5 taps, hold=150ms ===")
    for final in [120, 200, 300, 500]:
        print(f"\n-- final={final}ms --")
        for n, gate, mode, cap in [
            (2, 250, "pending", 0),
            (3, 250, "pending", 0),
            (3, 0, "pending", 0),
            (3, 0, "queue", 3),
            (4, 0, "pending", 0),
        ]:
            r = simulate(
                slots_n=n,
                taps=5,
                hold_ms=150,
                gap_ms=180,
                final_ms=final,
                prewarm_ms=65,
                gate_ms=gate,
                mode=mode,
                queue_cap=cap,
            )
            label = f"{n}槽 gate={gate} {mode}"
            print(summarize(label, r, 5))


if __name__ == "__main__":
    main()
