> **历史文档（2.0.4 双库）**：本文对象为 `audio-preprocessor 2.0.4` × `qwen-asr-core 2.0.4` 双库形态，已被 3.0 单库合并取代。3.0 及以后的验收以 `docs/voice-stack-3.0-测试方案.md` 为准；本文仅保留作 2.0.4 包内历史记录。

# VAD + ASR 音频链路测试方案

> - 对象：`audio-preprocessor 2.0.4`（VAD 预处理）× `qwen-asr-core 2.0.4`（ASR 核心，ABI v1）× 宿主桥接层
> - 性质：可执行测试方案；设计条款以 `audio-preprocessor-design.md v2.4` 与 `qwen-asr-core` 规范为准，本文只定义"怎么验、判什么、什么算过"
> - 版本：**v2.4** ／ 2026-12-05
> - 相对 v1.0 的变更：修正 7 条"不成立或不可观测"的判据，新增 B / G / V / Q 四个用例族，性能采样与统计口径重写。
> - 相对 v1.1 的变更：修正 7 条与实现/契约不一致的判据（`usage` 取整容差、阈值热更、`apx_free` 排空、并发 stats、ORT 初始化缓存、core 统计生命周期、降级阶梯）与 9 条次要问题。逐条依据见 §17.1。
> - 相对 v2.0 的变更：修正 B-02/B-05/B-09 门控与超时契约、1004 制造方式、§12.6 账目式、M-04 并发口径；新增 B-11～B-13 与宿主胶水交付物；补齐 flush 幂等/2003/ApxEvent 72 B 等实测项。
> - 相对 v2.3 的变更：新增 V-09（`silence_hold_ms` 与 `speech_pad_ms` 的 API 级等价性核实），把"参数是否重复"从文档争论变成可复跑判据；其余条目沿用 v2.3。
> - 相对 v2.2 的变更：新增 B-14（运行期切档后容量重算）与 V-08（配置重建的回调/统计/时间轴语义）；B-05 补 burst 上界、S-08 改按块数写、§5.2 三条观测性判据显式标不可判定、§5.3 删去悬空的 P-05/P-06 引用、S-09 补 `pump_gate` 释放时机。
> - 相对 v2.1 的变更：修正 B-05 的启动缓冲返回码/2× 补发表述、§17.4 的 500 ms 容差、S-06 时长口径、§12.6 清理项；把组件侧不可观测的 P/L/S 判据标为不可判定并列入批次 3；V-07 增加“配置重建仍须 2003”分支。
> - 相对 v1.2 的变更：两库统一为 **2.0.0** 并改为联合发行包交付；新增门禁第 13 条（包内版本 / 头文件 / 文档一致性由 `verify.sh` 实跑核验）；`V-xx` 明确为用例族编号，与 Silero 模型版本无关。

---

## 1. 目的与范围

### 1.1 这份方案要回答三个问题

| 问题 | 对应章节 |
| --- | --- |
| 行为对不对（契约、边界、错误码、桥接状态机） | §4、§6、§7 |
| 跑不跑得动（CPU、RTF、各环节延迟、首包/首字） | §5 |
| 跑久了会不会烂、坏了能不能站起来（长稳、故障、并发） | §8、§9、§10 |

### 1.2 不在范围

- ASR 模型识别准确率评估（属算法侧；本文只做"链路不额外损失信息"的对照，以及 §14 的 VAD 组件质量验收）；
- 云端服务容量与计费策略（`usage.duration` 的口径标定除外，见 §12.6）；
- Fcitx5 UI 交互体验（只验事件与状态，不验像素）。

### 1.3 判定原则（四条，贯穿全文）

1. **不变量优先于速率**：凡是依赖墙钟的量（门控补发速率、实时性），只断言"顺序、总量、内容一致"这类不变量；断言速率必然 flaky。
2. **判据必须可观测**：断言的对象必须在 C ABI 或结构化日志里有确定出口。当前 14 符号里没有的读数，要么先补出口（如 core 2.0.x 的 `get_stats`），要么明确标"不可判定"，不得用"看起来正常"代替。
3. **静默丢样一律视为失败**：返回 0 但实际丢了数据（如 `DropOldest`），必须能被计数抓到；抓不到就是测试缺陷，不是通过。
4. **假绿清零**：文档声称但代码没有的行为，先删声明或补实现，不允许"测了个不存在的东西"还报通过。清单见 §12。

---

## 2. 测试分层

| 层 | 内容 | 运行时机 | 时长预算 |
| --- | --- | --- | --- |
| L0 静态 | 两种 feature 编译、`clippy -D warnings`、`nm` 14 符号、`readelf` SONAME；core 侧 `nm` 18 符号 | 每次提交 | < 2 min |
| L1 单元/集成 | `cargo test`（含 `--no-default-features`）；core `cargo test --lib` | 每次提交 | < 2 min |
| L2 C 契约 | `smoke.c` + ASan/UBSan 版、`struct_size` 扫描、旧结构体消费、core `get_stats` 前缀语义 | 每次出包 | < 2 min |
| L3a 本地端到端 | 假 ASR 服务 + WAV 数据集，确定性强 | 每次提交 | 10–15 min |
| L3b 真云端端到端 | 小样本、限预算，只验协议、文本与 `usage` 口径 | 每晚 | 20 min |
| L4 性能/压力/长稳 | 本方案 §5、§8、§9、§10 | 发版前 + 每周 | 数小时～8 h |

L3a 是 CI 不依赖云端 key 的关键层，但它只在**通过 §12.5 保真度验收**之后才算有效；否则全绿只能证明假服务自洽。

---

## 3. 覆盖矩阵

图例：● 已覆盖 ／ ◐ 部分 ／ ○ 空白（本方案要补的）

| 模块 | 功能 | 边界 | 性能 | 故障 | 并发 | 长稳 |
| --- | --- | --- | --- | --- | --- | --- |
| `config` 解析 | ● | ◐ | — | ○ fuzz | — | — |
| `resample` | ● | ◐ | ○ | ○ | — | ○ |
| `segment` 状态机 | ● | ● 帧级 | — | — | — | ○ |
| `pipeline` 门控/聚合 | ● | ● 2×2 | ○ 水位 | ○ | ○ | ○ |
| `vad/silero` | ● | ◐ | ○ p95/游标 | ○ | ○ 多会话 | ○ |
| `vad/webrtc` | ● | ◐ | ○ | ○ | — | ○ |
| `abi` | ● | ● | — | ● 重入/空指针 | ○ | — |
| 桥接层（宿主） | ● B 系列 | ◐ | ○ | ● | ○ | ○ |
| 跨模块（core 统计对账） | ● V/S | ◐ | ○ | ○ | ○ | ○ |

结论：功能与边界维度的空白已收口；性能、并发、长稳三列仍是本方案主体，且都依赖 §5 的采样规范。

---

## 4. 功能与边界用例（F 系列）

### 4.1 v1.0 判据的修正（先改，再扩）

