---
status: design
version: 5.0.0-alpha.1
verified_commit: 5a1af5d
scope: 快速重按的 ASR 槽位池与就绪策略
---

# 快速重按：槽位池与就绪策略时序评估

## 结论先行

1. **A/B/C 三槽有正收益**：在当前双槽实现下，5 连按在 gap≤100 ms 或旧 final≥300 ms 时已经会丢段；三槽能把大部分场景从“丢 1 段”变成“5/5 接住”。
2. **250 ms 固定闸门应该去掉**：它不是协议要求，而是 `prewarm` 后的本地时间闸门，约占槽位恢复周期的一半。改成事件驱动 ready 后，三槽在 final=500 ms、gap=60 ms 的极端场景也能做到 5/5。
3. **60 ms 不能替代 ready 事件**：实测 prewarm 约 65 ms，60 ms 比它还短；在模型里 60 ms 等价于 65 ms，看似可用，但真实网络稍慢就会在握手完成前 dispatch。
4. **四槽在 5 连按场景没有额外收益**：三槽 + 事件 ready 已经覆盖测试矩阵；四槽只对更长的连按或更慢的 final 有意义，成本和状态复杂度不值得先上。
5. **这仍不是“竞争问题”的完整解**：槽位池解决容量，解决不了旧快照、单 pending、1003 和 commit 归属；这些需要会话代际与有界队列。

> 本文的表格是时间模型，不是真实 broker 实测。模型脚本：`tools/slot_timing_sim.py`。

## 时序分解

当前槽位从“上一段松手”到“能接下一段”的时间：

\[
T_{\text{slot}} = D_{\text{release}} + F_{\text{final}} + P_{\text{prewarm}} + G_{\text{ready}}
\]

| 项 | 当前值 | 说明 |
| --- | ---: | --- |
| `D_release` | 60 ms | addon 松手后的 release 去抖/合并窗口 |
| `F_final` | 80–500 ms | 旧段 final 到达；慢网络或长文本会更长 |
| `P_prewarm` | 约 65 ms | 实测 `prewarm_connection=true` 的连接建立 |
| `G_ready` | 250 ms | `m_spareReadyAfter` 固定闸门 |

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

## 是否落地

### 推荐：分阶段，暂不整体落“三槽 + 60 ms”

1. **先落事件驱动 ready**：去掉 `m_spareReadyAfter=250` 的正常路径固定等待，改为 `prewarm` 成功回调置 ready；保留兜底超时。
2. **再落三槽池**：A/B/C 三个句柄，ready 池选槽；暂不上四槽。
3. **补有界 pending 队列**：`m_restartPending` 从 bool 改成有界队列，解决“松手早于旧 final 就丢段”。
4. **补会话代际过滤**：旧槽 idle 快照不能结束新会话，避免假 Idle → 1003。
5. **短按单独处理**：PreStart / 最短按住 / 预输入 RMS 门控，避免误触占槽。

### 不推荐

- **不要只把 250 改成 60**：它可能比真实 prewarm 还短，属于把“等太久”换成“可能没准备好”。
- **不要用四槽替代队列**：四槽只是多一张桌子，不能保证每一段都被记住。
- **不要认为三槽自动解决竞争**：竞争是会话所有权问题，不是槽位数问题。

## 验证边界

本文只做了时间模型，没有改产品代码，也没有跑真实三槽 broker。下一步若要落地，需要补：

- 真实 `prewarm` 成功事件与 `ConnState` 的映射；
- 三槽下真实 5 连按探针（不是 broker 直连绕过 addon 的版本）；
- 物理 F8 / Fcitx5 addon 路径的端到端复测；
- 旧 final 跨窗口、1003 恢复、短按 PreStart 的真实日志验证。

复跑命令：

```bash
python3 tools/slot_timing_sim.py
python3 tools/slot_timing_sim.py --final 300 --gap 100
python3 tools/slot_timing_sim.py --final 500 --gap 60
```
