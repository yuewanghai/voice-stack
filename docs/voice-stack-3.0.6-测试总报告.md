# voice-stack 3.0.6 测试总报告

- 报告日期：2026-12-05
- 被测版本：`qwen-asr-core` 3.0.6（单库形态，soname `libqwen_asr.so.3`）
- 汇总范围：本轮全部真云测试（T1 / T2 / T2b / T3 / T4 / 探针 / 宿主模拟），含 1 h 浸泡
- 与另两份文档的关系：本文回答"怎么测、测出什么数、能下什么结论"；判据定义见《voice-stack-3.0-测试方案》A-01–A-19，行为契约见《voice-stack-3.0-设计规范》，验收结论表见《voice-stack-3.0-验收报告》。三者数据同源，本文是唯一把方法与原始数据放在一起的那一份。

## 0. 摘要

| 层 | 用例数 | 结果 | 一句话 |
|---|---|---|---|
| L0 CI（单测 + 黑盒） | 82 + 9 | 全过 | 3 ignored 均为 `QWEN_ASR_KEY` 门控的真实 wss 冒烟与长跑 |
| 并发探针 | 3 档 | 8 / 8 收尾 | 该 key 至少支持 8 路并发，并行测试可行 |
| T1 功能矩阵 | 15 | 15 通过 | 含新增 192 ms 档 |
| T3 性能基线 | 3 轮 | 3 通过 | 握手 279–292 ms、FTL 356–378 ms、本地 RTF 0.00035–0.00039 |
| T2 网络层注入 | 3 | 3 通过 | 硬阻断 3.65 s 判死、netem 功能正常、RST 后 1 s 内重连 |
| T2b 代理注入 | 3 | 3 通过 | 半开 6.16 s 走 idle 判死、close 1008 零重连、0.5× 慢上行不丢帧 |
| 帧档 / 倍率探针 | 4 | 全接受 | 192 ms 正常；2×–10× 无 close、无 `1004` |
| 宿主端到端首字 | 6 轮 | — | 冷 p50 397 ms、预热 p50 361.5 ms |
| 浸泡 | 49 + 291 任务 | 零失败零丢弃 | 1 h 稳态 RSS 波动约 176 KB，无单调上涨 |

**一句话结论**：3.0.6 在"任务边界 + 断链判死 + 收尾"这条主链上，功能、性能、故障恢复三类验证均通过，且没有发现新的功能性缺陷；本轮测出的两个真实缺陷（`on_lost` 的 close 无上界、idle 缺上行阻塞分支）都属活性（liveness）问题，已修并复测。剩下的都是可观测性/口径类问题，不是行为错误。

## 1. 被测对象与环境

| 项 | 值 |
|---|---|
| 库 | `qwen-asr-core` 3.0.6，`target/release/libqwen_asr.so.3`，导出 `qwen_asr_*` 符号 21 个 |
| 工具链 | rustc 1.90（`RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu`）；兼容下限 1.85 |
| 机器 | Linux x86_64，i5-14600K，单机单进程 |
| 端点 | `wss://dashscope.aliyuncs.com/api-ws/v1/inference`（4 条 A 记录，会话可能落到不同 IP） |
| 模型 | `qwen-audio-3.1-asr-flash-message` |
| 音频 | `tests/data/speech_16k.raw`（17.7 s 真人，16 kHz s16le）、`/tmp/bench_all.raw`（70.7 s）、`/tmp/bench/02_89f429de.raw`（4.5 s） |
| 关键配置 | `audio_frame_ms=128`（192 另测）、`idle_timeout_ms=3000`、`send_timeout_ms=3000`、`tail_frames=0`、`flush_batch_frames=16`、`flush_backlog_frames=0`、`flush_catchup_x=2.0`、`reconnect_max_attempts=3` |
| 并发 | 除浸泡外均为单路；浸泡与 T1 曾并行，故 T1 的 FTL 有抖动（见 §3.3 注） |

## 2. 测试方法

### 2.1 分层

