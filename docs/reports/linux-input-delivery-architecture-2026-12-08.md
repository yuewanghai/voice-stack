# Linux 语音输入目标交付架构：可降级、可观测、可回滚的完整方案

日期：2026-12-08  
适用：vs300 当前 Qt/C++ UI + Fcitx5 addon + broker 架构  
目标：在“应用不走标准输入法协议、Fcitx5 拿不到焦点、Wayland/X11 差异、终端/密码框/焦点切换”等情况下，做到**文本不丢、不误写、不污染新窗口、失败可解释**。

> 没有“完美”的 Linux 文本注入方案。Wayland 没有统一的全局焦点 API，应用工具包和输入法支持差异很大，CJK 模拟键盘也不可靠。本方案追求的是：**任何一条路径失败时都能安全降级，而不是假设一条路径通吃。**

## 1. 设计目标与非目标

### 1.1 目标

1. **触发不依赖目标应用**：非 Fcitx5 应用也能开始录音。
2. **交付分层降级**：协议提交优先；不可用时依次尝试 AT-SPI、合成器注入、剪贴板。
3. **目标锁定在按下瞬间**：松键后不追新焦点，避免把文字写进用户后来切换的窗口。
4. **失败不丢文本**：交付失败时至少进剪贴板；剪贴板不可用时保留在 UI 内存并提供手动复制。
5. **敏感输入框零自动写入、零自动复制**。
6. **结果未知不重复写入**：commit 超时后不再尝试其他插入方式，只复制并提示检查。
7. **可观测**：每次交付记录“触发源、目标类型、sink、降级原因、耗时”，不记录正文。
8. **可回滚**：新路径全部走 feature flag，失败可退回当前 Fcitx5-only 路径。

### 1.2 非目标

- 不做全量 AT-SPI FocusProvider；AT-SPI 只作为可选目标提供者和 Unicode 插入 sink。
- 不把 libei/portal 作为唯一交付路径；它只是 Wayland 的可选增强。
- 不默认自动粘贴；默认“复制 + 用户 Ctrl+V”。
- 不追求“任意应用、任意语言、任意布局都能模拟键盘输入”；CJK 模拟键盘需逐应用验证。

## 2. 总体架构

```mermaid
flowchart TB
    subgraph Trigger[触发层]
        F[Fcitx5 addon<br/>仅在有 InputContext 时]
        P[Portal GlobalShortcuts<br/>Wayland 可选]
        X[X11 XGrabKey<br/>X11]
        E[evdev<br/>最终兜底]
    end

    F --> AR[TriggerArbiter<br/>去重/单源持有/事件时间]
    P --> AR
    X --> AR
    E --> AR

    AR --> SC[SessionCore<br/>控制线程]
    SC --> TL[TargetLeaseStore<br/>按下时锁目标]
    TL --> TP[TargetProvider<br/>Fcitx5 / X11 / AT-SPI / Null]
    SC --> DR[DeliveryRouter<br/>控制/IO 线程]
    DR --> S1[ProtocolSink<br/>Fcitx5 commitString]
    DR --> S2[AtspiSink<br/>EditableText insert]
    DR --> S3[CompositorSink<br/>portal/libei/wtype/ydotool]
    DR --> S4[ClipboardSink<br/>QClipboard + 可选 PasteBackend]
    S4 --> UI[胶囊/Toast<br/>已复制/已插入/已阻止]
    S1 --> B[Broker]
    B --> F
```

### 2.1 核心原则

1. **触发层与交付层解耦**：Fcitx5 不再是唯一触发入口。
2. **目标租约与文本分离**：文本在松键后继续 finalize，目标租约在按下时已经锁定。
3. **降级只对“确定失败”继续**：超时/结果未知不继续尝试其他插入方式，避免重复写入。
4. **剪贴板是最后一道保险，不是第一选择**：能原生插入时仍走原生插入。
5. **目标身份优先于应用身份**：只认 `app_id` 不够，至少要有窗口/控件级标识；否则不自动粘贴。

## 3. 核心契约

### 3.1 TargetTicket 扩展

当前 `TargetTicket` 只有 `ticketId/appId/focusEpoch/sensitive`。建议保留兼容字段，新增可选字段：

