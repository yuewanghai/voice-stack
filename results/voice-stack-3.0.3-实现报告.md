# voice-stack 3.0.3 实现报告

日期：2026-12-05 · 对象：`src/qwen-asr-core` · 基线：3.0.2 契约定稿

## 1. 结论

3.0.2 里只写了契约的剩余项已全部落地：`get_input_info`（第 21 个符号，32 B）、`QwenAsrStats` 扩展（88 → 144 B）、事件 8 `AUDIO_BLOCK` / 9 `RMS`（事件结构 56 → 80 B）、`send_timeout_ms` / `idle_timeout_ms`。洁净构建通过，63 条单测 + 4 条进程外黑盒全绿，`nm -D` 确认 21 个导出符号。

实现过程中暴露并修复了一个真实缺陷：**输入事件走有界命令通道会挤占音频投递**。握手期喂 2 s 音频时约 60 条 RMS 把命令通道塞满，`feed_pcm_ex` 返回 1004；黑盒第 1 条当场失败。改为独立无界事件通道后恢复。这条缺陷只在“事件 + 握手期缓冲”组合下出现，纯单测抓不到。

## 2. 落地清单

| 项 | 结果 | 关键细节 |
| --- | --- | --- |
| 事件 8 `AUDIO_BLOCK` | 已实现 | 每交付一块（含收尾残块）一条；默认关闭，`emit_audio_blocks=true` 才发；`blocks_emitted` 始终计数 |
| 事件 9 `RMS` | 已实现 | 16k 输出域按喂入量切窗，`rms_emit_ms` 默认 32；整数平方累加，窗口结束才开方；收尾交付不足一窗的尾窗 |
| 事件载荷 | 已实现 | `sample_begin/end` 半开区间、`level_permille`（0–1000）；任务开始清零 |
| `QwenAsrStats` | 已实现 | 88 → 144 B，新增 7 个 u64；`struct_size` in/out 契约不变，旧宿主传 88 安全 |
| `get_input_info` | 已实现 | 32 B：输入率/声道、输出 16k、`frame_ms`、`block_samples`、`soxr_delay` 当前快照 |
| `send_timeout_ms` | 已实现 | 500–60000，默认 3000；只包 `send_text` / `send_binary`，超时按 `Timeout` 走断连 |
| `idle_timeout_ms` | 已实现 | 500–8000，默认 3000；`TaskStarted` 后武装、每条入站重置；首次到点重新武装，第二次仍静默才失败（实际 2×） |
| 配置键 | 已实现 | `rms_emit_ms`、`emit_audio_blocks`、`send_timeout_ms`、`idle_timeout_ms`，越界拒绝 |

## 3. 实现中修正的两处契约算术

1. **stats 不是 152 B，是 144 B**。原推导把既有 `reserved[2]` 当成新增，实际 88 + 7×8 = 144。已改文档、头文件注释与测试断言。
2. **事件不是 72 B，是 80 B**。56 + 2×u64 + 2×u32（含对齐）= 80。测试先按 72 写，第一次跑就失败，按真实布局改正。

这两处说明“文档里算出来的尺寸”必须由 `size_of` 断言兜底；3.0.3 起 `abi_v3_struct_sizes_are_frozen` 固定三个尺寸（80 / 144 / 32），改结构先改断言。

## 4. 测试证据

- `cargo test --release`：63 passed / 3 ignored（新增 `abi_v3_struct_sizes_are_frozen`、`config_303_keys_parse_and_validate`）。
- `tools/blackbox_test.py` 四条全过：
  1. 握手期喂音 2.0 s，mock 收 61440 字节，无 1003/1004；
  2. 握手期收尾，`finish-task` 在 `task-started` 后 0–1 ms；
  3. `pending_finish` 不跨任务；
  4. 事件与输入信息：1 s 音频 → 块 8 条、RMS 32 条、样本轴单调、电平 0–1000；`get_input_info` 返回 16000×1→16000/128 ms/2048。
- `tools/ci.sh`：版本三处一致 → build → test → 黑盒四条。

## 5. 性能影响

新增开销集中在喂音线程：每样本一次整数平方累加，每窗口一次开方；soxr 分支多一次 `Instant::now()`。黑盒 Python 环境（含 ctypes 回调开销）实测：

| 配置 | feed 单次中位 | p95 |
| --- | --- | --- |
| RMS/块事件全关 | 58–78 µs | 116–121 µs |
| 32 ms RMS + 块事件 | 91–108 µs | 171–186 µs |

差值约 30 µs/块，主要是每条 RMS 触发一次 Python 回调，不代表 C 宿主成本。相对 128 ms 块预算占比 <0.03%，可以忽略；真实 C 宿主建议以 `resample_us_*` 与本地 RTF 复核。

## 6. 未闭环与边界

- **事件 10 `INPUT_FORMAT_CHANGED`**：仍为规划，本版不改写输入格式（不一致直接 1002）。
- **192 ms 切片**：仍不在白名单，维持 100/128/160。
- **`feed_pcm_frame`**：仍 deprecated，计划 3.2 移除。
- **ARM**：未验证，仅 x86_64 + glibc 有实测。
- **`idle_timeout_ms` 语义**：默认 3000 实际 6000 才判死，这是“防一次抖动”的代价；若宿主要求严格 3 s，需要把配置调到 1500。
- **`send_ping` 未包超时**：由 `pong_deadline` 兜底，两条超时路径不统一，但不会静默挂死。
- **事件积压**：无界通道在宿主长时间不消费时会涨内存；RMS 可丢，块事件建议只在调试开。

## 7. 下一步建议

1. 把黑盒第 4 条扩成 48 kHz 路径（验证 `resample_us_*` 与 `get_input_info` 延迟快照）。
2. 在 demo 里接 RMS 驱动终端电平条，实测“按下即亮”的观感延迟。
3. 决定事件 10 是否值得做；若宿主不做格式热切换，可永久删除，避免又一个空契约。