```text
L0   CI：单测 82 + 黑盒 9                        ← 每次改动都跑
 └─ L1   T1 功能矩阵 15 项（真云，逐用例）         ← 验协议交互
     └─ L2   T3 性能基线 3 轮                    ← 只测不改
         ├─ L3   T2  网络层注入（nft / tc / ss -K）
         ├─ L3b  T2b 代理注入（半开 / close / 慢上行）
         ├─ L4   探针（帧档 100–192、倍率 2×–10×）
         └─ L5   宿主模拟（开口 → 首字）
             └─ L6   浸泡 10 min / 1 h
```

（同一张图的可渲染源码见附录 C。）

每一层的定位不同，不能互相替代：

- **L0** 验"逻辑对不对"，不碰网络，毫秒级反馈；
- **L1** 验"协议与服务端交互对不对"，每个用例单独建会话，判据是事件序列 + 关键时延；
- **L2** 验"性能是多少"，只测不改，3 轮取分布；
- **L3 / L3b** 验"坏了以后能不能自愈或正确判死"，必须注入故障，两种注入互补（见 §2.3）；
- **L4** 验"边界参数能不能用"，一次只动一个变量；
- **L6** 验"长时间跑会不会漂"，只看趋势不看单点。

### 2.2 指标口径（必须先分清）

| 指标 | 起点 | 终点 | 用途 |
|---|---|---|---|
| 握手 hs | `start_task` 返回 | `TASK_STARTED` | 建链 + `run-task` 往返成本 |
| FTL（T3） | `TASK_STARTED` | 首个 partial | 服务端出字能力，**不含握手** |
| 首字（宿主口径） | 第一次 `feed_pcm_frame` | 首个**非空** partial | 用户真实感知，**含握手 + 聚合块** |
| EUL | `flush_and_finish` | `TASK_FINISHED` | 收尾（含尾帧窗口与 final 迟到） |
| RTF(end-to-end) | 音频时长 | 墙钟总时长 | 只在"按实时推送"时才有意义，恒 ≈1.0 |
| RTF(local) | 音频时长 | 本进程 CPU 时间 | 本地处理开销，本轮 0.00035–0.00039 |
| `lag_frames` | — | — | 本任务内"已提交未上行"帧数峰值 |

两个"FTL"混用是本轮最容易出的错：T3 的 356–378 ms 与宿主口径的 397 ms 不是同一个东西，差额就是握手与聚合块。报告里凡出现 FTL 一律注明口径。

`RTF(end-to-end) ≈ 1.02` 不是性能差，是因为语料按实时节奏喂入，墙钟被"喂音节奏"锁住；看本地能力应看 `RTF(local)` 与每帧 `feed` 耗时。

### 2.3 故障注入：三种手段与各自的边界

真服务端不会主动制造故障，必须从外部注入。本轮用到的三类手段，能力边界互不重叠：

| 手段 | 能做什么 | 做不到什么 | 落在哪一层 |
|---|---|---|---|
| `nft` / `iptables` drop | 整条链路静默丢弃 | 会被内核发送缓冲吸收；只能整链路 | T2 `cut_mid_task` |
| `tc netem` | 加延迟、丢包、抖动 | 不影响握手成功与否 | T2 `netem_100ms_1pct` |
| `ss -K` | 对本进程 socket 立刻发 RST | 只能"杀"，不能"只坏一个方向" | T2 `reconnect_resume` |
| 本地 WS 代理 | 只停下行、注入 close 帧、上行限速 | 增加一跳，时延略增 | T2b 三项 |

网络层实测踩过三个坑，已在测试方案 A-12/A-13 固化：

1. **按域名解析注入会打偏**：`dashscope.aliyuncs.com` 有 4 条 A 记录，每次会话可能落到不同 IP。必须按本进程 fd 的 socket inode 从 `/proc/self/net/tcp` 认领真实对端。
2. **`DROP` 会被内核发送缓冲吸收**：小体量音频下写调用全部成功、`frames_sent` 继续涨，故障只表现为"晚到"。所以硬阻断验到的是 `send_timeout_ms`（3.65 s），不是 `idle`。
3. **`reject with tcp reset` 在 OUTPUT 钩子上不产生本地可见错误**：规则命中后写调用照样成功，只有 `ss -K` 能让本端立刻收到 RST。

代理层的设计要点（`tools/half_open_proxy.py`）：库连 `ws://127.0.0.1:<port>`（tungstenite 对明文走 `TcpStream`，对 `wss://` 走 TLS），代理从握手请求头里取 `Authorization` 原样转给上游，然后按命令行参数在指定时刻做手脚：

