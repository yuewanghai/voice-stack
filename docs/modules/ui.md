---
status: current
version: 5.0.0-alpha.1
verified_commit: 1b8c3a5
scope: src/ui
---

# UI 工程与交互（src/ui）

5.0 的 UI 第一版已经落地：`VoiceSessionController` + Mock 后端 + Qt Quick HUD 可以构建、运行和测试。Fcitx5 addon、真实 target ticket 捕获和 AT-SPI/libei/剪贴板交付通道尚未实现，因此这份文档描述的是**骨架契约**，不是产品完成态。

## 1. 实施状态

| 部件 | 状态 | 代码 |
| --- | --- | --- |
| `VoiceSessionController` | 已实现 | `src/ui/controller/voice_session_controller.*` |
| Mock ASR/capture 后端 | 已实现 | `src/ui/controller/mock_backend.*` |
| 真实 ASR/capture 适配器 | 已编译，未做端到端验收 | `src/ui/controller/asr_capture_backend.*` |
| Mock 文本交付 | 已实现 | `src/ui/controller/mock_text_delivery.*` |
| HUD（QML） | 已实现，可 `--demo` 跑状态链 | `src/ui/qml/Main.qml`、`Capsule.qml` |
| Workbench | 未实现 | — |
| Fcitx5 target broker | 未实现 | — |
| AT-SPI / libei / 剪贴板 sink | 未实现 | — |
| 契约测试 | QtTest 9 passed（7 个用例 + init/cleanup） | `src/ui/tests/ui_contract_test.cpp` |

已做的验证：

- `cmake -S src/ui -B build/ui && cmake --build build/ui -j4` 通过。
- `./build/ui/voice-ui-tests`：9 passed。
- `QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo` 可加载 QML，无 QML 绑定错误。

未做的验证：真实麦克风 + 真实云端 + 真实 Fcitx5 目标窗口的端到端提交；多显示器/缩放；Wayland；崩溃注入。

## 2. 进程与持有关系

当前可执行文件是独立 UI 测试壳，不是 Fcitx5 插件。目标形态仍然是「Fcitx5 addon 做薄 target broker + 独立 UI 进程持有 ASR/capture」：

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

当前代码还没有 socket 层，也没有 addon；这些是下一阶段，不是已实现能力。

## 3. UI 状态机

```mermaid
stateDiagram-v2
  [*] --> Disabled
  Disabled --> Idle: backend.initialize 成功
  Idle --> Arming: onHotkeyPressed
  Arming --> Recording: ASR snapshot state=streaming
  Arming --> Error: begin 返回非 0
  Recording --> Finalizing: onHotkeyReleased
  Finalizing --> Idle: final 交付成功 / 无文本
  Finalizing --> Error: 交付失败 / 6 s 收尾超时
  Recording --> Idle: onFocusOut / onCancel
  Finalizing --> Idle: onFocusOut / onCancel
  Error --> Idle: dismissError / 交付成功
```

| UI 态 | 触发 | HUD | 定时器 |
| --- | --- | --- | --- |
| `Disabled` | 初始化失败、退出 | 隐藏 | 全部停止 |
| `Idle` | 初始化成功、交付完成、取消 | 隐藏 | 全部停止 |
| `Arming` | 按下热键，`beginSession()` 已接受 | 蓝点 + “正在连接…” | UI tick 100 ms、lease 1 s |
| `Recording` | 快照 `state=streaming` | 红点 + 计时 + 12 格电平 + partial | 同上 |
| `Finalizing` | 松开热键，`endAndStop()` 已接受 | 蓝点 + “正在收尾…” + 最后 partial | finalize 6 s |
| `Error` | ASR `failed`、begin/end 失败、交付失败、6 s 超时 | 错误标题 + 详情 + 动作 | 全部停止 |

实现要点：

- `onHotkeyPressed` 只在 `Idle` 接受；先 `capture_begin`，再 `dispatch(start)`；任一步失败进入 `Error`，不进入 `Recording`。
- `onHotkeyReleased` 只在 `Arming/Recording` 接受；先 `capture_end`，再 `dispatch(stop)`；成功后启动 6 s finalize timer。
- `onCancel` 与 `onFocusOut` 都走 `backend->cancel()`，清空文本、作废 ticket、回到 `Idle`；`onFocusOut` 额外把 `deliveryOutcome` 标成 `TargetUnavailable`，并通过 toast 告知“目标窗口已切换，本次已取消”。
- lease 定时器在 UI 线程，1 s 一次；只覆盖 `Arming/Recording`。它证明 UI 事件循环还活着，不能放后台线程。
- 快照按 `seq` 去重；`committed_tail` 按 `sid` 去重；`ended_seq > 0` 是收尾信号之一。
- 300 s 墙钟在 UI tick 里兜底：到点 `cancel()` + 1013。
- 6 s finalize 超时：`cancel()` + `UI_ERR_FINALIZE_TIMEOUT`，不无限等。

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

## 5. HUD 实现

窗口是 760×150 透明 `QQuickView`，`Qt::Tool | FramelessWindowHint | WindowStaysOnTopHint | WindowDoesNotAcceptFocus`，胶囊底部居中。这样不会进入任务栏，也不会抢输入焦点。

| 态 | 胶囊尺寸 | 内容 |
| --- | --- | --- |
| `Arming` | 380×68 | 蓝色脉冲点、“正在连接…”、提示“说完松开按键” |
| `Recording` | 460×68 | 红色脉冲点、“正在听”、`mm:ss`、12 格电平、单行 partial |
| `Finalizing` | 460×68 | 蓝色点、“正在收尾…”、计时、最后 partial |
| `Error` | 540×92 | 错误标题、详情、主动作 + 关闭 |

细节：

