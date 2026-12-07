#!/usr/bin/env python3
"""最小的云端替身：只为了让 C 冒烟在无网络、无密钥时也能跑完会话层。

行为：
  run-task    → task-started
  二进制音频   → 收首块后回一条 result-generated（text="测试"）
  finish-task → result-generated（sentence_end=true）+ task-finished

不校验密钥、不校验帧长——它不承担协议一致性验证，那件事由 proto_probe 打真云端。
"""

import asyncio
import json
import os
import sys

import websockets

USAGE_COUNT = {"n": 0}


async def handler(ws):
    task_id = "mock"
    in_task = False
    got_audio = False
    audio_bytes = 0
    try:
        async for msg in ws:
            if isinstance(msg, bytes):
                if in_task:
                    # 真云端在有音频时会持续出中间结果；只回一条会让 ASR 的
                    # idle_timeout 误判“服务端静默”（8 s 实测会撞 1008）。
                    got_audio = True
                    audio_bytes += len(msg)
                    await ws.send(
                        json.dumps(
                            {
                                "header": {"event": "result-generated", "task_id": task_id},
                                "payload": {
                                    "output": {
                                        "sentence": {
                                            "sentence_id": 1,
                                            "text": "测试",
                                            "sentence_begin": True,
                                            "sentence_end": False,
                                        }
                                    }
                                },
                            }
                        )
                    )
                continue

            try:
                v = json.loads(msg)
            except json.JSONDecodeError:
                continue
            action = v.get("header", {}).get("action", "")
            task_id = v.get("header", {}).get("task_id", task_id) or "mock"

            if action == "run-task":
                in_task = True
                d = int(os.environ.get("MOCK_START_DELAY_MS", "0"))
                if d > 0:
                    await asyncio.sleep(d / 1000)
                await ws.send(
                    json.dumps({"header": {"event": "task-started", "task_id": task_id}})
                )
                if os.environ.get("MOCK_KILL_ON_STARTED") == "1":
                    # 模拟云端在握手后立刻断开：ASR 必须快速 failed，不能挂到墙钟。
                    await ws.close(code=1011, reason="mock drop")
                    return
            elif action == "finish-task":
                in_task = False
                if os.environ.get("MOCK_NO_FINISH") == "1":
                    # 模拟“云端静默”：回一句结果，但不发 task-finished，
                    # 用来验证 ASR 的 1.5 s 收尾宽限会兜住并报 1013。
                    continue
                await ws.send(
                    json.dumps(
                        {
                            "header": {"event": "result-generated", "task_id": task_id},
                            "payload": {
                                "output": {
                                    "sentence": {
                                        "sentence_id": 1,
                                        "text": "测试完成",
                                        "sentence_begin": True,
                                        "sentence_end": True,
                                    }
                                }
                            },
                        }
                    )
                )
                delay = int(os.environ.get("MOCK_FINISH_DELAY_MS", "0"))
                if delay > 0:
                    # 留出 finishing 窗口，供“Finishing 下 feed 必须 1003”用例。
                    await asyncio.sleep(delay / 1000)
                await ws.send(
                    json.dumps(
                        {
                            "header": {"event": "task-finished", "task_id": task_id},
                            "payload": {"usage": {"duration": 1}},
                        }
                    )
                )
                cf = os.environ.get("MOCK_AUDIO_COUNT_FILE")
                if cf:
                    open(cf, "w").write(str(audio_bytes))
    except websockets.ConnectionClosed:
        pass


async def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    async with websockets.serve(handler, "127.0.0.1", port, max_size=8 << 20) as server:
        sock_port = server.sockets[0].getsockname()[1]
        print(sock_port, flush=True)
        await asyncio.Future()


if __name__ == "__main__":
    asyncio.run(main())
