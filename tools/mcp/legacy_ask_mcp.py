#!/usr/bin/env python3
"""ask-gateway 的 MCP server（stdio，JSON-RPC 2.0）。

不依赖 mcp SDK：MCP 的 stdio 传的是逐行 JSON-RPC，最小实现就这几类报文：
  initialize / tools/list / tools/call / ping。
工具调用转发给 askd 的 Unix socket；askd 没起时自动拉起一次。

用法（给 CLI 的 MCP 配置，一般是 JSON）：
  {"mcpServers":{"ask-gateway":{"command":"python3",
     "args":["<repo>/tools/mcp/ask_mcp.py"]}}}
"""
import json
import os
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ASKD = os.path.join(os.path.dirname(HERE), "askd", "askd.py")
SOCK = os.environ.get("ASKD_SOCK", f"/run/user/{os.getuid()}/askd.sock")

TOOLS = [
    {
        "name": "ask",
        "description": "向用户弹一次结构化提问并等待作答。阻塞；超时返回 status=timeout。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "headline": {"type": "string", "description": "问题标题，一句话"},
                "detail": {"type": "string", "description": "补充说明，可空"},
                "mode": {"type": "string", "enum": ["choice", "confirm", "multi", "text", "mixed"]},
                "blocks": {"type": "array", "items": {"type": "object"},
                           "description": "选择类题目的候选块，如 choice_cards"},
                "level": {"type": "string", "enum": ["L0", "L1", "L2", "L3"]},
                "timeout_s": {"type": "integer"},
                "default": {"type": "string", "description": "超时后是否按默认值继续；空则超时=未答"},
                "gate": {"type": "string", "enum": ["none", "ack"]},
                "allow_unsure": {"type": "boolean"}
            },
            "required": ["headline"]
        }
    },
    {"name": "notify", "description": "只喊人不提问（提示音）。",
     "inputSchema": {"type": "object", "properties": {
         "text": {"type": "string"}, "level": {"type": "string"}}, "required": ["text"]}},
    {"name": "pending", "description": "列出待答问题。",
     "inputSchema": {"type": "object", "properties": {}}},
    {"name": "health", "description": "宿主健康状态。",
     "inputSchema": {"type": "object", "properties": {}}},
]


def rpc(method, params, rid):
    return {"jsonrpc": "2.0", "id": rid, "result": result_for(method, params)}


def result_for(method, params):
    if method == "initialize":
        return {"protocolVersion": "2024-11-05",
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "ask-gateway", "version": "0.1"}}
    if method == "tools/list":
        return {"tools": TOOLS}
    if method == "ping":
        return {}
    if method == "tools/call":
        return call_tool(params or {})
    return {}


def ensure_daemon():
    if os.path.exists(SOCK):
        try:
            s = socket.socket(socket.AF_UNIX)
            s.connect(SOCK)
            s.close()
            return True
        except Exception:
            pass
    os.makedirs(os.path.dirname(SOCK), exist_ok=True)
    env = dict(os.environ, ASKD_SOCK=SOCK)
    subprocess.Popen([sys.executable, ASKD, "--daemon"], env=env,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(30):
        time.sleep(0.1)
        if os.path.exists(SOCK):
            try:
                s = socket.socket(socket.AF_UNIX); s.connect(SOCK); s.close(); return True
            except Exception:
                continue
    return False


def askd_call(payload, wait_s=None):
    if not ensure_daemon():
        return {"status": "error", "error": "askd 起不来"}
    s = socket.socket(socket.AF_UNIX)
    s.settimeout((wait_s or 120) + 10)
    s.connect(SOCK)
    s.sendall(json.dumps(payload, ensure_ascii=False).encode() + b"\n")
    data = s.recv(65536).decode("utf-8", "ignore").strip()
    s.close()
    return json.loads(data.splitlines()[0]) if data else {"status": "error", "error": "空应答"}


def call_tool(p):
    name = p.get("name")
    args = p.get("arguments") or {}
    if name == "ask":
        req = {"op": "ask", "timeout_s": args.get("timeout_s", 90), "request": args}
        out = askd_call(req, args.get("timeout_s", 90))
    elif name == "health":
        out = askd_call({"op": "health"}, 5)
    elif name == "pending":
        out = askd_call({"op": "pending"}, 5)
    elif name == "notify":
        # 只喊：复用 4.0 里已经验证过的提示音素材
        wav = os.path.join(os.path.dirname(HERE), "notify", "voices", "need_you.wav")
        try:
            subprocess.Popen(["pw-play", wav], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            out = {"status": "ok"}
        except Exception as e:
            out = {"status": "error", "error": str(e)}
    else:
        out = {"status": "error", "error": f"unknown tool {name}"}
    return {"content": [{"type": "text", "text": json.dumps(out, ensure_ascii=False)}],
            "isError": out.get("status") == "error"}


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except Exception:
            continue
        rid = msg.get("id")
        method = msg.get("method", "")
        if method.startswith("notifications/"):
            continue
        if method in ("initialize", "tools/list", "tools/call", "ping"):
            resp = rpc(method, msg.get("params"), rid)
        else:
            resp = {"jsonrpc": "2.0", "id": rid,
                    "error": {"code": -32601, "message": f"method not found: {method}"}}
        sys.stdout.write(json.dumps(resp, ensure_ascii=False) + "\n")
        sys.stdout.flush()


if __name__ == "__main__":
    main()
