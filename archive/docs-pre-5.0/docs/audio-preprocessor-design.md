# AudioPreprocessor 设计规范（转码 + VAD + RMS + 分帧聚合）

> 定位：`qwen-asr-core` 之上的**宿主音频接入层**实现规范。本文既是行为规范，也是接口契约；所有条款以能与 `qwen-asr-core 2.0.3`（C ABI v1）对接且无冲突为前提。

## 1. 文档信息

| 项 | 内容 |
| --- | --- |
| 组件名 | `AudioPreprocessor`（C ABI 前缀 `apx_`） |
| 依赖 | `qwen-asr-core 2.0.4`，`ABI_VERSION = 1`；Silero VAD v6（ONNX，**模型内嵌**，约 2 MB）；onnxruntime（**系统动态库**，CPU 版，约 20–30 MB，**必须是 ORT 1.22.x / C API v22**）；libfvad（**仅降级**） |
| 交付形态 | 独立动态库 `libaudio_preprocessor.so.1`（纯 C ABI，符号隐藏 + 版本脚本），见 §17 |
| ABI 状态 | **v1 布局定稿（未对外发布过旧布局）**：`struct_size` + `reserved` 已就位，自首发起只允许尾部追加字段 |
| 版本 | 规范 v2.4（含 §18 图示、§19 实现基线、§20.7–§20.11 迭代记录）；代码 `audio-preprocessor` 2.0.4 |
| 实现依赖 | **零第三方依赖（std-only）**：重采样、JSON 解析、VAD 兜底、探针均自实现；ORT / libfvad 只在运行时 `dlopen` 探测，不链接 |
| 目标平台 | Linux / Deepin，Fcitx5 插件进程内加载 |
| 输入 | 麦克风 16k / 32k / 44.1k / 48k，1–2 声道，s16le 裸 PCM |
| 输出 | 16 kHz / 单声道 / s16le，档位块 100 / 128 ms（Route B：由 VAD 后端决定） |
| 不在本文范围 | ASR 网络协议、事件归一化、UI 渲染、密钥管理 |

术语：

- **VAD 推理帧**：送进 VAD 模型的固定长度音频块（Silero 512 样本 / WebRTC 160·320·480 样本）。
- **ASR 发送块**：聚合后送入 `qwen_asr_session_feed_pcm_frame()` 的块（100 / 128 ms）。
- **对齐**：ASR 发送块样本数能被 VAD 推理帧样本数整除。
- **残帧**：`flush` 时不足一个 ASR 发送块的尾部音频。

## 2. 职责边界

做：

- 声道混合、重采样到 16 kHz 单声道 s16（支持 16k / 32k / 44.1k / 48k，1–2 声道；>2 声道拒绝并返回 `2004`）；
- 10 / 20 / 32 ms 粒度的帧切分与再聚合；
- VAD 推理、语音段状态机、pre-roll、hangover；
- RMS 音量计算与事件上报；
- 输出门控（ASR 未就绪时暂存）、残帧 flush、复位。

不做：

- 不做 ASR 协议、不直接发起 `run-task` / `finish-task`（由宿主按事件驱动）；
- 不做降噪、不做 AGC、不做回声消除（可作为前置可选插件，需在本文之外另行评估）；
- 不做网络重试与背压退让（1004 退让由宿主执行）；
- 不持有 `queue_capacity`（该参数属 `qwen-asr-core`，见 §3.5）。

硬约束：

- **放弃 AGC**：增益变化会改变 VAD 概率分布，降级/切换后端时行为不可比。
- **不做降噪**：降噪引入相位与时延，会破坏样本索引时间基准。
- **下混公式**：`s = (int32_t)L + (int32_t)R`，输出 `clamp(s / 2, -32768, 32767)`；不做限幅以外的任何加权（防止"只取左声道"这类隐性错误）。

## 3. 与 Qwen ASR 的契约对齐

### 3.1 喂帧接口

`qwen_asr_session_feed_pcm_frame(session, data, len)` 不校验帧长，只校验空指针与 `len == 0`，内部 `to_vec()` 后入 64 槽命令通道（`try_send`，非阻塞）。因此本组件的任何档位输出都必须满足：

- `len` 为偶数（s16le，`len == samples * 2`）；
- 单块样本数 = `audio_frame_ms × 16`（100→1600、128→2048）；块边界按样本精确切分，不要求与 VAD 帧整除；
- 不得为零长度块（空块返回 `INVALID_CONFIG`）。

### 3.2 状态门禁

`qwen-asr-core` 仅在 `TaskStarting` / `TaskStreaming` 接收帧，`Connecting` 及以后状态返回 `1003`。本组件用**输出门控**承担这一职责（见 §9.5 `apx_set_emit_gate`）：

- 宿主在任务态为 `Starting` / `Streaming` 时置 `gate = 1`；其余（`Idle` / `Connecting` / `Finishing` / `Failed`）保持 `gate = 0`；
- **如何得知进入 `Starting`**：`qwen-asr-core` 不提供连接态变更事件，且 `Connecting` 期间 `get_states` 把任务态回填为 `Idle`。宿主必须在 `start_task()` 之后以 **10–20 ms 周期轮询 `get_states`**（只在这一个窗口内轮询，进入 `Starting` 即停），不得把轮询常驻；
- 组件内部有界输出缓冲（默认 **3 s**，只作握手抖动的兜底容量，**不追求覆盖连接超时**）暂存，超限按 `DropOldest` 丢最旧并计数，同时发 `GATE_OVERFLOW`；
- **等待时限由宿主控制**：`session_connect_deadline_ms`（默认 2500 ms）从 `start_task()` 起计时，到点仍未进入 `Starting` 就 `cancel()` + `apx_reset()` + 明确报错，**不靠加大缓冲硬扛**——慢到秒级的握手大概率是断网/拦截/服务侧异常，继续等只会积累失败时长；
- `gate` 由 0 转 1 时，组件按 ≤2× 实时补发积压块（历史缓冲补发上限与 `qwen-asr-core` §8.1.1 一致）。
- **容量是帧长的派生量（2.0.3 明确）**：`gate_cap_blocks = output_buffer_ms / frame_ms`（整除），`hist_cap_blocks = ceil(pre_roll_ms × 16 / block_samples)` 且 `block_samples = frame_ms × 16`。默认 `3000 / 128 = 23` 块，即 **2944 ms，不是整 3 s**；100 ms 档为 30 块（3000 ms）。
- **切档与改配置后必须重算**：`apply_backend()`（运行期降级 128 ↔ 100）与 `apply_runtime_config()`（轻路径改 `output_buffer_ms`）都要重算上述两个容量。2.0.2 及更早只在构造期算一次，Silero→WebRTC 降级后门控窗口会从 3000 ms 缩到 2300 ms（23 × 100 ms），3 s 积压提前丢块。
- **补发时机只有一个入口对**：`pump_gate()` 只在 `apx_feed_pcm()` 与 `apx_set_emit_gate()` 内部被调用。因此"开门后不再喂帧"时积压不会自动释放；宿主要么持续喂帧，要么再次调用 `apx_set_emit_gate(1)`（或 `apx_flush_tail()`，其交付语义绕过 gate 直接排空）。

> 为什么不等到 `TaskStarted` 才放行：`qwen-asr-core` 在 `TaskStarting` 阶段已有启动缓冲，早放行能把“按下即说”的头几十到几百毫秒直接交给库内缓冲，少一次本地搬运。

### 3.3 残帧

`qwen-asr-core` 不补零、不自动 flush。本组件 `apx_flush_tail()` 必须：

1. **先 drain 重采样器**：把 rubato 内部延迟缓冲按 `flush` 语义取出（不足一帧的输出也要写出），否则尾部固定丢 1–2 ms；
2. 把不足一块的尾部音频按**实际样本数**直接输出（不补零，允许最后一块短于 `audio_frame_ms`）；
3. 同步跑完 VAD 状态机，必要时发出 `SPEECH_END`；
4. 返回后保证"音频已全部交付"，宿主方可调用 `finish_task()`。

事件顺序固定为 `AUDIO_BLOCK`（含短残块）→ `SPEECH_END`（若段未闭合）→ `FLUSH_COMPLETED`；三段都走同一回调线程，不发异步补发。

边界行为：

- `flush_tail` 是**显式交付**语义，绕过 gate：残块与 `gate_buf` 中积压块都直接回调交付，再发 `FLUSH_COMPLETED`。宿主只在任务态可接收（`Starting/Streaming`）时调用；`Connecting/Failed` 直接 `cancel/reset`，不 flush。
- 重复调用严格幂等：第二次及以后直接返回 `APX_OK`，不产生音频、不再发 `FLUSH_COMPLETED`（重复事件会被宿主误判为第二个任务边界）；
- 未 `reset` 前再次 `feed` 属于新会话，组件要求先 `apx_reset()`，否则返回 `2003`。
- 配置热更/冷配置若触发 VAD 或重采样重建，新 `Pipeline` 继承旧句柄的 flush 标志；**重建不等于 reset**，仍须显式 `apx_reset()` 后才能 feed。
- **重建继承的状态集合（2.0.3 明确定义）**：`flushed` 标志、`out_pos`（事件 `begin_sample` 的基准，单调不回退）、`ApxStats` 全部计数。重建**不清统计、不重置时间轴**，`apx_reset()` 是唯一清零途径；回调注册（`apx_set_callback`）在重建时原样保留。前置条件仍是句柄处于 Idle（`!gate_open && gate_buf/hist/block_acc/pending` 皆空），否则返回 `2003`。

### 3.4 背压

`1004` 由宿主处理：退让重试，不重复上行已确认入队的帧。**本组件不链接 core、不调用 `feed_pcm_frame`，因此根本感知不到 1004**——退让、丢弃、计数全部发生在宿主的 ASR 适配层，组件只负责不阻塞、不内置重试。队列满的语义在 `qwen-asr-core` 内部按 `DropOldest` / `DropNewest` / `Reject` 处理，组件不感知。

退让参数（默认值如下；宿主可整体覆盖为一组自定义序列，但必须单调递增且总时长 ≤ 150 ms）：

| 项 | 值 |
| --- | --- |
| 首次退让 | 10 ms |
| 退让策略 | 每次翻倍：10 → 20 → 40 ms |
| 最多重试 | 3 次（累计约 70 ms） |
| 执行线程 | **必须在 ASR 适配线程**；禁止在音频工作线程里 sleep——70 ms 阻塞会让 VAD/RMS/聚合全停，采集环可能溢出 |
| 抖动 | 每级退让叠加 ±20% 随机抖动，避免多会话同步尖峰 |
| 仍失败 | 丢弃该块，计入宿主侧 `drop_output`，置 `1004_exhausted` 标志（**宿主侧指标，不进 `ApxEventType`**） |
| 禁止 | 无限重试、跨任务重放、把已确认入队的帧重发

> 为什么封顶：输入法场景里连续丢弃 3 次（约 70 ms 音频）远好于无限重试导致队列越堆越旧——滞后吐字比少几个字更伤体验。

### 3.5 队列容量

`queue_capacity` 单位是**帧数**，属 `qwen-asr-core` 配置：

- 未显式配置 → 按 `20000 / audio_frame_ms` 自动折算（200 / 156 / 125）；
- 显式配置 → 固定，不随档位变化。

本组件**不写**该字段，只负责在档位变化时把生效的 `audio_frame_ms` 通知宿主（§9.6 事件），由宿主在任务边界写回 ASR 配置。

### 3.6 复位

`qwen_asr_session_reset()` 清链路与队列，但**清不到本组件内部状态**。因此：

- 一段录音结束，宿主必须同时调用 `apx_reset()` 与 `qwen_asr_session_reset()`；
- `apx_reset()` 清空：重采样器相位、对齐残块、输出缓冲、VAD 隐状态（Silero RNN state / fvad 实例）、静音计数器、pre-roll 环、统计计数；
- 遗漏任一侧都会导致下一段首字被上一段残音污染。

### 3.7 错误码隔离

`qwen-asr-core` 使用 `1001–1011`。本组件使用 `2001–2011` 独立段，宿主按前缀区分来源，禁止混判。

## 4. 数据流与线程模型

```
设备回调线程（RT）      工作线程（普通优先级）                  ASR 内部线程池
─────────────────     ─────────────────────────────────        ────────────────
采集 → 宿主环形缓冲 ──→ 重采样 → 对齐切帧 → VAD 推理
                        ├→ RMS 计算          ──→ 事件回调
                        ├→ 语音状态机        ──→ 事件回调
                        └→ 聚合 100/128ms（精确切块）──→ 门控缓冲 ──→ feed_pcm_frame()
```

线程纪律：

| 模块 | 线程 | 说明 |
| --- | --- | --- |
| 采集回调 | 设备 RT 线程 | 只入宿主环形缓冲；禁止重采样、推理、分配、日志、锁 |
| 重采样 | 工作线程 | 每路一路，串行流水 |
| 对齐切帧 | 工作线程 | 单线程持有残块，无锁 |
| VAD 推理 | 工作线程 | Silero / WebRTC 同线程串行，天然无竞态 |
| RMS | 工作线程 | 复用 VAD 同一块样本，不重复拷贝 |
| 聚合与门控 | 工作线程 | 输出块在本线程构造，回调同线程抛出 |
| ASR 发送 | ASR 内部线程池 | 组件只投递，不阻塞网络 |

