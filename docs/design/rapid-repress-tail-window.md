---
status: design
version: 5.0.0-alpha.1
verified_commit: working-tree
scope: 快速松开再按下的 tail 观察窗、切分与短按丢弃
---

# 快速重按：tail 观察窗与切分（当前实现）

## 结论先行

1. **普通 `tail=256 ms` 不变，不额外增加收尾延迟。** release 时不再立即 `endAndStop`，只启动 `G=60 ms` 观察定时器；`G` 到期后才用 `tail-G` 收尾。正常无重按时，release→tail 结束仍是 256 ms。
2. **`G` 是 tail 内的续接门限，不是第二段 tail。** `press` 落在 `t0 ~ t0+G` 时取消 pending end，继续同一个 ASR、同一个会话；不切槽、不新建 cursor、release→press 的音频留在同一段。
3. **`G ~ tail` 的 press 走切分。** 旧段在 press 点立即收尾，新段以 rapid (`pre=0`/`tail=0`) 接管；旧段与新段的音频区间按 press 切分，不依赖文本去重。
4. **`press >= tail` 走原有路径。** 旧段已按普通 tail 结束；新段按普通会话 `pre=256/tail=256` 启动。若旧 ASR 仍在 finalize，则走已有的 overlap 路径。
5. **短按丢弃只对新开的 rapid 会话生效。** `hold < H=64 ms` 时取消该 rapid 段，不交付文本；普通会话即使短按也保留，因为它有非零 pre，可能包含“停/对/三”这类有效短词。
6. **当前切分是串行版，不是 press_w 精确切分。** `end_now` 把旧段 flush 到调用时的写位置，随后新段 `begin_ex(0,0)` 从当前写位置开始。press 到 `end_now`/`begin` 之间如果有几毫秒采集，旧段会多收、新段会少收。真正的 press_w 切分需要 per-session cursor，本轮没有实现。

## 时序

设 `t0 = release`，`G = 60 ms`，`tail = 256 ms`。

```mermaid
sequenceDiagram
  participant K as 键盘/addon
  participant C as Controller
  participant CAP as capture
  participant A as ASR

  K->>C: release(event=t0)
  C->>C: state=Finalizing
  C->>C: 启动 G 定时器(60ms)，不 end
  alt press 在 t0~t0+G
    K->>C: press(event=t0+dt, dt<G)
    C->>C: 取消 G 定时器
    C->>C: state=Recording，继续同一会话
  else press 在 t0+G~t0+tail
    K->>C: press(event=press_w)
    C->>CAP: end_now()，flush 到当前写位置
    CAP->>A: 旧段停止喂帧
    C->>A: dispatch(stop) 旧槽
    C->>CAP: begin_ex(新槽, pre=0, tail=0)
    C->>A: dispatch(start) 新槽
    C->>C: state=Arming/Recording，rapid=true
  else G 到期且没有 press
    C->>CAP: end_async_ex(tail-G)=196ms
    CAP->>A: tail 结束后 stop
    C->>C: 等待 final/交付
  end
```

### 状态矩阵

| 事件 | 条件 | 动作 | 结果 |
| --- | --- | --- | --- |
| release | 任意活跃会话 | `Finalizing`，启动 G | 不调用 end |
| press | `dt < G` | 取消 G，回 `Recording` | 同一 ASR 继续 |
| press | `G <= dt < tail` | `endNow` + 新 rapid 会话 | 旧段在 press 附近收尾，新段接管 |
| press | `dt >= tail` | 原 overlap/普通路径 | 新会话普通或 rapid |
| G 到期 | 无 press | `end(tail-G)` | 总时长仍为 tail |
| release | rapid 且 `hold < H` | `discardActive` | 不交付新段 |
| release | rapid 且 `hold >= H` | 正常 tail | 交付 |
| release | 普通会话 | 正常 tail | 不丢弃 |

## 关键取舍

### 为什么不在 release 时直接 end

如果 release 立即 `endAndStop()`，旧 ASR 很快进入 finishing；用户在 40–60 ms 内再按，旧任务已经在收尾，第二次按下只能开新会话或等旧 final，正是要避免的阻塞。把 end 延后到 G，G 内再按可以真正“取消收尾”。

### 为什么 G 不增加正常延迟

`G` 不是额外 sleep，而是把原本 release 后立刻开始的 256 ms tail 拆成两段：先观察 G，再收剩余 `tail-G`。总时长仍是 `256 ms`。快速重按反而取消剩余 tail，延迟下降。

### 为什么短按丢弃只对 rapid

普通模式有 `pre=256`，短按也可能拿到按下前的开头；若统一按 64 ms 丢弃，会误杀“停”“不”“对”和数字。rapid 新会话 `pre=0`，短段既没有开头也没有足够上下文，丢弃是可接受的产品策略，但必须记日志。

