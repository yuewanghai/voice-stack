# 声流 4.0 现状：流水线与状态机

**口径**：本文按 2026-12-07 的工作树代码核对（`abi_v4.rs`、`qwen-capture/lib.rs`、`ring.rs`、`pw_shim.c`、`state.rs`），描述的是**代码实际行为**，不是文档设想。与 v1.6 文档不一致的地方单列在最后一节。

**v1.19 租约加固**：软 TTL 3 s 只置 `lease_suspect` 并继续上行；3–4.5 s 观察窗内续租恢复则清位、`late_count+1`，不丢当前句；硬 TTL 4.5 s 才 flush+`FinishTask{tail}`+`finishing`+`1012`，收尾宽限 1.5 s，总上限 6 s。库内 `lease-watchdog` 250 ms 一跳，宿主完全不调用库也能收尾；`Reset` 仍依赖会话线程。`stats` 增 `lease_suspect`/`lease_late_count`/`lease_hard_count`。故障注入 `sent_frames` 8→16→24→31→36 后持平；矩阵 `lease` 用软硬语义，14/14。

**v1.18 已落地的 4.1 项**：快照总线改多订阅（≤4，主回调 1 号，新增 `qwen_asr_subscribe`/`unsubscribe`）；`input_rate` 非 16000 在 `start` 返回 `1002`；`stats.rtt_ms` 记 Ping→Pong 时差；`snapshot_commit_tail` 1–4 生效；版本串 `4.1.0`。矩阵 `subs_rate`、`leaseaudio` 通过，14/14。停租故障注入：`sent_frames` 8→16→23 后持平，采集层收到 `1012/1003` 自动关麦。

**v1.17 已落地的 P0**：`feed_pcm` 多帧改单条 `FeedFrames` 批命令（整批进/整批拒、拒绝回滚聚合器）；`stop` 残尾改 `FinishTask{tail}`；`end` 的 tail 窗口内 `active` 必须为 1。矩阵新增 `startedge`（task-started 延迟 300 ms 下 stop/cancel/destroy）。

<img src="diagrams/stack40v4-pipeline-state.svg" alt="4.0 当前流水线与状态机">

## 1. 五段链路，本仓库占三段

| 段 | 实体 | 当前状态 |
|---|---|---|
| T0 UI / 宿主 | 宿主进程（另一套代码） | 本仓库**没有实现**，只有 `qwen_asr.h` / `qwen_capture.h` 两份契约 |
| 采集层 | `libqwen_capture.so.1`（8 符号）+ `.a` | 已落地，真机 Pipeline 跑通（48k mono、`xruns=0`） |
| ASR 核心 | `libqwen_asr.so.4`（9 符号） | 已落地，mock 25 项 + 真云端端到端通过 |
| 会话层 | `session/`（tokio） | 复用 3.0.6，已接 4.0 ABI |
| 云端 | `qwen-audio-3.1-asr-flash-message` | 外部依赖，协议已对齐 |

## 2. 模块内部组成

### 采集层（4 个部件 + 1 个线程）

| 部件 | 职责 | 关键事实 |
|---|---|---|
| `pw/pw_shim.c` | 自建 `pw_thread_loop` + `pw_stream`；`on_process` 里 dequeue → 校验 F32 → 回调 → queue | 请求 `F32 / mono / rate=0`；协商率写 atomic，`begin` 侧轮询等它 |
| `src/pw.rs` | 首次回调或换采样率时建 soxr（HQ=4），f32→i16 饱和截断，写 ring | `diag`：`rc_err / zero_out / clipped / cb / frames_in / frames_max`；`zero_out` 是 HQ 成簇吐出的固有节律，不是错误 |
| `src/ring.rs` | 16384 个 i16 = 32768 B = 1024 ms，SPSC | `w`、`r` 两个 u64 同轴单调，`mod N` 只在取址最后一步；溢出由生产者 CAS 推进 `r` |
| `src/lib.rs` | 8 个导出；`begin` 编排；drain 线程 | `begin`：`dlsym feed` → 开麦 → 等协商 ≤300 ms → `seek_preroll(320 ms)` → `state=1` → 起 drain |
| drain 线程 | `peek(2048)` → `feed_pcm` → `rc==0` 才 `commit` | `rc∈{1003,1012,1014}` 且已喂过帧 → 止损关麦；`ring_ms` 内无成功喂帧也关麦 |

### ASR 核心（4 个部件 + 2 类线程）

| 部件 | 职责 | 关键事实 |
|---|---|---|
| `abi_v4` | 7 个导出；命令分发；快照状态机；租约与墙钟 | `dispatch` 六命令：`start / stop / cancel / lease / sync / config`；`feed_pcm` 校验偶数字节 2–65536 |
| `agg.rs` | 把任意偶数字节切成 `uplink_frame_ms` 整帧 | `frame_bytes_for_ms(ms) = ms*32`，合法 `{100,128,160,192}`；`take_tail` 返回残尾 |
| `Sink` + pusher 线程 | 快照组装与推送 | ≤2 KB 预算；`seq` 单调；10 ms 轮询 / 20 ms 合并 / 500 ms 心跳；`level` 只在状态帧与心跳帧 |
| `session/` | 握手、任务迁移、上行队列、下行解析、ping/pong、重连 | 全局 tokio multi-thread（**默认核数**）；上行队列 64 |
| `protocol.rs` / `connection.rs` | 报文与传输 | `run-task / continue-task / finish-task`；wss + Bearer；401/403 不重连 |