- 组件**不创建任何线程**；`apx_feed_pcm` 与所有回调都在调用方工作线程执行。
- **`apx_feed_pcm` 只允许在专用工作线程调用**（不得在 UI 线程、设备 RT 回调线程调用）：虽然它非阻塞，但内部同步跑 VAD 推理，会占用调用线程。
- 回调内**允许**：读取事件字段、拷贝 `pcm`、置标志位、投递到宿主自己的队列。**禁止**：阻塞、操作 UI、重入 `apx_feed_pcm`、`apx_free`、`apx_reset`、`apx_update_config`。白名单之外按未定义行为处理。

### 4.1 VAD 推理预算与降级阈值（正式条款）

**预算定义**：单帧 Silero 推理（512 样本，window = hop）从进入到返回的**墙上时间 ≤ 3 ms**，基准硬件 14600K。该值是**交互档策略值，不是硬件能力值**——低端 ARM 上可标定为 5–8 ms（`infer_budget_ms` 可配，范围 2–8），否则弱设备会稳定超预算、每次都降级。只计推理本身，不含重采样、状态机、事件回调。

这个 3 ms 不是该 CPU 的能力极限（实测远低于此），而是为输入法插件预留的隔离预算：超了说明运行环境出了问题，不是模型慢。

| 会超预算的典型场景 | 说明 |
| --- | --- |
| CPU 被抢占（最常见） | 编译、视频编码、打包等占满核心，线程拿不到时间片，推理中途被挂起 |
| ORT 内部抖动 | 全局锁、内存分配、缓存回收、线程池临时争抢（已配 `intra_op=1` 仍可能有尖峰） |
| 低性能设备 | 老的 ARM / 弱嵌入式，算力本身就不够，稳定超预算 |
| 内存压力 | 模型页被换出到 swap，推理触发缺页中断 |

**判定规则**：

1. 单帧偶发超时 → 允许，只计 `infer_overrun_count`，不降级；
2. **连续 3 帧超预算** → 判定为持续异常，触发降级（不是调度毛刺）；
3. **连续 3 次推理返回错误** → 同样触发降级；
4. **两条路径必须分开读**（v2.0.x 明确）：
   - **构造期缺依赖**：`apx_new` / `apx_configure` 时 ORT 不可用、模型加载失败。走"同档位换后端"——128 ms 内 Silero → Energy，**不改档位**，只发 `BACKEND_FALLBACK`；`audio_frame_ms=100` 时 WebRTC 不可用直接 `2002`。
   - **运行期失效**：推理连续 3 次超预算或连续 3 次返回错误。走阶梯 `Silero → WebRTC(100 ms) → Energy`，**改档位**，因此在任务边界同时发 `FRAME_TIER_CHANGED` + `BACKEND_FALLBACK`。WebRTC 未接线时直接落到 Energy（仍是 128 ms）。
5. 降级只在**任务边界生效**：本任务继续用当前后端（允许碎片），下一任务开始前整体切到 `webrtc + 100 ms`。
    **"任务边界"在组件里只有两个可观测信号**：`apx_flush_tail` 返回（本次任务音频已全部交付完）与 `apx_reset`（宿主宣告任务切换）。降级判定可以在 `feed` 里累积，但**切换动作只允许发生在这两处**——绝不在 `feed` 中途清缓冲或改档位，否则连续 `Streaming` 会丢音频。
6. 降级后按实际是否改档发出 `BACKEND_FALLBACK`（必发）与 `FRAME_TIER_CHANGED`（改档才发），并把 `infer_overrun_count` 写进日志与统计。

**计时要求**：必须用单调时钟（`Instant` / `CLOCK_MONOTONIC`），不得用墙钟；每帧结束记录一次耗时，`ApxStats.infer_time_p95_us` 取最近 256 帧滑动窗口。

## 5. 分帧与对齐矩阵（Route B：后端与档位强绑定）

VAD 推理帧（16 kHz，由后端决定，组件不可改）：

| 后端 | 推理帧样本数 | 对应时长 |
| --- | --- | --- |
| Silero v6 | 512（固定） | 32 ms |
| WebRTC | 320（本设计固定用 20 ms 档） | 20 ms |
| Energy（兜底，非规范） | 512 | 32 ms |

**配对规则（硬约束，配置层直接拒绝交叉组合）**：

| 后端 | 唯一允许的 ASR 块 | 块样本数 | 关系 |
| --- | --- | --- | --- |
| `silero_v6` | 128 ms | 2048 | 4 × 512 |
| `webrtc` | 100 ms | 1600 | 5 × 320 |
| `auto` | 100 或 128（由最终选中的后端决定） | — | 见下 |

- 显式写 `vad_backend=silero_v6` 却配 `audio_frame_ms=100` → `2002`；
- 显式写 `vad_backend=webrtc` 却配 `128` → `2002`；
- **160 ms 在 Route B 下关闭**：它与两套 VAD 都无法形成稳定配对（Silero 5×512 勉强整数，但 160 档首字实测更慢且下游无对应 ASR 版本），如确有批量实验需求，另行开白名单，不默认放开。

**为什么强绑定**：两套 VAD 各自对应不同版本的 ASR 侧配置（`audio_frame_ms` 与队列容量一起变），交叉组合会让宿主在两个时间假设之间来回切，联调与计费口径都难对齐。绑死之后，宿主只需按"后端 = 档位 = ASR 版本"三元组配置。

**块切分与 VAD 帧解耦（v0.2.0 起）**：

- 输出块按"还差多少样本到 `bs`"从当前 VAD 帧里精确切出，剩余部分留给下一块；
- 因此块长与 VAD 帧长**不再要求整除**，`end - begin` 恒等于 `frame_ms × 16`；
- 整除性从"正确性要求"降级为"调用节奏的偏好"：整除时每个 VAD 帧恰好整块进出，非整除时会有一帧被拆到两个块里，仅影响实现路径，不影响时间戳。

**核心正确性原则**：时间基准一律是全局样本索引（`begin_sample` / `end_sample`），不是"第几个 VAD 窗口"。任何切分都必须满足 `end - begin = 块样本数`。

## 6. VAD 后端策略

### 6.1 默认：Silero VAD v6

- 推理帧 512 样本（window = hop = 512，16 kHz）；换模型导致 hop ≠ 512 时须重算 §5 矩阵，实现不得静默沿用。
- **Silero 与 WebRTC 互斥**：任一时刻只有一个后端在运行，不存在两个后端并行打分再合并；切换是替换，不是叠加。
- 参数：`threshold = 0.5`、`min_speech_ms = 96`、`speech_pad_ms = 96`、`pre_roll_ms = 192`（对齐核心 §8.1.1 的 150–250 ms）。
- 有状态：每路独立 RNN 隐状态；模型会话可多路共享。

### 6.2 降级：WebRTC VAD

触发条件（任一）：模型文件缺失 / 校验失败、ONNX Runtime 初始化失败、推理连续异常、显式配置 `vad_backend = "webrtc"`。

**定位**：WebRTC 只作**降级兜底**，不作日常默认后端。`vad_backend = "webrtc"` 的唯一正当用途是诊断与降级验证（例如现场复现、A/B 排查），不得写进任何默认配置模板；正常配置只允许 `auto` 或 `silero_v6`。

- 推理帧 320 样本（20 ms），敏感度 2（中等）。
- 概率阈值不适用，`is_speech()` 由后端内部实现，上层只消费布尔结果。
- 生命周期：降级时 `fvad_new()`，切换/销毁时 `fvad_free()`。
- 降级是**整套参数联动切换**（后端 + ASR 档位 + 队列容量重算 + 事件通知），不允许只换后端不改档位——那是隐性 bug 的来源（见 §6.3、§11）。

### 6.3 档位联动规则（Route B）

`audio_frame_ms` 取值：`"auto"`（默认）/ `100` / `128`。

| 配置 | 生效后端 | 实际档位 | 行为 |
| --- | --- | --- | --- |
| `auto` + `auto` | Silero（可用时） | 128 ms | 首选组合，4×512 |
| `auto` + `auto` | Silero 不可用时 → Energy | **仍为 128 ms** | 只换后端不换档位，仅发 `BACKEND_FALLBACK`（v0.2.2 修正） |
| `auto` + `100` | WebRTC（可用时） | 100 ms | 显式档位在 `auto` 下是筛选条件；WebRTC 不可用 → `2002` |
| `silero_v6` + `128` | Silero | 128 ms | 合法；后端未接线时构造返回 `2005` |
| `webrtc` + `100` | WebRTC | 100 ms | 合法；后端未接线时构造返回 `2005` |
| 其他交叉组合 | — | — | `2002`，配置层拒绝 |

- 不再有"锁定档位允许碎片"这条路径：Route B 下档位由后端决定，`vad_fallback_policy` 只决定**降级到哪个后端**（`linked` 跟随配对 / `off` 直接失败），不决定档位。
- 档位变化必须以 `FRAME_TIER_CHANGED` 通知宿主，由宿主在**任务边界**写回 `qwen_asr_session_update_config()` 的 `audio_frame_ms`（ASR 侧容量只在任务边界生效）。
- 降级链**只在运行期生效**：`Silero → WebRTC（若已接线）→ Energy`。构造期（`apx_new` / `apx_configure`）不做跨档位挑选——`auto` 只在 128 ms 内换后端（Silero → Energy），100 ms 只有显式要求时才出现（§4.1 第 4 条）。每次切换都发 `BACKEND_FALLBACK`，不允许静默替换。
- 切换瞬间保持语音段状态，但 `pre_roll` 历史环必须清空重预热（新后端帧边界不同，旧样本不能混用）。
- **`auto` 不在档位维度上静默漂移**（v0.2.2 修正）：`audio_frame_ms="auto"` 视为 128，优先 Silero，Silero 不可用则退 Energy（同为 128），绝不因为"WebRTC 恰好可用"就把宿主悄悄切到 100 ms。宿主按 128 配了 ASR 队列容量，若实际收到 100 ms 块，capacity 与首字延迟都会无声变差，且没有任何档位事件可依。

## 7. 语音段状态机与输出语义

### 7.1 输出语义（先定这条，其余由此推导）

`AUDIO_BLOCK` 默认是**连续输出**：除 `gate=0` 暂存期外，每 `audio_frame_ms` 无条件输出一块，本地 VAD **不裁剪上行音频**。

| 语义 | 对 ASR | 对计费 | 对本地 VAD |
| --- | --- | --- | --- |
| **连续输出（默认）** | 端点上由服务端裁决，本地 VAD 只做 UI 与事件 | 静音也上行，音频秒数按实际录音计 | 误判不影响识别结果 |
| 门控输出（可选） | 本地先裁剪再上行，被裁掉的音频云端收不到，可能缺字 | 静音不上行，省音频秒数 | 误判直接伤识别 |

定这条的理由：

1. **本地裁剪不可逆**：服务端本身也要判断句尾，但它只能在收到的音频上判断。本地若先裁一遍，被裁掉的起音、气声服务端直接看不到，识别结果里就是缺字，且无法事后修复。本地 VAD 只看不裁时不存在这个问题；
2. **计费未对账**：静音帧服务端接受，但静音是否计入音频秒数尚未实测对账，不能以"省费用"为默认理由；
3. **首字优先**：裁掉的每一毫秒都是首字延迟的净损失，而输入法场景首字就是全部体验。

因此配置项 `vad_gate_audio`：

- `false`（**默认**）：连续输出；VAD 只产生 `SPEECH_START` / `SPEECH_END` / RMS，供 UI 与后续持续监听使用；
- `true`：门控输出，只上行语音段（含 `pre_roll_ms` 前导与 `speech_pad_ms` 拖尾）；启用即视为**性能优先、识别质量自负**，日志与 `apx_get_effective` 返回的 `gated` 必须为 1；
- 门控模式仍保证块边界：段内不足一块时，在 `SPEECH_END` 处输出一个短块（不补零），`end_sample` 取真实结束位置。

> 结论一句话：默认把"什么时候算说完"交给服务端，本地 VAD 只负责让 UI 立刻有反馈。

### 7.2 状态机

状态：`Idle → Pending → Speech → Ending → Idle`。

1. **pre-roll**：始终保留最近 `pre_roll_ms` 音频（默认 192 ms，按样本计数；对齐核心设计 §8.1.1 建议的 150–250 ms）。历史环按**块**存储，容量 `ceil(pre_roll_ms×16 / block_samples)`，因此实际保留量会按块向上取整（192 ms 在 128 ms 档为 2 块 = 256 ms，多 64 ms），多出的 64 ms 是**真实音频**（不是静音），gated 模式下表现为段起点更早 64 ms，属可接受偏差。`vad_gate_audio = true` 时，`SPEECH_START` 判定成立即把该段一并上行为本段首块；`false` 时该缓冲不参与上行，只用于把 `begin_sample` 回填到真正的起音点。
2. **判入**：连续语音帧累计 ≥ `min_speech_ms` 才进入 `Speech`，过滤键盘、碰麦等短促噪声。
3. **判出**：最后一个人声帧之后，连续静音 ≥ `speech_pad_ms` 才发 `SPEECH_END`；期间若有新语音则回退到 `Speech`，不切段。
4. **段切分**：静音超过 `speech_pad_ms + 最小句间隔` 才开新段；否则合并。
5. **时间戳**：事件携带 `begin_sample` / `end_sample`（全局样本索引，`u64`），宿主换算毫秒用于显示。
6. **丢帧标记**：`AUDIO_BLOCK` 每条带**累计** `dropped_samples`（自上次 `apx_reset` 起），`SPEECH_END` 另带**本段累计**值；两个口径同时在头文件注释写明，避免宿主误用。