```cpp
enum class TargetKind {
    None,
    Fcitx5InputContext,
    X11Window,
    AtspiAccessible,
    WaylandSurface,
};

enum class TargetCapability {
    CommitString,
    AtspiEditableText,
    CompositorText,
    ClipboardOnly,
};

struct TargetTicket {
    QString ticketId;          // Fcitx5 租约；非 Fcitx5 可为空
    QString appId;             // 真实 program/WM_CLASS，不再固定字符串
    QString windowId;          // X11 window / Wayland surface id（可空）
    qint64 pid = 0;
    QString accessibleId;      // AT-SPI 对象标识（可空）
    TargetKind kind = TargetKind::None;
    QFlags<TargetCapability> capabilities;
    QString pasteProfile;      // terminal/emacs/default/manual
    quint64 focusEpoch = 0;
    bool sensitive = false;
    bool editable = false;
    QDateTime createdAt;
    QDateTime expiresAt;
};
```

兼容策略：

- JSON 编码只增加可选字段；旧 addon 不传时，`kind` 回退 `Fcitx5InputContext`，`appId` 回退旧值。
- `ticketId` 为空不再等于“无效”；非 Fcitx5 目标允许无 ticket，但只能走 AT-SPI/剪贴板，不能走协议提交。
- `isValid()` 拆成 `hasProtocolLease()` 和 `isTargetAlive()`，避免把“无 ticket”误判成“无目标”。

### 3.2 TargetLease

```cpp
struct TargetLease {
    QString leaseId;
    TargetTicket ticket;
    TriggerSource source;      // Fcitx5/Portal/X11/evdev
    qint64 capturedAtMonoMs;
    bool stale = false;
    QString staleReason;       // focus_changed/target_closed/broker_down
};
```

- **按下时捕获**：`SessionCore::onHotkeyPressedAt()` 里 acquire，不在松键后重新取焦点。
- **松键后验证**：`validate()` 检查目标是否仍存活、是否仍聚焦、是否仍可编辑。
- **失效不取消会话**：焦点切走只标 `stale`，继续 ASR；final 时直接走剪贴板。这样不会因为用户切窗口而丢掉整段话。

### 3.3 DeliveryResult 扩展

保留现有 `DeliveryOutcome`，新增“原因”维度，避免 UI 只能看到 `TargetUnavailable`：

```cpp
enum class DeliveryReason {
    None,
    NoTarget,
    FocusChanged,
    TargetClosed,
    BrokerDown,
    CommitTimeout,
    Sensitive,
    ReadOnly,
    CompositionActive,
    ClipboardUnavailable,
    PermissionDenied,
    SinkUnsupported,
};
```

UI 继续使用 `Inserted / CopiedFallback / SensitiveBlocked / TargetUnavailable / Unsupported / OutcomeUnknown`，详情里带 `reason`。

## 4. 触发层

### 4.1 触发源优先级

| 优先级 | 触发源 | 适用 | 权限/代价 | 说明 |
| --- | --- | --- | --- | --- |
| 1 | Fcitx5 addon | 应用接入 Fcitx5 且有焦点 | 无额外权限 | 目标质量最高，直接拿 InputContext |
| 2 | Portal GlobalShortcuts | Wayland 且桌面支持 | 用户授权一次 | 隐私最好，不读全键盘 |
| 3 | X11 XGrabKey | X11 | 无 root | 只抓指定组合键，冲突时失败 |
| 4 | evdev | Wayland/X11 兜底 | `input` 组权限 | 读全键盘，隐私成本最高；只做最后兜底 |

### 4.2 TriggerArbiter

```cpp
struct TriggerEvent {
    TriggerSource source;
    Phase phase;             // Press / Release
    quint64 eventMonoMs;
    QString physicalKey;     // 归一化后的键名
};
```

规则：

1. **单源持有**：一次会话只允许一个 source 持有；其它 source 的 press/release 忽略。
2. **时间去重**：同一物理键在 150–250 ms 内只接受第一个 press；release 只接受 owner 的 release。
3. **优先级选择**：同一按键同时到达时，Fcitx5 > Portal > X11 > evdev；因为 Fcitx5 的目标质量最高。
4. **owner 失联**：owner 在 release 后 300 ms 未到，允许次优 source 接管 release，避免会话卡在 Recording。
5. **事件时间**：全部用 `CLOCK_MONOTONIC` 的 `eventMonoMs`，不用 UI 处理时刻；现有链路已经这么做，继续保留。

