---
status: current
version: 5.0.0-alpha.1
verified_commit: 31e29fb
scope: src/asr
owner: voice-stack
---

# ASR 会话核心（src/asr）

本文是 `qwen-asr-core` 在 voice-stack 5.0 中的唯一权威说明。它描述库的边界、C ABI、线程模型、状态机、租约、快照、错误码与验收口径。旧版《4.0 定稿方案》《开发指导》《现状-流水线与状态机》已归档，只在追溯历史时使用。

## 1. 定位

`src/asr` 把一个 **DashScope 实时 ASR 会话**封装成可被 C/C++/Qt 调用的动态库：

- 输入：宿主按任意偶数字节切块的 PCM（默认 16 kHz / mono / S16_LE）。
- 控制：一条 `dispatch(JSON)` 命令面。
- 输出：一条 `snapshot_cb(JSON)` 快照流，不是增量 diff。
- 依赖：不链接 PipeWire、不打开麦克风、不依赖 Qt；只依赖 Rust 运行时、tokio-tungstenite 与 vendored soxr。
- 所有权：不持有采集层；采集层反过来只把本库句柄当裸指针使用。

**非目标**：设备采集、VAD 切句、输入法 preedit 渲染、文本上屏策略、按键监听。这些属于 capture 或 UI。

## 2. 目录

```text
src/asr/
├── include/qwen_asr.h       # 唯一公共头文件，9 个导出符号
├── src/
│   ├── abi_v4.rs            # C ABI、租约看门狗、dispatch/feed
│   ├── abi_v4_snapshot.rs   # SnapState/Sink/快照 JSON 组装（2048 B 预算）
│   ├── abi.rs               # 旧 ABI 兼容实现（非 5.0 主路径）
│   ├── config.rs            # 配置解析、默认值、队列容量
│   ├── session/             # 连接、任务、音频、入站、保活、故障
│   ├── input/               # SOXR 重采样（输入格式不是 16k 时）
│   └── tests/               # 单测：pure/e2e/transport/keepalive/task；abi-v4 下跑 pure/e2e/transport
├── examples/                # C 探针
├── tests/                   # abi4_smoke.c、e2e_cloud.c
├── tools/                   # 真云验收、黑盒、压测、mock
└── third_party/soxr/        # vendored，构建期静态链入
```

## 3. 公共 ABI

头文件：`src/asr/include/qwen_asr.h`。ABI 主版本 `QWEN_ASR_ABI_VERSION = 4`，SONAME `libqwen_asr.so.4`。产品版本与 ABI 分离：5.0 不改 ABI，因此 SONAME 不变。

| 符号 | 作用 | 线程 |
| --- | --- | --- |
| `qwen_asr_version` | 返回产品版本字符串，静态存储 | 任意 |
| `qwen_asr_abi_version` | 返回 ABI 主版本，必须与宏一致 | 任意 |
| `qwen_asr_create` | 创建会话，绑定快照/日志回调 | 任意单一线程 |
| `qwen_asr_destroy` | 停止接收、收尾、join 看门狗、释放 | 任意，但**不得在 UI 线程** |
| `qwen_asr_dispatch` | 唯一控制入口，JSON 命令 | T0 主线程 |
| `qwen_asr_feed_pcm` | 唯一数据入口，裸 PCM | T1 工作线程，串行 |
| `qwen_asr_stats` | 读统计 JSON，可先探长度 | 任意（内部加锁） |
| `qwen_asr_subscribe` | 新增快照订阅者，id 2–4 | 任意单一线程 |
| `qwen_asr_unsubscribe` | 注销订阅者，1 号不可注销 | 任意单一线程 |

**为什么只有 9 个符号**：配置、任务控制、续租全部收进 `dispatch` 的 JSON；音频永远不走 JSON。这样 ABI 面稳定，新增配置不需要加符号。

### 3.1 句柄与写者

- 一个句柄**同一时刻只有一个任务、一个 writer**。`dispatch` 与 `feed_pcm` 在内部串行化。
- 多订阅者（最多 4 个，含 create 的主回调）只广播**同一份快照**，不是多任务、不是多 writer。
- 同一句柄的 `feed_pcm` 并发调用是未定义行为；调用方必须保证串行。

## 4. 线程模型

