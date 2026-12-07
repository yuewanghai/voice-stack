# voice-stack 4.0 架构设计（提案）

- 文档版本：v0.1（提案，待拍板）
- 日期：2026-12-05
- 关系：本文是 4.0 的设计基线；落地后由《voice-stack-4.0 设计规范》承接实现细节，《测试方案》《验收报告》按同一套口径重出
- 前提：3.0.6 已冻结的行为契约（任务边界、三条上界、close 归类、续跑口径）全部继承，本文只改**接口形态**与**宿主协作模型**，不改协议行为

## 0. 一页结论

| 议题 | 结论 | 依据 |
|---|---|---|
| 拓扑 | 默认同进程两线程；总线抽象同时支持跨进程 | 同进程省掉 IPC 与序列化抖动；跨进程只换后端，不改 schema |
| 参数 | 信封化 JSON：一次调用一个对象，回执一个对象，事件一条一个对象 | 现有 `configure`/`context` 已是 JSON，只差事件与 stats |
| 音频 | 保持二进制指针，`feed_pcm` 单入口 | 一帧 128 ms = 4096 B，base64 后 +33%，且精确帧长契约会退化成"解出多少算多少" |
| 缓冲 | ring 归采集层，定容 400 ms，只存按键前音频 | RT 回调不能分配；双 pre-roll 会算错 `begin_ms` 与续跑帧数 |
| 保活 | 三层各归各：设备 / 传输 / 会话租约；取消 UI↔ASR 乒乓 | 同进程线程死不掉，跨进程有 EOF（内核保证），心跳只是替替代品 |
| 会话保护 | 租约 TTL 2 s、续 1 s，到期走 `FINISHING` 而非 `FAILED` | 中止会丢半句话；收尾能保留已识别文本并清干净状态 |
| ABI | 21 符号 → 7；`struct_size` 两套移位机制退场 | stats/info 改 JSON 后，字段版本化交给 schema |
| 待定 | 拓扑终选、采集常开与否、租约参数 | 见 §11 |

## 1. 目标与非目标

**目标**

1. 对外只有一种交互形态：JSON 信封进、回执/事件出；音频走独立二进制入口。
2. ABI 面从 21 个符号收敛到 7 个，宿主侧封装成本随之下移。
3. 全链路可回放：一个会话就是一条信封序列 + 一条音频流，CI 可以字节级复现。
4. 输入法主链不退化：首字 p50 不差于 3.0.6 的 397 ms，同进程路径增量 ≤10 ms。

**非目标**

- 不做离线批处理形态（`finish` 后一次返回整段文本）——那是另一个产品，会和流式语义互相污染。
- 不做多会话共用句柄——一个 handle 一个会话，多路并发用多个 handle（实测 key 支持 8 路）。
- 不做设备管理 API（枚举、选择、热插拔回调）——归采集层，不进内核。
- 不把音频塞进 JSON——见 §4.4。

## 2. 拓扑

三种拓扑在保活语义上完全不同，先列清楚再选：

| 拓扑 | UI 死亡如何被感知 | 需要租约吗 | 代价 |
|---|---|---|---|
| A. 同进程两线程 | 线程死不掉；进程死了两者一起死 | 需要，但防的是"UI 线程卡死" | 零 IPC；崩溃一起崩 |
| B. 跨进程 + socket | **socket EOF，内核保证**，SIGKILL 也即时触发 | 作为 EOF 的兜底 | 一跳 IPC；多一个进程要管 |
| C. 跨进程但 UI 后连常驻 ASR | 没有任何信号可用 | 必须，且租约是唯一手段 | 需要 attach 协议与多客户端仲裁 |

**我的默认选择是 A**，同时要求 §3 的总线抽象从第一天就能替换成 B/C 的后端。理由是 A 的延迟与复杂度最优，而 B/C 需要的机制（EOF、租约）在 A 里也不多余——租约在 A 里防的是 UI 线程卡死，这是真实存在的失败模式（长同步操作、死锁、X server grab）。

