#!/usr/bin/env python3
"""voice-stack 3.0 测试执行器（对应 docs/voice-stack-3.0-测试方案.md 的 T0 / T1 可执行部分）。

用法：
  python3 tests/run_tests.py --all              # 本地门禁 + 块长基准 + 云端矩阵
  python3 tests/run_tests.py --local            # 只跑本地（不花钱）
  python3 tests/run_tests.py --cloud            # 只跑云端（需 QWEN_ASR_API_KEY）

鉴权只从环境变量读取，不写进任何结果文件：
  export QWEN_ASR_API_KEY=...  QWEN_ASR_ENDPOINT=wss://dashscope.aliyuncs.com/api-ws/v1/inference

产物（默认 results/<timestamp>/）：
  local_tests.json    逐用例通过/失败（cargo test 解析）
  bench_blocks.json   块长 × 采样率的每块 CPU / 滞后
  cloud_runs.jsonl    每次云端运行的完整指标（一行一次）
  summary.csv         聚合后的中位数/P90
  report.md           报告骨架 + 自动填好的数字
"""

import argparse
import csv
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CORE = ROOT / "src" / "qwen-asr-core"
DATA = ROOT / "tests" / "data"
BIN = ROOT / "tests" / "bin"
CARGO_ENV = {
    "PATH": os.path.expanduser("~/.cargo/bin") + ":" + os.environ.get("PATH", ""),
    "RUSTUP_TOOLCHAIN": "1.90-x86_64-unknown-linux-gnu",
}


def run(cmd, cwd, env_extra=None, timeout=900):
    env = dict(os.environ)
    env.update(CARGO_ENV)
    if env_extra:
        env.update(env_extra)
    return subprocess.run(cmd, cwd=str(cwd), env=env, capture_output=True,
                          text=True, timeout=timeout)


# ---------------- 本地：cargo test ----------------

CASE_MAP = {
    "T0-01": ["passthrough_is_bit_exact_and_zero_latency",
              "output_length_matches_theory_for_both_main_rates",
              "downmix_averages_and_clips"],
    "T0-02": [],
    "T0-03": ["config_rejects_unsupported_frame_tier", "config_rejects_bad_vad_model",
              "config_rejects_silence_out_of_range", "config_rejects_type_mismatch"],
    "T0-04": [],
    "T0-05": [],
    "T0-06": ["parse_heartbeat_without_sentence"],
    "T0-07": ["cancel_clears_pending_reconnect", "stale_task_id_events_are_dropped"],
    "T0-08": [],
    "T0-09": ["keepalive_ping_fires_under_continuous_traffic",
              "keepalive_disabled_emits_no_ping",
              "pong_timeout_emits_connection_lost"],
}


def parse_cargo(out):
    rows = []
    for line in out.splitlines():
        m = re.match(r"test (tests::)?(\S+) ... (ok|FAILED|ignored)", line.strip())
        if m:
            rows.append({"test": m.group(2).split("::")[-1], "status": m.group(3)})
    return rows


def local_gate(outdir):
    print("[local] cargo test --release ...")
    p = run(["cargo", "test", "--release"], CORE)
    text = p.stdout + p.stderr
    rows = parse_cargo(text)
    total = re.search(r"test result: ok\. (\d+) passed; (\d+) failed; (\d+) ignored", text)
    res = {
        "passed": int(total.group(1)) if total else -1,
        "failed": int(total.group(2)) if total else -1,
        "ignored": int(total.group(3)) if total else -1,
        "tests": rows,
        "raw_tail": text.strip().splitlines()[-3:],
    }
    (outdir / "local_tests.json").write_text(json.dumps(res, ensure_ascii=False, indent=2))

    status = {}
    for t in rows:
        status[t["test"]] = t["status"]
    cases = []
    for cid, tests in CASE_MAP.items():
        if not tests:
            cases.append({"case": cid, "state": "BLOCKED",
                          "reason": "依赖 M1/M3 输入层（feed_pcm_ex / flush / 事件 8-12）"})
            continue
        missing = [t for t in tests if t not in status]
        failed = [t for t in tests if status.get(t) == "FAILED"]
        if failed:
            cases.append({"case": cid, "state": "FAIL", "tests": failed})
        elif missing:
            cases.append({"case": cid, "state": "PARTIAL", "missing": missing})
        else:
            cases.append({"case": cid, "state": "PASS", "tests": tests})
    (outdir / "t0_matrix.json").write_text(json.dumps(cases, ensure_ascii=False, indent=2))
    print(f"[local] {res['passed']} passed / {res['failed']} failed / {res['ignored']} ignored")
    return res, cases