### 7.3 时间戳与重采样群延迟

- `begin_sample` / `end_sample` 是**输出域（16 kHz）样本索引**，从 `apx_reset` 起单调递增；只有真实丢弃（门控溢出 / 输入溢出）才产生跳变。
- rubato 存在固定群延迟（典型 < 2 ms，取决于配置的 sinc 长度）。本期**不做逐块补偿**，而是把它当作常量偏移记录在 `apx_get_effective().latency_samples` 中；UI 显示到毫秒级时该偏移不可感知。
- **宿主换算麦克风时间的规则**：`begin_sample/end_sample` 是重采样**输出域**索引；要还原到采集时刻必须减去 `latency_samples` 再除以 16 kHz，否则 UI 时间戳会整体偏几毫秒。两处必须用同一规则，不允许一处减一处不减。

## 8. RMS 与 UI

- 计算位置：重采样之后、VAD 推理之前，复用同一块样本，不额外拷贝。
- 计算式：`RMS = sqrt(sum(x²)/N)`，s16 归一化到 `[0,1]`；可选输出平方和（跳过 sqrt）以省算力。
- 输出节奏：默认 `rms_emit_ms = 32`，与 VAD 推理节奏一致；**与 ASR 档位无关**，避免切换档位时 UI 波形跳变。
- 静音段同样输出（音量为 0 附近），由 UI 自行平滑 / 降频刷新；组件不做插值、不做节流。

## 9. C ABI 接口规范

### 9.1 版本与自检

```c
const char* apx_version(void);   // 静态 NUL 结尾，长期有效
int apx_abi_version(void);       // 本期 1
```

### 9.2 生命周期

```c
ApxHandle* apx_new(void);
void apx_free(ApxHandle* h);      // 阻塞，禁止在 UI 线程调用
```

### 9.3 配置

```c
int apx_configure(ApxHandle* h, const char* json);      // 冷配置，失败 2002
int apx_update_config(ApxHandle* h, const char* json);  // 仅 Idle，部分 merge
```

### 9.4 回调

```c
typedef enum {
    APX_EVT_AUDIO_BLOCK = 0,      // 16k/mono/s16le，供 feed_pcm_frame
    APX_EVT_VAD_SPEECH_START,
    APX_EVT_VAD_SPEECH_END,
    APX_EVT_RMS,
    APX_EVT_FRAME_TIER_CHANGED,   // 生效档位变化，宿主需同步 ASR 配置
    APX_EVT_BACKEND_FALLBACK,     // 已切到降级后端
    APX_EVT_GATE_OVERFLOW,        // 门控缓冲溢出丢最旧（原名 INPUT_OVERFLOW，v1 冻结前改名）
    APX_EVT_FLUSH_COMPLETED,      // flush_tail 完成
} ApxEventType;

typedef struct {
    uint32_t struct_size;      // 恒为 sizeof(ApxEvent)
    ApxEventType type;
    const uint8_t* pcm;        // 仅 APX_EVT_AUDIO_BLOCK 有效
    size_t pcm_len;            // 字节数
    uint64_t begin_sample;
    uint64_t end_sample;
    uint32_t rms_permille;     // 0–1000
    int32_t frame_ms;
    int32_t vad_backend;       // 0=silero 1=webrtc 2=energy
    uint64_t dropped_samples;  // BLOCK=自 reset 起累计；SPEECH_END=本段累计
    uint32_t reserved[2];
} ApxEvent;

typedef void (*apx_event_cb)(void* user, const ApxEvent* evt);

int apx_set_callback(ApxHandle* h, apx_event_cb cb, void* user);
```

内存契约：`pcm` 指针**仅在回调执行期间有效**；需要延长生命周期必须由宿主拷贝或移交所有权。

### 9.5 数据入口与门控

```c
int apx_feed_pcm(ApxHandle* h, const uint8_t* data, size_t len); // 任意长度，非阻塞
int apx_set_emit_gate(ApxHandle* h, int enabled);                // 0=暂存 1=输出
```

`apx_feed_pcm` 接受任意字节长度的原始 PCM（采样率限 16k / 32k / 44.1k / 48k，声道 1–2），内部自行累积到"输入帧边界"；宿主无需对齐。不支持的输入格式返回 `2004`。

⚠ "非阻塞"指**不阻塞在 IO 上**，不等于零耗时：内部同步跑 VAD 推理，必须在专用工作线程调用（见 §4 的单帧推理预算）。

### 9.6 尾部与复位

```c
int apx_flush_tail(ApxHandle* h);  // 输出残帧 + 必要时 SPEECH_END
int apx_reset(ApxHandle* h);       // 全量清理，回 Idle
```

### 9.7 状态查询

```c
typedef struct {
    uint32_t struct_size;              // 恒为 sizeof(ApxStats)；调用方先写此字段
    uint64_t input_samples;
    uint64_t output_blocks;
    uint64_t vad_frames;
    uint64_t speech_segments;
    uint64_t dropped_input_samples;
    uint64_t dropped_output_samples;
    uint64_t residual_flushes;
    uint32_t backend_switches;
    uint32_t infer_time_avg_us;
    uint32_t infer_time_p95_us;        // 最近 256 帧滑动窗口
    uint32_t infer_overrun_count;      // 单帧推理超预算次数（偶发不降级，只计数）
    uint32_t reserved[3];              // reserved[0] = VAD 推理失败次数；reserved[1..] 保留
} ApxStats;

// 句柄级生效参数：gated / latency_samples 属于"这个句柄现在是什么状态"，
// 因此放在这里而不是进程级的 ApxBuildInfo（后者没有句柄，回答不了这个问题）。
typedef struct {
    uint32_t struct_size;      // 恒为 sizeof(ApxEffective)；调用方先写
    int32_t  frame_ms;         // 实际生效档位（与块样本数严格自洽）
    int32_t  backend;          // 0 Silero / 1 WebRTC / 2 Energy
    int32_t  vad_samples;      // 该后端推理帧样本数（512 / 320 / 512）
    int32_t  gated;            // 1 = 本句柄 vad_gate_audio 生效
    int32_t  latency_samples;  // 重采样群延迟（16 kHz 样本数）；16k 输入直通时为 0
    uint32_t reserved[2];
} ApxEffective;

int apx_get_effective(ApxHandle* h, ApxEffective* out);
int apx_get_stats(ApxHandle* h, ApxStats* out);
```

**`struct_size` 兼容规则**（三个结构体一致）：

- 库产出的 `ApxEvent`：`struct_size` 恒等于库自身的 `sizeof(ApxEvent)`，宿主据此判断可见字段；
- 宿主调用 `apx_get_stats` / `apx_get_build_info`：必须先写 `struct_size`，库只写 `min(传入值, 库 sizeof)` 的前缀，**绝不越过调用方声明边界**；
- 传入 `struct_size < 4` → 返回 `2011`；
- 传入 `struct_size` 大于库 `sizeof`：只写库自己的前 `sizeof` 字节并返回 `OK`（多出来的尾部保持调用方原值），**不视为错误**（已由 `tests/c/smoke.c` 实测覆盖）；
- 旧宿主（结构体更小）读新库：缺失字段按 0 解释，不视为错误；库回写 `struct_size` 时保留调用方声明值，不会把更大的布局塞回旧结构体。

`reserved[0]` 自 v0.2.2 起承载 `vad_error_count`（累计 VAD 推理失败帧数）：ABI v1 布局不动，只给保留位定语义。它与 `backend_switches` 配合可区分"降过级但没切成功"与"根本没出错"。

### 9.8 错误码

| 码 | 名称 | 含义 |
| --- | --- | --- |
| 2001 | `APX_ERR_INVALID_HANDLE` | 句柄无效 |
| 2002 | `APX_ERR_INVALID_CONFIG` | 配置非法 / JSON 错误 / 未知档位 |
| 2003 | `APX_ERR_INVALID_STATE` | 当前状态不允许该操作 |
| 2004 | `APX_ERR_UNSUPPORTED_FORMAT` | 输入采样率 / 声道 / 位深不支持 |
| 2005 | `APX_ERR_VAD_BACKEND` | 主后端不可用且降级策略为 off |
| 2006 | `APX_ERR_RESAMPLER` | 重采样器初始化失败 |
| 2007 | `APX_ERR_INTERNAL` | 内部错误 / panic 隔离 |
| 2008 | `APX_ERR_MODEL_INVALID` | 内嵌模型摘要校验失败 / 外部模型不可解析（触发降级，不致命） |
| 2011 | `APX_ERR_ABI_MISMATCH` | 头文件与库 ABI 版本不匹配 |

> 2009–2010 预留（推理超时、内存不足）。

**错误优先级**（同一时刻多因共存时按此顺序返回）：`2005`（`vad_fallback_policy = off` 且主后端不可用）> `2008`（模型本身不可用）> `2007`。`off` 策略下返回 `2005` 时，配置错误详情里必须带上 `2008` 的原始原因，避免"只说不能降级、不说为什么"。

### 9.9 构建信息

```c
typedef struct {
    uint32_t struct_size;             // 恒为 sizeof(ApxBuildInfo)
    const char* version;              // 库语义化版本
    const char* silero_model_source;  // "embedded" / "external" / "none"
    const char* silero_model_sha256;  // 实际加载模型的完整 SHA256（小写十六进制）；未加载为空串
    int32_t onnxruntime_available;    // 1 = 运行期能 dlopen 到 ORT（不表示模型加载成功）
    int32_t webrtc_available;         // 1 = 运行期能 dlopen 到 libfvad
    int32_t silero_adapter_ready;     // 1 = 编译期接入 silero feature 且 运行期 ORT 可加载
    int32_t webrtc_adapter_ready;     // 1 = 编译期接入 且 运行期 libfvad 可加载
    uint32_t reserved[4];
} ApxBuildInfo;

int apx_get_build_info(ApxBuildInfo* out);   // 进程级只读，不依赖句柄
```

语义（v0.2.2 收紧，修正"编译期常量冒充运行期能力"）：

- `*_adapter_ready` = **编译期接入 && 运行期依赖可加载**，是与关系，不是或关系。契约不变量：`silero_adapter_ready <= onnxruntime_available`、`webrtc_adapter_ready == webrtc_available`（C 冒烟里已断言）。
  - 反例（v0.2.1 上传版的缺陷）：库用 `cfg!(feature = "silero")` 与常量 `1` 填 ready，于是在没有 ORT、没有 libfvad 的机器上仍然打印 `silero_ready=1 webrtc_ready=1`，宿主 UI 把点不亮的选项点亮。
- `*_available` 只回答"依赖能否加载"；两者都为 1 才可能真正跑该后端。宿主判据统一为"看 ready，不看 feature"。
- `silero_model_source` 与 `silero_model_sha256` 描述**实际加载成功的那一份模型**，由加载器在成功后回写（`OnceLock` 记录），而不是编译期常量：
  - 内嵌模型加载成功 → `"embedded"` + 内嵌 SHA256；
  - 外部文件加载成功 → `"external"` + 该文件实测 SHA256；
  - 尚未加载（如 ORT 缺失、构造失败、进程还没建句柄） → `"none"` + 空串，合法取值。
- `reserved[0]`（v2.0.x 起）：已满足的 ORT C API 版本（当前为 `22`），`0` 表示没装/版本不够；
- `reserved[1]`（v2.0.x 起）：`1` 表示本进程**确有 Silero 会话成功建立过**。这是"真能跑"的证据，`ready` 只是"应该能跑"的推断。宿主若要严格判定，用 `ready && reserved[1]`，或者直接读 `apx_get_effective().backend == 0`；
- 字符串生命周期与库相同，宿主不得释放；`silero_model_sha256` 为 NUL 结尾的完整 64 字符十六进制（不是前 16 位）；
- 用途：启动时判断是否需要在 UI 提示"语音检测已降级"，以及日志自证"内嵌模型 + 系统 ORT"是否真的生效。

### 9.10 事件顺序契约（重要）

`flush_tail` 的固定顺序是：**全部分块 → `SPEECH_END`（若有）→ `FLUSH_COMPLETED` → 降级事件（`BACKEND_FALLBACK` / `FRAME_TIER_CHANGED`）**。

`FLUSH_COMPLETED` 不是"回调结束"的信号，它只表示"本次任务的音频已全部交付"。因此：

- 宿主**不得**在 `FLUSH_COMPLETED` 回调内部立刻固化下一任务的 ASR 配置；
- 同一批回调里若随后出现 `BACKEND_FALLBACK` / `FRAME_TIER_CHANGED`，以最后一条为准；
- `apx_reset` 同样会补发挂起的降级事件（在 reset 之后、函数返回之前发出）。

这样安排的原因：`FLUSH_COMPLETED` 携带的 `frame_ms` / `backend` 描述的是**刚刚交付那批音频**，而降级描述的是**下一个任务**。如果把降级提前，`FLUSH_COMPLETED` 的状态字段就会与刚交付的音频自相矛盾。

## 10. 配置项