**为什么要早做总线抽象**：如果先写 Qt 信号、以后再抽，必然出现"同进程能跑、拆进程就崩"的两套代码。规则只有一条——**内核与采集层不得引用 Qt**，Qt 只允许出现在总线适配器的进程内后端里。

## 3. 分层与线程

<img src="diagrams/stack40-threads.svg" alt="4.0 分层与线程边界">

五个线程域，职责与约束：

| 线程 | 优先级 | 允许做什么 | 禁止做什么 |
|---|---|---|---|
| Qt UI 线程 | 普通 | 发信封、渲染候选、上屏 | 阻塞等待 ASR、直接调 `feed_pcm` |
| PipeWire RT 回调 | 实时 | 只 `memcpy` 进 ring | 分配、加锁、重采样、emit 信号、日志 |
| drain worker | 普通 | 排空 ring、调 `feed_pcm` | 持有 UI 锁 |
| tokio 网络线程 | 普通 | WS 读写、事件产生 | 直接操作 UI 对象 |
| 总线 sink | 普通（可并入 UI 线程） | 事件转 JSON、投递 | 阻塞生产侧 |

**三条硬约束**（违反任意一条都会在实时线程上出问题）

1. RT 回调只准入 ring：分配、锁、信号、重采样全部下放到 worker。`feed_pcm` 内部会拿 pipeline 的 `Mutex`，因此**只能在 worker 线程调用**。
2. 事件载荷的 `text` 指针只在回调期内有效，必须拷贝成 owned 值（`QString` / `QByteArray` / `std::string`）再上总线。这是本设计最容易发生的悬垂指针。
3. 内核不引用 Qt。CI 用进程内总线驱动，不需要图形环境。

## 4. 音频路径

### 4.1 ring 的归属与尺寸

ring 由**采集层**拥有，位于前端进程，不在内核、也不在 PipeWire 里。

| 参数 | 值 | 理由 |
|---|---|---|
| quantum | `PW_KEY_NODE_LATENCY = "256/48000"` ≈ 5.33 ms | 188 次/秒回调；再小只增加调度压力 |
| ring 容量 | 400 ms（定容，启动时一次分配） | 大于 pre-roll，抖动时也能取满 |
| pre-roll | 320 ms（可配 200–400） | 沿用冻结的 200–300 ms 并留余量 |
| 排空后 | 直通，不再经过 ring | 减少一跳，避免重复计数 |

**两个 buffer 不要混**

| 缓冲 | 谁分配 | 容量 | 失败模式 |
|---|---|---|---|
| PipeWire 协商缓冲（quantum） | `pw_stream` 协商、客户端映射 | 5–20 ms | 不在 quantum 内取走就 xrun，它不会替你存 512 ms |
| 采集层 ring | 前端进程 | 400 ms | 满则覆盖最旧（pre-roll 语义允许） |
| 内核启动缓冲 | `libqwen_asr` | 2 个任务时长 | `Starting` 期接住音频，容量不足会拒帧 |

### 4.2 双 pre-roll 陷阱

内核在 `Starting` 期有启动缓冲。如果前端 ring 也持续往内核喂，就会变成**两份 pre-roll 叠加**：`begin_ms` 基准偏移，续跑重放的帧数也算错。

规则：**`IDLE` 期 ring 只写不读、不喂内核**（喂了会 `1003`）；`start` 时一次性排空最后 320 ms 进内核，此后转直通。排空发生在 `STARTING` 期，正好落进启动缓冲，不浪费。

### 4.3 排空时序

```
按键 ──▶ start 信封 ──▶ 内核 建链（280–380 ms，STARTING）
                              │
采集层：读 ring 末尾 320 ms ──▶ feed_pcm（原生采样率，内核内部 soxr + 聚合）
     此后：ring 直通 ──▶ feed_pcm（每个 quantum 一块）
```

`feed_pcm` 只校验 `rate ∈ [8000,192000]`、`channels ∈ [1,8]`，**对 `len` 无整帧要求**，因此 quantum 的任意 n_frames 可以直接输入，前端不需要额外的聚合层。

