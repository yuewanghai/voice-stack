#!/usr/bin/env python3
"""3.0.6 验收 / 鲁棒性 / 性能 测试台。

四层（可单独跑，也可 `all` 串起）：
  conc  API key 并发探针（并行测试的前置）
  t1    功能验收矩阵（真云，逐用例 pass/fail）
  t3    性能基线（握手 / FTL / EUL / RTF / 每帧耗时 p50/p99）
  t4    浸泡（默认 10 min、30 个任务，看 RSS 与队列是否单调上涨）
  t2    故障注入（半开链路 / netem / 流中断链；需 root，脚本自带复原）

每个用例写一行 JSONL 到 results/accept-3.0.6/<phase>.jsonl，原始事件与逐帧耗时
落到同目录 <case>.trace.json，便于事后追。汇总时打印 p50/p90/p99 与判定。

用法：
  export QWEN_ASR_API_KEY=sk-...      # 或 --key-file
  python3 tools/accept_3_0_6.py conc --levels 2,4
  python3 tools/accept_3_0_6.py t1
  python3 tools/accept_3_0_6.py t3 --rounds 3
  python3 tools/accept_3_0_6.py t4 --minutes 10
  python3 tools/accept_3_0_6.py t2b     # 代理注入（半开 / close / 慢上行，无需 root）
  sudo python3 tools/accept_3_0_6.py t2 # 网络级注入（需 root）
"""
from __future__ import annotations

import argparse
import ctypes
import json
import os
import shutil
import socket
import statistics
import subprocess
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

EVT = {
    0: "TASK_STARTED", 1: "TASK_FINISHED", 2: "TASK_FAILED", 3: "CONN_LOST",
    4: "RECONNECTED", 5: "SENTENCE_BEGIN", 6: "INTERMEDIATE", 7: "SENTENCE_FINAL",
}
TASK_END = (1, 2)
DEFAULT_ENDPOINT = "wss://dashscope.aliyuncs.com/api-ws/v1/inference"
RAW_16K = "../../tests/data/speech_16k.raw"   # 17.7 s 真人语料（相对 src/qwen-asr-core）
RAW_SHORT = "/tmp/bench/02_89f429de.raw"      # 4.5 s


# ---------------------------------------------------------------- ctypes 层

class Event(ctypes.Structure):
    _fields_ = [
        ("type", ctypes.c_int), ("sentence_id", ctypes.c_uint64),
        ("text", ctypes.c_char_p), ("begin_ms", ctypes.c_int64), ("end_ms", ctypes.c_int64),
        ("error_code", ctypes.c_char_p), ("error_msg", ctypes.c_char_p),
        ("sample_begin", ctypes.c_uint64), ("sample_end", ctypes.c_uint64),
        ("level_permille", ctypes.c_uint32), ("reserved1", ctypes.c_uint32),
    ]


class Stats(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32), ("reserved0", ctypes.c_uint32),
        ("frames_submitted", ctypes.c_uint64), ("frames_buffered", ctypes.c_uint64),
        ("frames_sent", ctypes.c_uint64), ("queue_dropped", ctypes.c_uint64),
        ("queue_rejected", ctypes.c_uint64), ("channel_full", ctypes.c_uint64),
        ("queue_depth", ctypes.c_uint64), ("last_task_audio_ms", ctypes.c_int64),
        ("input_samples_native", ctypes.c_uint64), ("output_samples_16k", ctypes.c_uint64),
        ("blocks_emitted", ctypes.c_uint64), ("frames_aggregated", ctypes.c_uint64),
        ("resample_us_total", ctypes.c_uint64), ("resample_us_max", ctypes.c_uint64),
        ("input_format_changes", ctypes.c_uint64), ("intermediates_coalesced", ctypes.c_uint64),
        ("pong_late_count", ctypes.c_uint64), ("lag_frames", ctypes.c_uint64),
    ]


CB = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.POINTER(Event))
STATS_FIELDS = [n for n, _ in Stats._fields_ if n not in ("struct_size", "reserved0")]


class Lib:
    """一次 DLOPEN，多会话共享（并发探针需要）。"""

    def __init__(self, path: str):
        self.cdll = ctypes.CDLL(os.path.abspath(path))
        c = self.cdll
        c.qwen_asr_session_new.restype = ctypes.c_void_p
        c.qwen_asr_session_configure.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        c.qwen_asr_session_set_callback.argtypes = [ctypes.c_void_p, CB, ctypes.c_void_p]
        c.qwen_asr_session_start_task.argtypes = [ctypes.c_void_p]
        c.qwen_asr_session_flush_and_finish.argtypes = [ctypes.c_void_p]
        c.qwen_asr_session_feed_pcm_frame.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
        c.qwen_asr_session_get_stats.argtypes = [ctypes.c_void_p, ctypes.POINTER(Stats)]
        c.qwen_asr_session_last_error.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
        c.qwen_asr_session_free.argtypes = [ctypes.c_void_p]
        for fn in ("configure", "start_task", "flush_and_finish", "feed_pcm_frame"):
            getattr(c, f"qwen_asr_session_{fn}").restype = ctypes.c_int


