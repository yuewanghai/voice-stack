# Changelog

## [3.0.6]

任务边界收敛为一条缓冲带：`start_task` → `TaskStarted` 期间只有 `startup_buffer` 一条队列，三条启动路径（链路可用 / 链路不在 / 以为可用实则已断）共用同一流程。

- **删除 `preroll_frames` 与预录环**：预录归宿主。内核 `IDLE` 期 `feed_pcm_frame` 一律 `1003`（原“开启预录时 `IDLE` 放行”的门禁取消）。
- **新增帧长契约**：`feed_pcm_frame` 的 `len` 必须等于 `audio_frame_ms × 32`（100→3200、128→4096、160→5120、192→6144 B），不符返回 `1002 INVALID_PARAMETER`。删除 `max_frame_bytes`。
- **192 ms 档进白名单**（`ALLOWED_AUDIO_FRAME_MS = [100,128,160,192]`）：真云 A-14 实测 10 s / 17.9 s 语料均正常出字与收尾；回归 `frame_tier_192ms_accepted_and_len_enforced`。
- `tail_frames`（0–8，默认 0）：`finish_task` 后补收 N 帧再发 `finish-task`；窗口内再次 `start_task` 撤销收尾、`task_id` 不变。不再要求 `preroll_frames > 0`。
- 启动缓冲携带单调序号、**先发后弹**；启动期续跑用新 `task_id` 重放 `seq > sent_seq`，只续一次，配额耗尽 `TASK_FAILED(RETRY_EXHAUSTED)`；断链时积压 > 8 帧不续跑，`TASK_FAILED(RESUME_ABANDONED)`。
- 新增排空节流闸门：`flush_batch_frames`（4–64，默认 16）、`flush_backlog_frames`（0–64，默认 0 = 不限速）、`flush_catchup_x`（1.0–4.0，默认 2.0）。
- 任务在非缓冲期判死时补抛 `TASK_FAILED(CONNECTION_LOST)`。
- **对端拒绝归类**：close `1008 / 1009 / 1011 / 4xxx` 一次即 fatal；其余码同一 `code|reason` 连续两次也升级 fatal（`CoreError::Fatal`，对外 `1008`，事件码 `CLOSE_<code>`）。fatal 不重连、不续跑。`1006` 不归类（半开链路即它）。
- **`QwenAsrStats.lag_frames`**（占原 `reserved[1]`，结构仍 152 B）：本任务内待发帧数峰值，`start_task` 归零。
- **修 `idle` 双窗口退化**：上行每帧的 `arm_idle` 会把首窗到点后的截止点按 `last_inbound` 重算出过去时刻，2× 退化为 1×（真云实测 3000 ms 在 3.06 s 判死）。改为 `idle_strikes > 0` 时不再重算。新增回归 `idle_double_window_survives_continuous_sending`。
- **修 `tail_frames` 收尾卡死**：`tail_frames > 0` 且宿主松手后停喂时，任务永久停在 Streaming。增加 `tail_deadline = max(2×audio_frame_ms, 200 ms)` 兜底，帧到齐则提前清；回归 `tail_window_times_out_when_host_stops_feeding`。
- **修尾帧兜底窗口未随 N 缩放**：固定 `2×frame_ms` 会把 `tail=8` 掐成 2。改为 `min((tail+3)×frame_ms, 3000 ms)`；真云 `tail=0/2/8 → EUL 248/901/1668 ms`。回归 `tail_window_scales_with_tail_frames`。
- 单测 67 → 82 条；黑盒 7 → 9 项。

### 内部重构（无行为变更）

- `src/session.rs`（1568 行、51 个函数、单个 `impl SessionTask`）拆为 `src/session/` 下 8 个文件：
  `mod`(300) / `shared`(177) / `connect`(251) / `task`(217) / `audio`(215) / `inbound`(198) / `keepalive`(153) / `fault`(115)。
- 纯移动：函数体、分支、注释逐一比对无差异（逐行多重集比对结果：缺失 0 行，新增仅 `pub(super)` 与 `mod`/`use` 声明）。
- 唯一改动是可见性：跨文件互调的 51 个方法标 `pub(super)`；`SessionShared` 的 `conn/task/config` 三个锁字段标 `pub(super)`，其余字段对本模块后代天然可见，未标注。
- 验收：零告警；单测 81 passed / 0 failed / 3 ignored；黑盒 9 项全过；导出 `qwen_asr_*` 符号仍为 21 个。

### 测试与工具（3.0.6 第二轮）

