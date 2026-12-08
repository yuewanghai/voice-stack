# 启动时序审计与 tail 自适应实现（2026-12-08）

## 1. 本轮结论

- 已提交 `fe608e0 feat(capture): adaptive tail cut after release`：把 pre-roll 的 64 ms 决策网格 / 16 ms 子窗思路迁移到 tail，松键后允许在 `tail_min_ms` 之后提前结束静音尾。
- 4 ms 子窗没有实现。当前网格是 `64 ms = 4 × 16 ms`，`256 ms = 16 × 16 ms`。4 ms 在 16 kHz 下只有 64 个样本，RMS 抖动大，不适合做噪声门限；除非有明确需求，不建议再降分辨率。
- 启动时序审计完成第一轮代码定位，发现 4 个值得做的候选点，均尚未逐项实测。下面按优先级列出，包含证据、预期收益和风险。

## 2. tail 自适应实现

### 2.1 行为

`end_async_impl` 不再无条件睡满 `tail_ms`：

1. 先睡 `tail_min_ms`，默认 128 ms；`tail_min_ms=0` 恢复旧行为。
2. 之后每 5 ms 调一次 `select_preroll(elapsed_ms * 16)`。
3. 返回 `samples == 0` 表示最近一段已无语音，或末次语音距当前超过 64 ms，立即 break。
4. 仍有语音则继续等到 `tail_ms` 上限。

提前收尾只改变墙钟等待，不改变“先 flush 再 stop”的顺序；`end_w` 仍在 tail 结束后取 `ring.write_pos()`，不会漏 tail 音频。

快速重按走 `begin_ex(..., 0, 0)`，`tail=0` 时 `tail_min_ms` 也被压到 0，不启用提前收尾。

### 2.2 配置与指标

- `tail_ms`：默认 256，32 ms 网格。
- `tail_min_ms`：默认 128，64 ms 网格，且 `min(tail_min_ms, tail_ms)`。
- `tail_actual_ms`：本次 tail 实际等待墙钟。
- `tail_early_cuts`：提前收尾次数。

### 2.3 预期

- 静音尾：128 ms 结束，相比 256 ms 省约 128 ms。
- 尾音持续：仍等满 256 ms，不改变最坏情况。
- 尾音在 128–256 ms 之间结束：最早在末次语音后约 64 ms 的网格边界收尾，实际落在 128–256 ms 之间。

### 2.4 验证状态

- capture 单测 19 passed，集成 8 passed。
- ASR `cargo test --lib` 96 passed，3 ignored。
- UI CTest 2/2 passed。
- 尚未做端到端墙钟 A/B；`tail_actual_ms` / `tail_early_cuts` 的真实分布还没采。

## 3. 启动时序审计

`send_audio_before_task_started` 把音频提前到 `task-started` 之前上行，改变了 `run-task → task-started → 首帧 → 收尾` 的相对时序。以下候选点按优先级排列。

### S1（P1）`TaskStarted` 事件在 flush 之后才发给 UI

证据：`src/asr/src/session/inbound.rs::TaskStarted` 先 `set_task(Streaming)`，再 `flush_startup_buffer().await`，成功后才 `handler.on_event(TaskStarted)`；如果 `pending_finish` 为真，还会在事件前继续 `finish_task()`。

影响：UI 的 Arming/Recording 状态依赖 `TaskStarted` 事件。正常首启启动缓冲只有 1–2 帧，延迟很小；断链续跑或 `task-started` 先于发送泵到达时，flush 可能积压更多帧，UI 会晚看到“任务已建立”，Arming 超时和 UI 计时起点整体后移。

建议：把 `TaskStarted` 事件前移到 `set_task(Streaming)` 之后、flush 之前；音频 flush 失败仍走 `on_lost`，UI 会收到后续 `TaskFailed`。需要补一个“事件顺序 + flush 失败”回归测试。

预期收益：正常路径 0–几 ms；积压路径可能几十到数百 ms。风险低，但会改变“事件到达”和“音频已发完”的先后语义，必须在文档里写清楚。

### S2（P1）prestart 没有首包预算：A/B 后决定不改

证据：`src/asr/src/session/audio.rs::flush_startup_buffer` 在 `prestart` 路径会一直发到 `startup_buffer` 空；只有积压超过 `flush_backlog_frames` 才按 `flush_catchup_x` 节流。正常首启只有 1–2 帧；续跑窗口里启动缓冲可能接近队列上限。

A/B 方法：55 条真人录音、真实 DashScope 端点、128 ms 帧，故意在 `run-task` 前积压 16 帧模拟续跑；对比“不限预算”和“只 prestart 4 帧”。结果：

