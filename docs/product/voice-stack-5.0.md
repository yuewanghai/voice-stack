---
status: design
version: 5.0.0-alpha.1
verified_commit: 31e29fb
scope: product
---

# voice-stack 5.0 输入法产品文档

本文回答三个问题：5.0 交付什么、各模块如何串成一条输入法、验收时看哪些数。ASR 的接口细节在 `docs/modules/asr.md`，采集契约在 `docs/contracts/capture.md`，UI 在 `docs/modules/ui.md`。

**当前状态**：UI 主路径已提交到 `release/5.0`。Fcitx5 addon 已能在真实 Fcitx5 5.1.12 中捕获 `InputContext`，通过 Unix socket 把 ticket 送到 UI，最终走 `InputContext::commitString()`。本机已验证 Mock ASR + 真实 F8 + 目标框，以及真实 ASR + 真实 Fcitx5 commit 的同进程组合；后者用 PipeWire 虚拟麦克风灌入 3.28 s TTS，目标框收到并提交 `这是一次真实语音输入测试。`。短按 F8 会留下活跃会话的缺陷在 `0655d2a` 修复；`d30711e` 又补了 8 s Arming 看门狗和 addon 侧 400 ms 焦点宽限，真实组合测试中 150 ms 失焦后回原目标仍只提交一次，700 ms 失焦则显式取消；`56732b4` 让采集层在 1.2 s 无帧时上报 1014，并允许用户直接再按 F8 从可重试错误重新开始。本轮又把 HUD 做成输入穿透（动态 `setMask`，Idle 缩到 1×1）、加了 UI 单实例锁、统一 `failSession` 错误收口、交付防重入和胶囊取消入口；ticket TTL 从 300 s 调到 330 s，为 300 s 会话上限留 30 s 余量。取消/焦点切换/错误复位现在先进 `Cancelling`，等 ASR `idle` 或 2 s 兜底再回 `Idle`，避免 `cancel → 立刻 begin` 撞 1003；commit 已发出时不接受取消。

**快速重按（2026-12-08）**：松开 F8 后进入 `Finalizing` 的窗口期内再按，不再丢第二段。早期版本用“预开采集 + 等旧 final 回 Idle 再 `begin`”，真实 ASR 中位 166 ms；第二轮升级为**同进程 A/B/C 三槽 ASR 池**：一个当前槽、两个 `prewarm` 只握手的 ready 槽，旧 final 不再阻塞新会话。Controller 在 `Finalizing` 中直接 `startSession(true)`，采集层 `qwen_capture_route` 在录音中切换到 ready 槽；旧 final 由 backend 用 `deferredFinal(slot, text)` 异步回传，Controller 按槽位投递到对应的旧 target，不会串到新窗口。

第三轮（2026-12-08）把剩下的 UI 阻塞拆掉：`qwen_capture_end_async` 让松键后的 256 ms tail 在独立线程完成，UI 主线程不再被 `sleep` 占住；下一次 `begin` 在 tail 窗口内接管同一条 PipeWire 流，不重新开麦。addon/broker/Controller 全链路携带 `event_ms`，按住时长按物理事件时间计算。真实 ASR + 虚拟麦克风 raw 探针：100/100 ms 5 连按从 4/5、丢 1 段提升到 **5/5、0 丢段、0 Error**；180/150 ms 为 **5/5**；100/100 ms 8 连按为 **8/8**。同轮基线（双槽 + 250 ms）为 100/100 3/5、180/150 4/5。

核心目标不是降低延迟，而是不丢用户已经说出的字。第三批后 UI 收到按键的排队延迟从基线的 161–243 ms 降到 1–5 ms；100/100 第 2、3 段 press→Recording 约 61/52 ms。剩余边界：第 4、5 段是 pending `start→stop` 短会话，启动计数不丢，但逐段文本尚未比对；新会话接管会截断旧 tail；更极端 <60 ms 连按未覆盖。测试仍依赖虚拟麦克风和焦点守护脚本；真实语音下旧 final 的跨窗口交付、物理麦克风、libei/Wayland 原生注入、Workbench、多桌面矩阵未完成，因此本文仍是 5.0 预发布设计记录；收口实验与回归见 `docs/reports/release-closure-2026-12-09.md`。