- `src/tests.rs`（2572 行）拆为 `src/tests/`：`mod` 留共享设施（Mock 传输层、探针、录制器、23 个辅助项），用例分 `pure`(30) / `e2e`(6) / `transport`(9) / `keepalive`(13) / `task`(17)，统一 `use super::*;`，纯搬移。单测 82 passed / 3 ignored。
- 新增 `tools/half_open_proxy.py`：明文 `ws://` 中转真云 `wss://`，支持停下行（半开）、注入 close 帧、上行按倍率限速；`accept_3_0_6.py` 增设 `t2b` 阶段（3 用例，无需 root）。
- 新增 `tools/host_e2e_latency.py`：按整帧节奏模拟声卡回调，量"开口→首个非空 partial"，并记每次 feed 耗时；输出冷启动/预热两种 p50/p90。
- `cloud_rate_probe.py` 帧档 choices 加 192；`accept_3_0_6.py t1` 帧档矩阵加 192。

本项目遵循语义化版本（SemVer）。`ABI_VERSION` 仅在不兼容的 C ABI 变更时递增；产品补丁版本不改变既有结构体布局与枚举取值。

## [3.0.5]

- 新增 `pong_timeout_ms`（默认 15000，3000–30000，须 <= `ping_interval_ms`），Pong 窗口不再由 Ping 间隔派生。
- `QwenAsrStats` 新增 `pong_late_count`（占用原 `reserved[0]`，结构仍 152 B）。
- 新增单测 `pong_timeout_is_independent_of_ping_interval`。

## [3.0.4] - 2026-12-05

- 修 `idle_timeout_ms` 误判断连：仅在音频在途时计时，静默交给 Ping/Pong。
- 统一 128 ms 帧，撤销首块短帧（真人语料 A/B 无收益）；新增 `intermediate_emit_ms`（0–1000，默认 0）尾沿节流。
- 新增 `prewarm_connection`（默认关闭）：先建链、按键再建任务。
- `QwenAsrStats` 144 → 152 B，新增 `intermediates_coalesced`；ABI 仍为 v3，21 符号不变。

## [2.0.2] - 2026-12-05

### 联合包修正（本库无接口/行为变更）

- 版本随 `voice-stack-2.0.2` 联合升版；`ABI_VERSION` 仍为 1，`QwenAsrStats` 88 B，18 个导出符号不变。
- 澄清喂帧返回码：`feed_pcm_frame()` 同步 0 只代表进入 64 槽命令通道；启动缓冲满由会话任务异步拒绝，只体现在 `queue_rejected` / `last_error`，不会同步返回 1004。
- 澄清补发节奏：`flush_startup_buffer` 为循环直发，无 2× 节流；2× 只适用于宿主侧环缓存（README 已写明）。

## [2.0.1] - 2026-12-04

### 联合包修正（本库无接口/行为变更）

- 版本随 `voice-stack-2.0.1` 联合升版；`ABI_VERSION` 仍为 1，`QwenAsrStats` 88 B，18 个导出符号不变。
- 修正 README 中“背压指标未跨 C ABI 上抛”的过期描述：帧账与 `queue_depth` 自 2.0.0 起已由 `qwen_asr_session_get_stats` 导出。
- 其余修正属组件 `audio-preprocessor`（flush 幂等、flush 后 feed 返回 2003）；core 源码仅版本号变化。

## [2.0.0] - 2026-12-04

### 版本统一（产品版本跃迁，ABI 不变）

- 与 `audio-preprocessor` 统一发版号 **2.0.0**，并改为同一发行包 `voice-stack-2.0.0.tar.gz` 交付（双 `.so` + 双头文件 + 双源码 + 全部文档 + `VERSION` / `MANIFEST.sha256` / `verify.sh`）。
- **`ABI_VERSION` 仍为 1**，`QwenAsrStats` 仍为 88 字节，结构体布局、枚举取值、错误码、导出符号集合（18 个）均未变；`SONAME` 仍为 `libqwen_asr.so.1`。2.0.0 只改产品版本与交付形态，不含二进制语义变更。
- 头文件新增编译期宏 `QWEN_ASR_VERSION "2.0.0"`，供宿主在编译期与 `qwen_asr_version()` 运行期双向比对。
- `scripts/dist.sh` 显式校验 SONAME 与版本号，产物布局固定为 `libqwen_asr.so.1` + `libqwen_asr.so` 软链。

## [0.1.4] - 2026-12-04