```text
T0  UI / 主线程
    create / dispatch / subscribe / unsubscribe / stats
    只做本地校验与投递，不等网络；p99 目标 < 20 µs

T1  工作线程
    feed_pcm、任务状态推进、上行、入站、快照回调
    回调串行；回调内不得 destroy、不得长时间阻塞

W   租约看门狗
    250 ms 一跳；软到期只告警，硬到期执行收尾
    独立于 T1，避免 T1 卡住时租约失效却无人处理

PW  PipeWire 线程（采集层内部）
    实时回调；不进入 ASR；通过 feed_pcm 把音频交给 T1
```

关键约束：

1. `create` 的 `snapshot_cb` 必须非 NULL；回调里只能拷贝，不能持有指针。
2. `destroy` 会等 T1 与看门狗退出，上限约 1.5 s；UI 退出路径必须放后台线程，或先 `cancel`。
3. `feed_pcm` 返回非 0 时，库**确实没有消费**这段数据；调用方只有在返回 0 时才能推进读指针。
4. `dispatch` 的返回 0 只表示“命令已接受”，不表示“已生效”；效果以快照为准。

## 5. 运行时流水线

![ASR 运行时流水线](../diagrams/asr-pipeline.svg)

对应的 Mermaid 源（供 AI 阅读，不参与渲染）：

```mermaid
flowchart LR
  A[Fcitx5 / VoiceSessionController] -->|dispatch start/stop/lease| B[ASR T0 命令队列]
  C[PipeWire capture] -->|feed_pcm 任意偶数字节| D[ASR T1 聚合/上行队列]
  B --> D
  D -->|WebSocket 128ms 帧| E[DashScope ASR]
  E -->|partial / final / task-finished| F[T1 入站与快照聚合]
  F -->|snapshot_cb 完整 JSON| A
```

阶段说明：

1. **start**：T0 校验 JSON，投递命令；T1 建立 WebSocket、发 `run-task`，进入 `starting`。
2. **首帧**：任务第一块音频不参与聚合，来多少上行多少，避免首字多等一个 `uplink_frame_ms`。
3. **streaming**：T1 把 `feed_pcm` 的任意偶数字节累积成 100/128/160/192 ms 帧，按队列水位上行；首帧之外，不足一帧的残尾留到下一次。
4. **partial/final**：入站事件进入快照聚合；`composing` 只保留当前句，`committed_tail` 保留最近 1–4 句。
5. **prewarm（可选）**：只建 WebSocket、保持 `Connected + Idle`，不发 `run-task`、不上抛事件；`start` 到达后在已有链路上发 `run-task`。库级实测 `prewarm → start → streaming` 约 65 ms（与冷启动 297 ms 对比）。
   - 5.0 UI 的 A/B/C 三槽每槽一个独立 `qwen_asr` 句柄、一条 WebSocket；空闲槽 `prewarm`，`canStartOverlap()` 只认真实 `prewarm_ready`。
   - capture 的 `end_async` 只影响采集侧；ASR 侧仍是“收到 `stop` 才 `finish-task`”。UI 在 tail 完成后补旧槽 `stop`；新会话接管时旧槽立即 `stop`，优先保第二段开头。
   - 不要为了“保活”给 ASR 预发 `run-task` 后持续喂静音：这会占用任务态槽、增加流量，并让 `prewarm_ready` 语义失效。
6. **stop**：先取残尾，发 `finish-task`，进入 `finishing`；1.5 s 内等 `task-finished`，超时 Reset 回 idle。
7. **快照**：每次状态/文本变化标脏，按 20 ms 最小间隔合并推送；500 ms 心跳保证 UI 不饿死。

## 6. 状态机

![ASR 状态机](../diagrams/asr-state.svg)

```mermaid
stateDiagram-v2
  [*] --> Idle
  Idle --> Starting: dispatch start
  Starting --> Streaming: TaskStarted
  Starting --> Finishing: stop / cancel
  Starting --> Failed: auth / network / task-failed / start-timeout
  Streaming --> Finishing: stop / cancel / wallclock / lease hard
  Streaming --> Failed: task-failed / connection-lost / auth
  Finishing --> Idle: task-finished
  Finishing --> Idle: finish grace 1.5s / lease close reset
  Finishing --> Failed: task-failed
  Failed --> Idle: cancel / local reconciliation
  Idle --> Idle: stop / cancel (no-op, 0)
```