### 4.3 无权限时的降级

- 没有 `input` 组权限：禁用 evdev，提示“全局触发不可用，可继续使用 Fcitx5 内触发”；不崩溃、不反复弹窗。
- Portal 不可用：跳过，尝试 X11/evdev。
- X11 grab 失败（快捷键被 WM 占用）：提示换键，或退到 evdev。
- 所有全局触发都不可用：保留 Fcitx5-only 模式；UI 明确显示当前覆盖范围。

## 5. 目标获取

### 5.1 目标提供者

```cpp
class TargetProvider {
public:
    virtual TargetLease acquire(const TriggerContext &ctx) = 0;
    virtual bool validate(const TargetLease &lease) = 0;
};
```

实现：

1. **Fcitx5TicketProvider**：从 broker 的最近 ticket 取；`app_id` 用 `InputContext::program()`，空时回退 `fcitx5-input-context`；读 `PasswordOrSensitive`、preedit 状态。
2. **X11TargetProvider**：`XGetInputFocus` + `_NET_WM_PID` + `WM_CLASS`；记录 window id、pid、app class。
3. **AtspiTargetProvider**：读 `AtspiAccessible` 焦点对象；记录 accessible id、role、`EDITABLE`、`READ_ONLY`、`PASSWORD_TEXT`。
4. **NullTargetProvider**：Wayland 无焦点 API、或所有 provider 都失败时使用；只允许剪贴板。

### 5.2 目标验证

| 目标类型 | 验证条件 |
| --- | --- |
| Fcitx5 | `focusEpoch` 未变、InputContext 仍聚焦、`ticket` 未过期、未进入密码态 |
| X11 | active window id 与捕获时一致、pid 仍存活、窗口未销毁 |
| AT-SPI | 焦点 accessible 与捕获时一致、仍 `EDITABLE`、非 `READ_ONLY`、非 `PASSWORD_TEXT` |
| Wayland surface | 无全局验证能力；只能依赖 AT-SPI 或直接剪贴板 |

验证失败：`lease.stale = true`，final 时不再尝试任何插入，直接剪贴板；提示“目标窗口已切换，已复制，未写入新窗口”。

## 6. 交付路由

### 6.1 Sink 顺序

```text
SensitiveGuard
  → ProtocolSink (Fcitx5 commitString)
  → AtspiSink (EditableText insert)
  → CompositorSink (portal/libei/wtype/ydotool)
  → ClipboardSink
```

顺序理由：

- **ProtocolSink** 最像原生输入，光标/撤销/输入法状态最干净。
- **AtspiSink** 直接插入 Unicode，不依赖键盘布局；但覆盖有限、可能卡住。
- **CompositorSink** 覆盖更广，但 CJK/布局/权限问题多。
- **ClipboardSink** 最通用，作为最终保险。

### 6.2 不是“无脑顺序重试”

这是本方案最关键的安全规则：

| 上一个结果 | 是否继续下一个 sink | 理由 |
| --- | --- | --- |
| `Inserted` | 停止 | 已成功 |
| `TargetUnavailable` / `Unsupported` | 可以继续 | 确定没有写入 |
| `SensitiveBlocked` | 停止 | 安全策略 |
| `OutcomeUnknown`（超时/连接断） | **停止插入，只复制** | 可能已经写入，继续插入会重复 |
| `ClipboardUnavailable` | 停止，保留 UI 文本 | 没有安全落点 |

因此 `ProtocolSink` 800 ms 超时后，不再尝试 AT-SPI/Compositor；只调用 `ClipboardSink.copy()`，并提示“提交结果未知，已复制，请检查是否已插入”。这能避免最糟的“双份文本”。

### 6.3 DeliveryRouter 伪代码

```cpp
DeliveryResult DeliveryRouter::deliver(const QString &text, const TargetLease &lease)
{
    if (lease.ticket.sensitive) {
        return result(SensitiveBlocked, DeliveryReason::Sensitive);
    }
    if (!lease.isTargetAlive()) {
        return clipboardOnly(text, lease.staleReason);
    }

    QVector<DeliverySink*> plan = buildPlan(lease);
    for (DeliverySink *sink : plan) {
        if (!sink->canAttempt(lease)) continue;

        DeliveryAttempt a = sink->insert(text, lease, deadlineFor(sink));
        if (a.outcome == Inserted) return a.result;
        if (a.outcome == SensitiveBlocked) return a.result;
        if (a.outcome == OutcomeUnknown) {
            // 可能已写入，绝不继续插入
            return clipboardOnly(text, a.reason, /*warn=*/true);
        }
        // TargetUnavailable / Unsupported 才继续
    }
    return clipboardOnly(text, DeliveryReason::NoTarget);
}
```

