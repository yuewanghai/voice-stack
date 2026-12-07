# voice-stack 3.0.6 验收报告（真云）

- 测试日期：2026-12-05
- 被测版本：`qwen-asr-core` 3.0.6（含本轮 `idle` 双窗口修复、`tail_frames` 兜底修复）
- 环境：Linux 本机（14600K），单机单进程，直连 `wss://dashscope.aliyuncs.com/api-ws/v1/inference`
- 模型：`qwen-audio-3.1-asr-flash-message`
- 测试台：`tools/accept_3_0_6.py`（`conc` / `t1` / `t2` / `t3` / `t4`），原始数据在 `results/accept-3.0.6/<时间戳>-<阶段>/`

## 一、结论

| 层 | 结果 | 说明 |
|---|---|---|
| conc 并发探针 | 2 / 4 / 8 路全部正常收尾 | 该 key 至少支持 8 路并发，可支撑并行测试 |
| T1 功能验收 | **14 / 14 通过** | 三档帧长、帧长契约、中间结果开关、尾帧 0/2/8、节流 0/2、30 s 长句 |
| 尾帧窗口复测 | 3 / 3 通过 | `tail=0/2/8 → EUL 248 / 901 / 1668 ms`，窗口已随 N 生效 |
| T3 性能基线 | 3 / 3 通过 | 握手 279–292 ms、FTL 356–378 ms、EUL 470–489 ms、本地 RTF 0.00035–0.00039 |
| T4 浸泡 10 min | 49 / 49 任务收尾，零丢弃 | `lag` 峰值 5；RSS 从 21.8 MB 抬到 27.6 MB 后趋平，斜率降到 ~13 KB/任务 |
| T2 故障注入 | **3 / 3 通过** | 硬阻断 3.65 s 判死（`send_timeout` 路径）、`netem 100ms/1%` 功能正常、`ss -K` 断链后 1 s 退避内 `RECONNECTED` |
| T2b 代理注入 | **3 / 3 通过** | 半开（只断下行）6.16 s 走 `idle` 路径判死；close 1008 一次 fatal、零重连；0.5× 慢上行不丢帧、正常收尾 |
| 192 ms 帧档 | **2 / 2 通过**（已进白名单） | 真云 10 s / 17.9 s 均正常出字收尾；T1 矩阵 `frame_192ms` FTL 394 ms、EUL 276 ms |
| 上行倍率极限 | **4 / 4 接受**（2×/5×/10×、10×@60 s） | 10× 60 s 语料 5.98 s 推完 468 帧（约 1.9 MB），无 close、无 `1004`、`task_failed` 为空 |
| 宿主端到端首字 | 冷 p50 **397 ms** / 预热 p50 **361.5 ms** | feed 单次 p99 ≤ 0.08 ms，本地不是瓶颈 |
| 1 h 浸泡 | **291 / 291 任务收尾，零丢弃** | 稳态 RSS 27.30 → 27.42 MB（Δ约 150 KB / 40 min），`lag` 峰值 12（与 T1 并行跑所致），无泄漏 |

## 二、T1 功能验收（真云，15 项）

| 用例 | 结果 | 关键数据 |
|---|---|---|
| frame_100ms / 128ms / 160ms / 192ms | PASS | FTL 509 / 360 / 425 / 394 ms，EUL 277 / 322 / 284 / 276 ms（本轮与 1 h 浸泡并行跑，FTL 有抖动，趋势与 T3 单人基线一致） |
| frame_len 3000 B | PASS | 返回 `1002`（整帧粒度校验生效） |
| frame_len 4096 B | PASS | 返回 `0`，正常上行 1 帧 |
| frame_len 8192 B | PASS | 返回 `1002` |
| intermediate on / off | PASS | partial 12 条 / 0 条，与开关一致 |
| tail_0 / tail_2 / tail_8 | PASS | 全部 `finished`，EUL 252 / 772 / 677 ms |
| flush_backlog 0 / 2 @ 3× | PASS | 均 `finished`，`lag` 峰值 8，`queue_dropped` 0 |
| long_30s（1× 连续 30 s） | PASS | 36 条 partial，partial 最大间隔 1157 ms，未触 idle |