| 编号 | v1.0 的问题 | v1.1 修正 |
| --- | --- | --- |
| F-01 | "≤96 ms 不分段"与实现矛盾：`pad_frames = ceil(pad_ms×16/frame_samples)`，128 ms 档为 **3 帧 = 96 ms**，达到即闭合 | 改为帧级判据，见 §4.2 的档位换算表；毫秒值只作命名，不作断言输入 |
| F-02 | 首字"≤300 ms"无锚点（v1.0 遗留） | 已拆为 `t0→t1`（本地首包）与 `t3→t4`（服务首字），归入 §5.2 的 P 指标，不占 F 编号 |
| F-03 | `ApxStats.dropped_input_samples` 从未累加，恒 0 | 头文件标注"保留 / 恒 0 / 已废弃"（头文件已补注释，2.0.3 联合发行包已随包生效）；测试断言"恒 0 且不参与任何判定" |
| F-16 | 期望 `2001/2002/2004` | 改为 `2001/2003/2004`：`2002` 只从配置路径产生，`apx_feed_pcm` 不会返回它 |
| F-17 | "第二次 `apx_free` 返回 2001" | 不成立：`apx_free` 返回 `void`，二次调用是释放后读 magic（UB）。改为只测 `apx_free(NULL)`，double free 写明"宿主违约、库不检测" |
| F-18 | "记录允许/不允许" | 写死：回调内重入查询/门控稳定返回 `2003`（`pipe` 已被 `take()`） |
| F-19 | "断言可观测的数据错乱" | 数据错乱不是判据。写明"同句柄并发 feed 不支持、行为未定义"；若要防御，加 owner-thread 检查返回 `2003`，单独立项 |
| F-10/F-11 | 95/96/97 ms 精确构造 | 32 ms / 20 ms 帧粒度下毫秒值不可构造，全部改帧数 |

### 4.2 帧级换算表（所有边界用例的基准）

| 档位 | VAD 帧长 | `min_speech_ms=96` | `speech_pad_ms=96` | `pre_roll_ms=192` |
| --- | --- | --- | --- | --- |
| 128 ms（Silero / Energy） | 512 样本 = 32 ms | 3 帧 = 96 ms | 3 帧 = 96 ms | 3072 样本 = 6 帧（整） |
| 100 ms（WebRTC） | 320 样本 = 20 ms | 5 帧 = 100 ms | 5 帧 = 100 ms | 3072 样本 = 9.6 帧（非整，起点可落帧中） |

> 名义 96 ms 在 100 ms 档按"帧数向上取整"落地为 100 ms，这是实现事实，文档与用例都按帧数写。

### 4.3 功能/边界用例表

| 编号 | 用例 | 输入/操作 | 判据 |
| --- | --- | --- | --- |
| F-01 | 段闭合边界 | 128 档：静音 2 帧（64 ms）/ 3 帧（96 ms）；100 档：4 帧（80 ms）/ 5 帧（100 ms） | 前者不分段、后者分段；段 `end` = 最后一个语音帧末尾，不随静音延长漂移 |
| F-10 | `pad` 与 F-01 同一实现 | 同上 | 与 F-01 合并执行，避免重复构造；断言 `SPEECH_END` 仅一次 |
| F-11 | `min_speech` 边界 | 128 档：2 帧语音 / 3 帧语音；中间夹 1 帧静音 | 2 帧不发 `SPEECH_START`；3 帧发；夹静音后计数清零，不跨段累计 |
| F-12 | `pre_roll` 跨 reset | 输入固定 16k 单声道（避免重采样尾巴混入）；语音前有历史，中途 `apx_reset` | reset 后 `pre_roll` 不携带上一任务样本；100 档允许起点落在帧中，按样本偏移断言 |
| F-13 | 残帧三态 | 输入固定 16k 单声道；尾部 1 样本 / 半块 / 整块 | 1 样本也交付（48k 输入经重采样会多出约 1 ms 尾巴，须按输出样本数断言，不得按输入样本数）；补零不进输出；`FLUSH_COMPLETED` 的 `frame_ms` 与刚交付批次一致 |
| F-14 | `struct_size` 扫描 | 0,1,2,3,4,32,63,64,96,128,4096 | `<4`→2011；`>sizeof`→OK 且尾部字节不变；回写调用方声明值 |
| F-15 | 旧宿主长期跑 | 64 字节 `ApxBuildInfo`、48 字节 `ApxStats` 连跑 10 分钟 | 不越界（ASan 无报错），缺失字段按 0 解释 |
| F-16 | 空/异常指针 | `apx_feed_pcm` 的：坏句柄 / `pcm=NULL` / `len=0` / 奇数 `len` | 分别 `2001 / 2004 / 2004 / 2004`；`2002` 只出现在配置路径，不在此用例断言 |
| F-17 | 释放契约 | `apx_free(NULL)`；文档核对 | `NULL` 安全返回；double free 标注"宿主违约、库不检测"，**不进自动化用例**（ASan 下必然报错，属预期） |
| F-18 | 回调内重入 | 在事件回调里调 `apx_get_stats` / `apx_set_emit_gate` / `apx_feed_pcm` | 三者均稳定返回 `2003`（`pipe` 已被 `take()`）；不崩溃、不死锁 |
| F-19 | 同句柄并发喂 | 两线程同时 `apx_feed_pcm` | 文档写死"不支持"；测试只验"不崩溃"与"文档与头文件一致"，**不以数据错乱为判据** |
| F-20 | 采样率/声道矩阵 | 16k/32k/44.1k/48k × 单/双声道 × 100/128 ms × emit_gate 0/1 | 全部 `len/2 == frame_ms×16`（残块除外）；时间轴自洽 |
| F-21a | 构造期缺 ORT 的降级 | 无 ORT 环境 + `auto`，喂 10 s | 落 **Energy 128 ms**；`BACKEND_FALLBACK` 仅一条；句柄生命周期内不回升 |
| F-21b | 运行期降级（**部分可执行**） | 超预算分支：`infer_budget_ms=2` 制造连续 3 次超预算（可执行）；推理错误分支：依赖 I-05 注入钩子，**当前不可执行**。判据： 先退 **WebRTC 100 ms**（`libfvad` 可用），不可用才落 **Energy 128 ms**；以实际事件里的 `backend`/`frame_ms` 为准 |
| F-22 | 废弃字段 | 读 `ApxStats.dropped_input_samples` | 恒 0；头文件注释含"保留、恒 0、已废弃"字样 |

### 4.4 桥接层状态机用例（B 系列，新增）

v1.0 的矩阵里桥接层整行是 ○，正文只有 I-06/I-07 间接覆盖，路线图 G1–G8 被削弱。B 系列把它们正式接进测试方案。