### 4.4 为什么音频不进 JSON

- 128 ms 一帧 4096 B，base64 后 5464 B（+33%），1× 实时约 43 KB/s 的字符串反复分配；
- CPU 不是理由：解析 + 解码合计几十微秒，相对 128 ms 预算可忽略。真正的理由有两条：**（a）精确帧长契约失效**——base64 被截断会解出长度不足的缓冲，校验从"必须 4096 B"退化成"解出多少算多少"；**（b）热路径上的 memcpy 与编码落在设备回调邻域，收益为零**。
- 若未来确有"跨语言、无 FFI"的接入需求，让音频走**前端进程的 stdin（原始 s16le、按固定帧长隐式分帧）**，不要塞进 JSON。

### 4.5 常开采集的代价（待拍板）

要 pre-roll 就必须常开采集，PipeWire 不独占麦克风**不等于**"按键时才可能有历史"。三个选项：

- (a) 常开采集，靠静音阈值丢数据 —— 麦克风指示常亮；
- (b) 按键时 `pw_stream_set_active(true)` —— 放弃 pre-roll，换取"亮灯才在录"；
- (c) 常开连接但节点 inactive —— PipeWire 不下发 buffer，同样没有 pre-roll。

已冻结基线选的是 (a)。4.0 应该在文档里把这条**写成显式取舍**，而不是由默认值决定。

## 5. 消息协议

### 5.1 信封

```json
// 输入
{"v":1,"id":17,"op":"start","cfg":{"audio_frame_ms":128},"ctx":[{"role":"system","content":"..."}]}
// 回执（同步，≤1 KB）
{"v":1,"id":17,"op":"start","ok":true,"code":0,"task":"t7","state":"starting","lease_ms":2000,"renew_ms":1000}
// 事件（异步，一条一个对象）
{"v":1,"ev":"partial","task":"t7","sid":1,"seq":7,"text":"今天","begin_ms":0,"end_ms":1280}
// 失败回执
{"v":1,"id":17,"op":"configure","ok":false,"code":1002,"field":"audio_frame_ms","got":120,"expect":"100|128|160|192"}
```

### 5.2 op 表

| op | 必填 | 语义 | 幂等 |
|---|---|---|---|
| `configure` | `cfg` | 增量合并到当前配置；`reset:true` 回默认 | 是 |
| `start` | `cfg?` `ctx?` | 建任务；`cfg` 同样是增量合并 | 否（见 §5.5） |
| `stop` | `task?` | `flush_and_finish`，走收尾 | 是 |
| `cancel` | `task?` | 放弃本任务，丢弃已收文本 | 否 |
| `lease` | `task` | 续约，回 `remain_ms` | 是 |
| `stats` | — | 统计快照（替代 `QwenAsrStats` 结构体） | 是 |
| `info` | — | 输入管线信息（替代 `QwenAsrInputInfo`） | 是 |
| `reset` | — | 强制回 `IDLE`（非 `IDLE` 时返 1003） | 是 |

### 5.3 事件表

| ev | 载荷 | 说明 |
|---|---|---|
| `started` | `task,hs_ms` | 服务端 `TaskStarted` |
| `partial` | `task,sid,seq,text,begin_ms,end_ms` | **累计全文**，可丢 |
| `sentence_final` | 同上 + `final:true` | 不可丢 |
| `finished` | `task,cause,audio_ms,eul_ms` | `cause` ∈ `user_stop / lease_expired` |
| `failed` | `task,code,msg,cause` | 不可丢 |
| `lost` / `reconnected` | `task,code,attempt` | 连接态变化 |
| `overflow` | `dropped` | UI 拥塞丢弃的 partial 计数 |
| `capture_error` | `backend,msg` | 采集层上报（设备断开等） |

### 5.4 三条必须写死的规则

**规则一：`cfg` 增量合并，不做全量替换。**

若按全量替换，插件每句话都要重发十几个字段，漏一个就**静默回默认**且不报错——这是最难查的一类回归。要回默认必须显式 `reset:true`。