### 变更（加法式 ABI 扩展，布局与枚举不变，`ABI_VERSION` 仍为 1）

- **新增 `qwen_asr_session_get_stats(const QwenAsrSession*, QwenAsrStats*)`**：只读统计快照，把此前只在库内累加的背压计数与帧账导出，用于判定“静默丢样为零”。字段：
  - `frames_submitted` 已投递到一级命令通道的音频帧数（1004 未投递不计）；
  - `frames_buffered` 成功进入待发缓冲的帧数（含 DropOldest 替换后的新帧）；
  - `frames_sent` 成功上行帧数；
  - `queue_dropped` / `queue_rejected` DropOldest 丢弃与缓冲满拒绝（静默丢样主指标）；
  - `channel_full` 一级命令通道满（1004）次数；
  - `queue_depth` 当前待发帧数快照；
  - `last_task_audio_ms` 上一任务服务端 `usage.duration` 折算毫秒，`-1` 表示不可用。
- **`QwenAsrStats` 版本化前缀**：`struct_size` 由调用方填写，库按 `min(struct_size, 88)` 写入并回填自身尺寸；`struct_size < 8` 返回 1002、`out` 为空返回 1001。旧宿主使用较小结构调用不会越界写。
- **启动缓冲拒绝计数修正**：`TaskState::Starting` 下启动缓冲满拒新帧时，此前未累加 `queue_rejected`，与稳态队列语义不一致；已补齐。
- **任务边界复位**：`start_task` 把 `last_task_audio_ms` 复位为 `-1`，避免上一任务的用量被误读为当前任务。

### 用途（解锁的测试判据）

- 测试方案 v1.1 的 S-06、§12.1 与门控 A/B 的“静默丢样为零”不再是不可判定项：`queue_dropped == 0 && queue_rejected == 0` 为本地判据；
- `last_task_audio_ms` 与宿主本地上行音频时长对账，覆盖“宿主侧已上行、服务端内部丢弃”的盲区；
- 对账关系（修正版）：
  - `frames_submitted = frames_buffered + queue_rejected + 在途命令帧`（1004 帧未进入 `frames_submitted`，由 `channel_full` 单独计数，不可用两者相减）；
  - `frames_buffered = frames_sent + queue_dropped + queue_depth + 清理/断连丢失帧`；
  - `last_task_audio_ms` 与本地音频时长对账容差为 `500 ms + frame_ms + 残帧`（服务端 `usage.duration` 四舍五入到整秒）。

### 测试与构建

- 新增 3 个测试：`stats_abi_prefix_contract_and_error_codes`（全尺寸/8 字节前缀/空指针/长度不足）、`stats_zero_on_gate_rejected_feed`（Idle 门禁 1003 不计账）、`stats_track_buffered_sent_and_usage_duration`（3 帧全链路 + `usage.duration=1.0 s → 1000 ms`）。
- `cargo test --offline --lib`：49 passed + 1 ignored（`QWEN_ASR_KEY` 门控真实 wss 冒烟）；`cargo clippy --all-targets -D warnings` 0 告警。
- 版本号升至 `0.1.4`；导出符号由 17 个增至 18 个（`qwen_asr_*`），SONAME 仍为 `libqwen_asr.so.1`。

### 文档更正（同日，不涉及二进制）

- 对账公式改写：1004 帧不进入 `frames_submitted`，不能用 `submitted - buffered` 反推；正确关系为 `submitted = buffered + rejected + 在途命令帧`。
- `usage.duration` 四舍五入到整秒，`last_task_audio_ms` 的对账容差由"1 帧"修正为 `500 ms + frame_ms + 残帧`；头文件同步。

### 已知限制

- `last_task_audio_ms` 依赖服务端 `usage.duration` 语义（当前按“音频秒数”折算）；若服务端口径变化，对账判据需重标定。
- 统计为独立原子读，非跨字段强一致；并发喂帧时快照可能瞬时不自洽，判据应取任务结束后的终态值。

## [0.1.3] - 2026-12-04

### 变更