## 1. 产品定义

**一句话**：在 Linux 桌面按住一个热键说话，松开后 1 秒内把文字落到当前输入框；不改变用户已有的输入法习惯。

5.0 的“完整”指：

- ASR 会话核心可用，含租约与收尾兜底。
- PipeWire 采集层可用，能把真实麦克风音频稳定送到 ASR。
- UI 主路径可用：controller/HUD 边界、Mock 后端、契约测试；Fcitx5 addon + target broker + 真实 commit 已接。
- 三份主文档与契约、ADR、术语、构建诊断页齐全。
- 测试基线可复跑；产品级指标有目标、有历史实测、有复测计划。

5.0 **不承诺**：

- 离线识别；当前依赖 DashScope 云端。
- 多说话人分离、会议转写、长文听写。
- Wayland 全场景的悬浮窗/全局热键；5.0 先以 X11 验证，Wayland 作为后续立项。
- 关闭实时采集时没有按键前 256 ms 的 pre-roll；默认实时采集下只保留最近 1 秒。
- 现在就能覆盖 Wayland 全场景、AT-SPI/libei 降级、密码框之外的所有边缘输入框。

## 1.1 当前实现状态（56732b4）

| 部件 | 状态 | 说明 |
| --- | --- | --- |
| ASR | 可用 | ABI 4，9 符号；租约/收尾/错误码已有 |
| capture | 可用 | ABI 4，18 符号；`begin/end`、`trim_idle`、`suspend/resume`、`route`、`feed_pcm`、stats；1.2 s 无帧看门狗上报 1014 |
| UI Controller | 已实现 | 六态（含 `Cancelling`）、lease 1 s、finalize 6 s、快照去重、Arming 8 s 看门狗、Retry 热键复位、Finalizing 重按排队 + 预开采集、会话目标快照 |
| HUD | 已实现 | QML 胶囊；Arming/Recording/Finalizing/Cancelling/Error；动态 `setMask` 输入穿透，Idle 为 1×1；Arming/Recording 有取消 |
| 单实例与错误收口 | 已实现 | `QLockFile` 第二进程退出；`failSession` 统一停表/取消/进 Error；交付防重入 |
| Mock 后端 | 已实现 | 与真实快照同形；可回放失败结果 |
| 真实 ASR/capture 适配 | 已通过组合验证 | 双 ASR 句柄热备；`--real --broker` + 虚拟麦克风 + 真实 Fcitx5 commit；物理麦克风/多桌面待复测 |
| Fcitx5 addon / target ticket | 已实现并本机加载 | F8 + `InputContext` + `TargetTicket`；Unix socket；400 ms 焦点宽限 |
| 文本交付 | 已实现主路径 | `commitString`；800 ms 超时显式 `OutcomeUnknown` |
| AT-SPI / 剪贴板 sink | 已实现可选后端 | libei/Wayland 原生注入未实现；降级路径见 ADR-0005 |
| Workbench | 未实现 | 诊断面板留到 V1 |

## 2. 模块如何串起来

![端到端流水线](../diagrams/ui-flow.svg)

```mermaid
sequenceDiagram
  participant U as 用户
  participant H as HUD
  participant C as Controller
  participant CAP as capture
  participant A as asr
  participant D as DashScope

  U->>H: 按下热键
  H->>C: onHotkeyPressed
  C->>CAP: begin(task)
  C->>A: dispatch start
  CAP-->>A: feed_pcm（pre-roll + 实时）
  A->>D: WebSocket 音频帧
  D-->>A: partial / final
  A-->>C: snapshot_cb（composing/committed）
  C-->>H: partial / 电平 / 状态
  U->>H: 松开
  H->>C: onHotkeyReleased
  C->>CAP: end()（先收尾音）
  C->>A: dispatch stop
  D-->>A: task-finished
  A-->>C: snapshot state=idle
  C->>D: BrokerTextDelivery.commit
  D->>A: commitString（Fcitx5 addon）
```

