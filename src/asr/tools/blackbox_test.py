#!/usr/bin/env python3
"""C ABI 黑盒回归：真正的进程外 WS mock + ctypes 驱动 libqwen_asr.so。

覆盖三条跨任务/握手期缺陷：
  1. 握手期喂音不丢（不得返回 1003，mock 应收到全部音频）
  2. 握手期收尾不丢（finish-task 必须在 task-started 之后到达）
  3. pending_finish 不跨任务（A 握手期 flush 后取消，B 不得被立刻 finish）

用法：
  python3 tools/blackbox_test.py --lib target/release/libqwen_asr.so.3
退出码 0 = 全过；非 0 = 有用例失败（逐条打印断言原因）。
"""
import argparse
import ctypes
import json
import os
import subprocess
import sys
import threading
import time

EVT_TASK_STARTED = 0
EVT_TASK_FINISHED = 1
EVT_TASK_FAILED = 2
EVT_CONN_LOST = 3
EVT_RECONNECTED = 4
EVT_SENTENCE_BEGIN = 5
EVT_INTERMEDIATE = 6
EVT_SENTENCE_FINAL = 7
EVT_AUDIO_BLOCK = 8
EVT_RMS = 9

EVT_NAMES = {
    0: "TASK_STARTED", 1: "TASK_FINISHED", 2: "TASK_FAILED", 3: "CONN_LOST",
    4: "RECONNECTED", 5: "SENTENCE_BEGIN", 6: "INTERMEDIATE", 7: "SENTENCE_FINAL",
    8: "AUDIO_BLOCK", 9: "RMS",
}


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


