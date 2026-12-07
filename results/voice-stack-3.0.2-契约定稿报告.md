# voice-stack 3.0.2 契约定稿报告

本轮按"先改文档、再改代码"执行：文档把 3.0 里说过头的地方改准、把没想清楚的门控删掉；代码只动契约层（头文件注释）与测试设施，**不改运行时行为**。版本 3.0.2，`cargo test --release` 61 passed / 3 ignored，黑盒三条全部通过。

## 1. 文档改了什么

### 1.1 删掉库内门控（§4.6 整节改写）

原设计：`set_emit_gate` + 3 s 环形缓冲 + ≤2× 补发 + `GATE_OVERFLOW`。3.0.2 复核后删除，理由：

- **职责错位**：门控触发权在宿主（按下/松开），缓冲区该由知道按键时序的一方持有。
- **契约自相矛盾**：原文写"门控是宿主的阀门"，接口却是库的 `session_set_emit_gate`。
- **宿主零成本替代**：采集线程 ring 留最近 200–300 ms，按下时先补 ring 再续实时，库不必知道"门"。
- **省一个符号、一个状态、一个事件**：ABI 目标 22 → 21，状态机少 `Gated`，事件少 `GATE_OVERFLOW`。

### 1.2 事件面收敛

取消 `GATE_OVERFLOW`（原 10）与 `FLUSH_COMPLETED`（原 11）：前者随门控删除；后者与 `TaskFinished` 语义重复，宿主的收尾锚点本来就是 `TaskFinished`。最终编号：8 `AUDIO_BLOCK`（3.0.3）、9 `RMS`（3.0.3）、10 `INPUT_FORMAT_CHANGED`（规划）。一次定死，后续不挪。

### 1.3 超时拆成两个

| 参数 | 默认 | 语义 |
| --- | --- | --- |
| `send_timeout_ms` | 3000 | 本地写阻塞上界 |
| `idle_timeout_ms` | 3000（上限 8000） | 服务端无任何事件的静默上界 |

单靠写超时抓不到"写成功但对端没收到"，单靠静默检测抓不到"本地卡住"；两个 3 s 才与"2–3 秒没收到就算超时"的口径一致。连续两次触发才判失败，避免一次抖动被判死。3.0.3 实现。

### 1.4 状态标注与实现状态矩阵

`§4.5 RMS` 标"3.0.3 实现"，`§4.8 格式热切换` 标"规划，当前返 1002"，新增 `§17` 汇总阶段决定与实现状态矩阵。文档不再把规划写成已完成。

## 2. 头文件改了什么

`feed_pcm_frame` 从 2.x 语义改为**显式 deprecated**，并写明四条与 `feed_pcm_ex` 的差异：

1. 无启动缓冲：握手期返 1003；
2. 不分块：库不聚合、不补尾；
3. 残帧归宿主；
4. 不接受非 16 kHz。

原文那句"语义等价于 `feed_pcm_ex(..., 16000, 1)`"删掉——两者行为不同，把旧符号描述成新语义，会制造第二重错误期待。接入者按旧描述写会做出双重缓冲 + 双重切帧。

## 3. 测试设施：进程外 mock + ABI 黑盒三条

3.0.1 里 `pending_finish` 跨任务清理只靠代码审查，原因是进程内 mock 的事件注入不可观测。本轮改成：

- `tools/mock_ws.py`：最小 RFC6455 服务端（独立进程、系统分配端口、可配 `task-started` 延迟、JSONL 日志）。
- `tools/blackbox_test.py`：ctypes 驱动 `.so`，用真实 socket 跑三条用例。

| 用例 | 断言 | 结果 |
| --- | --- | --- |
| 握手期喂音不丢 | 2 s 音频在 800 ms 握手延迟内喂完，全程无 1003；mock 收到 61440 字节 | 通过 |
| 握手期收尾不丢 | 握手期 `flush_and_finish`；`finish-task` 在 `task-started` 之后（间隔 1 ms）；`TASK_FINISHED` 到达 | 通过 |
| `pending_finish` 不跨任务 | A 握手期 flush → `cancel` → 起 B；B 正常 started、未被立刻 finish、出字"第二任务" | 通过 |

**变异验证**：把 `session.rs` 里 5 处 `pending_finish = false` 全部注释后重新构建，第 3 条失败（"B 被立刻 finish，收到 1 次 finish-task"）；恢复后通过。说明这条用例确实能抓住跨任务残留，不是形式上的绿灯。

调试过程中撞到一个真实坑，记下来：mock 的 `Sec-WebSocket-Accept` GUID 写错一个字符，握手"看起来成功"（HTTP 101 已回），客户端随即关闭并重连，表现为连续 `CONN_LOST`。这类错误不会报任何协议错误，只能靠抓原始请求/响应。

## 4. 工程化

- `tools/check_version.sh`：断言 `Cargo.toml` / 头文件宏 / 根 `CHANGELOG` 顶部版本三处一致（本轮第一次跑就抓出 CHANGELOG 仍是 3.0.1，属于脚本按预期工作）。
- `tools/ci.sh`：版本断言 → `cargo build --release` → `cargo test --release` → 黑盒三条。

## 5. 本轮没有改的

- 运行时逻辑零改动，导出符号仍 20 个（3.0.2 只删设计里的门控，未加也未删符号）。
- 3.0.3 的内容（`get_input_info`、stats 两字段、RMS、`AUDIO_BLOCK`、两个超时参数）只有契约，没有代码。
- `feed_pcm_frame` 仍保留，按计划 3.2 移除。
- TSan、200 句长跑、真实麦克风基线仍在 3.1。

## 6. 下一轮入口

按约定进 3.0.3：一次改完 `struct_size`（`QwenAsrStats` 88 → 152），同时落 `get_input_info`（21 符号）、RMS 与 `AUDIO_BLOCK` 事件、`send_timeout_ms` / `idle_timeout_ms`。前三项都能被现有黑盒设施覆盖，不需要再新建测试基础设施。