- 宽度/高度用 140 ms `OutCubic` 动画，避免状态切换跳动。
- 12 格电平按 `level` 0–12 填色；未达到的格子用 `#E5E7EB`。
- partial 单行 `elide: Text.ElideRight`，不滚动、不换行。
- 错误动作由 `errorAction` 决定：`Retry`/`Copy` 显示重试/复制，`OpenSettings` 显示设置，其他显示关闭/知道了。
- 底部 toast 是 34 px 深色条，2.4 s 自动消失；交付结果和取消原因都走它。
- `Idle/Disabled` 时胶囊整体隐藏；窗口仍保留，便于下次按下立即显示。

视觉 token 与旧设计一致：`#FFFFFF` 卡片、`#E5E7EB` 边框、`#1F2329` 主文字、`#646A73` 次要文字、`#4D6BFE` 强调、`#F54A45` 录音红、`#FF8800` 错误橙；12 px 圆角、13–14 px 主字号。浅色、紧凑，不使用深色底和大面积渐变。

## 6. Controller 接口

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

## 7. 后端与测试

### 7.1 MockBackend

`MockBackend` 产生与真实快照同形的 JSON，并记录调用顺序：

- `beginSession()`：记录 `capture_begin` → `dispatch_start`；120 ms 后发 `streaming`。
- `endAndStop()`：记录 `capture_end` → `dispatch_stop`；140 ms 后发 `idle`，带 `committed_tail`。
- `cancel()`：记录 `capture_end` → `dispatch_cancel`，立即 `idle`。
- `lease()`、`snapshotJson`、`backendError` 都走同一套接口。

### 7.2 MockTextDelivery

`MockTextDelivery` 可强制回放 `TargetUnavailable / SensitiveBlocked / Unsupported / OutcomeUnknown`，并统计 `deliverCalls/copyCalls`。它验证的是“UI 对结果的反应”，不是真实输入法提交。

### 7.3 真实后端

`AsrCaptureBackend` 在 CMake 找到 `libqwen_asr` / `libqwen_capture` 时编译：

- ASR ABI 必须等于 `QWEN_ASR_ABI_VERSION`，capture ABI 必须等于 `QWEN_CAPTURE_ABI_VERSION`。
- 配置来自 `QWEN_ASR_CFG` / `QWEN_CAPTURE_CFG`；ASR 缺省回落到 `DASHSCOPE_API_KEY`。
- `beginSession` 先 `capture_begin` 再 `dispatch(start, lease_ms=3000)`；`endAndStop` 先 `capture_end` 再 `dispatch(stop)`。
- 快照回调只做 UTF-8 拷贝，`QMetaObject::invokeMethod` 投递到 UI 线程。

`--real` 仍未做真实 Fcitx5 交付，因此即使 ASR 链路通了，最后一步仍是 `MockTextDelivery`。这不能算产品验收通过。

### 7.4 契约测试

QtTest 输出 9 passed = 7 个用例 + `initTestCase/cleanupTestCase`。7 个用例覆盖：

1. `begin` 先于 `start`、`end` 先于 `stop`。
2. 正常会话只交付一次。
3. 取消不交付。
4. focus-out 取消、不交付、ticket 作废。
5. 敏感 ticket 拒绝且不复制。
6. `OutcomeUnknown` 不自动重试、不自动复制。
7. 显式重试被计数。

## 8. 已知缺口

| 缺口 | 影响 | 下一步 |
| --- | --- | --- |
| 没有 Fcitx5 addon | 无法捕获真实 `InputContext`，无法验证 commit | 先做 target broker + Unix socket，再接 HUD |
| 没有真实 TargetTicket | focus epoch、TTL、敏感判断只在 mock 里验证 | addon 捕获 ticket，UI 只校验 |
| 没有 AT-SPI/libei/剪贴板 sink | `Unsupported` 之后的降级路径不存在 | 按 ADR-0005 顺序逐个接，保留显式失败 |
| 没有 Workbench | 无转写时间线和诊断面板 | V1 可先做只读 QML 面板 |
| Wayland 未验证 | layer-shell/全局热键行为未知 | X11 先验收；Wayland 单独立项 |
| 真实后端未端到端跑 | 只证明能编译和链接 | 固定语料 + 真麦克风 + 真云端复测 |
| 打包未定 | 宿主 addon 与 UI 进程分发方式未定 | 先原生包，再评估 Flatpak |

这些缺口不影响当前骨架的契约价值，但意味着 **5.0.0 正式 tag 不能现在打**。产品级验收仍需真实目标窗口、真实麦克风、故障注入和指标复测。

## 9. 验收口径

UI 骨架层已经可复跑：

```bash
cmake -S src/ui -B build/ui -DCMAKE_BUILD_TYPE=Debug
cmake --build build/ui -j4
./build/ui/voice-ui-tests
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo --snapshot /tmp/voice-ui-hud.png
```

`--snapshot` 用 `QQuickView::grabWindow()` 渲染 760×150 的一帧后退出，适合无桌面 CI 和文档截图。

产品级验收还要补：

1. 按住 3 s 说话，松开 1 s 内出 final；partial 不闪空。
2. 说话中拔麦克风：HUD 显示 1014，不崩溃，不继续上传。
3. 录音中杀 UI：4.5 s 内 ASR 硬到期，采集层关麦，云端任务收尾。
4. 录音中切焦点：ticket 作废，本次取消，不把文字送错窗口。
5. 密码框：`SensitiveBlocked`，不复制、不重试。
6. 连续 20 次短句：无句重复、无 `sid` 乱序、无内存增长。
7. 300 s 长录音：1013 前正常，到点提示分段。
8. 目标应用不支持 commit：`Unsupported` 可见，用户可显式复制。
