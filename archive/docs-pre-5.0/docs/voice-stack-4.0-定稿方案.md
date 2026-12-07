# voice-stack 4.0 定稿方案

- 文档版本：**v1.18（4.1 落地：多订阅、input_rate 校验、rtt_ms、commit_tail、断链重连口径）**
- 上一版：v1.6（会话层与快照已落地并跑通真云端；命令键统一为 `cmd`，新增 `sync`）
- 定档日期：2026-12-06
- 修订记录：v1.19 把租约从“到期即杀”改为**软/硬两阶段 + 独立看门狗**：1 s 续租、3 s 软到期只置观察位并记 `lease_suspect`、继续上行；3–4.5 s 观察窗内若续租恢复则清零并累计 `lease_late_count`，当前句不丢；4.5 s 硬到期才 flush 残尾、`finish-task`、进 `finishing`、快照记 `1012`，最多再等 1.5 s 收尾后 `Reset` 回 `idle`，总上限 6 s。库内新增 250 ms 一跳的独立看门狗线程，覆盖“宿主完全不调用 `feed_pcm`/`dispatch`”的缺口；它不承诺会话线程死锁时仍能关链（`Reset` 仍需会话线程消费）。`stats` 新增 `lease_suspect`/`lease_late_count`/`lease_hard_count`。矩阵 `lease` 改为软/硬语义（含观察窗内补租恢复），`leaseaudio`、`paramclamp` 改按硬到期断言，仍 14/14；3.0.6 94/3、abi-v4 22/2、采集层 19 通过。v1.18 落 4.1 五项：① 快照总线从单回调改为**多订阅（≤4）**，新增导出符号 `qwen_asr_subscribe` / `qwen_asr_unsubscribe`，create 回调固定占 1 号，新订阅者先收一帧全量、不回放历史，超 4 个返回 `1004`，注销未知 id 返回 `1003`；② 新增 `input_rate` 字段，`start` 时校验必须是 16000，否则 `1002` 且不建任务——非 16k 输入不再被“按 16k 静默解释”；③ `stats.rtt_ms` 由会话层 Ping→Pong 实测时差填充，无样本时为 0，不再硬编码；④ `snapshot_commit_tail` 真正生效，取值 1–4，默认 4，`config`（idle）也可改；⑤ 写清 1006/1007 的断链策略：1006 不自动重试，1007 按 1/2/4/8 s 退避最多 `reconnect_max_attempts` 次，耗尽置 `failed` 并回 `RETRY_EXHAUSTED`，句柄在连接恢复后仍可再次 `start`。版本字符串升 `4.1.0`，`ABI_VERSION` 仍为 4。矩阵新增 `subs_rate`、`leaseaudio`，14/14。v1.1 对照 v1.0 改了六处——`feed_pcm` 去掉 `frame_ms`、帧长归 ASR（聚合）、`attach/detach` 改名 `begin/end`、ring 容量改 1024 ms / 32768 B、补读指针语义与顺序不敏感三条机制、新增格式转换待决项。v1.2 只落定一件：格式转换定 `sw`（基准测试见《重采样基准测试报告》），§10.2 与 §13.1 由"待决"改为"已决"，其余契约不动。v1.3 是对实现的追认与算术修正：ring 容量从"640 ms / 16384 B"（自相矛盾）改为**16384 样本 / 32768 B / 1024 ms**，§4.6 补上"溢出由生产者推进 `r`"与丢弃量的两段式算法，`stats` 的 `lag_frames` 改名 `lag_ms`、探长度语义改为返回 0。v1.4 由接真实设备触发：`feed_pcm` 放开为任意偶数字节、采集层 `stats` 改字节/毫秒口径、删 `frame_ms`、§13.2 改"暂定直发"。v1.5 只有一件事：§13.2 的直发**实测通过**（A/B 两组文本完全一致，D/E 两组证明残尾确实进识别），§13.1 的 `pw` 口径统一为"4.0.0 不支持"。v1.6 是实现回填：① 命令键统一为 `cmd`（§5.1 原写 `op` 与头文件不符，以头文件为准）；② `sync` 从"提到但没实现"落为真命令（立即推帧，用于丢帧重同步）；③ 快照五态、`seq` 单调、`level` 仅出现在状态帧与心跳帧，全部按 §5 实现并有断言；④ 新 §14 记端到端实测。v1.7 只动图与描述：撤下 v1.1 前的两张旧图，换成《voice-stack 4.0 现状：流水线与状态机》；§3 按代码重写线程表（tokio 未钉死 2 线程、soxr 在采集 RT 回调、快照在独立 pusher 线程）；§7 增 7.1 实现偏差；§9 标注 `stats` 未落地字段。契约、ABI、错误码一律未改。v1.8 只动收尾语义与参数口径：`max_task_ms` 默认 300 s（60–600 s）定位为异常兜底；命中后先发残尾+`finish-task`，等 1500 ms 宽限再判 1013；`finishing` 期不再判租约。v1.9 是把审计出的 P0–P3 全部修完并加回归：① 任务级配置禁止覆盖 `api_key`/`endpoint`/`model`（1002 + 日志带 `field`）；② 采集层 `dropped_bytes` 统一为 16k/mono/S16 字节口径；③ `stats` 的 `in_ring_frames`/`preroll_frames` 改为真实值；④ 会话命令门不再按可能滞后的 `raw_states` 误拒 `start`/`stop`/`feed`；⑤ drain 线程创建失败即回滚关麦；⑥ 快照回调串行化（不依赖宿主可重入）；⑦ 采集权限拒绝映射 2002、设备掉线经 `cancel{reason:"capture_lost"}` 上报 1014；⑧ 松键后云端静默的超时归 1009（墙钟仍是 1013）；⑨ `snapshot_push_min_ms`/`snapshot_heartbeat_ms` 真正生效。v1.13 补参数夹取用例：`lease_ttl_ms` 499/10 001、`snapshot_push_min_ms` 4/201、`snapshot_heartbeat_ms` 99/5001 全部回落默认，不生效也不报错。v1.16 改收尾语义：`preroll_ms` 默认 320→**256**（2×128 ms 帧），新增 `tail_ms`（默认 **256**，0–640，按 32 ms 网格取整）；`end` 先留 tail 窗口继续采喂，再停流并把 ring 残留**全部投喂**后才清空（原实现直接 `clear`，松键瞬间最多丢一个 ring，尾字缺失有据可查）。代价是 `end` 同步阻塞 ≤ tail_ms，宿主应放在工作线程。因 tail 必须赶在 ASR `finish-task` 之前，**`end` 必须早于 `stop`**，原“任意先后等价”撤回。v1.17 修 P0 三条：① `feed_pcm` 一次调用切出的多帧改为**单条 `FeedFrames` 批命令**，队列满时整批拒绝，并在拒绝后回滚聚合器，宿主重试同一段音频不会重复；② `stop` 的残尾改为 `FinishTask{tail}` 一条命令，尾帧与 finish 同批到达，不再出现“残尾投递失败被吞”；③ 写死 tail 窗口的 `active` 约束：`end` 期间 `active` 必须为 1，`set_active(0)` 只能在 `end` 返回后调用；④ `queue_depth`/`lag_ms` 把命令通道里尚未被会话取走的批帧计入，批量化不会让积压统计失真。真机 A/B：`active=1` 时 `end` 增量 +8 808 B（≈275 ms），`active=0` 时 +0。v1.15 补延迟基线：14 次真机 + 真云端（短句/长段/带停顿），首字 P50 405 ms、有效样本 P95 645 ms，末字 P95 ≤ 593 ms，本地 RTF ≤ 1.7%，`dropped_bytes/xruns/lag_ms` 恒 0；长段 1 379 ms 离群值归因于用户开口迟疑，不是链路。v1.14 由真机掉线测试回填：采集流不再跟随默认源漂移，`begin` 时把默认源**节点 id** 钉为 `target.object`；C 垫片监听 registry，目标节点消失即置 `target_lost`，drain 走 `cancel{reason:"capture_lost"}` 上报 `1014`，并把 `active` 置 0。真机实测：销毁目标节点后 2.8 s 内 `failed`、`last_error_code=1014`、`fed_bytes` 停止增长。v1.12 由状态机矩阵测试回填：① `stop` 在已结束态明确为**幂等成功（0）**，不产生任务、不重发 `finish-task`（原文档写 1003，与实现不符）；② 模拟矩阵从 6 条扩到 10 条（命令×状态、Streaming 中 destroy、started 后断链、帧长边界）；③ 记入首字/末字/RTF 基线。v1.10 由第一次真机 + 真云端口述触发，改了三处语义：① `idle_timeout` 只在**上行被堵**时判故障——真云端对连续口述会一直等到断句才出结果，实测 25 s 无任何 `result-generated`，按“服务端静默”杀掉会丢掉整段话；② 云端回的空句尾不再计入 `committed_total`、也不进 `committed_tail`；③ `preroll_frames` 改按快照态判定（本地态不会被 TaskStarted 推进），否则整场录音都被算成 pre-roll。
- 范围：`qwen-asr-core`（`libqwen_asr.so.4`）与 `qwen-capture`（`libqwen_capture.so.1` / `.a`）
- 效力：本文的 schema、ABI、错误码、时序契约自本版本起冻结；rc 期只允许修 bug，任何契约变更退回重审
- 前提：3.0.6 已冻结的协议行为（任务边界、三条上界、close 归类、续跑口径）全部继承

> v0.1 的“8 op / 9 事件 / 租约 TTL 2 s”与 v0.2 的若干待定项均已收敛，被否决的选项集中在附录 A。本文与《voice-stack 4.0 开发指导》配套：本文定“是什么”，开发指导定“怎么实现”。尚未决定的两条集中在 §13。