| 编号 | 场景 | 判据 |
| --- | --- | --- |
| B-01 | 状态 × PTT 松手矩阵：`Idle / Starting / Streaming / Finishing × 松手` | `Starting` 松手→等待 `TaskStarted` 后立刻 `finish`；`Streaming` 松手→喂残帧 + `finish`；`Finishing` 重复松手→忽略，不重复 `finish`；`Idle` 松手→无动作 |
| B-02 | 两个超时口径分离 | `session_connect_deadline_ms=2500`：`start_task()` 后未进入 `Starting` → `cancel`+`reset`；`task_started_timeout_ms=15000`（core 默认）：已进 `Starting` 后等 `TaskStarted` 超时由 core 置 `Failed`，宿主不重试。**5 s 档不得按 2.5 s 口径 cancel** |
| B-03 | `FLUSH_COMPLETED` 后到达降级事件 | 以**最后一条事件**为准：段已闭合后收到 `BACKEND_FALLBACK`，下一任务才生效；同一任务内不二次切 |
| B-04 | 成对 reset 顺序 | `finish`→`reset`：先收到 `TaskFinished`，`reset` 不再发事件；`reset`→`finish`：`reset` 先取消，后续 `finish` 不得再产生 `TaskFinished`；`Starting` 中 `reset`：无 `TaskFinished`，直接回 Idle；`TaskFailed` 后 `reset`：只保留已到的 `TaskFailed`，不补 `TaskFinished`。四分支都断言无残留段、`gate` 归零、`queue_depth==0` |
| B-05 | `Starting` 期喂帧语义 | 命令通道未满时 `feed_pcm_frame()` 返回 **0**，帧进入 core 启动缓冲（`session.rs` `TaskState::Starting` 分支）；组件 `gate=1` 直送，不做本地环缓存。启动缓冲满时由会话任务异步拒新帧（`queue_rejected++`），**调用方拿到的仍是 0**，只能从 `get_stats.queue_rejected` 或 `last_error` 观察；1004 仅表示 64 槽命令通道满。`TaskStarted` 后 core 立即排空启动缓冲，单批 `flush_batch_frames`（默认 16）让出执行权；仅当积压 > `flush_backlog_frames`（3.0.6 默认 0 = 不限速）时按 `flush_catchup_x` 倍实时节流。**3.0.6 起 `feed_pcm_frame` 须传该档整帧**（128 ms → 4096 B），长度不符返回 `1002`；`IDLE` 期喂帧返回 `1003`（预录归宿主）。**burst 上界可量化**：启动缓冲容量 = `queue_capacity`，未配置时按 `20000 / audio_frame_ms` 折算（128 ms→156 帧≈20.0 s，100 ms→200 帧≈20.0 s），故 burst 峰值不超过 20 s 音频；宿主侧接收窗口需 ≥ 该值 |
| B-06 | 1004 退让序列 | 10/20/40 ms、最多 3 次、±20% 抖动；每次重试后 `frames_submitted` 只加 1（不重复投递） |
| B-07 | 重复 `final` / 慢 `partial` | 重复 final 只采纳一次；partial 乱序按 `sentence_id` 归并，不回退已定稿文本 |
| B-08 | 任务中重连 | `ConnectionLost → Reconnected` 后旧任务帧不得进入新任务；`reset` 前后队列深度归零 |
| B-09 | gate 与任务态对齐 | `Starting` **开门**、`Streaming` 开门、`Finishing` 及 `Connecting`/`Failed` 关门；本轮已喂帧在关门后必须已入 core。`Starting` 关门会把首句头部压到本地，属错误实现 |
| B-10 | 持有中关闭 | gate 缓冲非空时 `apx_free`：不崩溃；**未交付的 `gate_buf` 允许丢失**（`apx_free` 直接 drop `Pipeline`，无排空语义）；宿主须在 free 前 `flush_tail` 或开门排空，否则丢失属宿主违约 |
| B-11 | `Connecting` / `Failed` 松手 | `Connecting`：走连接期限路径，`cancel`+`reset`，UI 报失败，不 `finish`；`Failed`：直接 `reset`，不上行残留、不 `flush_tail` |
| B-12 | 启动轮询（G1） | `start_task()` 后每 10–20 ms 读 `get_states`，进入 `TaskStarting` 立即停止轮询，不得常驻；不断言轮询间隔速率 |
| B-13 | 跨库时间轴对账（G8） | `sum(AUDIO_BLOCK.pcm_len/2) + ApxStats.dropped_output_samples == ApxStats.input_samples`（任务结束/排空后）；同一任务内累计偏差 ≤ 1 帧，跨任务不继承偏移 |
| B-14 | **运行期切档后容量重算**（2.0.3 新增） | 组件在任务边界把 Silero(128 ms) 降到 WebRTC(100 ms) 后，`gate_cap_blocks` 必须按 `output_buffer_ms / 100` 重算（3000→30 块），`hist_cap_blocks` 按 `ceil(pre_roll_ms*16/1600)` 重算；反向切回同样生效。**判据**：切档后关门喂 29 块不得 `GATE_OVERFLOW`，第 31 块才丢。**可执行性**：切档只能由"连续 3 次推理超预算"在任务边界触发，外部无注入钩子 → 端到端版依赖 I-05（批次 3/4）；在此之前以 crate 内部单测 `pipeline::boundary_tests::backend_switch_recomputes_gate_and_hist_capacity`、`light_path_reconfig_recomputes_capacity` 覆盖，二者已进 2.0.3 默认测试集 |

---

## 5. 性能测试（P 系列）

### 5.1 采样与环境规范（v1.1 重写）

v1.0 的"7–8 s 人声 × 20 次取 p95"不成立：20 个样本的 p95 实际是次大值，波动完全由单次异常决定。v1.1 改为：

| 项 | 规范 |
| --- | --- |
| 样本量 | 每个配置 ≥100 次（7–8 s 素材 ≈ 12–13 分钟音频）；报告 p50 / p95 / p99 / max 四个数 |
| 预热 | 前 10 次不计入统计（ORT arena、CPU 频率、页缓存未稳） |
| CPU 频率 | `cpupower frequency-set -g performance`；`echo 1 > /sys/devices/system/cpu/intel_pstate/no_turbo`（关 turbo），并记录实际频率 |
| 亲和性 | `taskset` 绑定物理核，避免跨 CCD 迁移；记录绑核编号 |
| 干扰 | 空载基线 + `nice -20` 竞争者 + cgroup 限 0.5 核，三组分别报，不混算 |
| 线程拆分 | 组件线程与 ASR 线程分别读 `/proc/<pid>/task/<tid>/stat` 与 `status`，报各自 CPU 与 RSS；只报进程总数无法定位 |
| 素材 | 干净人声、含停顿、噪声、极短（<1 s）、长静音包人声五类，分别报，不取总平均 |

### 5.2 指标定义

| 指标 | 定义 | 采集点 | 建议初值（待实测校准） |
| --- | --- | --- | --- |
| `RTF_avg` | 处理墙钟 / 音频时长，1× 输入 | 预处理线程累计 | ≤ 0.20（14600K）／≤ 0.45（ARM） |
| `RTF_peak` | 1 s 滑窗内最大处理时长 / 窗内音频时长 | 同上，取滑窗 max | ≤ 0.60 ／≤ 1.00（<1 才不欠账） |
| `t0→t1` 首包 | 按键到第一个 `AUDIO_BLOCK`（**限定 `emit_gate=1` / 连续模式**；gate=0 时块只入 `gate_buf`，不交付） | 宿主打点 | p95 ≤ 150 ms（含 128 ms 块粒度，扣除后为链路开销） |
| `t1→t2` 交付到入 ASR | 回调到 `feed_pcm_frame` 返回 | 桥接层打点 | p95 ≤ 5 ms |
| `t3→t4` 首字 | `TaskStarted` 到首个 `intermediate` | core 事件 | p95 ≤ 400 ms（含网络） |
| `t4→t5` 收敛 | 首个 partial 到 `final` | core 事件 | 松手后 p95 ≤ 800 ms |
| `CPU` | 单核占用 %（分线程统计） | `task/<tid>/stat` | ≤ 12%（1 路，14600K）／≤ 35%（ARM） |
| `RSS` | 稳态峰值 + 30 min 斜率（分线程） | `status` | 斜率 ≤ 1 MB/h（采样窗口 ≥30 min） |
| `VAD p95/p99` | 单帧推理耗时分布 | `infer_time_p95_us` 有出口；**p99 无出口**（只有 256 帧滑动窗口的 p95），当前**不可判定** | p95 ≤ `infer_budget_ms`；p99 待批次 3 出 getter 后再定 |
| `超预算游程` | 连续超预算帧数分布 | 组件无日志、`infer_overrun_count` 只有总数，**当前不可判定**（批次 3 交游程直方图） | 游程 ≥3 的频次 ≤ 1 次/10 分钟 |
| `队列水位` | `gate_buf` / 组件输出缓冲 / core 音频队列 | **组件侧 `gate_buf` 深度无 getter → 当前不可判定**；core `get_stats.queue_depth` 可用 | core 队列峰值 ≤ 容量 80%；**命令通道只有 `channel_full` 计数，无深度出口，不设峰值断言** |
| `吞吐余量` | 单帧推理中位耗时 / 帧周期 | `infer_time_p50 / frame_ms` | ≤ 25%（否则慢设备上会攒块追不上） |

