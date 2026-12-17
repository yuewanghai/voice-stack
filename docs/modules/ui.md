---
status: current
version: 5.0.0-alpha.1
verified_commit: 31e29fb
scope: src/ui
---

# UI 工程与交互（src/ui）

5.0 的 UI 已经接上真实主路径：`VoiceSessionController` + Mock/真实 ASR 后端 + Qt Quick HUD，Fcitx5 addon 通过 Unix socket 捕获 `InputContext` 和 `TargetTicket`，最终走 `InputContext::commitString()`。真实 ASR 单链路和“真实 ASR + 真实 Fcitx5 commit”的同进程组合都已跑通一次；后者在 X11 + Fcitx5 5.1.12 + 虚拟麦克风下提交了 13 字。桌面焦点抢占仍是测试环境风险，不能把这次结果直接等同于多桌面产品验收。AT-SPI/libei/剪贴板 sink、Workbench、Wayland 仍未完成。

## 1. 实施状态

| 部件 | 状态 | 代码 |
| --- | --- | --- |
| `VoiceSessionController` | 已实现 | `src/ui/controller/voice_session_controller.*` |
| Mock ASR/capture 后端 | 已实现 | `src/ui/controller/mock_backend.*` |
| 真实 ASR/capture 适配器 | 已编译，未做端到端验收 | `src/ui/controller/asr_capture_backend.*` |
| Mock 文本交付 | 已实现 | `src/ui/controller/mock_text_delivery.*` |
| HUD（QML） | 已实现，可 `--demo` 跑状态链 | `src/ui/qml/Main.qml`、`Capsule.qml` |
| Workbench | 未实现 | — |
| Fcitx5 target broker（UI 侧 server） | 已实现 | `src/ui/broker/target_broker_server.*` |
| Fcitx5 addon（Client） | 已实现，已在本机 Fcitx5 5.1.12 加载 | `src/ui/fcitx5/voice_broker_addon.cpp` |
| Broker 文本交付 | 已实现，真实 commit 已验证 | `src/ui/broker/broker_text_delivery.*` |
| AT-SPI / libei / 剪贴板 sink | 未实现 | — |
| 契约测试 | QtTest 49 passed（UI 35 + broker 7 + snapshot 7） | `src/ui/tests/` |

已做的验证：

- `cmake -S src/ui -B build/ui && cmake --build build/ui -j4` 通过。
- `ctest --test-dir build/ui --output-on-failure`：3/3 passed（UI 35 + broker 7 + snapshot 7）。
- `QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo` 可加载 QML，无 QML 绑定错误。
- `voicebroker` addon 在 Fcitx5 5.1.12 中加载，`voicebroker: connected to voice-stack UI`。
- 真实链路验证：`voice-ui --broker` + Fcitx5 addon + `zenity --entry`，按 F8 后目标输入框收到 `你好，这是语音输入的测试文本。`，addon 日志记录 `commitString` 已发送。

未做的验证：真实麦克风 + 真实云端 + 真实 Fcitx5 目标窗口的端到端提交；多显示器/缩放；Wayland；崩溃注入；AT-SPI/libei 降级。

## 2. 进程与持有关系

当前可执行文件是独立 UI 进程，不是 Fcitx5 插件；Fcitx5 addon 只做薄 target broker。进程模型已经是「Fcitx5 addon 做薄 target broker + 独立 UI 进程持有 ASR/capture」：

```mermaid
flowchart LR
  Key[Fcitx5 热键/InputContext] --> ADD[Fcitx5 addon<br/>target broker]
  ADD -->|Unix socket<br/>ticket / commit / cancel| UI[UI 进程<br/>VoiceSessionController]
  UI -->|create / begin / end / lease| CAP[capture]
  CAP -->|feed_pcm| ASR[asr]
  ASR -->|snapshot_cb| UI
  UI --> HUD[QML HUD]
  UI -->|DeliveryResult| ADD
```

硬边界：

- 一个 ASR 句柄一个 writer；只有 controller 调 backend。
- QML 不碰 `qwen_asr_*` / `qwen_capture_*`，只读 `Q_PROPERTY`、调 `Q_INVOKABLE`。
- addon 持有 `InputContext` 和 `TargetTicket`；UI 不猜焦点、不直接向任意窗口注入。
- UI 崩溃：socket 断开，addon 立即作废 ticket、释放按住的键；ASR lease 在 4.5 s 内硬收尾。
- addon 崩溃：UI 收到断开，取消会话，不继续上传。

socket 层和 addon 已实现。UI 侧是 `TargetBrokerServer`，addon 侧是 `VoiceBrokerAddon`；两者用一行一个 compact JSON 的 Unix socket 协议通信，权限 0600，并对端 uid 做 `SO_PEERCRED` 校验。

## 3. UI 状态机

```mermaid
stateDiagram-v2
  [*] --> Disabled
  Disabled --> Idle: backend.initialize 成功
  Idle --> Arming: onHotkeyPressed
  Arming --> Recording: ASR snapshot state=streaming
  Arming --> Error: begin 返回非 0
  Arming --> Error: 8 s 内未进入 streaming（1012）
  Recording --> Finalizing: onHotkeyReleased
  Finalizing --> Idle: final 交付成功 / 无文本
  Finalizing --> Recording: 收尾期间又按下，旧 final 交付后自动接上
  Finalizing --> Error: 交付失败 / 6 s 收尾超时
  Arming --> Cancelling: onCancel / onFocusOut
  Recording --> Cancelling: onCancel / onFocusOut
  Finalizing --> Cancelling: onCancel / onFocusOut（无交付在途）
  Error --> Cancelling: dismissError / 1014 后按 F8
  Cancelling --> Idle: 收到 ASR idle / 2 s 兜底
  Cancelling --> Arming: idle 后仍有按住的热键
  Error --> Idle: 交付成功
```

| UI 态 | 触发 | HUD | 定时器 |
| --- | --- | --- | --- |
| `Disabled` | 初始化失败、退出 | 隐藏 | 全部停止 |
| `Idle` | 初始化成功、交付完成、取消 | 隐藏 | 全部停止 |
| `Arming` | 按下热键，`beginSession()` 已接受 | 蓝点 + “正在连接…” | UI tick 100 ms、lease 1 s、arming 8 s |
| `Recording` | 快照 `state=streaming` | 红点 + 计时 + 12 格电平 + partial | 同上 |
| `Finalizing` | 松开热键，`endAndStop()` 已接受 | 蓝点 + “正在收尾…” + 最后 partial | finalize 6 s |
| `Cancelling` | 已发 `cancel()`，等 ASR idle 或 2 s 兜底 | 蓝点 + “正在取消…” | cancel 2 s |
| `Error` | ASR `failed`、begin/end 失败、交付失败、6 s 超时、Arming 8 s 超时 | 错误标题 + 详情 + 动作 | 全部停止 |

实现要点：

- `onHotkeyPressed` 只在 `Idle`，或在 `Error + Retry + 无待交付文本` 时直接开新会话；`Cancelling` 期间按下记 `PendingStart::AfterCancel`，等 idle 后再开；`Finalizing` 期间按下记 `PendingStart::AfterFinal`，并立刻 `prearmSession()` 打开采集，但不 `begin` ASR 任务。旧 final 交付完成、且按键仍按住时才 `startSession()`。若按键在 `Finalizing` 里已经松开，则清 pending 并 `discardPrearm()`，不会开一个没人按住的会话。
- 会话目标在 `startSession()` 时快照到 `m_sessionTarget`。`Finalizing` 期间第二次按下会把 `m_target` 更新成新窗口的 ticket，但旧 final 仍只投递到 `m_sessionTarget`；旧交付完成也不再无条件 `invalidateTarget()`，避免把新 ticket 作废导致第二段 3001。
- `onHotkeyReleased` 以 `m_sessionActive` 为准，`Arming/Recording` 以及“首帧 idle 把状态压回 Idle”的短按竞态都接受；先 `capture_end`，再 `dispatch(stop)`；成功后启动 6 s finalize timer。
- `onCancel` 与 `onFocusOut` 先进入 `Cancelling`，清空文本、作废 ticket，等 `backend->cancel()` 的 idle 快照或 2 s 兜底后回 `Idle`；`onFocusOut` 额外把 `deliveryOutcome` 标成 `TargetUnavailable`。`m_deliveryInFlight` 为 true 时两者都不生效——commit 已经发出，取消不能撤回目标框里已经写入的文字，结果由交付回调定性。
- lease 定时器在 UI 线程，1 s 一次；只覆盖 `Arming/Recording`。它证明 UI 事件循环还活着，不能放后台线程。
- 快照按 `seq` 去重；`committed_tail` 按 `sid` 去重；`ended_seq > 0` 是收尾信号之一。
- 300 s 墙钟在 UI tick 里兜底：到点 `cancel()` + 1013。
- 6 s finalize 超时：`cancel()` + `UI_ERR_FINALIZE_TIMEOUT`，不无限等。
- Arming 看门狗 8 s：`begin` 已接受但迟迟没有 `streaming`，到点 `cancel()` + 1012，避免挂到 300 s 墙钟；进入 `streaming/finishing/failed` 或 release/cancel/focus-out 时停止。