**规则二：回执与事件分离。**

回执只表达"命令是否被接受"（1002/1003/1004/1006），任务结果一律走事件。二者混在一个对象里，会把"已受理"读成"已完成"。

**规则三：错误定位到字段。**

1002 必须带 `field / got / expect`，否则用户只能逐字段二分。

另加两条：**未知字段忽略并 warn 一次**（前向兼容 + 拼写错误可见）；**`v` 必填**，高于库支持的版本返 1002 并回 `{"expect":"1"}`。

### 5.5 回执丢失怎么办

`id` 单调递增，回执原样带回，UI 用它配对。超时未收到回执时：

- 幂等 op（`configure` / `stop` / `lease` / `stats` / `info`）→ 直接重发；
- 非幂等 op（`start` / `cancel` / `reset`）→ 重发，若收到 `1003` 且回执带 `"state":"streaming"` 与 `task` 字段，则视为**上一次已生效**，直接对账继续，不要新建第二个任务。

这条是异步化之后必须补的：同步 FFI 时代 `start_task` 的返回值就是真相，信封化之后"没有回执"和"回执丢了"必须可区分。

### 5.6 冻结参数

| 项 | 值 |
|---|---|
| 回执上界 | 1 KB（超过视为 ABI 违约） |
| 单条事件上界 | 2 KB（`text` 截断到 1 KB 并置 `"truncated":true`） |
| 编码 | UTF-8，无 BOM，行分隔 `\n`，不允许多行 JSON |
| 时间单位 | 整数毫秒；`sid` 从 1 起；`seq` 单调 |

## 6. 保活与租约

<img src="diagrams/stack40-sequence.svg" alt="正常路径与租约到期时序">

### 6.1 三层 liveness，各归各

| 层 | 谁负责 | 判据 | 触发后 |
|---|---|---|---|
| 设备 | 采集层 | PipeWire 节点状态 `error` / 断开 | 上报 `capture_error`，内核收尾 |
| 传输 | 内核 session | WS ping/pong + 半开检测（`idle` 2× = 6 s） | `failed(CONNECTION_LOST)` |
| 会话 | 内核 + UI | 租约 TTL 2 s、续 1 s | 走 `FINISHING` 收尾 |

**不要加第四层 UI↔ASR 乒乓**。它会把"UI 卡顿"和"WS 半开"搅在同一处，互相掩盖；同进程里它没有意义（线程不会在你调用它时半死），跨进程里 EOF 比它快且准。

### 6.2 为什么放弃"心跳 + 看门狗"

1. **方向反了**：监督建立在"已经死掉的组件持续发信号"之上。跨进程 UI 崩了，它没能力发心跳；而同进程崩了，进程一起走。
2. **判据太急**：一次丢拍就中止，会在一句话中间砍断。
3. **语义错了**：直接 kill 会丢掉已收到的 partial。正确做法是**收尾**，不是**中止**。

### 6.3 租约设计

| 项 | 值 | 说明 |
|---|---|---|
| 签发 | `start` 回执 | `lease_ms:2000`、`renew_ms:1000` |
| 续约 | `{"op":"lease","task":"t7"}` | 幂等，回 `remain_ms` |
| 生效期 | 仅 `STARTING` / `STREAMING` | `IDLE` 期不续约、无后台定时器 |
| 到期动作 | `flush_and_finish` → 等 `send_timeout` 3 s → 强制 close → `IDLE` | 复用既有三条上界，不新增计时器家族 |
| 到期结果 | 有文本就 `finished(cause=lease_expired)`；flush 失败才 `failed(LEASE_EXPIRED)` | 有则交付，无则明说失败 |

只有一个截止时间，**不做 strike 计数**（strike 只保留在 close 归类里那一处）。

检出时延对比：心跳 0.5 s × 3 拍 = 1.5 s；租约 TTL 2 s + 收尾 ≤3 s。同一数量级，但租约的失败语义是"保文本"，心跳是"砍文本"。

## 7. 会话状态机

<img src="diagrams/stack40-session.svg" alt="4.0 会话状态机">