> 关键区分：`infer_time_p95` 回答"通常多快"，`超预算游程` 回答"会不会误降级"，`吞吐余量` 回答"会不会追不上实时"。三者不可互相替代。

### 5.3 分解测量

必须能拆开报，不接受只报总数：

```text
feed 总时长 = 下混 + 重采样 + VAD 推理 + 段机 + 聚合 + 门控 + 回调交付 + 内存分配
```

`handle_frame` / `pump_gate` 是库内私有路径，宿主无法在其前后打点；组件也没有日志/计时 getter。**本条当前不可执行**，列入批次 3 的“组件观测性”交付（库内 stage timing 出口或结构化日志），未交付前 §5.2 中依赖 `infer_time_p99` 与 `gate_buf` 深度的三条判据一律标“不可判定”，不得按通过计；`perf record -g` 只能做整体抽样，不能替代分阶段账。

### 5.4 测试矩阵

| 维度 | 取值 |
| --- | --- |
| 输入 | 48k 立体声（真实麦克风形态）、16k 单声道（直通路径） |
| 档位/后端 | 128 ms + Silero、128 ms + Energy、100 ms + WebRTC |
| 门控 | `emit_gate=0/1` × `vad_gate_audio=0/1`（2×2，见 §6.2） |
| 负载 | 1 路、4 路并行 |
| 硬件 | x86 14600K、ARM（树莓派级，型号待定） |
| 干扰 | 空载、`nice -20` 竞争者、cgroup 限 0.5 核 |
| 音频 | 五类素材各 ≥100 次；另有 1 小时循环长稳 |

### 5.5 判据

- `RTF_peak < 1` 是硬门槛：任何硬件上 `RTF_peak ≥ 1` 即判"实时性不足"，不得出包；
- 首包/首字 p95 必须与档位绑定报（100 ms 与 128 ms 不混算）；
- `吞吐余量 > 25%` 即预警：延迟可能仍达标，但已无抖动余量；
- 4 路并行 RSS ≤ 4.5× 单路（每句柄一份 ORT 会话的现实，见 §12.2）。

---

## 6. 压力与极端（S 系列）

| 编号 | 场景 | 判据 |
| --- | --- | --- |
| S-01 | 全零 / 纯 DC / 0 dBFS 方波 / 白噪 0 dBFS | 不溢出、不崩；i16 无饱和回绕。**“方波不持续判语音”只对 Silero/WebRTC 生效；Energy 是纯 RMS 后端，不适用该判据**，Energy 只验不溢出、不崩 |
| S-02 | 1 小时连续静音 + 每小时 3 次人声 | RSS 平稳；无段泄漏（`SPEECH_START/END` 配平）；`gate_buf` 水位当前不可观测，列入批次 3 |
| S-03 | 单次 `feed` 喂 10 s（远超块长） | 仍按 `frame_ms` 切块、不合并巨块；输出样本总数一致；调用级不设毛刺判据，处理耗时按 P95/P99 |
| S-04 | 采样率抖动（实际 47999 / 48001 Hz） | 参考系写明：组件以**样本计数**为时间基准，不承诺 wall-clock 对齐；判据为"输出样本总数与输入换算一致，累计偏差 ≤ 1 帧"，不测墙钟偏差 |
| S-05 | 快速 PTT：20 次/分钟，持续 10 分钟 | 无 1003；无句柄/fd 增长；每轮 reset 后状态干净 |
| S-06 | 消费端 0.5× 实时 | 短窗（T ≤ 30 s，backlog < 20 s 队列容量）内 `queue_dropped == 0 && queue_rejected == 0`；长窗（T ≥ 60 s）允许 `DropOldest`，但 `queue_dropped` 必须大于 0 且与账目对账；`frames_sent` 对账只在队列排空后做；**不允许"返回 0 静默丢"不可见** |
| S-07 | 随机 10% 推理超时注入 | 降级只发生在任务边界；无"降级风暴"。同上：**依赖 I-05 的注入钩子，未建前不可执行** |
| S-08 | 门控积压至容量上沿 + `Starting` 期开门 | 按**块数**构造：128 ms 档容量 = `3000/128 = 23` 块（实际 2944 ms，**不是整 3 s**），100 ms 档 = 30 块（3000 ms）。关门状态下喂满 23 块：不得有 `GATE_OVERFLOW`（2.0.3 及更早会在这里提前丢块，见 B-14）；第 24 块必须恰好产生 1 次 `GATE_OVERFLOW` 且 `dropped_output_samples` 增量为 2048。随后开门并继续喂静音把 `gate_buf` 排空（2× 节流，最多约半个容量时长）：补发顺序正确、总字节一致、尾音不丢。判据为"`queue_dropped == 0` 且补发字节总数一致"，**不以"是否 1004"为判据**（见 §12.1） |
| S-09 | 门控高频开关（10 Hz，10 秒） | 不丢块、不重复；运行时 gate 由宿主记录，`effective.gated` 只对应 `vad_gate_audio`，二者不互推（见 §6.2）。**补发只发生在两个入口**：`apx_feed_pcm` 与 `apx_set_emit_gate` 内部各调一次 `pump_gate`；因此"开门后不再喂帧"时积压不会自动释放，宿主必须持续喂帧或再次调用 `apx_set_emit_gate(1)` 才能排空（2.0.3 起写入契约，见设计 §3.2） |
| S-10 | 极端 `output_buffer_ms=5000` + 满积压 | 每丢一块发一次 `GATE_OVERFLOW`：事件次数 == 丢块数；`ApxStats.dropped_output_samples` 增量 == 各事件 `dropped_samples` 末值差；不以事件条数当样本数 |
| S-11 | 内存压力（cgroup 限 200 MB） | 优雅失败（明确错误码），不 OOM-kill 宿主 |
| S-12 | 系统挂起/恢复（若可模拟） | 恢复后补发不爆炸（monotonic 时钟应安全，需实测） |

### 6.2 两套门控的 2×2 矩阵（S-09 的正确形态）

v1.0 把 `effective.gated` 当成运行时 gate，用错。事实是两套独立开关：

| | `vad_gate_audio=false`（默认） | `vad_gate_audio=true` |
| --- | --- | --- |
| `emit_gate=0`（任务未就绪/关门） | 连续生成块但**不放行**；`effective.gated=0` | 段内静音被裁剪，且不放行；`effective.gated=1` |
| `emit_gate=1`（开门） | 连续输出、不裁剪；VAD 不修改信号（仅剩重采样）；`effective.gated=0` | 仅语音段上行（含 pre-roll 补头）；`effective.gated=1` |

断言规则：

1. `ApxEffective.gated` **只**反映 `vad_gate_audio`（配置项），不反映 `apx_set_emit_gate`（运行时）；
2. 运行时 gate 无 getter，由宿主侧记录；测试比较"宿主记录的 gate 时间线"与"实际放行块的起止"，不比较 `effective.gated`；
3. 四格各跑一遍，块序列与总样本数分别记基线；任一格出现"块内容被裁剪却 `effective.gated=0`"即判失败。