- `--pause-down-at t --pause-down-for d`：只停止"服务端→客户端"的转发，上行照常成功 → 制造**真半开**（写一直成功、只有读死了）。这是网络层做不到的那一类。
- `--close-at t --close-code c`：到点向客户端注入一个 close 帧 → 端到端验 close 归类（1008/1011/4xxx 一次 fatal、不重连不续跑）。
- `--throttle-x 0.5`：按倍率限制上行字节预算 → 让积压真实增长，验不丢帧。

库本身为此零改动，这也是这条路径的价值：注入发生在库外，测的是库在真实协议流下的行为，不是 mock。

### 2.4 统计与判据口径

- **时延一律取分布**，不取单点：T3 三轮、宿主首字冷/预热各三轮，报 p50 与 min/max。
- **并行会污染时延**：本轮浸泡与控制台 T1 曾同时跑，T1 的 `frame_100ms` FTL 冲到 509 ms（单跑 377 ms）。凡并行跑出来的数，报告里都标注并只用于"功能是否通过"，不用于性能结论。
- **趋势判据要看稳态，不看冷启动**：浸泡的 RSS 基线原先是"进程启动前"，把分配器/线程栈预热（约 4 MB）算成增长，导致 10 min 与 1 h 两次都误判 `FAIL`。已改为"前 10% 任务之后的稳态值"，稳态 Δ > 2 MB 才算可疑。
- **单次 `FAIL` 不当结论**：出包时 `startup_send_failure_resumes_once_with_new_task` 超时一次，单跑 3/3、整包连跑 5/5 均通过；判定为并行满载下的等待边界过紧（`poll_until` 5 s → 10 s），不是行为缺陷。

## 3. 中间数据

### 3.1 L0 CI

```
cargo test --release   : 82 passed / 0 failed / 3 ignored
blackbox_test.py       : 9 项全过（含"帧长契约"3000B→1002、4096B→上行 1 帧；"close 1009 判死"）
导出符号               : 21 个 qwen_asr_*
```

单测文件已按主题拆分：`pure` 30 / `e2e` 6 / `transport` 9 / `keepalive` 13 / `task` 17，`mod.rs` 只留共享设施。拆分为纯搬移，条数与拆分前一致（新增 192 档 1 条后 81 → 82）。

### 3.2 并发探针（`accept_3_0_6.py conc`）

| 级别 | 收尾 | 结论 |
|---|---|---|
| 2 路 | 2 / 2 | — |
| 4 路 | 4 / 4 | — |
| 8 路 | 8 / 8 | 上限 ≥ 8，未继续加压 |

原始：`results/accept-3.0.6/20261205-193650-conc/cases.jsonl`

### 3.3 T1 功能矩阵（真云，15 项）

| 用例 | 结果 | 关键数据 |
|---|---|---|
| `frame_100ms` | PASS | FTL 509.4 ms / EUL 277.3 ms |
| `frame_128ms` | PASS | FTL 359.6 ms / EUL 321.9 ms |
| `frame_160ms` | PASS | FTL 425.3 ms / EUL 283.9 ms |
| `frame_192ms` | PASS | FTL 394.1 ms / EUL 276.2 ms |
| `frame_len_3000B` | PASS | `rc=1002`（整帧粒度校验生效） |
| `frame_len_4096B` | PASS | `rc=0`，上行 1 帧 |
| `frame_len_8192B` | PASS | `rc=1002` |
| `intermediate_on` | PASS | partial 12 条 |
| `intermediate_off` | PASS | partial 0 条 |
| `tail_0` | PASS | EUL 259.8 ms |
| `tail_2` | PASS | EUL 935.8 ms |
| `tail_8` | PASS | EUL 1667.7 ms |
| `flush_backlog_0_3x` | PASS | lag 峰值 8、drop 0、EUL 478.5 ms |
| `flush_backlog_2_3x` | PASS | lag 峰值 12、drop 0、EUL 459.1 ms |
| `long_30s` | PASS | 36 条 partial、最大间隔 1146.6 ms、未触 idle |

