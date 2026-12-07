---
status: report
version: 5.0.0-alpha.1
date: 2026-12-08
verified_commit: 8548749
scope: 快速重按第一批/第二批/第三批改造与对比测试
---

# 快速重按改造报告：真实 ready + 三槽池 + 异步收尾

## 结论

1. **第一批（真实 ready + 代际过滤）修掉了“假 Idle → 1003”的结构性入口**。`m_spareReadyAfter=250` 已从正常路径移除；备用槽能否使用改看 `qwen_asr_stats` 的 `prewarm_ready`。旧 `idle` 快照不会再结束刚启动的新会话。
2. **第二批三槽池对 180 ms 级连按有稳定正收益**：A/B 两槽在 180/150 的 3 次测试里都是 4/5、固定丢 1 段；A/B/C 三槽 3 次全部 5/5、0 丢段。
3. **第三批把 UI 主线程上的 256 ms `capture_end` 改成异步收尾**。松键后 `capture_end_async` 立即返回，tail 在独立线程完成；下一次 `begin` 在 tail 窗口内接管同一条 PipeWire 流，不重新开麦。同时 broker/addon/Controller 全链路携带 `event_ms`，按住时长按物理事件时间计算，不再被主线程排队压成 0–20 ms。
4. **第三批后 100/100 ms 5 连按从 4/5 提升到 5/5，0 Error，0 `press_without_start`**；180/150 ms 也从 4/5 提升到 5/5；8 连按 100/100 为 8/8。对照组（双槽 + 250 ms，5a1af5d）同轮复跑为 100/100 3/5、180/150 4/5。
5. **收益的本质不是“多开一条 WS”**：是把“松键后必须等 256 ms 才能处理下一次按下”的串行结构拆掉。第三批没有增加 WS 数量，延迟反而下降：100/100 的第 2、3 段 press→Recording 约 61/52 ms，UI 收到按键的排队延迟从基线的 161–243 ms 降到 1–5 ms。
6. **剩余边界**：第 4、5 段落在 pending 段路径，press→start 约 134–146 ms；这两段是 `start→stop` 的短会话，复用 pre-roll ring，启动计数为 5/5，但尚未做逐段转写文本比对。100 ms 档的 pending 段仍依赖 20 ms 最短按住阈值；更极端的 <60 ms 连按没有单独覆盖。
7. **四槽没有先上**：三槽已覆盖 180/150 与 100/100 的 5/5；第四槽对“UI 阻塞”这条根因没有收益，只有槽位容量意义。

## 一、改了哪些东西

### 第一批：真实 ready 与代际

- ASR `StatsSnapshot` / `qwen_asr_stats` 新增 `prewarm_ready`。
  - `finish_connect(Prewarm)` 成功置 1；
  - `begin_connect(Prewarm)`、预热失败、`run-task` 开始、断链都清 0。
- `AsrCaptureBackend` 不再用 `m_spareReadyAfter=250` 做正常闸门；`canStartOverlap()` 读取备用槽的 `prewarm_ready`。
- 每个槽在 dispatch 成功后置 `m_awaitingStart[slot]`；active 槽先到的 `idle` 快照直接丢弃，只有看到 `starting/streaming/finishing/failed` 才解除。这修掉了“新会话刚 start 就被旧 idle 压回 Idle，下一次 begin 拿 1003”的路径。
- `startSession()` 失败改走 `failSession()`：先 cancel 后端再进 Error；`1003` 的动作从 `Dismiss` 改为 `Retry`。
- `Finalizing` 里按下又松开：按住 ≥20 ms 时保留 pending，旧 final 后补一次 `start→stop`，不再 `clearRestartPending()` 直接丢音频。

### 第二批：A/B/C 三槽

- `AsrCaptureBackend` 从 2 个句柄扩到 3 个；初始化时非 active 的两个槽都 `prewarm`。
- `m_drainingSlot` 单槽改成 `m_draining[3]`；允许多个旧槽同时收尾。
- `findReadySlot()` 遍历非 active、非任务态、非 draining 的槽，按 `prewarm_ready` 选槽。
- `deferredFinal(text)` 改成 `deferredFinal(slot, text)`；Controller 用 `QHash<int, TargetTicket>` 按槽位保存旧 target，多个旧 final 进 FIFO 队列串行 commit。
- `VoiceBackend` 增加 `activeSlot()`，Controller 在 overlap 前用它记录旧槽的 target。

### 第三批：异步收尾、事件时间与 tail 接管

- `src/capture` 新增 `qwen_capture_end_async` / `qwen_capture_is_ending`：
  - `end_async` 只把 `recording` 置 0、`ending` 置 1，然后 spawn `qwen-capture-end` 线程；线程 sleep `tail_ms` 后再拿 `end_gate`，确认代际未变才停 drain、停流、flush、clear。
  - UI 不再被 `sleep(256 ms)` 占住；`endAndStop`、`discardPrearm`、`cancel` 都改走异步接口，`shutdown` 仍同步。