### 6.3 两套门控的功能 A/B（G 系列，新增）

只有这一组能证明 `vad_gate_audio=true` 的价值：

| 编号 | 对照 | 判据 |
| --- | --- | --- |
| G-01 | 同一段含停顿音频，`vad_gate_audio` 开/关 | 上行音频秒数差 ≈ 静音段总时长 − `pre_roll_ms` − `speech_pad_ms`，容差 `pre_roll_ms + speech_pad_ms + 1 帧`（开时保留段头 192 ms 与段尾 96 ms）；文本差异仅为断句，不含丢字 |
| G-02 | 同上，看 `frames_sent` 与 `last_task_audio_ms` | 关：接近总时长；开：接近语音段时长；两者差值可解释 |
| G-03 | 静音期 CPU / 上行流量 | 关：持续上行；开：静音期零上行；CPU 差异不显著（VAD 仍每帧推理） |
| G-04 | `emit_gate` 开关与 VAD 裁剪正交 | 四种组合下，"是否裁剪"只由 `vad_gate_audio` 决定，"是否放行"只由 `emit_gate` 决定 |

---

## 7. 故障注入（I 系列）

| 编号 | 注入 | 期望 |
| --- | --- | --- |
| I-01 | 启动时把 `ORT_DYLIB_PATH` 指向错误版本/错误路径（进程启动前设置） | 显式 silero → 2005/2008；auto → 任务边界降级，不崩。**运行中删除已 dlopen 的 `.so` 不会触发失败**，不作为用例 |
| I-02 | 模型文件截断 / 改 1 字节 / 权限拒绝 | 2008；`model_source` 不谎报 |
| I-03 | `libfvad.so` 缺失（100 ms 档） | `auto+100` → 2002；显式 webrtc → 2005 |
| I-04 | `ORT_DYLIB_PATH` 指向错误版本（1.21） | `onnxruntime_available=0`、`silero_ready=0` |
| I-05 | 推理返回错误（非超时）连续 3 次 | 计 `vad_error_count`；任务边界降级；不把它当静音。**当前无故障注入入口**：需 test-only feature 或可替换 `Vad`，未建前标"不可执行" |
| I-06 | 假服务注入 1003 / 断线 / 重复 final / 慢 partial；**1004 由本地背压制造** | 1004 只能来自本地 64 槽命令通道：让假服务停止读取、阻塞发送泵，使音频队列与命令通道积压；服务端无法直接返回 1004。桥接层按 B-05～B-08 走；无重复上行 |
| I-07 | 握手 0 / 100 ms / 2500 ms / 5 s | 2.5 s 到点 `cancel` + `reset`；1.5 s 不丢首句 |
| I-08 | 时钟跳变（`date -s` 前后各跑一段） | 补发速率不受影响（基于 monotonic）；任务超时判定不受影响 |
| I-09a | 运行期降级后恢复（ORT 已初始化成功） | 旧句柄 `apx_free` → `apx_new` → `backend==0`（Silero）；无残留段。**成立**，因 ORT 已加载 |
| I-09b | 构造期缺 ORT 后恢复 | 先无 ORT 建句柄（降级）→ 安装 ORT → `apx_new`：**当前不成立**。`vad/silero.rs:24` 的 `ORT_INIT: OnceLock<Result<(),String>>` 把首次失败永久缓存，同进程新句柄仍失败；处置二选一：文档写"须重启进程"（本轮采用），或改为失败可重试（0.2.4，单独立项） |

---

## 8. 并发与多句柄（M 系列）

| 编号 | 场景 | 判据 |
| --- | --- | --- |
| M-01 | 4 路句柄并行，各自 48k 立体声 | 无交叉污染（文本独立）；RSS ≤ 4.5× 单路；CPU 线性可解释 |
| M-02 | 4 路中 1 路触发降级 | 其余 3 路不受影响；事件只发给对应句柄 |
| M-03 | 句柄创建/销毁 500 次 | fd、线程、ORT 会话数回到基线 |
| M-04 | 同句柄并发查询 stats | **文档标“不支持”**：`Handle.pipe` 是无锁 `Option`，与 `feed` 并发读写属数据竞争，不保证返回 `2003`，也不保证不死锁。只保留单线程用例：feed 前/后、reset 后可读，任务内单调不减，不跨 reset 单调；并发只验“不崩溃”，**不以返回码或数值为判据** |
| M-05 | 两个进程同时加载同一 `.so` | 各自独立；共享库只读段不冲突 |

---

## 9. 长稳（L 系列）

| 编号 | 时长 | 判据 |
| --- | --- | --- |
| L-01 | 8 小时，1 次/分钟 PTT | RSS 斜率 ≤ 1 MB/h；fd 恒定；无线程增长；无句柄泄漏 |
| L-02 | 8 小时，持续静音（门控开） | RSS/fd 恒定；无段泄漏（`SPEECH_START/END` 配平）；`gate_buf` 水位当前不可判定，列入批次 3 |
| L-03 | 2 小时，4 路并行 | 同上；CPU 无爬升（排除 ORT arena 膨胀） |
| L-04 | 1000 次 PTT 循环（约 1.5 h） | 组件 `apx_reset` 后 `apx_get_stats` 归零（例外：reset 时有 pending 降级，`apply_degradation` 会把 `backend_switches` 写成 1，该字段排除在"归零"断言外）；**core 统计按会话累计，`session_reset` 不清零**，单任务账用"任务前后快照差"计算 |
| L-05 | 8 小时 + 每 10 分钟读一次 core `get_stats` | `queue_dropped`/`queue_rejected` 全程为 0；`queue_depth` 峰值 ≤ 80% 容量 |

长稳必须记录时间序列（每分钟一行 RSS / fd / 线程数），只报首尾两个数没有诊断价值。

---

## 10. 兼容性、隐私与合规

### 10.1 兼容性（A 系列）

| 编号 | 项 | 判据 |
| --- | --- | --- |
| A-01 | 旧结构体消费（F-15 的 C 侧版本，ASan） | 无越界 |
| A-02 | C99 / C++17 编译头文件 | 均通过，无关键字冲突 |
| A-03 | glibc / 内核矩阵 | 不只测运行版本：**在受支持的最旧 glibc（2.28/2.31）容器内构建**，或使用兼容工具链；用 `objdump -T` 核对符号版本不超过基线 |
| A-04 | `noexec` 挂载 /tmp、只读 HOME | 不依赖可写目录（模型内嵌已满足，需实测） |
| A-05 | ORT 1.22.0 vs 1.22.1 | 均可加载，`reserved[0]=22` |
| A-06 | core 版本前提 | 组件契约对 `2.0.3` 成立（0.1.3/0.1.4 为历史前身）；`get_stats` 仅 2.0.x 可用，缺失时 S-06 判"不可判定"而非通过 |
| A-07 | `QwenAsrStats` 前缀语义 | `struct_size=8` 调用返回 0、回填 88；`struct_size=4` 返回 1002；全尺寸各字段可读 |

### 10.2 隐私与合规（R 系列）

| 编号 | 项 | 判据 |
| --- | --- | --- |
| R-01 | 默认日志不含 PCM、不含完整文本 | 抓 1 小时日志 grep，命中数 = 0 |
| R-02 | debug dump 需显式开关，默认关 | 不开时无文件产生 |
| R-03 | key 不进日志/命令行/`/proc/<pid>/cmdline` | 检查通过 |
| R-04 | core dump 策略 | 发版包默认 `core_pattern` 不落用户目录（或明确说明） |
| R-05 | 第三方依赖许可 | ORT（MIT）、libfvad（BSD-3）、Silero 模型（MIT）随包 `NOTICE` 完整 |
| R-06 | WAV 数据集本身 | 每份素材有授权记录（说话人同意、来源、期限）；文件名与元数据去标识（`spk_01` 而非真名）；留存 ≤ 90 天；L3a 全程本地、不上传；L3b 仅用已授权小样本；删除路径可执行并留痕 |

