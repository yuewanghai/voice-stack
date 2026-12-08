# Linux 语音输入“非标准应用焦点”方案调研

日期：2026-12-08  
范围：GitHub 公开开源项目与项目文档，重点核对 OpenLess 及其他 Linux 语音输入/听写方案在“应用不走标准输入法协议、Fcitx5 拿不到输入框焦点”时如何交付文本。  
结论口径：只依据公开 README、产品页、项目文档和本仓库代码；未取得的源码不做实现级断言。

## 1. 结论先行

1. **没有看到成熟项目实现完整的 FocusProvider 链。** 公开项目的主流做法不是“想办法拿到任意应用的输入框焦点”，而是把问题拆成两层：触发层尽量独立，交付层优先走输入法协议，失败后落剪贴板。
2. **Fcitx5/IBus 的 `commitString` 仍是质量最高的主路径，但它只覆盖接入输入法的应用。** fcitx5-vinput、fcitx5-voice-input、NexTalk 这类方案本质都受同一限制；它们没有跨应用焦点获取。
3. **剪贴板兜底是行业共同做法，不是退而求其次的临时方案。** OpenLess、LexiSharp、Vocalinux、Dabri、Blurt 都把剪贴板作为“插入被阻止/没有目标”的通用兜底。差别只在于是自动复制、自动粘贴，还是让用户手动粘贴。
4. **模拟键盘能扩大覆盖，但不是默认路径。** xdotool、wtype、ydotool、dotool/uinput 可以绕开输入法焦点，但会引入 Wayland 权限、键盘布局、终端/Emacs 粘贴键不同、快捷键冲突和目标正确性问题。
5. **最低成本、最高性价比的路径不是先做焦点获取，而是“触发与交付解耦 + 自动剪贴板兜底”。** 先让会话在任意应用都能开始，再让交付层按“协议优先、剪贴板兜底”降级；焦点 Provider 和 Wayland portal 放到后面。

## 2. 公开项目对照

| 项目 | 触发方式 | 文本交付 | 无焦点/非标准应用时 | 可借鉴点 |
| --- | --- | --- | --- | --- |
| OpenLess | 平台全局热键；Linux 是原生 `linux/egui` 宿主，不走 Tauri/WebKitGTK | Linux 用 `linux/fcitx5-plugin` 的 Fcitx5 addon 做插入 | 产品文档明确：插入被阻止时自动复制到剪贴板，避免内容丢失 | **触发层与插入层分离**；剪贴板兜底是产品级行为，不是异常弹窗 |
| LexiSharp | 全局热键 | Fcitx DBus `CommitString` | DBus 不可用时自动回退剪贴板；Wayland 依赖 `wl-clipboard` 和 `/dev/uinput` 权限 | 有 `dbus_fallback_to_clipboard`、`dbus_timeout_ms` 这类显式降级配置 |
| Vocalinux | 默认按住 Right Alt，push-to-talk | xdotool、IBus、wtype、ydotool 或剪贴板 | 按桌面环境选择注入后端；Wayland 原生输入走 RemoteDesktop portal；最后有剪贴板兜底 | **按桌面/会话选择后端**，不假设一个注入器通吃 |
| fcitx5-vinput | Fcitx5 触发键，支持按住/点按 | Fcitx5 输入上下文提交 | 只覆盖接入 Fcitx5 的应用；没有独立焦点 Provider | 触发、ASR、LLM 都在 addon 内，覆盖有限但路径最短 |
| fcitx5-voice-input | Fcitx5 addon，VAD 自动分段 | Fcitx5 提交 | 同样只覆盖接入 Fcitx5 的应用 | 流式 ASR + VAD 的工程组织可参考 |
| whisper-input | evdev 全局键盘监听 | `xclip` 写剪贴板，`xdotool` 模拟 `Shift+Insert` 粘贴 | 不依赖 Fcitx5 焦点；但仅 X11，Wayland 未支持 | **底层触发 + 剪贴板/粘贴**的最小实现，适合评估成本 |
| Blurt | GNOME Shell 扩展 | 写入 PRIMARY selection 或剪贴板 | 不做直接插入，用户自己中键/粘贴 | 彻底绕开焦点问题，但多一步用户操作 |
| VoxInput | 全局触发 | `dotool` 模拟键盘输入 | 理论上任何应用/窗口系统都能打字 | 覆盖广，但键盘布局、快捷键冲突、目标正确性风险高 |
| Dabri | 全局快捷键 | 桌面特定输入法 + 剪贴板兜底 | 与 Vocalinux 类似，按桌面选择注入方式 | 多后端 + clipboard fallback 的另一佐证 |
| NexTalk | Fcitx5 Unix domain socket | Fcitx5 系统级注入 | 避开 ydotool，但仍是 Fcitx5 支持的应用路径 | 说明“走 socket”不等于“拿到任意焦点” |

