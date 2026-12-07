# audio-preprocessor 2.0.4 + Silero V6 / WebRTC 接入

Fcitx5 语音输入法的音频接入层（`AudioPreprocessor`），对齐 `qwen-asr-core 2.0.4`。
职责：**下混 / 重采样 / VAD / RMS / ASR 发送块聚合 / 输出门控**。不做网络、不做线程、不做会话生命周期。

联合发行包见 `../README.md`（voice-stack 2.0.4）；设计规范见同级目录 `audio-preprocessor-design.md` / `.html`；C 接口见 `include/audio_preproc.h`。

> 本构建在官方 0.2.1 之上接入：
> - **Silero VAD V6**：hop 512 样本（32 ms）+ 64 样本历史 context → 模型输入 576。
>   模型内嵌于 `models/silero_vad.onnx`（SHA256 `f6f4…09b31`）；ORT 通过
>   `load-dynamic` 加载 **1.22.x**，不直接链接 `libonnxruntime`。
> - **WebRTC VAD（libfvad）**：320 样本（20 ms），联动 ASR 档位 100 ms。
>   运行期 `dlopen("libfvad.so")`，安装包内自带并设置 `RUNPATH=$ORIGIN`，无需系统安装。

## 构建

```bash
export PATH=$HOME/.cargo/bin:$PATH
# 运行时 ORT 1.22.x 路径（本机验证用 vendored 库）
export ORT_DYLIB_PATH=/path/to/libonnxruntime.so.1.22.1
cargo build --release        # 默认 features = silero；模型内嵌
cargo test                   # 31 单元 + 24 集成
./scripts/dist.sh            # 产物 + libfvad.so + 导出符号数校验（须为 14）
```

无 Silero 构建：`cargo build --release --no-default-features`（2.0.x 起可编译；2.0.4 为 30 + 24 测试），
此时 `silero_adapter_ready=0`、`model_source="none"`，`auto` 退 Energy。
ORT 可用性不再只看"能 dlopen"：需 `OrtGetApiBase->GetApi(22)` 非空（ORT 1.22.x）；只装 1.21 会如实报 0。

## 当前能力矩阵（诚实声明）

| 后端 | 状态 | 说明 |
| --- | --- | --- |
| `Silero` | ✅ 已接线 | 内嵌 V6 模型；hop 512 + context 64；`silero_adapter_ready=1` **要求 ORT 运行期可加载**，否则为 0 |
| `Webrtc` | ✅ 已接线 | libfvad，320 样本 / 20 ms；`webrtc_adapter_ready == webrtc_available` |
| `Energy` | ✅ 可用 | 内置能量迟滞判定，**非规范后端**，仅用于降级与无依赖环境 |

`auto` 在**同一档位内**选择：128 ms 优先 Silero，Silero 不可用退 Energy——不会因为
"WebRTC 恰好可用"就把宿主悄悄切到 100 ms（v0.2.2 修正）。`audio_frame_ms=100` 时才选 WebRTC。
任一后端依赖缺失时如实降级，并在 `apx_get_effective().backend`、事件里的 `vad_backend`
暴露实际后端，绝不伪装。
显式 `silero_v6` 失败返回 `2005/2008`，显式 `webrtc` 失败返回 `2005`。

## 配置

`apx_configure(h, json)` 全量；`apx_update_config(h, json)` 增量且仅在 Idle 时允许（否则 `2003`）。

| 键 | 默认 | 说明 |
| --- | --- | --- |
| `audio_frame_ms` | 128 | `auto` / `100` / `128`；**Route B：`silero_v6`→128、`webrtc`→100，交叉组合返回 2002**，160 已关闭 |
| `pre_roll_ms` | 192 | 回填历史，150–250 为推荐区 |
| `min_speech_ms` / `speech_pad_ms` | 96 / 96 | 段机门限 |
| `silero_threshold` | 0.5 | Silero 判定阈值；噪声/提示音环境建议 0.8（本机验证用 0.8） |
| `silero_model_path` | 空 | 空=用内嵌模型；非空=外部文件，`silero_model_sha256` 可强校验 |
| `webrtc_sensitivity` | 2 | 映射 libfvad mode 1–3（越大越保守） |
| `infer_budget_ms` | 3 | 单帧推理预算，可配 `2–8` |
| `rms_emit_ms` | 32 | RMS 事件周期 |
| `output_buffer_ms` | 3000 | 门控缓冲容量（1000–5000） |
| `vad_gate_audio` | false | 高级项，默认不裁剪上行 |

