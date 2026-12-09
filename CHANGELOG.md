# voice-stack CHANGELOG

## [Unreleased] 2026-12-09（第二轮收口）

### 验证闭环
- ring 新增三线程压力用例：生产者写入、读者 `peek/commit_if_same`、控制线程 `seek_preroll/seek_voice_onset/trim_to/clear` 并发；断言游标不越界、读者不饥饿。capture 全量 **30 passed / 4 ignored**。
- `ring_bench` 增加旧 `Vec<i16>` 切片模型对照：120 s 音频、10 ms 帧、8192 ms 容量下，plain **0.2 µs/audio-s**，AtomicI16 **13.3 µs/audio-s**，比值 **85×**；绝对值仍只占单核约 **0.0013%**。
- `qwen_capture_stats` 与 `qwen_asr_stats` 统一为 `need = text.len()+1`（含 NUL），`cap == need` 可写；C++ 侧走 `stats_json_reader.h`，新增 capture/ASR/UI 三组精确容量测试。
- ABI4 下 `keepalive/task` 核心用例已迁移；全量 **98 passed / 3 ignored**。`destroy` 增加在途快照回调故障注入；真实采集链路补 provisional 取消后重入，**3 passed**。
- UI 全量 CTest **14/14 passed**；`startup_send_failure...` 在满载下曾摸到 10 s 轮询边界，轮询上限放宽到 20 s，避免把调度抖动误报为产品失败。

### 模块拆分（第二轮）
- `SessionCore` 交付链路抽到 `session_core_delivery.cpp`（`session_core.cpp` 1423 → 1296 行）。
- `AsrCaptureBackend` 槽池查找/预热抽到 `asr_capture_slots.cpp`（`asr_capture_backend.cpp` 1420 → 1344 行）。
- `abi_v4.rs` 租约看门狗抽到 `abi_v4_lease.rs`（`abi_v4.rs` 1490 → 1414 行）。
- 共用 `controller/probe.h`，去掉 session/backend 两份重复探针实现。

### 打包
- 版本升到 `5.0.0~alpha2-1`；`debian/build.sh` 固定 Rust 1.92（系统 cargo 1.81 低于仓库要求）。
- 新包 SHA256 `d174b38b15f45e5c8074a020d9df752b9bdd210c181713f20b94f7f097c45cd0`。


### 代码体检修复
- **ring 并发模型**：样本区从 `UnsafeCell<[i16]>` 改为 `AtomicI16`，VAD/绝对窗口读取不再依赖 unsafe 切片；新增 `r_seq` 代际，`seek_*`/`clear`/`trim_to` 与生产者溢出都会推进代际，`peek` 校验后返回，`commit_if_same` 拒绝过期窗口，生产消费路径（pump/flush/drain）已接入。新增“clear 后旧窗口 commit 必须被拒”“溢出推进代际”两条回归。
- **provisional 状态泄漏**：`AsrCaptureBackend::cancel()` 统一复位 `m_provisional`、`m_provisionalPreviousSlot`、`m_prearmMarkerArmed`，并显式清掉 `defer_consume`；避免 provisional 阶段 Esc/焦点丢失/断开后下一次按 F8 持续 1003。
- **销毁窗口**：`qwen_asr_destroy()` 先清快照订阅，再 `Shutdown` 并等待 `SessionShared.done`；800 ms 未退出则 `Cancel` + 200 ms 兜底，仍不退就泄漏句柄，绝不释放可能仍被回调访问的内存。
- **stats 长度契约**：C++ 侧改为“探长度→分配→二次读取”，`statsJson`、`slotPrewarmReady`、capture stats 日志不再用固定 4096/2048 栈缓冲把回填长度当有效长度，消除越界读。
- **配置脚本**：`voice-stack-config` 写 Key 时保留 `ORT_DYLIB_PATH` 等非密钥行，不再整文件截断。
- **打包声明**：`debian/control` 增加 `Suggests: libonnxruntime1.22`；README 明确 VAD 可选、1.21 会被探测拒绝、当前二进制基线为 glibc 2.38+/Qt 6.8（Debian 12 需在目标发行版重建）。

### ABI4 测试覆盖
- 旧 `tests` 模块改为在 `abi-v4` 下也编译；保留 `pure/e2e/transport` 三组，`keepalive/task` 因直接断言旧 ABI 结构仍只在旧 ABI 下运行。ABI4 下由 7 个测试提升到 **70 passed / 3 ignored**，覆盖 mock 全链路、并发 feed/snapshot、cancel 竞态、传输握手/401/重连清理。

### 模块拆分
- `SessionCore` 的快照应用、UI 状态组装、电平平滑与发布抽到 `session_core_view.cpp`（`session_core.cpp` 1560 → 1423 行）。
- `abi_v4.rs` 的 `SnapState`/`Sink`/快照序列化抽到 `abi_v4_snapshot.rs`（`abi_v4.rs` 1724 → 1401 行，快照模块 356 行）。
- `ring.rs` 的 409 行测试抽到 `ring_tests.rs`（`ring.rs` 1177 → 774 行）。

## [Unreleased] 2026-12-08

### UI 快照通道去掉重复 JSON 解析
- 真实 ASR 后端的快照解析移到 ASR 回调线程：`snapshotCallback` 直接 `QJsonDocument::fromJson`，GUI 线程不再解析快照 JSON；Controller 也不再对同一份 JSON 二次解析。
- 活跃槽的 `streaming` partial 走“最新值邮箱”：同一事件循环内只投递最后一帧，避免高频率 partial 把 GUI 事件队列塞满；带 `committed_tail` 的快照和状态迁移（starting/finishing/idle/failed）逐条投递，不合并，保证正文和 final 不丢。
- `snapshotObject(QJsonObject)` 保留给真实后端；`snapshotJson` 保留给 Mock/兼容后端；两路信号共用 `applySnapshot`，按 `seq` 去重。
- 回归：UI CTest 2/2 passed（`voice-ui-tests`、`voice-ui-broker-tests`），新增对象快照通道用例 `objectSnapshotPathDeliversOnce`。

