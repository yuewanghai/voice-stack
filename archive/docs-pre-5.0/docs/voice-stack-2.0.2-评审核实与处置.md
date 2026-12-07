# voice-stack 2.0.2 第二轮评审核实与处置

> - 复核对象：`voice-stack-2.0.1` 及测试方案 v2.1、路线图 v2.1
> - 产出对象：`voice-stack-2.0.2`（两库 `2.0.2`，ABI 均为 1，SONAME 均为 `.so.1`）
> - 核实方式：逐条读代码、跑测试、对包内 `.so` 跑 C 探针；不靠文档自证
> - 日期：2026-12-05

## 0. 结论

- 本轮 16 项判据**全部成立**：其中 1 项是代码缺陷（`flushed` 被配置重建绕过），其余 15 项是测试方案、路线图或注释的表述问题。
- 上一轮 6 个实现缺陷的修复被独立确认，没有回退。
- 唯一需要改代码的是第 5 项。已在 `apx_configure` / `apx_update_config` 的重建分支继承 `flushed`，并补了集成测试；C 探针实测轻路径与重建路径的 feed 都保持 2003。
- 组件侧观测性（`gate_buf` 水位、分阶段耗时、overrun 游程）确认无出口；本轮不硬造读数，按评审给的第二条路径处理：相关判据标“不可判定”，并把“加 getter/日志”写成批次 3 的显式交付物。

## 1. 主要问题（6 项）

| # | 评审判据 | 核实结论 | 证据 | 2.0.2 处置 |
| --- | --- | --- | --- | --- |
| 1 | B-05 启动缓冲满不会同步返回 1004；`TaskStarted` 后 core 无 2× 节流 | 成立 | `abi.rs` `post()` 对 `try_send` 成功返回 0；`session.rs` Starting 分支满时 `bump_queue_rejected()` 并丢弃，不回传调用方；`flush_startup_buffer()` 为 `while pop → send_binary` 直发 | B-05 改为“同步 0、异步拒绝看 `queue_rejected`/`last_error`；1004 仅命令通道满；core 直发 burst”。2× 只保留在宿主环缓存语境 |
| 2 | §17.4 对账式漏了 500 ms | 成立 | §12.6 与 `qwen_asr.h` 均已写 `500 + frame_ms + 残帧`，§17.4 仍写 `frame_ms + 残帧` | §17.4 改为含 500 ms；与头文件、§12.6 三处一致 |
| 3 | P/L/S 的组件侧水位、阶段耗时无出口 | 成立 | 组件无日志、无 getter；`ApxStats` 只有 `dropped_output_samples` / `infer_*` 总数，没有 `gate_buf` 深度与 stage timing | P 队列水位、超预算游程、§5.3 分解、S-02/L-02 标“不可判定”；批次 3 增加“组件观测性交付”，工期由 3–4 调到 4–6 人日 |
| 4 | S-06 的 0.5× 消费需要限定时长 | 成立 | 128 ms 档 `queue_capacity=156` 帧，约 20 s；0.5× 消费约 40 s 后必然 `DropOldest` | 拆短窗（T≤30 s，`queue_dropped==0`）与长窗（T≥60 s，允许丢样但必须计数对账）；`frames_sent` 对账只在排空后做 |
| 5 | `flushed` 被配置重建绕过 | 成立 | `apx_configure`/`apx_update_config` 在 `same_vad_setup` 为假时新建 `Pipeline`，`flushed=false`；实测 `rebuild_update=0 feed=0` | 重建时继承旧句柄 `flushed`；新增方法 `is_flushed()`/`inherit_flushed()`；集成测试与 C 探针均断言重建后 feed 仍 2003 |
| 6 | §12.6 静默点等式漏“清理/断连丢失” | 成立 | `clear_local_buffers()` 被 `TaskFinished`/`ConnectionLost`/`reset` 调用，只清队列、不计数 | §12.6 加范围：只对“正常完成、无断连、无 reset、结束前队列已排空”的任务成立；reset 时记录 `queue_depth` 快照，>0 视为测试操作丢弃 |

## 2. 中低优先级（10 项）