### 7.1 五个状态

| 状态 | 含义 | 允许的 op |
|---|---|---|
| `IDLE` | 未建任务；ring 在写但不出门 | `configure` `start` `stats` `info` |
| `STARTING` | 建链 + `run-task`；音频入启动缓冲 | `stop` `cancel` `lease` `reset` |
| `STREAMING` | 正常上行、收 partial；租约生效 | `stop` `cancel` `lease` |
| `FINISHING` | `flush_and_finish` + 尾帧窗口 ≤3 s | —— |
| `FAILED` | 已判死 / 已放弃，等 `reset` 或下次 `start` | `reset` `stats` |

### 7.2 迁移表

| 从 | 触发 | 守卫 | 到 | 动作 / 事件 |
|---|---|---|---|---|
| IDLE | `start` | 配置有效 | STARTING | 建链 + `run-task`；回执带 lease |
| IDLE | `start` | 配置无效 | IDLE | 回执 1002 + `field` |
| STARTING | `TaskStarted` | — | STREAMING | `ev:started`（带 `hs_ms`） |
| STARTING | 鉴权失败 / close 致命 | — | FAILED | `failed(1006 / CLOSE_xxxx)` |
| STARTING | 启动缓冲期内断链 | 重试 ≤3 | STARTING | 退避重连，`ev:lost` |
| STARTING | 启动缓冲用尽仍无 `TaskStarted` | `idle` 2× = 6 s | FAILED | `failed(NETWORK)` |
| STREAMING | `stop`（松手） | — | FINISHING | `flush_and_finish` |
| STREAMING | 租约到期（UI 静默） | TTL 2 s | FINISHING | `flush_and_finish`，`cause=lease_expired` |
| STREAMING | 半开 / `idle` 2× | — | FAILED | `failed(CONNECTION_LOST)` |
| STREAMING | close 1008/1009/1011/4xxx | **一次** | FAILED | 不重连、不续跑 |
| STREAMING | 上行阻塞超 `send_timeout` 3 s | — | FAILED | `failed(NETWORK)` |
| STREAMING | 重连 3 次仍失败 | — | FAILED | `failed(reconnect_exhausted)` |
| FINISHING | `TaskFinished` | — | IDLE | `ev:finished`，UI 上屏提交 |
| FINISHING | `tail_deadline` 到期 | ≤3 s | FAILED | `failed(C_TIMEOUT)` |
| FAILED | `reset` / 下次 `start` | — | IDLE | 清空 SID 序列与积压计数 |

### 7.3 失败终止口径

- **单任务级**：`reconnect_max_attempts = 3`；同一个 task 尝试 3 次仍失败 → 终止，不再重试（这条与"3 次失败即终止"的既有口径一致）。
- **秒级判死**：`send_timeout` 3 s → `idle` 2× 6 s → `tail` ≤3 s，三条覆盖"上行卡死 / 下行静默 / 收尾无响应"。
- **一次即终止**：`1008 / 1009 / 1011 / 4000–4999`；同 `code|reason` 出现两次同样升级 fatal。

## 8. ABI 收敛：21 → 7

### 8.1 新符号表

| 符号 | 签名 | 说明 |
|---|---|---|
| `qwen_asr_create` | `(const char* cfg_json, char* err, size_t cap) -> handle` | 建句柄，等价于首个 `configure` |
| `qwen_asr_destroy` | `(handle)` | 释放 |
| `qwen_asr_dispatch` | `(handle, const char* in, char* out, size_t cap) -> int` | 信封入口；回执写 `out` |
| `qwen_asr_set_event_sink` | `(handle, cb, user_data) -> int` | 事件出口；`const char*` 仅回调期内有效 |
| `qwen_asr_feed_pcm` | `(handle, const void* data, size_t len, uint32_t rate, uint32_t ch) -> int` | 唯一音频入口（吸收原 `_ex`） |
| `qwen_asr_version` | `() -> const char*` | `"4.0.0"` |
| `qwen_asr_abi_version` | `() -> int` | `4` |