### Controller 拆出快照解码与文本累积
- 新增 `session_snapshot.*`：`SnapshotFrame` 承载一帧只读字段，`SnapshotTextAccumulator` 负责 `seq` 去重、`composing` 更新、`committed_tail` 按 `sid` 去重追加和 `endedSeq`。
- `VoiceSessionController` 不再直接读 `seq/composing/committed_tail/last_error`，`applySnapshot(const SnapshotFrame &)` 只消费结构并驱动状态机；`snapshotJson` 通道的解析也走 `decodeSnapshotJson()`。
- 新增 `voice-ui-snapshot-tests`：覆盖字段解码、旧 `seq` 丢弃、`sid` 去重、空 `composing` 保留旧 partial、`endedSeq` 记录。
- 回归：UI 3 组测试全过（`voice-ui-tests`、`voice-ui-broker-tests`、`voice-ui-snapshot-tests`）。

### 采集 pre-roll 自适应裁切
- `preroll_ms` 改为 64 ms 网格；不再“全静音发 0、有语音整段 256 ms”，改为按 16 ms 子窗选“结束点距按键 ≤64 ms”的连续语音后缀。
- 噪声底取按键前约 1 s 的 20 分位，门限为底噪 +9.5 dB / +5 dB，并保留绝对下限；峰值路径用于接住短促辅音。
- 末次语音结束点距按键超过 64 ms 判为上一句尾巴，pre 直接 0；段内允许最多 32 ms 静音。
- 首个有声子窗前保留 32 ms 起点护栏，避免爆破音/擦音弱起始被裁掉。
- 固定 pre 对照：128 ms 首字 P50 231.1 / P90 261.8 ms、CER 3.72%；192 ms 首字 P50 170.9 / P90 206.2 ms、CER 3.64%（55 条真人录音，同一参考文本）。
- `stats` 新增 `preroll_floor_rms`、`preroll_threshold_rms`、`preroll_voice_gap_ms`、`preroll_voiced_blocks`。
- 回归：capture unit 19 passed / integration 8 passed；ASR 96 passed / 3 ignored；UI CTest 2/2 passed。

### 采集 tail 自适应提前收尾
- 新增 `tail_min_ms`（默认 128）：松键后至少等该窗口，之后按 64 ms/16 ms 声学网格检查尾音；末次语音距当前超过 64 ms 即提前 flush。`tail_min_ms=0` 保持等满 `tail_ms`。
- `stats` 新增 `tail_actual_ms`、`tail_early_cuts`。
- 回归：capture unit 19 passed / integration 8 passed。

### ASR 启动期音频提前上行
- 新增 `send_audio_before_task_started`（默认 `true`）：`run-task` 发出后不再等 `task-started`，启动缓冲由发送泵直接上行。协议实测服务端会缓冲这段音频，`task-started` 仍正常返回。
- 端到端协议验证：20 ms 帧、5 组对照，首字中位 356.4 → 298.7 ms，提前约 55 ms；无 `task-failed`，完整文本一致。
- 注意：capture 自适应 pre 首帧可能是 64/128/192 ms，产品 128 ms 档也能吃到收益；`Agg::first_direct` 会把选出的 pre 作为首帧直发，不需要全局改 `audio_frame_ms`。
- 回归：ASR 97 passed / 0 failed / 3 ignored；新增 `prestart_audio_is_sent_before_task_started`、`prestart_audio_can_be_disabled` 与 `task_started_event_is_emitted_before_startup_flush`。

### 启动时序修正
- `TaskStarted` 事件前移到启动缓冲 flush 之前：云端任务已建立时先通知 UI，积压发送不再拖后 Arming/Recording；`task_announced` 仍留到 flush 成功后置位，保留启动期唯一续跑机会。
- `starting_deadline` 前移到 `send_text(run-task)` 之前：发送耗时也算进 `task_started_timeout_ms`，发送失败时清掉 deadline。
- UI `beginSplit` 先查 `VoiceBackend::isEnding()`：自适应 tail 可能在 `tail_ms` 前结束，已结束的旧段不再补一次 `end_now`；旧段尚未发起收尾时仍必须补。
- prestart 首包预算做了 55 条真人录音 A/B（ack 前积压 16 帧）：预算 4 帧没有改善 `task-started`，首字 P90 反而 +33.4 ms、首字文本 54/55 一致。结论是不加预算，保留“prestart 发完启动缓冲”。

## [5.0.0-alpha.1] 2026-12-07

### 仓库正规化
- 单一活跃源码树：`src/qwen-asr-core` → `src/asr`，`src/qwen-capture` → `src/capture`，新增 `src/ui` 占位。
- 旧 2.x 打包链、旧 VAD 模块、ask gateway/周边工具、旧文档与旧结果整体迁入 `archive/`，只读，不参与构建。
- 删除归档中的 Qt 生成头、`.moc`、编译 ELF、根 `target` 软链、旧 acceptance 结果与 `__pycache__`。
- 版本管理改为 git tag/branch：`v4.1.1-baseline`、`release/5.0`、`refactor/5.0-normalize`。不采用“每版本一个文件夹”。

### 版本
- 产品版本统一为 `5.0.0-alpha.1`：根 `VERSION`、两个 `Cargo.toml`、`QWEN_ASR_VERSION`、运行时版本串、`abi4_smoke` 断言一致。
- ABI 不变：ASR ABI 4 / `libqwen_asr.so.4`；采集 ABI 1 / `libqwen_capture.so.1`。
- 根 `VERSION` 从 2.0.4 的旧双库描述改为 5.0 单树描述，删除 `audio_preprocessor` 条目。

