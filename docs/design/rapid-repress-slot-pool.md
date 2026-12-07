---
status: design
version: 5.0.0-alpha.1
verified_commit: 8548749
scope: 快速重按的 ASR 槽位池、就绪策略与采集收尾
---

# 快速重按：槽位池与就绪策略（已实现）

## 结论先行

1. **A/B/C 三槽对 180 ms 级连按有稳定正收益**：真实 raw 节拍 5 连按，两槽 3 次均 4/5、固定丢 1 段；三槽 3 次均 5/5、0 丢段。
2. **250 ms 固定闸门已从正常路径移除**：它不是协议要求，而是 `prewarm` 后的本地时间闸门；现改为读取 ASR `prewarm_ready`，预连接成功即可用。
3. **60 ms 不能替代 ready 事件**：实测 prewarm 约 65 ms，60 ms 比它还短；真实网络稍慢就会在握手完成前 dispatch。三槽把 250 ms 从正常路径去掉，但没有把 60 ms 当成就绪保证。
4. **四槽没有先上**：三槽 + 异步收尾已覆盖 180/150 与 100/100 的启动；100 ms 档原来的丢段主因是“UI 主线程被 `capture_end` 占住、物理按住被压到 <20 ms”，不是槽位数。
5. **槽位池解决容量，不自动解决竞争**：旧快照、1003、commit 归属仍需代际过滤、失败 cancel、按槽 target 映射。第三批又拆掉了 UI 主线程的 256 ms 同步收尾，并让下一次 `begin` 在 tail 窗口内接管采集流。
6. **100/100 的 5/5 是启动计数，不是逐段文本 5/5**：第 4、5 段是 pending `start→stop` 短会话，复用 pre-roll ring；文本仍需逐段验证。

> 本文的模型表是时间推演；真实结果见 `docs/reports/rapid-repress-2026-12-08.md`。模型脚本：`tools/slot_timing_sim.py`。

## 时序分解（改造前基线）

下面这组数值是第一批改造前的基线，用来解释为什么 250 ms 不是协议要求；当前实现已改为真实 `prewarm_ready`。槽位从“上一段松手”到“能接下一段”的时间：

\[
T_{\text{slot}} = D_{\text{release}} + F_{\text{final}} + P_{\text{prewarm}} + G_{\text{ready}}
\]

| 项 | 改造前基线 | 说明 |
| --- | ---: | --- |
| `D_release` | 60 ms | addon 松手后的 release 去抖/合并窗口 |
| `F_final` | 80–500 ms | 旧段 final 到达；慢网络或长文本会更长 |
| `P_prewarm` | 约 65 ms | 实测 `prewarm_connection=true` 的连接建立 |
| `G_ready` | 250 ms | `m_spareReadyAfter` 固定闸门（已移除） |

所以当前单槽恢复约 **455–875 ms**，不是 60 ms。三槽不是“每 60 ms 轮转一次”，而是每约 150–290 ms 才稳定提供一个可用槽位。

`m_spareReadyAfter` 的代码位置：

```cpp
prewarmSlot(m_spareSlot);
m_spareReadyAfter = now + 250;
```

```cpp
bool canStartOverlap() const {
    ...
    return now >= m_spareReadyAfter;
}
```

它是“预连接后 250 ms 内不准用备用槽”的保守闸门，不是真实连接状态。预连接 65 ms 已完成时，它仍然空等 185 ms；网络慢于 250 ms 时，它又会提前放行。

## 方案候选

### 方案 A：只加第三槽，保留 250 ms

- A/B/C 三个句柄，仍用固定 `m_spareReadyAfter=250`。
- 容量增加，但单槽恢复仍被 250 ms 拖住。
- 适合快速落地，但不是最优。

### 方案 B：三槽 + 事件驱动 ready

- 每个槽维护 `ready` 标志：`prewarm` 成功、连接已建立、任务为 Idle 时置真。
- `canStartOverlap()` 从 ready 池里选槽，不再看固定时间。
- 保留一个较长的兜底超时（例如 1 s）防止回调丢失，不作为正常路径等待。
- 这是本文推荐的容量方案。

### 方案 C：四槽