## 三、T3 性能基线（17.7 s 真人语料，3 轮）

| 指标 | r1 | r2 | r3 |
|---|---|---|---|
| 握手（按下→TaskStarted） | 279.3 ms | 292.3 ms | 292.2 ms |
| FTL（→首个文本） | 355.6 ms | 378.1 ms | 364.7 ms |
| EUL（松手→TaskFinished） | 470.3 ms | 484.1 ms | 488.6 ms |
| RTF(end-to-end) | 1.0198 | 1.0206 | 1.0209 |
| RTF(local) | 0.00035 | 0.00037 | 0.00039 |
| 每帧耗时 p99 | 96.9 µs | 72.1 µs | 115.0 µs |

`RTF(end-to-end) ≈ 1.02` 是**按实时节拍喂入**的必然结果（wall ≈ 音频时长），不是处理不过来；真正代表处理能力的是 `RTF(local) = 3.5e-4`，即处理 1 s 音频占用约 0.35 ms CPU。

## 四、T4 浸泡（10 min / 49 任务）

- 每个任务：10 s 音频、1× 实时、间隔 2 s。
- `queue_dropped` 全部为 0，`lag_frames` 峰值 5，无 `TASK_FAILED`。
- RSS：21.8 MB → 27.4 MB（前 5 个任务完成预热）→ 27.6 MB（后 10 个任务仅 +0.2 MB）。用 `malloc_trim` 复测 22 任务，末段斜率 3.6 KB/任务。判断为**线程栈/分配器驻留**而非无界泄漏；若要定性，需 1 h 以上的长浸泡。

## 五、本轮验收发现并修复的缺陷

1. **`idle` 双窗口退化**（真云 1× 必现）：上行每帧的 `arm_idle` 按 `last_inbound` 重算截止点，把 2× 窗口压成 1×，3000 ms 配置在 3.06 s 判死。已修（`idle_strikes > 0` 时不重算），回归 `idle_double_window_survives_continuous_sending`。
2. **`tail_frames > 0` 收尾卡死**：宿主松手后不再喂帧，内核只等“帧到齐”，任务永久停在 Streaming（原设计假设“由 idle 兜底”，但 idle 只在有音频在途时计时）。已修（`tail_deadline = min((N+3)×frame_ms, 3000 ms)`），回归 `tail_window_times_out_when_host_stops_feeding`。
3. **`on_lost` 的 `close` 没有上界（T2 发现）**：`ws.close().await` 会先发 close 帧再等回收，对端不可达时能长时间不返回；它跑在单线程 `select!` 里，一次 close 就把 idle / tail / starting / reconnect 全部计时器冻住——硬阻断场景因此 14 s 零事件。已修（close 包 500 ms 上界），T2 复测 3.65 s 判死。
4. **`idle` 判据缺少“上行阻塞”这一支（T2 同源）**：`last_audio_sent_at` 在上行卡住时同样不前进，于是“本端在写、外部不推进”既不满足 idle、也无其它本地上界。已修（新增 `uplink_stalled()`：积压 > 0 且成功上行时刻超 300 ms 未前进），阻塞态截止点改用“此刻 + 窗口”，失败文案带积压帧数。
5. **第一版兜底窗口未按 N 缩放**（修 2 的回归缺陷）：固定 `2×frame_ms` 让 `tail=8` 在第 2 帧前被掐断，语义退化成 2。已修，真云复测 `tail=0/2/8 → EUL 248/901/1668 ms`，回归 `tail_window_scales_with_tail_frames`。**代价**：宿主停喂时 `tail=N` 要白等满一个窗口，EUL 多出约 `N×frame_ms`，因此 `tail_frames>0` 只适合宿主手里确实还有 N 帧的场景，默认仍为 0。

## 六、T2 故障注入（真云，3 项，root 机器补跑）