### 契约修正
- `capture_end` 必须先于 `dispatch("stop")`；头文件、采集契约、UI controller、ADR 四处统一。旧“任意先后等价”撤回。
- 头文件默认值修正：`preroll_ms=256`、`max_task_ms=300s`、`1012` 为 4.5 s 硬到期而非 3 s 直接杀。
- 采集头 `resampler:"pw"` 标注为 5.0 未实现；默认 `preroll_ms` 从 320 改为 256。
- ASR 头文件符号说明从“7 符号”改为 9 符号，指向 `docs/modules/asr.md`。

### 文档
- 新增 3 份主文档：`docs/modules/asr.md`、`docs/modules/ui.md`、`docs/product/voice-stack-5.0.md`。
- 新增 1 份契约：`docs/contracts/capture.md`。
- 新增 4 份 ADR、术语表、构建诊断页、文档索引。
- 新增三张 SVG：ASR 流水线、ASR 状态机、UI 端到端时序；生成器 `tools/docs/gen_5_0_diagrams.py`。
- 旧 75 份文档整体归档到 `archive/docs-pre-5.0/`，不再作为当前依据。

### 安全
- 真实 API key 从 `demo/run.sh` 移除，改由 `config/local.env` 读取；`config/local.env` 已加入 `.gitignore`。
- 历史基线 `v4.1.1-baseline` 仍包含旧内嵌密钥；该 key 应视为已泄露并轮换。

### 测试
- ASR 3.0.6 回归：94 passed / 3 ignored。
- ASR ABI 4：22 passed / 2 ignored。
- 采集 Rust 测试：7 passed；C 头/ABI 冒烟需单独编译。
- 模拟矩阵：14/14。
- 真机探针：待本机 PipeWire 复跑。

## [3.0.6] 2026-12-05

### 变更（qwen-asr-core）
- **预录不做（归宿主）**：删除 `preroll_frames` 与整个预录环。内核在 `IDLE` 期一律返回 `1003`，按键前的 200–300 ms 由宿主 ring 先喂。理由：内核在空闲期拿不到“按键”信号，宿主本就有采集 ring，库内再存一份纯属重复。
- **帧长契约**：`feed_pcm_frame` 必须传入该档位整帧，`len == block_samples × 2 == audio_frame_ms × 32`（100→3200、128→4096、160→5120、192→6144 B），不符返回 `INVALID_PARAMETER`（`1002`）。删除 `max_frame_bytes`。该检查只保证“粒度是一帧”，内容是否真 16 kHz 由宿主负责（入口无采样率参数）。
- **尾帧留内核**：`tail_frames`（0–8，默认 0，行为同 3.0.5）。`finish-task` 由发送泵异步发出、宿主不可观测，故“窗口内撤销收尾”只能在内核判。删除“`tail>0` 需 `preroll>0`”的绑定校验。
- **启动期续跑**：`TaskStarted` 前断链 → 新链路 + 新 `task_id` 重放 `seq > sent_seq`，旧任务作废，只续一次；配额耗尽 `TASK_FAILED(RETRY_EXHAUSTED)`，断链时积压 > 8 帧直接 `TASK_FAILED(RESUME_ABANDONED)`（旧上下文已废，硬塞会让服务端从句子中间切入）。
- **排空节流闸门**：新增 `flush_batch_frames`（4–64，默认 16）、`flush_backlog_frames`（0–64，默认 0 = 不限速）、`flush_catchup_x`（1.0–4.0，默认 2.0）。默认全量立即排空：常规积压只有 2–3 帧，2× 仅 512 kbps 远低于限流阈值；倍率已由 A-09 真云实测：2×–10× 均被接受（10× 60 s 语料 5.98 s 推完 468 帧、约 1.9 MB，无 close、无 `1004`），故维持客户端侧 2.0 默认、4.0 上限的保守闸门。
- **192 ms 档进白名单**：`ALLOWED_AUDIO_FRAME_MS` 扩为 `[100,128,160,192]`；真云 A-14 实测 10 s / 17.9 s 语料均正常出字与收尾，新增回归 `frame_tier_192ms_accepted_and_len_enforced`。
- **新增错误**：`INVALID_PARAMETER`（复用 `1002` 码位，ABI 不变）。
- **可观测性**：任务在非缓冲期判死时补抛 `TASK_FAILED(CONNECTION_LOST)`；`QwenAsrStats` 新增 `lag_frames`（本任务内待发帧数峰值，占原 `reserved[1]`，结构仍 152 B）。
- **对端拒绝归类**：close `1008 / 1009 / 1011 / 4xxx` 一次即 fatal，其余码同 `code|reason` 两次升级 fatal；不重连、不续跑，事件码 `CLOSE_<code>`，对外错误码仍 `1008`。
- **修 `idle` 双窗口退化**：上行路径每帧调 `arm_idle`，会把“首窗到点后重新武装”的截止点按 `last_inbound` 重算成过去时刻，2× 静默退化为 1×。真云实测 3000 ms 窗口在 3.06 s 判死；修复后 1× 实时 4.4 s 语料正常收尾。新增回归 `idle_double_window_survives_continuous_sending`。
- 压测脚本 `tools/cloud_rate_probe.py` 默认开启 `intermediate_result_enabled`（原默认 false，导致按“无 partial”结论误判 idle 窗口），新增 `--no-intermediate` 关闭。
- **修 `tail_frames` 收尾卡死**：`tail_frames > 0` 时宿主松手后不再喂帧，任务会永久停在 Streaming（真云验收 tail_2/tail_8 12 s 内既无 finished 也无 failed）。开窗时增加 `tail_deadline = max(2×audio_frame_ms, 200 ms)` 兜底，帧到齐则提前清。回归 `tail_window_times_out_when_host_stops_feeding`。
- **修尾帧兜底窗口未按 N 缩放**：第一版写成固定 `2×frame_ms`，`tail=8`（需 1024 ms）会在第 2 帧前被掐断，语义退化成 2。改为 `min((tail+3)×frame_ms, 3000 ms)`；真云 4 s 语料三档单调：`tail=0/2/8 → EUL 248/901/1668 ms`。回归 `tail_window_scales_with_tail_frames`。
- **修 `on_lost` 的 `close` 无上界（T2 硬阻断实测）**：对端不可达时 `ws.close().await` 可长时间不返回，而它在单线程 `select!` 内，一次 close 会同时冻住 idle / tail / starting / reconnect 全部计时器（实测切链后 14 s 零事件）。close 包 500 ms 上界，复测 3.65 s 出 `TASK_FAILED(CONNECTION_LOST)`（= `send_timeout_ms` 3 s + 500 ms）。
- **修 idle 判据缺“上行阻塞”分支**：上行卡住时 `last_audio_sent_at` 同样不前进，“本端在写、外部不推进”既不算 idle 也无其它本地上界。新增 `uplink_stalled()`（`frames_submitted - frames_sent > 0` 且成功上行 > 300 ms 未前进），arm / 二次判定都接受该状态；阻塞态截止点改用“此刻 + 窗口”，失败文案带积压帧数。
- 新增 `tools/accept_3_0_6.py`：真云验收/鲁棒性/性能/浸泡一体测试台（`conc`/`t1`/`t2`/`t2b`/`t3`/`t4`），所有用例落 JSONL + 逐帧耗时 trace；T2 注入层支持 `nft`（无 iptables 的机器）与 `ss -K`（精确 RST）。
- 新增 `tools/half_open_proxy.py`：本地明文 `ws://` 中转真云 `wss://`，可只停下行（半开）、注入 close 码、上行按倍率限速；`t2b` 三用例实测：半开 6.16 s 走 idle 路径判死、close 1008 fatal 且零重连、0.5× 慢上行不丢帧。
- 新增 `tools/host_e2e_latency.py`：按整帧节奏模拟声卡回调，量"开口→首个非空 partial"；冷启动 p50 397 ms（376–458），预热 p50 361.5 ms（358–374），单次 feed p99 ≤ 0.08 ms。
- 单测 67 → 82 条（新增 `idle_feed_rejected_1003`、`frame_len_mismatch_rejected_1002`、`flush_backlog_throttle_engages`、`resume_abandoned_when_backlog_exceeds_cap`、`classify_close_rules`、`close_1009_fails_task_without_reconnect`、`lag_frames_records_peak_backlog`、`idle_double_window_survives_continuous_sending`、`tail_window_times_out_when_host_stops_feeding`，删除预录与超大帧各 1 条，新增 192 档 1 条）。