### 2.1 OpenLess 的关键信息

- README 的仓库布局写明：`linux/fcitx5-plugin` 是 “Fcitx5 addon used by the Linux host for text insertion”，Linux 宿主是原生 `linux/egui`，不编译 Tauri/WebKitGTK。
- 产品页/README 反复写明：插入被阻止时，文本会复制到剪贴板；流式插入失败时回退为一次性粘贴。这说明它的兜底是**宿主层产品行为**，不是 addon 内部的焦点猜测。
- 由此可推断其结构是：**全局触发在 Linux 宿主，Fcitx5 只负责“能提交时的提交”**。这和“让 Fcitx5 addon 同时负责触发和交付”是两种架构。前者天然能在非 Fcitx5 应用里开始录音，后者不能。

> 说明：OpenLess 的 `linux/fcitx5-plugin` 源码未能通过公开 raw 路径取得，以上只到 README/架构说明层面；不对其内部是否处理 no-context 做实现级断言。

### 2.2 共同模式

1. **触发层独立**：全局热键/evdev/X11 grab 负责“开始/结束”，不依赖目标应用是否接入输入法。
2. **协议层优先**：目标应用有 Fcitx5/IBus 上下文时，`commitString` 是最干净、最像“原生输入”的路径。
3. **剪贴板兜底**：没有上下文、提交失败、焦点丢失时，复制到剪贴板，至少保证用户说的话不丢。
4. **模拟键盘是覆盖补充**：需要处理终端 `Ctrl+Shift+V`、Emacs `Ctrl+Y`、键盘布局、Wayland 权限和目标窗口判断。
5. **焦点 Provider 不是主流落地形态**：AT-SPI 只能覆盖部分 GTK/Qt/Chromium 应用，且要求 accessibility 开启；Wayland 没有跨应用全局焦点 API；libei/portal 仍在版本碎片化阶段。

## 3. 我们当前方案的实际状态

### 3.1 代码事实

- `src/ui/fcitx5/voice_broker_addon.cpp` 的 `onKeyEvent()` 在 `!context || !context->hasFocus()` 时直接 `return`。这意味着：应用不走 Fcitx5、或 Fcitx5 没拿到焦点时，**连 `press` 都不会产生**，会话根本不会开始。
- `ticketJson()` 的 `app_id` 固定为 `"fcitx5-input-context"`，不是真实应用标识。后续即使想做“按应用选择粘贴键”，当前 ticket 也不够。
- `src/ui/broker/broker_text_delivery.cpp` 的 `deliver()` 只走 broker；ticket 无效或 broker 未连接时返回 `TargetUnavailable`，类注释明确“不自动改投剪贴板或 AT-SPI”。
- `src/ui/controller/session_core.cpp` 的 `handleDelivery()` 收到 `TargetUnavailable` 后进入 Error，错误动作是 `Copy`，需要用户显式点“复制”；`copyCurrentText()` 只由 UI 调用。
- `src/ui/include/text_delivery.h` 写了目标形态 `ProtocolSink → AtspiSink → CompositorSink → ClipboardSink`，但当前实际只有 `ProtocolSink`；`src/ui/README.md:120` 把 AT-SPI/libei/剪贴板 sink 列为未实现。

### 3.2 判断

当前方案只解决了：

> 目标应用接入 Fcitx5、F8 按下时 Fcitx5 有焦点、broker 连接正常、commit 在 800 ms 内返回。

它**没有解决**用户提出的“应用不走标准协议、Fcitx5 获取不到焦点”的问题。而且问题比“交付失败”更靠前：addon 在无上下文时不会发 `press`，所以不是“文本送不进去”，而是“会话不会开始”。

## 4. 成本与收益

以下“改造量”是工程量级估计，不是承诺工期；按当前仓库的 Qt/C++ UI + Fcitx5 addon 结构估算。