@dataclass
class Session:
    lib: Lib
    cfg: dict
    h: int = 0
    events: list = field(default_factory=list)      # [{type, code, msg, t, text_len, sid}]
    feed_us: list = field(default_factory=list)
    lock: threading.Lock = field(default_factory=threading.Lock)
    _cb: object = None
    t0: float = 0.0
    finish_at: float | None = None

    def open(self):
        def on_event(_ud, ptr):
            ev = ptr.contents
            with self.lock:
                self.events.append({
                    "type": ev.type, "t": time.perf_counter(),
                    "text_len": len(ev.text or b""),
                    "code": (ev.error_code or b"").decode("utf-8", "replace"),
                    "msg": (ev.error_msg or b"").decode("utf-8", "replace"),
                    "sid": ev.sentence_id,
                    "begin_ms": ev.begin_ms, "end_ms": ev.end_ms,
                })
        self._cb = CB(on_event)
        self.h = self.lib.cdll.qwen_asr_session_new()
        body = json.dumps(self.cfg).encode()
        rc = self.lib.cdll.qwen_asr_session_configure(ctypes.c_void_p(self.h), body)
        if rc != 0:
            raise RuntimeError(f"configure 失败 rc={rc}")
        self.lib.cdll.qwen_asr_session_set_callback(ctypes.c_void_p(self.h), self._cb, None)
        return self

    # ---- 控制面
    def start(self):
        self.t0 = time.perf_counter()
        return self.lib.cdll.qwen_asr_session_start_task(ctypes.c_void_p(self.h))

    def feed(self, frame: bytes):
        t = time.perf_counter()
        rc = self.lib.cdll.qwen_asr_session_feed_pcm_frame(
            ctypes.c_void_p(self.h), frame, ctypes.c_size_t(len(frame)))
        self.feed_us.append((time.perf_counter() - t) * 1e6)
        return rc

    def finish(self):
        self.finish_at = time.perf_counter()
        return self.lib.cdll.qwen_asr_session_flush_and_finish(ctypes.c_void_p(self.h))

    def stats(self) -> dict:
        st = Stats()
        st.struct_size = ctypes.sizeof(Stats)
        self.lib.cdll.qwen_asr_session_get_stats(ctypes.c_void_p(self.h), ctypes.byref(st))
        return {n: getattr(st, n) for n in STATS_FIELDS}

    def last_error(self) -> str:
        buf = ctypes.create_string_buffer(512)
        self.lib.cdll.qwen_asr_session_last_error(ctypes.c_void_p(self.h), buf, 512)
        return buf.value.decode("utf-8", "replace")

    def close(self):
        if self.h:
            self.lib.cdll.qwen_asr_session_free(ctypes.c_void_p(self.h))
            self.h = 0

    # ---- 观测面
    def wait_end(self, timeout=15.0):
        deadline = time.perf_counter() + timeout
        while time.perf_counter() < deadline:
            with self.lock:
                if any(e["type"] in TASK_END for e in self.events):
                    return True
            time.sleep(0.02)
        return False

    def first(self, types) -> float | None:
        with self.lock:
            for e in self.events:
                if e["type"] in types:
                    return e["t"]
        return None

    def timeline(self):
        with self.lock:
            base = self.t0 or self.events[0]["t"]
            return [{**e, "dt": round(e["t"] - base, 4)} for e in self.events]

    def metrics(self, audio_ms: float) -> dict:
        """握手 / FTL / EUL / RTF / 每帧耗时。只统计本任务内的事件。"""
        tl = self.timeline()
        started = next((e["dt"] for e in tl if e["type"] == 0), None)
        first_txt = next((e["dt"] for e in tl if e["type"] in (6, 7) and e["text_len"] > 0), None)
        finished = next((e["dt"] for e in tl if e["type"] == 1), None)
        failed = next((e["dt"] for e in tl if e["type"] == 2), None)
        eul = (finished - (self.finish_at - self.t0)) * 1000 if (finished and self.finish_at) else None
        gaps = [b["dt"] - a["dt"] for a, b in zip(tl, tl[1:])
                if a["type"] == 6 and b["type"] == 6]
        fu = sorted(self.feed_us) or [0.0]
        wall = (finished or failed or time.perf_counter() - self.t0) * 1.0
        return {
            "handshake_ms": round(started * 1000, 1) if started else None,
            "ftl_ms": round(first_txt * 1000, 1) if first_txt else None,
            "eul_ms": round(eul, 1) if eul is not None else None,
            "wall_s": round(wall, 3),
            "audio_ms": round(audio_ms, 1),
            "rtf_e2e": round(wall * 1000 / audio_ms, 4) if audio_ms else None,
            "rtf_local": round(sum(self.feed_us) / 1000 / audio_ms, 5) if audio_ms else None,
            "feed_us_p50": round(pct(fu, 50), 1), "feed_us_p99": round(pct(fu, 99), 1),
            "feed_us_max": round(fu[-1], 1),
            "intermediate_count": sum(1 for e in tl if e["type"] == 6),
            "partial_gap_max_ms": round(max(gaps) * 1000, 1) if gaps else None,
            "partial_gap_p50_ms": round(pct(gaps, 50) * 1000, 1) if gaps else None,
            "outcome": "finished" if finished else ("failed" if failed else "timeout"),
            "fail_code": next((e["code"] or e["msg"] for e in tl if e["type"] == 2), ""),
        }