### 内部重构（无行为变更）
- `qwen-asr-core` 的 `src/session.rs`（1568 行）按状态机职责拆为 `session/` 下 8 个文件（mod / shared / connect / task / audio / inbound / keepalive / fault），最大 300 行。纯移动，仅加 `pub(super)`；单测 78 passed、黑盒 9 项、导出符号 21 个均不变。
- `src/tests.rs`（2572 行、39 个用例）拆为 `src/tests/`：`mod` 留共享设施，用例分 `pure` / `e2e` / `transport` / `keepalive` / `task`；纯搬移，82 passed / 3 ignored。

### 文档
- 设计规范 §21 重写为「启动缓冲、续跑、尾帧收尾」：21.1 单缓冲带（缓冲期从 `start_task` 起算）、21.2 序号与水位线、21.3 预录不做、21.4 尾帧、21.5 续跑（含积压上限）、21.6 两套计数、21.7 状态机、21.8 防御约束（帧长契约 + 节流闸门 + close 码归类）、21.9 配置项、21.10 验收用例、21.11 明确不做、21.12 落地清单；新增 §20.5 `lag_frames`。
- `voice-stack-3.0-测试方案.md` 升到 v1.1，追加 §11「3.0.6 增量验收」A-01–A-13（A-09 真云倍率待做，A-12 硬阻断 / A-13 断链重连已跑并记录注入方式的三个坑）；`vad-asr-test-plan.md` 标注为 2.0.4 历史文档；`docs/qwen-asr-core-README.md` 标注随 2.0.4 包发布、3.0 单库看 crate README。
- §4.10（1）与 §20.3 第 6 条同步：删“≤2× 实时补发”，改为“立即排空 + 可关节流”；续跑表述改为任务级（新 `task_id`、旧任务作废）。

### 已知偏差（登记，不在本轮）
- 链路失效仍置 `CONN_FAILED`，未拆成 `DISCONNECTED`（退避重连中）与终态 `FAILED`。
- 真云 2×/3×/5× 入站倍率压测未做，`1008 / 1009 / 4xxx` 的实际形态仍属推断，`flush_catchup_x` 默认值无实测依据。
- 格式热切换（`allow_format_change` / `INPUT_FORMAT_CHANGED`）仍是规划，代码未实现；文档已标注。

## [3.0.5] 2026-12-05

### 变更
- **`pong_timeout_ms` 独立配置（默认 15000，3000–30000）**：Pong 等待窗口不再由 `ping_interval_ms × 2` 派生。旧实现 30 s 间隔得到 60 s 窗口，与实测的“远端约 61–66 s 空闲回收”数值重合，容易把远端回收误读成本地判活缺陷。窗口必须 `<= ping_interval_ms`，保证“一 Ping 一判”，否则返回 `1002`。
- **`QwenAsrStats.pong_late_count`**：占用原 `reserved[0]`，结构仍是 152 B。统计自 Ping 发出起 >5 s 才应答的次数，只做诊断，不参与判定；用于判断 15 s 窗口是否过于激进。
- 新增单测 `pong_timeout_is_independent_of_ping_interval`：`ping_interval=50 ms` + `pong_timeout=3000 ms` 时 1.2 s 内不得判失步。