## 0. 一页结论

| 议题 | 定稿结论 | 依据 |
|---|---|---|
| 拓扑 | **A-直通**：一个进程，音频由采集层直喂，UI 只在控制面 | 音频不跨进程搬，少一个 xrun 源 |
| 线程 | T0 主线程 / T1 工作线程 / T2 PipeWire RT（第三方创建） | RT 回调不能与网络 I/O 同线程 |
| 控制面 | 4 条命令 + 1 种上行：`start` `stop` `cancel` `sync` → `snapshot` | 快照丢帧不损坏状态 |
| 音频面 | 二进制直通，**`feed_pcm(h,pcm,bytes)` 三参数**，长度由数据自描述，不进 JSON | base64 +33%；热路径多一次编码 |
| 帧长归属 | **归 ASR**：采集层交原始块，ASR 内部聚合 + 首帧直发 | 采集层不必知道帧长，宿主零对齐负担 |
| 缓冲 | ring **1024 ms / 32768 B**（16384 个 i16 样本）、pre-roll 256 ms（2×128 ms 帧）、读指针只在 feed 成功时推进 | 容量必须是 2 的幂才能用 `& (N-1)`；1024 ms 是能容纳 640 ms 的最小的 2 的幂 |
| 丢帧恢复 | `seq` 会话级单调 + 总线保最后 2 帧 + `sync` | 丢中间帧无害，丢结束帧才丢文本 |
| 边沿语义 | 三个单调计数 + `ended_seq` 的“递增 / 保持 0”二义 | 用比较代替监听 |
| 快照预算 | 硬上限 **2048 B**，`committed_tail` 共享预算、从最新往回填 | v0.2 的“4 段 × 1 KB”与 2 KB 上限自相矛盾 |
| 成本防线 | 租约 3 s/续 1 s + 墙钟 300 s（异常兜底）+ 松开检测下沉 | 崩溃能防，语义丢防不住 |
| 到期动作 | 收尾 → finish-task → close → **停止接受 `feed_pcm`** | 只关任务不关阀门会留僵尸采集 |
| ABI | ASR 21 → **7**；采集层 **8**（7 功能 + `abi_version`），`create` 吸收回调注册，`stats` 独立 | `struct_size` 两套机制退场；两个库都能在运行时自检版本 |
| 模块 | ASR 与采集层**两个库**，单向依赖，同包发布；`audio-preprocessor` 退出 4.0，快照存于 `archive/` | 合并会让 ASR 库硬链 PipeWire；预处理的重采样/聚合/VAD 三项已各有归属 |
| 格式转换 | **已定 `sw`**（vendored soxr HQ）；`pw` 保留但标 experimental | 质量打平（THD 0.0023 % vs 0.0080 %，混叠双方为零），决定性因素是质量是否受我们控制；见 §10.2 |
| 协议版本 | `v` 为主版本；同版本只增字段、UI 忽略未知；异版本拒 | 不冻结这条，每次加字段都要开大版本 |

## 1. 目标与非目标

**目标**

1. UI 面只有四个命令和一种消息；换 UI 只需实现协议。
2. 音频零序列化、零跨进程拷贝；首字不差于 3.0.6 的 397 ms（目标 ≤ 410 ms）。
3. 最坏成本可计算，且上界不依赖“UI 还活着”。
4. 全链路可回放：一个会话 = 命令序列 + 音频流 + 快照序列。

**非目标**

- 离线批处理形态；多会话共用句柄；设备枚举与热插拔 API（归采集层）。
- 跨进程音频（B-门控）——附录 A 已否决。
- 把采集层并进 `libqwen_asr.so.4`——见附录 A。

## 2. 拓扑：A-直通

两个正交轴：**进程边界**（同进程/跨进程）× **音频供给路径**（UI 门控/直通）。

| 组合 | 谁持有会话与采集 | 音频怎么到 `feed_pcm` | 控制面存活判据 |
|---|---|---|---|
| A 门控 | 同一进程 | UI 主线程按帧节奏调用 | 帧停即可 |
| **A 直通（本方案）** | 同一进程 | RT 回调写 ring，工作线程 drain 后直喂 | 租约 + 墙钟 |
| B 门控 | ASR 进程持会话，采集在 UI 侧 | 帧过 UDS，≥128 ms 一块 | socket EOF + 帧停 |
| B 直通 | ASR 进程同时持会话与采集 | 不出进程 | 租约 + socket EOF + 墙钟 |

选 A 直通的三条理由：音频一次拷贝都不跨边界；UI 卡顿不影响采音；将来升级到 B 直通只换总线 transport，schema 不变。为此定一条硬规矩：**内核与采集层不得引用 Qt**，Qt 只允许出现在总线适配器的进程内后端。

## 3. 线程模型

<img src="diagrams/stack40v4-pipeline-state.svg" alt="4.0 当前流水线与状态机（代码实况）">

实际线程（按 2026-12-06 工作树核对，替换 v1.1 前的旧图）：

| 线程 | 归属 | 做什么 | 约束 |
|---|---|---|---|
| T0 主线程（宿主事件循环） | UI | 按键语义、发命令信封、渲染快照、写租约 | 不读音频、不碰网络、不等锁；租约定时器挂这里，它证明“事件循环还在转” |
| `qwen-asr-rt`（tokio multi-thread，**默认核数**） | ASR | WS 收发、握手、下行解析、`FinishTask` | 会话独占；不在 C 线程上 `block_on` |
| `qwen-asr-snap`（10 ms 轮询） | ASR | 快照组装与推送（20 ms 合并 / 500 ms 心跳） | `seq` 与组装在同一把锁内，单调性由锁保证 |
| PipeWire RT 回调 | 采集 | dequeue → 校验 F32 → soxr 降采样 → i16 → 写 ring | 不分配、不阻塞；soxr 句柄常驻，只有换率才重建 |
| `qwen-capture-drain`（2 ms 睡 / 5 ms 退避） | 采集 | `peek(2048)` → `feed_pcm` → `rc==0` 才 `commit` | 对 ASR 单向依赖，靠 `dlsym` 解析入口 |
| `lease-watchdog`（250 ms 一跳） | ASR | 只读原子量判软/硬到期；硬到期触发收尾 | 不依赖 `feed_pcm`/`dispatch`；`Reset` 仍由会话线程消费，不覆盖会话线程死锁 |

三处与 v1.6 描述不同，v1.7 按代码校正（均属内部实现，不动契约）：

1. **tokio 没有钉死 `worker_threads = 2`**：`runtime.rs` 用的是 `new_multi_thread()` 默认核数。若确需 2 线程，改一行即可，但要以实测为准。
2. **soxr 在采集层的 RT 回调里**（`pw.rs`），不在 ASR 工作线程；4.0 的 ASR 已退出重采样，`input/resample.rs` 只服务 3.0.6。
3. **快照组装在独立 `qwen-asr-snap` 线程**，不是“会话线程单点取样”；`seq` 递增仍与组装同锁，单调性不受影响。

监督由租约（软/硬两阶段 + 独立看门狗）、墙钟、`ring_ms` 无进展关麦、drain 止损四处覆盖。看门狗只解决“宿主不再调用库”的盲区，不是完整 supervisor。

## 4. 数据面（直通）

### 4.1 三个缓冲、三种归属

| 缓冲 | 归属 | 尺寸 | 谁能改 |
|---|---|---|---|
| PipeWire 协商缓冲 | PipeWire graph / 驱动 | quantum `256/48000` ≈ 5.33 ms | 由 PipeWire 协商 |
| **ring** | **采集层模块**（进程内，不在 ASR 库里） | 定容 **1024 ms / 32768 B** | 我们 |
| 待发队列 | T1 工作线程 | ≤ 8 帧 | 内核侧 `held_backlog` |

PipeWire 的协商缓冲必须被 callback 取走，不取走就 xrun，它不替我们存历史。所以至少 256 ms（2 帧）的历史只能由我们这层 ring 提供。

**容量算错过的账，这里记清楚**：16 kHz / mono / S16 下

- 320 ms = 5120 样本 = 10240 B（pre-roll 的硬需求）
- 512 ms = 8192 样本 = 16384 B
- 640 ms = 10240 样本 = 20480 B ← 不是 2 的幂
- 1024 ms = 16384 样本 = 32768 B ← 2^15 B，最小的能容纳 640 ms 的 2 的幂

v1.1 写的是「640 ms / 16384 B」，这两半对不上——16384 B 实际只有 512 ms。修正为**定容 16384 个 i16 样本（32768 B，1024 ms）**，理由：

1. `& (N-1)` 要求样本数是 2 的幂，640 ms 做不到；
2. 缓冲按样本索引（`[i16; 16384]`）比按字节索引少一层 `/2`，RT 线程里每次都省；
3. 1024 ms 相对 640 ms 只多 16 KB 内存，换来的是「读指针能停多久」的余量：pre-roll 256 ms 之外还有 768 ms，足以覆盖宿主按键到 `dispatch(start)` 被处理之间的任意调度延迟。512 ms 只剩 192 ms，宿主 UI 线程卡一下就会丢开头。

### 4.2 两个指针，两种驱动

ring 不是“一个跟着水流走的窗口”，是**一块定容内存 + 两个单调计数器**：

```c
struct ring {
    _Alignas(64) uint64_t w;   /* 生产者独占：RT 线程 */
    _Alignas(64) uint64_t r;   /* 消费者独占：drain 线程 */
    _Alignas(64) int16_t  buf[16384];   /* 16384 样本 = 1024 ms @16k */
};
```