- **音频分帧默认档位 128 ms**：新增配置项 `audio_frame_ms`，默认 `128`，允许 `100` / `160`；其他值在 `configure()` 阶段返回 `INVALID_CONFIG`。核心库仍不校验实际帧长、不分块，按帧透传；该值只用于容量折算与诊断日志（设计文档 §3.4、§9.2）。
- **`queue_capacity` 默认值改为按块时长折算**：未显式配置时取 `20000 / audio_frame_ms`（128 ms → `156` 帧，100 ms → `200`，160 ms → `125`），使积压窗口保持在 20 s 量级，避免改块时长导致缓冲时长静默漂移。显式写入 `queue_capacity` 后不再被档位覆盖（新增内部字段 `queue_capacity_auto`，不进 ABI）。
- **任务启动诊断日志**：`start_task` 输出 `音频分帧 X ms；队列容量 N 帧 ≈ M ms 缓冲上限`，把块时长与积压窗口的耦合显式暴露在运行日志里。
- **头文件契约补充**：`qwen_asr.h` 的 `feed_pcm_frame` 注释写明默认 128 ms（4096 B / 2048 采样点）、可选 100 / 160 ms，以及“残帧须由宿主 flush、库不补零”。
- **版本串改为编译期取值**：`abi.rs` 的 `LIB_VERSION_C` 由硬编码 `b"0.1.2"` 改为 `concat!(env!("CARGO_PKG_VERSION"), "\0")`，修复静态串与 `Cargo.toml` 版本不一致导致 `qwen_asr_version()` 返回旧版本号的问题。

### 依据（§9.2 实测，环境快照非 SLA）

- 同一端点 / 模型 / 素材，仅改分帧字节数与实时节拍：首字（音频起）128 ms 258.6 ms < 100 ms 303.6 ms < 160 ms 322.9 ms（短素材 8 轮，中素材 5 轮，波动区间 258.1–259.3 / 302.7–304.2 / 321.7–324.0）；
- 帧数相对 100 ms：128 ms −20%～−23%，160 ms −37%～−38%；7.8 s 极速灌入 100 ms 79 帧触发 1 次 `1004`，128 ms 61 帧 / 160 ms 49 帧均不触发；
- 尾延迟与 RTF 三档接近；极速场景方差大，无稳定结论，不作选型依据；
- 结论与“服务端内部窗口接近 2048 采样点”一致：128 ms 对齐，160 ms 越窗后首字反而回落到比 100 ms 更慢。

### 测试与构建

- 新增 5 个配置单测：默认 128 ms 与折算容量 156；三档分别折算 200 / 156 / 125；`120` ms 档位被拒；显式 `queue_capacity` 优先于档位且不被热更改写；热更改档位时自动容量同步折算。
- `cargo test --lib`：46 passed + 1 ignored（ignored 为 `QWEN_ASR_KEY` 门控真实 wss 冒烟）；`cargo clippy --all-targets` 0 告警；`cargo build --release` 导出 17 个 `qwen_asr_*` 符号不变，SONAME `libqwen_asr.so.1` 不变。
- 版本号升至 `0.1.3`；ABI 布局未变，`ABI_VERSION` 仍为 `1`。

### 待补 / 已知限制

- 三档对比仅覆盖单区域端点、当前模型版本与有限素材；换模型 / 区域 / 服务端升级需复测，不对外承诺“128 ms 更快”。
- 128 ms 偏离官方推荐的约 100 ms 时长（字节数 4096 B 仍在 1 KB～16 KB 区间内）。
- 10 ms 采集回调下 128 ms 为 12.8 个回调，余数缓冲由宿主音频接入层维护；库侧不介入。
- 极速 / 离线批量转写场景的分帧结论未定；此前列出的 usage 指标 ABI 出口、弱网与断网复测、账单口径等后置项状态不变。

## [0.1.2] - 2026-12-04

### 变更

- **保活默认值**：`ping_interval_ms` 默认 `0`（禁用）→ `30000`（30 s）；`heartbeat` 应用层静音保活保持默认关闭，配置插槽保留，是否启用待静音帧计费归属账单核对后定稿。
- **Pong 失步判定（P1）**：发出 Ping 后登记在途应答窗口（2× Ping 间隔），收到 Pong 即清零；窗口内未收到 Pong 判定链路失步并走断连流程。仅在没有在途未应答 Ping 时设定截止时刻，后续 Ping 不刷新 deadline，避免保活间隔短于超时窗口时失步永不判定。
- **close code / reason 内部留存**：解析 WS close 帧的关闭码与原因，记入 `last_error` 与诊断日志；对外事件仍归一化为 `ConnectionLost`，是否对外区分“计划内关闭 / 异常断链”属 ABI 演进，待拍板后以追加事件变体落地。

### 可观测性（本期内部可读，不跨 C ABI）

- 音频队列增加累计入队 / 丢弃最旧 / 拒绝新帧计数；共享区累加队列丢弃、队列拒绝、命令通道满（1004）三类计数。读取访问器与指标 ABI 出口后置，本期不新增导出符号、不改结构体布局。

