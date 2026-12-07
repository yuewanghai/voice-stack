#!/usr/bin/env python3
"""真云上行倍率探针（3.0.6 A-09）：按 N× 实时把整帧音频推给 DashScope，
记录被拒绝的时机与对端 close 码，用于给 `flush_catchup_x` 定默认。

用法：
  QWEN_ASR_API_KEY=sk-... python3 tools/cloud_rate_probe.py \
      --raw /tmp/bench_all.raw --x 2 --frame-ms 128 --seconds 8

输出一行 JSON（含 sent/elapsed/close 码/last_error/stats），便于批量跑 2×/3×/5× 后横向对比。
只做“客户端视角”的观测：服务端到底按什么阈值拒绝属黑盒，脚本不假设原因。
"""
import argparse
import ctypes
import json
import os
import sys
import threading
import time

EVT_TASK_FAILED = 2


class Event(ctypes.Structure):
    _fields_ = [
        ("type", ctypes.c_int),
        ("sentence_id", ctypes.c_uint64),
        ("text", ctypes.c_char_p),
        ("begin_ms", ctypes.c_int64),
        ("end_ms", ctypes.c_int64),
        ("error_code", ctypes.c_char_p),
        ("error_msg", ctypes.c_char_p),
        ("sample_begin", ctypes.c_uint64),
        ("sample_end", ctypes.c_uint64),
        ("level_permille", ctypes.c_uint32),
        ("reserved1", ctypes.c_uint32),
    ]


CB = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.POINTER(Event))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lib", default="target/release/libqwen_asr.so.3")
    ap.add_argument("--raw", required=True, help="16 kHz / 单声道 / s16le 原始 PCM")
    ap.add_argument("--x", type=float, default=2.0, help="上行倍率（相对实时）")
    ap.add_argument("--frame-ms", type=int, default=128, choices=[100, 128, 160, 192])
    ap.add_argument("--seconds", type=float, default=8.0, help="最多推送多少秒音频")
    ap.add_argument("--endpoint", default="wss://dashscope.aliyuncs.com/api-ws/v1/inference")
    ap.add_argument("--idle-ms", type=int, default=0, help="覆盖 idle_timeout_ms（探点用）")
    ap.add_argument("--no-intermediate", action="store_true",
                    help="关闭中间结果（默认开启，与 ctrl_talk 一致）")
    ap.add_argument("--trace", action="store_true", help="输出事件时间线（相对 t0）")
    args = ap.parse_args()

    key = os.environ.get("QWEN_ASR_API_KEY", "").strip()
    if not key:
        print(json.dumps({"error": "缺少 QWEN_ASR_API_KEY"}, ensure_ascii=False))
        return 2

    data = open(args.raw, "rb").read()
    frame_bytes = args.frame_ms * 32
    frames = [data[i:i + frame_bytes] for i in range(0, len(data) - frame_bytes + 1, frame_bytes)]
    limit = int(args.seconds * 1000 / args.frame_ms)
    frames = frames[:limit]

    lib = ctypes.CDLL(os.path.abspath(args.lib))
    lib.qwen_asr_session_new.restype = ctypes.c_void_p
    lib.qwen_asr_session_feed_pcm_frame.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
    for fn in ("qwen_asr_session_start_task", "qwen_asr_session_flush_and_finish",
               "qwen_asr_session_free", "qwen_asr_session_configure", "qwen_asr_session_set_callback"):
        getattr(lib, fn).restype = ctypes.c_int
    lib.qwen_asr_session_last_error.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.qwen_asr_session_get_stats.argtypes = [ctypes.c_void_p, ctypes.c_void_p]

    events = []
    lock = threading.Lock()

    def on_event(_ud, ev_ptr):
        ev = ev_ptr.contents
        with lock:
            events.append({
                "type": ev.type,
                "code": (ev.error_code or b"").decode("utf-8", "replace"),
                "msg": (ev.error_msg or b"").decode("utf-8", "replace"),
                "t": time.time(),
            })

    cb = CB(on_event)
    h = lib.qwen_asr_session_new()
    cfg = json.dumps({
        "api_key": key,
        "endpoint": args.endpoint,
        "audio_frame_ms": args.frame_ms,
        "auto_reconnect": False,
        "ping_interval_ms": 30000,
        "pong_timeout_ms": 15000,
        "task_started_timeout_ms": 5000,
        **({"idle_timeout_ms": args.idle_ms} if args.idle_ms else {}),
        "intermediate_result_enabled": not args.no_intermediate,
    })
    assert lib.qwen_asr_session_configure(ctypes.c_void_p(h), cfg.encode()) == 0, "configure 失败"
    lib.qwen_asr_session_set_callback(ctypes.c_void_p(h), cb, None)

    t0 = time.time()
    assert lib.qwen_asr_session_start_task(ctypes.c_void_p(h)) == 0, "start_task 失败"
    sent = 0
    rejected = None
    interval = (args.frame_ms / 1000.0) / args.x
    # 前 3 帧不等节拍，模拟“按键即灌”的最坏突发；之后按 N× 节拍。
    for i, fr in enumerate(frames):
        rc = lib.qwen_asr_session_feed_pcm_frame(ctypes.c_void_p(h), fr, ctypes.c_size_t(len(fr)))
        if rc != 0:
            rejected = {"index": i, "rc": rc}
            break
        sent += 1
        if i >= 2:
            target = t0 + i * interval
            lag = target - time.time()
            if lag > 0:
                time.sleep(lag)
    elapsed = time.time() - t0
    # 必须收尾：不发 finish-task，服务端不会吐 final，也看不到它是否拒绝（实测 1× 也会“静默”）。
    lib.qwen_asr_session_flush_and_finish(ctypes.c_void_p(h))
    # 等终态：TASK_FINISHED(1) 或 TASK_FAILED(2)，最多 12 s。
    deadline = time.time() + 12
    while time.time() < deadline:
        with lock:
            if any(e["type"] in (1, 2) for e in events):
                break
        time.sleep(0.05)
    settle = time.time() - t0
    buf = ctypes.create_string_buffer(512)
    lib.qwen_asr_session_last_error(ctypes.c_void_p(h), buf, 512)
    last_error = buf.value.decode("utf-8", "replace")
    with lock:
        fails = [e for e in events if e["type"] == EVT_TASK_FAILED]
        types = {}
        for e in events:
            types[e["type"]] = types.get(e["type"], 0) + 1

    out = {
        "x": args.x,
        "frame_ms": args.frame_ms,
        "seconds": round(sent * args.frame_ms / 1000.0, 2),
        "frames_sent": sent,
        "elapsed_s": round(elapsed, 2),
        "settle_s": round(settle, 2),
        "rejected_on_feed": rejected,
        "task_failed": fails[:2],
        "event_types": types,
        "timeline": [{"dt": round(e["t"] - t0, 2), "type": e["type"],
                      "code": e["code"], "msg": e["msg"][:60]} for e in events] if args.trace else None,
        "last_error": last_error,
    }
    print(json.dumps(out, ensure_ascii=False))
    lib.qwen_asr_session_free(ctypes.c_void_p(h))
    return 0


if __name__ == "__main__":
    sys.exit(main())