## 7. 降级矩阵

| 场景 | 触发 | 目标 | 交付 | 用户可见结果 |
| --- | --- | --- | --- | --- |
| Fcitx5 应用，焦点正常 | Fcitx5 | InputContext | ProtocolSink | 直接上屏 |
| Fcitx5 应用，松键前焦点切走 | Fcitx5 | 旧 lease 失效 | ClipboardSink | “已复制，未写入新窗口” |
| 非 Fcitx5，X11，标准输入框 | X11/evdev | X11 window | AT-SPI（可编辑）→ Clipboard | 能插入则插入；否则复制 |
| 非 Fcitx5，Wayland，标准输入框 | Portal/evdev | AT-SPI 或无 | AT-SPI → Clipboard | 多数情况复制 + 手动粘贴 |
| 非 Fcitx5，Wayland，无 AT-SPI | Portal/evdev | Null | Clipboard | “已复制，按 Ctrl+V” |
| 终端 | 任意 | 终端 window | Clipboard + 终端 profile | 默认手动；自动粘贴用 `Ctrl+Shift+V` |
| Emacs | 任意 | Emacs window | Clipboard + `Ctrl+Y` profile | 默认手动；自动粘贴需验证 |
| Vim/Neovim | 任意 | 终端/窗口 | Clipboard only | 手动 `"+p`，不自动 |
| 密码框 | 任意 | Fcitx5/AT-SPI 检测 | 停止 | “检测到密码框，已阻止” |
| 只读输入框 | 任意 | AT-SPI `READ_ONLY` | Clipboard | “只读，已复制” |
| 输入法组合中 | Fcitx5 | preedit 非空 | 等待 200 ms → Clipboard | 不打断组合；必要时复制 |
| Broker 断开 | 任意 | Fcitx5 lease 失效 | Clipboard | “连接中断，已复制” |
| commit 800 ms 超时 | Fcitx5 | 结果未知 | Clipboard only | “结果未知，已复制，请检查” |
| 剪贴板不可用 | 任意 | 无 | 保留 UI 内存 + 手动复制 | “剪贴板不可用，文本仍保留” |
| 应用退出 | 任意 | target closed | Clipboard | “目标已关闭，已复制” |
| 锁屏 | 任意 | 不可用 | 取消会话 | 不写入、不复制 |
| 快速重按 | 任意 | 多会话 | 代际过滤 | 旧回调不写新会话 |
| 同一应用多窗口 | 任意 | window id 不同 | 只写捕获窗口 | 不串窗口 |
| CJK 文本 | 任意 | 模拟键盘 | 默认 Clipboard | 避免布局/编码导致乱码 |
| 无全局触发权限 | Fcitx5 | Fcitx5 only | Fcitx5 协议 → Clipboard | 覆盖范围提示 |

## 8. 特殊场景细化

### 8.1 焦点切换

- **按下瞬间锁目标**；松键后不跟随焦点。
- 如果用户在 finalize 期间切走：旧 lease `stale`，不写入新窗口，直接剪贴板。
- 如果用户切回原窗口：重新验证 active target 与 lease 一致，才可以协议提交；否则仍剪贴板。
- 不再用 `onFocusOut` 直接 `cancel()`；改为 `markTargetStale()`。这是对当前行为的关键修正。

### 8.2 Broker 断开/重连

- 断开时标记 `protocolAvailable=false`，不取消会话。
- final 时直接 `ClipboardSink`；重连后新会话再走协议。
- 旧 `commit` 回调如果晚到，用 `deliveryId` 丢弃，不改变已定的结果。

### 8.3 Commit 超时

- 800 ms 超时即 `OutcomeUnknown`。
- 不重试 commit；不尝试 AT-SPI/Compositor；只复制。
- UI 文案必须说明“可能已插入”，避免用户重复粘贴造成双份。