| 当前态 | 事件 | 下一态 | 说明 |
| --- | --- | --- | --- |
| `idle` | `start` | `starting` | 只允许在 idle 发 start；其他态返回 1003 |
| `starting` | `TaskStarted` | `streaming` | 云端任务已建立 |
| `starting` | `stop` / `cancel` | `finishing` | 命令接受，未开始的音频不承诺被识别 |
| `starting` | 鉴权/网络/任务失败/15 s 超时 | `failed` | 具体错误见快照 `last_error` |
| `streaming` | `stop` | `finishing` | 先 flush 残尾，再 finish-task |
| `streaming` | `cancel` | `finishing` | 丢弃未发送音频，尽快收尾 |
| `streaming` | 墙钟 300 s | `finishing` | `last_error.code=1013` |
| `streaming` | 租约硬到期 | `finishing` | `last_error.code=1012` |
| `streaming` | `TaskFailed` / `ConnectionLost` | `failed` | `1008` / `1007` |
| `finishing` | `TaskFinished` | `idle` | `ended_seq` 标记结束帧 |
| `finishing` | 1.5 s 宽限到期 | `idle` | 发 Reset 关链，不保证有 final |
| `failed` | `cancel` | `idle` | 清错；UI 可重新 create/start |

状态语义要点：

- `stream_state` 只有 `running/idle` 是采集层视角；ASR 快照的 `state` 是五态。两者不是同一套状态，不能互相替代。
- `stats.active` 在 `end` 后仍可能为 1，这是已知歧义；UI 不得用它判断“任务是否结束”，应看快照 `state` 与 `last_error`。
- `finishing` 期间**不再判租约**：松键后宿主停止续租是正常行为。

## 7. 命令面

`dispatch` 只接受以下命令（v4 命令面；5.0 增补 `prewarm`，不加符号、不改 ABI 版本）：

| 命令 | 语义 | 约束 |
| --- | --- | --- |
| `{"cmd":"prewarm"}` | 只握手、不 run-task | 仅 idle；需 `prewarm_connection=true`；用于三槽池热备，成功后 `stats.prewarm_ready=1` |
| `{"cmd":"start","task":{"name":"..."},"lease_ms":3000}` | 启动任务 | 仅 idle；`lease_ms` 500–10000 |
| `{"cmd":"stop"}` | 正常收尾，flush 残尾 | idle 返回 0；不重复报错 |
| `{"cmd":"cancel"}` | 取消，尽快停 | idle 返回 0 |
| `{"cmd":"lease"}` | 续租 | UI 每 1 s 一次；软 TTL 内有效 |
| `{"cmd":"sync"}` | 立即推一帧快照 | 幂等；丢帧/重连后重同步 |
| `{"cmd":"config","cfg":{...}}` | 热更任务级配置 | 仅 idle；鉴权字段不可热换 |

返回值：`0` 接受；`1002` 命令体非法；`1003` 当前状态不接受；`1004` 命令队列满；`1005` 销毁中。字段级错误通过 `log_cb` 的 `{"field","got","expect"}` 明细上报。

### 7.1 关键默认值

| 配置 | 默认 | 范围/说明 |
| --- | --- | --- |
| `api_key` / `endpoint` | 空 | create 可成功；start 缺 key 返回 1006 |
| `intermediate_result_enabled` | `true` | 语音输入需要 partial；关闭后只能等 final |
| `audio_frame_ms` | `128` | 100/128/160/192；非法回落 128 |
| `send_audio_before_task_started` | `true` | `run-task` 后、`task-started` 前的音频直接上行；服务端会缓冲。capture 自适应 pre 首帧可能是 64/128/192 ms，因此该开关在 128 ms 产品档也有实际收益（协议实测首字中位约省 55 ms） |
| `queue_capacity` | 128 ms 下约 156 帧 | 约 20 s 音频；`DropOldest` |
| `ping_interval_ms` | 30000 | 0 关闭；服务端约 61–66 s 空闲回收 |
| `pong_timeout_ms` | 15000 | 必须 ≤ ping 间隔 |
| `send_timeout_ms` | 3000 | 本端写阻塞上界 |
| `idle_timeout_ms` | 3000 | 有音频在途时按 2× 判活 |
| `tail_frames` | 0 | 0–8；开启后收尾最多再补 N 帧 |
| `flush_batch_frames` | 16 | 4–64；启动期每批上限 |
| `flush_backlog_frames` | 0 | 0 = 不限速；>0 才按倍率节流 |

启动期的两条时序约定：