| # | 评审判据 | 核实结论 | 2.0.2 处置 |
| --- | --- | --- | --- |
| 1 | B-12 的 ±20% 抖动与“不断言速率”冲突 | 成立 | 删除抖动判据，只保留“进入 `Starting` 即停、不常驻” |
| 2 | B-13 的 `begin/end + dropped` 不是完整等式 | 成立 | 改为 `sum(AUDIO_BLOCK.pcm_len/2) + dropped_output_samples == ApxStats.input_samples` |
| 3 | B-04 的“事件序列齐全”未定义，且 reset 不发事件 | 成立 | 四分支分别写清是否应有 `TaskFinished`；`reset` 本身不发事件；统一断言无残留段、gate 归零、`queue_depth==0` |
| 4 | §17.1 第 16 条仍留在途命令帧 | 成立 | 改为静默点两条等式，删除“在途命令帧”，清理/断连另列范围 |
| 5 | V-05 轻路径漏 `vad_gate_audio` | 成立 | `vad_gate_audio` 不在 `same_vad_setup`，会走原地热更；已补进 V-05 |
| 6 | S-03“10 s feed 无 >50 ms 毛刺”调用级不可判定 | 成立 | 改为“仍按 `frame_ms` 切块、总样本一致；不设调用级毛刺，延迟按 P95/P99” |
| 7 | S-10“计数与实际丢样相等”未区分事件数与样本数 | 成立 | 改为“事件次数 == 丢块数；`dropped_output_samples` 增量 == 事件 `dropped_samples` 末值差” |
| 8 | `pipeline.rs` 注释仍写重复 flush 重发事件 | 成立 | 注释改为“完全 no-op”；与实现、设计 §3.3、V-07 一致 |
| 9 | 组件 README 与两个 `dist.sh` 注释仍写 2.0.0 | 成立 | 全部同步到 2.0.2；脚本版本仍从 `Cargo.toml` 读，不影响构建 |
| 10 | 测试方案引用的 `pipeline.rs:208/:717` 已漂移 | 成立 | 改为函数名 `Pipeline::gated()` / `Pipeline::degrade_target()`，不再依赖行号 |

## 3. 评审未要求、但本轮一并做的

- 两库版本、头文件宏、包 `VERSION`、`verify.sh`、`build_bundle.sh` 统一到 **2.0.2**；ABI 仍未变。
- 测试方案升到 **v2.2**、设计规范升到 **v2.2**、路线图基线改 2.0.2；门禁第 13 条仍由 `verify.sh` 实跑。
- V-07 增补“轻路径与重建路径都不得绕过 flush 边界”，与代码修复对应。
- 组件测试新增重建分支断言，集成用例仍为 23 条（在原有用例内扩展，不新增编号）。

## 4. 验收结果

| 项 | 结果 |
| --- | --- |
| 组件单测/集成 | 29 + 23 全绿；`--no-default-features` 28 + 23 全绿 |
| core | 49 passed + 1 ignored |
| clippy | 两库、两种 feature 组合 `-D warnings` 均 0 告警 |
| C 冒烟 | `version=2.0.2 abi=1`、`SMOKE OK` |
| flush/重建探针 | `flush2` 音频 0、事件 0；flush 后 feed 2003；轻路径后 2003；重建后 2003；reset 后 0 |
| 包自检 | `verify.sh` PASS：14/18 符号、SONAME `.so.1`、宏 2.0.2、`ApxEvent=72`、`ApxStats=96`、`QwenAsrStats=88`、软链、MANIFEST |

探针实际输出：

```text
flush1=0 audio_delta=3259 events_delta=1
flush2=0 audio_delta=0 events_delta=0
feed_after_flush=2003
light_update=0 feed=2003
rebuild_update=0 feed=2003 (expect 0/2003)
feed_after_reset=0
event=72 stats=96
```

## 5. 仍未决

1. **组件观测性**：批次 3 交付 `gate_buf` 水位、stage timing、overrun 游程；交付前 P/L/S 相关判据不得报绿。
2. **I-09b**：构造期缺 ORT 的失败被 `OnceLock<Result>` 永久缓存，同进程不能恢复；当前按“须重启进程”写。
3. **`usage.duration` 口径**：是否只计语音段未标定；标定前只作告警。
4. **Q 系列标注集**：≥30 min、≥5 说话人、帧级，2–3 人日加成本，未排期。
5. **`silence_hold_ms`**：与 `speech_pad_ms` 语义重叠，是否新增未定。
6. **每句柄一份 ORT 会话**：与设计 §6.1“可共享”不一致，倾向改文档。