---

## 11. 测试基础设施

| 项 | 要求 |
| --- | --- |
| 模糊测试 | `cargo-fuzz` 覆盖 `Config::from_json` 与 `apx_configure` 字节入口，≥24 h 无 crash；core `configure` 同样纳入 |
| Sanitizer | C 侧（`smoke.c`、Demo）全部 ASan + UBSan；Rust 侧 `-Z sanitizer=address`（nightly，可选） |
| 泄漏 | `valgrind --leak-check=full` 跑 1000 次 PTT 短版；`heaptrack` 看增长点 |
| 覆盖率 | `llvm-cov` 行/分支覆盖；降级、错误、B 系列分支必须在覆盖内 |
| 虚拟时钟 | 补发用例只断言不变量；要断言速率须注入可替换时钟（公共 API 改动，单独立项） |
| 性能基线 | 每次出包产出 `perf-<version>.json`；`RTF_peak`、`t0→t1`、`CPU`、`RSS` 任一退化 >15% 即 fail |
| flaky 管理 | 连续 3 次失败进隔离区，48 h 内定位；禁止重试掩盖 |
| 数据集 | `tests/e2e/wav/` + 同名 `.txt` 基线；覆盖干净人声、含停顿、噪声、极短、长静音包人声；另需 §14 的标注集 |
| 回放素材 | L3b 录制的真实 WS 帧序列（含时间戳与事件），作为 L3a 假服务的验收输入 |

---

## 12. "假绿"与前提（必须先处理）

### 12.1 1004 不是补发场景的主要风险（措辞收窄）

core 的 1004 来自 `cmd_tx.try_send` 满（64 槽）。单次补发 5 s 上限 50 块，**单次补发本身不太可能单独打满**；但补发期间还有 `StartTask`、`FinishTask`、`UpdateContext`、重连等控制命令，且实时帧仍在进入，慢消费者下仍可能触发。结论不变：1004 不是主风险，真正风险在音频队列 `DropOldest` 的静默丢样。

→ S-08 判据为"`queue_dropped == 0` 且补发字节总数一致"，不写"无 1004"。

### 12.2 "模型会话可多路共享"与实现不符

设计 §6.1 说会话可共享；`src/vad/silero.rs:125` 是每句柄 `Session::builder()` 一份。M-01 按"每句柄一份会话"设阈值，并把文档改为"每句柄独立会话，共享须显式改架构"。

### 12.3 恢复切回未实现

`src/` 无 upgrade/recover 路径，降级单向。处置二选一：实现"连续 N 帧正常 + 任务边界回升"，或删声明并写明恢复边界。经核实恢复边界有两种：运行期降级（ORT 已加载）可靠新建句柄恢复（I-09a）；**构造期缺 ORT 的失败被 `OnceLock` 永久缓存，同进程新建句柄无法恢复，只能重启进程**（I-09b）。文档必须按这两条写，不能笼统写"靠重建句柄恢复"。

### 12.4 其他一致性问题

- core 仍接受 160 ms（`ALLOWED_AUDIO_FRAME_MS=[100,128,160]`），组件 Route B 关闭 160。不冲突（core 不校验帧长），但文档须写"组件只产生 100/128"；
- `latency_samples` 只是重采样群延迟（0.31 ms），不等于端到端延迟；端到端以 128 ms 块粒度为主项；
- `silero_threshold` 属推理后比较，可原地热更新；当前 `same_vad_setup` 把它算进重建条件，属可优化项（P1）。

### 12.5 L3a 假服务必须有保真度验收

v1.0 §2 写"成本见 §12.3"是笔误。L3a 的假服务必须自带契约测试，否则全绿只证明自洽：

1. **回放验收**：用 L3b 录制的真实 WS 帧序列回放，假服务的响应序列与真 core 一致（事件类型、顺序、`task_id` 归属）；
2. **故障脚本**：复刻任务生命周期、1003、断线重连、`final`、`usage`；**1004 不进假服务脚本**，由本地慢消费者/阻塞发送泵制造；
3. **对照用例**：同一段音频分别走"假服务 + 真 core 客户端"与"真云端"，事件序列差异 ≤ 1%（允许时间戳抖动，不允许缺事件）；
4. 未通过上述验收前，L3a 结果标"仅自洽"，不得作为发布门禁。

### 12.6 "静默丢样为零"的可观测性（已解除阻塞）

v1.0 时 core 0.1.3 没有 stats 出口，`queue_dropped/rejected` 只在内部累加，`usage` 也没进 C 事件——这条判据**无法判定**。

2.0.x 已补 `qwen_asr_session_get_stats`（`QwenAsrStats` 88 B，版本化前缀），判定式变为：

```text
本地丢样：queue_dropped == 0 && queue_rejected == 0
账目（只在任务静默点成立，`queue_depth == 0` 且命令通道已排空）：
          frames_submitted == frames_buffered + queue_rejected
          frames_buffered  == frames_sent + queue_dropped
运行中不套等式：命令通道无深度出口，“在途命令帧”不可观测；改用 `queue_depth` 快照差与 `channel_full` 计数做趋势，不作门禁。
服务端：  |last_task_audio_ms - 本地音频毫秒| <= 500 + frame_ms + 残帧
```

范围：以上两条本地等式**只对“正常完成、无 `ConnectionLost`、无 `reset`、结束前队列已排空”的任务成立**。`TaskFinished`/`ConnectionLost`/`reset` 都会 `clear_local_buffers`，被清掉的帧既不在 `sent` 也不在 `dropped`；这类任务不能用零丢样门禁，须在 reset 时记录 `queue_depth` 快照，>0 即视为测试操作丢弃，不计入该任务账目。

容差必须含 500 ms：服务端 `usage.duration` **四舍五入到整秒**（2.97→3、7.80→8、31.21→31），秒级取整误差最大 500 ms，`frame_ms + 残帧`（约 128–256 ms）会大面积误判失败。

限制：`last_task_audio_ms` 依赖服务端 `usage.duration` 口径，**首次 L3b 必须标定**（是否只计语音段、是否含静音）。标定前该项只作告警，不作门禁；标定后写入判据。若 core 换回 0.1.3，S-06 判"不可判定"，不得报绿。

---

## 13. 2.0.x 新语义锁定（V 系列，新增）

