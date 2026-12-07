#!/usr/bin/env python3
"""快速“松开再按”探针。

通过 Fcitx5 broker 协议驱动 voice-ui，并读取 voice-ui 的状态日志，测量：
  release -> Finalizing
  second press -> 下一次 Recording
以及第二次按下是否被丢弃、是否触发了预开采集（prearm）。

用法：
  python3 tools/repress_probe.py --gap-ms 250 --runs 3
  python3 tools/repress_probe.py --gap-ms 250 --no-prearm
  python3 tools/repress_probe.py --real --gap-ms 250   # 需要凭据和麦克风

注意：这是单 WebSocket/单 ASR 任务路径的实测。当前没有双 WebSocket 实现；
脚本不做伪双路对比，避免把模型数字当成实测。
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

STATE_RE = re.compile(r"voice-ui: state\s+(\w+)\s+(\d+)")
EVT_RE = re.compile(r"voice-ui: evt\s+(\w+)\s+(\d+)")

def evt_times(log: str, name: str) -> list[int]:
    return [int(m.group(2)) for m in EVT_RE.finditer(log) if m.group(1) == name]


def iso_now() -> str:
    return dt.datetime.now(dt.timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def make_ticket() -> dict:
    now = dt.datetime.now(dt.timezone.utc)
    return {
        "ticket_id": f"probe-{int(now.timestamp() * 1000)}",
        "app_id": "probe-target",
        "focus_epoch": 1,
        "sensitive": False,
        "created_at": now.isoformat(timespec="milliseconds").replace("+00:00", "Z"),
        "expires_at": (now + dt.timedelta(minutes=5)).isoformat(timespec="milliseconds").replace("+00:00", "Z"),
    }


class UiProbe:
    def __init__(self, cmd: list[str], log_path: Path, socket_path: Path, env: dict[str, str]):
        self.log_path = log_path
        self.socket_path = socket_path
        self.log_file = open(log_path, "w", encoding="utf-8", buffering=1)
        self.proc = subprocess.Popen(cmd, stdout=self.log_file, stderr=subprocess.STDOUT, env=env)
        self.sock: socket.socket | None = None
        self.buf = b""

    def wait_ready(self, timeout_s: float = 5.0) -> None:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"voice-ui exited early rc={self.proc.returncode}: {self.log_path}")
            if self.socket_path.exists():
                try:
                    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    s.settimeout(0.2)
                    s.connect(str(self.socket_path))
                    self.sock = s
                    return
                except OSError:
                    pass
            time.sleep(0.05)
        raise TimeoutError(f"socket not ready: {self.socket_path}")

    def send(self, obj: dict) -> None:
        assert self.sock is not None
        self.sock.sendall((json.dumps(obj, ensure_ascii=False) + "\n").encode())

    def recv_messages(self, timeout_s: float = 0.1) -> list[dict]:
        assert self.sock is not None
        self.sock.settimeout(timeout_s)
        try:
            chunk = self.sock.recv(4096)
        except (socket.timeout, BlockingIOError):
            return []
        if not chunk:
            return []
        self.buf += chunk
        out = []
        while b"\n" in self.buf:
            line, self.buf = self.buf.split(b"\n", 1)
            if line.strip():
                out.append(json.loads(line))
        return out

    def hello(self) -> None:
        self.send({"type": "hello", "protocol": 1})
        deadline = time.monotonic() + 2.0
        while time.monotonic() < deadline:
            for msg in self.recv_messages(0.2):
                if msg.get("type") == "hello_ack":
                    return
        raise TimeoutError("hello_ack not received")

    def ack_commits(self) -> None:
        for msg in self.recv_messages(0.0):
            if msg.get("type") == "commit":
                self.send({
                    "type": "commit_result",
                    "request_id": msg.get("request_id", ""),
                    "outcome": "inserted",
                    "detail": "probe",
                })

    def state_events(self) -> list[tuple[str, int]]:
        text = self.log_path.read_text(encoding="utf-8", errors="replace")
        return [(m.group(1), int(m.group(2))) for m in STATE_RE.finditer(text)]

    def wait_state(self, name: str, after_ms: int = 0, timeout_s: float = 8.0) -> int:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            self.ack_commits()
            for state, ts in self.state_events():
                if state == name and ts >= after_ms:
                    return ts
            time.sleep(0.03)
        raise TimeoutError(f"state {name} not reached after {after_ms}")

    def close(self) -> None:
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.log_file.close()


def run_once(ui_cmd: list[str], env: dict[str, str], gap_ms: int, hold_ms: int, settle_ms: int) -> dict:
    tmp = Path(tempfile.mkdtemp(prefix="voice-repress-"))
    socket_path = tmp / "ui.sock"
    log_path = tmp / "ui.log"
    env = dict(env)
    env["VOICE_STACK_UI_SOCKET"] = str(socket_path)
    probe = UiProbe(ui_cmd, log_path, socket_path, env)
    ticket = make_ticket()
    try:
        probe.wait_ready()
        probe.hello()

        t_press1 = int(time.time() * 1000)
        probe.send({"type": "press", "ticket": ticket})
        t_recording1 = probe.wait_state("Recording", t_press1)
        time.sleep(hold_ms / 1000.0)

        t_release = int(time.time() * 1000)
        probe.send({"type": "release"})
        t_finalizing = probe.wait_state("Finalizing", t_release, timeout_s=2.0)

        time.sleep(gap_ms / 1000.0)
        t_press2 = int(time.time() * 1000)
        probe.send({"type": "press", "ticket": make_ticket()})

        # 第二次按下必须产生一次新的 Recording；若旧代码在 Finalizing 直接丢弃，
        # 这里会超时，lost=True。
        lost = False
        try:
            t_recording2 = probe.wait_state("Recording", t_press2, timeout_s=10.0)
        except TimeoutError:
            lost = True
            t_recording2 = 0

        time.sleep(settle_ms / 1000.0)
        t_release2 = int(time.time() * 1000)
        probe.send({"type": "release"})
        try:
            t_idle = probe.wait_state("Idle", t_release2, timeout_s=8.0)
        except TimeoutError:
            t_idle = 0

        events = probe.state_events()
        log_text = log_path.read_text(encoding="utf-8", errors="replace")

        def first_evt(name: str, since: int) -> int:
            vals = [t for t in evt_times(log_text, name) if t >= since]
            return vals[0] if vals else 0

        def first_state(name: str, since: int) -> int:
            vals = [t for n, t in events if n == name and t >= since]
            return vals[0] if vals else 0

        # 只取第二次按下之后的链路事件，避免混入第一次会话。
        e_press2 = first_evt("press", t_press2)
        e_prearm_call = first_evt("prearm_call", t_press2)
        e_capture_prearm = first_evt("capture_prearm_return", t_press2)
        e_start = first_evt("start_session", t_press2)
        e_dispatch = first_evt("asr_dispatch_start", t_press2)
        e_dispatch_ret = first_evt("asr_dispatch_return", t_press2)
        e_streaming = first_evt("first_streaming", t_press2)
        e_partial = first_evt("first_partial", t_press2)
        old_idle = first_state("Idle", t_release)
        if not lost and t_recording2 and old_idle > t_recording2:
            old_idle = 0

        def delta(a: int, b: int):
            return (a - b) if a and b else None

        return {
            "gap_ms": gap_ms,
            "press1_to_recording_ms": t_recording1 - t_press1,
            "release_to_finalizing_ms": t_finalizing - t_release,
            "finalizing_to_press2_ms": t_press2 - t_finalizing,
            "press2_to_recording_ms": (t_recording2 - t_press2) if not lost else None,
            "release_to_recording2_ms": (t_recording2 - t_release) if not lost else None,
            "lost": lost,
            "prearm": bool(e_prearm_call and e_capture_prearm),
            "press2_to_idle_ms": (t_idle - t_press2) if t_idle else None,
            # 分段：按下 -> 预开采集 -> 旧 final 回 Idle -> start_session -> dispatch -> 首帧 streaming
            "broker_to_controller_press_ms": delta(e_press2, t_press2),
            "press2_to_prearm_call_ms": delta(e_prearm_call, e_press2),
            "prearm_capture_begin_ms": delta(e_capture_prearm, e_prearm_call),
            "press2_to_old_idle_ms": delta(old_idle, e_press2) if old_idle >= e_press2 else None,
            "old_final_wait_ms": delta(old_idle, e_press2) if old_idle >= e_press2 else 0,
            "old_idle_to_start_session_ms": delta(e_start, old_idle) if old_idle else None,
            "start_session_to_dispatch_ms": delta(e_dispatch, e_start),
            "dispatch_call_ms": delta(e_dispatch_ret, e_dispatch),
            "dispatch_to_first_streaming_ms": delta(e_streaming, e_dispatch),
            "first_streaming_to_recording_ms": delta(t_recording2, e_streaming) if not lost else None,
            "press2_to_first_partial_ms": delta(e_partial, e_press2),
            "states": events,
        }
    finally:
        probe.close()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ui", default="build/ui/voice-ui", help="voice-ui binary")
    parser.add_argument("--real", action="store_true", help="use real ASR/capture backend")
    parser.add_argument("--no-prearm", action="store_true", help="disable Finalizing prearm")
    parser.add_argument("--gap-ms", type=int, default=250, help="release -> second press gap")
    parser.add_argument("--hold-ms", type=int, default=350, help="first press hold")
    parser.add_argument("--settle-ms", type=int, default=300, help="second press settle before release")
    parser.add_argument("--runs", type=int, default=1)
    args = parser.parse_args()

    ui_cmd = [args.ui, "--broker"]
    if args.real:
        ui_cmd.append("--real")
    if args.no_prearm:
        ui_cmd.append("--no-prearm")

    env = os.environ.copy()
    env.setdefault("QT_QPA_PLATFORM", "offscreen")
    env.setdefault("VOICE_STACK_BROKER", "1")

    rows = []
    for i in range(args.runs):
        row = run_once(ui_cmd, env, args.gap_ms, args.hold_ms, args.settle_ms)
        rows.append(row)
        print(json.dumps(row, ensure_ascii=False))

    if len(rows) > 1:
        vals = [r["press2_to_recording_ms"] for r in rows if r["press2_to_recording_ms"] is not None]
        cold = [r["press1_to_recording_ms"] for r in rows]
        if vals:
            vals_sorted = sorted(vals)
            cold_sorted = sorted(cold)
            print(json.dumps({
                "runs": len(rows),
                "lost": sum(1 for r in rows if r["lost"]),
                "press1_to_recording_ms_min": cold_sorted[0],
                "press1_to_recording_ms_median": cold_sorted[len(cold_sorted) // 2],
                "press1_to_recording_ms_max": cold_sorted[-1],
                "press2_to_recording_ms_min": vals_sorted[0],
                "press2_to_recording_ms_median": vals_sorted[len(vals_sorted) // 2],
                "press2_to_recording_ms_max": vals_sorted[-1],
                "press2_minus_press1_median_ms": (
                    vals_sorted[len(vals_sorted) // 2]
                    - cold_sorted[len(cold_sorted) // 2]
                ),
                "segments_median_ms": {
                    k: sorted([r[k] for r in rows if r.get(k) is not None])[
                        len([r for r in rows if r.get(k) is not None]) // 2
                    ]
                    for k in (
                        "broker_to_controller_press_ms",
                        "press2_to_prearm_call_ms",
                        "prearm_capture_begin_ms",
                        "old_final_wait_ms",
                        "old_idle_to_start_session_ms",
                        "start_session_to_dispatch_ms",
                        "dispatch_call_ms",
                        "dispatch_to_first_streaming_ms",
                        "first_streaming_to_recording_ms",
                        "press2_to_first_partial_ms",
                    )
                    if any(r.get(k) is not None for r in rows)
                },
            }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