### 8.4 剪贴板

- `ClipboardSink` 必须在 GUI 线程执行（Qt `QClipboard` 限制）。
- 控制线程通过 `ClipboardBridge` 排队，不直接用 `QGuiApplication::clipboard()`。
- 复制成功：`CopiedFallback`；复制失败：保留 `text` 在 `SessionCore`/历史中，UI 提供“重试复制”。
- 不自动恢复旧剪贴板：不可靠，且可能覆盖用户刚复制的内容。
- 可选“敏感剪贴板标记”：非敏感文本可设置 `x-kde-passwordManagerHint` 为 `secret`，减少剪贴板管理器收录；敏感文本直接不复制。

### 8.5 终端/Emacs/Vim

- 不做“统一 Ctrl+V”。维护 `PasteProfile`：
  - `default`: `Ctrl+V`
  - `terminal`: `Ctrl+Shift+V`
  - `emacs`: `Ctrl+Y`
  - `vim`: 不自动，提示手动 `"+p`
  - `unknown`: 不自动，只复制
- 自动粘贴只在 `lease` 仍有效、active window 一致、profile 明确时执行；执行前再校验一次窗口 id。
- CJK 文本默认不自动粘贴；自动粘贴作为实验特性，按应用白名单逐项验证。

### 8.6 输入法组合中

- Fcitx5 `InputContext` preedit 非空时，`commitString` 可能污染组合。
- 策略：等待 200 ms 让组合结束；仍非空则不走协议，直接剪贴板并提示。
- 不在用户组合拼音时强行 `reset()`，避免丢失用户正在输入的内容。

### 8.7 敏感输入框

- Fcitx5 `CapabilityFlag::PasswordOrSensitive`。
- AT-SPI `PASSWORD_TEXT` 角色。
- 命中后：不自动写入、不自动复制、不加入历史；会话结束即丢弃正文。
- 如产品确需“手动复制”，放在设置里显式开启，并且每次弹确认；默认关闭。

### 8.8 目标身份不足

- 只有 `app_id`、没有 window/accessible/input-context 时，**不自动粘贴**，只复制。
- 避免“同一个应用多个窗口”把文字粘到错误窗口。
- `app_id` 必须来自真实 program/WM_CLASS，不能再用固定字符串。

## 9. 线程、时序与幂等

### 9.1 线程归属

| 模块 | 线程 | 原因 |
| --- | --- | --- |
| evdev/X11/Portal 触发 | 专用 trigger 线程 | 低延迟、不阻塞 UI |
| TriggerArbiter | 控制线程 | 单源状态 |
| SessionCore | 控制线程 | 会话状态唯一持有者 |
| ProtocolSink | 控制线程 + broker 异步 | 现有 broker 已是异步 |
| AtspiSink | 专用 IO 线程 | AT-SPI 可能阻塞，必须超时 |
| CompositorSink | 专用 IO 线程 | 外部命令/portal 可能阻塞 |
| ClipboardSink | GUI 线程（bridge 排队） | Qt 限制 |
| 胶囊/Toast | GUI 线程 | 只读快照 |

### 9.2 时序预算

| 阶段 | 预算 |
| --- | --- |
| press → SessionCore begin | ≤ 5 ms（控制线程） |
| final text → 首个 sink | ≤ 10 ms |
| Protocol commit | 800 ms 上限 |
| AT-SPI insert | 300 ms 上限 |
| Compositor insert | 500 ms 上限 |
| Clipboard copy | 50 ms 上限 |
| 总交付预算 | 1.5 s 内必须出结果 |

### 9.3 幂等

- 每次交付带 `deliveryId`；旧 `deliveryId` 的回调只记录，不改变当前会话。
- `ProtocolSink` 的 commit 不能幂等，因此超时后绝不重试。
- `AtspiSink` 插入前记录 `accessibleId` + `focusEpoch`；插入后不重试。
- `ClipboardSink.copy` 可重试；复制前比较当前剪贴板文本，避免重复覆盖相同内容。

## 10. 安全与隐私