## 4. 文本交付：target lease + 能力阶梯

ADR-0005 是权威决策，这里只列 UI 消费的契约。核心是**会话开始时绑定目标，结束时只向这个目标交付**；失败就显式失败，不自动改投新焦点。

```mermaid
flowchart TD
  S[会话开始] --> T[捕获 TargetTicket<br/>ticket_id / app_id / focus_epoch / sensitive / TTL]
  T --> R{目标仍聚焦且未敏感?}
  R -->|否| L[TargetUnavailable / SensitiveBlocked]
  R -->|是| P[ProtocolSink<br/>Fcitx5/IBus commitString]
  P -->|成功| I[Inserted]
  P -->|失败/无法确认| U[TargetUnavailable / OutcomeUnknown]
  U --> A[AtspiSink<br/>仅无 ticket 或显式选择]
  A --> C[CompositorSink<br/>libei/合成器，显式授权]
  C --> B[ClipboardSink<br/>仅用户主动复制]
  B --> X[Unsupported / CopiedFallback]
```

| 结果 | 含义 | UI 动作 |
| --- | --- | --- |
| `Inserted` | 通过原生通道写入 | 短暂成功 toast，回 `Idle` |
| `CopiedFallback` | 已复制，等待用户粘贴 | 提示“已复制，请粘贴” |
| `TargetUnavailable` | 目标失效/焦点变化 | 重试插入 / 复制 / 放弃 |
| `SensitiveBlocked` | 密码或敏感输入框 | 拒绝，不自动复制 |
| `Unsupported` | 目标不支持任何通道 | 复制 / 放弃 |
| `OutcomeUnknown` | 可能已写入，无法确认 | 提示检查，不自动重试/复制 |

不可违反的规则：

- 有 ticket 时只走 `ProtocolSink`；commit 失败不自动改投 AT-SPI 或剪贴板。
- `SensitiveBlocked` 不复制、不重试。
- `OutcomeUnknown` 不自动重试、不自动复制；只允许用户点“知道了”后检查目标。
- partial 只进 HUD，不写 client preedit；final 一次性提交，避免目标中途失效留下半句话。
- 胶囊必须 non-activating；否则胶囊一抢焦点，ticket 立即被 focus-out 作废。

## 5. Fcitx5 target broker 与真实 commit

### 5.1 进程与 socket

- UI 进程启动 `TargetBrokerServer`，`QLocalServer` 监听 Unix domain socket。
- Fcitx5 addon 启动时尝试连接；失败则每 1 s 重连，成功后发 `hello`，收到 `hello_ack` 才认为 `connected`。
- 默认路径：`$VOICE_STACK_UI_SOCKET`；否则 `$XDG_RUNTIME_DIR/voice-stack-ui-<uid>.sock`；再否则 `/tmp/voice-stack-ui-<uid>.sock`。
- socket 创建后 `chmod 0600`；server 用 `SO_PEERCRED` 校验客户端 uid，不是同一用户直接断开。
- 一个 UI 实例只接受一个 broker 连接；第二个连接立即拒绝。

```mermaid
sequenceDiagram
  participant A as Fcitx5 addon
  participant S as TargetBrokerServer(UI)
  participant C as Controller
  participant D as BrokerTextDelivery
  participant I as InputContext

  A->>S: connect + hello
  S-->>A: hello_ack
  Note over A: FocusIn => watch(InputContext), ++focus_epoch
  A->>A: F8 press => new ticket
  A->>S: press(ticket)
  S->>C: setTargetTicket + onHotkeyPressed
  C-->>C: Arming -> Recording
  A->>S: release
  S->>C: onHotkeyReleased
  C->>D: deliver(finalText, ticket)
  D->>S: sendCommit(request_id, ticket_id, focus_epoch, text)
  S->>A: commit
  A->>I: commitString(text)
  A->>S: commit_result(outcome)
  S->>D: finish(request_id, outcome)
  D->>C: handleDelivery
```

### 5.2 协议

一行一个 compact JSON，`type` 区分消息：

| 方向 | type | 关键字段 | 说明 |
| --- | --- | --- | --- |
| addon → UI | `hello` | `protocol=1`、`pid` | 建立连接 |
| UI → addon | `hello_ack` | `protocol` | 版本匹配才继续 |
| addon → UI | `press` | `ticket` | F8 按下，携带 ticket |
| addon → UI | `release` | — | F8 松开 |
| addon → UI | `focus_out` | `ticket_id` | 焦点离开/敏感切换/断开 |
| addon → UI | `cancel` | `ticket_id` | 录音中按 Esc；Core 校验 ticket 后取消 |
| UI → addon | `commit` | `request_id/ticket_id/focus_epoch/text` | 请求提交 |
| addon → UI | `commit_result` | `request_id/outcome/detail` | 提交结果 |
| 任一方 | `error` / `hello_error` | `detail` | 协议或状态错误 |

`outcome` 字符串与 `DeliveryOutcome` 一致：`Inserted / CopiedFallback / TargetUnavailable / SensitiveBlocked / Unsupported / OutcomeUnknown`。

### 5.3 addon 的 ticket 与校验

- `EventType::InputContextFocusIn` 时 `context->watch()`，`focus_epoch++`，清空旧 ticket。
- F8 按下时生成 `ticket_id = UUID`，`created_at` 为 UTC，`expires_at = created_at + 330 s`；`sensitive` 取 `CapabilityFlag::PasswordOrSensitive`。330 s 比 Controller 的 300 s 会话硬上限多 30 s，避免长口述在最终 commit 前刚好过期。
- F8 在 `EventWatcherPhase::PreInputMethod` 截获；只有 `connected`、`keyEvent.inputContext()` 有效且 `hasFocus()` 时才 `filterAndAccept()`。UI 不在线时 F8 原样放行，避免变成死键。
- `onKeyEvent` 以 `keyEvent.inputContext()` 为权威，不依赖 FocusIn 事件先到。context 变化时更新 `m_context`、`focus_epoch++`、清 ticket；如果 `m_keyHeld` 仍为 true，说明只是焦点切换后的自动重复，过滤该 press，不新开 session；旧 session 先发 `focus_out` 取消。
- X11 自动重复会成对发送 release + press。addon 在 release 时先查 `XQueryKeymap`：物理键已抬起就立即发 `release`；只有物理键仍按下才进入 45 ms 的自动重复确认窗。若窗内收到下一次 press，且两次事件的 X server 时间戳差 ≤ 15 ms，判为自动重复，撤销 release、不新开 session；否则判为真实“松开再按”，先结束旧段，再按新 press 开新 session。真实松键的 `recv_delay_ms` 已实测为 0–1 ms。
- `m_keyHeld` 与 `m_pressed` 分离：`m_keyHeld` 从首次 press 持续到真正 release；`m_pressed` 只表示当前 session 已开始。`onFocusOut` / `onCapabilityChanged` 只清 `m_pressed`，保留 `m_keyHeld`，所以失焦后按住不放，后续自动重复 press 全部被过滤，松键也不会提交到新窗口。
- 焦点宽限只在 addon 侧：`onFocusOut` 先启动 400 ms `m_focusOutTimer`，不立刻发 `focus_out`；同一 `InputContext` 在宽限内 `FocusIn` 则撤销 timer、保留 ticket 和 session。新 context、密码字段、`focus_out` 到期、或松键时仍在宽限内，都立即 `focus_out` 并取消本次会话。`focus_out` 一旦到达 Controller，仍是原来的立即取消路径。
- 提交前校验：context 仍有效、`hasFocus()`、`ticket_id` 匹配、`focus_epoch` 匹配、不是敏感字段、文本非空。任一失败返回显式 `TargetUnavailable` / `SensitiveBlocked` / `Unsupported`。
- `commitString()` 返回值无法证明客户端已写入，所以 addon 返回 `Inserted` 的语义是“已发给前端”，不是“客户端确认落字”。
- 录音过程中切到密码框：addon 发 `focus_out`，UI 取消本次会话，不提交。
- UI 断开：addon 立即作废 ticket、清空 `m_pressed`，并开始重连；UI 侧 `brokerDisconnected` 触发 `onFocusOut`，取消会话。

### 5.4 交付侧

`BrokerTextDelivery` 实现 `TextDelivery` 的 `ProtocolSink`：

- `deliver` 检查敏感、ticket 有效性、server 连接；不满足直接回调显式错误。
- 写 `commit` 后启动 800 ms 超时；addon 未回 `commit_result` 则返回 `OutcomeUnknown`，不自动重试。
- `copy` 只在用户显式调用时走系统剪贴板，返回 `CopiedFallback`。
- `TextDelivery` 已改为异步回调；Controller 用 `QPointer` 保护回调，避免 delivery 晚到访问已销毁对象。
- final 不再并发直写 `commitString`。`OrderedDeliveryQueue` 在每次 `startSession` 时用 `session_seq` 登记目标；`deliverFinal` 入队；`resolve` 标记空文本、取消或丢弃；`pump` 只允许 `m_nextSeq` 队头交付。后开始的会话即使先拿到 final，也不能越过先开始的会话；旧会话的晚到 final 只更新后台文本，不改写新会话 UI。