| 方案 | 覆盖范围 | 改造量 | 主要风险/成本 | 性价比判断 |
| --- | --- | --- | --- | --- |
| A. 自动剪贴板兜底 | 会话已开始、但 commit 失败/目标失效 | 低，约 0.5–1 天 | 覆盖剪贴板；用户仍要按一次粘贴；敏感输入框必须禁止自动复制 | **先做**，立刻消除“文本丢失” |
| B. 触发与交付解耦（全局触发器） | 任意应用都能开始会话；有 Fcitx5 上下文则 commit，否则剪贴板 | 中，约 3–5 天 | 与 Fcitx5 热键重复触发；evdev 需要 input 组权限；Wayland/X11 后端差异；热键冲突 | **最高性价比的第二阶段** |
| C. 剪贴板 + 自动粘贴 | 任意应用，且能判断目标/粘贴键 | 中，约 2–4 天 | 终端 `Ctrl+Shift+V`、Emacs `Ctrl+Y`、布局/输入法切换、焦点被抢 | 可选，不建议默认开启 |
| D. AT-SPI FocusProvider | 仅部分 GTK/Qt/Chromium 应用 | 高，约 2–3 周 | accessibility 未开启、Electron/游戏/终端覆盖差；Wayland 无全局焦点 | 现在不做 |
| E. Wayland portal/libei | 现代合成器 | 高，依赖外部版本 | GNOME 合并未完成、KDE 版本门槛、文本注入能力不统一 | 观察，不阻塞当前版本 |
| F. uinput/dotool 模拟键盘 | 理论上任意应用 | 中，约 3–5 天 | `/dev/uinput` 权限、键盘布局、快捷键冲突、安全边界 | 作为最后兜底，不做默认 |

### 4.1 为什么 A 的收益被低估

A 不能解决“无 Fcitx5 上下文”的应用，但它能解决当前最常见的失败：**会话已经开始，commit 却因为 ticket 过期、焦点切换、broker 断开而失败**。这类失败在现有代码里会进 Error 并让用户点“复制”；改成自动复制后，用户至少不会丢失整段话。

### 4.2 为什么 B 是“最低成本覆盖非标准应用”的关键

B 把“触发”从 Fcitx5 addon 里拿出来：

- 全局触发器只负责 `press/release`，不假设目标应用支持输入法；
- 会话开始时尝试从 Fcitx5 addon 取 ticket；
- 有 ticket 且 commit 成功 → 原生插入；
- 无 ticket / commit 失败 → 自动剪贴板；
- 可选再做自动粘贴，但默认让用户按 `Ctrl+V`。

这比 AT-SPI FocusProvider 便宜得多，也不依赖应用是否实现 accessibility。代价是权限模型和双源仲裁：Fcitx5 与全局触发器可能同时收到同一个 F8，需要去重和“单一 source 持有会话”。

### 4.3 为什么现在不做 D/E

- **AT-SPI**：只能告诉你“某个无障碍树里的控件有焦点”，不等于“这个控件能接收文本”；终端、游戏、自绘 UI、Electron 的覆盖都不稳定。投入大，收益窄。
- **Wayland portal/libei**：方向正确，但版本碎片化严重；把产品可用性绑在合成器版本上，维护成本高于收益。当前应先做与合成器无关的剪贴板兜底。

## 5. 推荐路径

### P0：自动剪贴板兜底（先做，0.5–1 天）

1. 在交付层引入最小 `DeliveryRouter`：`ProtocolSink → ClipboardSink`。
2. 仅在以下条件自动复制：
   - `TargetUnavailable`；
   - `result.autoCopyAllowed == true`；
   - 非 `SensitiveBlocked`、非 `OutcomeUnknown`。
3. UI 给出明确反馈：“已复制，按 Ctrl+V 粘贴”，保留“重试/复制”动作作为手动路径。
4. 补测试：ticket 无效、broker 未连接、commit 超时、敏感输入框、剪贴板不可用。

**边界**：这一步不解决“无 Fcitx5 上下文连 press 都没有”的应用，只解决“会话已开始但交付失败”。

### P1：触发与交付解耦（第二阶段，3–5 天）