| 指标 | 不限预算 | 预算 4 帧 | 差值 |
| --- | --- | --- | --- |
| `task-started` P50 / P90 | 52.7 / 55.7 ms | 52.6 / 55.0 ms | 中位 −0.9 ms，P90 +3.1 ms |
| 首字 P50 / P90 | 149.7 / 203.3 ms | 147.0 / 235.0 ms | 中位 −0.3 ms，P90 +33.4 ms |
| 首字文本一致 | — | — | 54/55 |
| ack 前帧数 | 16 | 4 | — |

结论：预算 4 帧没有改善 `task-started`，首字中位持平，但 P90 变差约 33 ms，首字文本还出现 1 条差异。正常首启只积压 1–2 帧，预算根本不会触发。**不给自己加这个限制**，保留“prestart 发完启动缓冲”的现行为；如果后续真遇到大队列续跑，再按实测重开这个候选。

### S3（P1）UI 仍按配置 `tail_ms` 判断接管窗口，实际 tail 可能已提前结束

证据：`src/ui/controller/asr_capture_backend.cpp` 只读 `tail_ms` 写入 `m_tailMs`；`voice_session_controller.cpp` 的 `dt < m_backend->tailMs()`、`m_resumeWindowMs = min(120, tail)`、`endAndStopWithTail(remaining)` 都以配置值为准，没有读取 `tail_actual_ms` 或 `isEnding` 的实际状态。

影响：自适应 tail 在 128 ms 结束时，UI 仍会在 128–256 ms 内认为旧段可接管，调用 `beginSplit()` → `endAndStopNow()`。`endAndStopNow` 在已结束时通常是无副作用返回，随后开新 rapid 会话，功能上一般能兜住；但日志会出现“对已结束会话再 end”，状态机和计时器多走一条无意义路径，后续加严格断言时容易变成竞态。

建议：Controller 在 `beginSplit` 前先查 `m_backend->isEnding()`；已结束则直接走新会话，不再发 `endAndStopNow`。如需精确窗口，再暴露 `tail_actual_ms`，不要用配置上限冒充实际。

预期收益：消除一条无意义收尾路径；正常用户路径无感。风险低。

### S4（P2）`starting_deadline` 在 `send_text(run-task)` 之后才设置

证据：`src/asr/src/session/connect.rs::establish_task_on_link()` 先 `set_task(Starting)`，再 `send_text(frame).await?`，最后才 `starting_deadline = now + timeout`。

影响：如果 `send_text` 本身阻塞，启动超时的计时起点偏晚，总预算是“发送耗时 + timeout”，不是固定预算。`send_text` 有 `send_timeout_ms`，所以影响有界，通常是几 ms。

建议：把 deadline 设在 `send_text` 前，让“发送 + 等 ack”共享同一个预算。风险低，但需要确认超时错误归一化路径不变。

### S5（P2）UI 不读 `tail_min_ms`，无法单独调提前收尾窗口

证据：`asr_capture_backend.cpp` 只读 `tail_ms`；库侧 `tail_min_ms` 默认 128 仍生效，但如果想通过 `QWEN_CAPTURE_CFG` 单独设 `tail_min_ms`，UI 不会把它写到 `m_tailMs`，也没有对应字段。

建议：新增 `tailMinMs()` 只读属性，或至少在文档里声明“UI 当前固定使用库默认 128”。这不是 bug，是配置面缺口。

## 4. 建议顺序

1. S3：已改。`beginSplit` 在“收尾已发起且实际已结束”时不再补 `end_now`；旧段还没开始收尾时仍必须补。
2. S1：已改。`TaskStarted` 事件前移到启动缓冲 flush 之前，`task_announced` 仍留到 flush 成功后置位，避免丢掉唯一续跑机会。
3. S4：已改。`starting_deadline` 前移到 `send_text(run-task)` 之前，发送失败时清掉 deadline。
4. S2：A/B 后不改。prestart 预算没有收益，P90 首字反而变差。

S5 可随 UI 配置改造一起做，不急。

## 5. 尚未回答的问题

- tail 自适应没有端到端 A/B，`tail_actual_ms` 在真实按键序列中的分布未知。
- `tail_min_ms` 取 64 还是 128 仍未拍板；128 更保守，64 更激进。
- post 切片取 32 还是 64 仍未定；当前 `audio_frame_ms` 仍为 128，`ALLOWED_AUDIO_FRAME_MS` 仍为 `[100,128,160,192]`。
- “检测到语音时最低 pre 提到 192 ms”仍只是候选；p192 首字更好，但句级完全一致比 p128 少 3 条。