### 5.5 已验证的真实链路

```bash
# 终端 1：UI broker + mock ASR
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --broker

# 让 Fcitx5 找到本地 addon（仅测试环境）
FCITX_ADDON_DIRS="$HOME/.local/lib/fcitx5:/usr/lib/x86_64-linux-gnu/fcitx5" \
FCITX_DATA_DIRS="$HOME/.local/share/fcitx5:/usr/share/fcitx5" \
DISPLAY=:0 fcitx5 -r -D

# 终端 2：目标输入框
DISPLAY=:0 zenity --entry --title="voice-test"
# 聚焦后按 F8，松开；目标框收到 Mock 最终文本
```

本机验证结果：`zenity` 返回 `你好，这是语音输入的测试文本。`；Fcitx5 日志出现 `voicebroker: committed`。这证明 addon 的 F8 捕获、ticket 传递、UI commit 请求、`InputContext::commitString` 和 `commit_result` 回传全链路可用。

addon 按键回归（真实 Fcitx5 5.1.12 + X11，目标为 Qt Widgets `QLineEdit`）：

| 用例 | 结果 |
| --- | --- |
| 快按 F8 | 目标收到 1 次固定文本 |
| 长按 F8 3 s | 只提交 1 次，无自动重复导致的重复句 |
| 连续两次 F8 | 目标出现 2 次文本，无叠加 |
| 录音中把焦点切到 Firefox 再松键 | 原目标无文本，新窗口不提交 |
| 密码框（`--password`） | 无文本、无 commit |
| 短按 0.2 s | `start rc=0` → `stop rc=0`；无提交；不再等到租约到期 |
| 录音中短暂失焦 150 ms 再回原目标 | 400 ms 宽限内继续；目标收到 1 次 commit，无 `focus grace expired` |
| 录音中失焦 700 ms 再回原目标 | 宽限到期发 `focus_out`；目标无文本、无 commit |
| 无语音 6 s | 无提交；累计 `fed_bytes` 从 185948 增到 370916，本次静音新增约 185 KB（约 5.8 s），说明静音也会上传 |
| 录音中杀 UI | 无提交；F8 原样落到目标窗口；UI 重启后 addon 自动重连并可继续提交 |
| 录音中销毁虚拟麦克风节点 | `voice-ui: error 1014 capture lost`，无提交；目标窗口无文本 |

### 5.6 真实 ASR + 真实 commit 验证

`--real --broker` 同时启用真实 C ABI 和 Fcitx5 target broker。PipeWire `module-pipe-source` 虚拟麦克风按实时速率灌入 16 kHz/mono/S16 TTS，目标为 Qt Widgets `QLineEdit`。

结果（X11 + Fcitx5 5.1.12）：

- 目标收到 `这是一次真实语音输入测试。`，`inputMethodEvent` 记录一次 commit，字段为 13 字。
- `voicebroker: F8 press` 1 次、`F8 release` 1 次、`committed13chars` 1 次，无重复提交。
- `capture-stats`：`fed_bytes=185948`、`rejected_bytes=0`、`dropped_bytes=0`、`xruns=0`、`neg_rate=48000`。
- 测试期间用 50 ms 焦点守护把焦点固定在目标窗口，焦点变化 0 次。

`preroll_ms=0` 时文本精确；`preroll_ms=256` 以前会把整段 256 ms 历史带入首句，若历史里已有同一句话会出现前缀重复。2026-12-08 起 capture 改为自适应 pre：按 64 ms 网格只发“结束点距按键不超过 64 ms”的连续语音后缀，全静音发 0，孤立的上一句远距离尾音也发 0；因此同样默认 `256 ms`，实际 pre 可能是 0/64/128/192/256。

### 5.7 测试中修复的短按泄漏

真实 ASR 在 `start` 被接受后会先推一帧 `state=idle` 的快照。旧 Controller 把这个快照解释为“会话已结束”，把 `Arming` 压回 `Idle`；短按如果在这帧之后、`streaming` 之前松键，`onHotkeyReleased` 会因状态是 `Idle` 直接返回，session 一直挂到租约软/硬到期。

修复：

- 增加 `m_sessionActive`，表示 UI 已请求后端启动、尚未 `end/cancel`。
- `onHotkeyReleased` 以 `m_sessionActive` 为准，不再只看 UI 状态。
- `applySnapshot` 的 `idle` 分支只在 `!m_sessionActive` 时把 `Arming` 压回 `Idle`。
- 新增 UI 契约用例 `shortPressStopsWithoutWaitingLease`，让 Mock 也模拟“首帧 idle”。

真实短按 0.2 s 复测：`asr start dispatch rc=0` → `asr stop dispatch rc=0`，目标无文本、无 commit，没有租约到期日志。

### 5.8 启动看门狗与焦点宽限（d30711e）

`VoiceSessionController` 增加 8 s `m_armingTimer`：`beginSession()` 成功后启动；收到 `streaming/finishing/failed`、release、cancel、focus-out、shutdown 时停止；超时且仍 `sessionActive && Arming` 时 `cancel()` + 1012。新增契约用例 `armingTimeoutCancelsHungStart`，用 80 ms 超时 + `setNeverStreaming(true)` 断言进入 `Error`、出现 `dispatch_cancel`、backend 不再 active。

addon 增加 400 ms 焦点宽限：录音中短暂失焦不立即取消；同一 context 回来则继续。X11 + Fcitx5 5.1.12 + Qt `QLineEdit` 的真实组合测试：

- 失焦 150 ms 后回到原目标：目标收到 1 次 `语音输入测试。`（7 字），无 `focus grace expired`；同一 PCM 的无失焦基线也是 7 字，说明宽限没有改变这次样本的提交结果。
- 失焦 700 ms 后回到原目标：Fcitx 日志出现 `voicebroker: focus grace expired`，目标无文本、无 commit。
- 密码字段仍走立即 `focus_out`，不进入宽限。
- 宽限期间松键：addon 直接发 `focus_out`，不向旧 target 发 `release`，避免旧窗口收到半段提交。

`ctest --test-dir build/ui --output-on-failure` 仍为 2/2；`voice-ui-tests` 含 10 个契约用例。

### 5.9 拔麦 1014 与热键重试（56732b4）

真实拔麦在 PipeWire 里不一定把流打成 `ERROR`，也可能只变成 `PAUSED` 或干脆不再出 buffer。旧采集层在“已喂过帧、随后无帧”时会一直等到 ASR 租约软到期，UI 只看到“收尾中”，不知道是设备掉了。

`56732b4` 补了两层：

- capture drain 增加 1.2 s 无帧看门狗：`first_fed` 之后连续 1.2 s `ring.peek()==0`，或 `begin` 后 1.2 s 一帧都没喂进去，都置 `active=false` 并 `dispatch({"cmd":"cancel","reason":"capture_lost"})`。ASR 记 1014 并推 `failed` 快照。
- Controller 的 `dismissError()` 先 `backend->cancel()`，避免 ASR 还停在上一任务、下一次 `begin` 直接拿 1003。`onHotkeyPressed` 在 `Error + Retry + 无待交付文本` 时先复位错误再开新会话；HUD 的“重试”在没有 final 文本时也只复位到 Idle，不再是无动作按钮。

实测（X11 + Fcitx5 5.1.12 + 虚拟 `module-pipe-source`）：

- 录音 1 s 后销毁源节点：约 1.2 s 后出现 `voice-ui: error 1014 capture lost`，目标无新 commit；松键不再向旧 target 提交。
- 恢复源节点后按 F8：控制器清错并 `asr start dispatch rc=0`，说明热键重试路径成立；但本夹具重载 `module-pipe-source` 后第二次采集仍报 1014，虚拟源不能替代物理 DM30 的热插拔验收。
- `voice-ui-tests` 新增 `hotkeyRetryAfterCaptureLost`：Mock 推 1014 失败快照后，再按 F8 能进入新 `Recording`，`dispatch_start` 至少 2 次。

### 5.10 HUD 输入穿透、单实例与错误收口

本轮把 HUD 从“视觉透明”推进到“输入透明”，并补了单实例、统一错误收口、交付防重入和取消入口。

**输入穿透**：`QQuickView` 仍是 760×150 的透明窗口，但 `main.cpp` 会按 QML 里 `objectName=capsule` / `objectName=toast` 的实际可见区域动态 `setMask()`。胶囊和 toast 之外的区域不接收鼠标，点击会落到下面的目标应用；Idle 且 toast 已消失时 mask 缩成 1×1，窗口存在但不拦截任何点击。X11 下用 `xwininfo -shape` 验证：录音态 shape 为 `460x68+150+68`，Idle 为 `1x1+0+0`。