1. 增加独立全局触发器（优先 evdev；X11 可用 XGrabKey 作为低成本后端），只产生 `press/release`。
2. 会话启动时并行尝试获取 Fcitx5 ticket；拿不到就标记 `target=none`。
3. 交付时按 `ProtocolSink → ClipboardSink` 路由；`target=none` 直接走剪贴板。
4. 双源仲裁：同一物理按键在 150–250 ms 内只接受一个 source；Fcitx5 与全局触发器二选一持有会话。
5. 验收：VS Code、Chrome、终端、Qt/GTK 应用、一个非 Fcitx5 应用；统计“会话开始成功率、协议插入率、剪贴板兜底率、用户额外操作次数”。

### P2：可选自动粘贴（不默认开启）

- 在能可靠判断目标应用和粘贴键时，才用 `wtype`/`ydotool`/portal 自动粘贴；
- 终端、Emacs、非拉丁布局必须走应用特定键位或直接退回手动粘贴；
- 默认策略仍是“复制 + 用户粘贴”，避免抢焦点和误粘贴。

### 不建议现在做

- 全量 AT-SPI FocusProvider；
- 以 libei/portal 作为唯一交付路径；
- 把 uinput 模拟键盘作为默认注入方式。

## 6. 验收指标

| 指标 | 目标 |
| --- | --- |
| 非 Fcitx5 应用会话开始成功率 | ≥ 95%（有全局触发器后） |
| 协议插入成功率（Fcitx5 应用） | 不低于当前基线 |
| 交付失败时文本保留率 | 100%（剪贴板可用时） |
| 剪贴板兜底后用户额外操作 | 1 次粘贴（可接受）；自动粘贴另做 A/B |
| 敏感输入框自动复制 | 0 次 |
| 双源重复触发 | 0 次/100 次按压 |

## 7. 架构示意（Mermaid 源码，供 AI 读取）

```mermaid
flowchart LR
    K[物理按键 F8] --> G{触发源}
    G -->|Fcitx5 有焦点| A[Fcitx5 addon]
    G -->|全局触发器| E[Global Hotkey]
    A --> T[Target Ticket]
    E --> S[Session Core]
    T --> S
    S --> D{交付路由}
    D -->|ticket 有效且 commit 成功| P[ProtocolSink / commitString]
    D -->|无 ticket / 失败 / 超时| C[ClipboardSink]
    C --> U[用户 Ctrl+V 或可选自动粘贴]
    D -->|敏感输入框| X[拒绝自动写入/复制]
```

## 8. 参考链接

- OpenLess 仓库：<https://github.com/Open-Less/openless>
- OpenLess 全平台构建说明：<https://raw.githubusercontent.com/Open-Less/openless/master/openless-all/README.md>
- OpenLess 产品介绍（含剪贴板兜底）：<https://platform.beeknoee.com/github/Open-Less/openless>
- LexiSharp：<https://github.com/flyhunterl/LexiSharp-Linux>
- Vocalinux：<https://github.com/VocaHQ/vocalinux>
- Vocalinux README：<https://raw.githubusercontent.com/VocaHQ/vocalinux/main/README.md>
- fcitx5-vinput：<https://github.com/xifan2333/fcitx5-vinput>
- fcitx5-vinput README：<https://raw.githubusercontent.com/xifan2333/fcitx5-vinput/main/README.md>
- fcitx5-voice-input：<https://github.com/devcxl/fcitx5-voice-input>
- whisper-input：<https://github.com/pkulijing/whisper-input>
- whisper-input PyPI（evdev + xclip/xdotool）：<https://pypi.org/project/whisper-input/0.7.0/>
- Blurt：<https://github.com/QuantiusBenignus/blurt>
- VoxInput：<https://github.com/silenttectoni/VoxInput>
- Dabri：<https://github.com/AshBuk/dabri>
- Linux 注入方式综述（wtype/ydotool/portal/clipboard 的约束）：<https://voiceboard.online/best-dictation-linux/>

## 9. 本仓库代码位置

- `src/ui/fcitx5/voice_broker_addon.cpp`：`onKeyEvent()` 无焦点直接返回；`ticketJson()` 固定 `app_id`。
- `src/ui/broker/broker_text_delivery.cpp`：只走 broker，无自动剪贴板 fallback。
- `src/ui/controller/session_core.cpp`：`handleDelivery()` 对 `TargetUnavailable` 只进 Error + Copy。
- `src/ui/include/text_delivery.h`：目标形态是 `ProtocolSink → AtspiSink → CompositorSink → ClipboardSink`，当前只实现 ProtocolSink。
- `src/ui/README.md:120`：AT-SPI/libei/剪贴板 sink 未实现。