### 测试与构建

- 新增：队列丢帧 / 拒绝计数单测；Pong 超时未应答判定链路失步并抛 `ConnectionLost` 的回归；对端 close 帧 code / reason 留存到 `last_error` 的回归。
- `cargo test --lib`：41 passed + 1 ignored（ignored 为 `QWEN_ASR_KEY` 门控真实 wss 冒烟）；`cargo clippy --all-targets` 0 告警；`cargo build --release` 导出 17 个 `qwen_asr_*` 符号，SONAME `libqwen_asr.so.1` 不变，无 `libssl` / `libcrypto` 动态依赖。
- 版本号升至 `0.1.2`；ABI 布局未变，`ABI_VERSION` 仍为 `1`。

### 待补 / 已知限制

- usage token、队列深度与背压指标的 ABI 出口后置；flush / 发送泵节拍节流仍归宿主喂入侧。
- 弱网抖动、真实断网重连成功路径、多区域端点、长时浸泡压测待外部条件（root / 区域密钥 / 长时间占槽）。
- ping 帧、Idle 静音帧、失败任务是否计费，热词 / 上下文 token 单价，并发槽位与 RPM 阈值待控制台账单与限流页核对。

## [0.1.1] - 2026-12-04

### 修复

- **事件字符串 NUL 结尾（P0）**：`abi.rs` 为回调事件字符串引入 `EventStrings` + `CString` 所有者，剔除内部 NUL，消除 C 侧 `strlen` / `printf` 越界读；字符串仅本次回调期间有效。
- **`task-failed` 错误字段解析（P0）**：`protocol.rs` 在 `header.code/message` 之外兜底补读 `header.error_code/error_message`，对齐 golden 样本第 15 条（`payload` 为空对象、错误字段位于 header）。
- **wss 加密后端（P0）**：rustls 显式启用 `ring` 静态后端，避免 TLS 握手时缺少 CryptoProvider 导致 panic。
- **会话退出兜底（P3）**：`free` 先置共享 `AtomicBool` 退出标志，再投递 `Shutdown`；命令通道持续拥塞时任务下一次被唤醒即退出，不滞留全局 Runtime。

### 变更

- 版本号由 `0.1.0` 升至 `0.1.1`；ABI 布局未变，`ABI_VERSION` 仍为 `1`。
- 清理无消费者的鉴权字段判定死代码（`is_auth_field`）；鉴权不可热换判定在配置解析分支内联保留。
- `samples/golden_samples.jsonl` 中真实 `task_id` / `request_id` / `task_uuid` 替换为占位符，保留字段结构与嵌套对齐价值。

### 测试与文档

- Rust 门控真实 wss 冒烟改为确定性触发 `task-failed`：`start → 等 TaskStarted → 不喂音频直接 finish → 等 TaskFailed`，断言错误码 / 消息非空；该用例经 `TestHandler`，不穿越 C ABI 字符串层。
- 新增 C 侧 ABI 冒烟骨架 `examples/abi_smoke.c`：回调内对 `text / error_code / error_msg` 做 `strlen` + 拷贝受控读取，建议在 AddressSanitizer 下本地运行；依赖真实密钥与 ASan 环境，暂不纳入无密钥 CI 常规用例。
- 补退出兜底单元测试：命令通道打满、`Shutdown` 无法入队时置 quit 标志，任务被命令消费唤醒后退出，结束信号在超时前置位。
- 文档降级冒烟覆盖的过度声明：事件字符串 NUL 结尾的 C 侧覆盖归 `abi_smoke.c`，`task-failed` 协议字段解析归单元测试 `parse_task_failed_header_error_fields`；测试计数口径写清为 `38 passed + 1 ignored`。

### 待补 / 已知限制

- 空闲计划内关闭（close 1000 / `Bye`）与异常断链当前均归一化为 `ConnectionLost`，`close_code` / reason 未上抛；区分两者属于 ABI 演进，待拍板。
- 启动缓冲 flush 为循环直发，未在库内做节流；极端长 `Starting` 窗口下可能形成一次上行 burst，节流节拍目前由宿主侧控制。
- 队列深度、丢帧 / 背压计数尚无 ABI 指标出口；列为后置可观测性项。
- 弱网抖动、真实断网重连成功路径、多区域端点、长压测；ping 与 Idle 静音帧的计费归属、并发 / RPM 配额与超限关闭码，待账单与控制台核对。