> 注：本轮与 1 h 浸泡并行，FTL 有 60–130 ms 抖动（单跑基线见 §3.4 的 356–378 ms）。功能判据不受影响，性能结论不取这一批。
> 原始：`results/accept-3.0.6/20261205-213726-t1/cases.jsonl` + 同名 `*.trace.json`

### 3.4 T3 性能基线（17.7 s 真人语料，3 轮）

| 指标 | r1 | r2 | r3 |
|---|---|---|---|
| 握手 hs | 279.3 ms | 292.3 ms | 292.2 ms |
| FTL（TaskStarted 起算） | 355.6 ms | 378.1 ms | 364.7 ms |
| EUL | 470.3 ms | 484.1 ms | 488.6 ms |
| RTF(end-to-end) | 1.0198 | 1.0206 | 1.0209 |
| RTF(local) | 0.00035 | 0.00037 | 0.00039 |
| `feed` p99 | 96.9 µs | 72.1 µs | 115.0 µs |
| RSS 增量 | +4576 KB | +712 KB | +36 KB |

RSS 增量逐轮递减，是分配器预热后趋于平台，不是每轮泄漏 4 MB——同一现象在浸泡里也出现过，见 §3.9。

原始：`results/accept-3.0.6/20261205-193705-t3/cases.jsonl`

### 3.5 T2 网络层注入（真云，3 项，root）

| 用例 | 注入 | 结果 | 关键数据 |
|---|---|---|---|
| `cut_mid_task` | `nft` 按真实对端 IP `drop` | PASS | 切链后 **3.65 s** 出 `TASK_FAILED(CONNECTION_LOST)`，触发层 `send_timeout/network`，已上行 10 帧、drop 0 |
| `netem_100ms_1pct` | `tc netem delay 100ms 50ms loss 1%` | PASS | `finished`；hs 861.0 / FTL 1083.7 / EUL 531.1 ms；每帧 p99 101.1 µs |
| `reconnect_resume` | `ss -K` 对本进程 443 连接发 RST | PASS | 杀 4 条连接，**1 s 退避内 `RECONNECTED=1`**；旧任务按设计落 `CONNECTION_LOST`（已过启动缓冲期，不续跑） |

原始：`results/accept-3.0.6/20261205-211723-t2/cases.jsonl`（此前 205838–211155 共 17 个目录是注入层调试中间态，保留但未纳入统计）

### 3.6 T2b 代理注入（真云，3 项，无需 root）

| 用例 | 注入 | 结果 | 关键数据 |
|---|---|---|---|
| `halfopen_idle_2x` | 1.6 s 起停下行 10 s，上行照常 | PASS | **6.16 s** 判死，走 `idle` 路径，文案"服务端静默超过 6000 ms（idle_timeout_ms×2）"；上行 57 帧全成功，入站丢弃 10 条 |
| `close_1008_fatal` | 1.5 s 注入 close 1008，`auto_reconnect=true`、配额 3 | PASS | `TASK_FAILED(code=CLOSE_1008)`；建链 1 次、`Reconnected` 0 |
| `slow_uplink_0p5x` | 上行 0.5× 实时，6 s 语料 | PASS | `finished`、drop 0、lag 峰值 3、EUL 6357.1 ms、限速等待 46 次 |

代理侧计数（`/tmp/px-8790..8792.json`，进程退出时最后落盘）：

```
8790 半开   : conn=1 up_frames=58 up_bytes=233941 down_frames=6  dropped_down=11
8791 close : conn=1 up_frames=15 up_bytes=57813  down_frames=6  close_sent=1
8792 限速   : conn=1 up_frames=48 up_bytes=188992 down_frames=18 throttle_waits=46
```

`slow_uplink_0p5x` 的 EUL 6.36 s 不是退步：0.5× 上行意味着 3 s 音频要 6 s 才发完，收尾必然被"欠账"推后；关键是 `drop=0` 且最终 `finished`，说明积压走的是排队而不是丢帧。

原始：`results/accept-3.0.6/20261205-212823-t2b/cases.jsonl` + `*.trace.json`

### 3.7 帧档与倍率探针

**192 ms 档**（白名单扩为 `[100,128,160,192]`，整帧 6144 B）：

| 语料 | 帧数 | partial | sentence-final | 结果 |
|---|---|---|---|---|
| 10 s | 52 | 13 | 1 | `task-finished`，无 close |
| 17.86 s | 93 | 28 | 3 | `task-finished`，无 close |