**单实例**：`main.cpp` 在 `QStandardPaths::RuntimeLocation` 下拿 `voice-stack-ui-<uid>.lock`（`QLockFile`）。第二个进程拿不到锁就打印 `already running; second instance exits` 并返回 0，不再执行 `TargetBrokerServer::removeServer()` 抢走第一个进程的 socket。验证：第一个 `--demo` 运行中启动第二个，第二个退出码 0、进程数仍为 1。

**错误统一收口**：Controller 新增 `failSession(code, text, detail, action)`。所有会话中途失败——`onBackendError`、快照 `failed`、Arming 8 s 超时、6 s 收尾超时、300 s 硬上限——都先停 `m_uiTimer/m_leaseTimer/m_finalizeTimer/m_armingTimer`、把 `m_sessionActive=false`、进入 `Error`，再 `backend->cancel()`。先置 Error 是为了让 `cancel()` 同步回推的失败快照直接返回，不递归。这样不会留下“UI 已报错、ASR 还在跑”的半开状态。`dismissError()` 之后旧任务的 `failed` 快照如果晚到，`Idle + 无活跃会话` 会被忽略，不会把已复位错误再弹回来。

**交付防重入**：`retryDelivery()` 和 `deliverFinal()` 共用 `m_deliveryInFlight`。结果未返回前再次点“重试”不会发第二次 commit；`handleDelivery()` 和 `dismissError()` 清位。测试用 `MockTextDelivery::setDefer(true)` 挂起回调，验证双击重试只产生 1 次交付。

**取消入口**：`Arming/Recording` 时按 Esc 取消。addon 在 `onKeyEvent()` 拦截 Esc，发送 `cancel`（带当前 `ticket_id`），并吃掉 press/release 整段序列；空闲 Esc 不拦截，原样交给应用。Core 的 `onCancelForTicket()` 只接受当前会话或当前 target 的 ticket，避免旧取消误杀新会话。经典胶囊不再显示鼠标“取消”文字，`timer` 右边距从 60 px 收回 18 px。

**取消竞态收口**：真实后端 `cancel()` 之后 ASR 不一定立刻推 `idle`；如果用户马上再按 F8，旧实现会直接 `begin`，AsrCaptureBackend 可能返回 1003（已有任务）。本轮新增 `Cancelling` 瞬态：`onCancel/onFocusOut/dismissError/failSession` 先把状态置 `Cancelling`、停四个会话定时器，再发 `cancel()`；只有收到 ASR `idle` 才 `finishCancel()`。`onHotkeyPressed` 在 `Cancelling` 期间不 `begin`，而是记 `PendingStart::AfterCancel`；等 idle 后若热键仍按住才真正开新会话，若已经松手就回 `Idle`，避免留下没人按住的会话。2 s 是防卡死兜底（ASR cancel 的 finishing 宽限为 1.5 s），不是后端 ack 的替代；超时后强行 `begin` 仍可能撞上未收尾的真实任务。

**commit 已发出后的取消**：`m_deliveryInFlight=true` 时 `onCancel/onFocusOut` 直接返回。目标框里已经写入的文字无法撤回，取消只能阻止尚未发出的 commit；结果仍由交付回调定性为 `Inserted/OutcomeUnknown`。

**设置入口**：1006/2001/2002 映射 `ErrorAction::OpenSettings`。`VoiceSessionController::openSettings()` 优先查找 `VOICE_STACK_SETTINGS_BIN`、`PATH` 中的 `voice-stack-settings`、与 `voice-ui` 同目录的开发构建，最后回退 `/usr/local/bin/voice-stack-settings`；启动成功后按钮再 `dismissError()`。设置程序独立进程，不和胶囊抢焦点。

回归：`voice-ui-tests` 24 passed（含 `pressDuringCancellingRestartsAfterIdle`、`releaseDuringCancellingDoesNotStart`、`cancelDuringDeliveryIsIgnored`），`voice-ui-broker-tests` 9 passed（含 `escapeCancelFlow`、`staleCancelDoesNotKillNewSession`）；HUD mask、单实例和取消点击已在本机 X11 上验证。

### 5.11 Finalizing 期间快速重按：排队、预开采集与目标隔离

> 本节是 5.0 早期基线记录；“Finalizing 中松开就清 pending”已被 5.13 的 20 ms pending 规则覆盖。当前行为以 5.13 为准。

旧实现里，松键后进入 `Finalizing` 的几十到几百毫秒内再按 F8，按键会被当成“旧会话还没收尾”而丢弃；用户已经开始说话，但第二段音频没有进入新的 ASR 任务。现在分三层处理：

1. **按键排队**：`Finalizing` 中按下置 `PendingStart::AfterFinal`、`m_keyDown=true`。旧 final 交付完成（`Inserted/CopiedFallback/None`）后调用 `settleAndMaybeRestart()`，只有 `Idle && !m_sessionActive && PendingStart != None && m_keyDown` 才 `startSession()`。旧 final 成功不再清掉新按下的 pending；若在 `Finalizing` 中又松开，则清 pending 并丢弃预开采集。
2. **预开采集**：按下时立刻 `prearmSession()`，真实后端只调 `qwen_capture_begin()`，不 `dispatch(start)`；`beginSession()` 看到已预开只补 `dispatch(start)`。这样旧 final 还在 commit 时，PipeWire 流已经建立、ring 已经在收音频，第二段开头不会被“等旧任务收尾”吞掉。`discardPrearm()` 负责在松手时关闭没人消费的采集。
3. **目标隔离**：`startSession()` 把当前 `TargetTicket` 快照到 `m_sessionTarget`；`deliverFinal()` 和 `retryDelivery()` 只用会话目标。第二次按下更新 `m_target` 不会把旧 final 串到新窗口；旧交付完成时只有在没有 pending 重启时才 `invalidateTarget()`，不会顺手作废第二次按下的 ticket。

**环形缓冲**：UI 未显式设置 `QWEN_CAPTURE_CFG` 时默认 `ring_ms=8192`、`preroll_ms=256`，给“旧 final + commit + 下一段 run-task”留 8 s；capture 库自身默认仍是 1024，直接调库的调用方不受影响。

**量化工具**：`tools/repress_probe.py` 用 broker 协议拉起 `build/ui/voice-ui`，自动发第一段 press/release、在 `release → press2` 之间等待指定 gap，并解析 `voice-ui: state <name> <epoch_ms>` 与 `voice-ui: evt <name> <epoch_ms>`。事件点包括 `press`、`prearm_call`、`capture_prearm_return`、`start_session`、`asr_dispatch_start`、`asr_dispatch_return`、`first_streaming`。它不做伪双 WS 数字；当前代码没有第二条并发 ASR 任务，只有单任务 + 预开采集。`--no-prearm` 是同一路径的 A/B。

```bash
# Mock 后端，快速、可重复
python3 tools/repress_probe.py --gap-ms 250 --runs 3
python3 tools/repress_probe.py --gap-ms 250 --runs 3 --no-prearm

# 真实 ASR：local.env 里是 QWEN_ASR_API_KEY，UI 读 DASHSCOPE_API_KEY
set -a && source config/local.env && set +a
export DASHSCOPE_API_KEY="$QWEN_ASR_API_KEY"
python3 tools/repress_probe.py --real --gap-ms 250 --runs 2
python3 tools/repress_probe.py --real --gap-ms 250 --runs 2 --no-prearm
```

本机结果（2026-12-08，release/5.0 工作树）：

| 场景 | 冷启动 press1 → Recording | press2 → Recording | release → 第二段 Recording | 第二次按键丢失 | 第二段收尾 |
| --- | --- | --- | --- | --- | --- |
| Mock，gap 250 ms，预开 | 129 ms（120–132，3 次） | 124 ms（122–125，3 次） | 403 ms | 0 | 正常回 Idle |
| Mock，gap 250 ms，不预开 | 123 ms（116–129，3 次） | 131 ms（123–132，3 次） | 404 ms | 0 | 正常回 Idle |
| 真实 ASR，gap 250 ms，预开 | 365 ms（321–411，5 次） | 160 ms（133–183，5 次） | 441 ms（413–463，5 次） | 0 | 正常回 Idle |
| 真实 ASR，gap 250 ms，不预开 | 339 ms（320–359，5 次） | 225 ms（205–424，5 次，含 1 次 424 异常） | 491 ms（476–704，5 次，含 1 次 704 异常） | 0 | 正常回 Idle |
| 真实 ASR，gap 250 ms，预开（2026-12-08 复测） | 319 ms（313–323，5 次） | 166 ms（161–167，5 次） | — | 0 | 正常回 Idle |

真实日志里预开发生在旧 `Finalizing` 尚未回到 `Idle` 之前（`voice-ui: prearm` 早于旧会话 `state Idle`），说明第二段音频从按下就开始进 ring；不预开时采集要等旧 final 交付后才开始，状态只差约 65 ms（预开 160 ms vs 不预开 225 ms），但被旧收尾吞掉的音频是整个旧 finalize 窗口（约 280 ms）。`gap=60 ms` 的 Mock 路径也测过：仍然 `lost=0`，press2 → Recording 约 214 ms，因为第二段必须等旧 final 完成；这是“延迟换不丢字”的取舍，不是按键被忽略。