### 为什么不用 WebSocket 帧长做判据

`audio_frame_ms=128 ms` 是 ASR 的聚合/传输单位，不是语义有效性单位。`flush_and_finish` 会把残块作为短块发出；用“首帧是否凑满 128 ms”判短按，会把 80–120 ms 的有效短词一起杀掉。判据应是物理按住时长 `release_event - press_event`。

## 数据面与并发

当前切分路径的实际顺序是：

```text
旧 cursor r ──flush──> end_w ≈ 当前写位置 w
新 begin(pre=0) ──> r = 新写位置 w'
```

因此：

- 旧段拿到 `[旧 r, end_w)`；新段拿到 `[w', ...)`。
- 如果 `end_w < w'`，中间 `[end_w, w')` 的音频不会被任何一段消费；这段时间主要是 `end_now` 的 flush 和新 `begin` 的启动开销，通常只有几毫秒，但真实按键若落在这一段，开头会缺。
- 旧段可能多收 `press_w ~ end_w` 的音频；新段不重复，因此不会出现“双 cursor 裸重叠”的文本重复，但会出现“旧段多吃、新段少吃”的偏移。

这不是最终形态。真正的设计是“一个写指针 + 每会话一个读 cursor”：

```mermaid
flowchart LR
  W[write w] --> R1[旧会话 cursor]
  W --> R2[新会话 cursor]
  R1 --> OLD[旧 ASR: [... , press_w)]
  R2 --> NEW[新 ASR: [press_w, ...)]
```

本轮没有改 `Ring` 的单 `r`，所以只能串行 flush 再 begin。要在 press 点精确切分，需要：

1. capture 提供 `mark_press()` 或 `end_at(press_pos)`，把物理 press 映射到 ring 样本位置；
2. `Ring` 支持 per-session cursor，容量按最慢 cursor 计算；
3. 旧 cursor flush 到 `press_w` 后立即释放，新 cursor 从 `press_w` 开始；
4. 新 cursor 落后超过容量时淘汰或强制追平，并记录 dropped frames。

`endAndStopNow()` 当前在 UI 线程最多等 100 ms 让 flush 完成；如果旧 cursor 落后很多、flush 超过 100 ms，下一次 `begin` 会接管采集流并截断旧 tail。这个上限是保护 UI 的，不是音质保证。

## 参数

| 参数 | 当前值 | 说明 |
| --- | ---: | --- |
| `tail_ms` | 256 | 普通会话 tail，保持 5.2 默认 |
| `G` | 60 | release 后的续接门限，必须小于 tail |
| `H` | 64 | rapid 新会话的最短有效按住时长 |
| `pre` 普通 | 256 | 全静音时退化为 0 |
| `pre` rapid | 0 | 按 press 截断 |
| `tail` rapid | 0 | 按 release 截断 |

`G` 与 `H` 都需要真机 A/B：`G` 看旧段尾字完整率与续接率；`H` 看孤立短文本与“停/对/三”的误杀率。日志至少记录 `duration_ms`、`rms`、`has_voice`、`discarded_reason`。

## 代码落点

- `src/ui/controller/voice_session_controller.cpp`
  - `onHotkeyReleasedAt()`：启动 G，不立即 end；
  - `onResumeTimeout()`：G 到期，`endAndStopWithTail(tail-G)`；
  - `onHotkeyPressedAt()`：G 内续接、G~tail 切分；
  - `beginSplit()`：`endAndStopNow()` + 新 rapid 会话；
  - `discardRapidSession()`：rapid 短按丢弃。
- `src/ui/controller/asr_capture_backend.cpp`
  - `endAndStopWithTail()`；
  - `endAndStopNow()`：等 flush 完成再返回；
  - `discardActive()`：只取消当前 active 槽，不动其他槽。
- `src/capture/src/lib.rs`
  - `qwen_capture_end_now()`：叫醒 tail 线程，按当前写位置 flush；
  - `tail_cut` 原子标志；tail sleep 改 5 ms 粒度轮询。

## 验收边界

已验证：

- G 内 press 不调用 end，dispatch_start 仍为 1；
- `dt == G` 按切分处理；
- rapid 短按 `20 ms` 被丢弃；
- 普通短按不丢弃；
- 旧 target 在切分后仍按槽位交付。

未验证：

- F8 + Fcitx5 真机逐段文本；
- press→begin 的音频缺口在真实语音上的可感知程度；
- `G=60/80/100`、`H=48/64/96` 的真实语料 A/B；
- per-session cursor、旧 cursor 超时淘汰、`min(r)` 容量。