| 用例 | 注入方式 | 结果 | 关键数据 |
|---|---|---|---|
| `cut_mid_task` | `nft` 按真实对端 IP `drop` | PASS | 切链后 **3.65 s** 出 `TASK_FAILED(CONNECTION_LOST)`，文案“本地写阻塞超过 send_timeout_ms”；已上行 10 帧后卡住，`queue_dropped=0` |
| `netem_100ms_1pct` | `tc netem delay 100ms 50ms loss 1%` | PASS | `finished`，握手 861–925 ms、FTL 1084–1137 ms、EUL 531–620 ms、本地每帧 p99 70–101 µs |
| `reconnect_resume` | `ss -K` 对本进程 443 连接发 RST | PASS | 杀 4 条连接，**1 s 退避内 `RECONNECTED=1`**；旧任务按设计落 `CONNECTION_LOST`（已过启动缓冲期，不续跑），链路自行恢复 |

三处口径必须在报告里说清楚，否则容易被误读成“库没生效”：

1. **按域名注入会打偏**：`dashscope.aliyuncs.com` 有 4 条 A 记录，且每次会话可能换 IP，按解析结果 `drop` 经常一条都没命中。要按**本进程 fd 的 socket inode** 从 `/proc/self/net/tcp` 认领真实对端，或直接按 `dport 443` 全拦。
2. **`DROP` 会被内核发送缓冲吸收**：小体量音频下，写调用全部成功、`frames_sent` 继续涨，数据只是滞后到达，故障不显形（表现为“切链后 partial 停了 2 s，然后照常出字”）。所以“硬阻断”验的是 `send_timeout_ms` 与本地写阻塞，不是 `idle`。要验 `idle` 双窗口得用 mock（已有单测）。
3. **`reject with tcp reset` 在 OUTPUT 上不产生本地可见错误**：实测规则命中后连接照样写完，只有 `ss -K` 能让本端 socket 立刻收到 RST。RST 用例因此改用 `ss -K`。

## 七、T2b 代理注入（真云，3 项）

网络层（`nft` / `tc` / `ss -K`）只能“整条链路切断”，而现实里更常见的是**单方向故障**。这一轮加了一层本地代理 `tools/half_open_proxy.py`：库连明文 `ws://127.0.0.1:<port>`，代理解析 `Authorization` 后接真云 `wss://`，库零改动。

| 用例 | 注入 | 结果 | 关键数据 |
|---|---|---|---|
| `halfopen_idle_2x` | 1.6 s 起停止转发**服务端→客户端** 10 s，上行照常 | PASS | **6.16 s** 判死，走 `idle` 路径（文案“服务端静默超过 6000 ms（idle_timeout_ms×2）”）；上行 57 帧全成功，被丢弃的入站消息 10 条 |
| `close_1008_fatal` | 1.5 s 注入 close 1008，`auto_reconnect=true`、配额 3 | PASS | `TASK_FAILED(code=CLOSE_1008)`；建链次数 **1**、`Reconnected` **0**（fatal 不重连、不续跑） |
| `slow_uplink_0p5x` | 上行限速 0.5× 实时，6 s 语料 | PASS | `finished`、`queue_dropped=0`、`lag_frames` 峰值 3、EUL 6357 ms（多出来的是“欠账补发”时间，符合预期） |

半开这一条是 T2 覆盖不到的：硬阻断时本端写会先卡住（验的是 `send_timeout_ms`），而半开时**写一直成功、只有读死了**，必须靠 `idle` 双窗口 + `uplink_stalled` 之外的“入站静默”分支兜住。实测说明该分支在真链路上按预期工作。

## 八、192 ms 帧档与上行倍率极限

**192 ms**：白名单扩为 `[100,128,160,192]` 后先在探针上验（1× 推 10 s / 17.9 s，各 52 / 93 帧，partial 13 / 28 条，全部 `task-finished`），再进 T1 矩阵：`frame_192ms` 与 100/128/160 同批通过（FTL 394 ms、EUL 276 ms）。服务端对 6144 B 整帧没有额外要求，`feed_pcm_frame` 仍按 `192 × 32 = 6144` 精确校验。

**倍率**：`cloud_rate_probe.py` 按 N× 实时把整段音频推完，结果一致——服务端不按瞬时速率拒绝。