**和“原先”比到底差多少**：冷启动一次新会话的 press → Recording 是 365 ms；快速重按的 press2 → Recording 是 160 ms，反而短 205 ms，因为采集在按下时已经预开，旧 final 交付与采集建立重叠。但从松键算起，第二段 441 ms 才进入 Recording，比冷启动 365 ms 多 76 ms；这 76 ms 里包含用户自己留的 250 ms 间隔和旧会话约 280 ms 收尾。若走旧行为——等旧会话回 Idle 再重新按一次——按本机数据约为 `389 ms（release→Idle）+ 365 ms（cold press）= 754 ms`；新路径 441 ms，少约 313 ms。结论：不是快速重按“多花”了延迟，而是把原本会丢掉第二段的路，改成了 441 ms 内接上、且从按下就开始收音频。

`voice-ui-tests` 新增 `pressDuringFinalizingRestartsAfterFinal`、`releaseDuringFinalizingDoesNotStart`、`pressDuringFinalizingWaitsForDelivery`、`pressDuringFinalizingKeepsOldTarget`、`dualHandleOverlapsBeforeOldFinal`；当前 22 passed。`pressDuringFinalizingKeepsOldTarget` 用延迟交付验证旧 final 只投旧 `mock-editor`、新会话才投 `new-editor`。

### 5.12 166 ms 的分段预算与双 WebSocket 判定

复测 5 次真实 ASR、gap 250 ms、预开采集，press2 → Recording 中位 166 ms。把这段拆开：

| 分段 | 中位 | 占总延迟 | 说明 |
| --- | --- | --- | --- |
| broker 送 press → Controller 收到 | 1 ms | <1% | Unix socket + 事件循环，不是瓶颈 |
| press2 → `prearm_call` | 0 ms | 0% | 同步调用，立即开始建 PipeWire 流 |
| `capture_prearm_return` | 23 ms | 与旧 final 并行 | 预开采集在这段时间完成，不额外叠加到总延迟 |
| press2 → 旧会话回 `Idle` | 113 ms | 68% | 旧 final 等待 + commit 收尾；第二段必须等它让出单 ASR 句柄 |
| `Idle` → `start_session` | 1 ms | <1% | 状态机排队开销 |
| `Idle` → `asr_dispatch_start` | 0 ms | 0% | 立即发 `start` |
| `dispatch(start)` → 首帧 `streaming` | 51 ms | 31% | 复用已有 WS，只发 `run-task` 并等 `task-started` |

结论很明确：**当前 166 ms 里，68% 是在等旧 final 让出单 ASR 句柄，31% 才是新任务启动；握手不在热路径里。** 当前 ASR 句柄在旧任务 `finish` 后仍保留 WS，第二段 `dispatch → streaming` 只要 51 ms；如果每次都在按下时新建 WS，独立探针实测是 157 ms 握手 + 52 ms `run-task → task-started`，合计 210 ms，比现在的 166 ms 更差。

独立 ASR WS 基准 `tools/asr_ws_probe.py` 不经过 UI 和 `qwen_asr` 库，直接按 DashScope duplex 协议测控制面。2026-12-08 本机 5 次：

| 路径 | 握手 | `run-task → task-started` | 说明 |
| --- | --- | --- | --- |
| 冷启动新建 WS | 157 ms | 52 ms | 按下才建链，合计约 210 ms |
| 预连接、未 `run-task` | 160 ms（可提前做） | 52 ms | 按下时只剩 `run-task` |
| 热备：A 运行中预连接 B | B 握手 160 ms | B `run-task` 52 ms | B 在 A 收尾后可直接启动 |
| 预连接且已 `run-task` | 160 ms | 0（任务已就绪） | 按下后才喂音，3 次首字 308–313 ms；空闲任务占配额 |

预连接的空闲 WS 在本机保持 10 s 仍可用，`run-task` 后仍在 44–54 ms 内回 `task-started`；这说明“提前握手、按下再 `run-task`”在协议层可行。但“提前 `run-task`”会让云端任务在用户开口前就计费/占配额，而且 partial、commit、取消都要处理双任务，不适合默认路径。

**判定**：

- **双 WebSocket 方案 A（两条连接，第二条只预连接，不预 `run-task`）值得做。** 它能把 113 ms 的旧 final 等待从热路径移走，按下后只剩 52 ms 左右的 `run-task → task-started`；叠加 23 ms 预开采集（可并行）后，press2 → Recording 预计 50–70 ms，比现在少约 100 ms。收益来自“旧 final 与新会话解耦”，不是省握手。
- **方案 B（第二条已 `run-task`、持续喂静音）不建议做默认。** 它能再省 52 ms，但空闲任务一直计费、占配额，还会引入 partial 重复、commit 串行、取消隔离和空闲超时；为了几十毫秒不值得。
- **“按下时新建 WS”不应做。** 210 ms > 166 ms，是负收益。
- 双 WS A 不修复按键丢失（已由 `PendingStart` 修复），不提升识别准确率，也不把多个广播订阅者变成多个并行任务；它只解决“第二段必须等旧 final 回 Idle”的头部阻塞。

方案 A 已按 5.13 落地；本节保留的是决策依据和“为什么不做 B / 不在按下时新建 WS”的边界。

### 5.13 三槽 ASR 池（5.0 快速重按，已实现）

双句柄只能保证“一条旧任务收尾时，另一条还能接一段”；连续 5 次快速按压时，第三条仍会撞到两个槽都在 draining。本轮把实现升级为 **A/B/C 三槽池**，并把“备用槽是否可用”从固定时间猜测改成真实连接状态：

- `AsrCaptureBackend` 同进程创建三个 `qwen_asr` 句柄，共享一个 `qwen_capture`。`m_activeSlot` 是当前接 PCM 的槽，其余空闲槽在初始化时全部 `dispatch({"cmd":"prewarm"})`，只握手、不 `run-task`。
- ASR 配置显式 `prewarm_connection=true`；否则会话层 `prewarm()` 默认直接返回，槽位等于没热。
- ASR `StatsSnapshot` / `qwen_asr_stats` 新增 `prewarm_ready`：`finish_connect(Prewarm)` 成功置 1，开始 `run-task`、握手失败、断链都清 0。`canStartOverlap()` 不再看 `m_spareReadyAfter=250`，而是遍历非 active、非任务态、非 draining 的槽，读取 `prewarm_ready`，选第一个真实可用的槽。
- `beginSession()` 的 overlap 分支把旧槽标为 `m_draining[old]=true`，把 `m_activeSlot` 切到 `findReadySlot()`，采集已经录音就 `qwen_capture_route`，否则 `capture_begin`；dispatch 失败会路由回旧槽，不让采集悬空。
- 旧槽回 `idle/failed` 时发 `deferredFinal(slot, text)`；空文本也发，用来清该槽的 target。Controller 按槽位保存旧 `m_sessionTarget`，多个旧 final 进入先进先出队列，串行 commit；不再用一个 `m_deferredTarget` 覆盖所有旧会话。
- 快照代际过滤：每个槽在 dispatch 成功后置 `m_awaitingStart[slot]=true`，只有看到本次任务的 `starting/streaming/finishing/failed` 才解除；先到的旧 `idle` 直接丢弃，避免“新会话刚 start 就被旧 idle 压回 Idle”，下一次 begin 撞 1003。
- Controller 的 `startSession()` 失败现在走 `failSession()`：先 cancel 后端再进 Error，不再留下“UI 报错、ASR 还占着麦克风”的半开状态；`1003` 的错误动作从 `Dismiss` 改为 `Retry`，用户再按 F8 可以走 cancel→idle→restart。
- `Finalizing` 里按下又松开：按住 ≥20 ms 的 pending 段不再被 `clearRestartPending()` 丢掉；旧 final 后用它补一次 `start→stop`，把预开采集 ring 里的音频交付。短于 20 ms 的只当键盘去抖级别误触。

#### 5.13.1 第三批：异步收尾与事件时间（已实现）

第二批之后，100 ms 档仍会丢 1 段。根因不在槽位，而在 UI 主线程：`AsrCaptureBackend::endAndStop()` 在 `main.cpp` 的主线程里同步调用 `qwen_capture_end()`，后者先 `sleep(tail_ms=256 ms)`。这段时间里 press/release 排队，Controller 按“处理事件的时刻”算按住时长，物理 100–150 ms 会被压成 0–20 ms，低于 `kPendingReleaseMinMs=20` 就丢。

第三批改了三件事：