装配顺序：

1. UI 进程启动 `TargetBrokerServer`，监听 Unix socket（`VOICE_STACK_UI_SOCKET` 可覆盖）。
2. Fcitx5 addon 连接 socket，发 `hello`，收到 `hello_ack` 后进入 connected。
3. addon 在 `InputContextFocusIn` 时 `watch()` 目标并递增 `focus_epoch`；F8 按下时生成 `TargetTicket` 并发 `press`。
4. UI `VoiceSessionController::initialize()` 调 `backend->initialize()`；失败进入 `Disabled`。
5. Mock 模式不创建真实句柄；`--real` 模式创建 ASR/capture 并 `qwen_capture_bind(asr)`。
6. `press` 触发 `onHotkeyPressed`，启动 UI tick（100 ms）与 lease（1 s）；`release` 触发 finalize（6 s）。
7. 最终文本由 `BrokerTextDelivery` 发 `commit`；addon 校验 ticket/epoch/focus/sensitive 后调 `commitString`，回 `commit_result`。
8. QML 只读 `voiceController` 的状态；HUD non-activating。

拆卸顺序：

1. 停热键与 lease 定时器。
2. `dispatch("cancel")`。
3. `qwen_capture_end()`。
4. `qwen_asr_destroy()` + `qwen_capture_destroy()`。
5. 释放 controller。

当前 `AsrCaptureBackend::shutdown()` 仍在 UI 线程同步执行第 3–4 步，退出时可能卡约 1.5 s；这是测试壳的已知缺口。正式接入必须把 `qwen_asr_destroy` 移到后台线程，再释放 controller。

## 3. 关键设计约束

| 约束 | 原因 |
| --- | --- |
| 一个 ASR 句柄一个 writer | 多 writer 会打乱帧序；库不保证并发 feed 的顺序；槽位池只让 active 槽接 PCM，其余槽只预连接 |
| 多订阅只广播快照 | 4 个订阅者是观察者，不是 4 个任务 |
| `end` 先于 `stop` | 先收尾音再收任务，避免最后一句被 1003 砍掉 |
| lease 在 UI 线程 | 它证明 UI 事件循环还活着；放后台线程就失去意义 |
| 快照整体替换，不做增量 | 库推的是完整状态；增量合并会制造“幽灵文本” |
| 文本按 `sid` 去重 | 重连/重放可能重复推送同一句 |
| 错误以快照 `last_error` 为准 | `feed_pcm` 的 1012/1003 有歧义 |

## 4. 指标：目标、历史实测、复测计划

旧 4.x 的 14 样本真机 + 真云端基线只能作为**参考**，不能直接当 5.0 承诺。UI 接入后必须重跑同一套口径。

| 指标 | 5.0 目标 | 历史实测（4.x，14 样本） | 状态 |
| --- | --- | --- | --- |
| 首字延迟 P50 | ≤ 450 ms | 405 ms | 待真实 Fcitx5 交付后复测 |
| 首字延迟 P95 | ≤ 700 ms | 645 ms | 待复测；样本偏少 |
| 末字到 final P95 | ≤ 650 ms | ≤ 593 ms | 待真实交付后复测 |
| Finalizing 中重按 → 新会话 Recording | ≤ 150 ms，且第二段不丢 | 100/100 第 2、3 段约 61/52 ms；pending 第 4、5 段约 134–146 ms；5/5 启动 | 启动计数 5/5；逐段文本待验收；100 ms 以下未覆盖 |
| 本地 RTF | ≤ 2.0% | ≤ 1.7% | 待复测 |
| 硬租约收尾上限 | ≤ 6.0 s | 6.0 s（设计值） | ASR 侧已验证；UI 侧待注入 |
| 单次录音上限 | 300 s | 300 s | 代码默认值；ticket TTL 330 s，留 30 s 余量 |
| ticket TTL | 330 s | 330 s | addon `kTicketTtlSeconds`；大于 300 s 会话上限 |
| dispatch p99 | ≤ 20 µs | 未测 | 设计目标，需压测 |
| 快照合并窗口 | 20 ms | 20 ms | 代码默认值 |
| 快照心跳 | 500 ms | 500 ms | 代码默认值 |