```json
{
  "in_sample_rate": 48000,
  "in_channels": 2,
  "in_format": "s16le",

  "audio_frame_ms": "auto",
  "vad_backend": "auto",
  "vad_fallback_policy": "linked",

  "silero_model_path": "",          // 空 = 用内嵌模型；非空 = 覆盖加载
  "silero_model_sha256": "",        // 可选；非空则强校验，不匹配即降级
  "silero_threshold": 0.5,
  "min_speech_ms": 96,
  "speech_pad_ms": 96,
  "pre_roll_ms": 192,
  "webrtc_sensitivity": 2,

  "infer_budget_ms": 3,
  "rms_emit_ms": 32,
  "output_buffer_ms": 3000,
  "log_level": "info"
}
```

`vad_gate_audio`（默认 `false`）**不进公开配置模板**：能力保留、示例不列，避免集成方随手打开；需要时由实现方显式写入。

校验规则（越界返回 `2002`）：

| 字段 | 取值 |
| --- | --- |
| `in_sample_rate` | 16000 / 32000 / 44100 / 48000 |
| `in_channels` | 1 / 2（>2 拒绝） |
| `in_format` | 本期仅 `s16le` |
| `audio_frame_ms` | `"auto"` / `100` / `128`；**160 已关闭**（Route B） |
| `vad_backend` | `auto`（默认，Silero 优先）/ `silero_v6`（强制）/ `webrtc`（降级与诊断） |
| `auto` + 显式档位 | 显式档位在 `auto` 下是**筛选条件**：只在能产出该档位的后端里挑（`auto+100` 只会选 WebRTC，`auto+128` 会选 Silero/Energy）；无候选则 `2002`（`auto+100` 在 libfvad 不可加载时即属此类） |
| **配对约束** | `silero_v6` 只允许 128；`webrtc` 只允许 100；交叉组合返回 `2002` |
| `vad_fallback_policy` | `linked`（跟随配对换后端）/ `off`（不降级，返回 `2005`）；`keep` 在 Route B 下等价于 `linked`（档位由后端决定，不存在"保持档位换后端"） |
| 数值字段 | 一律先做范围校验再转换：`in_channels`/`webrtc_sensitivity` 超出 `u8`、`audio_frame_ms` 带小数、`in_channels=2.7` 全部拒绝，不做静默截断 |
| `log_level` | `error` / `warn` / `info` / `debug`，写入 `Config.log_level` 供宿主统一日志级别 |
| `silero_model_path` | 空串 = 内嵌模型；非空 = 外部文件覆盖，必须是可读的 `.onnx` |
| `silero_model_sha256` | 空串 = 不做强校验；64 位十六进制 = 强校验，不匹配按 `2008` 降级 |
| `min_speech_ms` / `speech_pad_ms` / `pre_roll_ms` | 32–2000，且 `pre_roll_ms` 不超过 `output_buffer_ms` |
| `infer_budget_ms` | 2–8（默认 3）；交互档策略值，弱设备按实测标定，不是硬件能力上限 |
| `output_buffer_ms` | 1000–5000（默认 3000）；该值只决定容量，不决定等待时长，不得用「拉大容量」替代超时控制 |
| `vad_gate_audio` | `false`（默认）/ `true`（门控）；属内部高级项，不进公开模板，`true` 时日志与 `apx_get_effective().gated` 标记 |

### 10.1 宿主侧策略参数（不在 apx 配置内）

这两项由宿主持有，组件不解析、不落实，但契约上必须成对使用：

| 参数 | 默认 | 含义 | 超限动作 |
| --- | --- | --- | --- |
| `session_connect_deadline_ms` | 2500（交互档）；弱网可配 3000–5000 | 从 `start_task()` 起，到必须进入 `Starting` 的时限 | `cancel()` + `apx_reset()` + 上报 `CONNECT_TIMEOUT`，缓冲清空 |
| `task_started_timeout_ms` | 15000（核心默认） | 已进 `Starting` 后等 `TaskStarted` 的时限 | 由核心置 `Failed`，宿主不再重试本次输入 |

**UI 总预算**：交互模式下两个时限相加最长可达 17.5 s（2.5 + 15），对输入法不可接受。宿主必须再设一层 UI 总预算 3–5 s（到点必须 `cancel()` + `apx_reset()` 后再提示，不允许只关 UI、留下在途任务），核心的 `task_started_timeout_ms = 15000` 保留给批量转写场景使用。

原则：**容量与耐心分开**。`output_buffer_ms` 决定“最多存多少”（3 s），`session_connect_deadline_ms` 决定“最多等多久”（2.5 s）。二者不可互相替代——调大容量不解决慢握手，只会让失败来得更晚、账单更长。

> 为什么不是 12 s：正常握手 250–300 ms，链路只要通，长音频的端到端延迟也稳定在 2–3 s；一旦超过秒级还没建链，基本都是断网、防火墙拦截或服务侧异常。硬等 10 s 既吊着用户，又把大段静音上行计费，收益为零。

## 11. 与 ASR 的联动时序

正常路径：

1. 宿主 `start_task()` → `Connecting` 期保持 `gate=0`（组件暂存，容量 3 s），同时启动 `session_connect_deadline_ms = 2500 ms` 计时；宿主以 10–20 ms 周期轮询 `get_states`，任务态进入 `Starting` 即置 `gate=1` 并停止轮询；
2. 组件正常输出并支持 ≤2× 实时补发；同时宿主确保 ASR 配置里 `audio_frame_ms` 与 `apx_get_effective()` 一致；
3. 稳态：组件每 `audio_frame_ms` 输出一块（默认连续输出，见 §7.1），宿主 `feed_pcm_frame`；
4. `SPEECH_END` → 宿主按交互策略决定 `finish_task()`（PTT 模式下由按键决定）；
5. `finish_task()` 前：宿主先 `apx_flush_tail()`，再 finish；
6. 结束后：`apx_reset()` + `qwen_asr_session_reset()`。

**PTT 提前松开的处理**（核心 `finish_task` 只在 `TaskStreaming` 允许，`Starting` 下返回 `1003`）：

| 松手时状态 | 宿主动作 |
| --- | --- |
| `Streaming` | `flush_tail()` → `finish_task()`，正常路径 |
| `Starting` | `flush_tail()` 先把音频送入核心启动缓冲，然后**等 `TaskStarted`**（上限 `task_started_timeout_ms`）再 `finish_task()`；等待期不得再喂新音频 |
| `Connecting` | 直接 `cancel()` + `apx_reset()`，不重试本次输入（核心允许此状态 cancel） |
| `Connected + TaskIdle` | 只 `apx_reset()`；**不调用 `cancel()`**——核心此时会返回 `1003`（`cancel` 仅 `Connecting` / `Starting` 可用） |
| `Connecting` 且已超 `session_connect_deadline_ms` | 立即 `cancel()` + `apx_reset()`，UI 提示"网络异常，请重试"；不得等到核心的 10 s 连接超时 |
| `Failed` | 记录 `TaskFailed`，`apx_reset()`，由 UI 提示重试 |

> `Starting` 期松手是"短促按键"的常见路径（用户说完比 `task-started` 先到），必须按上表处理，否则会静默丢掉整句。

降级路径：VAD 后端切换 → 组件发 `BACKEND_FALLBACK` + `FRAME_TIER_CHANGED(100)` → 宿主在**当前任务结束后、下一任务开始前**写回 ASR 配置；不允许在 `Streaming` 中途改档位（ASR 侧容量只在任务边界生效）。

## 12. 可观测性

必打日志字段：

- `effective_frame_ms` / `vad_backend` / `vad_infer_samples` / `alignment`（`exact` / `fragmented`）；
- `speech_range`（样本索引）、`rms` 采样、`infer_us` 均值与 p95；
- `drop_input` / `drop_output` 计数、`gate_overflow` 计数、`backend_switch` 计数；
- `gated`（`vad_gate_audio` 是否生效）、`infer_overrun_count`、`alignment`。

宿主侧指标（**不属于 apx 日志**，由 ASR 适配层自行上报）：`1004` 次数、退让次数、`1004_exhausted`、丢弃块数。

关键区分：`vad_infer_samples`（32 ms 或 20 ms）与 `asr_send_samples`（128 ms 等）**不得混用**，日志字段名必须分开。

## 13. 测试矩阵

| 维度 | 用例 |
| --- | --- |
| 对齐 | 128+Silero（4×512）、100+WebRTC（5×320）；块长与 `frame_ms×16` 逐块核对（含被拆分的 VAD 帧）；交叉配对必须 `2002` |
| 输入格式 | 48k/44.1k/32k/16k，1/2 声道，非 16k 立体声混音后 VAD 一致性 |
| 音频内容 | 纯静音、稳态噪声、键盘敲击、轻声起音、句中短停顿、背景音乐、双人交替 |
| 状态机 | pre-roll 句首完整性、`min_speech_ms` 过滤、`speech_pad_ms` 不截尾、段合并 |
| 边界 | `flush_tail` 残块长度精确（补零不进输出）、1 样本残帧、`reset` 后门控/位置/计数全清、`reset` 后可立即热更 |
| 降级 | 模型缺失自动降级、降级瞬间不丢音频、切档必发 `FRAME_TIER_CHANGED` / `BACKEND_FALLBACK`、恢复后切回 |
| 依赖缺失 | 删除 `libonnxruntime.so.1` 后 `dlopen` 成功、`onnxruntime_available = 0`、全链路走 WebRTC + 100 ms |
| 构建契约 | `nm -D` 恰 14 个 `apx_*`、无 `_ZN` 泄漏、SONAME `so.1`、`ldd` 不含 `libqwen_asr` |
| 云端验证 **[发版阻塞]** | 部分尾帧（37 ms / 1184 B、1 样本）+ `finish_task` 是否被端点接受；静音连续上行是否计费 |
| 慢握手 **[发版阻塞]** | 人为延迟握手至 1.5 s：不丢首句；延迟至 4 s：2.5 s 到点即 cancel 并报错，不静默堆积 |
| 背压 | 命令通道打满触发 `1004`，退让重试后账单音频秒数与文本无重复 |
| 中途降级 | `Streaming` 中切 WebRTC：切换点不切段、`pre_roll` 重预热、块长仍精确、下一任务走 5×320 |
| 输出语义 A/B | 同一段音频，"连续输出"与"门控输出"各跑一轮，比较识别结果、首字、账单音频秒数 |
| 门控 | `gate=0` 期间缓冲与溢出（`GATE_OVERFLOW`）、`gate=1` 补发不重复、**flush 必须排空 `gate_buf`**、gated 模式 pre-roll 不得绕过门控 |
| 超时 | `session_connect_deadline_ms` 到点：缓冲清空、任务 cancel、UI 报失败，且音频不再上行 |
| Starting 松手 | `Starting` 期 PTT 松开：flush 后等 `TaskStarted` 再 finish，无 `1003`、尾音不丢 |
| 1004 归属 | 确认组件路径内无 `feed_pcm_frame` 调用；1004 只出现在宿主适配层日志 |
| 能力位一致性 | `silero_adapter_ready <= onnxruntime_available`、`webrtc_adapter_ready == webrtc_available`；未加载模型时 `model_source == "none"` 且 SHA 为空串（C 冒烟 + 集成测试双覆盖） |
| VAD 错误通道 | 推理返回错误时计 `reserved[0]` 且不判为"静默"；连续 3 次失败在任务边界降级（`fvad_process=-1` 不再被吞） |
| 轻量热更新 | 仅改 `log_level` / `rms_emit_ms` / `infer_budget_ms` 时不重建 VAD、不重置流位置；改阈值/档位/后端必须重建 |
| 档位不漂移 | `auto` + `auto` 在仅有 libfvad 的机器上仍出 128 ms 块（不得静默落到 100 ms） |
| 构建变体 | `--no-default-features` 必须能编译并跑 30 + 24；`model_meta_pointers` 不得被外层 `#[cfg]` 裁掉 |
| 元信息字符串 | `silero_model_sha256` 为 NUL 结尾、长度 64；同一进程换模型后 `source`/`SHA` 必须更新为最新一份 |
| ORT 版本判据 | 仅 `OrtGetApiBase` 存在但 `GetApi(22)` 返回空 → `onnxruntime_available=0`、`silero_ready=0` |
| 契约 | 所有输出块 `len % 2 == 0` 且 `len/2 == frame_ms×16`（残块除外）；`struct_size > sizeof` 返回 `OK` 且不越界；`feed_pcm_frame` 零返回 |

## 14. 与 Qwen ASR 规范的冲突核查结论

| 检查项 | Qwen ASR 侧 | 本组件 | 结论 |
| --- | --- | --- | --- |
| 帧长 | 不校验、任意长度 | 固定 100/128 ms（Route B 配对） | 无冲突 |
| 帧时长枚举 | `audio_frame_ms` ∈ {100,128,160} | 组件只用 100/128（按后端配对），`auto` 解析后下发具体值 | 无冲突（核心的 160 档本组件不再请求） |
| 队列容量单位 | 帧数 | 不持有该参数 | 无冲突 |
| 队列容量默认 | `20000 / frame_ms` | 切档时通知宿主，宿主写回 | 无冲突（需宿主执行） |
| 握手期音频 | 组件外（宿主）负责 | 输出门控 3 s 容量 + 宿主 2.5 s 等待时限 | 职责归位，无冲突 |
| 残帧 | 不补零、不 flush | `apx_flush_tail` 明确 flush | 无冲突 |
| 状态门禁 | `Starting`/`Streaming` 才收帧 | 门控保证只在可接收时投递 | 无冲突 |
| 1004 背压 | 宿主退让重试（10 / 20 / 40 ms，最多 3 次，超限丢块） | 不感知、不重试、不链接 core | 无冲突（职责在宿主） |
| 复位 | 清库内状态 | `apx_reset` 清组件状态 | 需成对调用，已写入规范 |
| 错误码 | 1001–1011 | 2001–2011 | 段隔离，无冲突 |
| 内存契约 | 回调内有效 | 同 | 一致 |
| 线程 | 库自持线程池 | 组件无线程 | 一致 |
| 依赖形态 | 独立 `libqwen_asr.so.1` | 独立 `libaudio_preprocessor.so.1`，上游关系，不互相加载 | 无冲突 |
| 运行时依赖缺失 | 连接失败返回错误码，不崩溃 | ORT 用 `dlopen` 延迟加载，缺失即降级 WebRTC | 无冲突（失败可降级） |