- **写指针 `w` 由时钟驱动。** PipeWire 每 5.33 ms 一次回调，`w += 170 样本`，无条件前进，控制不了。
- **读指针 `r` 由事件驱动。** 只有四种事件会改变它，时间流逝不算。

| 事件 | 对 `r` 的动作 |
|---|---|
| `capture_begin` | `r = max(r, w - 256ms)`，夹住不下溢、不倒退 |
| `feed_pcm` 返回 0 | `r += n` |
| `feed_pcm` 返回非 0 | 不动（下次重读同一段） |
| `capture_end` | `r = w`（等价清空） |

实现上用 `w - r` 直接得到未读字节数，不需要判空满：

```
used    = w - r
dropped = (used > 16384) ? (used - 16384) : 0   /* 单位：样本 */
```

两个计数器都在同一条单调实数轴上，`mod N` 只发生在取内存地址的最后一步，所以不存在“两个圈算错”的问题。`uint64` 在 32 KB/s 下溢出周期约 1830 万年，不必处理回绕。

`w` 与 `r` 必须落在不同 cache line（上面 `_Alignas(64)` 加填充），否则 RT 线程每次更新 `w` 都会让 drain 线程那侧的 cache line 失效，表现为偶发的几十微秒尖峰。

**读指针必须能被暂停。** 这是 pre-roll 成立的前提：feed 失败时那 256 ms 原地等着，等 ASR 进 `starting` 再交出去。如果读指针跟着时间滑，“重试”就不可能存在，失败的数据永久丢失。

### 4.3 管道通断不跟任务走

这是“直通”的定义：任务边界只切“读不读”，管道通断跟焦点与设备走。

| 事件 | 动作 | 谁做 |
|---|---|---|
| 进程启动 | 建 stream，`Running` | 采集层 |
| 失焦 >200 ms | `set_active(0)`，RT callback 停 | 采集层（T0 给信号） |
| 重新获得焦点 | `set_active(1)`，**先清空 ring** 再恢复写入 | 采集层 |
| 当前设备消失 | 目标节点从 registry 消失 → `target_lost` → `1014 CAPTURE_LOST`；**仅 idle 时**重连默认设备 | 采集层 → T1 → 快照 |
| 出现新设备（未抢走当前设备） | 不动 | — |
| 按键按下 | `capture_begin`：定位 pre-roll、开始喂 | 宿主（T0） |
| 按键松开 | `capture_end`：关麦、`r = w` | 宿主（T0） |
| `stop` / 租约到期 | 不动管道；ASR 停止接受 `feed_pcm` | T1 |
| 进程退出 | `destroy` stream | 采集层 |

`set_active(1)` 必须清 ring：失焦期间内容还在，不清就会把“几分钟前的音频”当成 pre-roll。

四种“停”要分开：停止喂（任务间隙）、暂停流（失焦）、`capture_end`（关麦）、destroy 流（退出）。

**设备切换的三条规则**：idle 时跟随、任务进行中不跟随而是显式 `1014`、只在当前设备真正消失时才切换（新设备出现不抢）。第二条的理由是：任务中途换设备会带来几百毫秒的静默丢音，识别结果缺字但看不出原因——宁可让这次识别明确失败，也不要给用户一段缺字的结果。

**掉线检测为什么不能只看 `PW_STREAM_STATE_ERROR`**（v1.14 真机教训）：采集流带 `AUTOCONNECT`，设备消失后 PipeWire / 会话管理器会把同一条流静默重链到下一个可用源，`stream_state` 始终是 `running`——只看流状态，`1014` 永远不会触发，用户拿到的是“没报错但缺字”的结果。因此 `begin` 时解析默认源的节点 id 并写入 `PW_KEY_TARGET_OBJECT`，同时监听 registry 的 `global_remove`；命中目标 id 才置 `target_lost`。两个细节：目标必须传**节点 id**，传名字实测 2001；Rust 侧传 `CString`，传裸 `&[u8]` 会因缺 NUL 结尾解析成垃圾，钉目标静默失效。

### 4.4 控制命令的顺序不敏感

`capture_begin` 与 `dispatch(start)` **任意先后等价**；但 `capture_end` 与 `dispatch(stop)` **不再等价**：`end` 必须早于 `stop`。

原因：tail 窗口里的音频只能在 ASR 还没进 `finishing` 时喂进去；一旦先 `stop`，ASR 已发 `finish-task`，后续 `feed_pcm` 按契约返回 `1003`，tail 就白等了。宿主松键的顺序固定为：`end`（可放工作线程，最坏阻塞 `tail_ms`）→ `dispatch(stop)`。

这条是 v1.16 对 v1.9“顺序不敏感”的正式撤回，理由是可验证的：先 `stop` 再 `end`，`rejected_bytes` 会在 tail 窗口里增长。

**tail 窗口的 `active` 约束（v1.17 写死）**：`end` 的 tail 窗口内 `active` 必须为 1，`set_active(0)` 只能在 `end` 返回之后调用。采集 RT 回调在 `active=0` 时直接丢帧，提前关麦会让 tail 采到空气而不报错。真机 A/B 实测：5 s 录音、`end` 前后各取一次 `stats`，`active=1` 时 `fed_bytes` 增量 +8 808 B（≈275 ms，含 256 ms tail 与 ring 残留），`active=0` 时增量 **+0**。UI 若在松键瞬间顺手关 active，症状就是尾字消失且 `rejected_bytes` 不增长——没有错误码可查。

**残尾与 finish 的原子性（v1.17）**：`stop` 不再先单独投一帧残尾再投 `FinishTask`，而是用 `FinishTask{tail}` 一条命令把残尾带过去；会话侧先喂 `tail`，喂成功才发 `finish-task`。这样队列满时不会出现“残尾丢了但 finish 照发”的静默截尾。

三条机制保证这一点：

1. **读指针只在 `feed_pcm` 返回 0 时推进。** `capture_begin` 早于 `dispatch(start)` 时，帧被 `1003` 拒，`r` 不动，数据留在 ring 里；`starting` 到达后重读同一位置，pre-roll 完整。
2. **`starting` 不参与 `idle_timeout`。** `idle_timeout` 只在 `recording` 生效，`starting → recording` 由第一帧触发。所以先 `dispatch(start)` 后开麦，空等几十毫秒不会被判超时。
3. **`finishing` 之后到达的帧直接拒收，且不影响 tail。** 所以先 `stop` 后 `capture_end` 与反过来，tail 内容相同。

### 4.5 不灌静音帧

三条理由：灌静音会进识别流（触发 VAD 断句、空 final、计费）；破坏帧守恒等式；判断存活靠租约，不靠音频有无。

顺带澄清：**ring 满不会导致 PipeWire xrun**。callback 每次都把协商缓冲取空，永不欠账；ring 满是我们自己丢最旧。xrun 只发生在 callback 没赶上 deadline 时。

### 4.6 溢出与丢弃

`feed_pcm` 永不阻塞、永不返回队列满：ring 满时丢最旧，把超出量累进 `dropped_bytes`。积压超过 `RESUME_MAX_BACKLOG_FRAMES = 8` 帧时不再回补历史，直接对齐到最新。

丢最旧而不是丢最新：用户刚说的话比几秒前的更值钱。丢弃必须可观测，`dropped_bytes` 与 `xruns` 任一非零就说明有地方卡住了。

**"丢最旧"落到代码上，是生产者推进 `r`**：ring 满时若只增 `w` 不动 `r`，`w - r` 就超过容量，消费者下次 `peek` 会读到已被覆盖的旧数据，而 `available()` 报的数字是假的。所以生产者在写之前用 CAS 把 `r` 单向推到 `w_new - cap`（只前不退）。这是 `r` 唯一一次由生产者改动，实现注释里必须写明，否则后来的人会以为是 bug 把它"修"回去。

丢弃量也必须分两类分别累加，不能图省事写成 `n - (w_new - r)`——生产追上消费时该式恒为 0，正好把真实丢音藏掉：

```
covered_old   = min( max(0, w + n - cap - r_before), w - r_before )
self_overflow = max(0, n - cap)
dropped      += covered_old + self_overflow
```

`r_before` 取**推进前**的值。这个坑在实现时真实踩到过：先用推进后的 `r` 算，`covered_old` 恒等于 0，单测 `overflow_never_loses_more_than_capacity` 当场抓到。

### 4.7 帧守恒（可测不变量）

```
w - r                = in_ring_bytes        /* 未读字节，直接由两个计数器相减 */
fed_bytes            = drained_bytes + dropped_bytes + in_ring_bytes
drained_bytes        = fed_bytes + rejected_bytes
```

四个数都进采集层 `stats`（`in_ring_bytes` 由 `ring_fill_ms` 隐含给出，不必单列）。等式不成立比延迟超标更值得停下来查：它意味着有一条路径既没喂成也没记账。

### 4.8 pre-roll 不足 256 ms

进程刚起、刚 `set_active(1)`、或两任务间隔太短时，ring 里可能不足 256 ms。此时不能按“`w - 320ms`”硬算——会指到已消费区或负地址。

```
target = (w > 256ms) ? (w - 256ms) : 0
if (target > r) r = target          /* 只允许往前跳，不后退 */
```

有多少发多少，**少给就少给，不能给错**。实际排空量记 `stats.preroll_ms`。

### 4.9 为什么音频不进 JSON

一帧 128 ms = 4096 B，base64 后 5464 B（+33%），1× 实时约 43 KB/s。真理由两条：精确帧长契约（现在能拒 63 ms 残帧）会退化成“解出多少算多少”；热路径多一次编码与分配。

## 5. 控制面：极简快照