- `begin` 在 `ending=1` 时接管：
  - 拿 `end_gate`，确认 `backend` / `drain` 还在；
  - 代际 +1、`ending=0`、取走并 detach 收尾线程，不 join；
  - `feed_generation+1`、`recording=1`、`stop_drain=0`，从 ring 重新 `seek_preroll(256 ms)`，不重新开麦；
  - 收尾线程醒来看到代际变化后直接退出。
- `drain_loop` 不再缓存 `bound`，每轮重读；监听 `feed_generation` 变化后重置首帧/启动时刻。`ending=1` 时 `feed_pcm` 返回 1003 只 backoff，不提前关麦。
- `AsrCaptureBackend` 新增 10 ms `m_captureEndTimer` / `onCaptureEndPoll`：
  - 异步 end 后立即把 UI 侧 `m_captureRecording=false`、`m_active=false`，旧 `stop` 进入 `m_endStopPending`；
  - tail 收完后才给旧槽 `dispatch("stop")`；如果新会话先接管，则在 `beginCaptureOn` / `beginSession` 里立即补旧 `stop`，优先保第二段开头；
  - `m_endStopPending` 不能只在 `ending` 时处理；接管后 `ending` 已变 0，轮询仍需补 stop，否则旧槽永远不 final。这是本轮实际踩到并修掉的 bug。
- UI 事件链路加物理时间：
  - addon `press/release` 带 `event_ms`（`CLOCK_MONOTONIC`），release 定时器触发时仍发送原始事件时间；
  - broker 信号改为 `pressReceived(ticket, quint64)` / `releaseReceived(quint64)`；
  - Controller `onHotkeyPressedAt` / `onHotkeyReleasedAt` 用 `event_mono` 计算 `held`，旧无时间戳客户端回退到处理时刻；
  - 新增契约测试 `releaseDuringFinalizingUsesEventTimeNotProcessingTime`：`press@1000`、`release@1120` 即使在同一轮事件循环处理，也按 120 ms 判为有效 pending。
- 关键取舍：新会话接管时旧 ASR 立即 stop，release→press 之间的旧 tail 可能被截；这是为了保第二段开头。旧尾字损失需要逐段转写验证，不能只看启动计数。

## 二、测试方法

真实 ASR、虚拟麦克风、broker 直连 `voice-ui --broker --real`，5 次按压。

两套探针：

- **raw 节拍探针**：按固定 `gap/hold` 发 `press/release`，不等 UI 状态。它更接近“物理按键已经按完，UI 还在忙”的情况；UI 日志里的按住时长会被主线程排队压缩。
- **对齐探针**：等 UI 收到 `press` 再开始计 hold，避免压缩。它会人为拉大实际 gap，结果偏乐观。

主表用 raw 节拍探针，3 次重复；对齐探针只做 sanity check。

对照二进制：`/tmp/vs300-base-build/voice-ui`（5a1af5d，双槽 + 250 ms）。实验二进制：`build/ui/voice-ui`（feature/slot-pool，第二批提交 31e29fb）。

## 三、结果

### 3.1 5 连按，raw 节拍，3 次

| 间隔 / 按住 | 两槽启动 | 两槽丢段 | 两槽 Error | 三槽启动 | 三槽丢段 | 三槽 Error |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 180 / 150 ms | 4/5 ×3 | 1 ×3 | 0 ×3 | **5/5 ×3** | **0 ×3** | 0 ×3 |
| 100 / 100 ms | 4/5 ×3 | 2 ×3 | 1/0/0 | 4/5 ×3 | 1 ×3 | 0 ×3 |

### 3.3 第三批：异步收尾 + 事件时间（2026-12-08，working tree）

对照仍是 `/tmp/vs300-base-build/voice-ui`（双槽 + 250 ms，5a1af5d）；实验二进制为当前 `build/ui/voice-ui`（三槽 + 异步 capture end + `event_ms`）。raw 节拍探针，虚拟麦克风，真实 ASR。

| 配置 | 基线启动 / 丢段 | 第三批启动 / 丢段 | 第三批 Error | 第三批 `press_without_start` |
| --- | ---: | ---: | ---: | ---: |
| 100 / 100 ms，5 连按 | 3/5，2 段 | **5/5，0 段** | 0 | 0 |
| 180 / 150 ms，5 连按 | 4/5，1 段 | **5/5，0 段** | 0 | 0 |
| 100 / 100 ms，8 连按 | 未跑 | **8/8，0 段** | 0 | 0 |

同一轮日志的 UI 处理延迟（发送 press 时刻 → UI `evt press`）：

| 配置 | 基线 | 第三批 |
| --- | --- | --- |
| 100/100 5 连按 | 0 / 161 / 243 / 42 / 134 ms | 1 / 4 / 4 / 5 / 4 ms |
| 180/150 5 连按 | 1 / 81 / 84 / 90 / 85 ms | 1 / 1 / 1 / 1 / 1 ms |

第三批的 press→Recording：

- 100/100：第 1 段按下即进入；第 2 段 61 ms；第 3 段 52 ms；第 4、5 段走 pending 段，分别为 134 ms、146 ms。
- 180/150：第 2、3 段 61 ms；第 4、5 段 140 ms、142 ms。