- `starting_deadline` 在发送 `run-task` 之前设置，发送耗时与等待 `task-started` 共享 `task_started_timeout_ms`；发送失败时清掉 deadline。
- `TaskStarted` 事件在启动缓冲 flush 之前发给宿主，表示“云端任务已建立”；`task_announced` 仍要等 flush 成功后才置位，因为它是启动期唯一续跑资格的判据。
| `snapshot_commit_tail` | 4 | 1–4；快照保留最近句数 |
| `snapshot_push_min_ms` | 20 | 5–200；快照合并窗口 |
| `snapshot_heartbeat_ms` | 500 | 100–5000 |
| `lease_ttl_ms` | 3000 | 500–10000；start 的 `lease_ms` 覆盖全局 |
| `max_task_ms` | 300000 | 60000–600000；墙钟兜底 |
| `prewarm_connection` | `false` | `true` 时 `prewarm` 才真正建链；UI 三槽后端显式打开 |

## 8. 快照契约

快照是**完整状态**，不是增量。字段固定如下：

```json
{
  "v": 1,
  "seq": 42,
  "task": "default",
  "state": "streaming",
  "state_seq": 3,
  "committed_total": 2,
  "ended_seq": 0,
  "last_error": null,
  "level": 1,
  "composing": {"sid": 7, "text": "正在识别"},
  "committed_tail": [
    {"sid": 5, "text": "上一句。"},
    {"sid": 6, "text": "这一句。"}
  ],
  "truncated": false
}
```

| 字段 | 含义 | UI 用法 |
| --- | --- | --- |
| `seq` | 快照序号，单调递增 | 去重；收到旧 seq 直接丢 |
| `state` / `state_seq` | 五态与状态序号 | 驱动 HUD 状态；`state_seq` 变才做动画 |
| `task` | start 传入的任务名 | 日志/诊断，不参与路由 |
| `composing` | 当前未定句 `{sid,text}` | 映射为 preedit；只整体替换，不做增量拼接 |
| `committed_tail` | 最近 1–4 句已定文本 | 按 `sid` 去重后提交；只取新增句 |
| `committed_total` | 已定句总数 | 校验是否漏句；不直接当文本长度 |
| `ended_seq` | 结束帧序号 | 只认领一次，避免重复 commit |
| `last_error` | `{code,msg,at_seq}` 或 null | 错误文案与重试决策 |
| `truncated` | 是否因 2048 B 预算截断 | 出现时降低 `commit_tail` 或缩短 composing |

预算：快照硬上限 2048 B；`composing` 最多 1200 B；`committed_tail` 从最新往回填，填不下就置 `truncated=true`。

## 9. 租约：两阶段 + 独立看门狗

租约解决的是“宿主还活着吗”。如果 UI 崩溃、事件循环卡死或前端停止续租，数据面必须自己停下来，不能无限上传。

```text
t=0      start / lease
t=1s     UI 续租（正常）
t=3s     软到期：进入观察窗，只 warn，不杀任务、不改状态、不推错误
t=3–4.5s 观察窗：补租则清 suspect、late_count+1，当前句不丢
t=4.5s   硬到期：flush 残尾 + finish-task，state=finishing，
         last_error=1012，hard_count+1
t=6.0s   硬到期后再等 1.5s；仍未 finished 则 Reset 回 idle
```

参数语义：

- 续租周期 1 s；软 TTL 3 s；硬 TTL 4.5 s；硬收尾宽限 1.5 s；总上限 6 s。
- 墙钟 300 s 是另一条独立兜底：宿主还活着但松键事件丢失时，租约仍会被续，只有墙钟能停。
- 软到期不杀任务的理由：UI 线程可能短暂卡顿（GC、字体加载、窗口重建），一刀切会误杀正在说的话。
- 硬到期先 flush 再 finish，是为了尽量保住最后一句。

**`feed_pcm` 返回码歧义**：硬到期后，调用 `feed_pcm` 可能返回 `1012`（本次调用触发租约判定）或 `1003`（看门狗已先推进到 `finishing/idle`）。UI 不应按返回码猜类型，应读快照 `last_error.code=1012`。

故障注入基线（历史记录，5.0 需复跑）：`QASR_NO_LEASE=1` 跑 10 s，`sent_frames` 在 1/2/3/4/4.5 s 为 `8/16/24/31/36`，之后保持 36；3 s 出现软到期 warn、`lease_suspect=1`；4.5 s 硬到期、`last_error=1012`、`lease_hard_count=1`、`tasks_failed=1`；采集层自动关麦。

## 10. 错误码