（v1.1 前的控制面时序旧图已撤下；现状的流水线、五态与一次按键的 7 步见《voice-stack 4.0 现状：流水线与状态机》，状态契约以 §7 为准。）

### 5.1 信封与命令

所有命令共用一个头：

```json
{"cmd":"start","task":{"name":"t7"},"lease_ms":3000}
```

| 字段 | 说明 |
|---|---|
| `v` | 主版本。库只接受 `v == 1`；否则 `1002` 且 `field="v"` |
| `id` | UI 侧单调递增，只用于日志对齐，不参与排序 |
| `cmd` | `start` / `stop` / `cancel` / `sync` / `lease` / `config` |
| `task` | 对象：`{"name":"t7","cfg":{...}}`。`name` 由 **UI 生成并复用**（见 5.6） |

| op | 附加字段 | 语义 | 幂等 |
|---|---|---|---|
| `start` | `task.name`、`task.cfg?`、`lease_ms?` | 开任务，排空 pre-roll | 同 `task` 重发 → `1003` + `state` + `task` |
| `stop` | — | **请求**收尾，不保证立刻结束 | 已结束 → `0`（幂等，不产生新任务、不重发 `finish-task`） |
| `cancel` | — | 丢弃，不提交，不排 tail | 已结束 → 视作成功 |
| `sync` | — | 立即推一次全量快照（不等 20 ms 合并窗口） | 幂等 |
| `lease` | — | 续约 | 幂等 |

`lease` 是**协议标准 op**，任何第三方 UI 都可以直接发；我们提供的适配器只是把它包成 1 s 定时器。

`cfg` **增量合并**，只发要改的字段。允许任务级覆盖的白名单：`intermediate_result_enabled`、`idle_timeout_ms`(500–8000)、`send_timeout_ms`、`reconnect_max_attempts`(0–5)、`max_task_ms`(60000–600000)、`lease_ttl_ms`(500–10000)、`snapshot_commit_tail`(1–4)。

**`endpoint`、`model`、API key 不允许任务级覆盖**，只能走全局配置文件——这是安全边界，不是配置项。

**回执**：同进程下 `dispatch` 有同步返回码，命令级错误当场拿到，不需要独立 ack 消息。

| 返回 | 含义 |
|---|---|
| `0` | 已受理（**不等于已开始识别**） |
| `1001` | handle 无效 |
| `1002` | 字段非法，`field`/`got`/`expect` 随错误返回 |
| `1003` | 状态不允许，带回 `state` 与 `task` |
| `1004` | 队列满 |

“返回 0 ≠ 识别开始”必须钉死：UI 要在快照 `state` 变 `starting` 后才切形态，否则用户看到 400 ms 静止。

### 5.2 `snapshot`（唯一上行消息，字段冻结）