这里的“第 4、5 段”是旧会话 final 后才补的 `start→stop` 短会话：它们复用 prearm 期间已经写入 ring 的音频，启动计数不再丢，但日志里 `recording_count=2`，因为 `Recording` 状态存在时间极短。**启动 5/5 不等于逐段文本 5/5**；本轮没有做逐段转写比对，这是剩余验收项。

### 3.4 对齐探针 sanity

| 配置 | 结果 |
| --- | --- |
| 两槽 180/150 | 5/5，0 Error |
| 三槽 180/150 | 5/5，0 Error |
| 三槽 5 连按 60/60 | 5/5，0 Error，使用 slot 0→1→2 |
| 三槽 8 连按 60/60 | 8/8 启动，0 Error，但 press→Recording 涨到 370–581 ms |

对齐探针会把实际 gap 拉大，所以两槽也能 5/5；它不能用来证明容量。容量证据看 raw 表。

### 3.5 现有回归

- `voice-ui-tests`：24 passed；
- `voice-ui-broker-tests`：7 passed；
- `ctest --test-dir build/ui`：2/2；
- `cargo test --manifest-path src/capture/Cargo.toml`：unit 12 + integration 7 全过；
- capture release 构建使用 Rust 1.92（项目 `rust-toolchain.toml` 要求 1.85；系统默认 1.81 不能编译）；
- ASR `cargo build --release --features abi-v4`：通过，SONAME `.4`。

## 四、哪些 bug 被修掉

| 问题 | 触发 | 处理 |
| --- | --- | --- |
| 假 Idle → 下一次 1003 | 新会话 start 后旧句柄 idle 快照先到，`clearSessionText()` 把 `m_lastSeq` 重置，旧快照被接受 | `m_awaitingStart[slot]` 代际过滤；旧 idle 直接丢弃 |
| 1003 后按 F8 不恢复 | `1003` 映射 `Dismiss`；`startSession()` 失败只设 Error、不 cancel 后端 | `1003` 改 `Retry`；失败走 `failSession()`，先 cancel |
| 第三段被静默丢弃 | Finalizing 里按下又很快松手，`clearRestartPending()` 直接 `discardPrearm()` | 按住 ≥20 ms 保留 pending；旧 final 后 start→stop 交付 |
| 旧 final 串 target | 只有一个 `m_deferredTarget` | 按槽位 `QHash<int, TargetTicket>` + FIFO 队列 |
| 250 ms 空等 | 预连接 65 ms 已完成仍要等 250 ms | 改真实 `prewarm_ready` |
| UI 主线程被 256 ms `capture_end` 占住 | `endAndStop` 同步 sleep tail；press/release 排队，物理 100–150 ms 被压成 0–20 ms | `end_async` + 10 ms 轮询；UI 立即返回 |
| 快速重按被当作 <20 ms 误触 | 按住时长用 UI 处理时刻计算 | addon/broker/Controller 全链路 `event_ms` |
| 异步 end 后旧槽永不 final | 新会话接管后 `ending=0`，轮询只处理 `ending=1` 分支 | `onCaptureEndPoll` 在 `ending=0` 时仍补 `m_endStopPending`；`beginCaptureOn` 接管时也补 stop |
| pending 段接管时清空 ring | adopt 分支 `ring.clear()`，短会话变空 | 改为 `seek_preroll(256 ms)`，保留按下前音频 |

## 五、没解决/有风险

1. **100/100 ms 已做到启动 5/5，但第 4、5 段是 pending 短会话**。它们复用 pre-roll ring，启动计数不再丢；是否完整包含用户说出的字，需要逐段转写比对，不能只看 `start_session_count`。
2. **新会话接管会截断旧 tail**。release→press 之间的旧 ASR 被立即 `stop`，优先保第二段开头；旧尾字可能损失。产品上要明确“连续快按时优先保后一段”，或者后续做 capture 多 cursor fan-out。
3. **更极端的 <60 ms 连按没有覆盖**。当前 addon 60 ms release 去抖、Controller 20 ms pending 阈值仍是两条独立门控；真实物理 F8 + Fcitx5 addon 端到端未复测。
4. **三槽成本没有量化**。多一条 WS、一套 `qwen-asr-snap` / `lease-watchdog` / 会话缓冲；内存和空闲保活成本需要单独测。
5. **四槽没有做**。三槽已经把 180/150 与 100/100 的启动做到 5/5；第四槽对 UI 阻塞根因没有收益。

## 六、复跑

```bash
# 两槽对照（5a1af5d）
python3 /tmp/rapid_tap_probe.py --segments 5 --gap-ms 180 --hold-ms 150 \
  --ui /tmp/vs300-base-build/voice-ui

# 三槽
python3 /tmp/rapid_tap_probe.py --segments 5 --gap-ms 180 --hold-ms 150 \
  --ui build/ui/voice-ui

# 回归
cmake --build build/ui -j4
./build/ui/voice-ui-tests
./build/ui/voice-ui-broker-tests
ctest --test-dir build/ui --output-on-failure
```
