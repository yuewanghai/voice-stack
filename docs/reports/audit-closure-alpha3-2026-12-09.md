# Voice Stack 5.0.0-alpha3 审计收口报告

日期：2026-12-09  
代码基线：`a26301f` 之上本轮修改  
分支：`feature/slot-pool`

## 结论

本轮把上一轮审计里“会产生实际后果”的问题分两批落地了：

- 第一批修隐私级开麦门禁、票据生命周期、收尾卡死。
- 第二批修 broker 半行/无界缓冲、deferred 无界增长、ring 提交竞态、VAD 失败不重启、300 秒丢交付、partial 残留、退出无限等待。

UI 全量回归 14/14 通过；capture 30 passed / 4 ignored；ASR ABI4 98 passed / 3 ignored；真实 provisional 与 ORT 1.22 下的 VAD 冒烟均通过。

## 第一批：高优先级

### 1. 过期敏感票据绕过开麦门禁

原逻辑是：

```cpp
if (m_target.isValid() && m_target.sensitive) { ... return; }
```

票据过期后 `isValid()==false`，整个条件短路，敏感目标仍会进入 `startSession()`，先开麦并把音频送到云端，直到 commit 阶段才被拦。

现在拆成显式门禁 `rejectUnusableTarget()`：

- 只要目标带 ticket 且 `sensitive==true`，无论是否过期，都在采集前拒绝。
- 只要目标带 ticket 且 `!isValid()`，也拒绝，并提示重新聚焦。
- 无 ticket 的全局热键/Mock 场景不受影响。

同时新增探针事件 `capture_denied`，带 `reason=sensitive|lease_expired`，不记录输入文本。

回归：`expiredSensitiveTargetStillDoesNotStartCapture`，确认过期敏感票据不会出现 `capture_begin`/`dispatch_start`。

### 2. Addon 票据 TTL 与单次按住不一致

原来 `ticket_id` 只在第一次 focus 时生成，`m_ticketCreatedAt` 也只在 focus/arm 时更新；`ensureTicket()` 看到已有 ticket 就直接返回。用户在同一个输入框停留超过 330 秒后再按，拿到的是过期票。

现在：

- `ensureTicket()` 每次新按下都刷新 `m_ticketCreatedAt`，ticket_id 保持不变。
- `handleCommit()` 增加票据过期兜底：过期直接返回 `TargetUnavailable`，不把文本插进一个已失效的焦点。

ticket_id 不变是为了让 deferred 旧 final 仍能用同一目标提交；TTL 只限制“这张票还能不能代表当前焦点”。

### 3. Finalizing 心跳无限重置 6 秒计时器

原来 `asrState=="finishing"` 每帧都 `m_finalizeTimer.start()`。ASR 收尾期间 500 ms 心跳会持续带 `finishing`，6 秒计时器永远到不了。

现在只在首次进入 Finalizing 时启动计时器；后续 `finishing` 心跳只更新状态，不重置 deadline。

回归：`repeatedFinishingDoesNotResetFinalizeTimeout`，用 100 ms 心跳持续 6.3 秒，确认最终进入 Error 且错误为“没等到最终结果”。

## 第二批：健壮性与长口述

### 4. Broker 部分写拼坏协议行

原 `send()` 只要 `write()` 返回值不等于整行长度就直接返回 false，但半行已经进了 socket；下一次发送会把新行接在半行后面，addon 收到坏 JSON。

现在：

- 未写出的尾部留在 `m_writeQueue`。
- `bytesWritten` 回调继续续写。
- 单行上限 512 KiB，发送队列上限 1 MiB。
- 断开时清空队列。

### 5. Broker 入站缓冲无界

`onReadyRead()` 只按换行切分，不限制单行/总缓冲。同 uid 的本地进程可以持续灌数据把 broker 内存拖爆。

现在总缓冲超过 1 MiB 直接关闭连接，按 fail-closed 处理。

### 6. Deferred 队列无界

旧会话 final 一直失败时，`m_queue` 会无限 append。

现在固定上限 64 条，超过时丢最旧的一条并计数；`SessionCore` 把丢弃增量写进 `deferred_overflow` 探针和 `deferred_drop_total` 统计。

回归：`overflowDropsOldest`，74 条提交后确认只保留最近 64 条、丢 9 条、最旧的在途项仍按顺序交付。

### 7. Ring commit 竞态