```json
{"v":1,"seq":42,"task":"t7",
 "state":"streaming","state_seq":17,
 "committed_total":2,
 "committed_tail":[{"sid":2,"text":"今天天气"}],
 "composing":{"sid":3,"text":"不错"},
 "last_error":null,"ended_seq":0,
 "level":46,"truncated":false}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `v` | int | 协议主版本 |
| `seq` | uint64 | **会话级全局单调**，从 1 开始，`sync` 不重置；多订阅者共享同一流 |
| `task` | string | 任务 ID；UI 用它丢弃过期帧 |
| `state` | enum | `idle`/`starting`/`streaming`/`finishing`/`failed` |
| `state_seq` | uint64 | 状态变化计数 |
| `committed_total` | int | 本任务已提交句数（**计数**，不是数组） |
| `committed_tail` | array | 最近 ≤ 4 句，共享 2 KB 预算（见 5.5） |
| `composing` | object? | 当前未定句；`null` 表示无 |
| `last_error` | object? | `{code,msg,at_seq}`；正常为 `null` |
| `ended_seq` | uint64 | `0` = 未结束；`>0` = 已提交完毕，只认领一次 |
| `level` | int 0–100 | **可缺**。仅状态变化帧与心跳帧携带；key 缺失 = 沿用上一帧 |
| `truncated` | bool | 本帧有文本被预算截断 |

### 5.3 推送节拍

**有变化就推 + 心跳兜底**：状态变化、新 partial、新提交都置脏位，20 ms 合并窗口到期时推一次；500 ms 内无变化推一帧只递增 `seq` 的心跳。不设固定轮询——200 ms 会把首字从 397 量化到最多 597 ms，20 ms 是空转。

`level` 只在这两类帧出现，避免每次 partial 推送都多一次采样与序列化。

### 5.4 丢帧与重同步

总线为每任务保留最后 **2** 帧。UI 发现 `seq` 缺口 > 2 时发 `sync`。丢中间帧无害，丢结束帧才丢文本。

### 5.5 快照预算（v1.0 修正）

硬上限 **2048 B**（UTF-8 字节，含 JSON 语法）。填充顺序：

1. `composing` 与 `last_error` 优先完整保留；
2. `committed_tail` 用剩余预算从**最新**往回填，装不下即停；
3. 被割掉半句的那一段**整段丢弃**并置 `truncated=true`；
4. `composing.text` 单独超 1200 B 时按 UTF-8 字符边界截断并置 `truncated=true`；
5. 极端情况下若剩余预算连 `committed_tail` 末段都装不下，优先保末段、截断 `composing`——已提交文本比未定句更不可丢。

v0.2 的“4 段 × 单段 1 KB”与 2 KB 上限相乘即 4 KB，是自相矛盾的，本版作废。

### 5.6 幂等与任务 ID

幂等保护来自“同一 `task` 重发视为已生效”。因此 **`task` 必须由 UI 生成并在任务内复用**；`start` 时省略 `task` 让库分配，则每次重发都是新任务，幂等失效（按两次键 = 两个任务 = 两份计费）。这是协议约束。

### 5.7 边沿检测

| UI 要判断的事 | 判据 | 动作 |
|---|---|---|
| 状态变了 | `state_seq > 本地` | 一次性动作 |
| 出过错 | `last_error.at_seq > 已提示` | 提示一次 |
| 正常结束 | `state==idle && ended_seq > 0` 且未认领 | 提交末段、清候选窗 |
| 被取消 | `state==idle && ended_seq == 0` | **不提交任何文本** |

**`ended_seq` 的二义是刻意的**：正常收尾递增，`cancel` 保持 0。这样 UI 用两个条件就能区分“结束有话”和“结束没话”，不需要额外字段。

`last_error` 保留到下一次 `start` 或 `cancel` 才清。

### 5.8 原子性

快照必须在 T1 的一处取样点一次组装完成，`seq` 在同一处递增。分两次读会出现“`state=idle` 但 `composing` 非空”的撕裂帧。

### 5.9 语义化，不视图化

快照**不得出现**候选词列表、拼音高亮、排版意图、字号、竖排。诊断字段（`lag_frames`、`resample_us`、`queue_dropped`、`rtt_ms`）不进快照，走 `qwen_asr_stats`。

### 5.10 多订阅

总线支持 1:N 广播，**最多 4 个订阅者**，共享同一 `seq` 流与同一合并窗口（一次快照文本组装后广播，不按订阅者各算一遍）。

| 项 | 规则 |
|---|---|
| 主回调 | `qwen_asr_create` 的 `snapshot_cb` 固定占 **1 号**，不可注销 |
| 新增订阅 | `int qwen_asr_subscribe(h, cb, ud)`，返回 id **2–4**；`cb` 为 NULL 返回 `1002` |
| 超限 | 已有 4 个订阅者时返回 `1004`，不挤掉旧订阅 |
| 首帧 | 新订阅者接入后先收一帧全量（`seq` 递增），**不回放历史** |
| 注销 | `int qwen_asr_unsubscribe(h, id)`；`id<=1` 或 id 不存在返回 `1003` |
| 重入 | 广播前 clone 订阅表，回调里增删订阅不会持锁重入，也不会影响本轮的其他订阅者 |

订阅者在回调里做重活会拖慢同一轮广播；UI 主线程回调只应做 marshal，不要在这里排版。

### 5.11 协议版本协商

- `v` 是**主版本**；库只接受 `v == 1`。
- 同主版本内，库**只增字段、不删不改语义**；UI 必须忽略未知字段。这是 `v` 能长期停在 1 的前提。
- 主版本变更意味着破坏性语义变化，需要新的 soname。

### 5.12 断链与重连（1006 / 1007）

连接断开后库不把句柄报废，而是按错误类型分流：

| 场景 | 行为 |
|---|---|
| 1006 `AUTH`（鉴权失败、token 失效） | **不自动重试**。任务置 `failed`，`last_error` 带原因；句柄保持有效，宿主修正 key/endpoint 后再 `start` |
| 1007 `NETWORK` / 可恢复 close | 自动重连，退避 `1 s → 2 s → 4 s → 8 s`（封顶 8 s），次数上限 `reconnect_max_attempts`（默认 3，0 关闭） |
| 重连期间任务 | 已发 `task-started` 的任务直接置 `failed`（1007）；启动缓冲期且仅首次失败、积压 ≤ 8 帧时，连接恢复后可续跑当前任务 |
| 重连耗尽 | 连接置 `failed`，清启动缓冲，回 `TaskFailed{code:"RETRY_EXHAUSTED"}`；宿主收到后必须重新 `start`，不能假设库会继续试 |
| 恢复后 | 连接回到 idle/ready 即可再次 `start`；不需要 `destroy` 重建句柄 |

UI 的最小处理：1006 提示“密钥无效/过期”，1007 提示“网络中断，正在重试”；收到 `RETRY_EXHAUSTED` 才提示“已断开，请重试”。不要对 1006 做自动重试——只会把同一个失败刷三遍日志。

## 6. 三层锁（成本防线）

直通模式下 UI 对音频流没有控制能力。风险不止“崩溃”，更常见的是**进程活着但松开事件丢了**（模态框吞 keyRelease、焦点被抢、主线程卡后恢复）。

### 6.1 第一层：租约（软/硬两阶段）

| 项 | 值 |
|---|---|
| 续约周期 | 1 s，由 T0 主线程 `QTimer` 发出 |
| 软 TTL | 3 s（容忍连丢两拍）：只观察，不杀任务 |
| 观察窗 | 3–4.5 s：续租恢复即清零，继续当前句 |
| 硬 TTL | 4.5 s：停喂、发残尾、进 `finishing` |
| 收尾宽限 | 硬到期后再等 1.5 s 的 `task-finished` |
| 总上限 | 6 s，之后 `Reset` 回 `idle` |

软到期（3 s）只做三件事：置 `lease_suspect=1`、记一条 `warn`、累计 `lease_late_count` 前的观察态；**不改状态、不推错误快照、不停止 `feed_pcm`**。这样 UI 主线程偶发卡顿 3–4.5 s 时，音频继续上行，不会把用户正在说的一句话砍断。

观察窗内（3–4.5 s）若 `lease` 恢复，立即清 `lease_suspect`、`lease_late_count += 1`，任务照常跑，当前句不丢。这是相对 v1.18 的关键改进：旧实现一到 3 s 就 `Reset`，把“UI 卡了一下”误判成“UI 已死”，代价是整句丢失。

硬到期（4.5 s）才执行收尾，顺序不可错：

1. `flush_and_finish`：取残尾，有文本就 `finished(cause=lease_expired)`；
2. 发 `FinishTask{tail}`（残尾与 finish 同批，不丢尾帧）；
3. 本地态切 `finishing`，`last_error=1012`，**停止接受新的 `feed_pcm`**；
4. 等云端最后一次 `task-finished`，最多 1.5 s；收到即回 `idle`，超时则 `Reset` 回 `idle`，`finish(false)`；
5. 快照在此期间保持 `1012 LEASE_EXPIRED` 与 `finishing`，收尾完成后回 `idle`，`ended_seq` 递增。

硬到期后的 `feed_pcm` 返回码有两种：调用本身触发硬到期时返回 `1012`；若库内看门狗已先一步把状态推到 `finishing`/`idle`，返回 `1003`。**UI 不要只看 `feed_pcm` 的返回码，应以快照里的 `last_error.code=1012` 为准**。采集层对 `1003/1012` 都按“任务已结束”止损关麦。

**独立看门狗**：库内新增 `lease-watchdog` 线程，250 ms 一跳，只读原子量（`active`/`last_ms`/`soft_ms`/`hard_ms`/`stop`），不依赖 `feed_pcm` 或 `dispatch` 被调用。它只补一个缺口：宿主完全不调用库时，硬到期仍能触发收尾。它**不承诺**会话线程死锁时还能关链——`Reset` 仍需会话线程消费命令；那种情况只剩进程退出/墙钟外部兜底。

**故障注入验证（v1.19）**：mock 云端下 `QASR_NO_LEASE=1` 让续租线程直接返回，采集线程持续每 100 ms 喂帧 10 s：

- `sent_frames` 在 1/2/3/4/4.5 s 分别为 **8 / 16 / 24 / 31 / 36**，之后 10 s 内保持 **36**；
- 3 s 出现 `warn: 租约软到期，进入观察窗`，`lease_suspect=1`，但 `last_error` 仍为空、任务仍在 `streaming`；
- 4.5 s 出现 `warn: 租约硬到期`，`lease_hard_count=1`，快照 `last_error=1012`，`tasks_failed=1`；
- 采集层随后自动关麦，`active=0`、`stream_state=idle`。

结论：UI 死掉后**不是无限上传**，最坏上传窗口从旧的 3 s 放宽到 **6 s**（硬 4.5 s + 收尾 1.5 s），换取“UI 卡顿不丢句”。若 UI 只是卡 3–4.5 s 后恢复，则一句不丢。

**这个结论依赖一条 UI 契约**：`lease` 必须由 UI 事件循环线程的定时器发出。若为了“防 UI 卡顿”把续租放到独立后台线程，租约就不再证明 UI 活着，前台死了后台仍会续租，只剩墙钟 300 s 一道锁。UI 骨架里续租线程只能“代表 UI 线程发”，不能脱离 UI 线程存活。

### 6.2 第二层：墙钟上限

`max_task_ms`，默认 **300 s**（60–600 s 可配）。**按墙钟计**，从 `start` 被受理起算，不按音频时长。

它的定位是**异常兜底，不是录音时长上限**：PTT 下正常录音由松键结束，300 s 基本不会被正常口述触发。它要防的是另一种故障——控制面还活着、数据面却关不掉（按键松开事件丢失、切窗口丢焦点、key-up 通道断开），此时租约照常续，只有墙钟能把费用封顶。

命中后的行为是**优雅收尾**，不是硬切：先发残尾 → `finish-task` → 进入 `finishing` → 等云端最后一次 `task-finished`（宽限 1500 ms）。宽限内收到即正常结束，已提交文本保留；超时才 `Reset` 并置 `last_error = 1013`。

如果这次收尾不是墙钟触发（正常松键、但云端一直不回 `task-finished`），宽限到期记 **1009 `C_TIMEOUT`**，与墙钟区分：前者是云端/链路没交句，后者是本地异常兜底。

### 6.3 第三层：松开检测下沉

`keyRelease` 不能只依赖 Qt 焦点内事件。抓取层（evdev / libinput / XInput grab）是唯一不受焦点切换与模态框影响的地方，Qt 侧事件降级为补充。

### 6.4 服务端静默：只在上行被堵时才算故障

`idle_timeout_ms`（默认 3 s，判死窗口 2×）原本用来发现“链路活着、服务端不说话”。第一次真机测试连续被 1008 杀掉，**根因不是云端不说话，而是我们自己在 `run-task` 里把 `intermediate_result_enabled` 设成了 `false`**——云端于是只在断句时回 final，中间 6 s 一条消息都没有，看门狗把它当成了静默。

把它改成默认 `true` 后，同一段《木兰辞》实测 `composing` 每几百毫秒推进一步（`唧唧复唧唧木兰当户织…` → `…昨夜见军帖`），断句时落 final。

修正后的规则：第二次静默判定只在 `uplink_stalled()`（帧发不出去、积压不降）时成立，这是本地/传输层死锁，必须止损；上行健康时只解除计时，不记故障。链路半开由 Ping/Pong（`pong_deadline`）兜，不靠“有没有识别结果”判断。

### 6.5 空句尾不提交

云端会为静音段、无效段回空文本的 `sentence_end`。这类句子不计 `committed_total`、不进 `committed_tail`，只把 `composing` 收掉；否则 UI 会收到一串 `sid` 对应空串，还会把真正的文本挤出 4 条尾窗。

### 6.6 不在同进程放 UI↔ASR 乒乓

同进程里线程不会在你调用它时半死；真死了是整进程死。乒乓只增加一个要被保活的实体，并给出假信号。

## 7. 会话状态机

| 状态 | 进入 | 允许命令 | 退出 |
|---|---|---|---|
| `idle` | 初始/结束/取消 | `start` `sync` | `start` → `starting` |
| `starting` | 排空 pre-roll、建链 | `stop` `cancel` `sync` `lease` | `task-started` → `streaming`；失败 → `failed` |
| `streaming` | 首帧上行成功 | `stop` `cancel` `sync` `lease` | `stop`/租约/服务端 final → `finishing`；致命 close → `failed` |
| `finishing` | 收到 stop、租约到期、服务端提前 final | `sync` `lease` | 排空+finish 完成 → `idle`；`tail_deadline` → `failed` |
| `failed` | 鉴权失败、致命 close、重连耗尽 | `start` `sync` | 推完 `last_error` 帧 → `idle` |

三条钉死：

1. **`FINISHING` 期 `idle` 计时暂停**，只由 `tail_deadline = 1500 ms`（8×128 + 余量）兜底。两个计时器同时判死是竞态，单测覆盖。
2. **`cancel` 直达 `idle`**：不排 tail、不提交、`ended_seq` 保持 0、清 `last_error`。
3. **非幂等命令重发对账**：收到 `1003` 且回执带 `state` 与 `task`，视为上一次已生效，直接对账。

### 7.1 v1.9 修复清单（原 P0–P3）

| 级别 | 问题 | 处置 |
|---|---|---|
| P0 | `start` 把 `task.cfg` 整表并进全局配置，`api_key`/`endpoint`/`model` 可被任务级覆盖 | 三键设为全局专属；任务级命中即 1002，`log_cb` 带 `field`。其余键仍按白名单合并 |
| P1 | `dropped_bytes` 混三种单位（原生率帧数 / 16k 采样数 / 字节） | 三条路径统一折算为 16k 字节：门控丢弃按 `frames×16000/rate×2`，ring 溢出与测试注入按 `samples×2`；新增两条单测钉住 |
| P1 | `stats` 的 `rtt_ms`/`in_ring_frames`/`preroll_frames` 恒 0 | `in_ring_frames = agg 余字节/frame_bytes + 会话队列深度`；`preroll_frames` 统计 TaskStarted 前切出的整帧。`rtt_ms` 仍为 0——会话层没记 Ping/Pong 时差，列入 4.1 |
| P2 | 命令门按 `raw_states` 判定，`start`/`stop`/`feed` 在上一任务刚收尾时误报 1003 | 命令在通道里 FIFO 排在 `StartTask` 之后，门禁交给 ABI 本地态 + 会话 feed；`StartTask`/`FinishTask`/`FeedPcm` 入队不再看滞后的会话任务态 |
| P2 | 1002 只有错误码，没有字段名 | 新增 `log_detail`：`{"level":"warn","code":1002,"field":"api_key","msg":"..."}` |
| P2 | 2002/1014 只有常量没有返回路径 | 采集开流失败按 `permission/denied/EACCES` 归 2002；掉线判定为 `state==ERROR \|\| target_lost`，经 `dispatch{cancel,reason:"capture_lost"}` 上报 1014，并置 `active=0` 停止喂帧 |
| P2 | `snapshot_push_min_ms`/`snapshot_heartbeat_ms` 不读 | 建会话与 `config` 时写入 `Sink`（5–200 / 100–5000，越界回落 20/500），pusher 按它们节拍 |
| P3 | drain 线程 `spawn().ok()` 失败静默，留下“麦开着没人收” | `spawn` 失败即关流、清 recording、回 2001 |
| P3 | 快照回调可能并发（pusher 与 `sync` 同时进） | `Sink` 加 `pushing/pending`：抢不到推送权就挂起，由当前推送补发；宿主不必可重入 |
| 真机 | 连续口述 6 s 无识别结果 → 1008 判死 | 根因是 `intermediate_result_enabled=false`，云端只回 final；改为默认 `true`（§6.4） |
| 真机 | 中间结果缺失，UI 没有预编辑 | 同上；默认开，cfg 仍可关，关掉后只能靠 final 判活 |
| 真机 | 云端空句尾占 `committed_total`、挤尾窗 | 空文本句尾只清 `composing`（§6.5） |
| 真机 | `preroll_frames` 等于整场帧数 | 改按快照 `Starting` 判定，只数 TaskStarted 之前的帧 |

### 7.2 仍未实现（不影响 4.0 定档）

| 项 | 现状 | 计划 |
|---|---|---|
| 多订阅（≤4） | **4.1 已落**：新增 `qwen_asr_subscribe` / `qwen_asr_unsubscribe`，主回调占 1 号 | 4.0 冻结的 7 个符号不变，4.1 增到 9 个 |
| `feed_pcm` 采样率校验 | **已于 4.1 落地**：`cfg.input_rate` 在 `start` 时校验，非 16000 返回 `1002`（不建任务） | 宿主不传视为 16000；4.0 由采集层保证 |
| `rtt_ms` | **4.1 已落**：Pong 到达时记 Ping→Pong 时差，进 `stats` | 无样本时为 0 |
| `snapshot_commit_tail` | **4.1 已落**：1–4，默认 4，create 与 `config`（idle）均可改 | 超出 1–4 回落默认 |
| “服务端提前 final → `finishing`” | 未实现 | 观察真实云端行为后再定，避免误收尾 |

### 7.3 旧偏差（v1.7 记录，均已修）

| 偏差 | 代码实际行为 | 影响 / 处置 |
|---|---|---|
| ~~租约在 `finishing` 期仍生效~~ | v1.8 已修：`check_watchdogs` 在 `finishing` 期只判 1500 ms 收尾宽限，不看租约 | 松键后停止续租不再触发 1012 |
| ~~`tail_deadline` 未落到 ABI 层~~ | v1.8 已补：`stop` 与墙钟命中都设 1500 ms 收尾宽限，超时才 `Reset` | 已修，见 §6.2 |
| “服务端提前 final → `finishing`” 未实现 | `SentenceFinal` 只更新 `committed_tail`，不改状态 | 提前终句后仍等宿主 `stop`；与 §7 表不符，以实现为准 |
| 租约/墙钟命中回 `idle`（不是 `failed`） | 命中即 `post(Reset)` + `finish(false)` + 写 `last_error` | 比表中“→ failed”更安全，实现为准；表中该行需按此理解 |

## 8. ABI：21 → 7

| # | 符号 | 签名要点 |
|---|---|---|
| 1 | `qwen_asr_version` | 返回 `"4.0.0"` |
| 2 | `qwen_asr_abi_version` | 返回 `4` |
| 3 | `qwen_asr_create` | `(cfg_json, snapshot_cb, log_cb, ud)` → handle；回调在此注册 |
| 4 | `qwen_asr_destroy` | — |
| 5 | `qwen_asr_dispatch` | `(h, json, len)`；唯一控制入口 |
| 6 | `qwen_asr_feed_pcm` | `(h, pcm, bytes)`；唯一数据入口，吸收 `_ex`；帧长由 `bytes` 自描述 |
| 7 | `qwen_asr_stats` | `(h, buf, &len)`；诊断面，不进 `dispatch` |

两处结构性变化：

- **`set_callback` / `set_log_callback` 并入 `create`**：4.0 一个 handle 一个会话，不需要后注册或换回调。腾出的位置给了 `stats`，净数仍是 7。
- **`struct_size` 两套机制退场**（`QwenAsrStats` 152 B、`QwenAsrInputInfo` 32 B）：它们的前提是“C 结构体不可扩展”，而 JSON 加字段天然向后兼容。

线程契约：`dispatch` 只在 T0 调用（**内部只做投递与本地校验，不等锁、不等网络**）；`feed_pcm` 只在 T1 调用；回调在 T1 触发，宿主不得在回调里阻塞。类型名保留 `QwenAsrSession` 作为 `qwen_asr_handle` 的别名。

## 9. 配置、错误与统计

| 规则 | 内容 |
|---|---|
| 合并语义 | `cfg` 增量合并；整表替换会静默回默认 |
| 字段校验 | 严格白名单；未知字段 `1002` + `field`/`got`/`expect` |
| 尺寸上限 | 信封 ≤ 1 KB；快照 ≤ 2 KB；`composing.text` ≤ 1.2 KB |
| 帧长字段 | `frame_ms` 从 ABI 删除，采集层 `cfg` 里也没有；上行粒度改 `uplink_frame_ms`(默认 128)，归 `debug` 子对象 |
| 保留字段 | `idle_timeout_ms` 维持 3000（实测长句最大 partial 间隔 1146.6 ms，压到 1500 会误判） |
| 新增字段 | `max_task_ms`(300000，60–600 s)、`lease_ttl_ms`(3000，500–10000)、`lease_renew_ms`(1000)、`snapshot_commit_tail`(4)、`snapshot_push_min_ms`(20)、`snapshot_heartbeat_ms`(500)、`tail_deadline_ms`(1500)、`input_rate`(16000，4.1) |
| 配置来源 | 全局走文件（`~/.config/voice-stack/asr.json`）；任务级只走 `start.cfg`；**不设 `configure` 命令** |

错误码总表（4.0 冻结）：

| 码 | 名 | 出现位置 |
|---|---|---|
| 0 | OK | dispatch / feed |
| 1001 | INVALID_HANDLE | dispatch / feed |
| 1002 | INVALID_CONFIG | dispatch 返回 |
| 1003 | INVALID_STATE | dispatch 返回 |
| 1004 | QUEUE_FULL | feed 返回；订阅者超限 |
| 1005 | CHANNEL_CLOSED | 内部 |
| 1006 | AUTH_FAILED | `last_error` |
| 1007 | NETWORK | `last_error` |
| 1008 | TASK_FAILED | `last_error` |
| 1009 | C_TIMEOUT | `last_error` |
| 1010 | INTERNAL | `last_error` |
| 1011 | ABI_MISMATCH | create 返回 |
| **1012** | **LEASE_EXPIRED** | `last_error` |
| **1013** | **WALLCLOCK_EXCEEDED** | `last_error` |
| **1014** | **CAPTURE_LOST** | `last_error`（采集层上报） |
| **2001** | **CAPTURE_UNAVAILABLE** | 采集层返回 |
| **2002** | **CAPTURE_PERMISSION_DENIED** | 采集层返回 |

`qwen_asr_stats` 输出固定字段：`lag_ms`、`sent_frames`、`fed_frames`、`dropped_frames`、`in_ring_frames`、`rtt_ms`、`preroll_frames`、`queue_dropped`、`tasks_done`、`tasks_failed`。**这是上行帧口径**：`sent_frames` 是发给云端的整帧数，`fed_frames` 是收到的帧当量（`fed_bytes / frame_bytes`），只有 ASR 侧能算，因为只有它知道 `uplink_frame_ms`。

**实现现状（v1.18）**：`in_ring_frames` 与 `preroll_frames` 已填真实值（前者是 agg 余字节折算的整帧 + 会话队列深度，后者是 TaskStarted 之前切出的整帧）；`rtt_ms` 从 4.1 起由 `inbound.rs` 在 Pong 到达时记录 Ping→Pong 时差（无样本为 0，亚毫秒记 1）；`lag_ms` 仍是 `queue_depth × frame_ms` 的估算。采集层 `dropped_bytes` 已统一为 16k/mono/S16 字节（门控丢弃按原生率折算、ring 溢出乘 2），UI 可直接 `bytes/32` 得毫秒。

采集层是另一套口径（§10.1 末）：`ring_fill_ms`、`preroll_ms`、`fed_bytes`、`rejected_bytes`、`dropped_bytes`、`xruns`、`active`、`stream_state`、`neg_rate`、`neg_channels`、`resampler`、`task`、`last_error`。两套数**不可混算**——采集层不知道帧长，ASR 不知道设备协商率。

`lag_frames` 在 4.0 改名为 `lag_ms`：帧长不再固定后，按帧数算不出真实时长（100 ms 帧的 `lag_frames=2` 与 192 ms 帧的 `lag_frames=2` 差了近一倍）。

**`buf == NULL` 的语义（v1.2 修正）**：原稿写"空 buf → 1001"，这把两段式调用堵死了。改为：`buf == NULL` 且 `len != NULL` 时返回 0，不写任何字节，只把 `*len` 回填为所需长度。宿主可以先探长度再分配，不必猜一个 4096 然后翻倍重试。`len == NULL` 才是 1001。

## 10. 模块与交付形态

```
work/vs300/
  src/qwen-asr-core/        → libqwen_asr.so.4        （不链 PipeWire）
  src/qwen-capture/         → libqwen_capture.so.1 + .a（链 PipeWire，可选件）
  include/qwen_asr.h
  include/qwen_capture.h
