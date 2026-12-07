---
status: accepted
date: 2026-12-07
deciders: yuewanghai
implementation: 29c957a
---

# ADR-0005：文本交付采用 target lease + 能力阶梯，输入法 commit 为主路径

## 背景

ASR 只负责把音频变成文本，不负责把文本送进目标应用。5.0 的 UI 必须在应用不实现标准输入法协议、焦点不确定、Wayland 限制和密码框等场景下给出确定行为，同时不能把“默认 Ctrl+V”或“默认 uinput”变成产品路径。

调研结论是：没有单一方法能同时覆盖所有应用、保持输入法体验并守住安全边界。可行做法是把“目标绑定”和“交付方式”分开：先绑定一个明确的目标，再按目标能力逐级降级。

## 决策

### 1. Target lease：在会话开始时绑定目标，而不是结束时找焦点

- Fcitx5 addon 在热键按下/会话开始时捕获 `InputContext`，生成一次性 `TargetTicket`。
- `TargetTicket` 至少包含：`ticket_id`、`app_id`、`focus_epoch`、`sensitive`、`created_at`、`expires_at`。
- ticket 独立于 ASR `task` / `sid`，不可复活、不可重用；会话结束、焦点变化、addon 断连或 TTL 到期都作废。
- 提交前重新校验：ticket 存在、目标仍聚焦、`focus_epoch` 未变、不是密码/敏感输入框、文本长度与 UTF-8 合法。
- 焦点变化时取消整个会话，而不是把文本改投到新焦点。理由：继续录音、继续上传没有意义，且会错投。
- 胶囊/悬浮窗必须 non-activating；否则胶囊一抢焦点，ticket 立即被 focus-out 作废。

### 2. Delivery ladder：输入法 commit 优先，按能力降级

固定顺序如下，不允许跳过前一层去“猜”：

1. **ProtocolSink（主路径）**：Fcitx5 / IBus 的 `commitString()`，目标由 ticket 绑定。
2. **AtspiSink（第二层）**：AT-SPI `EditableText.InsertText` / `SetTextContents`，插入后读回校验；密码/敏感控件拒绝。
3. **CompositorSink（第三层）**：libei / XDG RemoteDesktop portal，或对应合成器的 `wtype` / `kwtype`；显式授权，不默认使用 `/dev/uinput`。
4. **ClipboardSink（最后一级）**：只做显式 `CopiedFallback`，不自动按 Ctrl+V；终端单独处理 Ctrl+Shift+V / Shift+Insert。
5. **Unsupported**：以上都不可用时明确报“不支持直接输入”，不静默丢文本。

关键规则：

- **有 ticket 时只走 ProtocolSink**。commit 失败不自动改投 AT-SPI 或剪贴板，因为无法判断是否已经部分写入；返回 `TargetUnavailable` 或 `OutcomeUnknown`。
- **没有 ticket 时才允许 AT-SPI**。AT-SPI 失败也不自动粘贴；保留文本，交给用户选择“重试插入 / 复制 / 放弃”。
- **敏感目标直接 `SensitiveBlocked`**，不自动复制、不自动重试。
- **`OutcomeUnknown` 不自动重试、不自动复制**，提示用户检查目标；避免重复文本。
- **Clipboard 只在用户主动选择“复制”时使用**，或作为没有原生目标时的显式降级；不把 `Ctrl+V` 作为默认交付。
- **流式识别只做预览**：partial 进 HUD/输入面板，final 一次性 commit；不分块往光标写。目标中途失效时不会留下半句话。

### 3. 进程边界

推荐：Fcitx5 addon 是薄 target broker，独立 UI 进程持有 `VoiceSessionController` 与 ASR/capture 句柄。

- addon 拥有 `InputContext` 和热键，负责捕获 ticket、校验 ticket、执行 commit/cancel。
- UI 进程拥有 ASR/capture 生命周期，负责录音、状态机、HUD、交付决策。
- 两者通过 Unix domain socket 通信，权限 0600，使用 `SO_PEERCRED` 校验对端 uid，并带每会话随机 nonce。
- UI 崩溃：socket 断开，addon 立即作废 ticket、释放按住的键；ASR lease 在 4.5 s 内硬收尾。
- addon 崩溃：UI 收到 socket 断开，取消当前会话，不继续上传。
- 不推荐把 Controller/ASR 塞进 Fcitx 插件进程：插件崩溃会拖垮 ASR，且生命周期更难收口。

### 4. 交付结果

统一枚举，UI 只认这些结果：

| 结果 | 含义 | UI 动作 |
| --- | --- | --- |
| `Inserted` | 已通过原生通道写入 | 短暂成功提示，回到 Idle |
| `CopiedFallback` | 已复制，等待用户粘贴 | 提示“已复制，请粘贴” |
| `TargetUnavailable` | 目标已失效/焦点变化 | 重试插入 / 复制 / 放弃 |
| `SensitiveBlocked` | 密码或敏感输入框 | 拒绝；不自动复制 |
| `Unsupported` | 目标不支持任何通道 | 复制 / 放弃 |
| `OutcomeUnknown` | 可能已写入，无法确认 | 提示检查；不自动重试/复制 |

## 后果

- UI 必须新增 `TextDelivery` / `DeliveryRouter` 边界，不能把 commit 逻辑塞进 HUD。
- Fcitx5 addon 需要维护 ticket 表、focus epoch、敏感字段判断和 socket 生命周期。
- `ui_contract.h` 需要暴露 `TargetTicket`、`DeliveryOutcome`、`DeliveryRouter` 所需的最小类型。
- 测试必须覆盖：focus-out 取消、sensitive 拒绝、`OutcomeUnknown` 不自动重试、`end` 先于 `stop`、addon/UI 崩溃收口。
- 5.0 仍以 Fcitx5 为主；IBus、AT-SPI、libei 按能力逐步接入，不改变主路径语义。
- 2026-12-07 实施记录：ProtocolSink 已由 `src/ui/fcitx5/voice_broker_addon.cpp` + `src/ui/broker/*` 落地；本机 X11/GTK 目标验证通过。`SO_PEERCRED` uid 校验已做，nonce 和 AT-SPI/libei sink 仍待补。

## 被否决

- **默认 Ctrl+V 粘贴**：对输入法是体验倒退；终端、剪贴板管理器、密码框、焦点被抢都会出问题。
- **默认 `/dev/uinput` / ydotool**：需要 `input` 组权限，绕过合成器安全边界；任何拿到权限的程序都能读键盘、向任意窗口输入。
- **独立进程直接抢按键再合成输入**：抢到键不等于拿到合法输入目标；Wayland 下仍受焦点、权限、键盘布局限制。
- **commit 失败后自动改投新焦点**：会把文字送错窗口，比失败更糟。
- **分块流式 commit**：目标中途失效会留下半句话；预览与最终提交必须分离。
- **把 AT-SPI 当默认路径**：不是所有应用都暴露可编辑对象，浏览器/Electron 还可能只暴露占位符；它只能是第二层。

## 参考

- OpenLess：`https://github.com/Open-Less/openless`，target ticket + focus epoch + 多级 fallback。
- VocoType：`https://github.com/LeonardNJU/VocoType-linux`，严格 Fcitx/IBus commit、focus-out 取消、预览与最终提交分离。
- AT-SPI `EditableText`：`https://www.ubuntu.com/desktop/docs/en/latest/reference/accessibility/dbus/org.a11y.atspi.EditableText/`。
- libei / wdotool：`https://crates.io/crates/wdotool-core`。
- Handy Linux 粘贴限制：`https://handy.computer/docs/linux`。
