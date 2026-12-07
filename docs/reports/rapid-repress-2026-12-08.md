---
status: report
version: 5.0.0-alpha.1
date: 2026-12-08
verified_commit: 31e29fb
scope: 快速重按第一批/第二批改造与对比测试
---

# 快速重按改造报告：真实 ready + 三槽池

## 结论

1. **第一批（真实 ready + 代际过滤）修掉了“假 Idle → 1003”的结构性入口**。`m_spareReadyAfter=250` 已从正常路径移除；备用槽能否使用改看 `qwen_asr_stats` 的 `prewarm_ready`。旧 `idle` 快照不会再结束刚启动的新会话。
2. **第二批三槽池对 180 ms 级连按有稳定正收益**：A/B 两槽在 180/150 的 3 次测试里都是 4/5、固定丢 1 段；A/B/C 三槽 3 次全部 5/5、0 丢段。
3. **100 ms 级连按只改善了一半**：两槽固定丢 2 段、偶发 Error；三槽丢 1 段、0 Error。三槽解决的是“槽位容量”，不是“物理按住时长被 UI 排队压缩”。
4. **短按门控目前只是兜底**：Controller 用 20 ms 的最短 pending 按住时长。不能再调高到 50–90 ms，否则 UI 主线程忙时会把物理 150 ms 的按住压成 20–30 ms，反而误丢。
5. **四槽没有先上**：三槽已经把 180 ms 档做到 5/5；100 ms 档的剩余 1 段靠第四槽只能再拖一小段，不能解决按住时长压缩。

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

### 3.2 对齐探针 sanity

| 配置 | 结果 |
| --- | --- |
| 两槽 180/150 | 5/5，0 Error |
| 三槽 180/150 | 5/5，0 Error |
| 三槽 5 连按 60/60 | 5/5，0 Error，使用 slot 0→1→2 |
| 三槽 8 连按 60/60 | 8/8 启动，0 Error，但 press→Recording 涨到 370–581 ms |

对齐探针会把实际 gap 拉大，所以两槽也能 5/5；它不能用来证明容量。容量证据看 raw 表。

### 3.3 现有回归

- `voice-ui-tests`：23 passed；
- `voice-ui-broker-tests`：7 passed；
- `ctest --test-dir build/ui`：2/2；
- `cargo test --manifest-path src/capture/Cargo.toml`：unit 12 + integration 7 全过；
- ASR `cargo build --release --features abi-v4`：通过，SONAME `.4`。

## 四、哪些 bug 被修掉

| 问题 | 触发 | 处理 |
| --- | --- | --- |
| 假 Idle → 下一次 1003 | 新会话 start 后旧句柄 idle 快照先到，`clearSessionText()` 把 `m_lastSeq` 重置，旧快照被接受 | `m_awaitingStart[slot]` 代际过滤；旧 idle 直接丢弃 |
| 1003 后按 F8 不恢复 | `1003` 映射 `Dismiss`；`startSession()` 失败只设 Error、不 cancel 后端 | `1003` 改 `Retry`；失败走 `failSession()`，先 cancel |
| 第三段被静默丢弃 | Finalizing 里按下又很快松手，`clearRestartPending()` 直接 `discardPrearm()` | 按住 ≥20 ms 保留 pending；旧 final 后 start→stop 交付 |
| 旧 final 串 target | 只有一个 `m_deferredTarget` | 按槽位 `QHash<int, TargetTicket>` + FIFO 队列 |
| 250 ms 空等 | 预连接 65 ms 已完成仍要等 250 ms | 改真实 `prewarm_ready` |

## 五、没解决/有风险

1. **100 ms 级 5 连按仍可能丢 1 段**。根因不是槽位，是 UI 主线程忙时 press/release 在队列里被压缩；Controller 看到的按住时长可能只有 20 ms 级。
2. **最短按住阈值不能再调高**。20 ms 是当前兜底；更精确的做法是 addon 在 release 消息里带上物理 `held_ms`，Controller 不再用 UI 收包时间估算。
3. **三槽成本没有量化**。多一条 WS、一套 `qwen-asr-snap` / `lease-watchdog` / 会话缓冲；内存和空闲保活成本需要单独测。
4. **真实物理 F8 / Fcitx5 addon 端到端未复测**。本报告的 broker 探针绕过 addon 的 60 ms 去抖；真实按键路径还需要物理键盘 + 焦点窗口。
5. **四槽没有做**。如果后续要把 100 ms 档也做到 5/5，先解决物理按住时长上报，再考虑第四槽；单加槽位收益有限。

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