## 3. ASR 快照状态机（五态）

```mermaid
stateDiagram-v2
    [*] --> idle
    idle --> starting: start（idle/failed 可入）
    starting --> streaming: task-started
    starting --> failed: task-failed / 1007
    streaming --> finishing: stop（先发残尾）
    streaming --> failed: task-failed
    finishing --> idle: task-finished
    failed --> starting: 再 start
    starting --> idle: cancel
    streaming --> idle: cancel / 1012 / 1013
    finishing --> idle: cancel / 1012 / 1013
```

| 迁移 | 触发 | 来源 | 备注 |
|---|---|---|---|
| idle → starting | `dispatch start` | 仅 `idle` / `failed` 可入 | 其它状态返 1003 |
| starting → streaming | `AsrEvent::TaskStarted` | 云端 | `state_seq+1` |
| streaming → finishing | `dispatch stop` | UI | 先 `Agg.take_tail()` 发残尾，再投 `FinishTask` |
| finishing → idle | `TaskFinished` | 云端 | `ended_seq = 本帧 seq`，UI 只认领一次 |
| starting/streaming → failed | `TaskFailed` / `ConnectionLost` | 云端 / 网络 | 1007 = 连接丢失 |
| failed → starting | `dispatch start` | UI | 允许失败后重试 |
| 任意活跃态 → finishing | 租约硬到期 1012 | 看门狗 | 先 flush+`FinishTask{tail}`，再改 `finishing`，**补一帧快照**；1.5 s 内等 `task-finished`，超时 `Reset` 回 idle |
| 任意活跃态 → idle | `cancel` | UI | 走 `Reset`；`cancel` 清 `last_error` |
| starting/streaming → starting | `Reconnected` | 网络 | 重连后重新握手 |

看门狗的两个细节，决定了“UI 挂了会不会一直计费”：

1. **是懒判定，不是定时器**。只在 `dispatch` 与 `feed_pcm` 入口各查一次，没有独立巡检线程。
2. 因此真正兜底的是采集层的 drain 线程——它每 2–5 ms 调一次 `feed_pcm`，UI 死了租约仍会在 TTL 到点时被打掉。若采集层也死了，就没有音频上行，费用随之停止。

## 4. 采集层运行时（二态 + 三个门控）

| 状态 | 进入条件 | 退出条件 |
|---|---|---|
| `state=0`（idle） | `create` 后默认；`end` | `begin` 全流程走通 |
| `state=1`（running） | 协商拿到 rate、`preroll` 定位完、drain 已起 | `end`；drain 止损（1014 / 喂帧超 `ring_ms`） |

独立于状态的三个标记：

- `recording`：是否正在开麦，`begin` 末尾置 true，`end` 开头置 false；
- `active`：UI 门控，`set_active(0/1)`。为 0 时回调直接丢并计入 `dropped_bytes`；
- `task`：当前任务名（`begin` 传入，空串等价 `default`，截断 63 字节）。

`stats.active` 只表示门控，不代表在录音；录音看 `stream_state`，而它只有 `running / idle` 两个值。

## 5. 一次按键的 7 步

1. UI `dispatch{"cmd":"start","task":{"name":"t7"},"lease_ms":3000}`；
2. UI `capture.begin("t7")`：`dlsym` 解析 `feed` → 开麦 → 等协商 → preroll → `state=1` → 起 drain；
3. 设备按原生率吐 F32 → soxr 降 16k → i16 → 写 ring；
4. drain：`peek(2048)` → `feed_pcm` → `rc==0` 才 `commit`；
5. `Agg` 攒够 128 ms 投一帧进会话队列（容量 64）→ 二进制发云端；
6. `result-generated` → `AsrEvent` → `Sink` 更新 `composing` / `committed_tail` → pusher 每 20 ms 合并推快照；
7. 松键：UI `stop`（残尾直发 + `FinishTask`）与 `capture.end()`（停 drain + 关麦）各自独立下发，互不等待。

## 6. 三处“文档比代码严”，以及尚未落地项

| 项 | 文档 | 代码 |
|---|---|---|
| tokio 线程数 | 钉死 `worker_threads=2` | `new_multi_thread()`，默认核数 |
| 快照组装线程 | T1 单点组装 | 独立 pusher 线程（`seq` 仍单锁递增，正确性无碍） |
| 采集 `stream_state` | 曾按多态描述 | 实际只有 `running / idle` |

**v1.9 已收敛**（详见定稿方案 §7.1）：`stats` 的 `in_ring_frames`/`preroll_frames` 已是真实值、采集 `dropped_bytes` 统一 16k 字节、任务级鉴权三键拦截、2002/1014 有返回路径、`snapshot_push_min_ms`/`snapshot_heartbeat_ms` 生效、drain 线程失败回滚、快照回调串行化。仍未落地：多订阅、`feed_pcm` 采样率校验、`rtt_ms`、`snapshot_commit_tail`（都需要动 ABI 或快照模型，留 4.1）。