- **`end_async`**：`src/capture` 新增 `qwen_capture_end_async` / `qwen_capture_is_ending`。松键只把 `recording=0`、`ending=1`，tail 在 `qwen-capture-end` 线程完成；`endAndStop`、`discardPrearm`、`cancel` 都不再阻塞 UI，`shutdown` 仍同步。
- **tail 接管**：`begin` 在 `ending=1` 且收尾线程还没关流时，拿 `end_gate`、代际 +1、detach 收尾线程、`feed_generation+1`，从 ring 重新 `seek_preroll(256 ms)`，不重新开麦。接管窗口默认就是 `tail_ms`；超过窗口走正常重开。
- **事件时间**：addon 的 `press/release` 带 `event_ms`（`CLOCK_MONOTONIC`），broker 信号改为 `pressReceived(ticket, quint64)` / `releaseReceived(quint64)`，Controller 用 `onHotkeyPressedAt` / `onHotkeyReleasedAt` 按物理事件时间算 `held`。旧无时间戳客户端回退到处理时刻。

`AsrCaptureBackend` 侧新增 10 ms `m_captureEndTimer`：

- 异步 end 后立即 `m_captureRecording=false`、`m_active=false`，旧 `stop` 进 `m_endStopPending`；
- `onCaptureEndPoll` 等 `is_ending=0` 后补旧槽 `stop`；
- 如果新会话先接管，`beginCaptureOn` / `beginSession` 在 dispatch 新 `start` 前先补旧 `stop`，优先保第二段开头；
- 一个实际踩到的 bug：接管后 `ending` 已变 0，轮询若只在 `ending=1` 时处理，旧槽永远不 final。修复为 `ending=0` 时仍检查 `m_endStopPending`。

**代价与边界**：新会话接管时旧 ASR 立即 stop，release→press 之间的旧 tail 可能被截；这是“保第二段开头”的取舍。pending 段是 `start→stop` 短会话，复用 pre-roll ring，启动计数不丢，但逐段文本仍需验证。

**自适应 tail 与接管判定**：采集 tail 可能在 `tail_ms` 之前结束，Controller 的 `dt < tailMs()` 只是“允许接管”的上限，不能代表旧段还在收尾。`beginSplit` 先查 `VoiceBackend::isEnding()`：只有“收尾已发起且实际已结束”时才跳过 `endAndStopNow()`；`!m_endStarted`（G 窗口内按键、旧段还没开始收尾）仍必须补一次 `end_now`。

**真实 5 连按矩阵（2026-12-08，真实 ASR + 虚拟麦克风）**：

| 间隔 / 按住 | 两槽启动 | 两槽丢段 | 第二批三槽启动 | 第二批丢段 | 第三批启动 | 第三批丢段 | 第三批 Error |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 180 / 150 ms，3 次 | 4/5 | 1 | **5/5** | **0** | **5/5**（同轮 1 次） | **0** | 0 |
| 100 / 100 ms，3 次 | 4/5 | 2 | 4/5 | 1 | **5/5**（同轮 1 次） | **0** | 0 |

180 ms 档从稳定丢 1 段变成 5/5；100 ms 档在第二批仍丢 1 段，第三批把 UI 主线程的 256 ms 阻塞拆掉后做到 5/5。第三批同轮 8 连按 100/100 为 8/8。注意：第三批 5/5 里有 2 段是 pending `start→stop` 短会话，启动计数不丢，但逐段文本尚未比对；详见 `docs/reports/rapid-repress-2026-12-08.md`。

`voice-ui-tests` 24 项、`voice-ui-broker-tests` 7 项、`ctest` 2/2 全部通过。`dualHandleOverlapsBeforeOldFinal` 用假三槽后端验证旧 final 前按下直接 `Recording`、旧 final 用 `old-editor` 单独交付、新会话结束才用 `new-editor`；`releaseDuringFinalizingAfterHoldStartsPendingSegment` 验证按住超过阈值的 pending 段不会丢；`releaseDuringFinalizingUsesEventTimeNotProcessingTime` 验证按住时长按物理事件时间计算。

#### 5.13.2 release 对齐切点（alpha9/alpha10）

press 切点实验暴露了根因：旧 ASR 在 release 后仍然按实时流吃音频，`press` 时调用 `end_now` 只能停止后续喂数据，无法撤回已经进入旧任务的 `release→press` 片段。只要第二段首字早于 press 出现，press 切就会在旧段多出首字、新段再重复一次。切点因此改为 release 对齐：

- release 时 `end_async` 记 `end_anchor_w`，并立刻 `feed_enabled=false`；tail 音频只留在 ring，不再实时进旧 ASR。
- tail 到期没有重按：收尾线程按实际 tail（含自适应提前收尾）把 ring flush 给旧 ASR，正常结束。
- tail 未到期就重按：`end_now` 置 `cut_at_release`，收尾线程把旧段 flush 到 `end_anchor_w`（release），旧任务立刻收尾；新段从 release 精确回捞。
- 新增 `qwen_capture_begin_exact` / `qwen_capture_seek_preroll` / `qwen_capture_reset_voice_marker_at`：第二段的 pre-roll 不做 64 ms 网格取整，也不做语音门控裁切，`pre_ms = press-release`（上限 `tail_ms`）。provisional 路径同样用这个精确起点，语音 onset 可以回退到 release 之前，避免 press 前已经说出的首字被 floor 挡掉。
- 切分 fallback 不再在 press 点 `prearmSession()`：采集流常开、ring 继续写，等 ready slot 后直接用 release 精确 pre 起会话；否则读指针会被推到 press，绕开 release 锚点。
- 正常结束仍保留自适应收尾：`tail_min_ms=128` 后 `select_preroll` 没有有效语音就提前 flush，典型 128–160 ms，不固定等满 256 ms。

边界矩阵（TTS A/B 语料，release 3440 ms / press 3560 ms）显示：`overlap_50` 中 B 在 press 前 70 ms 已开始，press 切旧段多出“举。”且新段重复“举”；release 切旧段干净、新段完整。alpha9 的真实按键验收待补。

## 6. HUD 实现

窗口是 760×150 透明 `QQuickView`，`Qt::Tool | FramelessWindowHint | WindowStaysOnTopHint | WindowDoesNotAcceptFocus`，胶囊底部居中。这样不会进入任务栏，也不会抢输入焦点。窗口按胶囊/toast 的实际可见区域动态 `setMask()`，透明区域同时输入穿透；Idle 且 toast 消失后 mask 为 1×1。

| 态 | 胶囊尺寸 | 内容 |
| --- | --- | --- |
| `Arming` | 460×68 | 蓝色脉冲点、“正在连接…”、提示“说完松开按键” |
| `Recording` | 460×68 | 红色脉冲点、“正在听”、`mm:ss`、12 格电平、单行 partial |
| `Finalizing` | 460×68 | 蓝色点、“正在收尾…”、计时、最后 partial |
| `Error` | 540×92 | 错误标题、详情、主动作 + 关闭 |

正常态固定 460×68，状态切换只换内容，不再改窗口尺寸/输入 mask；Error 才扩到 540×92。

三套皮肤由 `Capsule.qml` 统一分发，`Loader` 注入同一个 `voiceController`：

| 主题 | 入口 | 视觉 |
| --- | --- | --- |
| `classic` | 默认（`settings.json` 未配置） | 白底细边、状态点、12 格电平 |
| `ribbon` | 设置 UI、`--capsule-theme ribbon` 或 `VOICE_UI_CAPSULE_THEME=ribbon` | 磨砂白长胶囊、蓝青连续波形 |
| `aurora` | 设置 UI、`--capsule-theme aurora` 或 `VOICE_UI_CAPSULE_THEME=aurora` | 浅色玻璃面、蓝紫渐变细边、状态圆环、微型频谱 |

三套主题只做视图，不复制状态机；非法主题值回退 `classic`。主题持久化在 `~/.config/voice-stack/settings.json`，优先级为命令行 > 环境变量 > 设置文件 > `classic`。同一文件还保存 `recording_hotkey` 与 `settings_hotkey`，默认 `F8` / `Control+Alt+V`；addon 启动时和 `hello_ack` 后读取，缺省或非法值回退默认。

`partial` 三套主题共用 `TailText.qml`：单行 15 px、Medium 字重；内容溢出时右端固定在视口右边界，左侧裁切并在溢出时显示 12 px 渐隐，视觉上像内容向左滚动。它不换行、不改变卡片高度，也不做持续滚动动画。

**图形化设置**：`voice-stack-settings` 是独立 Qt Quick 窗口，不常驻、不抢焦点。它提供三套主题选择、句间拼接方式（换行/空格/句号）、录音/打开设置快捷键、唯一内置模型卡片、API Key 编辑、`voice-stack-status` 状态自检与 `systemctl --user restart voice-stack-ui.service`。语音服务不再暴露 Endpoint 编辑：模型固定为 `Qwen-Audio-3.1-ASR-Flash-Message`，旁边提供百炼控制台链接；UI 与产品 env 不再暴露 Endpoint；ASR 适配层固定官方端点，避免出现第二套配置面。快捷键输入框点击后直接捕获组合键，按 Esc 退出捕获、Backspace/Delete 清空；保存时统一规范化为 `Control+Alt+Shift+Super` 顺序。Key 只在 C++ 后端内存中保留，QML 只拿掩码；留空表示保留旧 Key。写配置使用 `QSaveFile` 原子替换，最后 `chmod 0600`。设置程序用运行时目录下的 `QLockFile + QLocalServer` 做单实例，重复启动只激活已有窗口后退出。