1. **evdev 只做最后兜底**：读全键盘的隐私成本高；优先 Portal GlobalShortcuts 或 X11 grab。
2. **不记录正文**：日志只记录 `text_len`、`app_id`、`sink`、`reason`、耗时。
3. **敏感框零自动复制**：避免密码进入剪贴板历史。
4. **剪贴板提示**：复制后 UI 明确提示“已复制”，让用户知道内容进入剪贴板。
5. **不默认自动粘贴**：减少误粘到错误窗口的风险。
6. **权限最小化**：evdev 进程不联网、不持久化按键、只过滤配置的热键；如可行，用单独小 daemon。
7. **不滥用 uinput**：模拟键盘只作为可选 sink，不作为默认。

## 11. 可观测性

### 11.1 事件

```text
session_trigger { source, event_ms }
target_acquired { kind, app_id, window_id, pid, sensitive, editable }
target_stale { reason }
delivery_attempt { sink, outcome, reason, latency_ms, text_len }
delivery_final { outcome, reason, total_ms }
trigger_duplicate { sources, delta_ms }
```

### 11.2 指标

- 会话开始成功率（按应用/桌面）。
- 协议插入率、AT-SPI 插入率、剪贴板兜底率。
- `OutcomeUnknown` 率。
- 焦点切换导致的 stale 率。
- 敏感框拦截数。
- 双源重复触发数。
- 用户额外操作次数（复制后是否粘贴，可用 UI 事件近似）。

### 11.3 Feature flags

```text
delivery.auto_clipboard = true      // P0 默认开
delivery.auto_paste = false         // 默认关
delivery.atspi = false              // 灰度
delivery.compositor = false         // 灰度
trigger.global = false              // P1 灰度
trigger.portal = false              // 灰度
target.follow_focus = false         // 默认锁按下目标
```

## 12. 实施阶段

| 阶段 | 内容 | 工程量级 | 风险 |
| --- | --- | --- | --- |
| P0 | 契约扩展、TargetLease、DeliveryRouter、ClipboardSink、敏感/未知策略、测试 | 2–3 人日 | 低 |
| P1 | TriggerArbiter、X11/evdev 全局触发、NullTarget、双源去重 | 5–8 人日 | 中 |
| P2 | AT-SPI TargetProvider + AtspiSink、PasteProfile、终端/Emacs 适配 | 5–8 人日 | 中高 |
| P3 | Wayland Portal GlobalShortcuts、可选 libei/portal 注入 | 10–15 人日 | 高，版本依赖 |
| P4 | 合成器特定焦点提供者（KDE/GNOME 扩展） | 按需 | 高，维护成本大 |

### P0 交付物

- `DeliveryRouter` + `ClipboardSink`；
- `TargetTicket` 可选字段 + JSON 兼容；
- `SessionCore` 的 `TargetLease`/stale 语义；
- `OutcomeUnknown` 只复制、不重试；
- 单元/集成测试。

### P1 交付物

- `TriggerArbiter`；
- X11 XGrabKey + evdev 触发；
- `NullTargetProvider`；
- 非 Fcitx5 应用会话开始；
- 双源仲裁测试。

### P2 交付物

- AT-SPI 焦点 provider + 插入 sink；
- `PasteProfile` 与终端/Emacs 适配；
- 自动粘贴灰度；
- CJK 验证矩阵。

## 13. 测试矩阵

### 13.1 应用矩阵

| 类型 | 例子 | 重点 |
| --- | --- | --- |
| GTK | gedit、GNOME Terminal | Fcitx5/AT-SPI |
| Qt | Kate、QLineEdit 测试壳 | Fcitx5/AT-SPI |
| Electron/Chromium | Chrome、VS Code | Fcitx5 是否可用；AT-SPI 稳定性 |
| 终端 | GNOME Terminal、Konsole、Alacritty、kitty | 粘贴键、CJK |
| 编辑器 | Emacs、Vim/Neovim | `Ctrl+Y`/`"+p`，不自动 |
| Java/Swing | 任意 Swing 输入框 | Fcitx5/XIM、剪贴板 |
| 游戏/自绘 | SDL、Unity | 无输入框，剪贴板 |
| 密码管理器 | KeePassXC 等 | 敏感拦截 |

### 13.2 环境矩阵

- X11：GNOME/Xfce/KDE。
- Wayland：GNOME、KDE、Sway/Hyprland（wlroots）。
- XWayland 应用。
- Fcitx5 开/关；IBus 共存（至少不冲突）。

### 13.3 故障注入