```

依赖单向 capture → asr。ASR 库的 `DT_NEEDED` 里不含 `libpipewire`，这是硬要求：无 PipeWire 的云主机、CI 容器必须能 `dlopen` ASR 库。宿主不用采集层时只拷 `libqwen_asr.so.4` 即可。

### 10.1 采集层对 ASR 的输出契约（已冻结）

采集层交出的一定是 **16 kHz / mono / S16_LE**，这是不变量，不因转换方式改变——不管是 PipeWire 转的还是我们转的，ASR 看到的东西一样。

`feed_pcm` **不再要求对齐上行帧长**：接受任意偶数字节（2 ≤ bytes ≤ 65536），库内部跨调用累积，攒满 `uplink_frame_ms` 才上行，不足一帧的残留留到下一次调用。采集层因此可以“ring 里有多少喂多少”，不必为凑块等待。

**为什么把长度约束降到“偶数”**：上行帧长只影响 ASR 与云端之间的发包节奏，采集层不参与。之前用白名单（`{3200,4096,5120,6144}` 及整数倍）把两者绑在一起，代价是采集层必须攒到 128 ms 才敢喂；实测 soxr 在 48k→16k HQ 下输出天然按 ~490 样本成簇（见《开发指导》§10.4），攒整块等于白添最多一个帧长的时延。放开后唯一保留的校验是 S16 对齐——半样本无法解释。

**整批原子投递（v1.17）**：一次 `feed_pcm` 调用切出的所有整帧走同一条 `FeedFrames` 批命令。队列满时整批返回 `1004`，**一帧都不入队**；库同时把聚合器回滚到调用前状态。宿主按契约退避后重试同一段音频时，切出的帧与首次完全一致，不会出现“前面几帧已上行、重试又喂一遍”的重复。原实现逐帧投递，`1004` 时前面的帧已经入队，采集层不 commit ring 又重发，导致字重复/句子回退。回归用例：`feed_frames_is_all_or_nothing`、`snapshot_restores_after_rejected_batch`。

**代价**：把 100 ms 当 128 ms 这种“帧级错误”不再被立刻拒掉，只能从 `fed_bytes`/`sent_frames` 的比值发现。这是有意的取舍：采集层本来就不该知道帧长，让它替云端校验只会产生一个永远对不齐的耦合。

### 10.2 格式转换：已定 `sw`

设备原生常是 48 kHz，要变成 16 kHz，有两条路：

| 路径 | 做法 | 代价 |
|---|---|---|
| `sw` | 拿 48 kHz 原始数据，采集层用 vendored soxr（`SOXR_HQ`）做 3:1 抽取 | 已在库内，链接即用；RT 回调约 0.6 µs/block |
| `pw` | `pw_stream_connect` 声明 `SPA_PARAM_Rate = 16000`，交给 `pipewire-pulse` 转换 | 零代码；质量与参数不受控 |

**基准测试已完成，结论：默认 `sw`。** 完整数据见《重采样基准测试报告》，要点：

| 项 | soxr HQ | PipeWire（`resample.quality=4`） |
|---|---|---|
| THD（1 kHz） | 0.0023 %（−92.6 dBc） | 0.0080 %（−82.0 dBc） |
| 9 kHz / 14 kHz 混叠残留 | 零 | 零 |
| CPU（45 s 音频） | 5.09 ms（0.011 % 单核） | 298.9 ms（0.66 % 单核） |

质量基本打平（都在 16 位量化噪声量级，ASR 无感），性能差 59 倍但绝对值都可忽略。**决定因素是确定性**：

1. `pw` 的质量由系统级 `resample.quality`（默认 4，范围 0–14）决定，且该配置在 `~/.config/pipewire/` 里可被用户改动，PipeWire 升级也可能改变映射——质量会在无人察觉时漂移。
2. 转换发生在 `pipewire-pulse` 进程内（`pw-top` 全程未出现 `audioresample` 节点），不在我们的观测范围内，无法单测、无法按任务设参。
3. `resample.prefill` 默认 `true`，启动会预填静音抹平瞬态，这段静默直接计入首帧延迟，按键即说场景下是纯损耗。

`pw` **4.0.0 不实现**：`resampler:"pw"` 一律返回 1002（INVALID_CONFIG），不静默降级为 `sw`——静默降级会让宿主以为自己在用另一条链路，事后无法归因。保留该枚举值只为了将来若真有硬约束（宿主锁定 `resample.quality` 且禁止链接 soxr）时不必改 schema。真要启用须同时满足：`resample.quality ≥ 10`、`resample.prefill=false`，并在 `stats` 上报协商结果。

实现上格式协商仍收成一个函数 `negotiate_format()`，`16000` 不得散落在调用点——这条不因结论落地而取消，它是切换成本的对冲。

### 10.3 已冻结的命名

控制命令统一用“麦克风开关”语义：`qwen_capture_begin` / `qwen_capture_end`，失焦暂停用 `set_active(0/1)`。不用 `attach` / `detach`——那组词容易被理解成“接到某个对象上”，与实际语义（开麦/关麦）不符。

## 11. 落地顺序与验收

| 阶段 | 内容 | 门禁 |
|---|---|---|
| P1 契约层 | ABI 收敛到 7、`dispatch`/`snapshot` 上线、旧符号内部转发 | 3.0.6 的 82 项 CI 全过（行为等价）；schema 单测 |
| P2 数据面 | ring 迁到采集层；**帧长归 ASR（内部聚合 + 首帧直发）**；`feed_pcm` 放开为任意长度；帧守恒断言 | 帧守恒恒等；`preroll_exact_320`；首字 p50 ≤ 410 ms；聚合前后 A/B 对比数据 |
| P3 三层锁 | 租约、墙钟、松开检测下沉、停喂阀门 | 四个场景用例全过 |
| P4 清理 | 删旧符号、删 `struct_size`、出 `.so.4` 包 | `verify.sh` 通过；3.0.6 包保留作回滚，不做 shim |

P3 四个关键用例：

| 用例 | 注入 | 期望 |
|---|---|---|
| `lease_expiry_mid_task` | 停发 `lease`，等 4.5 s | 3 s 只观察不杀；4.5 s 硬到期收尾；文本不丢；close 计数 1；阀门关闭；6 s 内回 idle |
| `wallclock_floor` | 持续喂、不发 stop，`max_task_ms` 调到 60 s | 先发残尾再 `finishing`，宽限内收到 `task-finished` 即正常结束；超时才 `1013` |
| `keyup_in_modal` | 录音中弹模态框吞 Qt `keyRelease` | 抓取层仍收到 → `stop` 正常 |
| `snapshot_loss` | 丢弃 `seq=5,6` | UI 发 `sync`；文本不丢；`committed_total` 一致 |

性能门槛（P2 结束复测）：

| 指标 | 3.0.6 基线 | 4.0 目标 |
|---|---|---|
| 首字 p50 | 397.1 ms | ≤ 410 ms |
| `RTF(local)` | 0.00035–0.00039 | ≤ 0.0005 |
| 单帧 `feed` p99 | 96.9–115.0 µs | ≤ 120 µs |
| 1 h 浸泡 | 291/291 成功 | 同口径不退化 |

## 12. 风险

| 风险 | 影响 | 处置 |
|---|---|---|
| `FINISHING` 期两个计时器同时判死 | 任务提前失败 | `idle` 停表 + `tail_deadline` 1500 ms，单测钉住 |
| T0 挂但进程活着 | 最多 3 s 音频计费 | 租约 + 墙钟；显式取舍 |
| 快照随句数增长 | 流量 O(n²) | `committed_total` 计数 + 窗口 + 2 KB 预算 |
| ring 溢出瞬态 | 开头丢字 | 1024 ms + 丢最旧 + `dropped_bytes` 可观测 |
| pre-roll 不足 320 ms | 开头缺一点点 | `r = max(r, w-320ms)` 夹住，少给不给错 |
| 聚合引入额外等待 | 首字回退 100 ms 量级 | 首帧直发；`aggregate` 开关可即时降级 |
| 格式转换质量漂移（仅 `pw` 路径） | 识别准确率下降但不报错 | 基准测试已验证 `sw` 达标；`pw` 标 experimental 且需锁定 `resample.quality ≥ 10`；`negotiate_format()` 收口以便切换 |
| 连续任务抢读指针 | 上一句尾巴混进下一句 | 新任务立即接管，旧任务从 `held_backlog` 取完 |
| PipeWire 版本碎片 | 采集层行为不一致 | CI 用 null sink 覆盖 0.3.x 主流版本 |

## 13. 已决与遗留（不影响已冻结合同）

上一版这里有两条未定。v1.2 之后格式转换**已决为 `sw`**（§13.1）；v1.5 之后半帧 flush **已决为直发**（§13.2，实测通过）。两者都不改变任何函数签名或 schema。

### 13.1 格式转换走 PipeWire 还是自研 —— 已决

| 项 | 状态 |
|---|---|
| 输出契约 | **已冻结**：16 kHz / mono / S16_LE |
| 实现路径 | **已定：`sw`**（vendored soxr，`SOXR_HQ`） |
| 备选 | `pw` 4.0.0 **不实现**，`resampler:"pw"` 返回 1002 |
| 决定依据 | 《重采样基准测试报告》：质量打平（THD 0.0023 % vs 0.0080 %，混叠双方均为零），CPU 差 59 倍但都可忽略；决定性因素是 `pw` 的质量由系统 `resample.quality` 与 `pipewire-pulse` 实现决定，不受我们控制 |
| 对已冻结合同的影响 | 无。只影响采集层内部与 `stats.resampler` 字段值 |
| 切换点 | `negotiate_format()` 收成一个函数，`16000` 不得散落在调用点 |

### 13.2 聚合层的半帧 flush

`feed_pcm` 放开为任意偶数字节后，`stop` 时缓冲里必有不足一帧的尾巴，处置只有三种：

| 选项 | 后果 | 结论 |
|---|---|---|
| 直发 | 多一次变长上行，服务端需接受变长 chunk | **已决（v1.5 实测通过）** |
| 丢弃 | 最后一个词可能被切掉半个音节；也要多一个 `tail_dropped_bytes` 字段 | 备选，不做 |
| 补零到整帧 | 灌静音进识别流，触发 VAD 断句与计费，违反 §4.5 | 否决 |

**实测记录（2026-12-06，`tools/proto_probe/proto_probe.py`，`tests/data/speech_16k.raw` 前 5 s，实时节奏上行）**

| 组 | 上行方式 | 文本 | 首字 ms |
|---|---|---|---|
| A | 100 ms 整块，无尾 | 今天下午3点我们开一个短会主要讨论新版本的上线。 | 517 |
| B | 61 ms 块（1952 B）+ 59 ms 残尾（1888 B） | 与 A **逐字一致**（23 字全同） | 483 |
| D | 61 ms 块，正文 4800 ms + 200 ms 尾 | …主要讨论新版本的上线。 | 475 |
| E | 61 ms 块，正文 4800 ms，**丢弃** 200 ms 尾 | …主要讨论新版本的上。 | 481 |

三条推论：

1. **非整块 append 被接受**：B 的块长 61 ms 与 A 的整百 ms 完全不对齐，服务端无 `task-failed`，文本与 A 一字不差。顺带说明 42 ms 这样的"行内短块"也没问题。
2. **残尾直发有效且必要**：D 与 E 只差那 200 ms，E 丢了结尾的"线"，D 完整——说明尾巴不是被静默吞掉，而是真的进了识别。
3. 首字延迟不受切块方式影响（475–517 ms 区间，属正常抖动），变长块不会拖慢首字。

因此 §4.5 的"来多少发多少"从首帧一路成立到末帧，采集层与聚合层都不需要再为对齐做任何攒块；`stats` 也不引入 `tail_dropped_bytes`。这条结论若将来被服务端策略变更推翻，回退路径仍是丢弃 + 该字段，schema 预留位置不写死。

## 14. 端到端实测（v1.6）

四层证据，从协议到设备：

| 层 | 环境 | 结果 |
|---|---|---|
| 云端线协议 | 真 DashScope，`tools/proto_probe` | 变长块与残尾均被接受；D/E 对照证明尾巴进识别（§13.2） |
| ABI + 会话层 | 本地 mock WS，`tests/abi4_smoke.c` | 25 项断言全过：建链→streaming→喂帧→stop→idle 且 `ended_seq>0`、末句进 `committed_tail`、租约 500 ms 到点 1012 且补 idle 帧、`sync` 立即推帧 |
| 文件端到端 | 真云端，`tests/e2e_cloud.c` 实时喂 5 s | 文本 `今天下午3点我们开一个短会，主要讨论新版本的上线。`，与探针 A/B 组逐字一致 |
| 真设备链路 | PW 麦克风 → `qwen-capture` → `qwen-asr` → 真云端 | 结构全通（见下），文本为空——麦克风侧没有输入 |

文件端到端的快照序列（14 帧）：

| 指标 | 值 |
|---|---|
| `seq` | 1…14，严格递增 |
| 状态序列 | starting → streaming → finishing → idle |
| 末帧 `ended_seq` / `committed_total` | 14 / 1 |
| 最大帧字节 | 269 B（远低于 2048 预算） |
| `committed_tail` | `今天下午3点我们开一个短会，主要讨论新版本的上线。` |

真设备链路（8 s，播放器放音代替人说话）：

| 指标 | 值 |
|---|---|
| `fed_bytes` | 255,432（≈7.98 s，48k 单声道经 soxr 降到 16k） |
| `dropped_bytes` / `xruns` | 0 / 0 |
| 协商 | `neg_rate=48000`、`neg_channels=1` |
| ASR 快照 | 25 帧，状态序列同上，5 句但文本全空 |

文本为空的原因在设备侧，不在链路：麦克风（DM30）实录 RMS 只有 5.9–24，峰值 97–324，属于无声。扬声器音量 40%、麦克风 100%，但两者之间没有可用的声耦合。**这条链路的正确性已由状态机、字节守恒与云端返回证明，剩下只有"真人说话"这一项输入。**

## 附录 A：被否决的选项

| 选项 | 否决理由 |
|---|---|
| 音频塞进 JSON | +33% 体积；帧长契约退化；热路径多一次编码 |
| 内核做 pre-roll | pre-roll 归宿主/采集层；内核只接受整帧 |
| UI↔ASR 乒乓 | 同进程无意义；跨进程有 EOF 与租约 |
| 心跳 + 看门狗（一次丢拍即杀） | 会在一句话中间砍断；失败语义是收尾 |
| “2 s 无 feed 即隐式 stop” | 只适用 UI 门控；直通下是死代码 |
| 常驻 supervisor 线程 | 多一个要保活的实体 |
| B-门控（跨进程搬音频） | 5.33 ms 节拍下唤醒抖动变 xrun |
| 独立 `configure` 命令 | 给回执丢失与跨任务污染开两扇门 |
| 兼容 shim（保留 `.so.3` 符号） | 两套 ABI 同时活着，测试矩阵翻倍 |
| **采集层并进 `libqwen_asr.so.4`** | `DT_NEEDED` 硬链 PipeWire，无 PipeWire 环境 `dlopen` 失败；符号表 7+8 混在一张表里，破坏 ABI 叙事；两者发版节奏不同；feature 构建会出现同 soname 双符号集 |

## 附录 B：图源码（给 AI 读）

```mermaid
flowchart TB
  subgraph L1["输入层（非本库）"]
    E["evdev/libinput 抓取<br/>down/up 不受焦点影响"]
    M["PipeWire 麦克风 capture<br/>常开·不独占·quantum 5.33ms"]
  end
  subgraph L2["T0 主线程（Qt 事件循环）"]
    K["按键语义<br/>按下→start 松开→stop ESC→cancel"]
    C["命令信封 JSON<br/>start/stop/cancel/sync + lease"]
    R["渲染与上屏<br/>composing / committed 差量 / ended"]
  end
  subgraph L3["T2 PipeWire RT（data-loop 创建）"]
    P["process 回调：只 memcpy"]
    G["ring 512ms / pre-roll 320ms"]
  end
  subgraph L4["T1 工作线程（会话 owner, tokio worker_threads=2）"]
    D["dispatch / 五状态机<br/>cfg 增量合并 · 租约 TTL 3s"]
    Q["drain→整帧对齐→soxr→feed_pcm"]
    W["WS 收发"]
    S["快照组装：单一取样点，seq 递增"]
  end
  X["云 DashScope wss<br/>qwen-audio-3.1-asr-flash-message"]
  E-->K
  K-->C
  C-->D
  M-->P
  P-->G
  G-->Q
  Q-->W
  W-->X
  D--"事件"-->S
  S--"snapshot ≤2KB, seq"-->R