**API Key 存储**：优先写入系统 Secret Service（libsecret），由 `voice-stack-keyring` CLI 与 Qt 设置后端共用同一 schema；密钥环不可用、未解锁或构建时未启用 libsecret 时，回退到权限 0600 的 `voice-ui.env`。设置页显示当前实际存储位置。迁移是惰性的：首次保存时把旧 env Key 写入密钥环并清空 env 中的 Key；`voice-stack-ui` 启动脚本在 env 为空时从密钥环读取，`voice-stack-status` 也会识别密钥环中的 Key。

**可观测性**：每个会话都必然以一条 `session_end` 收口，`outcome` 取值 `completed`/`cancelled`/`focus_lost`/`failed`/`rapid`/`no_voice`/`dismissed`，因此「按了几次键、每次怎么结束」可以对齐验证，不再需要靠事件总数推断。终局只发一次，重复收口走 `session_tail` 补交付结果。`pairing_warn`（仅 journal）按「未配对按下」判断：每次按下加一，收到 release 减一；会话以 `completed` 之外的 outcome 收口时（取消/失焦等路径按设计不发 release），剩余的未配对按下记作隐式配对（`implicit_total`）并清零，只有终局后仍未配对的按下才发警告并带 `unpaired`，因此一次取消不会让后续每个会话都误报。同记录的 `press_total`/`release_total` 仍是原始累计计数，仅作总量参考。最近 32 条终局以原子写方式落在 `$XDG_RUNTIME_DIR/voice-stack/sessions.jsonl`，由 `voice-stack-status --sessions [N]` 读取。跨进程时序补了两个相对量：采集侧 `first_fed_ms`（采集开始到首帧入 ring）、ASR 侧 `first_uplink_ms`（任务启动到首帧上行成功）；录音期每 500 ms 采样 ring 水位，收尾时输出 `capture_stats` 与 `asr_stats`。快照丢弃按 `stale_session`/`stale_idle`/`unrouted` 分原因计数，不再静默丢帧。

**常驻入口**：`voice-ui` 进程内只创建 `TrayIcon`，不再创建 `DesktopBadge` 或任何桌面浮动角标。托盘位于 Deepin dock 的折叠区，菜单提供“打开设置 / 重启语音服务”，左键单击/双击直接打开设置。它只做 `openSettings()` 的启动入口，不持有会话状态，也不是独立进程。设置窗口本身单实例，重复点击托盘不会堆出多个窗口。

细节：

- 宽度/高度用 140 ms `OutCubic` 动画，避免状态切换跳动。
- 12 格电平按 `level` 0–12 填色；未达到的格子用 `#E5E7EB`。
- partial 单行 15 px Medium，右端固定、左端裁切；经典主题的右边界锚到 `timer.left`，避免长文本压到计时。
- 错误动作由 `errorAction` 决定：`Retry`/`Copy` 显示重试/复制，`OpenSettings` 显示“设置”并启动 `voice-stack-settings`，其他显示关闭/知道了。
- `Arming/Recording` 时按 Esc 取消；`Finalizing` 不响应新的取消，避免 final 已产生后误取消。
- 底部 toast 是 34 px 深色条，2.4 s 自动消失；交付结果和取消原因都走它。
- `Idle/Disabled` 时胶囊整体隐藏，mask 缩成 1×1；窗口仍保留，便于下次按下立即显示。

`classic` 视觉 token 与旧设计一致：`#FFFFFF` 卡片、`#E5E7EB` 边框、`#1F2329` 主文字、`#646A73` 次要文字、`#4D6BFE` 强调、`#F54A45` 录音红、`#FF8800` 错误橙；12 px 圆角、13–14 px 主字号。`ribbon` 用蓝青波形，`aurora` 用蓝紫渐变边；都不使用实时高斯模糊。

## 7. Controller 接口

`VoiceSessionController` 是 QML 的唯一入口：

```cpp
Q_PROPERTY(QString state READ state NOTIFY stateChanged)
Q_PROPERTY(QString partialText READ partialText NOTIFY partialChanged)
Q_PROPERTY(QString finalText READ finalText NOTIFY finalTextChanged)
Q_PROPERTY(int level READ level NOTIFY levelChanged)
Q_PROPERTY(int elapsedMs READ elapsedMs NOTIFY elapsedChanged)
Q_PROPERTY(QString errorText READ errorText NOTIFY errorChanged)
Q_PROPERTY(QString errorDetail READ errorDetail NOTIFY errorChanged)
Q_PROPERTY(QString errorAction READ errorAction NOTIFY errorChanged)
Q_PROPERTY(QString deliveryOutcome READ deliveryOutcome NOTIFY deliveryUpdated)
Q_PROPERTY(QString deliveryDetail READ deliveryDetail NOTIFY deliveryUpdated)
Q_PROPERTY(QString targetApp READ targetApp NOTIFY targetChanged)
Q_PROPERTY(bool targetValid READ targetValid NOTIFY targetChanged)

Q_INVOKABLE void onHotkeyPressed();
Q_INVOKABLE void onHotkeyReleased();
Q_INVOKABLE void onCancel();
Q_INVOKABLE void onFocusOut();
Q_INVOKABLE void retryDelivery();
Q_INVOKABLE void copyCurrentText();
Q_INVOKABLE void dismissError();
Q_INVOKABLE void setMockTarget(const QString &appId, bool sensitive, int ttlMs = 60000);

signals:
  void deliveryEvent(const QString &outcome, const QString &detail);
```

非 QML 的 C++ 接口：`setTargetTicket(TargetTicket)`、`sessionState()`、`targetTicket()`、`lastDelivery()`。它们给 addon/测试用，不暴露给 QML。

### 7.1 快照解码与文本累积

`VoiceSessionController` 不再直接读 ASR 快照 JSON。`session_snapshot.*` 提供两层纯逻辑：

- `SnapshotFrame decodeSnapshot(const QJsonObject &)`：把 `seq/state/level/composing/committed_tail/ended_seq/last_error` 解成只读结构；`decodeSnapshotJson()` 只给 Mock/兼容后端的 JSON 通道用。
- `SnapshotTextAccumulator`：负责 `seq` 去重、`composing.text` 更新、`committed_tail` 按 `sid` 去重追加，以及 `endedSeq`。它不碰会话状态、定时器或文本交付。

Controller 的 `applySnapshot(const SnapshotFrame &)` 只消费结构：先 `acceptSequence()` 做代际过滤，再处理 `Cancelling` 终端态，之后 `applyText()` 拿增量并更新 `partialText/finalText`，最后按 `state` 驱动 Arming/Recording/Finalizing/Error。这样快照格式变化只影响解码器，Controller 的状态机边界更清楚。

`voice-ui-snapshot-tests` 单独覆盖解码、旧 `seq` 丢弃、`sid` 去重、空 `composing` 保留旧 partial、`endedSeq` 记录。

## 8. 后端与测试

### 8.1 MockBackend

`MockBackend` 产生与真实快照同形的 JSON，并记录调用顺序：

- `beginSession()`：记录 `capture_begin` → `dispatch_start`；120 ms 后发 `streaming`。
- `endAndStop()`：记录 `capture_end` → `dispatch_stop`；140 ms 后发 `idle`，带 `committed_tail`。
- `cancel()`：记录 `capture_end` → `dispatch_cancel`，立即 `idle`。
- `lease()`、`snapshotObject` / `snapshotJson`、`backendError` 都走同一套接口。

### 8.2 MockTextDelivery

`MockTextDelivery` 可强制回放 `TargetUnavailable / SensitiveBlocked / Unsupported / OutcomeUnknown`，并统计 `deliverCalls/copyCalls`。它验证的是“UI 对结果的反应”，不是真实输入法提交。

### 8.3 真实后端

`AsrCaptureBackend` 在 CMake 找到 `libqwen_asr` / `libqwen_capture` 时编译：

- ASR ABI 必须等于 `QWEN_ASR_ABI_VERSION`，capture ABI 必须等于 `QWEN_CAPTURE_ABI_VERSION`。
- ASR 只读取 `DASHSCOPE_API_KEY` 与固定官方端点；采集参数可来自 `QWEN_CAPTURE_CFG`。
- 三槽：`initialize` 创建三个 ASR 句柄，非 active 槽全部 `prewarm`；`beginSession` 普通路径 `capture_begin → dispatch(start, lease_ms=3000)`，overlap 路径选 `prewarm_ready` 槽后 `dispatch(start)`。
- `endAndStop` 改走 `qwen_capture_end_async`：立即返回，旧 `stop` 进入 `m_endStopPending`，由 10 ms `onCaptureEndPoll` 在 tail 完成后补发；下一次 `begin` 在 tail 窗口内接管同一条流时，`beginCaptureOn` 先补旧 `stop`，再 dispatch 新 `start`。
- 快照回调带 slot 号：解析在 ASR 回调线程完成；活跃槽的 `streaming` partial 合并为最新值后再投 GUI，带 `committed_tail` 或状态迁移的快照逐条投递，避免丢正文/丢 final。当前槽已解析对象 `emit snapshotObject`（Mock 仍用 `snapshotJson`）；draining 槽的文本在 backend 内累积，回 idle/failed 时发 `deferredFinal(slot, text)`；Controller 按槽位映射旧 target。
- `qwen_capture_route` 在录音中切换 `bound`；drain 每轮重读 `bound`。调用方保证旧句柄不早于 `capture_end` 销毁。