本次核查发现并已修正的两处问题：

1. **WebRTC 原生帧（10/20/30 ms）与 32 ms 链路不兼容**：直接喂 512 样本会报错。→ 降级改用 320 样本（20 ms），并联动 ASR 档位到 100 ms（5× 整数）。
2. **降级若只换后端不改档位**：20 与 128 不整除（6.4），产生持续碎片。→ 改为整体组合降级；显式锁定档位时允许碎片但必须记 `fragmented`。

### 14.1 版本前提核实（针对评审 P0-2）

以 `qwen-asr-core 2.0.3` 源码为准逐条核对，结论：**本规范的前提成立，0.1.1 不可用**。本表**只核核心库能力**；组件侧行为（门控语义、事件、`gated` 标记）由 §7.1 / §9.4 / §9.9 与 §13 测试矩阵约束，不在此表重复声明。

| 能力 | 0.1.3 实际实现 | 结论 |
| --- | --- | --- |
| `audio_frame_ms` 字段 | `src/config.rs:99` 有字段，默认 128，`ALLOWED = [100,128,160]`，越界返回 `InvalidConfig` | 存在 |
| 未显式配置容量时自动折算 | `src/config.rs:132` 默认 `capacity_for_frame_ms(128) = 156`；`queue_capacity` 显式配置则 `auto=false` | 存在 |
| `Starting` 期收帧 | `src/session.rs` `feed()`：`Starting` 入 `startup_buffer`（满则拒新帧），`Streaming` 入主队列 | 存在启动缓冲 |
| `finish_task` 状态门禁 | 仅 `TaskStreaming` 允许，否则 `1003` | 已核对，写入 §11 |
| `Connecting` 期状态查询 | `raw_states()` 返回握手期任务态 `Idle` | 已核对，写入 §3.2 轮询方案 |
| 连接/任务态变更事件 | 无（只有 `TaskStarted` 等任务事件） | 已核对，靠轮询 |

因此 `FRAME_TIER_CHANGED → 宿主写回 audio_frame_ms` 是可落地的；若对接的是 0.1.1（无该字段、容量固定 200），退化方案为：宿主收到事件后自行重算 `queue_capacity = ceil(20000 / frame_ms)` 并显式写入，不再依赖 `audio_frame_ms`。

## 15. 风险与契约边界

- 128 ms 首字最优是**单区域 / 单端点 / 当前模型版本**的实测结果，不是协议承诺；换模型或区域需复测。
- 128 ms 偏离官方"每包约 100 ms"的推荐口径（4096 B 仍在 1 KB–16 KB 区间内）。
- Silero 推理占用约 0.3%–1.5% 单核；不可放在采集 RT 回调线程。
- 降级后 VAD 检测特性变化属**质量降级**，不是流水线错误；日志与 UI 必须可见。
- 碎片组合（3.125× / 6.4×）正确性不受影响，仅判定延迟上限增加 1 个 VAD 帧。
- 组件不承诺降噪、不承诺回声消除；强噪声环境需另行评估前置插件。
- 内嵌模型使 `.so` 体积增加约 2 MB，且模型更新需随库重新发版（无法热替换，除非显式配置 `silero_model_path`）。
- 系统 ORT 版本漂移会让数值结果轻微变化（同一模型、不同 ORT 小版本）；要求 ORT ≥ 1.16 且锁 CPU EP，pinning 由打包层负责。
- **门控模式（`vad_gate_audio = true`）的计费收益未经实测对账**：本规范默认连续输出，门控属实验性开关，开启前必须先跑 §13 的 A/B 用例。
- 3 s 容量 + 2.5 s 等待时限是一组刻意收紧的参数：握手超过 2.5 s 即快速失败而不是攒音频，代价是极慢但最终成功的链路会被放弃（按实测这类占比极低）。
- 快速失败的收益是双份的：不吊用户 10 s，也不把 8 s 静音上行去计费。

## 16. 演进

1. 增加多路并发会话（每路独立句柄 + 独立状态）；
2. VAD 后端插件化（YAMNet 音频分类、双门限 VAD）；
3. 输出端增加可选 AEC 前置槽位（需重新评估时间基准与延迟预算）；
4. 统计指标增加 ABI 出口，供宿主做弱网自适应；
5. **连接预热**：空闲期维持已建链的 WS 会话（或至少预热 TLS），把常态握手压到接近 0，3 s 门控缓冲基本不会被触及——这是解决慢握手的主手段，缓冲只是兜底。

## 17. 构建与交付形态

本节为**已拍板方案**：独立动态库发布 + 模型编译期内嵌 + 系统 onnxruntime 依赖。

### 17.1 产物清单

| 产物 | 内容 | 安装路径（Debian 惯例） |
| --- | --- | --- |
| `libaudio_preprocessor.so.1` | 主体，含内嵌 Silero 模型；文件名主版本按 **ABI 主版本**，不按产品版本 | `/usr/lib/x86_64-linux-gnu/` |
| `libaudio_preprocessor.so` → `…so.1` | 开发期链接名 | 同上（`-dev` 包） |
| `audio_preproc.h` | C ABI 头文件 | `/usr/include/` |
| `audio-preprocessor.pc` | pkg-config：`-laudio_preprocessor` | `/usr/lib/pkgconfig/` |
| 打包：`libaudio-preprocessor1` / `libaudio-preprocessor-dev` | 运行时 / 开发 | — |

- **产品版本与 SONAME 分离**：2.0.3 是发版号（`apx_version()` 返回值）；SONAME 固定 `libaudio_preprocessor.so.1`，与 `APX_ABI_VERSION = 1` 一一对应。本次 0.2.3 → 2.0.x 未改结构体布局、未改枚举、未改函数签名，因此**不升 SONAME**；只有 ABI 破坏性变更才升到 `.2`。
- 2.0.0 起与 `qwen-asr-core 2.0.3` 采用**同一发版号、同一个发行包**（见 §17.10），但两个 `.so` 仍独立、互不链接。
- 不做静态库发布：静态库会让 ORT 的链接方式被迫改成静态嵌入，构建复杂度收益不匹配；确有静态需求时由宿主自行把 `.so` 静态链接进插件（见 17.6）。

### 17.2 符号可见性

- 编译期 `#[no_mangle] pub extern "C"` 仅用于 14 个 ABI 函数，其余全部 `pub(crate)`；
- 链接参数 `-Wl,--exclude-libs,ALL -Wl,--version-script=apx.map -Wl,-z,defs -Wl,-z,relro,-z,now`；
- `apx.map` 只列 `apx_*`，并用 `local: *;` 兜底；
- 验收命令：`nm -D --defined-only libaudio_preprocessor.so.1 | grep -c ' T apx_'` 必须等于 **14**（§9.1–§9.9 合计），不得出现 Rust 内部符号（`_ZN…`）。

### 17.3 模型内嵌

```rust
// src/vad/silero.rs
const MODEL_BYTES: &[u8] = include_bytes!("../../models/silero_vad.onnx");
pub const EMBEDDED_SHA256: &str =
    "f6f4407b41e05e277e7f5cfd9b9ae957b1dfe763c6076a934734c0b448e09b31";
```

- 实际路径是 `audio-preprocessor/models/silero_vad.onnx`（2,204,103 B），SHA256 常量在源码里与文件实测一致；**运行期加载后仍重算比对**，不匹配返回 `2008` 并走降级，不崩溃；
- `silero_model_path` 非空时优先加载外部文件（便于换模型验证），此时 `silero_model_source = "external"`；**任何情况下都不会出现 `"file"`**——历史文档里的该取值是早期草案，已废弃；
- `silero_model_source` / `silero_model_sha256` 由**加载成功后**回写（见 §9.9），不是编译期常量；
- 内嵌模型常驻 `.rodata`，不额外拷贝到堆；ORT 的 `Session` 从 `&[u8]` 直接构建，避免写临时文件；
- 单份 `.rodata` 约 2 MB，计入库体积，不计入常驻堆。

### 17.4 onnxruntime 依赖策略

- **动态加载（`dlopen`）而非链接期依赖**：库本身必须能在"系统没有 ORT"的机器上被 `dlopen` 成功，否则 Fcitx5 插件会整体加载失败，连降级都做不到；
- 实现上使用 ORT 的延迟加载能力（`ort` crate 的 `load-dynamic` 特性），首次使用时 `dlopen("libonnxruntime.so.1")`；
- **可用性判据不止"能 dlopen"**（v2.0.x）：探针拿到 `OrtGetApiBase` 后调用 `GetApi(22)`，返回非空才算 `onnxruntime_available = 1`。只装了 ORT 1.21 的机器会如实报 0，而不是"亮绿灯却永远落 Energy"；
- **加载路径受限**：只允许 `ldconfig` 缓存（`libonnxruntime.so.1` 裸名）+ `$ORIGIN` 同级目录，**不搜索当前工作目录、不搜索用户可写的 `$HOME` 路径**，并优先使用进程已加载的 ORT（`RTLD_NOLOAD` 语义）避免重复映射两个版本；这是防低权限目录劫持的基本要求；
- 加载失败 → `onnxruntime_available = 0` → 自动降级 WebRTC + 100 ms，日志与 `BACKEND_FALLBACK` 事件可见；
- 版本要求：ORT ≥ 1.16，**仅 CPU ExecutionProvider**；会话参数 `intra_op_num_threads = 1`、`inter_op_num_threads = 1`、`execution_mode = Sequential`——输入法插件进程里不能因 ORT 默认线程数把 CPU 打满；
- 体积预算：`libonnxruntime.so` 约 20–30 MB（拆出 `providers_*` 后更大），已确认接受；打包层建议只装 CPU EP，不装 CUDA/TensorRT provider 子包。

### 17.5 构建与验收

```bash
export PATH=$HOME/.cargo/bin:$PATH
cargo build --release            # profile: lto="thin", panic="unwind"
cargo test                       # 29 单测 + 23 集成
cargo clippy --all-targets -- -D warnings
./scripts/dist.sh                # 产物 + 导出符号数（内置 14 校验） + SONAME 软链
nm -D --defined-only dist/lib/libaudio_preprocessor.so.1 | grep -c ' T apx_'   # = 14
readelf -d dist/lib/libaudio_preprocessor.so.1 | grep SONAME                   # so.1
gcc -std=c99 -I include tests/c/smoke.c -Ltarget/release -laudio_preprocessor -lm -o /tmp/apx_smoke
LD_LIBRARY_PATH=target/release /tmp/apx_smoke                                     # SMOKE OK
```

- `panic = "unwind"` 保留，每个 `extern "C"` 入口用 `catch_unwind` 兜住并返回 `2007`；不能用 `panic = "abort"`，否则一次内部 panic 会连带杀掉宿主输入法进程；
- 不启用 `-C target-cpu=native`（发行包必须能在老 CPU 上跑），如需针对特定机型优化，走独立构建通道并明确标注；
- 依赖策略：**当前实现零第三方依赖（std-only）**，重采样、扁平 JSON 解析、能量 VAD、`dlopen` 探针均自实现，因此 `cargo build` 在无网络环境也可完成；
- 推理层接线时才引入依赖：`ort`（`load-dynamic`，动态加载 ORT）与 `sha2`（模型摘要）；建议用 `features = ["silero"]` 门控，让无模型构建仍可产出可用 `.so`；
- 不允许把 `libonnxruntime.so` 静态链进本库（体积与许可证都会失控），只允许运行期 `dlopen`。

### 17.6 与宿主、与 ASR 库的关系

| 关系 | 形态 | 说明 |
| --- | --- | --- |
| 与 `qwen-asr-core` | 两个独立 `.so`，运行时各自加载 | 本库只产出 PCM 与事件，不链接 ASR 库；两者无共享全局状态 |
| 与 Fcitx5 插件 | 插件 `dlopen` 本库（或链接期依赖） | 插件崩溃隔离由厂商层决定；本库保证不 panic 出界 |
| 静态链接 | **不提供** | 共享对象（`.so`）无法被静态链接；若宿主坚持单文件分发，必须由本库另行产出 `.a`（并静态化 ORT，构建复杂度高），本期不做，也不在文档里承诺 |
| ABI 演进 | 只增不改 | 新增函数/结构体尾字段；`struct_size` + `reserved` 已内建（§9.4/§9.7/§9.9） |

### 17.7 交付自检清单

1. `nm -D` 导出符号恰为 14 个，无 `_ZN` 泄漏；
2. `readelf -d` SONAME 为 `so.1`；
3. 拔掉 `libonnxruntime.so` 后 `dlopen` 仍成功、`apx_get_build_info` 报 `onnxruntime_available = 0`、录音走 WebRTC + 100 ms 且不报错；
4. 篡改内嵌模型一个字节后启动，返回 `2008` 且走降级，不崩溃；
5. `ldd` 不出现对 `libqwen_asr.so` 的依赖。

