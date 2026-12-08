# 文本交付五模块落地报告

日期：2026-12-08  
仓库：`/home/yuewanghai/Documents/Voice stack/work/vs300`  
分支：`feature/slot-pool`  
范围：`voice_delivery_contract`、`voice_delivery_core`、`voice_delivery_qt`、`voice_delivery_atspi`、`voice_delivery_compositor`

## 结论

五个模块已经按“先核心、再 Qt、再平台可选后端、最后接 UI”的顺序落地，当前 `ctest --test-dir build/ui` 为 **11/11 通过**。

这五个库都不依赖 ASR、capture、SessionCore 或 QML：

- `voice_delivery_contract` 只依赖 QtCore；
- `voice_delivery_core` 只依赖 contract + QtCore；
- `voice_delivery_qt` 只额外依赖 QtGui；
- `voice_delivery_atspi` 通过 `QLibrary` 动态加载 `libatspi.so.0`，编译期不引入 AT-SPI 头文件/链接依赖；
- `voice_delivery_compositor` 通过 `QProcess` 调 `xdotool`，编译期不引入 X11 头文件。

## 模块边界

```text
SessionCore / UI
      │
      ▼
RouterTextDelivery（UI 适配，只做类型转换）
      │
      ▼
voice_delivery_core
  DeliveryRouter / TargetLeaseStore / RouterPolicy
      │
      ├── voice_delivery_contract
      │     TargetLease / Result / DeliverySink / SinkRole
      │
      ├── voice_delivery_qt
      │     ClipboardSink
      │
      ├── voice_delivery_atspi（可选）
      │     AtspiSink + LibAtspiBridge
      │
      └── voice_delivery_compositor（可选）
            CompositorSink + CommandCompositorBackend
```

依赖方向固定为“上层依赖下层”，交付库不反向依赖 SessionCore、QML 胶囊或 ASR/capture。

## 各模块内容

### 1. `voice_delivery_contract`

位置：`src/delivery/contract/delivery_types.h`

定义了跨模块共用的最小契约：

- `SinkRole`：Protocol / Atspi / Compositor / Clipboard，core 按 role 优先级排序；
- `Outcome`：Inserted、CopiedFallback、TargetUnavailable、SensitiveBlocked、Unsupported、OutcomeUnknown、ClipboardUnavailable；
- `TargetLease`：leaseId、appId、pid、windowId、accessibleId、focusEpoch、sensitive、editable、pasteProfile、capturedAt、expiresAt、stale；
- `DeliverySink`：role、name、isAvailable、requiresLiveTarget、requiresEditableTarget、timeoutMs、timeoutOutcome、deliver；
- `TargetLeaseStore`：只做 lease 保存和 `markFocusOut`，不查焦点、不取消 ASR。

`TargetLease::stateAt()` 明确区分 Valid / Stale / Expired / Invalid。焦点切走只标 stale，不直接终止会话。

### 2. `voice_delivery_core`

位置：`src/delivery/core/delivery_router.*`

`DeliveryRouter` 负责：

- 按 role 排序调用 sink，不依赖注册顺序；
- 敏感目标直接 `SensitiveBlocked`，不写、不复制；
- 目标 stale/expired 时跳过需要活目标的 sink，最后由 Clipboard 兜底；
- 只读目标跳过 Protocol/Atspi/Compositor，直接走 Clipboard；
- `TargetUnavailable` / `Unsupported` 才继续下一个 sink；
- `OutcomeUnknown` 默认停止，不再降级重写，避免重复插入；
- sink 超时由 core 兜底，超时按 sink 声明的 `timeoutOutcome` 处理；
- 重复回调、超时后迟到回调、sink 抛异常都只产生一次最终结果；
- 用户显式 `copy()` 绕过 sensitive 阻断，只走 Clipboard。

关键策略默认值：

```text
autoCopyOnTargetUnavailable = true
autoCopyOnUnsupported       = true
stopOnOutcomeUnknown        = true
allowClipboardForSensitive  = false
```

### 3. `voice_delivery_qt`

位置：`src/delivery/qt/clipboard_sink.*`

`ClipboardSink`：

- `requiresLiveTarget=false`、`requiresEditableTarget=false`；
- 默认写 `QGuiApplication::clipboard()`；
- 测试可注入 writer，不依赖真实桌面；
- 超时 50 ms，超时结果 `ClipboardUnavailable`；
- 敏感目标只能由用户显式 `copy()` 进入。

UI 侧新增 `ProtocolSink` 和 `RouterTextDelivery`：

- `src/ui/delivery/protocol_sink.*`：把现有 `BrokerTextDelivery` 包成 ProtocolSink；
- `src/ui/delivery/router_text_delivery.*`：`TargetTicket ↔ TargetLease`、`voice::delivery::Result ↔ DeliveryResult` 转换；
- 主程序 `src/ui/app/main.cpp` 在 broker 模式下改为 `ProtocolSink → ClipboardSink` 的 Router 链。

这使 `TargetUnavailable` 从“只报错、等用户点复制”变成“自动复制并回到 Idle”；`OutcomeUnknown` 仍然只报错，不自动复制、不重试。

### 4. `voice_delivery_atspi`

位置：`src/delivery/atspi/`

