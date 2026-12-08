---
status: report
version: 5.0.0-alpha.1
date: 2026-12-08
verified_commit: working-tree
scope: tail 观察窗、切分与 rapid 短按丢弃的实现与回归
---

# 快速重按 tail 观察窗：实现与回归报告

## 结论

1. **时序已按定稿落地**：普通 `tail=256 ms` 不变；release 后先等 `G=60 ms`，G 内再按继续同一 ASR；`G~tail` 的 press 走切分；`tail` 之后走普通/rapid 新会话。
2. **正常收尾没有增加延迟**：release 后不是新增 60 ms sleep，而是把 256 ms tail 拆成 `G + (tail-G)`。无重按时总时长仍是 256 ms。
3. **切分路径是串行 flush 版，不是 press_w 精确版**：`end_now` 把旧段 flush 到调用时写位置，新段 `begin_ex(0,0)` 从当前写位置开始。因此 press 到 begin 之间有几毫秒音频不会被新段消费；旧段可能多吃这几毫秒。文本不会重复，但会有切点偏移。
4. **短按丢弃只对 rapid 新会话生效**：`hold < 64 ms` 的 rapid 段直接 `discardActive`，不交付；普通短按仍交付。
5. **回归全绿**：capture `13 + 8`，UI `28`，broker `7`，ctest `2/2`。新增 4 个时序用例覆盖 G 内续接、G 边界切分、rapid 短按丢弃、普通短按不丢弃。

## 一、改动

### Controller

- `onHotkeyReleasedAt()`：进入 `Finalizing` 后启动 `m_resumeTimer(G)`，不立即 `endAndStop`。
- `onResumeTimeout()`：G 到期，调用 `endAndStopWithTail(tail-G)`，再启动 finalize 定时器。
- `onHotkeyPressedAt()`：
  - `m_tailGraceActive && dt < G`：取消 G，回 `Recording`，同一 ASR；
  - `m_tailGraceActive && dt >= G`：直接 `beginSplit()`；
  - `Finalizing && endStarted && dt < tail`：`beginSplit()`；
  - `dt >= tail`：走原 overlap/普通路径。
- `beginSplit()`：`endAndStopNow()`，旧 final 走 deferredFinal；若 ready 槽可用则 `startSession(true)`，否则预开采集并排队。
- `discardRapidSession()`：只取消当前 rapid 会话，不调用 `cancel()` 全槽。

### Capture

- 新增 `qwen_capture_end_now()`，ABI 版本 2→3。
- `tail_cut` 原子标志；`end_async` 的 tail sleep 改 5 ms 粒度轮询，收到 `end_now` 立即 break。
- `end_now` 只叫醒已存在的收尾线程；如果 tail 还没开始，UI 后端会先发 `end_async_ex(0)` 启动 flush，再等待 `is_ending==0`。

### 后端接口

`VoiceBackend` 新增：

```cpp
virtual int endAndStopWithTail(int tailMs);
virtual int endAndStopNow();
virtual int discardActive();
virtual int tailMs() const;
```

默认实现退回旧 `endAndStop()/cancel()`，不要求所有后端同时支持；真实 `AsrCaptureBackend` 和 `MockBackend` 已实现。

## 二、测试

### 命令

```bash
cd src/capture && PATH=/home/yuewanghai/.rustup/toolchains/1.92-x86_64-unknown-linux-gnu/bin:$PATH cargo test
cmake --build build/ui -j4
./build/ui/voice-ui-tests
./build/ui/voice-ui-broker-tests
ctest --test-dir build/ui --output-on-failure
```

### 结果

| 套件 | 结果 |
| --- | --- |
| capture 单测 | 13 passed |
| capture 集成 | 8 passed |
| UI contract | 28 passed |
| broker | 7 passed |
| ctest | 2/2 passed |

### 新增用例