原 `commit_if_same(n, seq)` 只校验 `r_seq`，然后调用 `commit(n)`；`commit()` 重新读取当前 `r` 再加 n。如果生产者在这两步之间溢出并推进了 `r`，消费者会从新 `r` 再加 n，多跳一个窗口。

现在 `peek_window()` 一并返回 `{n, r, seq}`；`commit_if_same(window)` 用 CAS 校验窗口起点仍是 peek 时的 `r`，再推进到 `r+n`。生产者已经推走时 CAS 失败，调用方下一轮从新窗口重新开始。

生产路径三处消费者都已改为带窗口提交；ring 压力测试继续通过。

### 8. VAD 失败后永久回退

原 `vad_loop()` 模型加载失败直接 `return`，推理失败也 `return`；之后整个 capture 生命周期都退回原始能量门，UI 只能看到日志。

现在：

- 加载/推理失败时先保留原始能量门兜底。
- 500 ms 起退避，翻倍到 8 秒，周期性重载模型。
- 重载成功后恢复 `vad_state=2`、关闭原始门、重置 epoch/cursor。
- 失败次数继续累加在 `vad_errors`。

### 9. 300 秒硬上限不交付已有文本

原来到 300 秒直接 `failSession()`，`m_finalText` 不会自动交付，只能靠用户在错误卡片里点“复制”。

现在：

- 如果已有 final 文本，先 `clearRestartPending()`，再走正常 `finishSession()` 交付。
- 交付后再 `cancel()` 后端；`finishSession` 已把 `sessionActive=false`，随后 `failed/idle` 快照不会把状态重新拉回 Error。
- 只有完全没有文本时才报 1013。
- 探针新增 `wall_clock_graceful`。

这仍然是“到 300 秒收口”，不是“无限长口述自动按句末续接”。分段续接属于下一阶段架构项。

### 10. Final 后 partial 残留

原 `SnapshotTextAccumulator::applyText()` 只在 composing 非空时更新 partial，`composing:null` 会保留上一句半句。

现在 `SnapshotFrame` 增加 `hasComposing`，区分：

- 心跳帧没带 composing 字段：保留旧 partial。
- 显式 `composing:null`：清空 partial。

回归：`clearsPartialOnExplicitComposingNull`；原有 `keepsPartialWhenComposingEmpty` 仍通过。

### 11. 退出无限等待

原 `shutdown()` 全部用 `BlockingQueuedConnection`，最后 `m_thread->wait()` 无超时；控制线程卡住时 GUI 永远退不出。

现在跨线程操作改为 `QueuedConnection + QSemaphore::tryAcquire`：

- 删除 core：2.5 秒。
- 迁移 backend/broker、销毁 delivery adapter：各 1.5 秒。
- 线程 `wait(3000)`，超时打 critical 并 `terminate()` 作为退出阶段最后手段。

## 测试结果

| 套件 | 结果 |
| --- | --- |
| UI `ctest` | 14/14 passed |
| capture lib | 30 passed / 4 ignored |
| ASR ABI4 lib | 98 passed / 3 ignored |
| 真实 provisional | 3 passed |
| ORT 1.22 下 provisional+VAD | 3 passed |
| Fcitx5 addon 编译 | 通过 |

新增回归：

- `expiredSensitiveTargetStillDoesNotStartCapture`
- `repeatedFinishingDoesNotResetFinalizeTimeout`
- `overflowDropsOldest`
- `clearsPartialOnExplicitComposingNull`

## 尚未闭环

这些不是代码 bug，而是环境/产品边界，需要单独验收：

1. **系统级安装仍是 alpha1**。本轮构建的 DEB 需要用户桌面终端执行 `sudo dpkg -i` 后，才能在真实 Fcitx5 密码框复验“过期票据 + 敏感框”组合。
2. **Debian 12 / Ubuntu 24.04 兼容性未验证**。当前二进制基线是 glibc 2.38+/Qt 6.8，旧发行版不能直接装；本机没有 Docker/Podman 做旧基线重建。
3. **300 秒真实长口述未做 5 分钟录音实测**。逻辑回归覆盖了收尾计时器和交付路径，但没有用 300 秒真实音频跑端到端。
4. **完整三层租约未重构**。本轮把“票据有效性、敏感判断、单次会话、提交”分别收口到了明确门禁和 CAS，但没有把 `TargetLease/SessionLease/CommitToken` 做成独立类。当前实现已消除已知绕过，架构级统一仍是后续工作。