# ---------------- 本地：块长基准 ----------------

def bench_blocks(outdir):
    print("[bench] 块长 × 采样率 ...")
    p = run(["cargo", "test", "--release", "bench_block_matrix", "--", "--ignored", "--nocapture"], CORE)
    rows = []
    for line in (p.stdout + p.stderr).splitlines():
        if not line.startswith("BENCH "):
            continue
        d = dict(kv.split("=", 1) for kv in line[6:].split())
        rows.append({k: (float(v) if re.match(r"^-?\d+\.?\d*$", v) else v) for k, v in d.items()})
    lag_rows = []
    q = run(["cargo", "test", "--release", "probe_lag_vs_duration", "--", "--ignored", "--nocapture"], CORE)
    for line in (q.stdout + q.stderr).splitlines():
        if line.startswith("LAG "):
            d = dict(kv.split("=", 1) for kv in line[4:].split())
            lag_rows.append({k: int(v) for k, v in d.items()})
    (outdir / "bench_blocks.json").write_text(json.dumps({"blocks": rows, "lag": lag_rows},
                                                         ensure_ascii=False, indent=2))
    print(f"[bench] {len(rows)} 组块长数据，{len(lag_rows)} 组滞后观测")
    return rows, lag_rows


# ---------------- 云端矩阵 ----------------

# frame_ms 与 block_ms 一致：2.x 契约里 audio_frame_ms 只用于容量折算，
# 喂 10 ms 帧会让 20 s 的环缩水成 1.6 s（本矩阵专门留一组 10 ms 帧做对照）。
MATRIX = [
    {"label": "full-128-1x", "pcm": "speech_16k.raw", "block_ms": 128, "frame_ms": 128, "speed": 1.0, "tail_ms": 500, "rep": 2},
    {"label": "full-100-1x", "pcm": "speech_16k.raw", "block_ms": 100, "frame_ms": 100, "speed": 1.0, "tail_ms": 500, "rep": 2},
    {"label": "full-128-1x-f10", "pcm": "speech_16k.raw", "block_ms": 128, "frame_ms": 10, "speed": 1.0, "tail_ms": 500, "rep": 1},
    {"label": "short-128-1x", "pcm": "speech_6s_16k.raw", "block_ms": 128, "frame_ms": 128, "speed": 1.0, "tail_ms": 400, "rep": 1},
    {"label": "short-100-1x", "pcm": "speech_6s_16k.raw", "block_ms": 100, "frame_ms": 100, "speed": 1.0, "tail_ms": 400, "rep": 1},
    {"label": "full-128-2x", "pcm": "speech_16k.raw", "block_ms": 128, "frame_ms": 128, "speed": 2.0, "tail_ms": 500, "rep": 1},
    {"label": "short-128-3x", "pcm": "speech_6s_16k.raw", "block_ms": 128, "frame_ms": 128, "speed": 3.0, "tail_ms": 400, "rep": 1},
    {"label": "full-128-1x-nopost", "pcm": "speech_16k.raw", "block_ms": 128, "frame_ms": 128,
     "speed": 1.0, "tail_ms": 500, "post_ms": 0, "rep": 1},
]


def build_probe():
    BIN.mkdir(parents=True, exist_ok=True)
    probe = BIN / "cloud_probe"
    p = run(["gcc", "-O2", "-std=c99", "examples/cloud_probe.c", "-Iinclude",
             "-Ltarget/release", "-lqwen_asr", "-lm", "-o", str(probe)], CORE)
    if p.returncode != 0:
        raise SystemExit("探针编译失败:\n" + p.stderr)
    return probe