`--broker` 与 `--real` 可以同时使用：ASR/capture 走真实 C ABI，文本交付走 `BrokerTextDelivery`。本机已验证 Mock ASR + 真实 Fcitx5 commit，以及真实 ASR + 真实 Fcitx5 commit 的同进程组合；后者用虚拟麦克风而不是物理麦克风，桌面焦点由测试脚本守护。

### 8.4 测试

`ctest` 输出 3/3 passed；QtTest 合计 49 passed：

**UI 契约测试 35 passed**（含 `initTestCase/cleanupTestCase`）：

1. `begin` 先于 `start`、`end` 先于 `stop`。
2. 短按在首帧 `idle` 后松键，仍然发 `stop`，不等到租约到期。
3. Arming 8 s 无 `streaming` 进 1012。
4. capture lost 后按 F8 重试。
5. 正常会话只交付一次。
6. 取消不交付。
7. focus-out 取消、不交付、ticket 作废。
8. 敏感 ticket 拒绝且不复制。
9. `OutcomeUnknown` 不自动重试、不自动复制。
10. 显式重试被计数。
11. 交付结果未返回前双击重试只发 1 次。
12. 复位错误后旧 `failed` 快照不弹回。
13. Cancelling 期间按 F8，idle 后重开。
14. Cancelling 期间松手，idle 后不凭空开会话。
15. commit 在途时取消被忽略。
16. 真实后端的对象快照通道 `snapshotObject` 能完成一次正常会话交付（`objectSnapshotPathDeliversOnce`）。

**Snapshot 解码测试 7 passed**（5 个用例 + `initTestCase/cleanupTestCase`）：

1. `seq/state/level/composing/committed_tail/ended_seq/last_error` 字段解码。
2. 旧 `seq` 整帧丢弃。
3. `committed_tail` 按 `sid` 去重，新增句按 `sentence_separator` 追加（换行 / 空格 / 句号，默认换行）。
4. 空 `composing.text` 保留上一帧 partial。
5. `endedSeq` 记录。

**Broker 集成测试 7 passed**（5 个用例 + `initTestCase/cleanupTestCase`）：

1. `press` → `Recording` → `release` → `commit` → `commit_result=Inserted` → `Idle`。
2. `focus_out` 取消会话，`deliveryOutcome=TargetUnavailable`。
3. addon 断开取消会话。
4. 敏感 ticket 不发 `commit`，UI 进入 `SensitiveBlocked`。
5. addon 不回 `commit_result` 时，800 ms 后 `OutcomeUnknown`，不自动重试。

## 9. 已知缺口

| 缺口 | 影响 | 下一步 |
| --- | --- | --- |
| 只有 X11 真实 commit 验证 | F8/XIM/GTK 路径已通；Wayland 与其他 toolkit 未验证 | 在 KDE/GNOME Wayland 上用 layer-shell + 输入法协议单独立项 |
| AT-SPI/libei/剪贴板 sink 未实现 | `Unsupported` 之后的降级路径不存在 | 按 ADR-0005 顺序逐个接，保留显式失败 |
| 真实 TargetTicket 的 `app_id` 仍是占位值 | 当前 addon 用 `fcitx5-input-context`，没有真实应用名 | 通过 `InputContext` 的 frontend 信息补 app_id，或改为不展示 |
| ticket 只校验 TTL 和值，不校验 nonce | 同 uid 的恶意进程理论上可伪造 socket 消息 | server 已有 uid 校验；后续加每会话随机 nonce |
| 没有崩溃注入 | UI/addon 崩溃后的真实收口未跑 | 杀进程、断 socket、拔麦克风三类注入 |
| 没有 Workbench | 无转写时间线和诊断面板 | V1 可先做只读 QML 面板 |
| Wayland 未验证 | layer-shell/全局热键行为未知 | X11 先验收；Wayland 单独立项 |
| 真实 ASR + 真实 commit 只覆盖单一桌面 | 已在 X11 + Fcitx5 5.1.12 + 虚拟麦克风跑通一次；桌面焦点抢占、其他 toolkit/Wayland 未覆盖 | 独立 X session + 物理麦克风 + 多桌面矩阵复测 |
| 端侧静音门控缺失 | 无语音 6 s 新增约 185 KB 上传；增加成本与隐私面 | 用户已决定 5.0 不做 VAD 门控；只保留旁路能量/静音观测，不切音频、不替代服务端降噪。若后续要做，先以只读指标验证收益 |
| 设置 UI 仍缺输入设备枚举 | 主题/快捷键/Key/状态/重启已可用；麦克风设备选择仍需 CLI 或环境变量 | 在现有 `voice-stack-settings` 上追加设备枚举；快捷键冲突检测仍可加强（当前只拦同键与裸字母/数字） |
| 焦点宽限只覆盖单一 X11 目标 | 多桌面/Wayland/不同 toolkit 的 FocusIn/Out 时序未验证 | 保持 400 ms；多桌面矩阵复测，必要时按 toolkit 调参 |
| 断网/拔麦恢复只做了 1014 注入 | 1014 已能上报并热键重试；1006/1007 跨任务恢复、物理 DM30 热插拔未验收 | 断网 3 s、拔插 DM30、服务端 idle 三类注入；ASR 当前重连只恢复链路，不恢复旧 task |
| 打包未定 | 宿主 addon 与 UI 进程分发方式未定 | 先原生包，再评估 Flatpak |

这些缺口不否定当前主路径的价值，但意味着 **5.0.0 正式 tag 不能现在打**。产品级验收仍需物理麦克风 + 真实云端 + 多桌面目标窗口、故障注入和指标复测。

### 9.1 后续加固优先级

1. **P0 断网恢复语义**：ASR 现有重连只恢复链路、不恢复旧 task；要明确“本次放弃/下次重开”，补 1006/1007 与物理 DM30 注入。
2. **P1 设置页后续**：主题、快捷键、API Key/密钥环、唯一内置模型卡片、状态与重启已落地；输入设备枚举仍需补。
3. **P1 热键冲突检测**：录音/设置快捷键已可配置；与 OpenLess、系统全局快捷键的跨应用冲突仍未探测。
4. **P1 指标闭环**：首字延迟、尾字延迟、commit 成功率、丢帧/丢字节、租约续期次数。
5. **P1 打包与守护**：addon 安装/卸载、用户级服务守护；UI 单实例已落地，剩余是分发和自启动。
6. **P2 静音观测**：不做 VAD 音频门控；只在旁路统计静音时长/上传字节，给成本与隐私决策提供数据。

启动看门狗、400 ms 焦点宽限、HUD 输入穿透、单实例、统一错误收口、交付防重入和取消入口已落地；剩余 P0 是断网/物理拔麦恢复。

## 10. 验收口径

UI 与 broker 层已经可复跑：

```bash
cmake -S src/ui -B build/ui -DCMAKE_BUILD_TYPE=Debug
cmake --build build/ui -j4
ctest --test-dir build/ui --output-on-failure
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo --snapshot /tmp/voice-ui-hud.png
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --broker   # 等待 Fcitx5 addon
```

`--snapshot` 用 `QQuickView::grabWindow()` 渲染 760×150 的一帧后退出，适合无桌面 CI 和文档截图。

产品级验收还要补：

1. 按住 3 s 说话，松开 1 s 内出 final；partial 不闪空。
2. 说话中拔麦克风：HUD 显示 1014，不崩溃，不继续上传。
3. 录音中杀 UI：4.5 s 内 ASR 硬到期，采集层关麦，云端任务收尾。
4. 录音中短暂切焦点（<400 ms）回原窗口：本次继续并只提交一次；超过 400 ms：ticket 作废，本次取消，不把文字送错窗口。
5. 密码框：`SensitiveBlocked`，不复制、不重试。
6. 连续 20 次短句：无句重复、无 `sid` 乱序、无内存增长。
7. 300 s 长录音：1013 前正常，到点提示分段。
8. 目标应用不支持 commit：`Unsupported` 可见，用户可显式复制。
9. 真实 F8：在 GTK/Qt/XIM 三类目标上各按 10 次，commit 不重复、不串窗。
10. addon 重启：UI socket 断开后 1 s 内重连，旧 ticket 不复用。
11. 密码框：真实 `PasswordOrSensitive` 下 addon 返回 `SensitiveBlocked`，不写字符。
