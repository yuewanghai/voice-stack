# voice-stack 3.0.1 清理与修复报告

3.0.1 是 3.0.0 的收尾轮：不新增能力，只做三件事——补跨任务残留的洞、把隐含契约写进头文件、删掉多轮迭代留下的死代码。改动后 `cargo test --release` 61 passed / 0 failed / 3 ignored，release 构建零告警，导出符号仍是 20 个，ABI 未变。

## 1. 修了什么，为什么

### 1.1 `pending_finish` 跨任务存活（P0）

上一句如果在握手期就松手，`pending_finish` 会挂起等 `TaskStarted` 补发；若这一句因故取消、下一句紧接着开始，挂起标记会被新任务的 `TaskStarted` 兑现——新任务刚建好就被 finish。

修法：`start_task`、`reset`、`cancel`、`TaskFailed`、`on_lost` 五处全部清零。输入法一个进程连说几十句，任何一次"握手期松手"都会污染后续任务，这是长驻进程的必现路径，而不是边角情况。

**测试覆盖说明（如实）**：为此写过回归用例，但 mock 注入 `task-started` 后事件始终不到达（`states=(Connected, Starting)`、`events=0`），无法构造可观测断言，已撤除。该项目前只由代码审查覆盖，属已知测试缺口。

### 1.2 `acc` 与 soxr 状态残留（P0）

`start_task` 不清输入聚合缓冲、不重置重采样器。soxr 是有状态滤波器，带着上一句的历史进新句，表现为新句开头多出旧句尾音、首字位置偏移。修法：`start_task` 里 `acc.clear()` + `rs.reset()`。

### 1.3 `flush_and_finish` 先置 `finished` 再投递（P0）

投递失败时 `finished` 已为真，不再重试，任务永远等不到 `TASK_FINISHED`，宿主卡在"等结果"。修法：投递成功后才清 `acc`、成功后才置 `finished`；失败可直接重试且幂等。一次网络抖动不应该升级成一次卡死。

## 2. 契约写进头文件

- **回调**：任务线程同步派发；回调内不得阻塞、不得重活；不得在回调内 `free` / `reset`（会等自身任务退出）。
- **失败**：`TASK_FAILED` 是终态，必须显式 `reset` 才能再 `start_task`，不自动回 Idle。自动回 Idle 会让宿主分不清"失败"与"正常结束"，错误处理失去锚点。
- **断线**：`CONN_LOST` 即本句作废，服务端任务已销毁，不承诺续传；宿主应清空当前候选。
- **收尾**：`TASK_FINISHED` 不是 `free` 信号，迟到 `SENTENCE_FINAL` 仍会到（实测 1.0–1.5 s），会话对象要保留到收尾窗口结束。

## 3. 删了什么

只删"无引用、无外部契约、无测试依赖"三者同时成立的：

| 删除项 | 位置 | 理由 |
| --- | --- | --- |
| `C_ABI_MISMATCH`(1011) + `_abi_mismatch_code()` | `error.rs` | 全仓无引用；ABI 不符已由加载期 `soname` 拦截，错误码是空壳 |
| `SecretString` | `config.rs` | 无构造点、无读取点 |
| `backpressure_metrics()` | `session.rs` | 无调用方，指标已由 `get_stats` 承担 |
| `input::ResampleError` 再导出 | `input/mod.rs` | 内部错误已统一映射为 `QwenAsrError`，再导出会被误当成稳定 API |
| `mod tests` 缺 `#[cfg(test)]` | `input/resample.rs` | 测试模块被编进 release 产物，白增体积与告警 |
| 宿主侧启动缓冲 | `ctrl_talk.c` | 库内已有启动缓冲，宿主再攒一份是双重缓冲，还会掩盖库的丢音问题 |
| 冗余 `unsafe` 块 | `tests.rs` | Rust 1.90 下该 FFI 调用已安全 |

## 4. 验证

| 项 | 结果 |
| --- | --- |
| 单测 | 61 passed / 0 failed / 3 ignored |
| release 构建告警 | 0 |
| 导出符号 | 20（与头文件一致，ABI 3 未变） |
| demo 自检（16 kHz 直喂，17.3 s） | 文本完整；握手 493 ms、FTL 493 ms、EUL 1372 ms、本地 14.1 µs/次、RTF(local) 0.00011 |

EUL 1372 ms 比 3.0.0 记录的 530 ms 高，原因是自检把整段 17.3 s 素材一次喂完后才 flush，末块与尾句处理都压在收尾阶段；与真实麦克风"边说边喂"不同构，不作横向比较。

## 5. 还没闭环

- **P1 实现**：写超时、失败自动回 Idle（决定不做，保持显式 reset）、短语音/低电平事件出口——契约已写，代码未动。
- **P2 工程化**：8 小时长跑与 TSan/ASan、"连续 500 句"压测、install / pkg-config / CI。
- **白名单**：`audio_frame_ms` 代码接受 `[100,128,160]`，192 实测可用但未进白名单；若要正式支持 192，需扩白名单并重跑切片对比。
- **`get_input_info` 与 stats 扩展**（`resample_ms`、`frames_aggregated`）：仍未实现，ABI 目标 22 符号当前 20。

建议下一步：先补门控/事件面，再一起做 `get_input_info` 与 stats 扩展，避免再改一次版本号；随后把"握手期喂音不丢""握手期收尾不丢"从自检升级成 T0 门禁用例。
