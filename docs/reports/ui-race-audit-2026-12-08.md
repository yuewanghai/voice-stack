# UI 交互与时序竞态审计（2026-12-08）

## 结论

`vs300` 的下一层高风险确实在 UI 交互、逻辑控制和时序，而不在 ASR 识别链路本身。静态审计找到 6 个可复现或可推导的问题，已全部修复并补了对应回归；另外有一个交付边界（commit 已发出后的取消）保持现有语义，不做“撤回已写入文本”的假动作。

修复后回归：UI contract `33 passed`，broker `7 passed`，capture Rust `13 + 8 passed`，`ctest 2/2 passed`。

## 已修复问题

### 1. G 定时器从 UI 处理时刻起算，会把 tail 拉长

原实现固定 `m_resumeTimer.start(G)`，再从 `onResumeTimeout()` 扣 `tail-G`。如果 addon 的 release 消息因 X11 自动重复去抖晚到 60 ms，实际 release→tail 结束会变成 `60 + 60 + 196 = 316 ms`，而不是设计声称的 256 ms。

现在 `onHotkeyReleasedAt()` 用 addon 的物理 `event_mono` 计算“release 已经过去多久”：

- `elapsed < G`：只等 `G - elapsed`；
- `elapsed >= G`：不再启动 G，直接按 `tail - elapsed` 收尾；
- G 正常到期仍固定扣 `G`，避免定时器毫秒级抖动把 tail 算成 195/197 ms。

回归用例：`delayedReleaseSkipsExpiredGrace` 用晚到 80 ms 的 release 验证不会再多等一个完整 G。

### 2. 取消/失败没有清瞬态标志，旧会话可能被下一次按键“复活”

`beginCancelTransition()` 和 `failSession()` 原来只停 timer，不清 `m_tailGraceActive`、`m_endStarted`、`m_splitPending`、`m_rapidPendingStart`。如果 focus_out/取消发生在 G 窗口内，`onHotkeyPressedAt()` 会先命中 `m_tailGraceActive`，把 UI 拉回 Recording 并重启定时器，但后端已经被 cancel。

现在统一用 `resetTimingState()` 清 G/end/split/resume 状态；显式取消和 focus_out 额外清 pending restart，而“用户在 Cancelling 期间主动再按”仍然保留 pending，等旧任务 idle 后重启。这个区别不能一刀切，否则会破坏 `pressDuringCancellingRestartsAfterIdle`。

回归用例：`cancelDuringTailGraceDoesNotResume`。

### 3. `Cancelling` 收到迟到的 `finishing` 会把已取消文本写回来

`applySnapshot()` 的 `finishing` 分支只排除了 `Error`，没有排除 `Cancelling`。取消后到达的 `finishing` 仍会解析 `committed_tail`，把文本重新写进 `m_finalText`，随后 `idle` 可能触发交付。

现在 `Cancelling` 是终端过渡态：只接受 `idle`/`failed` 来结束取消，`finishing`/`streaming`/level/text 一律丢弃。`onCancel()` 已经把文本清掉，就不能让旧快照再拼回来。

回归用例：`cancelIgnoresLateFinishingSnapshot` 用 Mock 补了“cancel 后先到 finishing”的真实顺序。

### 4. `focus_out` 不校验 ticket，旧窗口消息会取消新会话

broker 的 `focusOutReceived(ticketId)` 带了 ticket，但 `main.cpp` 原来直接连到无参 `onFocusOut()`，Controller 也不看 ticket。旧窗口的 focus_out 排队到新会话开始后才到达时，会清空新文本、使 target 失效并 cancel 新会话。

现在：

- `onFocusOut(ticketId)` 只在 ticket 仍匹配当前会话或当前 target 时才取消；
- 旧 ticket 只清对应 deferred target/queue，不触碰新会话；
- broker 断开走独立的 `onBrokerDisconnected()`，仍然无条件取消；
- `main.cpp` 和 broker 测试改为传 ticket 的连接方式。

回归用例：`focusOutStaleTicketDoesNotCancelNewSession`。

### 5. 单句柄切分回退丢失 rapid 语义

`beginSplit()` 在不能 overlap 时会设 `m_rapidPendingStart=true`，等旧 final 后再 start。但 `finishSession()` 原来无条件把它清成 false，结果本应 `pre=0/tail=0` 的第二段退回普通模式，短按丢弃规则也失效。

现在 `finishSession()` 在 `m_restartPending && m_rapidPendingStart` 时保留 rapid 意图，等 `startSession()` 消费。Mock 增加 `begin_session_rapid` 记录，回归用例 `splitFallbackKeepsRapidMode` 验证回退路径确实走 rapid begin。

### 6. toast 长文本溢出

`Main.qml` 的 toast 宽度上限 520，但 `Text` 没有 `wrapMode`/`elide`。错误详情较长时会画出卡片。现在最多两行、超出省略，高度随内容在 34–60 px 之间变化。

## 未改的边界

- **commit 已发出后的取消**：`onCancel()` 仍然直接返回，不假装撤回已经写入目标框的文字。这是交付语义，不是 UI 状态问题。
- **`endAndStopNow()` 在 UI 线程最多等 100 ms**：仍是已知阻塞点，未改成异步。
- **物理 `press_w` 精确切分**：仍是串行 flush 到当前写位置，不是按音频帧号精确切；需要 per-session cursor 才能彻底解决。
- **真机 F8/Fcitx5 逐段文本验收**：本轮是 Mock/contract/broker 回归，没有在真实窗口里逐段核对文本。

## 验证

```text
voice-ui-tests       33 passed
voice-ui-broker-tests 7 passed
capture cargo test   13 + 8 passed
ctest                 2/2 passed
```

新增/修改用例覆盖：

- 晚到 release 不再额外等 G；
- Cancelling 内再按不会复活已 cancel 的后端；
- 取消后迟到的 finishing 不交付；
- 旧 ticket 的 focus_out 不取消新会话；
- 单句柄切分回退仍走 rapid begin；
- toast 长文本不溢出（QML smoke run 无 binding loop/error）。

## 下一步建议

1. 把 `m_lastSeq` 的代际过滤扩展到 `AsrCaptureBackend::onHandleSnapshot()`，不只丢旧 idle，也丢旧 `finishing/streaming`。
2. 给 `focus_out` 的 deferred target 清理补 broker 级用例；Controller 级已覆盖，协议级还没有。
3. 在 `Finalizing` 暴露取消入口前，先给 QML 一个 `deliveryInFlight` 只读属性；否则按钮会出现但点了没反应。
4. 真机验收优先测三条：G 窗口内失焦再按、切分回退短段、旧窗口 focus_out 迟到。
