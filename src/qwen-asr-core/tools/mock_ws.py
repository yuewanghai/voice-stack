#!/usr/bin/env python3
"""最小 WS 服务端，供 ABI 黑盒回归使用。

只实现测试需要的部分：握手、文本/二进制帧收发、ping/pong、close。
所有收到的东西以 JSON Lines 打到 stdout，供父进程断言。

用法：python3 mock_ws.py [--start-delay-ms 800] [--text 测试通过]
启动后第一行输出 {"ev":"listen","port":<port>}，端口由系统分配。
"""
import argparse
import base64
import hashlib
import json
import socket
import struct
import sys
import threading
import time

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
LOCK = threading.Lock()


def now_ms():
    return int(time.time() * 1000)


def log(obj):
    with LOCK:
        sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
        sys.stdout.flush()


def read_exact(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf


def send_frame(conn, opcode, payload):
    header = bytes([0x80 | opcode])
    n = len(payload)
    if n < 126:
        header += bytes([n])
    elif n < 65536:
        header += bytes([126]) + struct.pack(">H", n)
    else:
        header += bytes([127]) + struct.pack(">Q", n)
    conn.sendall(header + payload)


def _ignore_os_error(send, opcode, payload):
    """延迟 Pong 的定时器线程里发送；连接已关闭时静默忽略。"""
    try:
        send(opcode, payload)
    except OSError:
        pass


def handshake(conn):
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = conn.recv(4096)
        if not chunk:
            return False
        data += chunk
    key = ""
    for line in data.split(b"\r\n"):
        if line.lower().startswith(b"sec-websocket-key:"):
            key = line.split(b":", 1)[1].strip().decode()
    accept = base64.b64encode(
        hashlib.sha1((key + GUID).encode()).digest()
    ).decode()
    resp = (
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
    )
    conn.sendall(resp.encode())
    return True


def recv_frame(conn):
    hdr = read_exact(conn, 2)
    if not hdr:
        return None, None
    opcode = hdr[0] & 0x0F
    masked = hdr[1] & 0x80
    n = hdr[1] & 0x7F
    if n == 126:
        n = struct.unpack(">H", read_exact(conn, 2))[0]
    elif n == 127:
        n = struct.unpack(">Q", read_exact(conn, 8))[0]
    mask = read_exact(conn, 4) if masked else b"\x00\x00\x00\x00"
    body = read_exact(conn, n) if n else b""
    if body is None:
        return None, None
    if masked:
        body = bytes(b ^ mask[i % 4] for i, b in enumerate(body))
    return opcode, body


def text_msg(task_id, event, payload=None):
    msg = {"header": {"task_id": task_id, "event": event}}
    if payload is not None:
        msg["payload"] = payload
    return json.dumps(msg, ensure_ascii=False)


def serve_conn(conn, args, conn_id=1):
    if not handshake(conn):
        return
    log({"ev": "open", "conn": conn_id})
    send_lock = threading.Lock()

    def send(opcode, payload):
        # 多线程（延迟 Pong / 主读循环）共用同一 socket，必须串行化写入，避免帧交错。
        with send_lock:
            send_frame(conn, opcode, payload)

    task_id = None
    rx_bytes = 0
    ping_n = 0
    try:
        while True:
            opcode, body = recv_frame(conn)
            if opcode is None:
                break
            if opcode == 0x8:
                break
            if opcode == 0x9:
                # 保活探针：默认立即回 Pong；--no-pong 静默丢弃；--pong-delay-ms 延迟应答。
                ping_n += 1
                log({"ev": "ping", "conn": conn_id, "n": ping_n, "t": now_ms()})
                if getattr(args, "no_pong", False):
                    continue
                delay_ms = getattr(args, "pong_delay_ms", 0)
                if delay_ms > 0:
                    threading.Timer(
                        delay_ms / 1000.0,
                        lambda b=body: _ignore_os_error(send, 0xA, b),
                    ).start()
                else:
                    send(0xA, body)
                continue
            if opcode == 0xA:
                continue
            if opcode == 0x1:
                try:
                    msg = json.loads(body.decode("utf-8"))
                except Exception:
                    log({"ev": "bad_text"})
                    continue
                hdr = msg.get("header", {})
                action = hdr.get("action")
                task_id = hdr.get("task_id", task_id)
                log({"ev": "recv", "kind": "text", "action": action,
                     "task_id": task_id, "t": now_ms()})
                if action == "run-task":
                    delay = args.start_delay_ms / 1000.0
                    if delay > 0:
                        time.sleep(delay)
                    send(0x1, text_msg(task_id, "task-started").encode())
                    log({"ev": "sent", "event": "task-started", "task_id": task_id,
                         "t": now_ms()})
                    if getattr(args, "silent", False):
                        continue
                    if args.intermediate_count > 0:
                        for i in range(args.intermediate_count):
                            time.sleep(args.intermediate_interval_ms / 1000.0)
                            part = {
                                "sentence_id": 1,
                                "begin_time": i * 100,
                                "end_time": (i + 1) * 100,
                                "text": f"中间{i + 1}",
                                "sentence_begin": i == 0,
                                "sentence_end": False,
                            }
                            send(0x1, text_msg(
                                task_id, "result-generated",
                                {"output": {"sentence": part}, "usage": None}).encode())
                            log({"ev": "sent", "event": "intermediate", "i": i, "t": now_ms()})
                    if args.text:
                        if args.result_delay_ms > 0:
                            time.sleep(args.result_delay_ms / 1000.0)
                        sentence = {
                            "sentence_id": 1,
                            "begin_time": 0,
                            "end_time": 1000,
                            "text": args.text,
                            "sentence_begin": True,
                            "sentence_end": True,
                        }
                        payload = {"output": {"sentence": sentence}, "usage": None}
                        send(0x1, text_msg(task_id, "result-generated", payload).encode())
                        log({"ev": "sent", "event": "result-generated", "task_id": task_id,
                             "t": now_ms()})
                elif action == "finish-task":
                    send(0x1, text_msg(
                        task_id, "task-finished", {"usage": {"duration": 2000}}).encode())
                    log({"ev": "sent", "event": "task-finished", "task_id": task_id,
                         "t": now_ms()})
            elif opcode == 0x2:
                rx_bytes += len(body)
                if args.close_after_bytes and rx_bytes >= args.close_after_bytes:
                    # 发真正的 close 帧（带 code/reason），让客户端走 Incoming::Closed 分支；
                    # 直接 break 只会触发 TCP 断开（客户端看到 Closed(None)），测不到码归类。
                    code = int(getattr(args, "close_code", 1000) or 1000)
                    reason = (getattr(args, "close_reason", "") or "").encode()
                    try:
                        send(0x8, struct.pack(">H", code) + reason)
                    except OSError:
                        pass
                    log({"ev": "sent", "event": "forced-close", "bytes": rx_bytes,
                         "code": code, "reason": reason.decode(errors="ignore")})
                    # 先留 150 ms 让对端读到 close 帧再断开：立刻 break 会让客户端的
                    # 上行写先失败（Broken pipe），走成“网络错误→重连”，测不到码归类。
                    time.sleep(0.15)
                    break
                log({"ev": "recv", "kind": "binary", "bytes": len(body),
                     "task_id": task_id, "t": now_ms()})
    except OSError as e:
        log({"ev": "err", "error": f"{type(e).__name__}: {e}"})
    except Exception as e:
        log({"ev": "err", "error": f"{type(e).__name__}: {e}"})
    finally:
        try:
            conn.close()
        except OSError:
            pass
        log({"ev": "close"})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--start-delay-ms", type=int, default=0)
    ap.add_argument("--text", default="")
    ap.add_argument("--result-delay-ms", type=int, default=0)
    ap.add_argument("--silent", action="store_true",
                    help="task-started 之后不下发任何结果（验证静默不误判断连）")
    ap.add_argument("--intermediate-count", type=int, default=0)
    ap.add_argument("--intermediate-interval-ms", type=int, default=80)
    ap.add_argument("--close-after-bytes", type=int, default=0,
                    help="收到指定字节数后强制断链（故障注入）")
    ap.add_argument("--no-pong", action="store_true",
                    help="收到 Ping 不回 Pong（静默丢弃，用于验证保活判死）")
    ap.add_argument("--pong-delay-ms", type=int, default=0,
                    help="延迟指定毫秒再回 Pong（验证迟到 Pong 计数）")
    ap.add_argument("--close-code", type=int, default=1000,
                    help="--close-after-bytes 触发时发送的 close code（默认 1000）")
    ap.add_argument("--close-reason", default="",
                    help="--close-after-bytes 触发时发送的 close reason")
    ap.add_argument("--life", type=float, default=30.0, help="进程最长存活秒数")
    args = ap.parse_args()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(4)
    srv.settimeout(0.5)
    port = srv.getsockname()[1]
    sys.stdout.write(json.dumps({"ev": "listen", "port": port}) + "\n")
    sys.stdout.flush()

    deadline = time.time() + args.life
    conn_seq = 0
    while time.time() < deadline:
        try:
            conn, _ = srv.accept()
        except socket.timeout:
            continue
        conn_seq += 1
        threading.Thread(target=serve_conn, args=(conn, args, conn_seq), daemon=True).start()
    srv.close()


if __name__ == "__main__":
    main()