class Mock:
    def __init__(self, start_delay_ms=0, text="", silent=False,
                 intermediate_count=0, intermediate_interval_ms=80,
                 close_after_bytes=0, no_pong=False, pong_delay_ms=0, life=30.0,
                 close_code=1000, close_reason=""):
        extra = []
        if no_pong:
            extra.append("--no-pong")
        if pong_delay_ms:
            extra += ["--pong-delay-ms", str(pong_delay_ms)]
        if silent:
            extra.append("--silent")
        if intermediate_count:
            extra += ["--intermediate-count", str(intermediate_count),
                      "--intermediate-interval-ms", str(intermediate_interval_ms)]
        if close_after_bytes:
            extra += ["--close-after-bytes", str(close_after_bytes)]
        if close_code != 1000 or close_reason:
            extra += ["--close-code", str(close_code), "--close-reason", close_reason]
        self.proc = subprocess.Popen(
            [sys.executable, os.path.join(os.path.dirname(__file__), "mock_ws.py"),
             "--start-delay-ms", str(start_delay_ms), "--text", text,
             "--life", str(life)] + extra,
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1)
        self.lines = []
        self.lock = threading.Lock()
        self.port = None
        threading.Thread(target=self._reader, daemon=True).start()
        deadline = time.time() + 5
        while self.port is None and time.time() < deadline:
            time.sleep(0.02)
        if self.port is None:
            raise RuntimeError("mock_ws 未启动")

    def _reader(self):
        for line in self.proc.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            if obj.get("ev") == "listen":
                self.port = obj["port"]
                continue
            with self.lock:
                self.lines.append(obj)

    def log(self):
        with self.lock:
            return list(self.lines)

    def wait(self, pred, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            for obj in self.log():
                if pred(obj):
                    return obj
            time.sleep(0.02)
        return None

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.proc.kill()


class Session:
    def __init__(self, lib, port, frame_ms=128, extra_cfg=None):
        self.lib = lib
        self.events = []
        self.lock = threading.lock = threading.Lock()
        self.cb = CB(self._on_event)
        lib.qwen_asr_session_new.restype = ctypes.c_void_p
        self.h = lib.qwen_asr_session_new()
        if not self.h:
            raise RuntimeError("session_new 失败")
        cfg = json.dumps({
            "api_key": "test-key",
            "endpoint": f"ws://127.0.0.1:{port}/ws",
            "task_started_timeout_ms": 5000,
            "audio_frame_ms": frame_ms,
        })
        if extra_cfg:
            cfg_dict = json.loads(cfg)
            cfg_dict.update(extra_cfg)
            cfg = json.dumps(cfg_dict)
        rc = lib.qwen_asr_session_configure(ctypes.c_void_p(self.h), cfg.encode())
        if rc != 0:
            raise RuntimeError(f"configure rc={rc}")
        rc = lib.qwen_asr_session_set_callback(ctypes.c_void_p(self.h), self.cb, None)
        if rc != 0:
            raise RuntimeError(f"set_callback rc={rc}")

    def _on_event(self, _ud, ev_ptr):
        ev = ev_ptr.contents
        with self.lock:
            self.events.append({
                "type": ev.type,
                "name": EVT_NAMES.get(ev.type, str(ev.type)),
                "text": ev.text.decode("utf-8", "replace") if ev.text else "",
                "error": (ev.error_code or b"").decode() if ev.error_code else "",
                "sample_begin": ev.sample_begin,
                "sample_end": ev.sample_end,
                "level": ev.level_permille,
                "t": int(time.time() * 1000),
            })

    def wait_event(self, etype, timeout, pred=None):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.lock:
                for e in self.events:
                    if e["type"] == etype and (pred is None or pred(e)):
                        return e
            time.sleep(0.02)
        return None

    def feed(self, data, rate=16000, channels=1):
        return self.lib.qwen_asr_session_feed_pcm_ex(
            ctypes.c_void_p(self.h), data, ctypes.c_size_t(len(data)),
            ctypes.c_uint32(rate), ctypes.c_uint32(channels))

    def feed_frame(self, data):
        return self.lib.qwen_asr_session_feed_pcm_frame(
            ctypes.c_void_p(self.h), data, ctypes.c_size_t(len(data)))

    def start(self):
        return self.lib.qwen_asr_session_start_task(ctypes.c_void_p(self.h))

    def flush(self):
        return self.lib.qwen_asr_session_flush_and_finish(ctypes.c_void_p(self.h))

    def cancel(self):
        return self.lib.qwen_asr_session_cancel(ctypes.c_void_p(self.h))

    def reset(self):
        return self.lib.qwen_asr_session_reset(ctypes.c_void_p(self.h))

    def free(self):
        self.lib.qwen_asr_session_free(ctypes.c_void_p(self.h))


def feed_audio(sess, seconds, rate=16000, chunk_ms=100, pace=True):
    chunk = bytearray(int(rate * 2 * chunk_ms / 1000))
    n = int(seconds * 1000 / chunk_ms)
    rcs = []
    for _ in range(n):
        rcs.append(sess.feed(bytes(chunk), rate=rate))
        if pace:
            time.sleep(chunk_ms / 1000.0)
    return rcs


def case1(lib):
    mock = Mock(start_delay_ms=800, text="")
    sess = Session(lib, mock.port)
    try:
        rc = sess.start()
        assert rc == 0, f"start_task rc={rc}"
        rcs = feed_audio(sess, 2.0, pace=False)
        bad = [r for r in rcs if r != 0]
        assert not bad, f"握手期喂音出现非 0 返回：{bad[:3]}（1003 即丢音）"
        assert sess.wait_event(EVT_TASK_STARTED, 3) is not None, "未收到 TASK_STARTED"
        time.sleep(1.2)
        total = sum(o["bytes"] for o in mock.log() if o.get("kind") == "binary")
        assert total >= 60000, f"mock 只收到 {total} 字节，预期 ≥60000"
        return f"OK 喂入 2.0 s / mock 收到 {total} 字节 / 无 1003"
    finally:
        sess.free()
        mock.stop()


def case2(lib):
    mock = Mock(start_delay_ms=800, text="握手收尾")
    sess = Session(lib, mock.port)
    try:
        rc = sess.start()
        assert rc == 0, f"start_task rc={rc}"
        rc = sess.flush()          # 握手期立刻收尾
        assert rc == 0, f"握手期 flush rc={rc}（1003 即缺陷复现）"
        started = mock.wait(lambda o: o.get("event") == "task-started", 3)
        assert started is not None, "task-started 未发出"
        fin = mock.wait(lambda o: o.get("action") == "finish-task", 3)
        assert fin is not None, "握手期 flush 后 mock 未收到 finish-task（收尾被吞）"
        assert fin["t"] >= started["t"], (
            f"finish-task({fin['t']}) 早于 task-started({started['t']})，顺序错误")
        assert sess.wait_event(EVT_TASK_FINISHED, 3) is not None, "未收到 TASK_FINISHED"
        return (f"OK task-started→finish-task 间隔 {fin['t'] - started['t']} ms，"
                f"TASK_FINISHED 已到")
    finally:
        sess.free()
        mock.stop()


def case3(lib):
    mock = Mock(start_delay_ms=300, text="第二任务")
    sess = Session(lib, mock.port)
    try:
        rc = sess.start()
        assert rc == 0, f"A start rc={rc}"
        rc = sess.flush()          # A 握手期松手 → pending_finish
        assert rc == 0, f"A 握手期 flush rc={rc}"
        time.sleep(0.05)
        rc = sess.cancel()
        assert rc == 0, f"A cancel rc={rc}"
        time.sleep(0.1)
        rc = sess.start()          # B 紧接着开始
        assert rc == 0, f"B start rc={rc}（1003 说明会话未回到可用态）"
        started_b = mock.wait(lambda o: o.get("event") == "task-started"
                              and o.get("task_id") == last_task_id(mock), 3)
        assert started_b is not None, "B 未收到 task-started"
        # B 不得被 A 的 pending_finish 立刻收尾
        time.sleep(0.5)
        fins = [o for o in mock.log() if o.get("action") == "finish-task"]
        assert not fins, f"B 被立刻 finish（收到 {len(fins)} 次 finish-task）"
        final = sess.wait_event(EVT_SENTENCE_FINAL, 3,
                                pred=lambda e: "第二任务" in e["text"])
        assert final is not None, "B 未出字（挂起收尾或状态污染）"
        return f"OK B 正常 started、未被 finish、出字：{final['text']}"
    finally:
        sess.free()
        mock.stop()


def case4(lib):
    """3.0.3：RMS/AUDIO_BLOCK 事件、样本轴与 get_input_info。"""
    class InputInfo(ctypes.Structure):
        _fields_ = [
            ("struct_size", ctypes.c_uint32),
            ("input_rate", ctypes.c_uint32),
            ("input_channels", ctypes.c_uint32),
            ("out_rate", ctypes.c_uint32),
            ("frame_ms", ctypes.c_uint32),
            ("block_samples", ctypes.c_uint32),
            ("resample_latency_samples", ctypes.c_uint32),
            ("reserved0", ctypes.c_uint32),
        ]

    m = Mock(start_delay_ms=0, text="事件测试")
    try:
        sess = Session(lib, m.port, extra_cfg={"emit_audio_blocks": True, "rms_emit_ms": 32})
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        rcs = feed_audio(sess, 1.0)
        assert all(rc == 0 for rc in rcs), f"喂入返回非 0：{rcs}"
        assert sess.flush() == 0, "flush 非 0"
        assert sess.wait_event(EVT_TASK_FINISHED, 5), "未收到 TASK_FINISHED"
        time.sleep(0.3)
        with sess.lock:
            blocks = [e for e in sess.events if e["type"] == EVT_AUDIO_BLOCK]
            rms = [e for e in sess.events if e["type"] == EVT_RMS]
        # 3.0.4 首块 64 ms：1 s 约 9–10 块（2 短块 + 余下 128 ms + 尾块）。
        assert 8 <= len(blocks) <= 10, f"块事件数 {len(blocks)}"
        assert len(rms) >= 25, f"RMS 事件数 {len(rms)}"
        prev = 0
        for b in blocks:
            assert b["sample_end"] > b["sample_begin"] >= prev, f"块样本轴不单调：{b}"
            prev = b["sample_end"]
        assert all(0 <= e["level"] <= 1000 for e in rms), "RMS 电平越界"

        info = InputInfo()
        info.struct_size = ctypes.sizeof(InputInfo)
        rc = lib.qwen_asr_session_get_input_info(ctypes.c_void_p(sess.h), ctypes.byref(info))
        assert rc == 0, f"get_input_info rc={rc}"
        assert info.struct_size == 32, f"info 尺寸 {info.struct_size}"
        assert info.input_rate == 16000 and info.input_channels == 1, f"输入格式 {info.input_rate}/{info.input_channels}"
        assert info.out_rate == 16000 and info.frame_ms == 128 and info.block_samples == 2048, "输出格式不符"
        sess.free()
        return f"块 {len(blocks)} 条 / RMS {len(rms)} 条 / info {info.input_rate}Hz×{info.input_channels}→{info.out_rate}Hz/{info.frame_ms}ms"
    finally:
        m.stop()


def case5(lib):
    """3.0.4：服务端静默不应被 idle_timeout 误判断连。"""
    m = Mock(start_delay_ms=0, text="", silent=True)
    try:
        sess = Session(lib, m.port, extra_cfg={"idle_timeout_ms": 1000})
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        assert all(rc == 0 for rc in feed_audio(sess, 1.0)), "喂入返回非 0"
        time.sleep(3.5)   # 远超 2×idle（2000 ms），期间服务端零消息
        with sess.lock:
            lost = [e for e in sess.events if e["type"] == EVT_CONN_LOST]
            state = sess.states() if hasattr(sess, "states") else None
        assert not lost, f"静默期被误判断连：{lost[:1]}"
        assert sess.flush() == 0, "静默后 flush 非 0（会话已被判死）"
        assert sess.wait_event(EVT_TASK_FINISHED, 3), "静默后收尾未完成"
        return f"OK 静默 3.5 s 无 CONN_LOST，收尾正常（state={state}）"
    finally:
        sess.free()
        m.stop()


def case6(lib):
    """3.0.4：intermediate_emit_ms 节流，同句只留最新。"""
    m = Mock(start_delay_ms=0, text="节流终句", intermediate_count=10,
             intermediate_interval_ms=40)
    try:
        sess = Session(lib, m.port, extra_cfg={"intermediate_emit_ms": 150})
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        assert all(rc == 0 for rc in feed_audio(sess, 1.0, chunk_ms=50)), "喂入返回非 0"
        assert sess.flush() == 0, "flush 非 0"
        assert sess.wait_event(EVT_SENTENCE_FINAL, 5), "未收到 final"
        time.sleep(0.3)
        with sess.lock:
            partials = [e for e in sess.events if e["type"] == EVT_INTERMEDIATE]
            finals = [e for e in sess.events if e["type"] == EVT_SENTENCE_FINAL]
        assert 0 < len(partials) < 10, f"节流后 partial 仍为 {len(partials)} 条"
        assert len(finals) == 1, f"final 条数异常：{len(finals)}"
        return f"OK 服务端 10 条 partial → 宿主收到 {len(partials)} 条，final 1 条"
    finally:
        sess.free()
        m.stop()


def case7(lib):
    """3.0.4 故障注入：任务中链路被对端掐断，必须上抛 CONN_LOST 而非静默。"""
    m = Mock(start_delay_ms=0, text="", silent=True, close_after_bytes=16384)
    try:
        sess = Session(lib, m.port)
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        # 断链后 feed 返回 1003 属正常拒绝，不作断言；关键是 CONN_LOST 必须到。
        feed_audio(sess, 1.0, chunk_ms=64, pace=True)
        lost = sess.wait_event(EVT_CONN_LOST, 4)
        assert lost is not None, "对端断链后 4 s 内未收到 CONN_LOST"
        return f"OK 断链后收到 CONN_LOST：{lost.get('error') or '(无 reason)'}"
    finally:
        sess.free()
        m.stop()



class Stats(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("reserved0", ctypes.c_uint32),
        ("frames_submitted", ctypes.c_uint64),
        ("frames_buffered", ctypes.c_uint64),
        ("frames_sent", ctypes.c_uint64),
        ("queue_dropped", ctypes.c_uint64),
        ("queue_rejected", ctypes.c_uint64),
        ("channel_full", ctypes.c_uint64),
        ("queue_depth", ctypes.c_uint64),
        ("last_task_audio_ms", ctypes.c_int64),
        ("input_samples_native", ctypes.c_uint64),
        ("output_samples_16k", ctypes.c_uint64),
        ("blocks_emitted", ctypes.c_uint64),
        ("frames_aggregated", ctypes.c_uint64),
        ("resample_us_total", ctypes.c_uint64),
        ("resample_us_max", ctypes.c_uint64),
        ("input_format_changes", ctypes.c_uint64),
        ("intermediates_coalesced", ctypes.c_uint64),
        ("pong_late_count", ctypes.c_uint64),
        ("reserved", ctypes.c_uint64 * 1),
    ]


def read_stats(lib, sess):
    st = Stats()
    st.struct_size = ctypes.sizeof(Stats)
    rc = lib.qwen_asr_session_get_stats(ctypes.c_void_p(sess.h), ctypes.byref(st))
    assert rc == 0, f"get_stats rc={rc}"
    assert st.struct_size == 152, f"stats 尺寸 {st.struct_size}"
    return st


def read_last_error(lib, sess):
    buf = ctypes.create_string_buffer(512)
    rc = lib.qwen_asr_session_last_error(ctypes.c_void_p(sess.h), buf, len(buf))
    assert rc >= 0, f"last_error rc={rc}"
    return buf.value.decode("utf-8", "replace")


def case8(lib):
    """3.0.5：Pong 失步 → CONN_LOST → 退避重连 → 重连后新任务可用。"""
    m = Mock(text="重连后", no_pong=True, life=30.0)
    sess = Session(lib, m.port, extra_cfg={
        "ping_interval_ms": 4000, "pong_timeout_ms": 3000,
        "auto_reconnect": True, "reconnect_max_attempts": 3,
    })
    try:
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        t0 = time.time()
        lost = sess.wait_event(EVT_CONN_LOST, 12)
        assert lost is not None, "不回 Pong 后 12 s 内未收到 CONN_LOST"
        detect = (time.time() - t0) * 1000
        assert 6000 <= detect <= 8500, f"判死延迟 {detect:.0f} ms，预期 7000±1500（4 s Ping + 3 s 窗口）"
        assert "Pong" in (lost.get("error") or "") or "Pong" in read_last_error(lib, sess), "断链原因不是 Pong 失步"
        rec = sess.wait_event(EVT_RECONNECTED, 8)
        assert rec is not None, "CONN_LOST 后 8 s 内未重连"
        opens = [o for o in m.log() if o.get("ev") == "open"]
        assert len(opens) >= 2, f"mock 仅看到 {len(opens)} 条连接，未真正重建"
        assert sess.reset() == 0, "reset 非 0"
        assert sess.start() == 0, "重连后 start_task 非 0"
        # mock 默认每连接都回 task-started 与 text；重连后仍须能出字。
        final = sess.wait_event(EVT_SENTENCE_FINAL, 6, pred=lambda e: "重连后" in e["text"])
        assert final is not None, "重连后新任务未出字"
        stats = read_stats(lib, sess)
        return (f"OK 判死 {detect:.0f} ms（窗口 3000/Ping 4000）/ 重连 {len(opens)} 条 / "
                f"重连后出字 / pong_late={stats.pong_late_count}")
    finally:
        sess.free()
        m.stop()


def case9(lib):
    """3.0.5：正常 Pong 下长窗口不误杀，pong_late_count 保持 0。"""
    m = Mock(text="", silent=True, life=30.0)
    sess = Session(lib, m.port, extra_cfg={
        "ping_interval_ms": 4000, "pong_timeout_ms": 3000,
        "auto_reconnect": False,
    })
    try:
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        time.sleep(12)
        with sess.lock:
            lost = [e for e in sess.events if e["type"] == EVT_CONN_LOST]
        assert not lost, f"正常 Pong 下被误判：{lost[:1]}"
        stats = read_stats(lib, sess)
        assert stats.pong_late_count == 0, f"pong_late_count={stats.pong_late_count}，应为 0"
        pings = [o for o in m.log() if o.get("ev") == "ping"]
        assert len(pings) >= 2, f"12 s 内仅 {len(pings)} 次 Ping（4 s 间隔应有 ≥2）"
        return f"OK 12 s 无 CONN_LOST / Ping {len(pings)} 次 / pong_late=0"
    finally:
        sess.free()
        m.stop()


def case10(lib):
    """3.0.5：Pong 迟到（>5 s 但在窗口内）不判死，且计入 pong_late_count。"""
    m = Mock(text="", silent=True, pong_delay_ms=5200, life=30.0)
    sess = Session(lib, m.port, extra_cfg={
        "ping_interval_ms": 8000, "pong_timeout_ms": 6000,
        "auto_reconnect": False,
    })
    try:
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        time.sleep(13.5)   # 首个 Ping 8 s + 5.2 s 延迟 = 13.2 s 收到 Pong
        with sess.lock:
            lost = [e for e in sess.events if e["type"] == EVT_CONN_LOST]
        assert not lost, "迟到 5.2 s 的 Pong 被误判失步"
        stats = read_stats(lib, sess)
        assert stats.pong_late_count >= 1, f"pong_late_count={stats.pong_late_count}，迟到 Pong 未计数"
        return f"OK 5.2 s 迟到 Pong 未判死 / pong_late={stats.pong_late_count}"
    finally:
        sess.free()
        m.stop()


def case11(lib):
    """3.0.5：上行发送即失败必须立即断链，不得等 Pong 窗口（Ping 30 s 作反证）。"""
    m = Mock(text="", silent=True, close_after_bytes=1024, life=20.0)
    sess = Session(lib, m.port, extra_cfg={
        "ping_interval_ms": 30000, "pong_timeout_ms": 15000,
        "auto_reconnect": False,
    })
    try:
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        t0 = time.time()
        feed_audio(sess, 1.0, chunk_ms=64, pace=True)
        lost = sess.wait_event(EVT_CONN_LOST, 4)
        assert lost is not None, "发送失败后 4 s 内未收到 CONN_LOST"
        detect = (time.time() - t0) * 1000
        assert detect <= 3500, f"发送失败判定耗时 {detect:.0f} ms，超过 3.5 s（疑似走了 Pong 路径）"
        err = read_last_error(lib, sess)
        assert "Pong" not in err, f"发送失败被误记为 Pong 失步：{err}"
        return f"OK 发送失败 {detect:.0f} ms 内断链 / 原因不含 Pong：{err[:60]}"
    finally:
        sess.free()
        m.stop()


def case12(lib):
    """3.0.5：Ping 禁用时 Pong 窗口不参与判定。"""
    m = Mock(text="", silent=True, no_pong=True, life=20.0)
    sess = Session(lib, m.port, extra_cfg={
        "ping_interval_ms": 0, "pong_timeout_ms": 3000,
        "auto_reconnect": False,
    })
    try:
        assert sess.start() == 0, "start_task 非 0"
        assert sess.wait_event(EVT_TASK_STARTED, 3), "未收到 TASK_STARTED"
        time.sleep(6)
        with sess.lock:
            lost = [e for e in sess.events if e["type"] == EVT_CONN_LOST]
        assert not lost, "Ping 禁用时仍因 Pong 缺失判死"
        pings = [o for o in m.log() if o.get("ev") == "ping"]
        assert not pings, f"Ping 禁用却发出 {len(pings)} 次 Ping"
        return "OK Ping 禁用 6 s 无 CONN_LOST / 未发 Ping"
    finally:
        sess.free()
        m.stop()


def last_task_id(mock):
    ids = [o.get("task_id") for o in mock.log()
           if o.get("action") == "run-task" and o.get("task_id")]
    return ids[-1] if ids else None


def case13(lib):
    """帧长契约：128 ms 档整帧 = 4096 B；错长度必须 1002，且不得上行。"""
    mock = Mock(start_delay_ms=200, text="")
    sess = Session(lib, mock.port, frame_ms=128, extra_cfg={"auto_reconnect": False})
    try:
        assert sess.start() == 0, "start_task 失败"
        assert sess.wait_event(EVT_TASK_STARTED, 5) is not None, "未收到 task-started"
        rc_bad = sess.feed_frame(bytes(3000))
        assert rc_bad == 1002, f"错帧长应返回 1002，实际 {rc_bad}"
        rc_ok = sess.feed_frame(bytes(4096))
        assert rc_ok == 0, f"整帧应被接受，实际 {rc_ok}"
        time.sleep(0.4)
        n = sum(o["bytes"] for o in mock.log() if o.get("kind") == "binary")
        assert n == 4096, f"只应有整帧上行 4096 B，实际 {n} B"
        return "3000 B→1002；4096 B→上行 1 帧"
    finally:
        sess.free()
        mock.stop()


def case14(lib):
    """close 1009 一次即 fatal：不重连，TaskFailed 带 CLOSE_1009。"""
    mock = Mock(start_delay_ms=0, text="", close_after_bytes=8192,
                close_code=1009, close_reason="message too big")
    sess = Session(lib, mock.port, frame_ms=128,
                   extra_cfg={"auto_reconnect": True, "reconnect_max_attempts": 3})
    try:
        assert sess.start() == 0, "start_task 失败"
        assert sess.wait_event(EVT_TASK_STARTED, 5) is not None, "未收到 task-started"
        for _ in range(2):
            rc = sess.feed_frame(bytes(4096))
            assert rc == 0, f"整帧上行应被接受，实际 {rc}"
            time.sleep(0.03)
        ev = sess.wait_event(EVT_TASK_FAILED, 6)
        assert ev is not None, "未收到 TASK_FAILED"
        assert ev["error"] == "CLOSE_1009", f"失败码应为 CLOSE_1009，实际 {ev['error']}"
        time.sleep(0.5)
        opens = [o for o in mock.log() if o.get("ev") == "open"]
        assert len(opens) == 1, f"fatal 后不应重连，实际建链 {len(opens)} 次"
        return "close 1009 → TASK_FAILED(CLOSE_1009)，建链 1 次"
    finally:
        sess.free()
        mock.stop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lib", default="target/release/libqwen_asr.so.3")
    ap.add_argument("--slow", action="store_true",
                    help="追加运行 3.0.5 保活功能验证组（约 45 s）")
    args = ap.parse_args()
    if not os.path.exists(args.lib):
        print(f"库不存在：{args.lib}", file=sys.stderr)
        return 2
    lib = ctypes.CDLL(os.path.abspath(args.lib))
    lib.qwen_asr_session_feed_pcm_ex.argtypes = [
        ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t,
        ctypes.c_uint32, ctypes.c_uint32]
    lib.qwen_asr_session_feed_pcm_frame.argtypes = [
        ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.qwen_asr_session_start_task.restype = ctypes.c_int
    lib.qwen_asr_session_flush_and_finish.restype = ctypes.c_int
    lib.qwen_asr_session_cancel.restype = ctypes.c_int
    lib.qwen_asr_session_reset.restype = ctypes.c_int
    lib.qwen_asr_session_get_input_info.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    lib.qwen_asr_session_get_input_info.restype = ctypes.c_int
    lib.qwen_asr_session_get_stats.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    lib.qwen_asr_session_get_stats.restype = ctypes.c_int
    lib.qwen_asr_session_last_error.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.qwen_asr_session_last_error.restype = ctypes.c_int

    cases = [("握手期喂音", case1), ("握手期收尾", case2), ("pending 不跨任务", case3),
             ("事件与输入信息", case4), ("静默不误判", case5), ("中间结果节流", case6), ("中途断链", case7),
             ("帧长契约", case13), ("close 1009 判死", case14)]
    if args.slow:
        cases += [("保活判死与重连", case8), ("正常 Pong 不误杀", case9),
                  ("迟到 Pong 计数", case10), ("发送失败立即断链", case11),
                  ("Ping 禁用不判死", case12)]
    failures = 0
    for name, fn in cases:
        try:
            print(f"[{name}] {fn(lib)}")
        except AssertionError as e:
            failures += 1
            print(f"[{name}] FAIL: {e}")
        except Exception as e:
            failures += 1
            print(f"[{name}] ERROR: {type(e).__name__}: {e}")
    print(f"结果：{'全部通过' if failures == 0 else f'{failures} 条失败'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