```

```mermaid
sequenceDiagram
  participant UI as UI / T0
  participant CO as core / T1
  participant CL as 云
  UI->>CO: start{cfg}
  CO->>CL: run-task
  CL-->>CO: task-started
  CO-->>UI: snapshot seq=2 streaming
  CL-->>CO: partial ×N
  CO-->>UI: snapshot seq=3..N composing
  UI->>CO: stop{task}
  CO-->>UI: snapshot finishing
  CO->>CL: finish-task
  CL-->>CO: final
  CO-->>UI: snapshot idle ended_seq=1
  Note over CO: 租约硬到期(4.5s)：flush→finish-task→finishing→停止接受 feed
  CO-->>UI: snapshot last_error{1012} ended_seq
```

## 附录 C：与 3.0.6 的差异

| 维度 | 3.0.6 | 4.0 |
|---|---|---|
| 对外符号 | 21 个（`qwen_asr_session_*`） | 7 个（`qwen_asr_*`） |
| 参数面 | 多个 setter + `struct_size` 版本化 | 一个 `dispatch` + JSON 增量合并 |
| 事件面 | 8 类事件 + 结构化回调 | 一种 `snapshot` + 三个单调计数 |
| 回调注册 | 独立 setter | 并入 `create` |
| 诊断 | `get_stats` 出结构体 | `qwen_asr_stats` 出 JSON |
| 缓冲 | 会话内排队（`TARGET_QUEUE_MS=20_000`） | ring 在采集层，1024 ms 定容，直通 |
| 保活 | `idle` + `tail` 两个计时器 | 再加租约与墙钟，`FINISHING` 期 `idle` 停表 |
| 取消 | `session_cancel` | `dispatch{op:"cancel"}`，`ended_seq` 保持 0 |
| 音频契约 | 100/128/160/192 整帧 | 不变（继承） |
| 采集 | 宿主自备 | 可选 `libqwen_capture`，ASR 库不链 PipeWire |
