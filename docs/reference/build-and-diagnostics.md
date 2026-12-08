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

基线：ASR 94 passed / 3 ignored；ABI 4 22 passed / 2 ignored；采集 12 unit + 7 integration passed；矩阵 14/14。采集的 `abi_smoke.c`、`header_smoke.c`、`symbol_probe.c` 是 C 侧探针，需单独编译，不纳入 `cargo test` 计数。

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

## 7. 安全

- 真实密钥只放 `config/local.env`，已被 `.gitignore` 排除。
- 不要把密钥写进 `demo/`、脚本、文档或命令行历史。
- 历史基线 `v4.1.1-baseline` 曾包含内嵌密钥；该 key 应视为已泄露并轮换。5.0 活跃树不再包含。
