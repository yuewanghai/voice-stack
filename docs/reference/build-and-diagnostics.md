---
status: current
version: 5.0.0-alpha.1
scope: build-and-diagnostics
---

# 构建与诊断

## 1. 工具链

```bash
export PATH=$HOME/.cargo/bin:$PATH \
  RUSTUP_HOME=$HOME/.rustup CARGO_HOME=$HOME/.cargo \
  RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu
```

系统依赖：`libpipewire-0.3-dev`、`libspa-0.2-dev`、C 编译器。ASR 不链接 PipeWire；采集层链接 PipeWire 并静态链入 vendored soxr。

## 2. 构建

```bash
cd src/asr
CARGO_TARGET_DIR=target/abi4 cargo build --release --features abi-v4

cd ../capture
cargo build --release
ln -sf libqwen_capture.so target/release/libqwen_capture.so.4
```

产物：

- `src/asr/target/abi4/release/libqwen_asr.so.4`
- `src/capture/target/release/libqwen_capture.so.4`（cargo 只产出无版本名的 `.so`，需按 SONAME 建软链；否则 UI 测试会报 `cannot open shared object file`）

## 3. 测试

```bash
cd src/asr
cargo test --release
CARGO_TARGET_DIR=target/abi4 cargo test --release --features abi-v4

cd ../capture
cargo test

cd ../..
bash tools/simtest/run_matrix.sh
```

基线：ASR 97 passed / 3 ignored；ABI 4 22 passed / 2 ignored；采集 22 unit + 8 integration passed；矩阵 14/14。采集的 `abi_smoke.c`、`header_smoke.c`、`symbol_probe.c` 是 C 侧探针，需单独编译，不纳入 `cargo test` 计数。

## 4. 真机探针

mock 云端（不需要密钥）：

```bash
bash tools/dev_probe/run_real.sh 10 mock
```

真云端：

```bash
cp config/local.env.example config/local.env
# 填 QWEN_ASR_API_KEY
bash tools/dev_probe/run_real.sh 10 cloud
```

环境变量：

- `QASR_NO_LEASE=1`：10 s 后停发 lease，验证软/硬到期。
- `QASR_PING_MS`：覆盖 Ping 间隔，验证 rtt。
- `QASR_SNAP_OUT`：快照落盘路径。

## 5. 常见故障

| 现象 | 先查 |
| --- | --- |
| `mock 未起来` | `tools/dev_probe/mock_ws.py` 是否可执行；端口文件是否为空 |
| `找不到 vendored soxr` | `src/asr/third_party/soxr` 是否存在；capture 的 `build.rs` 路径 |
| `找不到 libpipewire-0.3` | 安装 `libpipewire-0.3-dev libspa-0.2-dev` |
| `dlopen` 失败 | `LD_LIBRARY_PATH` 是否含 `src/asr/target/abi4/release` |
| 真机无声 | `XDG_RUNTIME_DIR`、PipeWire 是否运行、麦克风权限 |
| 首字很慢 | 是否先 `begin` 再 `start`；pre-roll 是否被冷启动吃掉 |
| final 丢尾字 | 是否先 `stop` 后 `end`；改为 `end` 先 |
| 租约误杀 | UI 是否每 1 s 发 lease；是否在 finishing 期停租（正常） |
| `rtt_ms=0` | 短跑未跨 Ping 周期；看 PingEcho 单测 |

## 6. 日志与统计

- ASR `qwen_asr_stats`：`lag_ms`、`sent_frames`、`queue_dropped`、`lease_suspect`、`lease_hard_count`。
- capture `qwen_capture_stats`：`ring_fill_ms`、`dropped_bytes`、`xruns`、`stream_state`。
- 两套 stats 不可混算：采集按字节/毫秒，ASR 按帧/毫秒。

### 6.1 结构化探针