| 码 | 名称 | 宿主动作 |
| --- | --- | --- |
| 0 | OK | — |
| 1001 | INVALID_HANDLE | 句柄空/已销毁；重建 |
| 1002 | INVALID_CONFIG | 字段非法；看 log 明细修参 |
| 1003 | INVALID_STATE | 当前态不接受；按状态机重排 |
| 1004 | QUEUE_FULL | 毫秒级退让后重试，不得硬塞 |
| 1005 | CHANNEL_CLOSED | 销毁中；停止调用 |
| 1006 | AUTH_FAILED | 密钥失效；换凭据，不可重试 |
| 1007 | NETWORK | 网络中断；库内重连，UI 可提示重试 |
| 1008 | TASK_FAILED | 服务端任务失败；重开任务 |
| 1009 | C_TIMEOUT | 等最终结果超时 |
| 1010 | INTERNAL | 内部错误；重建会话 |
| 1011 | ABI_MISMATCH | 版本不匹配；拒绝加载 |
| 1012 | LEASE_EXPIRED | 连接确认超时；UI 以快照判型 |
| 1013 | WALLCLOCK_EXCEEDED | 单次录音上限；提示用户分段 |
| 1014 | CAPTURE_LOST | 采集侧故障；提示重按/重新 arm |
| 2001 | CAPTURE_UNAVAILABLE | 采集设备不可用 |
| 2002 | CAPTURE_PERMISSION_DENIED | 无麦克风权限 |

## 11. 可观测性

`qwen_asr_stats` 输出 JSON，字段包括：`lag_ms`、`sent_frames`、`fed_frames`、`dropped_frames`、`in_ring_frames`、`rtt_ms`、`preroll_frames`、`queue_dropped`、`tasks_done`、`tasks_failed`，4.1 新增 `lease_suspect`、`lease_late_count`、`lease_hard_count`；5.0 新增 `prewarm_ready`（1 表示预连接已建立且仍 Idle，可被 UI 槽位池直接 start）。

```text
lag_ms              当前任务待发音频时长（毫秒，非帧）
sent_frames         已发上行帧数
fed_frames          已接收帧数
dropped_frames      队列丢弃帧数
in_ring_frames      内部 ring 当前帧数
rtt_ms              Ping/Pong 往返；13 s 短跑可能仍为 0
preroll_frames      预录帧数（探针冷启动常为 0）
queue_dropped       队列满丢弃次数
tasks_done/failed   任务完成/失败计数
lease_suspect/hard_count  软/硬租约触发次数
```

注意：各字段独立原子读，**不是跨字段强一致快照**；判据看事件和趋势，不要对单点值做断言。

## 12. 测试与验收

| 套件 | 覆盖 | 当前结果 |
| --- | --- | --- |
| `cargo test --release` | 默认回归：状态机、传输、保活、任务 | 97 passed / 3 ignored |
| `cargo test --release --features abi-v4` | ABI 4、重采样、快照、租约 | 22 passed / 2 ignored |
| `tools/simtest/run_matrix.sh` | 14 条模拟矩阵：认证、租约、参数、订阅、销毁 | 14/14 |
| `tools/dev_probe/run_real.sh` | 真麦克风 + mock/真云端 | 需本机 PipeWire |

矩阵覆盖的用例包括 `normal`、`authreject`、`lease`、`leaseaudio`、`nofinish`、`loop`、`sync`、`cmdstates`、`destroy`、`kill`、`frameedge`、`paramclamp`、`startedge`、`subs_rate`。

## 13. 已知限制

- 多订阅只广播快照，不是多 task；一个句柄一个 writer。
- `stats.active` 在 end 后仍可能为 1，与 `stream_state=idle` 不一致；契约待定。
- `preroll_ms` 在探针冷启动下恒 0；真实 UI 常开流下的 pre-roll 尚未验证。
- 真云端 13 s 短跑未跨过 Ping 周期，`rtt_ms` 仍为 0；rtt 由 PingEcho 单测证明。
- 44.1 kHz 只测 CPU，未测识别质量。
- 热插拔自动恢复、token 刷新、队列高水位暂停策略尚未实现。
- 1014 掉线后的语义已定为“UI 提示重按，下一次 F8 新建会话”；不做自动 re-arm/自动 start。采集层在 1.2 s 无帧或 begin 后 1.2 s 无帧时主动 `cancel(reason:"capture_lost")`。

## 14. 复用说明

本模块可独立复用到其他 Linux 语音项目，只要满足三条：

1. 宿主能提供任意偶数字节的 16 kHz/mono/S16 PCM。
2. 宿主持有一个事件循环，能每 1 s 发一次 `lease`，并在按键松开时发 `stop`。
3. 宿主能消费完整 JSON 快照，而不是要求增量 diff。

不满足第 3 条时，应在宿主侧加一层适配器，不要在库内新增增量接口。