| 编号 | 语义 | 判据 |
| --- | --- | --- |
| V-01 | `ApxBuildInfo.reserved[0]` = 已满足的 ORT API 版本 | 有 ORT 1.22 → 22；只装 1.21 或无 ORT → 0；不出现其他值 |
| V-02 | `reserved[1]` = 本进程是否真建过 Silero 会话 | 初始 0；首次成功建会话后 1；降级后仍为 1（历史事实，不是当前可用性） |
| V-03 | `silero_model_source` 三取值 | `embedded` / `external` / `none`；语义是**进程内最近一次成功加载**（`LOADED_META` 为全局，不是 per-handle），多句柄或释放后新建句柄仍可能报上一次的来源；判据按"最近一次成功加载"写，不按"当前配置"写 |
| V-04 | 外部模型 SHA 校验 | **必须显式配置 `silero_model_sha256`**（外部模型且 SHA 为空时 `silero.rs:112` 不做校验）：正确 SHA → ready；改 1 字节 → 2008；路径不存在 → 2008/2005；`model_source` 不谎报 |
| V-05 | `apx_update_config` 轻路径 | 只测当前真轻路径：`log_level` / `rms_emit_ms` / `infer_budget_ms` / `vad_gate_audio`；不重建会话、不发 `BACKEND_FALLBACK`、`vad_samples` 连续。**`silero_threshold` 不在轻路径**（`config.rs:233` `same_vad_setup` 包含它，改阈值必全量重建），阈值原地更新属 P1 未实现项 |
| V-06 | `vad_error_count` | 每次推理失败 +1；`apx_reset` 清零；不与 `consecutive_errors` 混同 |
| V-07 | `apx_flush_tail` 严格幂等 + flush 后 feed | 第二次 `flush_tail` 返回 0，**不产生音频块、不发任何事件**（含 `FLUSH_COMPLETED`）；flush 后未 `reset` 的 `feed_pcm` 返回 `2003`；**轻路径热更与触发重建的 `apx_update_config`/`apx_configure` 也不得绕过该边界**；`reset` 后可重新 feed |
| V-08 | **配置重建 ≠ reset**（2.0.3 新增） | `apx_configure` / `apx_update_config` 的非轻路径会新建 `Pipeline`，但：① `apx_set_callback` 注册的回调继续有效；② `ApxStats` 各计数**不清零**（`input_samples/output_blocks` 与重建前相等）；③ 事件 `begin_sample` 继续单调递增、**不回退到 0**；④ 唯一清零与重新计时途径是 `apx_reset`。实施：集成测试 `config_rebuild_keeps_callback_timeline_and_stats`（已进 2.0.3 默认测试集）；前置条件是被测句柄须先 `apx_set_emit_gate(0)` 回到 Idle，且喂入样本数须是块长整数倍，否则 `block_acc/pending` 非空会返回 2003 |
| V-09 | **`silence_hold_ms` 不是独立参数**（2.0.4 新增） | ① 配置含 `silence_hold_ms` → `apx_configure` 返回 `2002`，错误信息须同时出现 `silence_hold_ms` 与 `speech_pad_ms`；② 直通模式（默认 `vad_gate_audio=false`）：`speech_pad_ms` 96 与 300 的交付样本数相同且等于输入总量（VAD 不截断）；③ 门控模式：pad 96 / 300 / 1000 的交付量单调递增（实测 20480 / 24576 / 34816，10/12/17 块），`SPEECH_END.end` 恒为语音末帧（20480）；④ 交付量始终 < 输入总量（pad 不是"无限 hold"）。实施：集成测试 `silence_hold_is_covered_by_speech_pad_on_the_api` + 随包 `examples/silence_hold_probe.c`

---

## 14. VAD 组件质量验收（Q 系列，新增）

F-01/F-11 只测合成边界，不测真实声学。Q 系列不是"ASR 模型能力评估"，而是 VAD 组件的质量验收；需要人工标注集（外部成本，需预算）。

| 编号 | 指标 | 判据（初值待标定） |
| --- | --- | --- |
| Q-01 | 误触发率 | 1 小时背景噪声（babble/键盘/音乐/风扇）中 `SPEECH_START` 次数 ≤ 1 次/分钟 |
| Q-02 | 漏检率 | 标注语音集在 20/10/5 dB SNR 下漏检 ≤ 5% / 10% / 20% |
| Q-03 | 过分割 | 每句段数 ≤ 真值段数 + 1；段边界偏差 ≤ 1 帧 |

标注集要求：至少 30 分钟、≥5 说话人、男女各半、含中英混说；标注到帧级；标注与素材同受 R-06 约束。

---

## 15. 执行顺序与工作量

| 批次 | 内容 | 产出 | 预估 |
| --- | --- | --- | --- |
| 批次 0 | §12 假绿处理 + 文档/头文件修正（含 F-03、F-17、A-03 小注） | 修订说明 | 1 人日 |
| 批次 1 | L0–L2 加固（ASan/UBSan、`struct_size` 扫描、空指针矩阵、core stats 契约） | CI 绿灯 + 报告 | 1–2 人日 |
| 批次 1.5 | **宿主胶水 demo**（轮询、1004 退让、gate 对齐、成对 reset、PTT 四分支） | 可运行 demo 源码 | 2–3 人日 |
| 批次 2 | L3a 假服务 + 保真度验收（§12.5）+ WAV 基线 + B 系列（被测对象=批次 1.5 demo） | 端到端可回归 | 4–6 人日 |
| 批次 3 | **组件观测性交付**（`gate_buf` 水位 getter、阶段耗时、overrun 游程直方图）+ P 系列打点与基线（含分线程 CPU/RSS、≥100 样本） | getter/日志 + `perf-*.json` + 分解报告 | 4–6 人日 |
| 批次 4 | S 系列 + G 系列 + I 系列 | 问题清单 | 3–4 人日 |
| 批次 5 | M 系列 + L 系列 8 h | 曲线与结论 | 2 人日（含等待） |
| 批次 6 | ARM 实测与标定 | 预算表更新 | 2–4 人日 |
| 批次 7 | V 系列 + fuzz 24 h + 覆盖率 + 门禁接入 | 门禁生效 | 1–2 人日 |
| 批次 8 | Q 系列标注与验收（外部） | VAD 质量报告 | 2–3 人日 + 标注成本 |

合计约 **22–34 人日**（不含设备采购与 §14 的人工标注）。数字是计划量，不是承诺。

---

## 16. 退出标准（发布门禁）

全部满足才允许出包：

1. §4 功能用例全绿；F-01/F-03/F-10/F-11/F-16/F-17/F-18/F-19 的修正已落到文档与头文件（F-03 的 `dropped_input_samples` 注释已补，2.0.3 联合发行包已重打包生效）；
2. B 系列全绿（桥接层不再有空行）；
3. `RTF_peak < 1`（两种硬件），性能基线无 >15% 退化；
4. 首包 p95 ≤ 150 ms、首字 p95 ≤ 400 ms（按档位分别报）；
5. 8 h 长稳：RSS 斜率 ≤ 1 MB/h、fd/线程恒定；
6. I 系列按期望降级或报错，无崩溃；I-09b 按"构造期缺 ORT 须重启进程"验收，不得写"重建句柄可恢复"；I-05/S-07 在注入钩子建成前标"不可执行"；
7. **静默丢样为零**：core `queue_dropped == 0 && queue_rejected == 0`，且 `last_task_audio_ms` 对账通过（口径标定后）；
8. L3a 通过 §12.5 保真度验收，否则 L3a 结果不作为门禁；
9. M-01 4 路并行通过，文档已改"每句柄一份会话"；
10. V 系列 7 条全绿（2.0.x 新语义锁定；V-xx 为用例编号，非 Silero V5 模型）；V-05 只覆盖 `log_level`/`rms_emit_ms`/`infer_budget_ms` 三个真轻路径字段；
11. R 系列通过（含 R-06 数据集授权），`NOTICE` 完整；
12. 发布报告含：性能表、长稳曲线、问题清单（含未修复项的明确风险声明）；
13. **联合发行包自检通过**：`voice-stack-2.0.3/scripts/verify.sh` 退出码 0——两库运行时版本号均为 2.0.3、头文件宏一致、14/18 符号齐全、SONAME 为 `.so.1`、`MANIFEST.sha256` 无缺失。