**上行倍率**（`cloud_rate_probe.py --x N`，整段音频按 N× 实时推完）：

| 倍率 | 语料 | 帧数 | 推完耗时 | 事件 | 结果 |
|---|---|---|---|---|---|
| 5× | 8 s | 62 | 1.56 s | started 1 / partial 13 / final 1 / finished 1 | 无 close |
| 10× | 8 s | 62 | 0.78 s | 同上 | 无 close |
| 10× | 60 s | 468（约 1.9 MB） | 5.98 s | partial 96 / sentence-final 7 / finished 1 | 无 `1004`、无 `task_failed` |

结论：该服务端在这两个量级上不按瞬时速率拒绝；`flush_catchup_x=2.0`（上限 4.0）应继续理解为**客户端侧保护闸门**（保护宿主队列与 TCP 发送缓冲），不是对服务端硬限的拟合。

### 3.8 宿主端到端首字（`tools/host_e2e_latency.py`）

按整帧节奏（128 ms 一块 = 4096 B）模拟声卡回调，量"第一次 feed → 首个非空 partial"。

| 模式 | r1 | r2 | r3 | p50 |
|---|---|---|---|---|
| 冷启动 | 457.9 ms | 375.8 ms | 397.1 ms | **397.1 ms** |
| `prewarm_connection=true` | 374.4 ms | 358.0 ms | 361.5 ms | **361.5 ms** |

构成与本地开销（冷启动轮）：

```
task_started : 约 278–379 ms（含握手 + run-task 往返）
feed p50     : 0.032–0.039 ms
feed p99     : 0.041–0.071 ms
feed max     : 0.048–0.074 ms
```

即：首字 ≈ 握手/run-task 往返（约 280–380 ms）+ 一个聚合块（128 ms）+ 云端首帧；本地 `feed` 占 128 ms 预算的千分之一量级，不是瓶颈。预热省 30–40 ms，与设计规范 §19.3 的"预热把握手移出按键路径"一致。

### 3.9 浸泡

**10 min（49 任务，与 T1 并行）**

| 项 | 值 |
|---|---|
| 收尾 | 49 / 49，drop 0 |
| RSS | 21.85 MB（进程启动前）→ 26.21 MB（首任务）→ 27.67 MB（结束） |
| 平台段 | 约 10 个任务后基本走平（27.06 → 27.16 MB） |
| `lag` | 峰值 5，均值 4.02 |

**1 h（291 任务，与 T1 并行）**

| 项 | 值 |
|---|---|
| 收尾 | 291 / 291，drop 0，零失败 |
| RSS 采样（第 1/20/41/161/291 个任务） | 26968 / 27276 / 27296 / 27368 / 27424 KB |
| 稳态区间（第 30 个任务起） | 27260–27436 KB，波动 176 KB |
| `lag` | 均值 4.03，峰值 12（仅 1 次 ≥ 8，出现在与 T1 并行段），常态为 4 |

**这两组数都有一个必须先说清的坑**：`soak_trend` 第一次判 `FAIL`（10 min Δ5820 KB、1 h Δ4504 KB），原因是基线取的是**进程启动前**的 RSS，把分配器与线程栈的冷启动预热算成了增长。改成"前 10% 任务之后的稳态基线"后两者都 PASS。判据修正记录在测试方案与 `accept_3_0_6.py` 的注释里，原始 `FAIL` 行保留在 `cases.jsonl` 中未删——这是有意的，方便日后核对口径变化。

### 3.10 数据文件索引

| 目录 | 内容 |
|---|---|
| `results/accept-3.0.6/20261205-193650-conc/` | 并发 2/4/8 |
| `results/accept-3.0.6/20261205-193705-t3/` | 性能基线 3 轮 |
| `results/accept-3.0.6/20261205-193806-t4/` | 10 min 浸泡（含被判 FAIL 的旧口径 trend 行） |
| `results/accept-3.0.6/20261205-211723-t2/` | T2 最终 3/3（205838–211155 为调试中间态） |
| `results/accept-3.0.6/20261205-212823-t2b/` | T2b 3/3，含每例 `trace.json` 事件时间轴 |
| `results/accept-3.0.6/20261205-213726-t1/` | T1 15 项，含 4 个 `frame_*.trace.json` |
| `results/accept-3.0.6/20261205-213249-t4/` | 1 h 浸泡 291 任务 |
| `/tmp/soak1h.log` | 1 h 浸泡的过程日志（每任务一行） |
| `/tmp/px-8790..8792.json` | 代理侧计数（半开 / close / 限速） |