指标口径：

- **首字延迟**：从 `begin` 后第一帧成功 `feed_pcm` 到第一个非空 `composing` 快照。
- **末字到 final**：从 `end` 到 `committed_tail` 新增最后一句。
- **RTF**：本地处理耗时 / 音频时长；不含云端网络等待。
- **硬租约收尾**：从最后一次 `lease` 到快照 `state=idle/failed` 的上界。

这些数必须带“样本数、设备、网络、日期”。没有这四项的数字不进入验收报告。

## 5. 失败与恢复

| 场景 | 期望行为 |
| --- | --- |
| UI 崩溃/事件循环卡死 | 3 s 软告警；4.5 s 硬收尾；6 s 内关链、关麦；当前契约已具备，真实注入待做 |
| 网络断开 | 库内重连最多 3 次；失败推 1007；UI 提示重试 |
| 密钥失效 | 1006；不重试；UI 提示检查 `DASHSCOPE_API_KEY`，并提供“设置”入口打开 `voice-stack-settings` |
| 麦克风拔出 | 1.2 s 无帧 -> 1014；采集层关麦；UI 提示重按，F8 可直接重开 |
| 云端 300 s 未结束 | 1013；UI 提示分段 |
| 快照丢帧 | `sync` 重同步；按 `seq` 去重 |
| 重复 final | 按 `sid` 去重；`ended_seq` 只认领一次 |

## 6. 验收清单

### 6.1 模块级

- `cd src/asr && cargo test --release`：97 passed / 3 ignored。
- `CARGO_TARGET_DIR=target/abi4 cargo test --release --features abi-v4`：22 passed / 2 ignored。
- `cd src/capture && cargo test --release`：20 unit + 8 integration passed；C 头/ABI 冒烟单独编译。发布前确认 `target/release/libqwen_capture.so.4` 软链存在。
- `bash tools/simtest/run_matrix.sh`：14/14。
- `bash tools/dev_probe/run_real.sh 10 mock`：真麦克风链路通，快照有 partial。
- `cmake -S src/ui -B build/ui && cmake --build build/ui -j4`：UI 骨架构建通过。
- `./build/ui/voice-ui-tests`：24 passed（含三槽 overlap、pending release、事件时间用例），全部通过。
- `./build/ui/voice-ui-broker-tests`：7 个集成用例，全部通过。
- HUD 输入穿透：X11 `xwininfo -shape` 录音态为 `460x68+150+68`，Idle 为 `1×1`。
- 单实例：第一个 `--demo` 运行中启动第二个，第二个返回 0 且不产生新进程。
- `QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo --snapshot /tmp/voice-ui-hud.png`：QML 加载无绑定错误，并渲染 760×150 HUD 帧。

### 6.2 产品级

1. 按住说 3 s，松开 1 s 内出 final；partial 不闪空。
2. 连续 20 次短句：无重复、无乱序、无内存增长。
3. 录音中杀 UI：6 s 内云端任务收尾、采集关麦。
4. 录音中拔麦克风：1014 可见，不继续上传。
5. 切焦点/锁屏：<400 ms 短暂失焦回原窗口继续且只提交一次；更长时间失焦显式取消；恢复后旧音频不混入新句。
6. 300 s 长录音：到点 1013，提示分段。
7. 弱网/断网：1007 可重试；不出现“永远收尾中”。
8. focus-out：超过 400 ms 的失焦使 ticket 作废、本次取消，不把文字送错窗口。
9. 密码框：`SensitiveBlocked`，不复制、不重试。
10. 目标不支持 commit：`Unsupported` 可见，用户可显式复制。
11. HUD 胶囊外区域点击穿透到下面应用；Idle 时整个 760×150 窗口不拦截点击。
12. 启动第二个 UI：第二个退出，第一个 broker socket 不被抢走。
13. 交付结果未返回前连续点“重试”：只产生一次 commit。