---

## 17. 附录

### 17.1 判据修正依据（逐条）

| # | 评审项 | 代码依据 | 处置 |
| --- | --- | --- | --- |
| 1 | 毫秒边界不成立 | `segment.rs:42` `pad_frames=(96×16).div_ceil(fs)`；128 档 3 帧、100 档 5 帧 | 全部改帧级（§4.2/§4.3） |
| 2 | double free 判据不成立 | `abi.rs:218` `apx_free` 返回 `void`，二次调用读已释放内存 | 只测 `NULL`；写明宿主违约（F-17） |
| 3 | 回调重入/并发 | `abi.rs:341` `pipe.take()` → `2003` | 写死 2003；并发写"不支持"（F-18/F-19） |
| 4 | `effective.gated` 语义 | `Pipeline::gated()` 返回 `cfg.vad_gate_audio` | 2×2 矩阵；gate 由宿主记录（§6.2） |
| 5 | core 丢样不可观测 | 0.1.3（历史版本）无 `get_stats`、`usage` 未进 C ABI | core 2.0.x 补 `get_stats`；判据落地（§12.6） |
| 6 | L3a 无保真度 | v1.0 §2 交叉引用写错 | 新增 §12.5 验收 |
| 7 | F-16 错误码 | `abi.rs:333` null/0→2004；奇数 len→2004 | 改 2001/2003/2004 |
| 附 | §12.1 "打不满 64 槽"偏强 | 50 块 < 64，但叠加控制命令与实时帧 | 措辞收窄（§12.1） |

**v1.2（第八轮）修正依据**

| # | 评审项 | 代码/文档依据 | 处置 |
| --- | --- | --- | --- |
| 1 | `last_task_audio_ms` 容差 | core README：`usage.duration` 四舍五入到整秒（2.97→3、31.21→31） | 容差改 `500 + frame_ms + 残帧`；core 头文件注释同步修正（§12.6） |
| 2 | V-05 与 §12.4 矛盾 | `config.rs:233` `same_vad_setup` 含 `silero_threshold` | V-05 只测 `log_level`/`rms_emit_ms`/`infer_budget_ms`；阈值更新列 P1 |
| 3 | B-10 "不丢"不成立 | `abi.rs:218` `apx_free` 直接 drop `Handle`/`Pipeline`，无排空 | 改为"允许丢失，宿主须先 `flush_tail`/开门" |
| 4 | M-04 单调不成立 | `abi.rs:341` feed 期间 `pipe.take()` → 查询 `2003` | 改为"进行中 2003、返回后可读、不跨 reset 单调" |
| 5 | I-09 只对部分降级成立 | `vad/silero.rs:24` `ORT_INIT: OnceLock<Result>` 永久缓存首次失败 | 拆 I-09a（运行期可恢复）/ I-09b（构造期须重启） |
| 6 | L-04 core 语义写错 | `session.rs` reset 只清缓冲，不清 `frames_*` | 改"会话累计，单任务用快照差"；组件 reset 的 `backend_switches` 例外注明 |
| 7 | F-21 降级目标不完整 | `Pipeline::degrade_target()` Silero→WebRTC→Energy | 拆 F-21a（构造期→Energy）/ F-21b（运行期→WebRTC 优先） |
| 8 | 命令通道峰值不可观测 | `QwenAsrStats` 只有音频 `queue_depth` 与 `channel_full` | 删峰值断言，注明无深度出口 |
| 9 | G-01 容差过紧 | `pre_roll_ms=192`、`speech_pad_ms=96` 在开时保留 | 容差改 `pre_roll + pad + 1 帧` |
| 10 | V-03 来源语义 | `LOADED_META` 为进程级全局 | 按"最近一次成功加载"写 |
| 11 | V-04 SHA 前提 | `silero.rs:112` 外部模型 SHA 为空时不校验 | 用例明确要求配置 SHA |
| 12 | I-01 运行中删 `.so` | 已 dlopen，删除不触发失败 | 并入启动期 I-04 场景 |
| 13 | I-05/S-07 无注入入口 | 无 test-only feature/可替换 Vad | 标"不可执行"，钩子单独立项 |
| 14 | t0→t1 需限定 gate | gate=0 时块只入 `gate_buf`，不交付 | 首包用例限定 `emit_gate=1`/连续模式（§5.2 已绑定） |
| 15 | F-03 未落地 | 头文件字段无注释 | 两处头文件注释已补，2.0.1 联合发行包已重打包 |
| 16 | CHANGELOG 对账公式错 | 1004 帧不进 `frames_submitted` | 改为静默点两条等式；删除不可观测的“在途命令帧”，`reset`/断连丢弃另列范围 |


### 17.2 首字延迟打点链

```text
t0 PTT 按下
t1 第一个 AUDIO_BLOCK 交付（首包）
t2 feed_pcm_frame 返回（入 core）
t3 TaskStarted 事件
t4 第一个 intermediate
t5 final
```

对外报数成对：`t0→t1`（本地链路）、`t3→t4`（服务链路），分开给 p50/p95/p99。

### 17.3 结构化日志 schema v1.1

```json
{"v":1,"t_ms":1234,"task":"t-07","seq":18,"src":"apx","ev":"AUDIO_BLOCK",
 "begin":23552,"end":25600,"frame_ms":128,"backend":0,"gate":1,"vad_gate":0,
 "queue_depth":3,"infer_us":1840,"bytes":4096,"rc":0,"retry":0}
```

新增 `vad_gate`（区分两套门控）；core 侧统计按任务结束落一行：

```json
{"v":1,"t_ms":9000,"task":"t-07","src":"core","ev":"STATS",
 "sub":120,"buf":120,"sent":120,"drop":0,"rej":0,"full":0,"depth":0,"audio_ms":7680}
```

必填：`v,t_ms,task,seq,src,ev`；性能追加 `infer_us,queue_depth`。禁止写 `text`（debug 显式开启且脱敏除外）。

### 17.4 判定式（供脚本实现）

```text
时间轴： emitted_samples + dropped_output_samples == resampled_input_samples
        （补零不计 emitted；residual 计入 emitted）
块长：   len % 2 == 0 && len/2 == frame_ms*16        // 残块除外
水位：   queue_depth_max <= 0.8 * capacity
长稳：   (rss_end - rss_start) / hours <= 1 MB/h
性能：   RTF_peak < 1.0；baseline 退化 <= 15%；infer_p50/frame_ms <= 25%
丢样：   短窗 queue_dropped == 0；长窗按 S-06 计数对账
对账：   |last_task_audio_ms - 上行音频毫秒| <= 500 + frame_ms + 残帧（口径标定后）
统计：   0 失败 / n 次 → 失败率 95% 上界 ≈ 3/n（n=30→10%，n=100→3%）
```

### 17.5 用例编号索引

`F-xx` 功能边界 ／ `B-xx` 桥接状态机 ／ `P-xx` 性能 ／ `S-xx` 压力极端 ／ `G-xx` 门控 A/B ／ `I-xx` 故障注入 ／ `M-xx` 并发 ／ `L-xx` 长稳 ／ `A-xx` 兼容 ／ `R-xx` 隐私合规 ／ `V-xx` 2.0.x 语义锁定 ／ `Q-xx` VAD 质量。

### 17.6 与路线图的对应

路线图的 C1–C7 保留为"功能冒烟"；G1–G8 正式落到 B-01～B-13，不再停在矩阵空行。路线图"立刻三步"仍有效，第 2 步判据改为"静默丢样为零（core stats 对账）"。