| 用例 | 断言 |
| --- | --- |
| `resumeWithinGraceKeepsSameSession` | `dt=50 < G`，不 end、不新建会话，dispatch_start 仍为 1 |
| `pressAtGraceBoundarySplits` | `dt=60 == G`，走 `end_now` + `overlap_begin` |
| `rapidShortPressIsDiscarded` | rapid 新会话按住 20 ms，`discard_active`，不交付新段 |
| `normalShortPressIsNotDiscarded` | 普通短按不调用 `discard_active`，仍交付 1 次 |

### 旧用例调整

- `beginAndStopOrder` / `shortPress...` 从 `capture_end` 改为 `capture_end_tail_196`：release 后先等 G，再用剩余 196 ms tail。
- `pressDuringFinalizing...` 系列在 press 前增加 80 ms 等待，确保越过 G，测的是切分/排队路径，不是续接路径。
- `dualHandleOverlapsBeforeOldFinal` 同样先过 G；OverlapBackend 增加 `endAndStopNow()` 和 `discardActive()`，保持旧 target 与 rapid 丢弃可测。

## 三、预期是否达到

| 目标 | 结论 |
| --- | --- |
| 普通 tail 不增加延迟 | 达到；总时长仍 256 ms |
| G 内再按继续同一 ASR | 达到；单测验证 dispatch_start 不增加 |
| G~tail 切分旧/新段 | 达到（串行 flush 版）；旧段 end_now、新段 rapid 接管 |
| 切分不重复文本 | 达到；新段 `pre=0`，不读旧段区间 |
| 切分不丢 press 开头 | **未完全达到**；press→begin 的几毫秒会落在两段之外 |
| rapid 短按丢弃 | 达到；20 ms rapid 段不交付 |
| 普通短按不丢弃 | 达到；普通短按仍交付 |
| 真机 F8/Fcitx5 逐段文本 | 未做 |

## 四、剩余风险

1. **press_w 不精确**：`end_now` 的 flush 终点是调用时写位置，不是物理 press 对应的样本位置。新段 `begin(0,0)` 从当前写位置开始，中间几毫秒不会被消费。语音上通常听不出，但快速连续辅音可能缺开头。
2. **旧段可能多吃**：`press_w ~ end_w` 的音频会进旧段，若旧段 final 包含这段，可能把新段开头误算进旧句。当前不做文本去重，因为区间理论上不相交；串行版实际上有微小重叠。
3. **G/H 未真机调参**：60/64 是保守起点。G 太小会续接不上，太大可能把两句粘一起；H 太小会误杀有效短词，太大丢段更多。
4. **多 cursor 未落地**：`Ring` 仍是单 `r`。真正的 `[..., press_w)` / `[press_w, ...)` 切分需要 per-session cursor、`min(r)` 容量和旧 cursor 释放/淘汰。
5. **失焦/锁屏窗口**：G~tail 内失焦目前不取消旧段交付；target 已在 press 时锁定。是否需要按产品策略取消，未定。
6. **日志**：短按丢弃已记录时长，但还没有 RMS/`has_voice` 字段；后续误杀分析需要补。
7. **切分时 UI 最多阻塞 100 ms**：`endAndStopNow()` 轮询等待 flush；如果旧 cursor 落后很多、超过 100 ms，新 `begin` 会接管并截断旧 tail。正常跟得上的情况下 flush 只需几毫秒，但这是有界等待，不是硬保证。

## 五、下一步

1. 用 5–10 条真实录音跑 `G=60/80/100`、`H=48/64/96` 的逐段文本对比，重点看旧段尾字、新段首字、rapid 丢弃误杀。
2. 在 capture 增加 press 样本位置标记，把 `end_now` 改成 `end_at(press_pos)`；或在 `Ring` 落 per-session cursor，直接让旧/新 cursor 在 `press_w` 分叉。
3. 真机 F8 + Fcitx5 跑连续短句，记录 `press(event) -> begin -> first_partial` 和旧段 `release -> final` 的分布。