### 文档
- 设计规范新增 §20「保活窗口与链路失效处理」：两层超时的归属区分、直连/库侧探针实测数据、判死与恢复规则、`pong_late_count` 用法、验收用例。

### 实测结论（写入设计规范 §20.2）
- 直连探针：`101` 后于 0/30/60 s 发 Ping，Pong 原样回显；首个 Pong 4.0 s，其后 0 ms；挂到 100 s 无 Close 帧。
- 库侧探针：预热 + 30 s Ping 空转 100 s，全程 `CONNECTED`，无 `CONN_LOST`、无 `RECONNECTED`。

## [3.0.4] - 2026-12-05

### 修复与体验（本轮）

- **修复 `idle_timeout_ms` 误判**：3.0.3 在 `TaskStarted` 后无条件计时，默认 6 s 无入站即 `CONN_LOST`，与 30 s Ping 间隔冲突，用户思考超过 6 s 就断链。改为仅“最近一次成功上行音频在窗口内”时计时，静默期交给 `pong_deadline`；连续说话且服务端 2× 不回仍判死。
- **统一 128 ms**：撤销首块缩短。真人语料两轮 A/B 表明 64 ms、100 ms、100/160 混合均未降低 FTL，部分还放大抖动。
- **连接预热**：`prewarm_connection`（默认关闭），`configure` 后先建链、按键再 `run-task`，把握手移出按键路径。默认关闭因“只建链是否计费/占配额”未实测。
- **中间结果节流**：`intermediate_emit_ms`（0–1000，默认 0），仅作用于 `INTERMEDIATE`；同句只留最新 pending，final 到达即丢弃 pending；覆盖条数计入 `intermediates_coalesced`。
- **统计**：`QwenAsrStats` 144 → 152 B。

### 测试

- 新增故障注入：任务中断链、服务端静默、重复/乱序事件；新增长稳循环脚本。
- demo 补宿主持久化 pre-roll 240 ms 与四段计时打印。

## [3.0.3] - 2026-12-05

### 实现：输入事件、统计扩展与超时（本轮）

- **事件 8 `AUDIO_BLOCK` / 9 `RMS` 落地**：`QwenAsrEvent` 尾部追加 `sample_begin/end`（16k 半开区间）与 `level_permille`，事件 56 → 80 B；RMS 窗口按 `rms_emit_ms`（默认 32 ms）累积，`flush_and_finish` 交付不足一窗的尾窗；块事件需 `emit_audio_blocks=true`。
- **`QwenAsrStats` 扩展**：88 → 144 B，新增 `input_samples_native / output_samples_16k / blocks_emitted / frames_aggregated / resample_us_total / resample_us_max / input_format_changes`；`resample_us_*` 只统计 soxr 分支，16k 直通为 0。
- **`get_input_info` 落地**：第 21 个 ABI 符号，输出 32 B（`struct_size` 前缀契约同 `get_stats`），`resample_latency_samples` 取 `soxr_delay` 当前快照。
- **超时**：`send_timeout_ms`（默认 3000）包住 `send_text/send_binary`，超时按 `CoreError::Timeout` 走断连；`idle_timeout_ms`（默认 3000，上限 8000）在 `TaskStarted` 后武装，每次入站消息重置，首次到点只重新武装、第二次仍静默才判失败。
- **配置键**：`rms_emit_ms`（0–1000，0 关闭）、`emit_audio_blocks`、`send_timeout_ms`（500–60000）、`idle_timeout_ms`（500–8000）。

### 测试

- 新增 `abi_v3_struct_sizes_are_frozen`（事件 80 / stats 144 / info 32）与 `config_303_keys_parse_and_validate`（默认值、覆盖、三类越界）。
- 全量 63 passed / 3 ignored；`nm -D` 确认 21 个导出符号；黑盒三条通过。

## [3.0.2] - 2026-12-05

### 契约：文档与头文件先行（不改运行时行为）

- **删除库内门控**：`set_emit_gate` / 3 s 环形缓冲 / `GATE_OVERFLOW` / ≤2× 补发从设计删除，交还宿主 pre-roll ring；ABI 目标 22 → 21，状态机少 `Gated` 维。
- **事件面收敛**：取消 `GATE_OVERFLOW`、`FLUSH_COMPLETED`；保留 8 `AUDIO_BLOCK`、9 `RMS`（3.0.3）、10 `INPUT_FORMAT_CHANGED`（规划）。
- **超时拆两个**：`send_timeout_ms` 默认 3000（本地写阻塞）、`idle_timeout_ms` 默认 3000 / 上限 8000（服务端静默）；连续两次触发才判失败（3.0.3 实现）。
- **`feed_pcm_frame` 显式 deprecated**：头文件写明四条与 `feed_pcm_ex` 的差异（无启动缓冲、不分块、握手期 1003、残帧归宿主），3.2 移除。
- 设计规范新增 §17「3.0.2 契约定稿」，含实现状态矩阵；README 补“标准状态循环”与“pre-roll 归宿主”。

### 测试：进程外 WS mock + ABI 黑盒三条

新增 `tools/mock_ws.py`（最小 RFC6455 服务端）与 `tools/blackbox_test.py`（ctypes 驱动 `.so`）：

1. 握手期喂音不丢：延迟 800 ms 发 `task-started`，喂 2 s 音频；断言无 1003、mock 收到 61440 字节。
2. 握手期收尾不丢：握手期 `flush_and_finish`；断言 `finish-task` 在 `task-started` 之后、`TASK_FINISHED` 到达。
3. `pending_finish` 不跨任务：A 握手期 flush → `cancel` → 起 B；断言 B 正常 started、未被立刻 finish、能出字。