### 8.2 `struct_size` 退场

`QwenAsrStats`（152 B）与 `QwenAsrInputInfo`（32 B）的版本化前缀，存在的唯一理由是 C 没有可扩展结构体。`stats` / `info` 改成 JSON 后：

- 新增字段不需要再"占用原 reserved 字段"、不需要"字节数不变"的约束；
- 字段改名、类型调整由 schema 版本号管，不再受结构体布局限制；
- 3.0.5 那种"`pong_late_count` 占用原 `reserved[0]`、字节数不变"的写法可以彻底消失。

### 8.3 3.0.6 → 4.0 映射

| 3.0.6 | 4.0 |
|---|---|
| `session_new` / `session_free` | `create` / `destroy` |
| `session_configure` / `update_config` / `update_context` | `dispatch({"op":"configure"})`（`ctx` 合并进信封） |
| `session_start_task` | `dispatch({"op":"start"})` |
| `finish_task` / `flush_and_finish` | `dispatch({"op":"stop"})` |
| `cancel` / `reset` | `dispatch({"op":"cancel" / "reset"})` |
| `feed_pcm_frame` / `feed_pcm_ex` | `feed_pcm`（仅保留一个） |
| `set_callback` / `set_log_callback` | `set_event_sink`（日志并入事件 `ev:log`，或走独立 sink） |
| `get_stats` / `get_states` / `get_state_text` / `last_error` / `get_input_info` | `dispatch({"op":"stats"/"info"})`，状态与错误在回执字段里 |
| `version` / `abi_version` | 保留 |

## 9. 失败语义总表

| 故障 | 检出者 | 判据 | UI 现象 |
|---|---|---|---|
| UI 进程崩溃（跨进程） | 内核 | socket EOF | 无人接收；内核收尾回 `IDLE` |
| UI 线程死锁（同进程） | 内核 | 租约 TTL 2 s | `finished(cause=lease_expired)`，状态清空 |
| 采集设备断开 | 采集层 | 节点状态 `error` | `capture_error` → 收尾 |
| WS 半开 | session | `idle` 2× = 6 s | `failed(CONNECTION_LOST)` |
| 服务器 close 1008 | session | 一次归类 | `failed(CLOSE_1008)`，不重连 |
| 上行拥塞 | session | `send_timeout` 3 s | `failed(NETWORK)` |
| 收尾无响应 | session | `tail_deadline` ≤3 s | `failed(C_TIMEOUT)` |
| 命令通道满 | core | 1004 | 回执失败，UI 退让 1 ms 重试 |
| UI 渲染拥塞 | 总线 | 队列水位 | `overflow(dropped)`；partial 丢、final 不丢 |

## 10. 验收与回归

### 10.1 新增用例（协议级）

| 编号 | 用例 | 判据 |
|---|---|---|
| P-01 | `cfg` 增量合并 | 只发一个字段，其余保持上次值 |
| P-02 | 未知字段 | 忽略、warn 一次、不报错 |
| P-03 | `id` 配对 | 100 条并发信封，回执 `id` 一一对应 |
| P-04 | 回执丢失重发 | `start` 重发 → 1003 带 `state:streaming` + `task`，不建第二个任务 |
| P-05 | 租约到期 | `finished(cause=lease_expired)`，且 `audio_ms` 与已上行帧一致 |
| P-06 | 租约到期 + flush 超时 | `failed(LEASE_EXPIRED)`，`IDLE` 可立即再 `start` |
| P-07 | UI 拥塞 | 阻塞 sink 5 s：`overflow` 增长，`sentence_final` 一条不丢 |
| P-08 | UTF-8 完整 | 合成多字节文本，across 事件边界不出现半个字符 |
| P-09 | 跨进程 EOF | `kill -9` UI 进程 → 1 s 内内核收尾回 `IDLE` |
| P-10 | 采集后端一致 | pipewire / stdin 两个后端，同一语料的 partial 序列一致 |

### 10.2 全量回归