def pct(xs, p):
    if not xs:
        return 0.0
    xs = sorted(xs)
    k = max(0, min(len(xs) - 1, int(round((p / 100) * (len(xs) - 1)))))
    return xs[k]


_LIBC = ctypes.CDLL("libc.so.6")


def trim_heap():
    """把 glibc 空闲堆归还 OS：区分“库泄漏”和“Python/分配器未归还”。"""
    import gc
    gc.collect()
    try:
        _LIBC.malloc_trim(0)
    except Exception:
        pass


def rss_kb() -> int:
    for line in Path("/proc/self/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    return 0


# ---------------------------------------------------------------- 音频

def load_frames(path: str, frame_ms: int, seconds: float) -> tuple[list[bytes], float]:
    data = Path(path).read_bytes()
    fb = frame_ms * 32
    frames = [data[i:i + fb] for i in range(0, len(data) - fb + 1, fb)]
    frames = frames[: int(seconds * 1000 / frame_ms)]
    return frames, len(frames) * frame_ms


def push(s: Session, frames: list[bytes], x: float, frame_ms: int, keep: float = 0.0):
    """按 N× 实时推。前 2 帧不节拍（最坏突发），之后对齐到 t0+i*interval。"""
    interval = (frame_ms / 1000.0) / x
    rejected = None
    for i, fr in enumerate(frames):
        rc = s.feed(fr)
        if rc != 0:
            rejected = {"index": i, "rc": rc, "error": s.last_error()}
            break
        if keep and i and (i % int(1 / max(1e-9, interval * 20)) == 0 or i == len(frames) - 1):
            time.sleep(min(keep, 0.05))
        if i >= 2:
            lag = (s.t0 + i * interval) - time.perf_counter()
            if lag > 0:
                time.sleep(lag)
    return rejected


# ---------------------------------------------------------------- 落盘

class Recorder:
    def __init__(self, outdir: Path, phase: str):
        self.dir = outdir / phase
        self.dir.mkdir(parents=True, exist_ok=True)
        self.path = self.dir / "cases.jsonl"
        self.rows = []

    def add(self, case: str, **kw):
        row = {"case": case, **kw}
        self.rows.append(row)
        with self.path.open("a") as f:
            f.write(json.dumps(row, ensure_ascii=False) + "\n")
        mark = "PASS" if row.get("ok") else "FAIL"
        extra = f" {row.get('note', '')}" if row.get("note") else ""
        print(f"  [{mark}] {case}{extra}", flush=True)

    def trace(self, case: str, payload):
        (self.dir / f"{case}.trace.json").write_text(json.dumps(payload, ensure_ascii=False, indent=1))

    def summary(self, title: str):
        ok = sum(1 for r in self.rows if r.get("ok"))
        print(f"\n{title}：{ok}/{len(self.rows)} 通过 -> {self.path}")


def new_session(lib, key, endpoint, **over) -> Session:
    cfg = {
        "api_key": key, "endpoint": endpoint, "audio_frame_ms": 128,
        "auto_reconnect": False, "ping_interval_ms": 30000, "pong_timeout_ms": 15000,
        "task_started_timeout_ms": 5000, "intermediate_result_enabled": True,
    }
    cfg.update(over)
    return Session(lib, cfg).open()


# ---------------------------------------------------------------- conc

def phase_conc(args, rec, lib):
    """并发探针：同一 key 同时开 N 路，看第几路开始被服务端拒绝。"""
    frames, audio_ms = load_frames(args.raw, 128, 3.0)
    result = {}
    for n in args.levels:
        sessions = [new_session(lib, args.key, args.endpoint) for _ in range(n)]
        threads, rcs = [], []
        for s in sessions:
            def run(s=s):
                rcs.append(("start", s.start()))
                rcs.append(("feed", push(s, frames, 1.0, 128) or {"rc": 0}))
                s.finish()
            t = threading.Thread(target=run)
            t.start()
            threads.append(t)
        for t in threads:
            t.join()
        oks = []
        for s in sessions:
            s.wait_end(12)
            m = s.metrics(audio_ms)
            oks.append(m["outcome"] == "finished")
            s.close()
        result[str(n)] = {"finished": sum(oks), "of": n}
        print(f"  并发 {n} 路：{sum(oks)}/{n} 正常收尾", flush=True)
    rec.add("concurrency", ok=True, levels=result,
            note="并发上限=" + str(max((int(k) for k, v in result.items()
                                       if v["finished"] == v["of"]), default=1)))
    rec.summary("并发探针")


# ---------------------------------------------------------------- t1

def case_basic(lib, args, frame_ms=128, seconds=5.0, endpoint=None, **over):
    s = new_session(lib, args.key, endpoint or args.endpoint, audio_frame_ms=frame_ms, **over)
    frames, audio_ms = load_frames(args.raw, frame_ms, seconds)
    s.start()
    rej = push(s, frames, 1.0, frame_ms)
    s.finish()
    ended = s.wait_end(12)
    m = s.metrics(audio_ms)
    st = s.stats()
    err = s.last_error()
    s.close()
    s.events, s.feed_us = [], []
    return {"ok": ended and m["outcome"] == "finished" and not rej,
            **m, "stats": st, "rejected": rej, "last_error": err}


def phase_t1(args, rec, lib):
    # 1) 三档帧长
    for fm in (100, 128, 160, 192):
        r = case_basic(lib, args, frame_ms=fm, seconds=5.0)
        rec.add(f"frame_{fm}ms", ok=r["ok"], note=f"{r['outcome']} ftl={r['ftl_ms']} eul={r['eul_ms']}")
        rec.trace(f"frame_{fm}ms", r)

    # 2) 帧长契约（本地，不该上云）
    for size, want in ((3000, 1002), (4096, 0), (8192, 1002)):
        s = new_session(lib, args.key, args.endpoint)
        s.start()
        time.sleep(0.3)
        rc = s.feed(b"\x00" * size)
        ok = (rc == want)
        s.finish()
        s.wait_end(6)
        rec.add(f"frame_len_{size}B", ok=ok, note=f"rc={rc} 期望 {want}")
        s.close()

    # 3) 中间结果开/关
    for inter in (True, False):
        r = case_basic(lib, args, intermediate_result_enabled=inter)
        cnt = r["intermediate_count"]
        ok = r["ok"] and ((cnt > 0) == inter)
        rec.add(f"intermediate_{'on' if inter else 'off'}", ok=ok, note=f"partial={cnt}")

    # 4) tail_frames 0 / 2 / 8
    for tf in (0, 2, 8):
        r = case_basic(lib, args, seconds=4.0, tail_frames=tf)
        rec.add(f"tail_{tf}", ok=r["ok"], note=f"{r['outcome']} eul={r['eul_ms']}")

    # 5) 节流闸门：3× 突发 + flush_backlog 0 / 2
    for fb in (0, 2):
        s = new_session(lib, args.key, args.endpoint, flush_backlog_frames=fb)
        frames, audio_ms = load_frames(args.raw, 128, 8.0)
        s.start()
        rej = push(s, frames, 3.0, 128)
        s.finish()
        s.wait_end(12)
        m = s.metrics(audio_ms)
        st = s.stats()
        rec.add(f"flush_backlog_{fb}_3x", ok=m["outcome"] == "finished" and not rej,
                note=f"{m['outcome']} lag={st['lag_frames']} drop={st['queue_dropped']} "
                     f"eul={m['eul_ms']}")
        s.close()

    # 6) 长句：30 s 连续 1×，验证 idle 双窗口在真实 partial 节奏下不误杀
    s = new_session(lib, args.key, args.endpoint)
    frames, audio_ms = load_frames(args.raw, 128, 30.0)
    s.start()
    rej = push(s, frames, 1.0, 128)
    s.finish()
    s.wait_end(20)
    m = s.metrics(audio_ms)
    rec.add("long_30s", ok=m["outcome"] == "finished" and not rej,
            note=f"{m['outcome']} partial={m['intermediate_count']} "
                 f"gap_max={m['partial_gap_max_ms']}ms")
    s.close()

    rec.summary("T1 功能验收")


# ---------------------------------------------------------------- t3

def phase_t3(args, rec, lib):
    for i in range(args.rounds):
        rss0, cpu0 = rss_kb(), time.process_time()
        r = case_basic(lib, args, frame_ms=args.frame_ms, seconds=args.seconds)
        r["rss_delta_kb"] = rss_kb() - rss0
        r["cpu_ms"] = round((time.process_time() - cpu0) * 1000, 1)
        r["round"] = i + 1
        ok = r["ok"] and (r["rtf_e2e"] or 9) < 1.3
        rec.add(f"perf_r{i + 1}", ok=ok,
                note=f"hs={r['handshake_ms']} ftl={r['ftl_ms']} eul={r['eul_ms']} "
                     f"rtf_e2e={r['rtf_e2e']} rtf_local={r['rtf_local']} "
                     f"feed_p99={r['feed_us_p99']}us rss+{r['rss_delta_kb']}KB")
        rec.trace(f"perf_r{i + 1}", r)
    rec.summary("T3 性能基线")


# ---------------------------------------------------------------- t4

def phase_t4(args, rec, lib):
    end = time.time() + args.minutes * 60
    n, rss_log, lags = 0, [], []
    rss0 = rss_kb()
    while time.time() < end:
        n += 1
        r = case_basic(lib, args, seconds=10.0)
        st = r["stats"]
        lags.append(st["lag_frames"])
        trim_heap()
        rss_log.append(rss_kb())
        rec.add(f"soak_{n:02d}", ok=r["ok"] and st["queue_dropped"] == 0,
                note=f"lag={st['lag_frames']} drop={st['queue_dropped']} "
                     f"rss={rss_log[-1]}KB {r['outcome']}")
        time.sleep(args.gap)
    # 冷启动那一段是分配器/线程栈预热，不是泄漏；趋势看稳态段（剔除前 10% 任务）。
    # 原先拿进程启动前的 RSS 当基线，1 h 跑下来必然显示 +4 MB 的假阳性。
    base = rss_log[max(0, len(rss_log) // 10)] if rss_log else 0
    slope = rss_log[-1] - base if rss_log else 0
    rec.add("soak_trend", ok=slope < 2000,
            note=f"{n} 任务 / 冷启 {rss0}→稳态 {base}→{rss_log[-1]}KB（稳态 Δ{slope}KB）/ "
                 f"lag 峰值 {max(lags) if lags else 0}")
    rec.summary("T4 浸泡")


# ---------------------------------------------------------------- t2

def sh(cmd: str, check=True) -> str:
    p = subprocess.run(cmd, shell=True, capture_output=True, text=True)
    if check and p.returncode != 0:
        raise RuntimeError(f"{cmd} -> {p.returncode}: {p.stderr.strip()}")
    return p.stdout.strip()


def have_root() -> bool:
    return os.geteuid() == 0


def endpoint_ip(args) -> str:
    host = args.endpoint.split("//")[1].split("/")[0].split(":")[0]
    return socket.gethostbyname(host)


def peer_ip(endpoint: str) -> str:
    """取本进程某条 443 连接的真正对端。域名常有 4 条 A 记录、且 /proc/self/net/tcp 是全命名空间的，
    只看域名解析或只看 ESTABLISHED 都会打偏，必须按 fd 的 socket inode 认领。"""
    from urllib.parse import urlparse
    host = urlparse(endpoint).hostname or ""
    ips = set()
    try:
        for line in sh(f"getent ahostsv4 {host}", check=False).splitlines():
            ips.add(line.split()[0])
    except Exception:
        pass
    inodes = set()
    for fd in os.listdir("/proc/self/fd"):
        try:
            tgt = os.readlink(f"/proc/self/fd/{fd}")
        except OSError:
            continue
        if tgt.startswith("socket:["):
            inodes.add(tgt[8:-1])
    cands = []
    try:
        for line in open("/proc/self/net/tcp"):
            f = line.split()
            if len(f) < 10 or f[3] != "01" or f[9] not in inodes:
                continue
            ip_hex, port_hex = f[2].split(":")
            if int(port_hex, 16) != 443:
                continue
            cands.append(".".join(str(int(ip_hex[i:i + 2], 16)) for i in (6, 4, 2, 0)))
    except OSError:
        pass
    for ip in cands:
        if ip in ips:
            return ip
    return cands[0] if cands else ""


def kill_our_443() -> list:
    """对本进程到 443 的已建连接直接发 RST（ss -K）。比 iptables/nft 规则精确：
    只杀自己的 socket，不动同机其它程序；也不会像 DROP 那样被内核发送缓冲“吸收”。"""
    inodes = set()
    for fd in os.listdir("/proc/self/fd"):
        try:
            tgt = os.readlink(f"/proc/self/fd/{fd}")
        except OSError:
            continue
        if tgt.startswith("socket:["):
            inodes.add(tgt[8:-1])
    ports = []
    try:
        for line in open("/proc/self/net/tcp"):
            f = line.split()
            if len(f) >= 10 and f[9] in inodes and f[3] == "01" and f[2].endswith(":01BB"):
                ports.append(int(f[1].split(":")[1], 16))
    except OSError:
        pass
    for p in ports:
        sh(f"ss -K -tn state established sport = :{p}", check=False)
    return ports


def fw_block(ip: str, mode: str, port_wide: bool = False):
    """mode: drop / reset / off。port_wide=True 时不看 daddr、按 dport 443 全拦
    （多 A 记录 + 每会话可能换 IP，按 IP 注入容易打偏）。"""
    if shutil.which("iptables"):
        if mode == "drop":
            sh(f"iptables -I OUTPUT -d {ip} -j DROP", check=False)
        elif mode == "reset":
            sh(f"iptables -I OUTPUT -d {ip} -j REJECT --reject-with tcp-reset", check=False)
        else:
            sh("iptables -F OUTPUT", check=False)
        return
    if mode == "off":
        sh("nft delete table inet acc", check=False)
        return
    sh("nft 'add table inet acc'", check=False)
    sh("nft 'add chain inet acc out { type filter hook output priority -50; }'", check=False)
    verdict = "drop" if mode == "drop" else "reject with tcp reset"
    sel = "tcp dport 443" if port_wide else f"ip daddr {ip}"
    sh(f"nft 'add rule inet acc out {sel} {verdict}'", check=False)


def phase_t2(args, rec, lib):
    if not have_root():
        rec.add("t2_root", ok=False, note="T2 需要 root（nft/tc/ss），已跳过")
        rec.summary("T2 故障注入")
        return
    ip = peer_ip(args.endpoint) or endpoint_ip(args)
    iface = sh("ip route show default | awk '{print $5; exit}'")

    # 1) 流中断链：按对端 IP DROP。验证“断链能被本地判死、且给出可解释的错误”，
    #    判据是 1.0–10.0 s 内出现 CONNECTION_LOST / TASK_FAILED，触发层如实记录。
    s = new_session(lib, args.key, args.endpoint, idle_timeout_ms=3000)
    frames, audio_ms = load_frames(args.raw, 128, 10.0)
    s.start()
    time.sleep(1.0)
    cut_at = time.perf_counter()
    ip = peer_ip(args.endpoint) or ip
    fw_block(ip, "drop")
    try:
        push(s, frames, 1.0, 128)
        s.wait_end(16)
        tl = s.timeline()
        # 断链先发 CONNECTION_LOST(type 3)，再发 TASK_FAILED(type 2)；错误串只在后者里。
        fault = next((e for e in tl if e["type"] == 2), None)
        lost = next((e for e in tl if e["type"] == 3), None)
        ev = fault or lost
        dt = (ev["t"] - cut_at) if ev else None
        msg = (fault or {}).get("msg") or (lost or {}).get("msg") or ""
        layer = "idle" if "静默" in msg else ("send_timeout/network" if msg else "未判死")
        st = s.stats()
        ok = ev is not None and dt is not None and 1.0 <= dt <= 10.0
        rec.add("cut_mid_task", ok=ok,
                note=f"判死 {dt:.2f}s / 触发层={layer} / code={(ev or {}).get('code', '-')}"
                     f" / sent={st['frames_sent']} drop={st['queue_dropped']}")
        rec.trace("cut_mid_task", {"event": ev, "msg": msg, "stats": st, "timeline": tl})
    finally:
        fw_block(ip, "off")
        s.close()

    # 2) netem：100 ms 抖动 ±50 ms + 1% 丢包
    netem_ok = True
    try:
        sh(f"tc qdisc replace dev {iface} root netem delay 100ms 50ms loss 1%")
    except RuntimeError as e:
        netem_ok = False
        rec.add("netem_skip", ok=False, note=f"tc 注入失败（多为 mq 根队列）：{str(e)[:80]}")
    if netem_ok:
        try:
            r = case_basic(lib, args, seconds=6.0)
            rec.add("netem_100ms_1pct", ok=r["ok"],
                    note=f"{r['outcome']} hs={r['handshake_ms']} ftl={r['ftl_ms']} "
                         f"eul={r['eul_ms']} p99={r['feed_us_p99']}us")
            rec.trace("netem_100ms_1pct", r)
        finally:
            sh(f"tc qdisc del dev {iface} root", check=False)

    # 3) 流中 RST + 自动重连 + 续跑：用 ss -K 精确杀本进程的 443 socket。
    #    规则级注入在这里不可靠：按域名会打偏（多 A 记录），按 IP 只命中其中一条，
    #    DROP 还会被内核发送缓冲吸收（写成功但数据滞后到达，故障不显形）。
    #    断链期宿主仍在按键说话，feed_pcm_frame 会报错——这正是宿主要处理的那条路径。
    s = new_session(lib, args.key, args.endpoint,
                    auto_reconnect=True, reconnect_max_attempts=3)
    frames, audio_ms = load_frames(args.raw, 128, 10.0)

    def feeder():
        for fr in frames:
            try:
                s.feed(fr)
            except Exception:
                pass
            time.sleep(0.128)
        try:
            s.finish()
        except Exception:
            pass

    s.start()
    th = threading.Thread(target=feeder, daemon=True)
    th.start()
    time.sleep(1.6)
    killed = kill_our_443()
    # 退避 1 s 后重握手；wait_end 在 TASK_FAILED 时就返回，等不到 Reconnected，必须显式轮询。
    re = 0
    for _ in range(80):
        re = sum(1 for e in s.timeline() if e["type"] == 4)
        if re:
            break
        time.sleep(0.2)
    th.join(timeout=15)
    s.wait_end(8)
    tl = s.timeline()
    m = s.metrics(audio_ms)
    rec.add("reconnect_resume", ok=(len(killed) > 0 and re > 0),
            note=f"kill={len(killed)}ports RECONNECTED={re} outcome={m['outcome']} "
                 f"fail={m['fail_code'][:40]}")
    rec.trace("reconnect_resume", {"timeline": tl, "stats": s.stats(), "ports": killed})
    s.close()

    rec.summary("T2 故障注入")


class Proxy:
    """起一个 half_open_proxy.py 子进程；控制面全走命令行参数，统计走 stats 文件。"""

    def __init__(self, port: int, *extra):
        self.port = port
        self.extra = list(extra)
        self.stats_path = f"/tmp/px-{port}.json"
        self.proc = None
        try:
            os.unlink(self.stats_path)
        except OSError:
            pass

    @property
    def endpoint(self) -> str:
        return f"ws://127.0.0.1:{self.port}/api-ws/v1/inference"

    def __enter__(self):
        cmd = [sys.executable, str(Path(__file__).parent / "half_open_proxy.py"),
               "--port", str(self.port), "--stats-file", self.stats_path] + self.extra
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL)
        deadline = time.perf_counter() + 8
        while time.perf_counter() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=0.2):
                    return self
            except OSError:
                time.sleep(0.1)
        raise RuntimeError(f"代理端口 {self.port} 未就绪")

    def stats(self) -> dict:
        try:
            return json.loads(Path(self.stats_path).read_text())
        except (OSError, ValueError):
            return {}

    def __exit__(self, *exc):
        if self.proc:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        return False


def phase_t2b(args, rec, lib):
    """半开 / 服务端 close / 上行变慢。三类故障网络层工具做不到，只能代理级注入。"""
    base_port = 8790

    # 1) 真半开：只停“服务端→客户端”，上行照常成功 → 验 2×idle，而不是 send_timeout
    with Proxy(base_port, "--pause-down-at", "1.6", "--pause-down-for", "10") as px:
        s = new_session(lib, args.key, px.endpoint, idle_timeout_ms=3000)
        frames, audio_ms = load_frames(args.raw, 128, 10.0)
        s.start()
        time.sleep(1.0)
        cut_at = time.perf_counter()
        try:
            push(s, frames, 1.0, 128)
            s.wait_end(24)
            tl = s.timeline()
            fault = next((e for e in tl if e["type"] == 2), None)
            ev = fault or next((e for e in tl if e["type"] == 3), None)
            dt = (ev["t"] - cut_at) if ev else None
            msg = (fault or {}).get("msg") or ""
            idle_hit = "静默" in msg
            ok = ev is not None and dt is not None and 3.5 <= dt <= 11.0 and idle_hit
            st = s.stats()
            rec.add("halfopen_idle_2x", ok=ok,
                    note=f"判死 {dt:.2f}s（期望 ~6 s）/ idle路径={idle_hit} / "
                         f"code={(ev or {}).get('code', '-')} / msg={msg[:60]}"
                         f" / up={st['frames_sent']} down_dropped={px.stats().get('dropped_down')}")
            rec.trace("halfopen_idle_2x", {"timeline": tl, "stats": st, "msg": msg,
                                          "proxy": px.stats()})
        finally:
            s.close()

    # 2) 服务端主动 close 1008：一次即 fatal，不重连、不续跑
    with Proxy(base_port + 1, "--close-at", "1.5", "--close-code", "1008",
               "--close-reason", "injected policy violation") as px:
        s = new_session(lib, args.key, px.endpoint, idle_timeout_ms=3000,
                        auto_reconnect=True, reconnect_max_attempts=3)
        frames, audio_ms = load_frames(args.raw, 128, 6.0)
        s.start()
        time.sleep(0.8)
        try:
            push(s, frames, 1.0, 128)
            s.wait_end(16)
            time.sleep(0.5)
            tl = s.timeline()
            fault = next((e for e in tl if e["type"] == 2), None)
            code = (fault or {}).get("code", "")
            px_stats = px.stats()
            ok = code == "CLOSE_1008" and px_stats.get("conn_count", 99) == 1
            rec.add("close_1008_fatal", ok=ok,
                    note=f"code={code} conn={px_stats.get('conn_count')} "
                         f"reconnect={sum(1 for e in tl if e['type'] == 4)}")
            rec.trace("close_1008_fatal", {"timeline": tl, "proxy": px_stats})
        finally:
            s.close()

    # 3) 上行变慢（0.5× 实时）：积压增长但不丢帧，收尾仍应为 finished
    with Proxy(base_port + 2, "--throttle-x", "0.5") as px:
        r = case_basic(lib, args, seconds=6.0, endpoint=px.endpoint)
        lag = r["stats"].get("lag_frames", 0)
        rec.add("slow_uplink_0p5x", ok=(r["ok"] and r["outcome"] == "finished"),
                note=f"{r['outcome']} lag={lag} drop={r["stats"].get('queue_dropped')} "
                     f"eul={r['eul_ms']} waits={px.stats().get('throttle_waits')}")
        rec.trace("slow_uplink_0p5x", {**r, "proxy": px.stats()})

    rec.summary("T2b 代理注入")

# ---------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("phase", choices=["conc", "t1", "t3", "t4", "t2", "t2b", "all"])
    ap.add_argument("--lib", default="target/release/libqwen_asr.so.3")
    ap.add_argument("--raw", default=RAW_16K)
    ap.add_argument("--endpoint", default=DEFAULT_ENDPOINT)
    ap.add_argument("--key-file", default="../../demo/run.sh")
    ap.add_argument("--levels", default="2,4", help="conc 的并发档位，逗号分隔")
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--seconds", type=float, default=17.7)
    ap.add_argument("--frame-ms", type=int, default=128)
    ap.add_argument("--minutes", type=float, default=10.0)
    ap.add_argument("--gap", type=float, default=2.0)
    ap.add_argument("--outdir", default="results/accept-3.0.6")
    args = ap.parse_args()
    args.levels = [int(x) for x in args.levels.split(",")]
    if not Path(args.raw).exists():
        args.raw = str((Path(__file__).parent / args.raw).resolve())

    key = os.environ.get("QWEN_ASR_API_KEY", "").strip()
    if not key and Path(args.key_file).exists():
        for line in Path(args.key_file).read_text().splitlines():
            if "QWEN_ASR_API_KEY=" in line:
                key = line.split('QWEN_ASR_API_KEY="', 1)[1].split('"', 1)[0]
                break
    if not key:
        print("缺少 key：export QWEN_ASR_API_KEY 或 --key-file")
        return 2
    args.key = key

    lib = Lib(args.lib)
    outdir = Path(args.outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    plan = ["conc", "t1", "t3", "t4", "t2b", "t2"] if args.phase == "all" else [args.phase]
    for ph in plan:
        rec = Recorder(outdir, f"{stamp}-{ph}")
        {"conc": phase_conc, "t1": phase_t1, "t3": phase_t3,
         "t4": phase_t4, "t2": phase_t2, "t2b": phase_t2b}[ph](args, rec, lib)
    return 0


if __name__ == "__main__":
    sys.exit(main())