UI 默认输出单行 JSON 探针，前缀固定为 `voice-probe:`。设置 `VOICE_STACK_PROBE=0` 可关闭。

```bash
journalctl --user -u voice-stack-ui.service -o cat \
  | grep 'voice-probe:' | grep -o '{.*}' | jq -c .
```

关键事件：

| `evt` | 含义 |
| --- | --- |
| `press` / `release` | 按键边沿、按住时长、与前一次按/松的间隔、当前状态与槽位 |
| `session_start` / `session_end` | 会话序号、overlap/rapid、保持时长、final/partial 字符数、累计计数 |
| `error` | 错误码、状态、`end_started`、`split_pending`、槽位 |
| `rapid_discard` | rapid 短按被丢弃 |
| `deferred_drop` | 旧 final 因目标失效被丢弃，带文本字符数 |
| `end_tail` / `end_now` | 收尾请求、`ending`、`end_pending`、是否仍在收尾 |
| `task_dispatch` | `start` / `stop` / `cancel` / `prewarm` 的槽位、返回码与任务态 |
| `tail_stop` | tail 结束后补发的旧 `stop` |

排查快速重按时，重点看 `err1003_total`、`deferred_drop_total`、`task_dispatch` 的 `start/stop` 对，以及 `end_now` 是否在 `ending=true` 时仍返回 0。探针只记录状态与计数，不记录音频或文本正文。

### 6.2 provisional 能量门

按下后不再立即 `run-task`：控制器先进入 provisional，只开采集/复用 prearm、只做 WS `prewarm`；首个有效能量帧出现后才提交，并从该帧起点开始送音频。这样空按、误触、极短空会话不会创建 ASR 任务，也不会产生 WebSocket 会话碎片。

| `evt` | 含义 |
| --- | --- |
| `provisional_begin` | 进入 provisional；`slot`、`previous_slot`、采集是否已开 |
| `provisional_commit` | 首个能量帧命中，后端已裁到 `onset_ms` 并 `dispatch(start)` |
| `provisional_commit_ui` | 控制器看到提交成功；`at=tick/release`、`onset_ms`、按住时长 |
| `provisional_commit_busy` | 提交撞上 1003，下一拍重试；不升级为 UI Error |
| `provisional_discard` | 整个按压窗口没有有效能量；`reason=no_voice` 或热备 `route_back` |
| `stale_release` | 旧段 release 晚到，事件时间早于本次 press；被丢弃，不结束新段 |

能量检测在 capture 写入路径按 5 ms 帧完成，命中点取帧起点，不向前回溯已确认的静音。`qwen_capture_voice_onset_ms` 只读轮询，`qwen_capture_trim_to_voice` 在 `run-task` 前移动读指针。`prearmSession` 会在按下点先 reset 一次，`beginProvisional` 接管时不再 reset，避免丢掉等待旧 final 期间说的第二段开头。

provisional 期间 `qwen_capture_set_defer_consume(1)` 暂停 drain 消费，但 ring 继续写、读指针不动，也不会触发“begin 后无成功 feed”的采集看门狗。提交时先裁到 onset，dispatch 成功后再置回 0；丢弃时先置回 0 再 route/end。这样长按数秒后才开口也不会被采集层误判为设备掉线。

验证口径：空按 450 ms 只出现 `provisional_begin` → `provisional_discard`，不得出现 `task_dispatch cmd=start`；注入有效测试音后必须出现 `provisional_commit` 与 `task_dispatch cmd=start`。`provisional_discard` 的 `route_back` 表示旧任务仍在收尾，采集已路由回旧槽，旧 final 继续按旧 target 交付。

## 7. 安全

- 真实密钥只放 `config/local.env`，已被 `.gitignore` 排除。
- 不要把密钥写进 `demo/`、脚本、文档或命令行历史。
- 历史基线 `v4.1.1-baseline` 曾包含内嵌密钥；该 key 应视为已泄露并轮换。5.0 活跃树不再包含。