- 容量更大，但每条 WS、每个 ASR 会话、每份保活和缓冲都要乘以 4。
- 在 5 连按矩阵中没有比三槽更好的结果，暂不推荐。

## 模拟结果

固定参数：5 次按压，按住 150 ms，`prewarm=65 ms`，`D_release` 已体现在“松手到下一次按下”的 gap 中。

### 场景 1：final=300 ms，gap=100 ms

| 配置 | 丢段 | 启动 | 备注 |
| --- | ---: | ---: | --- |
| 2 槽 + 250 + 单 pending | 1/5 | 4/5 | 当前双槽在中等 final 下已经丢 |
| 2 槽 + 250 + 队列 3 | 1/5 | 4/5 | 队列仍被两个槽的占用卡住 |
| 3 槽 + 250 + 单 pending | 0/5 | 5/5 | 三槽覆盖 |
| 3 槽 + 事件 ready + 单 pending | 0/5 | 5/5 | 无额外等待 |
| 4 槽 + 事件 ready + 单 pending | 0/5 | 5/5 | 无额外收益 |

### 场景 2：final=500 ms，gap=60 ms（极端）

| 配置 | 丢段 | 启动 | 最大启动延迟 |
| --- | ---: | ---: | ---: |
| 2 槽 + 250 + 单 pending | 2/5 | 3/5 | 150 ms |
| 2 槽 + 事件 ready + 队列 3 | 1/5 | 4/5 | 420 ms |
| 3 槽 + 250 + 单 pending | 1/5 | 4/5 | 150 ms |
| 3 槽 + 事件 ready + 单 pending | 0/5 | 5/5 | 150 ms |
| 3 槽 + 事件 ready + 队列 3 | 0/5 | 5/5 | 210 ms |
| 4 槽 + 事件 ready + 单 pending | 0/5 | 5/5 | 0 ms |
| 3 槽 + 固定 60 + 单 pending | 0/5 | 5/5 | 150 ms |

这张表是核心证据：

- 三槽 + 250 仍会丢 1 段；
- 三槽 + 事件 ready 才能 5/5；
- 固定 60 在模型里与事件 ready 结果相同，因为 `prewarm=65 ms`，60 ms 实际被 65 ms 盖住；
- 四槽没有比三槽更好。

### 场景 3：final=300 ms，gap=180 ms

| 配置 | 丢段 | 启动 | 最大启动延迟 |
| --- | ---: | ---: | ---: |
| 2 槽 + 250 + 单 pending | 1/5 | 4/5 | 150 ms |
| 2 槽 + 250 + 队列 3 | 1/5 | 4/5 | 330 ms |
| 2 槽 + 事件 ready + 队列 3 | 0/5 | 5/5 | 0 ms |
| 3 槽 + 250 + 单 pending | 0/5 | 5/5 | 0 ms |
| 3 槽 + 事件 ready + 单 pending | 0/5 | 5/5 | 0 ms |

即使不增加第三槽，事件 ready 也能让双槽在这个中等场景从“丢 1 段”变成“5/5”，但需要队列兜住松手后的 pending 段。

## 已落地的两批改造

### 第一批：真实 ready + 代际过滤（提交 7bf2d30）

1. ASR stats 增加 `prewarm_ready`：`finish_connect(Prewarm)` 成功置 1；`begin_connect`、失败、`run-task`、断链清 0。
2. `canStartOverlap()` 删除正常路径的 `m_spareReadyAfter=250`，改查备用槽 `prewarm_ready`。
3. `m_awaitingStart[slot]` 丢弃先到的旧 `idle`，修掉假 Idle → 下一次 1003。
4. `startSession()` 失败先 cancel 后端再进 Error；`1003` 改 `Retry`。
5. Finalizing 中按下又松开：按住 ≥20 ms 保留 pending，旧 final 后补 `start→stop`。

### 第二批：A/B/C 三槽池

1. `kSlotCount=3`，非 active 的两个槽都 `prewarm`；`findReadySlot()` 从真实 ready 池选槽。
2. `m_drainingSlot` 改成 `m_draining[3]`，允许多个旧槽同时收尾。
3. `deferredFinal(text)` 改成 `deferredFinal(slot, text)`；Controller 按槽位保存旧 target，多旧 final FIFO 串行 commit。
4. `VoiceBackend::activeSlot()` 让 Controller 在 overlap 前记录旧槽 target。

