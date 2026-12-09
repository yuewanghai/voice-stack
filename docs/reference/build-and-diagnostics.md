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
| `provisional_commit_busy` | 提交撞上 1003 的可重试拒绝；下一拍重试，超过 2 s 窗口才升级为 Error |
| `provisional_release_busy` | 松手时 commit 仍忙；记住物理松手时间，提交成功后补走收尾 |
| `provisional_discard` | 整个按压窗口没有有效能量；`reason=no_voice` 或热备 `route_back` |
| `stale_release` | 旧段 release 晚到，事件时间早于本次 press；被丢弃，不结束新段 |
| `snapshot_drop_stale_session` | 槽位已分配给新会话，迟到快照携带另一个非零 `session_id` 且状态为 `streaming/finishing` 或带正文，整帧丢弃并按槽 5 s 限频记录；`session_id=0` 的空闲快照和旧槽 `idle` 心跳静默吸收，不刷日志 |

候选能量仍按 capture 写入路径的 5 ms 帧扫描，但 VAD 就绪后不再由原始 RMS/peak 直接发布 onset；原始门只保留「VAD 不可用/推理失败」的整段回退。命中点取帧起点，不向前回溯已确认的静音。`qwen_capture_voice_onset_ms` 只读轮询，`qwen_capture_trim_to_voice` 在 `run-task` 前移动读指针。`prearmSession` 会在每次物理按下点 reset 一次；若上一次 prearm 还没被认领又来了第三下，也会重新推进 marker，不能沿用上一段的语音起点。`beginProvisional` 接管 prearm 时不再 reset，避免丢掉等待旧 final 期间说的第二段开头；provisional 租约存续期间 `prearmSession` 直接返回，不抢 marker。

#### 6.2.1 Silero V6 第二道门

capture 侧新增独立 `qwen-vad-silero` 线程：模型输入严格为 **512 新样本 + 64 context = 576**，hop 512（32 ms），state `[2,1,128]`，采样率 16000。线程只读 ring 的绝对快照，不推进读指针，也不在 PipeWire RT 回调里做推理；模型默认内嵌 `src/capture/models/silero_vad.onnx`，SHA256 固定为 `f6f4407b41e05e277e7f5cfd9b9ae957b1dfe763c6076a934734c0b448e09b31`。

每轮 provisional 从 `voice_epoch_samples()` 重新对齐，state 清零，context 取按下前 64 样本，因此线程即使调度落后也不会漏掉按下后的第一个 512 窗口。判决是**单窗**：首个 `prob >= 0.5` 的窗口起点直接发布为 `voice_onset`，不做双窗确认，不额外加 32 ms。原始 RMS/peak 在模型就绪后关闭；模型加载失败或推理失败时自动重新打开，整段回退到原来的能量门。

为避免模型漏判导致丢首字，保留「连续两个 512 帧 RMS >= 2000」的高能量 fallback；5 ms 按键声只占一个窗口，不会触发。`stats_json` 新增 `vad` 对象：`state`（0=不可用/失败、1=加载中、2=就绪）、`prob_milli`、`windows`、`errors`、`last_onset_ms`、`infer_us_max`、`fallback`；探针不记录音频或文本正文。

运行期需要 ONNX Runtime 1.22.x / API 22，优先 `ORT_DYLIB_PATH`；找不到或版本不兼容时只回退原始能量门，不影响采集与 ASR。本机冒烟：静音与 5 ms 按键声均不发布 onset；真实语料在 1088 ms 处发布；debug 单窗推理最大约 0.66 ms，release 实测 0.43 ms（每 32 ms 一窗，约 1.3% 单核占用）。

`commitProvisional` 的 1003 约定为**可重试拒绝**：后端不做 teardown，保持 `m_provisional`、`defer_consume=1`；读位置只会重复裁到同一 onset，UI 每 10 ms 重试，超过 2 s 仍不可提交才进入 Error。其他非 0 返回码才执行停采集、清 provisional、恢复 defer 的收尾。这样不会再出现“后端已经 teardown、UI 还在轮询”的状态分叉。松手时若正好撞上 1003，控制器记录 `provisional_release_busy`，等 tick 提交成功后用原物理松手时间补走 tail/stop，不会停在 Recording。

每次 `dispatch(start)` 由宿主分配单调 `session_id` 并写入 start 命令；ASR 在快照里原样回传。`AsrCaptureBackend::deliverSnapshot` 在入口比对槽位当前会话号，旧任务的 `finishing`/`committed_tail` 即使晚到也会被整帧丢弃。`SnapshotFrame` 同样解析该字段，便于后续在控制器侧做二层代际校验。

`reset_voice_marker` 与生产者的 `voice_onset` 发布之间存在一个极窄窗口：旧的 onset 可能落在新 epoch 之前。`voice_onset_ms()` / `seek_voice_onset()` 现在会把这种无效值 CAS 回 `u64::MAX`，让下一次写入重新扫描；否则该轮 provisional 会永久读不到能量起点。

provisional 期间 `qwen_capture_set_defer_consume(1)` 暂停 drain 消费，但 ring 继续写、读指针不动，也不会触发“begin 后无成功 feed”的采集看门狗。提交时先裁到 onset，dispatch 成功后再置回 0；丢弃时先置回 0 再 route/end。这样长按数秒后才开口也不会被采集层误判为设备掉线。

验证口径：空按 450 ms 只出现 `provisional_begin` → `provisional_discard`，不得出现 `task_dispatch cmd=start`；注入有效测试音后必须出现 `provisional_commit` 与 `task_dispatch cmd=start`。`provisional_discard` 的 `route_back` 表示旧任务仍在收尾，采集已路由回旧槽，旧 final 继续按旧 target 交付。本轮回归：capture 27 unit + 8 integration（4 个 VAD 真实语料/静音/按键声冒烟需 `ORT_DYLIB_PATH` 手工触发）、ASR release ABI4 26 passed/2 ignored、UI `ctest` 12/12；新增用例覆盖 1003 首拍重试、松手时 1003、快照会话号解码、ring marker 自愈与 VAD 外部发布。

## 7. 安全

- 真实密钥只放 `config/local.env`，已被 `.gitignore` 排除。
- 不要把密钥写进 `demo/`、脚本、文档或命令行历史。
- 历史基线 `v4.1.1-baseline` 曾包含内嵌密钥；该 key 应视为已泄露并轮换。5.0 活跃树不再包含。