- kill broker；
- ticket 过期；
- finalize 期间切焦点；
- 目标窗口关闭；
- commit 超时；
- AT-SPI 调用 hang；
- 剪贴板被占用/不可用；
- 同一按键双源同时到达；
- 100 次快速重按；
- 锁屏/解锁。

### 13.4 验收标准

| 指标 | 目标 |
| --- | --- |
| 非 Fcitx5 应用会话开始成功率 | ≥ 95%（有全局触发后） |
| 协议插入成功率 | 不低于当前基线 |
| 交付失败文本保留率 | 100%（剪贴板可用） |
| 敏感框自动写入/复制 | 0 |
| `OutcomeUnknown` 后重复插入 | 0 |
| 双源重复触发 | 0/100 次 |
| 焦点切走后写入新窗口 | 0 |
| 同应用多窗口串写 | 0 |

## 14. 代码落点

### 新增

```text
src/ui/delivery/target_lease.h/.cpp
src/ui/delivery/delivery_router.h/.cpp
src/ui/delivery/clipboard_sink.h/.cpp
src/ui/delivery/atspi_sink.h/.cpp
src/ui/delivery/compositor_sink.h/.cpp
src/ui/delivery/paste_profile.h/.cpp
src/ui/trigger/trigger_source.h
src/ui/trigger/trigger_arbiter.h/.cpp
src/ui/trigger/evdev_source.h/.cpp
src/ui/trigger/x11_source.h/.cpp
src/ui/trigger/portal_source.h/.cpp
src/ui/target/x11_target_provider.h/.cpp
src/ui/target/atspi_target_provider.h/.cpp
src/ui/target/null_target_provider.h/.cpp
```

### 修改

- `src/ui/include/ui_contract.h`：`TargetTicket` 可选字段；`DeliveryReason`。
- `src/ui/broker/broker_protocol.cpp`：可选字段编解码；旧客户端兼容。
- `src/ui/fcitx5/voice_broker_addon.cpp`：真实 `app_id`（`InputContext::program()`）；preedit/敏感状态；无焦点时不再假设“无事件”。
- `src/ui/broker/broker_text_delivery.*`：保留为 `ProtocolSink` 适配器，不再作为唯一 `TextDelivery`。
- `src/ui/controller/session_core.*`：`TargetLease`、stale 语义、`OutcomeUnknown` 只复制、`onFocusOut` 不再直接 cancel。
- `src/ui/controller/voice_session_controller.*`：只做 GUI 代理，新增 `targetKind`、`deliveryReason` 只读属性。
- `src/ui/qml/Capsule*.qml`：Toast 文案；不显示“Esc 取消”。

## 15. 风险与取舍

| 风险 | 概率 | 影响 | 缓解 |
| --- | --- | --- | --- |
| evdev 权限缺失 | 中 | 全局触发不可用 | 降级 Fcitx5-only + 设置引导 |
| Portal 版本不支持 | 中 | Wayland 触发不可用 | evdev 兜底；再退 Fcitx5-only |
| AT-SPI 卡住 | 中 | 交付延迟 | 专用线程 + 300 ms 超时；超时只复制 |
| CJK 模拟键盘乱码 | 中高 | 文本错误 | 默认剪贴板；自动粘贴白名单 |
| 双源重复触发 | 中 | 重复会话 | TriggerArbiter + 时间去重 |
| 剪贴板管理器收录 | 中 | 隐私 | 提示；敏感文本不复制；可选 secret hint |
| 目标身份误判 | 低中 | 粘错窗口 | 只认 window/accessible；身份不足只复制 |
| commit 超时重复 | 低 | 双份文本 | Unknown 后停止插入，只复制 |

## 16. 最终建议

**先做 P0，再做 P1，P2 灰度，P3 观察。**  
P0 解决“文本丢失”，P1 解决“非 Fcitx5 应用不能开始”，P2 解决“能直接插入但协议不通”的应用，P3 只作为 Wayland 增强。不要把 AT-SPI FocusProvider 或 libei 作为第一优先级；它们投入大、覆盖窄、版本依赖重。

如果只能选一个“最低成本、最高性价比”的组合：**P0 自动剪贴板兜底 + P1 触发与交付解耦**。这两步完成后，非标准应用至少能做到“按下能录、松键有字、失败不丢”，已经覆盖绝大多数实际场景。