### 17.8 许可证与 NOTICE

| 组件 | 许可证 | 义务 |
| --- | --- | --- |
| Silero VAD（模型权重 + 代码） | MIT | 随包附 `LICENSE-silero`，`.so` 内嵌模型时在 NOTICE 中声明 |
| onnxruntime | MIT（`libonnxruntime.so`，系统包提供） | 我方不重分发；打包层声明系统依赖即可 |
| libfvad | BSD-3-Clause | 随包附版权声明，注意其源自 WebRTC 的专利声明段落 |

- 发行包必须带 `NOTICE`，列出以上四项 + 本项目自身许可证；
- 内嵌模型属"重分发模型权重"，MIT 要求保留版权与许可原文，不得只写"使用了 Silero"；
- 打包步骤必须生成 `NOTICE` 与 Debian `debian/copyright`（`dh_make --copyright mit` 或手写 `Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/`），并把四份许可证原文放进 `/usr/share/doc/libaudio-preprocessor1/`。

### 17.9 "Idle" 的定义（`apx_update_config` 前置条件）

满足以下全部条件才算 Idle，否则返回 `2003`：

1. `gate = 0`（不在 Any 任务可输出态）；
2. 门控缓冲为空、无在途 `AUDIO_BLOCK` 回调；
3. 无待执行的 `flush_tail`，且上一次 `flush_tail` 已返回 `FLUSH_COMPLETED`。

### 17.10 联合发行包（voice-stack 2.0.3）

自 2.0.0 起，本库与 `qwen-asr-core` **同版本号、同一发行包交付**，避免"库升了、头文件还是旧版、文档对不上"的三方漂移。

包形态 `voice-stack-2.0.3.tar.gz`（打包入口 `build_bundle.sh`，两库版本不一致时直接拒绝）：

```text
voice-stack-2.0.3/
├── VERSION                 # product_version / abi_version / soname 三元组
├── MANIFEST.sha256         # 全文件校验和（含自身之外的所有文件）
├── README.md               # 包级说明：链接方式、加载顺序、版本绑定规则
├── CHANGELOG.md            # 两库合并的发布记录
├── include/                # audio_preproc.h + qwen_asr.h
├── lib/                    # 两个 .so + libfvad.so
├── docs/                   # 设计规范、测试方案、联调路线图（md + html）
├── src/                    # 两库源码（不含 target/）
├── examples/               # 两个 C 冒烟示例
└── scripts/verify.sh       # 校验符号数、SONAME、头文件版本、可链接性
```

版本绑定规则：

1. `VERSION.product_version` 必须同时等于两个 `Cargo.toml` 的 `version`、`apx_version()`、`qwen_asr_version()`；
2. `VERSION.abi_version` 分别对应 `APX_ABI_VERSION` 与 `ABI_VERSION`，两者当前都是 1；包版本 2.0.3 **不代表** ABI 2；
3. 包内头文件必须与 `src/` 同源同版，`verify.sh` 用 `apx_version()`/`qwen_asr_version()` 实跑比对，不靠人工看文件；
4. 文档随包走，不接受"文档另行发送"；包外单独发的文档一律标注所绑定的 `product_version`。

## 18. 流程与状态图

图示分两套，**语义必须一致**：SVG 给人看（评审、评审记录、发布页），mermaid 源码给 AI/工具读（便于后续修改与再生成）。改图时两套一起改，不允许只改一套。

源码位置：`diagrams/*.svg`（手写矢量，无外部依赖，可离线渲染）。

### 18.1 图 1：线程边界与数据流

![图 1 线程边界与数据流](diagrams/threads-flow.svg)

```mermaid
flowchart LR
    A["麦克风采集<br/>48k 立体声 i16<br/>RT 线程"] -->|memcpy| B["环形缓冲<br/>无锁 单写单读"]
    B --> C["AudioPreprocessor 工作线程<br/>下混 (L+R)/2 → 重采样 16k 单声道<br/>VAD 帧分类 + RMS<br/>段状态机 + 聚合块<br/>门控 / 历史环"]
    C --> D["事件回调 ApxEvent*<br/>借用指针，返回即失效"]
    D --> E["宿主 ASR 适配线程<br/>连接 / 发送 / 1004 退让"]
    E -.背压只到适配层.-> F["qwen-asr-core 2.0.1<br/>命令通道 64 槽，满 → 1004"]
    style C fill:#eaf1fe,stroke:#2563d8
```

要点：组件自身**不建线程**、**不链接 core**、**不跨进程**；3 ms/帧预算的降级判定与 1004 背压是两条互不相干的路径（§4.1 / §3.4）。

### 18.2 图 2：语音段状态机

![图 2 语音段状态机](diagrams/segment-state.svg)

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Pending: 有声帧
    Pending --> Idle: 静音且未达 min_speech（丢弃候选）
    Pending --> Speech: 连续有声帧 ≥ min_speech
    Speech --> Idle: 静音满 speech_pad（发 SPEECH_END）
    Speech --> Idle: flush_tail()（强制闭合）
    Idle --> Idle: 保留 pre_roll 帧
```

`pre_roll = 192 ms` 在 Speech 起点前回填；时间戳不因裁剪/回填漂移，由 `dropped_samples` 与 `begin/end` 一起补偿（§7.3）。

### 18.3 图 3：输出门控状态机

![图 3 输出门控状态机](diagrams/gate-state.svg)

```mermaid
stateDiagram-v2
    [*] --> Closed
    Closed --> Open: apx_set_emit_gate(1)
    Open --> Closed: apx_set_emit_gate(0)
    Closed --> Overflow: gate_buf 写满（容量 output_buffer_ms）
    Overflow --> Closed: 丢最旧块并累计 dropped_output_samples
    Open --> Open: 新块直发 / 历史块 ≤2× 补发
```

`vad_gate_audio=false`（默认）时门控恒为 Open；门控只影响上行节奏，不改块内容与时间戳。

### 18.4 图 4：后端 × 档位决策与降级

![图 4 后端与档位联动](diagrams/backend-tiers.svg)

```mermaid
flowchart TD
    P["启动探针<br/>OrtGetApiBase→GetApi(22) + libfvad 符号"] -->|ready=1| A["Silero 32ms × 128ms<br/>4 帧/块，block=2048"]
    P -->|ready=0（构造期缺依赖）| B["Energy × 128ms（同档位）<br/>只换后端，不改档位"]
    P -->|显式 audio_frame_ms=100 且 fvad 可用| C["WebRTC 20ms × 100ms<br/>5 帧/块，block=1600"]
    A --> T["运行期降级判定<br/>连续 3 帧超预算 / 连续 3 次推理错误"]
    T -->|任务边界，fvad 已接线| C
    T -->|再降级 / fvad 未接线| B
    T --> E["BACKEND_FALLBACK 必发<br/>FRAME_TIER_CHANGED 改档才发"]
```

整组合降级的意义：不产生 `20 ms VAD + 128 ms 块` 的 6.4 碎片组合（§5、§6.3）。构造期缺依赖时**档位不动、只换后端**（128 ms 的 Silero → Energy）；只有显式 100 ms 或运行期阶梯降级才发生跨档位切换。

### 18.5 图 5：单帧处理时序（mermaid 源码，供 AI 读）

```mermaid
sequenceDiagram
    participant RT as 采集 RT 线程
    participant Ring as 环形缓冲
    participant W as 预处理工作线程
    participant CB as 宿主回调
    participant ASR as ASR 适配线程
    RT->>Ring: push(48k stereo i16)
    W->>Ring: pop(块)
    W->>W: 下混 → 重采样(16k) → 入 pending
    loop 每满 1 个 VAD 帧
        W->>W: VAD 分类 + RMS + 段状态推进
        W->>CB: RMS 事件（每 rms_emit_ms）
        W->>CB: AUDIO_BLOCK（聚合满 frame_ms）
        CB->>ASR: feed_pcm_frame(块)
        ASR-->>CB: 1004 → 适配层退让 10/20/40ms（不进组件）
    end
    W->>CB: SPEECH_END（pad 满足时）