## 4. 测试暴露的问题与处置

### 4.1 行为缺陷（已修，已复测）

| # | 问题 | 怎么发现的 | 处置 |
|---|---|---|---|
| 1 | `idle` 双窗口退化：每帧 `arm_idle` 按陈旧 `last_inbound` 重算截止点，2× 窗口塌成 1× | 真云 1× 推流在第 29 帧 / 3.58 s 必现判死 | `idle_strikes > 0` 时不再重算；回归 `idle_double_window_survives_continuous_sending` |
| 2 | `tail_frames > 0` 收尾卡死：宿主松手停喂后任务永久停滞 | 真云 tail_2 / tail_8 12 s 内既无 finished 也无 failed | 加 `tail_deadline`；后修正为 `min((N+3)×frame_ms, 3000)` |
| 3 | 尾帧兜底窗口不随 N 缩放：固定 `2×frame_ms` 把 tail=8 掐成 2 | 用例 2 的修法回归失败 | 同上，`tail=0/2/8 → EUL 259.8/935.8/1667.7 ms` 单调 |
| 4 | `on_lost` 的 `ws.close()` 无上界：对端不可达时长期不返回，卡在单线程 `select!` 里，把 idle / tail / starting / reconnect 全部计时器冻住 | T2 硬阻断后 **14 s 零事件** | close 包 500 ms 上界；复测 3.65 s 判死 |
| 5 | `idle` 判据缺"上行阻塞"分支：写卡住时 `last_audio_sent_at` 同样不前进，既不满足 idle 也无本地上界 | T2 同源排查 | 新增 `uplink_stalled()`（积压 > 0 且成功上行超 300 ms 未前进），阻塞态截止点用"此刻 + 窗口" |

第 4 条是本轮最有价值的发现：它不在设计文档的任何判据里，只有"真把链路砍掉再看事件"才会暴露，而它一出现就会连带冻住所有超时逻辑——属于"故障处理路径自己成了故障源"。

### 4.2 口径与工具问题（已修，不影响库行为）

| # | 问题 | 处置 |
|---|---|---|
| 6 | 浸泡趋势基线取进程启动前 RSS，冷启动 4 MB 被算成泄漏 | 基线改为"前 10% 任务的稳态值" |
| 7 | `poll_until` 5 s 在并行满载时贴边，出包时超时一次 | 放宽到 10 s 并注明原因 |
| 8 | 压测脚本曾未开 `intermediate_result_enabled`，导致"服务端句中零 partial"的错误结论 | 探针默认开启，新增 `--no-intermediate` 关闭；据此撤回 B 方案（有音频在途就不计 idle） |

第 8 条要特别记一笔：一个默认值是 `false` 的开关，差点让"长句会被 idle 误杀"这个错误结论写进设计。测试脚本与被测库的默认值必须显式对齐，否则测的是脚本，不是库。

## 5. 结论

### 5.1 能下的结论

1. **主链功能正确**：15 项功能矩阵、9 项黑盒、82 条单测全过；四档帧长、帧长契约、中间结果开关、尾帧 0/2/8、排空节流 0/2、30 s 长句均按契约工作。
2. **故障路径可判死、可恢复**：硬阻断 3.65 s（`send_timeout` 路径）、半开 6.16 s（`idle` 路径）、close 1008 一次 fatal 零重连、RST 后 1 s 内 `RECONNECTED`。三条本地上界（`send_timeout` 3 s → `2×idle` 6 s → `tail_deadline` ≤3 s）构成完整的"最迟多久必有结论"。
3. **性能可用**：握手 279–292 ms、T3 FTL 356–378 ms、EUL 470–489 ms、本地 RTF 0.00035–0.00039、每帧 p99 ≤ 115 µs。宿主口径首字冷 397 ms / 预热 361.5 ms。
4. **边界参数可用**：192 ms 档真云正常；2×–10× 上行倍率未被拒；0.5× 慢上行不丢帧。`flush_catchup_x` 保持 2.0 有实测余量。
5. **长跑稳定**：1 h / 291 任务零失败零丢弃，稳态 RSS 波动 176 KB，无单调上涨；`lag` 无随任务数上升的趋势。