### 第三批：异步收尾 + tail 接管 + 事件时间

1. `qwen_capture_end_async` / `qwen_capture_is_ending`：松键只置 `ending=1`，tail 在独立线程完成；UI 主线程不再 `sleep(256 ms)`。
2. `begin` 在 `ending=1` 且 `backend/drain` 还在时接管：拿 `end_gate`、代际 +1、detach 收尾线程、`feed_generation+1`，从 ring 重新 `seek_preroll(256 ms)`，不重新开麦。
3. `drain_loop` 每轮重读 `bound`；`ending=1` 时 1003 只 backoff，不提前关麦。
4. `AsrCaptureBackend` 用 10 ms `onCaptureEndPoll` 在 tail 完成后补旧 `stop`；新会话接管时先补旧 `stop` 再 start 新槽。
5. addon/broker/Controller 全链路 `event_ms`，按住时长按物理事件时间计算；release 定时器触发时仍发原始事件时间。
6. 取舍：新会话接管时旧 ASR 立即 `stop`，release→press 的旧 tail 可能被截；优先保第二段开头。若产品要求旧尾字也完整，需要 capture 多 cursor fan-out，而不是单 `bound`。

## 真实测试结果

第三批同轮复跑（真实 ASR、虚拟麦克风、raw 节拍探针）：

| 间隔 / 按住 | 基线双槽 | 第二批三槽 | 第三批三槽 + 异步收尾 |
| --- | ---: | ---: | ---: |
| 180 / 150 ms，5 连按 | 4/5，丢 1 | 5/5，丢 0 | **5/5，丢 0** |
| 100 / 100 ms，5 连按 | 3/5，丢 2 | 4/5，丢 1 | **5/5，丢 0** |
| 100 / 100 ms，8 连按 | — | — | **8/8，丢 0** |

第三批 100/100 的 press→Recording：第 2、3 段约 61/52 ms；第 4、5 段走 pending 段，约 134/146 ms。UI 处理按键的排队延迟从基线的 161–243 ms 降到 1–5 ms。详细日志与逐项对照见 `docs/reports/rapid-repress-2026-12-08.md`。

### 第二批历史结果与对齐 sanity

第二批当时（2026-12-08，raw 节拍，3 次重复）：

| 间隔 / 按住 | 两槽启动 | 两槽丢段 | 三槽启动 | 三槽丢段 | 三槽 Error |
| --- | ---: | ---: | ---: | ---: | ---: |
| 180 / 150 ms | 4/5 ×3 | 1 ×3 | **5/5 ×3** | **0 ×3** | 0 |
| 100 / 100 ms | 4/5 ×3 | 2 ×3 | 4/5 ×3 | 1 ×3 | 0 |

对齐探针（等 UI 收到 press 再计 hold）三槽 60/60 5 连按 5/5、8 连按 8/8，但 press→Recording 涨到 370–581 ms；它会把 gap 拉大，不能用来证明容量。

## 边界与未做

- **100 ms 启动已 5/5，但第 4、5 段是 pending 短会话**：复用 pre-roll ring，启动不丢；逐段文本未验证，不能把 `start_session_count=5` 当成 5 段完整转写。
- **旧 tail 会被截**：新会话接管时旧 ASR 立即 stop，优先保第二段开头；要同时保旧尾字和新开头，需要 capture 多 cursor fan-out。
- **更极端 <60 ms 连按未覆盖**：addon 60 ms release 去抖与 Controller 20 ms pending 阈值仍是两条独立门控。
- **真实物理 F8 / Fcitx5 addon 端到端未复测**：本报告探针绕过 addon 60 ms 去抖。
- **三槽成本未量化**：多一条 WS、一套会话缓冲和保活；需要单独测内存与空闲成本。

复跑命令：

```bash
python3 /tmp/rapid_tap_probe.py --segments 5 --gap-ms 180 --hold-ms 150 --ui build/ui/voice-ui
python3 /tmp/rapid_tap_probe.py --segments 5 --gap-ms 100 --hold-ms 100 --ui build/ui/voice-ui
python3 tools/slot_timing_sim.py
```