```

## 19. 实现基线（v2.0.3）

本节把规范落到可执行代码，并**如实标注未实现部分**——宁可返回 `2005`，也不伪装后端。

### 19.1 交付物清单

| 交付物 | 路径 | 状态 |
| --- | --- | --- |
| crate（cdylib + rlib） | `audio-preprocessor/` | ✅ 编译通过（含 `--no-default-features`），`clippy -D warnings` 干净 |
| 公开 C 头文件 | `audio-preprocessor/include/audio_preproc.h` | ✅ C99 / C++17 编译通过 |
| 版本脚本 | `audio-preprocessor/apx.map` | ✅ 导出恰 14 个符号 |
| 打包脚本 | `audio-preprocessor/scripts/dist.sh` | ✅ 生成 `dist/{lib,include}` + 符号数校验，随包带 `libfvad.so` |
| 内嵌模型 | `audio-preprocessor/models/silero_vad.onnx` | ✅ 2,204,103 B，SHA256 与 `EMBEDDED_SHA256` 一致 |
| 单测 / 集成测试 | `tests/pipeline_tests.rs`、`src/pipeline.rs` 内部单测、`tests/c/smoke.c` | ✅ 31 单测 + 24 集成（含 2.0.3 新增 2 条容量重算单测与 1 条配置重建集成用例）+ C 冒烟 |
| 图示 | `diagrams/*.svg` | ✅ 4 张矢量图 + §18 mermaid 源码 |

### 19.2 代码地图（模块 ↔ 规范章节）

| 模块 | 文件 | 对应章节 | 关键实现 |
| --- | --- | --- | --- |
| 配置 | `src/config.rs` | §5 / §10 / §10.1 | 手写扁平 JSON 解析；拒绝宿主侧参数混入（出现即 `2002`）；Route B 配对校验；`same_vad_setup()` 判定热更新轻路径 |
| 重采样 | `src/resample.rs` | §2 / §7.3 | `(L+R)/2` 下混 + 32-tap Hann 窗多相 sinc；16 kHz 直通 |
| VAD 抽象 | `src/vad/mod.rs` | §5 / §6 | `Backend` 枚举、`Vad` trait、`is_speech -> Result<bool, VadError>` |
| Silero 适配 | `src/vad/silero.rs` | §6.1 / §17.3 | 内嵌 V6；576 = 512 hop + 64 context；张量预分配；`stateN` 回拷；加载后回写元信息 |
| WebRTC 适配 | `src/vad/webrtc.rs` | §6.2 | libfvad 六符号 dlopen、320 样本 / 20 ms、mode 1–3、`Drop` 释放 |
| VAD 兜底 | `src/vad/energy.rs` | §6.4 | 能量门限 18‰ / 释放 14‰ 迟滞，仅用于降级 |
| 探针 | `src/vad/probe.rs` | §17.4 | `OrtGetApiBase` → `GetApi(22)` 才算可用；`libfvad.so*` 裸名探测 |
| 段状态机 | `src/segment.rs` | §7.2 / §7.3 | `Idle/Pending/Speech`；`min_speech/pad/pre_roll` 按帧数换算；`close()` 供 flush 强制闭合 |
| 流水线 | `src/pipeline.rs` | §3 / §4 / §9.5 / §11 | feed → 下混 → 重采样 → 逐帧 VAD/RMS/段机 → 聚合 → 门控 → `pump_gate`；`pending_tier` 补发档位事件；运行期降级只在任务边界 |
| C ABI | `src/abi.rs` | §9 | 14 个导出；`catch_unwind`；handle 魔数；`struct_size` 前缀写；`reserved[0]` 计 VAD 错误、`ApxBuildInfo.reserved[0/1]` 报 ORT API 与模型装载 |
| 构建 | `build.rs` + `apx.map` | §17.2 / §17.4 | `--version-script` 隐藏内部符号，`SONAME=libaudio_preprocessor.so.1`，`-Wl,-rpath,$ORIGIN` |

### 19.3 能力矩阵（当前构建的真实能力）

| 后端 | 探测 | 接线（推理适配层） | 实际行为 |
| --- | --- | --- | --- |
| Silero 32 ms（512 样本） | ORT 可 dlopen **且** `GetApi(22)` 非空 | ✅ 已接线（`src/vad/silero.rs`） | ORT/模型都可用 → `backend=0`；任一不满足 → `auto` 走 Energy，显式 `silero_v6` 报 `2005/2008` |
| WebRTC 20 ms（320 样本） | `libfvad.so*` 可 dlopen 且有 `fvad_new` | ✅ 已接线（`src/vad/webrtc.rs`） | 仅 `audio_frame_ms=100` 时使用；不可用时 `auto+100` → `2002`、显式 `webrtc` → `2005` |
| Energy 兜底 | 无依赖 | ✅ 已实现 | 128 ms 内替代 Silero，并立刻发 `BACKEND_FALLBACK` |

**关键行为**：`auto` 不会让 `apx_new` 返回 `NULL`；构造期缺依赖时**保持档位**降后端（128 → Energy），不跨档位乱跳（§4.1 第 4 条）。运行期失效才走阶梯降级。

`apx_get_build_info` 的三层语义：`onnxruntime_available`（ORT 能加载且 API 版本够）→ `silero_adapter_ready`（编译期接入 && 上面那条成立）→ `reserved[1]`（真有会话建起来过）。只看第一条会把 UI 点亮，只看第三条要知道进程是否已建句柄。

### 19.4 与规范的已知差异 / 未实现项

| 项 | 状态 | 影响 | 处理方式 |
| --- | --- | --- | --- |
| Silero v6 ONNX 推理适配层 | ✅ 已接入 | 无（真实语音行为需 128 ms 流联调复核） | 本机无 ORT，仅完成编译期与降级路径验证 |
| WebRTC（libfvad）推理层 | ✅ 已接入 | 仅 100 ms 档；默认路径不会走到 | 作为运行期降级第二档 |
| 模型内嵌与 SHA256 校验 | ✅ 已实现 | 外部模型可换；SHA 不符返回 `2008` | `model_source` 取值 `embedded`/`external`/`none` |
| `silence_hold_ms`（连续 N 块静音才停上传） | **已核实并入 `speech_pad_ms`（2.0.4 关闭）** | 门控模式下 `speech_pad_ms` 就是"语音结束后继续上传多久静音"：pad 96/300/1000 分别交付 20480/24576/34816 样本，`SPEECH_END.end` 恒为语音末帧；直通模式（默认）下 SDK 从不截断，pad 无差别 | 配置层显式拒绝该键并提示改用 `speech_pad_ms`（§15 第 5 项 / §20.11） |
| 热路径 `ort::inputs!` 每帧构造 / p95 clone+sort | 未优化 | 未测出瓶颈，属 P2 | 需 128 ms 真实流 profile 后再动 |
| 1004 退让 | **不在本组件** | 无 | 由宿主 ASR 适配层执行（§3.4） |
| 门控 `vad_gate_audio=true` 的计费收益 | 未实测 | 默认关闭 | 需 §13 的 A/B 对账 |
| 构建可复现（离线 vendor） | 未做 | 干净断网机器不可构建 | 本地依赖 registry 缓存；发布前一并 `cargo vendor` |

适配层契约（实现已遵循）：

1. `SileroVad::load` 完成 ORT 会话构建，失败返回 `2005` 或 `2008`（模型校验失败优先 `2008`）；
2. `is_speech` 只返回判决，不做平滑、不做 endpoint；阈值 `silero_threshold` 由配置注入；**推理错误经 `Result` 上报**，不再被当成静音；
3. 推理在预处理工作线程内完成，不另起线程（§4 线程纪律）；
4. 单帧耗时计入 `infer_time_*` 与 `infer_overrun_count`；连续 3 帧超预算或连续 3 次错误才置降级标记，且只在任务边界生效。

### 19.5 验证证据（v2.0.3）

| 验证项 | 结果 |
| --- | --- |
| `cargo test` | 31 单元 + 24 集成，全绿（2.0.3） |
| `cargo test --no-default-features` | 30 + 24 全绿（31 中的 Silero 元信息单测随 feature 关闭；v2.0.0 修掉了该变体此前的编译失败） |
| `cargo clippy --all-targets -- -D warnings` | 0 error / 0 warning（两种 feature 组合都跑） |
| `nm -D` 导出 `apx_*` | 14（`dist.sh` 强制校验，不为 14 直接失败） |
| `readelf` SONAME | `libaudio_preprocessor.so.1` |
| C 冒烟（`tests/c/smoke.c`） | 1 s 48k 立体声 → 8 块（128 ms）；`sizeof(ApxEvent)=72`、`sizeof(ApxBuildInfo)=64` 双端一致（注意 `dropped_samples` 前有 4 B 对齐填充）；能力位一致性断言；旧结构体前缀写后哨兵未被破坏 |

C 冒烟实际输出（本机：无 ORT、`dist/lib` 内有 `libfvad.so`）：

```text
version=2.0.3 abi=1
build=2.0.3 ort=0 fvad=1 silero_ready=0 webrtc_ready=1 struct=64/64
effective frame_ms=128 backend=2 vad=512 gated=0 latency=5
blocks=8 events_blocks=8 segments=1 overruns=0 residual=1 flush=1
prefix struct_size=32 (caller value preserved)
SMOKE OK
```

flush 语义实测（2.0.3，直接对包内 `.so` 跑 C 探针；48 kHz 立体声 1.0 s 输入）：

```text
event=72 stats=96 build=64 effective=32
flush1=0 audio_delta=32118 events_delta=44
flush2=0 audio_delta=0 events_delta=0
feed_after_flush=2003
light_update=0 feed=2003
rebuild_update=0 feed=2003
configure_rebuild=0 feed=2003
feed_after_reset=0
```

配置重建语义实测（V-08，16 kHz 单声道 16 384 样本 = 8 块；重建前 `apx_set_emit_gate(0)` 回到 Idle，`output_buffer_ms` 3000→3001 触发全量重建）：

```text
v08 rc=0 in_before=16384 in_after=16384 blocks_before=8 blocks_after=8
    end1=16384 new_begin=16384 events=99
```

即：统计不清零、`begin_sample` 从 16384 继续（未回退到 0）、回调仍有效（事件总数继续增长）、`rc=0` 说明重建被接受而非被 Idle 门禁拒绝。

> 第二次 `apx_flush_tail` 严格 no-op：既不吐音频，也不再发 `FLUSH_COMPLETED`。另外，触发 VAD 重建的 `apx_update_config`（`output_buffer_ms` 3000→3001）与冷配置 `apx_configure`（→3002）也不得把 `flushed` 抹掉；实测 feed 仍为 2003，只有 `apx_reset` 后才回到 0。

> 同一份二进制放到"有 ORT 1.22"的机器上应输出 `ort=1 ... backend=0`；只装 ORT 1.21 的机器输出 `ort=0`——这正是 §17.4 版本判据要的效果。

## 20. v0.2.0 修订记录（对照第三方评审逐条闭环）

本轮的两条前提：**(1) Route B —— 分帧档位与 VAD 后端强绑定；(2) 块切分与 VAD 帧解耦。**

### 20.1 评审项与处置

| 评审项 | 处置 | 落点 / 证据 |
| --- | --- | --- |
| P0-2 100 ms 档位输出 128 ms 块 | 改为按样本精确切块，`block_acc` 只在取满 `bs` 时切出，余量留在缓冲；`begin = acc_end - 剩余` 保证时间戳连续 | `block_length_is_exact_for_declared_frame_ms`；`flush_residual_excludes_padding` |
| P0-3.1 flush 零填充进入输出 | `handle_frame` 增加 `valid_len`，补零只服务 VAD 推理，聚合只用 `frame[..valid_len]` | 同上（残块长度 704 样本可精确断言） |
| P0-3.2 flush 不排空门控缓冲 | flush 第 4 步 drain `gate_buf`，块全部在 `FLUSH_COMPLETED` 之前交付 | `flush_drains_gate_buffer` |
| P0-3.3 gated 残块丢进 `hist` | `route_block` 增加 `bypass_gate`，flush 的残块强制交付，不进历史环 | 同上 |
| P0-3.4 SpeechEnd 起点错误 | flush 内 `SpeechEnd` 改用 `seg.begin()`（段起点），不再用最近块起点 | 代码路径统一 |
| P0-4 pre-roll 绕过门控 | pre-roll 历史环改为走 `route_block`，`gate=0` 时进缓冲而非直发 | `gated_pre_roll_respects_gate` |
| pre-roll 容量向下取整 | `hist_cap_blocks = ceil(pre_roll_ms×16 / bs)`，192 ms 不再退化成 128 ms | 构造期计算 |
| P1 `reset` 不清 `gate_open` | reset 一并复位 `gate_open` / `gate_allowance_samples` / `gate_open_at` | `reset_clears_position_and_counters`（reset 后立即热更应成功） |
| P1 `FRAME_TIER_CHANGED` / `BACKEND_FALLBACK` 从不发 | `apply_backend` 在档位/后端变化时各发一条；降级在**任务边界**（`flush_tail` 收尾 / `reset`）执行，`feed` 只累积判定，不再静默 | `auto_degrades_instead_of_failing_when_adapter_missing` |
| P1 `struct_size > sizeof` 与头文件冲突 | 统一为"接受并只写前缀、返回 `OK`"，头文件同步改口径；中间尺寸按字节前缀写需宿主按 `struct_size` 判断可见字段 | `oversized_struct_size_is_accepted` + C 冒烟 |
| P1 `gated` / `latency_samples` 硬编码 0 且语义错位 | 迁到句柄级 `ApxEffective`（新增结构，`apx_get_effective` 改签名）；`ApxBuildInfo` 改为 `silero_adapter_ready` / `webrtc_adapter_ready` | C 冒烟 `effective frame_ms=128 backend=2 … latency=5` |
| P1 配置 cast 越界 / 小数截断 | 新增 `take_u8` 先范围后转换；`take_u32` 拒绝小数；`audio_frame_ms` 拒绝 `128.5` | `numeric_fields_are_range_checked_before_cast` |
| P1 `webrtc_sensitivity` 文案错误 | 改为 1–3；`log_level` 真正存入 `Config` | `config` 单测 |
| P1 `apx_configure` 无状态检查 | 非 Idle 返回 `2003`，不允许静默丢弃在途音频 | `configure_rejected_when_not_idle` |
| P1 `apply_backend` 恒切 Energy | 降级链 `Silero → WebRTC（已接线时）→ Energy`，按目标切换并清空缓冲/重预热 pre-roll | 代码路径 |
| P2 热路径分配 / p95 每帧排序 | 本轮未做（不阻塞契约正确性），列入 §19.6 | — |

### 20.2 本轮新增的显式决策

| 决策 | 内容 | 理由 |
| --- | --- | --- |
| Route B | `silero_v6` ↔ 128 ms，`webrtc` ↔ 100 ms，交叉组合 `2002` | 宿主只需按"后端 = 档位 = ASR 版本"三元组配置，避免两套时间假设在同一会话里切换 |
| 关闭 160 ms | 配置层拒绝 | 与两套 VAD 都配不出稳定组合，且实测首字更慢、下游无对应版本 |
| 16 kHz 直通 | `in_sample_rate=16000` 时不进滤波器：零延迟、零额外样本 | 避免"本来不需要重采样却引入群延迟"，也让残块长度可精确断言 |
| `ApxEffective` | 门控 / 延迟 / 后端 / 档位改为句柄级查询 | `ApxBuildInfo` 无句柄，回答不了"这个 handle 现在是什么状态" |

### 20.3 仍未闭环（v0.2.0 不含）

- Silero / WebRTC 推理适配层（显式指定仍返回 `2005`，`auto` 落 Energy 并发 `BACKEND_FALLBACK`）；
- 模型内嵌与 SHA256 校验（`model_source="none"`，`2008` 路径未跑通）；
- 门控 A/B 计费对账、低端 ARM 的 3 ms 预算标定；
- P2 的热路径去分配与 p95 直方图。

### 20.4 v0.2.1（第二轮复审闭环：三条 P1 + 七条 P2）

| 复审项 | 处置 | 证据 |
| --- | --- | --- |
| P1 `auto` + 显式档位绕过 Route B | 显式档位改为 `auto` 的**筛选条件**，选中后端必须与之配对；无候选返回 `2002`（`auto+100` 当前无 WebRTC 即被拒） | `route_b_rejects_backend_tier_mismatch` |
| P1 降级在 `feed` 开头生效（与 §4.1 冲突、会中途清缓冲） | 切换动作只挂在两个任务边界：`flush_tail` 收尾与 `reset_with`；`feed` 只累积判定 | `degradation_waits_for_task_boundary` |
| P1 `apply_backend` 恒构造 `EnergyVad`、`take_degrade` 恒返 Energy | 新增 `degrade_target()` 与 `make_vad()`：目标按后端解析，未接线则显式落 Energy（`unreachable!` 保证接线时必须补分支）；`take_degrade` 返回真实目标；目标与当前相同时不计数不发事件 | `degrade_target_matches_reported_backend` |
| P1 头文件/设计残留 160 | 头文件 `frame_ms` 注释改 100/128；设计 §10、§14、§19 同步 | `grep 160` 仅剩刻意说明 |
| P2 `hist_cap` 向上取整过冲 | 文档写明"按块向上取整，192 ms 在 128 ms 档实占 256 ms"，属可接受的多发少量静音 | 本节 |
| P2 `record_infer` clone+sort、RMS 两次 | 未改（P2），已记入待办；当前 3 ms 预算下实测影响 < 0.1 ms | §19.6 |
| P2 `apply_backend` 清空缓冲 | 与降级改到任务边界配套：只在 flush/reset 发生，此时缓冲本应为空，不再丢音频 | 同上 |
| P2 `log_level` 无实际日志、`probe-runtime` feature 未用 | README 标注为"预留" | README |
| P2 无 `rust-version`、用了 1.87/1.88 API | 加 `rust-version = "1.85"`，`is_multiple_of` → `%`、`as_chunks` → `chunks_exact`，与核心库 MSRV 对齐 | `cargo clippy` 无 `incompatible_msrv` |
| P2 C 冒烟需 `-lm` | README 示例补 `-lm` 并说明 `.so` 已自带 `libm` 依赖 | README |
| P2 `model_source="none"` 无注释 | 头文件注明 `"none"` 是合法取值 | 头文件 |

### 20.5 v0.2.1 文档/契约补丁（第三轮复审）

本轮不改行为，只把"容易被误读的地方"写死。

| 复审项 | 处置 | 落点 |
| --- | --- | --- |
| P1 当前构建 100 ms 实际不可用 | README 增"当前可用组合"表：仅 `auto + 128`；100 需 WebRTC 接线；头文件 `frame_ms` 注释补注 | README / 头文件 |
| P1 `FLUSH_COMPLETED` 后再发降级事件是否来不及 | **不改顺序，改为把顺序写成契约**（§9.10）：`FLUSH_COMPLETED` 描述刚交付的音频，降级描述下一任务；宿主不得在该回调里固化下一任务配置，以最后一条事件为准 | §9.10 + 测试断言 `b > f` |
| P2 `audio_frame_ms` 错误文案仍写 160 | 改为 `100/128（160 已在 Route B 关闭）` | `src/config.rs` |
| P2 `hist_cap` 向上取整未写明 | §6.3 写清"按块向上取整，192 ms 在 128 ms 档实占 256 ms，多出的是真实音频" | §6.3 |
| P2 `record_infer` / RMS 重复计算 | 继续保留（热路径性能，非契约），§19.6 待办 | §19.6 |
| P2 `log_level` / `probe-runtime` / `-lm` / `none` 注释 | 上一轮已处理，本轮复核无遗漏 | README / 头文件 |

**未采纳的建议**：新增显式 `energy` 后端，或让 `auto + 100 ms` 在无 WebRTC 时落 Energy。理由：这两条都会把"后端决定档位"重新变回"档位可以脱离后端存在"，正是 Route B 要消除的歧义。宁可在配置层拒绝并让宿主读 `webrtc_adapter_ready` 置灰，也不要在运行时悄悄给一个 100 ms 选项却不满足 100 ms 的语义。

### 20.6 第四轮复审：两条建议落地，两条留到 v2

| 建议 | 处置 | 说明 |
| --- | --- | --- |
| §9.10 的约定应写进 C 头文件 | 已写入 `APX_EVT_FLUSH_COMPLETED` 注释（交付完成 ≠ 回调结束；以降级事件最后一条为准；不得在该回调内固化下一任务配置） | 宿主开发者不一定读 design.md，头文件是必读入口 |
| `audio_frame_ms` 解析上界仍允许 160 | 解析层上界由 `<= 160.0` 收到 `<= 128.0` | 160 原先要在 validate 才被拒；现在解析阶段就拒，错误更早、文案一致 |
| 可选：`apx_get_supported_frame_ms()` 能力查询 | 不做 | 现有 `silero_adapter_ready` / `webrtc_adapter_ready` + 一份 README 约定已够；新增导出符号会打穿 14 符号的发布契约，收益不抵成本 |
| 可选（v2）：`TASK_BATCH_COMPLETE` 事件 | 不做 | 属 ABI 增量，v0.2.x 不动布局；若集成期确实出现"宿主提前收尾"实据，再在 v2 里随 ABI 变更一并加 |

### 20.7 迭代版（第三方 v1.5 文档 / 0.2.1-src-2026-12-04）

| 项 | 处置 |
| --- | --- |
| Silero V6 真正接线 | 模型内嵌（2,204,103 B，SHA256 `f6f4407b…09b31` 实测一致）、512 hop + 64 context = 576 输入语义、RNN state 回拷 |
| WebRTC 接线 | libfvad 六符号 dlopen、320 样本 / 20 ms、mode 1–3、`Drop` 释放 |
| 打包 | `build.rs` 加 `-Wl,-rpath,$ORIGIN`，`dist.sh` 随包带 `libfvad.so`；实测同目录放置 + 清空环境变量仍可加载 |
| 缺陷 ① | `ready` 为编译期常量，无依赖却报 1 → §20.8 修正 |
| 缺陷 ② | 模型来源/SHA 为编译期常量，外部模型仍报 embedded → §20.8 修正 |
| 缺陷 ③ | `is_speech` 把推理错误吞成 `false`，`consecutive_errors` 成死计数器 → §20.8 修正 |
| 缺陷 ④ | 构造期 `auto` 降档只发 `BACKEND_FALLBACK` 不发 `FRAME_TIER_CHANGED` → §20.8 修正 |
| 缺陷 ⑤ | `apx_update_config` 全量重建句柄（重载 2 MB 模型） → §20.8 轻路径 |

### 20.8 v0.2.2 修复记录（本轮闭环）

| 缺陷 | 落点 | 证据 |
| --- | --- | --- |
| ① `ready` 语义撒谎 | `src/abi.rs`：`silero_ready = feature && ort`、`webrtc_ready = webrtc_available` | 本机 `ort=0 fvad=1` 冒烟输出 `silero_ready=0 webrtc_ready=1`；集成测试 `build_info_capabilities_are_consistent_with_dependencies` |
| ② 模型元信息来自编译期常量 | `src/vad/silero.rs` 新增 `LOADED_META`/`loaded_meta()`；`src/abi.rs` 改 `model_meta_pointers()`，未加载返回 `none` + 空串 | 同上测试；头文件取值同步为 `embedded`/`external`/`none` |
| ③ VAD 错误被吞 | `Vad::is_speech -> Result<bool, VadError>`（energy/silero/webrtc 全部改造）；`pipeline` 计 `vad_error_count` 并在连续 3 次、任务边界降级 | `cargo clippy -D warnings` 干净；单元测试 `.unwrap()` 覆盖三后端 |
| ④ 构造期改档不发档位事件 | `Pipeline::pending_tier` + `emit_pending_fallback()` 先 `FRAME_TIER_CHANGED` 再 `BACKEND_FALLBACK` | `degradation_waits_for_task_boundary`、`degrade_target_matches_reported_backend` |
| ⑤ 热更新重建句柄 | `Config::same_vad_setup()` + `Pipeline::apply_runtime_config()`，`apx_update_config` 走轻路径 | 集成测试 `light_config_fields_do_not_force_vad_rebuild` |
| ⑥（本轮新发现）`auto` 档位静默漂移 | `decide_backend`：`auto` 视 128 为默认档位，Silero 不可用退 Energy(128)，不再"WebRTC 可用就切 100" | C 冒烟在含 `libfvad.so` 的目录下仍输出 `frame_ms=128 backend=2`；此前的上传版会输出 100/1 |
| ⑦ `hist_cap` 语义误述 | 文档写清"按块向上取整，多出的是更早的真实音频，不是静音填充" | §6.3 |
| ⑧ 无显式"连续 N 块静音"参数 | **2.0.4 实测确认重复后关闭**：`silence_hold_ms` 与 `speech_pad_ms` 是同一个旋钮（门控模式下 pad 越大、尾随静音上传越多；直通模式下不截断），不新增字段；配置层对该键返回 2002 并点名 `speech_pad_ms` | §15 第 5 项 / §20.11 |

本轮测试：`cargo test --offline` 29 单元 + 23 集成全绿，`cargo clippy --all-targets -D warnings` 0 告警，`nm -D` 恰 14 个 `apx_*`，C 冒烟 `SMOKE OK`。

### 20.9 v2.0.0 评审修复（第五轮第三方复核）

| 评审项 | 定级 | 事实核查 | 处置 |
| --- | --- | --- | --- |
| `--no-default-features` 编译失败 | P1 | 成立：`#[cfg(feature="silero")]` 加在 `model_meta_pointers()` 外层，`apx_get_build_info` 无条件调用 → `E0425` | 去掉外层 `#[cfg]`，feature 分支放函数体内；两种构建都跑 test + clippy |
| `silero_model_sha256` 非合法 C 字符串 | P1 | 成立：返回 `String::as_ptr()`，64 字节十六进制无 `\0`，靠分配器运气 | `LOADED_META` 改存 `&'static CStr`（`CString` leak，终身有效），并加单测断言 `to_str().len() == 64` |
| `silero_adapter_ready` 绿灯但不可用 | P2 | 成立：只查 `OrtGetApiBase` 存在，ORT 1.21 也报可用 | 探针改调 `GetApi(22)`，非空才算 `onnxruntime_available`；`reserved[0]` 回报已满足的 API 版本 |
| `LOADED_META` 只记第一次 | P2 | 成立：`OnceLock::set` 失败被忽略，换模型后仍报旧 source/SHA | 改 `Mutex<Option<..>>` 可覆盖；单测 `meta_is_nul_terminated_and_overwrites` |
| §19 仍写"基线 v1.4"、Silero/WebRTC 未接线 | 文档 | 成立 | §19 整体重写为 v2.0.0 实况 |
| §19.5 声称无 feature 构建可用 | 文档 | 与当时代码不符（正是上面 P1） | 修复后该声明才成立，并补 clippy 两种组合 |
| §17.3 路径 `assets/silero_vad_v6.onnx` / `"file"` | 文档 | 成立 | 改为 `models/silero_vad.onnx` / `"external"` |
| §4.1 降级链与 §6.3 冲突 | 文档 | 成立（构造期与运行期混写） | §4.1 拆成两条路径；§6.3 注明降级链只用于运行期 |

测试计数：由 28 + 21 变为 **29 + 21**（新增元信息字符串用例）。

### 20.10 v2.0.3 修复记录（复核后收敛）

| 缺陷 | 定级 | 事实 | 处置 |
| --- | --- | --- | --- |
| ① 运行期切档后门控/预卷容量不重算 | P1 | 成立：`gate_cap_blocks`/`hist_cap_blocks` 只在 `Pipeline::new` 计算一次；`apply_backend()` 改 `frame_ms` 后不重算，Silero→WebRTC 降级后 23 块 × 100 ms = 2300 ms，3 s 积压提前 `GATE_OVERFLOW` | 新增 `recompute_capacities()`，在 `apply_backend()` 与 `apply_runtime_config()` 后调用；新增内部单测 `backend_switch_recomputes_gate_and_hist_capacity`（128→100→128 双向）与 `light_path_reconfig_recomputes_capacity` |
| ② 配置重建静默清零统计、时间轴回退 | P1 | 成立：`apx_configure`/`apx_update_config` 全量重建新建 `Pipeline`，`Stats::default()` 且 `out_pos=0`，与头文件"`begin_sample` 为全局输出域索引""统计自 reset 起累计"不符 | `Pipeline::adopt_state(out_pos, stats)`；两处重建收敛到 `rebuild_keeping_state()`，继承 `flushed` + 时间轴 + 统计；回调因只替换 `hd.pipe` 本已保留，现写入契约 |
| ③ 契约未写明"重建 ≠ reset" | 文档 | 成立 | §3.3 显式列出继承集合（`flushed`/`out_pos`/`ApxStats`）与唯一清零途径 `apx_reset()`；测试方案新增 V-08 |
| ④ 契约未写明 `pump_gate` 释放时机 | 文档 | 成立 | §3.2 写明补发只发生在 `apx_feed_pcm` 与 `apx_set_emit_gate` 两个入口；开门后不喂帧不会自动排空 |
| ⑤ S-08 "3 s 积压"本身踩边界 | 文档 | 成立：默认 23 块 = 2944 ms，不是整 3 s | S-08 改为按块数构造（23 块不丢，第 24 块恰好 1 次 `GATE_OVERFLOW`） |
| ⑥ §5.2 三条观测性判据与 §5.3 "不可执行"自相矛盾，且引用不存在的 P-05/P-06 | 文档 | 成立 | §5.2 三行显式标"当前不可判定"；§5.3 删去悬空编号，改为指向三条判据 |
| ⑦ B-05 缺 burst 上界 | 文档 | 成立 | 补：启动缓冲上限 = `queue_capacity`（128 ms→156 帧≈20 s，100 ms→200 帧≈20 s） |

本轮测试：`cargo test` **31 单元 + 24 集成**全绿；`--no-default-features` **30 + 24** 全绿；core `cargo test` 49 通过 + 1 ignored；`nm -D` 仍为 14 个 `apx_*`；SONAME 仍为 `libaudio_preprocessor.so.1`；C 冒烟 `SMOKE OK`（`version=2.0.3`、`event=72 stats=96 build=64 effective=32`）。

### 20.11 v2.0.4 处置（`silence_hold_ms` 收口 + `ApxStats` 契约更正）

| 项 | 定级 | 事实 | 处置 |
| --- | --- | --- | --- |
| ① `silence_hold_ms` 与 `speech_pad_ms` 是否重复 | 契约 | **确认为同一旋钮**（API 实测）：配置写 `silence_hold_ms` → 2002；直通模式（`vad_gate_audio=false`，默认）下 pad 96 与 300 都交付全部 45056 样本，SDK 不按 VAD 截断；门控模式下 pad 96/300/1000 交付 20480 / 24576 / 34816 样本（10/12/17 块），`SPEECH_END.end` 恒为 20480（语音末帧） | 不新增字段；`config.rs` 对该键返回 `2002` 且错误信息点名 `speech_pad_ms`；随包 `examples/silence_hold_probe.c` 可复跑 |
| ② `ApxStats.struct_size` 契约写错 | 文档/契约 | 头文件写"恒为 `sizeof(ApxStats)`"，实际 `apx_get_stats` 要求调用方**先写入**（`< 4` 直接返回 `2011`）；宿主 `memset(0)` 后直接调用会拿不到数据 | 头文件注释改为 in/out 双语义并点名 2011；与 `ApxEffective` 写法对齐 |

本轮测试：`cargo test` **31 单元 + 25 集成**全绿；`--no-default-features` **30 + 25** 全绿；C 冒烟与 `silence_hold_probe.c` 输出见上表数值；`nm -D` 仍 14 个 `apx_*`；SONAME 仍 `libaudio_preprocessor.so.1`；ABI 未变（`ApxEvent 72 B` / `ApxStats 96 B` / `ApxBuildInfo 64 B` / `ApxEffective 32 B`）。