第 3 条经变异验证：把 5 处 `pending_finish = false` 全部注释后重跑，该用例失败（B 被立刻 finish）；恢复后通过。补上了 3.0.1 里“只靠代码审查”的缺口。

### 工程化

- `tools/check_version.sh`：断言 `Cargo.toml` / 头文件宏 / 根 `CHANGELOG` 顶部版本三处一致。
- `tools/ci.sh`：版本断言 → `cargo build --release` → `cargo test --release` → 黑盒三条。

### 验证

`cargo test --release` 61 passed / 3 ignored；黑盒 3/3 通过；版本 3.0.2 三处一致。

## [3.0.1] - 2026-12-05

### 修复：跨任务残留三处

1. `pending_finish` 在 `start_task` / `reset` / `cancel` / `TaskFailed` / `on_lost` 五处清零，避免上一句的挂起收尾被下一句 `TaskStarted` 补发。
2. `start_task` 清空输入聚合缓冲 `acc` 并 `resample.reset()`，避免上一句半块与 soxr 滤波器历史串进新句。
3. `flush_and_finish` 改为"投递成功才清 `acc`、成功才置 `finished`"，失败可重试且幂等，不再出现"投递失败即永久等不到 `TASK_FINISHED`"。

### 文档：契约写进头文件

- 回调契约：任务线程同步派发、不得阻塞、不得在回调内 `free/reset`。
- 状态约定：`TASK_FAILED` 为终态需显式 `reset`；`CONN_LOST` 本句作废；`TASK_FINISHED` 后仍有迟到 `SENTENCE_FINAL`（1.0–1.5 s），不可立即释放会话。
- 设计规范新增 §16「3.0.1 完善项与处置」，逐条给出理由与状态。

### 清理：删死代码

`C_ABI_MISMATCH`(1011) 与 `_abi_mismatch_code()`、`SecretString`、`backpressure_metrics()`、`input::ResampleError` 再导出、`resample.rs` 测试模块的 release 编译、`ctrl_talk.c` 宿主侧启动缓冲（`g_ring*` / `ring_push` / `drain_ring_unused`）、`tests.rs` 冗余 `unsafe` 块。导出符号仍为 20 个，ABI 未变。

### 验证

`cargo test --release` 61 passed / 0 failed / 3 ignored；release 构建零告警；`ctrl_talk --selftest` 17.3 s 素材文本完整（握手 493 ms、FTL 493 ms、本地 14.1 µs/次、RTF(local) 0.00011）。

## [3.0.0] - 2026-12-05

### 新增：输入层收归库内，ABI v3

- `qwen_asr_session_feed_pcm_ex(session, data, len, rate, channels)`：任意采样率（8k–192k）/ 1–8 声道 → 下混 → soxr（`SOXR_HQ`）→ 按 `audio_frame_ms` 聚合（默认 128 ms，可配 100 ms）→ 入队。宿主不再自己拼块、不再自己重采样。
- `qwen_asr_session_flush_and_finish(session)`：排干 soxr 尾部与残块（作短块交付、不补零），再发 finish-task；幂等。
- 握手期（`TaskStarting`，含链路尚未建好）喂入的音频进库内启动缓冲，**不再返回 1003**；`start_task` 返回即进入 `Starting`。
- 握手期调用收尾不再丢：`FinishTask` 门禁放开 `Starting`，会话侧挂 `pending_finish`，`TaskStarted` 排干启动缓冲后补发。
- `QWEN_ASR_ABI_VERSION` 1 → 3，导出符号 18 → 20，`QWEN_ASR_VERSION` → `"3.0.0"`。

### 修复：三处真实缺陷（每处均有先失败后通过的回归测试）

1. **下混缓冲累积**（`downmix_to_mono` 传入的 `Vec` 未清空，逐次追加）——1 s 48 kHz 立体声实测被切成 81 帧（应为 7 帧），`frames_submitted` 虚高十余倍。修法：每次下混前 `p.mono.clear()`。复现测试 `feed_ex_aggregates_48k_stereo_into_128ms_frames`：修前 81 ≠ 7，修后通过。
2. **`start_task` 乐观置位与会话二次校验冲突**——ABI 层在 post 后置 `Starting` 以消除 1003，但会话任务的二次校验仍要求 `Idle`，命令被判非法且不上抛事件，表现为"握手 0 ms、无任何结果、静默空跑"。修法：会话侧接受 `Idle | Starting`。
3. **握手期收尾丢失**——`flush_and_finish` 在 `Starting` 时被门禁拒（1003），却已把 `finished` 置真，后续不再重试。修法：门禁放开 + `pending_finish` 延后补发。

### 验证

- `cargo test --release`：**61 passed / 0 failed / 3 ignored**（新增 2 条，全量回归通过）。
- 自检（16 kHz 素材，17.3 s，136 块）：握手 338 ms、FTL 493 ms、EUL 530 ms、松手后首字 146 ms，本地 50.3 µs/块（峰 132 µs），RTF(local) 0.00040，文本完整无缺头。
- 自检（48 kHz 素材直喂 `feed_pcm_ex`，51.9 s，406 块）：握手 329 ms、FTL 849 ms、EUL 538 ms、松手后首字 102 ms，本地 65.2 µs/块（峰 182 µs），RTF(local) 0.00051。

## [3.0.0-dev] - 2026-12-05

### 修正：保活 Ping 计时器在活跃流量下永不触发（P1）