### 5.2 不能下的结论（边界）

- **不是 SLA**：所有数字来自单机、单 key、单地域、当前时段；4 条 A 记录意味着不同会话可能落到不同服务节点，跨节点差异未测。
- **首字不是上机值**：§3.8 是"模拟宿主"口径，不含 IBus/渲染与声卡设备缓冲，上机预计再加 10–30 ms。
- **close 1011 / 4xxx 未端到端**：真服务端不主动发这些码，只有 mock 与 1008 代理注入覆盖。
- **倍率只到 10×**：再往上（例如 50×、整段 10 min 一口气推）未测，不能推断"服务端无限流"。
- **`idle_timeout_ms` 压到 1500 不建议**：T1 `long_30s` 的 partial 最大间隔 1146.6 ms，1500 只剩 1.3 倍余量；3000 有约 2.6 倍。要压必须先补 60 s 长句 + netem 的 p99.9。

### 5.3 建议的下一步

1. **真实 fcitx5 上机**跑一次首字，把 §3.8 的模拟口径换成真链路——这是当前收益最高的一步。
2. **60 s 长句 × netem 抖动的 p99.9**，用来决定 `idle_timeout_ms` 是否能降到 2000 甚至 1500。
3. **多 key / 多地域**各跑一轮 T3，确认握手与 FTL 的地域差异是否会影响默认值。

## 附录 A：复现命令

```bash
export PATH=/home/yuewanghai/.cargo/bin:$PATH
export RUSTUP_HOME=/home/yuewanghai/.rustup
export CARGO_HOME=/home/yuewanghai/.cargo
export RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu
cd src/qwen-asr-core

./tools/ci.sh                                   # L0：单测 + 黑盒 + 版本校验
python3 tools/accept_3_0_6.py conc --levels 2,4,8
python3 tools/accept_3_0_6.py t1                 # 15 项功能矩阵
python3 tools/accept_3_0_6.py t3 --rounds 3
python3 tools/accept_3_0_6.py t2b                # 代理注入（无需 root）
sudo python3 tools/accept_3_0_6.py t2            # 网络层注入
python3 tools/accept_3_0_6.py t4 --minutes 60 --gap 2
python3 tools/host_e2e_latency.py --rounds 3 [--prewarm]
python3 tools/cloud_rate_probe.py --raw /tmp/bench_all.raw --x 10 --frame-ms 128 --seconds 60
```

密钥取自 `demo/run.sh` 的 `QWEN_ASR_API_KEY`，本报告与数据文件均未记录明文。

## 附录 B：口径核对表

| 容易混的说法 | 本文口径 |
|---|---|
| "FTL 356 ms" | T3 口径，从 `TaskStarted` 起算 |
| "首字 397 ms" | 宿主口径，从第一次 `feed` 起算，含握手与聚合块 |
| "RTF 1.02" | end-to-end，被实时喂入节奏锁住，不代表本地慢 |
| "RSS +4.5 MB" | 冷启动预热，不是泄漏；看稳态 Δ |
| "lag 峰值 12" | 与 T1 并行所致；单跑为 4 |
| "EUL 6.36 s" | 0.5× 上行限速下的欠账补发，不是收尾变慢 |

## 附录 C：分层图源码（mermaid）

```mermaid
graph TD
  A["L0 CI: 单测 82 + 黑盒 9"] --> B["L1 T1 功能矩阵 15 项"]
  B --> C["L2 T3 性能基线 3 轮"]
  C --> D["L3 T2 网络层注入<br/>nft drop / tc netem / ss -K"]
  C --> E["L3b T2b 代理注入<br/>半开 / close / 慢上行"]
  C --> F["L4 探针<br/>帧档 100-192 / 倍率 2x-10x"]
  C --> G["L5 宿主模拟<br/>开口 → 首字"]
  D --> H["L6 浸泡<br/>10 min / 1 h"]
  E --> H
```