- 单测：现有 82 条按新 ABI 重写（`pure` 30 / `e2e` 6 / `transport` 9 / `keepalive` 13 / `task` 17 的结构保留）；
- 黑盒 9 项改为协议级黑盒（不再调结构体接口）；
- 真云：T1 15 项、T2 3 项、T2b 3 项、T3 3 轮、T4 1 h 全部重跑，数据进 `results/accept-4.0/`。

### 10.3 性能门槛

| 指标 | 门槛 | 3.0.6 实测 |
|---|---|---|
| 首字 p50（宿主口径） | ≤400 ms | 397 ms |
| 同进程路径增量 | ≤10 ms | — |
| `feed_pcm` p99 | ≤150 µs | ≤115 µs |
| 单帧 JSON 解析（按 `stats` 1 Hz 估算） | 不计入门槛 | — |

## 11. 待定项与风险

### 11.1 需要你拍板

| # | 事项 | 我的倾向 | 影响面 |
|---|---|---|---|
| 1 | 拓扑终选 A / B / C | **A（同进程两线程）** | 决定租约的必要性与 EOF 的用法 |
| 2 | 采集常开还是按键才开 | **常开（记入文档作为显式取舍）** | 决定 pre-roll 与隐私指示 |
| 3 | 租约参数 TTL 2 s / 续 1 s | 建议先按此实现，实测后调 | 决定断链后残留录音时长 |

### 11.2 风险

1. **双路径漂移**：Qt 信号与 socket 两套后端容易分叉。对策：所有路径必须穿过同一个 `Bus` 接口，CI 只用进程内后端，不引入 Qt 依赖。
2. **悬垂指针**：事件 `text` 生命周期陷阱。对策：`set_event_sink` 的文档与单测都要覆盖"回调返回后指针失效"。
3. **RT 线程被污染**：任何在回调里加一行 `log` 都能埋下 xrun。对策：ring 入队路径保持零分配，CI 加一条"回调内不得出现 `alloc`/`lock`"的静态检查（可用 clippy lint + 人工评审）。
4. **4.0 与 3.0.6 并行维护成本**：建议不提供兼容层（实际消费者只有自家插件），`.so.3` 仅作回滚包保留一个周期。
5. **JSON 文本膨胀**：`text` 累计全文在长句下会重复传输。20 字/秒的输入在 1 KB 截断上界内足够；若实测逼近上界，再考虑增量 + 序号重传，暂不预设。
6. **租约与 idle 的交互**：租约到期走 `FINISHING`，此时 `idle` 仍在计时。需明确：`FINISHING` 期 `idle` 不计，只由 `tail_deadline` 兜底，否则会出现两个计时器同时判死的竞态。这一条必须在实现时用单测钉住。

## 附录 A：图源码（mermaid）

**图 1　分层与线程**

```mermaid
flowchart TB
  subgraph UI["① UI 侧（Qt 线程）"]
    A1["按键 / 上屏"]
    A2["候选窗渲染"]
    A3["总线适配器<br/>进程内=排队信号｜跨进程=socket JSONL"]
  end
  B["② 消息总线 · JSON Lines"]
  subgraph ASR["③ ASR 侧"]
    C1["PipeWire RT 回调<br/>5.33 ms 量子 · 只 memcpy"]
    C2["ring 400 ms<br/>定容 · 无锁 SPSC"]
    C3["drain worker<br/>排空 320 ms 后直通"]
    C4["内核<br/>dispatch / feed_pcm"]
    C5["tokio / WS"]
    D1["事件桥<br/>回调期拷贝 → JSON"]
    D2["云端 ASR"]
  end
  A1 --> B
  A3 --> B
  B --> C4
  C1 --> C2 --> C3 --> C4 --> C5 --> D2
  D2 --> C5
  C4 --> D1 --> B --> A3
```

**图 2　会话状态机**

