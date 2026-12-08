# SessionCore 控制线程迁移与状态所有权拆分

日期：2026-12-08  
分支：`feature/slot-pool`  
提交：`ba17e14`、`4864790`

## 1. 目标与结论

把会话状态机从 GUI 线程拆到独立的 `voice-session-control` 线程，先做纯线程迁移，再按“状态所有权”拆出交付队列。目标不是降低云端 ASR 的首字延迟，而是让按键、采集启动和收尾路径不再被 GUI 长帧拖住。

结论：

- 无 GUI 阻塞时，控制线程 P50 约 41–44 µs，GUI 线程对象约 17–20 µs；跨线程会多约 25 µs 排队开销。
- GUI 阻塞 16 ms 时，GUI 线程对象 P50 被拖到 16.102 ms，控制线程对象仍为 40.7 µs。
- GUI 阻塞 50 ms 时，GUI 线程对象 P50 被拖到 50.102 ms，控制线程对象仍为 36.4 µs。
- 真实 ASR 下 `press1→Recording` 仍约 330 ms，`press2→Recording` 约 60 ms；线程迁移没有改变云端启动成本，只改变了“GUI 卡住时这段是否被额外放大”。
- broker 入口也已迁到控制线程。GUI 阻塞 60 ms 的测试中，press 写入到 begin 仍小于 25 ms，说明入口不再吃掉收益。

## 2. 线程与状态所有权

```mermaid
flowchart LR
  Addon[Fcitx5 addon] -->|QLocalSocket| Broker[TargetBrokerServer<br/>control thread]
  Broker --> Core[SessionCore<br/>control thread]
  Core --> Deferred[DeferredDeliveryQueue<br/>control thread]
  Deferred --> Threaded[ThreadedTextDelivery<br/>control → GUI 边界]
  Threaded --> Delivery[BrokerTextDelivery<br/>GUI thread]
  Delivery --> Broker
  Core -->|SessionUiState queued signal| Proxy[VoiceSessionController<br/>GUI proxy]
  Proxy --> QML[QML HUD]
  Core --> Backend[VoiceBackend / capture / ASR<br/>control thread]
```

拆分层级：

1. `SessionCore` 保留 session 状态唯一写权限：状态机、定时器、采集/ASR 调用、错误收口、target/sessionTarget。
2. `DeferredDeliveryQueue` 只拥有旧会话 deferred final 的三类状态：待交付文本、对应旧 target、是否有在途交付。它不决定 UI 是 Idle 还是 Error。
3. `ThreadedTextDelivery` 只做控制线程 → GUI 的交付请求与结果回投；`BrokerTextDelivery` 继续留在 GUI，安全使用 `QClipboard` / `QLocalSocket` / `QTimer`。
4. `VoiceSessionController` 退化为 GUI 代理：QML 属性镜像、invokable 转发、`deliveryEvent` 转发；不持有 session 状态，不跑定时器。
5. `TargetBrokerServer` 迁到控制线程，press/release/focusOut/disconnect 直接进入 Core；`sendCommit` 用 `BlockingQueuedConnection` 回到 server 线程写 socket。

## 3. 实测数据

### 3.1 GUI 阻塞对照（真实 Qt 事件循环，100 组）

| 场景 | GUI 线程对象 P50 | GUI 线程对象 P95 / max | 控制线程对象 P50 | 控制线程对象 P95 / max |
|---|---:|---:|---:|---:|
| 无阻塞 | 16.8–19.6 µs | — | 41.5–44.2 µs | — |
| GUI 阻塞 16 ms | 16.102 ms | 16.159 / 16.261 ms | 40.7 µs | 110.5 / 172.5 µs |
| GUI 阻塞 50 ms | 50.102 ms | 50.161 / 50.188 ms | 36.4 µs | 107.9 / 164.9 µs |

解释：收益等于绕过的 GUI 阻塞时长。无阻塞时，控制线程反而多约 25 µs；产品里的 `press2→Recording` 58 ms 主要是采集/ASR 启动，不是 GUI 队列，所以迁移不会直接把它降到 20 ms。

### 3.2 快速重按回归（真实 ASR，10 轮）

| 阶段 | press1→Recording 中位 | press2→Recording 中位 | lost |
|---|---:|---:|---:|
| 迁移前 | 324 ms | 58 ms | 0 |
| broker 入口迁移后 | 330 ms | 60 ms | 0 |
| deferred 队列拆分后 | 331 ms | 63 ms | 0 |

`press1` 的 300+ ms 是真实云端 session 建立成本；`press2` 的 60 ms 级是热备槽接管成本。两次改动的差异在 2–5 ms 内，属于同一量级的运行噪声，未出现状态链中断。

### 3.3 测试结果

- UI 测试 5/5 通过：`voice-ui-tests`、`voice-ui-broker-tests`、`voice-ui-snapshot-tests`、`voice-ui-control-thread-tests`、`voice-ui-deferred-queue-tests`。
- 控制线程测试新增 `brokerPressBypassesGuiBlock`：GUI 阻塞 60 ms 时，broker press 仍能在 25 ms 内进入 begin。
- 队列测试覆盖：同步交付不重发、缺 target 拒绝、按 ticket 删除只影响对应项、`clearPending` 保留在途标志。

## 4. 风险与边界

- `TargetBrokerServer::start()` 仍在 GUI 线程执行，连接建立后再 `moveToThread`。真实 addon 的连接时机和多次重连尚未做长跑。
- `sendCommit` 从 GUI 以 `BlockingQueuedConnection` 回到 server 线程。如果控制线程正在执行长操作，GUI 会被短暂阻塞；当前测到的启动路径没有出现可感知停顿，但需要长跑确认。
- GUI 阻塞现在只影响“显示与 QML 属性刷新”，不再影响 broker 入口和 Core 的按键处理。但 GUI 线程若在代理已经排队后阻塞，状态镜像会晚到，这是显示延迟，不是 ASR 链路延迟。
- 目前只拆出了 deferred 队列；`SessionCore` 仍保留完整状态机、定时器和当前交付编排。后续应按同一原则继续拆“状态所有者”，不能按功能名横切。

## 5. 下一步

1. 对 broker 重连和 `moveToThread` 做长跑，确认 `QLocalServer` 不丢连接。
2. 把当前交付的在途状态与 last result 从 Core 拆到交付服务，Core 只保留结果决策。
3. 对 `sendCommit` 的阻塞过桥做 P99 延迟采样，确认是否需要用队列化写 socket 替代。
4. 补 GUI 长帧下的 QML 状态镜像延迟数据，区分“控制路径”和“显示路径”。
