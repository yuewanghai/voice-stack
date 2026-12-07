#!/usr/bin/env python3
"""长稳循环：反复 start → 喂音 → flush → final，统计失败率与时延漂移。

用法：python3 tools/soak_test.py --lib target/release/libqwen_asr.so.3 --cycles 30
"""
import argparse
import ctypes
import os
import sys
import time

sys.path.insert(0, os.path.dirname(__file__))
from blackbox_test import (EVT_SENTENCE_FINAL, EVT_TASK_STARTED, Mock, Session,
                           feed_audio)


def rss_kb(pid):
    try:
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return -1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lib", default="target/release/libqwen_asr.so.3")
    ap.add_argument("--cycles", type=int, default=30)
    args = ap.parse_args()

    lib = ctypes.CDLL(os.path.abspath(args.lib))
    ok = 0
    handshakes, ftls = [], []
    for i in range(args.cycles):
        m = Mock(start_delay_ms=150, text=f"第{i + 1}轮")
        sess = Session(lib, m.port)
        t0 = time.time()
        try:
            if sess.start() != 0:
                raise AssertionError("start_task 非 0")
            if not sess.wait_event(EVT_TASK_STARTED, 3):
                raise AssertionError("无 TASK_STARTED")
            handshakes.append((time.time() - t0) * 1000)
            rcs = feed_audio(sess, 0.6, chunk_ms=60)
            if any(rc != 0 for rc in rcs):
                raise AssertionError(f"喂入返回非 0：{rcs}")
            if sess.flush() != 0:
                raise AssertionError("flush 非 0")
            if not sess.wait_event(EVT_SENTENCE_FINAL, 5):
                raise AssertionError("5 s 内无 final")
            ftls.append((time.time() - t0) * 1000)
            ok += 1
            print(f"[{i + 1}/{args.cycles}] OK handshake={handshakes[-1]:.0f}ms "
                  f"final={ftls[-1]:.0f}ms rss={rss_kb(os.getpid())}KB")
        except AssertionError as e:
            print(f"[{i + 1}/{args.cycles}] FAIL: {e}")
        finally:
            sess.free()
            m.stop()

    n = max(1, len(ftls))
    print(f"\n完成 {args.cycles} 轮：成功 {ok}，失败 {args.cycles - ok}；"
          f"握手 p50≈{sorted(handshakes)[len(handshakes)//2]:.0f}ms，"
          f"final p50≈{sorted(ftls)[len(ftls)//2]:.0f}ms，RSS={rss_kb(os.getpid())}KB")
    return 0 if ok == args.cycles else 1


if __name__ == "__main__":
    sys.exit(main())