```mermaid
stateDiagram-v2
  [*] --> IDLE
  IDLE --> STARTING: start（配置有效）
  IDLE --> IDLE: start（1002 + field）
  STARTING --> STREAMING: TaskStarted
  STARTING --> STARTING: 断链且重试 ≤3
  STARTING --> FAILED: 鉴权失败 / close 致命
  STARTING --> FAILED: 启动缓冲用尽（idle 2×）
  STREAMING --> FINISHING: stop（松手）
  STREAMING --> FINISHING: 租约到期 TTL 2 s
  STREAMING --> FAILED: idle 2× / send_timeout / 重连用尽
  STREAMING --> FAILED: close 1008/1009/1011/4xxx（一次）
  FINISHING --> IDLE: TaskFinished
  FINISHING --> FAILED: tail_deadline ≤3 s
  FAILED --> IDLE: reset / 下次 start
```

**图 3　正常路径与租约到期**

```mermaid
sequenceDiagram
  participant U as UI 线程
  participant K as 内核
  participant S as 云端 ASR
  U->>K: ① start
  K-->>U: ② ack(lease=2000)
  K->>S: ③ run-task
  S-->>K: ④ TaskStarted
  K-->>U: ⑤ partial（累计全文）
  K-->>U: ⑥ partial ×n
  U->>K: ⑦ stop
  K->>S: ⑧ finish-task + 尾帧
  S-->>K: ⑨ TaskFinished
  K-->>U: ⑩ finished
  Note over U,K: 分支：UI 静默 → 租约到期
  K->>K: lease 到期（TTL 2 s）
  K->>S: ⑪ flush_and_finish
  S-->>K: ⑫ TaskFinished / 超时
  K-->>U: ⑬ finished(cause=lease_expired)
```

## 附录 B：信封 JSON Schema 草案

```json
{
  "$schema": "https://json-schema.org/draft/2020-12/schema",
  "title": "voice-stack 4.0 envelope",
  "oneOf": [
    {
      "type": "object",
      "required": ["v", "id", "op"],
      "properties": {
        "v": {"const": 1},
        "id": {"type": "integer", "minimum": 1},
        "op": {"enum": ["configure", "start", "stop", "cancel", "lease", "stats", "info", "reset"]},
        "cfg": {"type": "object"},
        "ctx": {"type": "array"},
        "task": {"type": "string"},
        "reset": {"type": "boolean"}
      },
      "additionalProperties": true
    },
    {
      "type": "object",
      "required": ["v", "ev"],
      "properties": {
        "v": {"const": 1},
        "ev": {"enum": ["started", "partial", "sentence_final", "finished", "failed", "lost", "reconnected", "overflow", "capture_error", "log"]},
        "task": {"type": "string"},
        "sid": {"type": "integer", "minimum": 1},
        "seq": {"type": "integer", "minimum": 0},
        "text": {"type": "string", "maxLength": 1024},
        "final": {"type": "boolean"},
        "truncated": {"type": "boolean"},
        "begin_ms": {"type": "integer"},
        "end_ms": {"type": "integer"},
        "code": {"type": "string"},
        "cause": {"type": "string"},
        "dropped": {"type": "integer"}
      },
      "additionalProperties": true
    }
  ]
}
```

## 附录 C：与 3.0.6 的差异清单

| 类别 | 变化 | 兼容性 |
|---|---|---|
| soname | `.so.3` → `.so.4` | 破坏性；`.so.3` 保留作回滚 |
| 导出符号 | 21 → 7 | 破坏性；无兼容 shim（消费者唯一） |
| 配置接口 | 3 个函数 → 1 个 `configure` op，增量合并 | 行为变化：全量替换语义取消 |
| 事件接口 | 结构体回调 → JSON 事件 | 破坏性；`ev` 命名替代 `type` 整数码 |
| 音频接口 | 2 个入口 → 1 个 `feed_pcm` | `feed_pcm_frame` 的精确帧长校验改为由调用方约定 |
| 统计接口 | 结构体 + `struct_size` → JSON | 字段可自由增删 |
| 保活 | 无 UI 侧机制 → 会话租约 | 新增；只作用于 `STARTING`/`STREAMING` |
| 协议行为 | 不变 | 三条上界、close 归类、续跑口径全部继承 |