- `AtspiBridge`：可注入的 AT-SPI 注入接口；
- `AtspiSink`：线程池执行，回调排队回 dispatcher 线程；超时 1200 ms，超时 `OutcomeUnknown`；
- `LibAtspiBridge`：通过 `QLibrary` 加载 `libatspi.so.0`、`libgobject-2.0.so.0`、`libglib-2.0.so.0`，解析 `atspi_init`、`atspi_get_desktop`、`atspi_accessible_get_child_at_index`、`atspi_accessible_get_state_set`、`atspi_accessible_get_editable_text_iface`、`atspi_text_get_caret_offset`、`atspi_editable_text_insert_text` 等符号；
- 只接受 `pid > 0` 的租约，找不到目标进程的 focused editable 时返回 `TargetUnavailable`，不做“全局焦点盲写”；
- 密码/敏感角色按 `SensitiveBlocked` 处理；
- 插入位置优先取 caret offset，读不到时退回字符数末尾。

### 5. `voice_delivery_compositor`

位置：`src/delivery/compositor/`

- `CompositorBackend`：可注入的合成器/XTEST 注入接口；
- `CompositorSink`：线程池执行，超时 1500 ms，超时 `OutcomeUnknown`；
- `CommandCompositorBackend` 默认只在以下条件同时满足时可用：
  - `VOICE_DELIVERY_ENABLE_COMPOSITOR=1`；
  - X11 会话；
  - `xdotool` 存在；
- 必须有 `windowId`，否则 `TargetUnavailable`；
- 只接受纯 ASCII，非 ASCII 返回 `Unsupported`，避免 CJK/布局问题；
- 命令参数使用 `QProcess` 参数列表，不经过 shell。

默认关闭，不改变现有产品行为。

## 测试与结果

命令：

```bash
cmake -S src/ui -B build/ui -DCMAKE_BUILD_TYPE=Debug
cmake --build build/ui -j4
ctest --test-dir build/ui --output-on-failure
```

结果：

```text
100% tests passed, 0 tests failed out of 11
```

覆盖矩阵：

| 测试 | 覆盖点 |
|---|---|
| `voice-delivery-core-tests` | 17 个用例：成功、TargetUnavailable 降级、expired/stale/readonly、敏感阻断、OutcomeUnknown 停止、重复回调、超时后迟到回调、剪贴板超时、手动复制、无 sink、异常、role 排序 |
| `voice-delivery-clipboard-tests` | 注入 writer、剪贴板不可用、stale/readonly 租约仍可复制 |
| `voice-delivery-atspi-tests` | 缺 pid 拒绝盲写、敏感阻断、桥不可用、桥成功回调 |
| `voice-delivery-compositor-tests` | 缺 window 拒绝、敏感阻断、后端不可用、后端成功、默认门控关闭、非 ASCII 拒绝 |
| `voice-delivery-contract-compile-test` | contract 仅 QtCore 可编译，TargetLease 状态机 |
| `voice-ui-delivery-router-tests` | UI 适配层：协议成功不复制、TargetUnavailable 复制、invalid ticket 复制、OutcomeUnknown 不复制、敏感阻断、手动复制 |
| `voice-ui-broker-tests` | 新增 ticket JSON 往返与旧字段兼容：`pid`/`window_id` 缺失时回退 0/空 |

兼容性检查：

- `TargetTicket` 增加 `pid`、`windowId` 是向后兼容的：旧 addon 消息缺少字段时解析为 0/空；
- `voice_delivery_contract` 单独编译目标只链接 `Qt6::Core`，确认没有 QtGui/QML/Network 依赖；
- `voice-ui` 主程序、`voicebroker` Fcitx5 addon 都能重新编译通过；
- `voice-ui --help` 在 offscreen 平台启动冒烟通过。

## 当前限制

1. **AT-SPI 真实链路尚未在桌面验收**：当前环境的 `org.a11y.Bus` 没有运行，只有 `libatspi.so.0` 运行库、没有开发头文件。单测覆盖的是 `AtspiSink` 和桥接口，不是真实 GNOME/KDE 窗口。
2. **AT-SPI 需要 pid 才能工作**：当前 Fcitx5 addon 只能上报 `context->program()`，拿不到真实 pid/window。`AtspiSink` 明确拒绝 `pid<=0` 的盲写，所以当前默认路径实际仍会走剪贴板。
3. **Compositor 默认关闭**：只在 `VOICE_DELIVERY_ENABLE_COMPOSITOR=1`、X11、`xdotool`、明确 windowId、纯 ASCII 时尝试；Wayland、CJK、密码框都不会走这条路。
4. **自动剪贴板兜底是新行为**：Router 链已让 `TargetUnavailable` 自动复制，但真实 Fcitx5 端到端仍需安装新 `libvoicebroker.so`、重启 fcitx5 后用真实应用验收。
5. **未做独立动态库/ABI 版本化**：当前是内部静态库，适合先稳定接口；等 AT-SPI/Compositor 真实验收后再考虑共享库和 ABI 约束。

## 下一步建议

1. 先做 **真实 Fcitx5 端到端验收**：安装新 addon、重启 fcitx5，验证 `Inserted`、`TargetUnavailable → CopiedFallback`、`OutcomeUnknown` 三条路径。
2. 在开启 AT-SPI 的桌面（GNOME/KDE）做 `AtspiSink` 真机测试，重点看 pid 目标过滤、焦点丢失、密码框、终端。
3. 由全局触发层补 `pid`/`windowId`，再评估 Compositor/Portal；在此之前不把 AT-SPI/Compositor 设为默认路径。
4. 如果后续要把交付库给 CLI、其他前端复用，再把 `voice_delivery_core` 抽成共享库并固定 ABI；当前不建议提前做。