宿主参数（`session_connect_deadline_ms`、`task_started_timeout_ms`、`1004` 退让序列）**一律不进本组件配置**，配置里出现即报 `2002`。

## 测试

- `cargo test`：重采样长度/延迟、段机三段状态、VAD 档位矩阵、门控溢出与 ≤2× 补发、flush 短残块、`struct_size` 前缀写、热更门禁。
- `tests/c/smoke.c`：用公开头文件跑端到端，验证 `sizeof(ApxEvent)` 一致、旧结构体前缀写不越界。

```bash
# WebRTC 测试需要能加载 libfvad：本机可用 FVAD_DYLIB_PATH 指定，或使用 dist/lib/
export FVAD_DYLIB_PATH=$PWD/vendor/libfvad/libfvad.so
gcc -std=c99 -Iinclude tests/c/smoke.c -Ltarget/release -laudio_preprocessor -lm -o /tmp/apx_smoke
LD_LIBRARY_PATH=target/release /tmp/apx_smoke
```

集成测试中 `webrtc_route_b_produces_100ms_blocks` 会在 `libfvad` 不可用时自动跳过；
C 冒烟覆盖：`smoke.c`（Energy/Silero 自动选择）、`webrtc` 100 ms 块长 3200 字节、V6 真实语音门控。

## 0.2.0 变更（破坏性）

- `apx_get_effective` 签名改为 `(handle, ApxEffective*)`：一次拿到 `frame_ms` / `backend` / `vad_samples` / `gated` / `latency_samples`；
- `ApxBuildInfo` 用 `silero_adapter_ready` / `webrtc_adapter_ready` 取代 `gated` / `latency_samples`（后者属句柄级状态，前者才是能力声明）；
- `struct_size > sizeof` 改为"只写前缀、返回 OK"；`< 4` 仍是 2011；
- 配置层启动即校验 Route B 配对，拒绝 160 ms；
- 块切分与 VAD 帧解耦：块长恒等于 `frame_ms × 16`，VAD 帧允许被拆到两个块里。

补充说明

- 编译示例请带 `-lm`（重采样用了 `sin`）；`dist/` 里的 `.so` 已带 `libm` 依赖，宿主无需额外链接。
- `log_level` 目前只落 `Config` 字段、组件本身不输出日志（由宿主按该值输出），`probe-runtime` feature 为未来预留。
- `rust-version = "1.85"`，与 `qwen-asr-core` 的 MSRV 对齐。

## 当前构建的可用组合（2.0.4）

| 配置 | 结果 |
| --- | --- |
| `vad_backend=auto` + `audio_frame_ms=128`（含 `auto`） | ✅ Silero（ORT/模型可用）；否则退 Energy，仍是 128 ms，`BACKEND_FALLBACK` 告知宿主 |
| `vad_backend=auto` + `audio_frame_ms=100` | ✅ WebRTC（libfvad 可用）；否则 `2002`（无后端能产出 100 ms） |
| 显式 `silero_v6` + `128` | ✅ `0`；ORT 缺失 `2005`；模型 SHA 不符 `2008` |
| 显式 `webrtc` + `100` | ✅ `0`；libfvad 缺失 `2005` |

宿主 UI 里若提供 100 ms 选项，应同时读 `apx_get_build_info().webrtc_adapter_ready` 决定是否置灰；
该值为 1 已表示"编译期接入 && 运行期可加载"（`dist/lib/libfvad.so` 已随包提供）。
`"none"` 是 `silero_model_source` 的合法取值（尚未加载模型），不要当异常处理。
`ApxStats.reserved[0]` 自 2.0.0 起等于 `vad_error_count`（VAD 推理失败次数）。
仅修改 `log_level` / `rms_emit_ms` / `infer_budget_ms` 时 `apx_update_config` 走原地热更新，
不重载 2 MB 模型、不重置流位置。