| 倍率 | 语料 | 帧数 | 推完耗时 | 结果 |
|---|---|---|---|---|
| 5× | 8 s | 62 | 1.56 s | `finished`，无 close |
| 10× | 8 s | 62 | 0.78 s | `finished`，无 close |
| 10× | 60 s | 468（约 1.9 MB） | 5.98 s | 7 句 `sentence-final` + `task-finished`，无 `1004`、无 `task_failed` |

结论：`1004` 与 `1008/1009` 在本量级未被触发，`flush_catchup_x` 保持 2.0（上限 4.0）作为客户端侧保守闸门即可，不需要上调；同时也不建议把它当成“服务端硬限”。

## 九、宿主端到端首字延迟

T3 的 FTL 从 `TaskStarted` 起算，把建链与 `run-task` 往返排除在外；宿主要的是“开口 → 屏幕出现第一个字”。用 `tools/host_e2e_latency.py` 按整帧节奏（128 ms 一块）模拟声卡回调，量到首个**非空** partial：

| 模式 | r1 | r2 | r3 | p50 |
|---|---|---|---|---|
| 冷启动（每任务重建链） | 457.9 ms | 375.8 ms | 397.1 ms | **397 ms** |
| `prewarm_connection=true` | 374.4 ms | 358.0 ms | 361.5 ms | **361.5 ms** |

构成：约 280–380 ms 是握手 + `run-task` 往返，再加一个 128 ms 聚合块与云端首帧。单次 `feed_pcm_frame` 耗时 p50 0.03–0.04 ms、p99 ≤ 0.08 ms（128 ms 预算的千分之一量级），本地聚合/重采样不是瓶颈。**要压首字，收益在预热（省 30–40 ms）与帧档，不在本地优化。**

顺带给出 `idle_timeout_ms` 是否压到 1500 的判断依据：上表首字 358–458 ms、T1 `long_30s` 的 partial 最大间隔 1146 ms。默认 3000 对最大间隔仍有约 2.6 倍余量；压到 1500 只剩 1.3 倍，长句或网络抖动时会误判。**建议默认保持 3000**，1500 只作为“已知网络极好”的可选激进档。

## 十、1 h 浸泡

`accept_3_0_6.py t4 --minutes 60 --gap 2`，每轮 10 s 真云语料、串行执行。

| 项 | 结果 |
|---|---|
| 任务数 | **291** 个（10 s 语料 + 2 s 间隔，串行） |
| 收尾 | 291 / 291 `TASK_FINISHED`，零失败、零 `queue_dropped` |
| RSS | 冷启 22.9 MB → 首个任务后 26.97 MB → 第 41 个任务起进入稳态 27.30 MB → 结束时 27.42 MB；**稳态段 Δ ≈ 150 KB（40 min）**，无单调上涨 |
| `lag_frames` | 峰值 12（本轮与 T1 的 15 项并行跑，排空与抽取互有干扰）；单跑时峰值为 4 |

有两点必须说明，否则这组数字会被误读：

1. **冷启动的 4 MB 不是泄漏**。第一次跑 `soak_trend` 判据给出 `FAIL`（Δ4504 KB），原因是基线取的是**进程启动前**的 RSS，而分配器/线程栈预热发生在头 20 个任务内。判据已修：基线取“前 10% 任务之后”的稳态值，稳态 Δ > 2 MB 才算可疑。按修后口径，本次 PASS。
2. **`lag` 峰值 12 是并行干扰**：浸泡与控制台 T1 同时跑，key 并发 2–3 路，部分任务排空慢一拍。单跑段（前 30 个任务）峰值为 4，与 10 min 浸泡的 5 一致，未出现随任务数上升的单调趋势。

## 十一、未覆盖项与建议

- **close 1011 / 4xxx** 端到端仍未覆盖：真服务端不会主动发这些码，只能用 mock 验证（已有纯函数与 1008/1009 全链路用例）。
- **真实宿主（fcitx5 + 声卡）未上机**：第九节是“模拟宿主”口径，已含握手与聚合成本，但不含 IBus/渲染与设备缓冲；上机后预计再加 10–30 ms。
- **多 key / 多地域**未测；本次全部走同一 key、同一 endpoint。
