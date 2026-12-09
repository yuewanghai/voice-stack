# 语音链路本地延迟与 ASR 服务端能力探针（2026-12-09）

## 结论

1. 服务端**不协商 WebSocket 压缩**。带 `permessage-deflate` 和不带，响应都没有 `Sec-WebSocket-Extensions`，实际由 `istio-envoy` 返回 101。产品端本来就没启用压缩，这一步不是延迟来源，但测试脚本必须显式关闭，避免以后误协商。
2. 在 3 条真人样本、每条 2 次重复上，**20 ms 连续上行明显慢于“首块 20 ms + 后续 128 ms 聚合”**：首字 P50 386.2 ms vs 294.4 ms，差约 92 ms。产品默认 `audio_frame_ms=128` 恰好是这组里最好的口径；**不要为了首字把上行帧长降到 20 ms**。
3. `192 ms` 在这组样本上出现明显长尾（P50 1165.7 ms，单条 1.3 s），不作为候选。
4. 已在产品连接层加 `TCP_NODELAY`。loopback 上量不出收益，但真实弱网/小包场景下可以避免 Nagle + ACK 的几十毫秒级等待。
5. ASR 槽预热和 VAD 预热**已经存在**：`AsrCaptureBackend` 会 `prewarm_connection=true` 并预热空闲槽；`qwen_capture_create()` 创建时就会 `start_vad()` 加载 Silero。当前不需要新增“冷启动预热”代码，缺的是**实测数据**，不是功能。
6. 会话 trace 已补：`press` 的 `recv_delay_ms`、`session_start` 的 `since_press_ms`、`first_partial`/`first_streaming` 的 `since_press_ms`、`release` 的 `recv_delay_ms`、`delivery_sent`/`delivery_ack` 的延迟。下一步可以直接看真实 PTT 的分段账单。

## 实验一：压缩协商

| 客户端 offer | HTTP | `Sec-WebSocket-Extensions` | server |
|---|---:|---|---|
| 不提供 | 101 | 无 | istio-envoy |
| `permessage-deflate` | 101 | 无 | istio-envoy |

判断：服务端不支持或至少不在该入口协商压缩。产品端 `tokio-tungstenite` 使用 `default-features=false`，未启用 `deflate`，与产品实际一致。

同时修正了 `tools/voice_perf_suite.py`：`websockets.connect(..., compression=None)`。此前 Python 默认会 offer deflate，虽然服务端拒绝，但测试口径不应依赖“服务端碰巧拒绝”。

## 实验二：上行帧长 vs 首字

样本：

- `68f89b70-a083-4cf0-ac26-3c0cb6a2a549.wav`
- `5b4c0aff-a25c-491c-9d70-e35fbd74d991.wav`
- `2d7159d9-11ef-469f-882d-0522ce503f21.wav`

每条 2 次，`max_sentence_silence=1200`，首块统一 20 ms，后续按指定帧长实时发送。

| 口径 | n | task P50 | 首字 P50 | 首字最小 | partial 数 | partial 间隔 P50 |
|---|---:|---:|---:|---:|---:|---:|
| 20 ms + 20 ms | 6 | 54.4 | 386.2 | 356.8 | 57 | 404.4 |
| 20 ms + 100 ms | 6 | 55.3 | 357.7 | 349.0 | 58 | 403.0 |
| 20 ms + 128 ms | 6 | 54.6 | 294.4 | 277.0 | 53 | 393.3 |
| 20 ms + 160 ms | 6 | 54.9 | 361.1 | 313.7 | 51 | 470.9 |
| 20 ms + 192 ms | 6 | 55.5 | 1165.7 | 532.9 | 50 | 396.9 |

逐条看，`20+128` 相对 `20+20` 在三条样本上都更快：277 vs 386、532 vs 594、293 vs 361。不是单条抖动。

`192 ms` 的长尾不是普遍规律，但足以说明它不适合作为默认：68f 两次都约 1.32 s，2d 两次都约 1.16 s，5b 约 0.53 s。可能是服务端按更大块才触发首结果，样本更多才能定论；当前没有收益，先排除。

## 代码改动

- `src/asr/src/connection.rs`：WSS 握手后对底层 TCP 设置 `TCP_NODELAY`；plain 和 rustls 两条路径都覆盖，失败只告警不阻断连接。
- `src/ui/controller/probe.h`：把 `monotonicMs()` 收进 detail 命名空间，trace 与 addon 的 `event_ms` 共用同一时钟。
- `src/ui/controller/session_core.*` / `session_core_view.cpp` / `session_core_delivery.cpp`：补 `press`、`release`、`session_start`、`first_partial`、`first_streaming`、`delivery_sent`、`delivery_ack` 的分段字段。
- `tools/voice_perf_suite.py`：显式 `compression=None`，匹配产品。
- `tools/asr_server_probe.py`：新增服务端能力探针，支持 `caps` 和 `cadence` 两种模式。

## 验证

- UI：`cmake --build build/ui -j2` 通过；`ctest` 14/14 通过。
- ASR：`cargo test --release` 97 passed / 0 failed / 3 ignored。
- 服务端探针：`caps` 2 条、`cadence` 30 条，0 error。

复现：

```bash
cd "/home/yuewanghai/Documents/Voice stack/work/vs300"
set -a && source config/local.env && set +a
export DASHSCOPE_API_KEY="$QWEN_ASR_API_KEY"

python3 tools/asr_server_probe.py --mode caps --out /tmp/asr_caps.jsonl
python3 tools/asr_server_probe.py --mode cadence \
  --include 68f89b70-a083-4cf0-ac26-3c0cb6a2a549.wav \
  --include 5b4c0aff-a25c-491c-9d70-e35fbd74d991.wav \
  --include 2d7159d9-11ef-469f-882d-0522ce503f21.wav \
  --frames 20,100,128,160,192 --first-ms 20 --repeat 2 \
  --out /tmp/asr_cadence.jsonl
```

## 还没闭环的

- 真实 Fcitx5 路径的 `press → capture_wake → first_frame → task_start → first_partial → UI paint → delivery_ack` 还没有实机数据。trace 已就位，但需要在真实麦克风/热键下跑一轮。
- `TCP_NODELAY` 的收益只在弱网/小包下可量；loopback 不作为证据。
- `192 ms` 的长尾需要更多样本才能判断是服务端按块触发还是样本特性，目前不影响产品默认 128 ms 的选择。
- VAD/ASR 预热已存在，但没有记录“冷启动首句”和“稳态首句”的差值；可以用 trace 再加 `vad_state`/`prewarm_ready` 一次补齐。