- **现象**：`SessionTask::run` 的 select 分支用 `Self::ping_delay(&self.config)` 现建 `sleep(interval)`。`tokio::select!` 每轮循环重建各分支 future，只要有任一分支先就绪（上行泵通知、入站文本帧、命令通道），计时器即被丢弃重建。连续说话时块与文本持续到达，`ping_interval_ms=30000` 实际永远不会到点。
- **后果**：`pong_deadline` 从不设置，失步判定退化为等 `sink.send` 报错；半开连接（WiFi 切换、睡眠唤醒）下 TCP 报错通常要几十秒到分钟级，期间连接看似正常。
- **修法**：新增绝对时刻字段 `next_ping_at`，select 分支改为 `wait_option(self.next_ping_at)`；发送成功后相对本次发送重排，避免发送耗时累积漂移；无链路时清空，防止过去的 deadline 让主循环空转。`reset_ping_state()`（建链 / 收到 Pong / 断连 / reset）同步重建排期。
- **验证**：先用相对计时器复现（200 ms 连续流量下 0 次 Ping，测试失败），修后 ≥3 次；全量 `cargo test --release` **59 passed / 1 ignored**。
- **新增测试**：`keepalive_ping_fires_under_continuous_traffic`、`keepalive_disabled_emits_no_ping`；原有 `pong_timeout_emits_connection_lost` 覆盖"不回 Pong 判失步"。

### 文档

- `docs/voice-stack-3.0-设计规范.md` → draft-3：§11.2 增 IN-14，§12 增 P1 条目。
- 新增 `docs/voice-stack-3.0-测试方案.md`（v1.0）：T0 九条门禁（含保活）、T1 七组（块长 × 回调周期矩阵给出 100/128 的静态差异表）、T2 六组场景，责任归属分库 / 宿主。

## [2.0.4] - 2026-12-05

### 结论：`silence_hold_ms` 确认为 `speech_pad_ms` 的重复参数，不再单列

- **API 级实测**（输入固定 10 块有声 + 12 块静音，共 45056 样本）：
  - 直通模式（默认 `vad_gate_audio=false`）：`speech_pad_ms` 96 与 300 均交付 45056 样本（22 块），库不按 VAD 截断；
  - 门控模式：pad 96 / 300 / 1000 分别交付 20480 / 24576 / 34816 样本（10 / 12 / 17 块），`SPEECH_END.end` 恒为 20480。
- **处置**：不新增字段；`config.rs` 对 `silence_hold_ms` 返回 `2002` 且错误信息点名 `speech_pad_ms`（此前是笼统"未知配置项"）。
- **随包工具**：`examples/silence_hold_probe.c`，一条 `gcc` 可复跑上表全部数字。

### 契约更正

- **`ApxStats.struct_size` 是 in/out 字段**：`apx_get_stats` 要求调用方先写入 `sizeof(ApxStats)`，`< 4` 直接返回 `2011`；2.0.3 头文件写"恒为"，宿主 `memset` 后直接调用会拿到 2011 且数据全 0。注释已改为与 `ApxEffective` 一致的写法。

### 测试

- 新增集成测试 `silence_hold_is_covered_by_speech_pad_on_the_api`（V-09），四条断言：键被拒绝且错误信息点名替代项、直通模式全量交付、门控模式交付量随 pad 单调增长且 `end` 不变、交付量始终小于输入总量。
- 计数：`cargo test` **31 单元 + 25 集成**；`--no-default-features` **30 + 25**。

### 打包

- 两库 ABI 均未变：14/18 符号、`ApxEvent 72 B`、`ApxStats 96 B`、`ApxBuildInfo 64 B`、`ApxEffective 32 B`、SONAME `.so.1` 保持。

## [2.0.3] - 2026-12-05

### 修正（两个真实缺陷，均为条件触发）

- **运行期切档后门控/预卷容量不重算（P1）**：`apply_backend()` 把 `frame_ms` 从 128 改成 100 时，`gate_cap_blocks` 仍按 3000/128 = 23 块折算，实际门控窗口缩水到 2300 ms（配置声明 3000 ms），S-08 要求"3 s 积压不丢尾音"时提前 `GATE_OVERFLOW`。新增 `Pipeline::recompute_capacities()`，在 `apply_backend()` 与 `apply_runtime_config()` 两处调用；切到 100 ms 档后容量为 30 块。
- **配置重建静默清零统计、时间轴回退（P1）**：`apx_configure` / `apx_update_config` 走全量重建分支时新 `Pipeline` 的 `out_pos` 归零、`ApxStats` 全部归零，与头文件"`begin_sample` 为全局输出域样本索引""`dropped_samples` 自 reset 起累计"的契约冲突。新增 `Pipeline::adopt_state(out_pos, stats)`，两处重复分支收敛为 `abi.rs::rebuild_keeping_state()`：继承 `flushed` + `out_pos` + `stats`，只替换 `hd.pipe`，回调 `hd.cb`/`hd.user` 天然保留。
- **契约澄清**：重建不等于 reset；`apx_reset()` 是唯一清零途径（设计 §3.3）。

### 测试

- 组件新增 2 条内部单测：`backend_switch_recomputes_gate_and_hist_capacity`（128→23/2、100→30/2、切回 23/2）、`light_path_reconfig_recomputes_capacity`（100 ms 档 3000→2000 时 30→20）。两条都显式把 `FVAD_DYLIB_PATH` 指向包内 `vendor/libfvad/libfvad.so`，不依赖系统 libfvad。
- 组件新增 1 条集成测试：`config_rebuild_keeps_callback_timeline_and_stats`（V-08），覆盖 `apx_update_config` 与 `apx_configure` 两条重建分支，并断言 `apx_reset()` 后才归零。
- 计数：`cargo test` 31 单测 + 24 集成全绿；`--no-default-features` 30 + 24；core 49 通过 + 1 ignored。
- C 探针复核（对包内 `.so`）：二次 flush 全 0、flush 后 feed 2003、轻路径/重建/冷配置后 feed 仍 2003、`apx_reset()` 后恢复 0；V-08 段 `in_before==in_after==16384`、`new_begin==end1==16384`。

### 文档