### 6.3 文档级

- 任一接口变更，必须同步改 `docs/modules/asr.md` 或 `docs/contracts/capture.md`。
- 任一状态变更，必须同步改状态图与迁移表。
- 任一指标变更，必须写清样本数、设备、网络、日期。
- 旧文档只能从 `archive/` 引用，不得作为当前依据。

## 7. 风险

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| 真实 Fcitx5 commit 只在 X11/GTK 目标验证 | Wayland、Qt/XIM、密码框的真实行为仍未知 | 补 GTK/Qt/XIM 三类目标；Wayland 单独立项 |
| addon 的 `app_id` 是占位值 | HUD 的“目标应用”不可信 | 从 `InputContext` frontend 信息补；否则不展示 |
| ticket 无 nonce | 同 uid 进程理论上可伪造消息 | uid 校验已做；后续加每会话随机 nonce |
| Wayland 限制 | 悬浮窗/抓键不可用 | 5.0 先 X11；Wayland 单独立项 |
| HUD mask 只在 X11 验证 | Wayland 下 `setMask`/输入区域行为未知，可能重新挡住鼠标 | Wayland 用 layer-shell 的 input region 单独立项；5.0 不承诺 Wayland |
| pre-roll 缺口 | 首字前音频丢失 | 评估 capture `arm`，或明确不承诺 |
| 真云样本少 | 指标波动大 | 固定语料 + 多次重复 + 记录网络 |
| UI 线程同步 destroy | 退出可能卡 1.5 s | 正式接入时把 destroy 移到后台线程 |
| 密钥泄露 | 账号风险 | `config/local.env` 隔离；轮换历史密钥 |
| 焦点宽限只在单一 X11 目标验证 | 多桌面/Wayland 的 FocusIn/Out 时序未知 | 保留 400 ms；多桌面矩阵复测 |
| 物理 DM30 热插拔未验收 | 虚拟 `module-pipe-source` 重载后第二次采集仍 1014，不能代表真实设备 | 用 DM30 真拔插，确认 1014 后下一次 F8 能正常开麦 |
| 旧文档误用 | 接口对不上 | `status` 头 + `archive/` 只读 |

## 8. 版本与发布

- `v5.0.0-alpha.1`：目录、文档、测试收口；不含 UI 代码。
- `1b8c3a5`：UI 骨架（Controller + Mock + QML + 契约测试），未打新 tag。
- `29c957a`：Fcitx5 target broker + addon + 真实 `commitString` 主路径；本机 X11/GTK 验证通过，未打新 tag。
- `d30711e`：Arming 8 s 看门狗 + 400 ms 焦点宽限；真实组合下 150 ms 失焦继续、700 ms 失焦取消，未打新 tag。
- `56732b4`：采集层 1.2 s 无帧 -> 1014；Controller 错误复位 cancel + F8 重试。真实注入已验证 1014 与重试 begin，物理 DM30 待验，未打新 tag。
- `1cd2c99`：HUD 动态 mask 输入穿透、UI 单实例锁、`failSession` 统一错误收口、交付防重入、胶囊取消入口；ticket TTL 330 s。契约测试 14 个通过；X11 mask/单实例已实测。
- 取消竞态收口：新增 `Cancelling` 瞬态、2 s 兜底、`m_restartPending` 与热键按住状态；commit 在途拒绝取消。UI 契约测试 17 个通过。
- `v5.0.0`：真实麦克风 + 真实云端 + 真实目标窗口验收通过，且 AT-SPI/libei/剪贴板降级明确后再打。

发布产物建议放 `dist/` 或 release 附件，不把 `.so`、`.a`、`target/` 提交进活跃树。ABI 不变时 SONAME 不变：ASR `libqwen_asr.so.4`；采集本轮新增 `route` 符号，SONAME 升为 `libqwen_capture.so.4`。