def cloud_matrix(outdir):
    key = os.environ.get("QWEN_ASR_API_KEY")
    ep = os.environ.get("QWEN_ASR_ENDPOINT")
    if not key or not ep:
        print("[cloud] 缺少 QWEN_ASR_API_KEY / QWEN_ASR_ENDPOINT，跳过")
        return []
    print("[cloud] cargo build --release ...")
    run(["cargo", "build", "--release"], CORE)
    probe = build_probe()
    runs = []
    jl = open(outdir / "cloud_runs.jsonl", "w", encoding="utf-8")
    for item in MATRIX:
        for i in range(item["rep"]):
            cmd = [str(probe), "--pcm", str(DATA / item["pcm"]),
                   "--block-ms", str(item["block_ms"]), "--speed", str(item["speed"]),
                   "--tail-ms", str(item["tail_ms"]),
                   "--frame-ms", str(item.get("frame_ms", item["block_ms"])),
                   "--post-ms", str(item.get("post_ms", 1500)),
                   "--label", f'{item["label"]}#{i + 1}']
            print("[cloud] " + " ".join(cmd[1:]))
            env_extra = {
                "QWEN_ASR_API_KEY": key,
                "QWEN_ASR_ENDPOINT": ep,
                "LD_LIBRARY_PATH": str(CORE / "target" / "release"),
            }
            p = run(cmd, CORE, env_extra, timeout=180)
            line = (p.stdout or "").strip().splitlines()
            if not line or not line[-1].startswith("{"):
                print("  失败: " + (p.stderr or "no output").strip()[:200])
                continue
            rec = json.loads(line[-1])
            rec["run_at"] = datetime.now().isoformat(timespec="seconds")
            runs.append(rec)
            jl.write(json.dumps(rec, ensure_ascii=False) + "\n")
            jl.flush()
            print(f'  handshake={rec["handshake_ms"]:.0f}ms ftl={rec["ftl_ms"]:.0f}ms '
                  f'eul={rec["eul_ms"]:.0f}ms rtf={rec["rtf"]:.3f} text={rec["text"][:40]}')
            time.sleep(1.5)
    jl.close()
    return runs


def aggregate(runs, outdir):
    if not runs:
        return []
    keys = ["handshake_ms", "ftl_ms", "eul_ms", "rtf", "feed_max_us", "feed_errors",
            "frames_sent", "queue_dropped", "audio_ms"]
    groups = {}
    for r in runs:
        g = groups.setdefault(r["label"].split("#")[0], [])
        g.append(r)
    rows = []
    for label, g in groups.items():
        row = {"label": label, "n": len(g), "block_ms": g[0]["block_ms"], "speed": g[0]["speed"]}
        for k in keys:
            vals = sorted(float(x[k]) for x in g if x.get(k) is not None)
            if not vals:
                continue
            row[k + "_med"] = round(statistics.median(vals), 3)
            if len(vals) >= 2:
                idx = max(0, int(round((len(vals) - 1) * 0.9)))
                row[k + "_p90"] = round(vals[idx], 3)
        row["finals"] = sum(x["final"] for x in g)
        row["failed"] = sum(x["failed"] for x in g)
        row["chars"] = sum(len(x["text"]) for x in g)
        rows.append(row)
    with open(outdir / "summary.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--local", action="store_true")
    ap.add_argument("--cloud", action="store_true")
    ap.add_argument("--bench", action="store_true")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--out")
    a = ap.parse_args()
    if not (a.local or a.cloud or a.bench or a.all):
        a.all = True
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = Path(a.out) if a.out else ROOT / "results" / stamp
    outdir.mkdir(parents=True, exist_ok=True)

    local = cases = bench = lag = runs = agg = None
    if a.all or a.local:
        local, cases = local_gate(outdir)
    if a.all or a.bench:
        bench, lag = bench_blocks(outdir)
    if a.all or a.cloud:
        runs = cloud_matrix(outdir)
        agg = aggregate(runs, outdir)

    print(f"\n产物目录: {outdir}")
    print(json.dumps({"dir": str(outdir)}, ensure_ascii=False))


if __name__ == "__main__":
    main()