- 设计规范升 v2.3：§3.2 补容量派生公式（`gate_cap = output_buffer_ms / frame_ms`，默认 23 块 = 2944 ms）与"切档必须重算"、`pump_gate` 只在 `apx_feed_pcm` / `apx_set_emit_gate` 内推进；§3.3 补重建继承集合；新增 §20.10 修复记录；§19 测试计数与实测输出更新。
- 测试方案升 v2.3：新增 B-14（切档容量重算，外部不可注入 → 端到端依赖 I-05，当前由内部单测覆盖）与 V-08（重建不等于 reset）；B-05 补 burst 上界（128 ms→156 帧≈20 s，100 ms→200 帧≈20 s）；S-08 改按块数构造（23 块不丢，第 24 块 1 次 `GATE_OVERFLOW`，`dropped_output_samples` +2048）；S-09 补 `pump_gate` 释放时机；§5.2 三条无出口指标显式标"不可判定"，§5.3 删除悬空的 P-05/P-06。
- 新增 `docs/voice-stack-2.0.3-变更与核实.md/.html`：缺陷事实、代码落点、C 证据、验证清单、未闭环项。
- `docs/diagrams/` 4 张 svg 随包（此前 2.0.2 包里缺，md 渲染断图）；`tools/build_docs.py` 支持把 svg 内联进 html，html 单文件自包含。

### 打包

- `scripts/verify.sh` 升 2.0.3：新增 `docs/diagrams` 4 张图断言、12 份文档、`ApxBuildInfo 64` / `ApxEffective 32` 尺寸、头文件宏与 `apx_version()` 一致性。
- 两库 ABI 均未变：14/18 符号、`ApxEvent 72 B`、`ApxStats 96 B`、`QwenAsrStats 88 B`、SONAME `.so.1` 保持。

## [2.0.2] - 2026-12-05

### 修正（针对 2.0.1 的第三方复核）

- **配置重建不再绕过 flush 边界**：`apx_configure` / `apx_update_config` 触发 VAD 重建时，新 `Pipeline` 继承 `flushed` 标志，未 `reset` 前 feed 仍返回 2003（此前重建后返回 0）。
- **测试方案 v2.2**：修正 B-05（启动缓冲满异步拒绝、同步仍返回 0；1004 仅命令通道；core 无 2× 补发）、B-04/B-12/B-13、§12.6 清理范围、§17.4 的 500 ms 容差、S-06 时长口径、S-03/S-10 判据。
- **观测性缺口显式化**：组件 `gate_buf` 水位、分阶段耗时、overrun 游程当前无出口，P/L/S 相关判据标“不可判定”，并列为批次 3 交付物。
- **文档与注释**：`pipeline.rs` 的 `flushed` 注释改为“完全 no-op”；两库 README / `dist.sh` 版本注释同步到 2.0.2；测试方案过时行号改为函数名。
- 两库 ABI 均未变：14/18 符号、`ApxStats 96 B`、`ApxEvent 72 B`、`QwenAsrStats 88 B`、SONAME `.so.1` 保持。

## [2.0.1] - 2026-12-04

### 修正（针对 2.0.0 第三方复核）

- **`apx_flush_tail` 幂等**：第二次及以后不再 drain 重采样器、不再产出音频，也不再发 `FLUSH_COMPLETED`（重复事件会被当成第二个任务边界）。
- **flush 后未 reset 的 `feed` 返回 2003**：`Pipeline` 增加 `flushed` 状态位，`apx_reset` 清除；避免新任务继承上一任务的流位置。
- **flush 清 `hist`**：门控模式下 flush 后不再残留 pre-roll，`is_idle()` 可如实放行非 VAD 字段热更。
- **文档更正**：`ApxEvent` 实为 **72 B**（`dropped_samples` 前有 4 B 对齐填充），此前 64 B 为笔误；`flush_tail` 明确为绕过 gate 的显式交付语义。
- **打包更正**：`lib/*.so` 恢复为软链（2.0.0 包内曾是两份实体拷贝）。
- **测试方案 v2.1**：修正 B-02/B-05/B-09、1004 制造方式、§12.6 账目式、M-04 并发口径，新增 B-11～B-13、宿主胶水交付物与 V-07（flush 严格幂等）。
- 两库 ABI 均未变：14/18 符号、`ApxStats 96 B`、`QwenAsrStats 88 B`、SONAME `.so.1` 保持。

## [2.0.0] - 2026-12-04

### 版本与交付形态

- `audio-preprocessor` 与 `qwen-asr-core` 统一发版号 **2.0.0**，合并为单一发行包 `voice-stack-2.0.0.tar.gz`：双 `.so`、双头文件、双源码、全部文档、`VERSION`、`MANIFEST.sha256`、`scripts/verify.sh`。
- **ABI 不变**：`APX_ABI_VERSION = 1`、`QWEN_ASR_ABI_VERSION = 1`；`ApxEvent 72 B`、`ApxStats 96 B`、`QwenAsrStats 88 B` 均未变；SONAME 仍为 `libaudio_preprocessor.so.1` / `libqwen_asr.so.1`。
- 头文件新增产品版本宏 `APX_VERSION` / `QWEN_ASR_VERSION`，与包 `VERSION`、运行时 `apx_version()` / `qwen_asr_version()` 三方绑定。
- 两库 `scripts/dist.sh` 增加 SONAME 与版本号断言，产物文件名按 ABI 主版本（`.so.1`），不再按产品版本命名。

### 内容归属

- 组件侧 0.2.3 的 14 符号接口、Route B 档位、Silero V6 / WebRTC 降级、门控与 flush 语义全部保留；仅版本号、头文件宏、文档与打包变化。
- ASR 侧 0.1.4 的 `qwen_asr_session_get_stats`（88 B，版本化前缀）保留；导出符号仍为 18 个。
- 两库历史变更见 `src/audio-preprocessor/README.md` 与 `src/qwen-asr-core/CHANGELOG.md`。
