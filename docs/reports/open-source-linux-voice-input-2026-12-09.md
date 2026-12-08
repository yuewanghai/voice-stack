---
status: current
date: 2026-12-09
scope: 开源 Linux 语音输入架构对比
version: 1.0
---

# 开源 Linux 语音输入架构对比

**对比对象**：Voice Stack 5.0（本地仓库 `vs300`）与 6 个可审计的开源 Linux 语音输入项目。

**方法**：直接浅克隆仓库、读 README、构建文件、核心源码目录与架构文档，不以厂商宣传页为唯一依据。源码核对到 2026-12-09 的 HEAD。

## 0. 结论先行

1. **Voice Stack 不是整体领先，而是在一个很窄的组合上领先**：云端流式 ASR + 三槽 WebSocket 热备 + Fcitx5 目标租约与敏感框阻断 + 原生 PipeWire 采集。这个组合在本次样本里没有完全等价的实现。
2. **流式本身不是护城河**。fcitx5-vinput 有本地/云端流式与 partial，VocoType 有 2-pass 实时预览，OpenTypeless 的部分 provider 也走流式。把“我流式、别人非流式”当作整体优势，源码上站不住。
3. **最接近的架构对手是 fcitx5-vinput**：同样是“Fcitx5 薄 addon + 常驻 daemon + 独立 GUI/CLI”，且有本地 sherpa-onnx、云端 provider、VAD、命令模式、LLM 后处理、lane 并发和广泛发行版打包。
4. **最接近的产品对手是 VocoType**：本地 FunASR 最终识别、可选 2-pass 预览、Fcitx5/IBus/macOS 三前端、语音编辑、热词/ITN、图形设置中心，产品完整度明显高于当前的 Voice Stack alpha。
5. **Voice Stack 最大的短板不是延迟，而是离线/隐私与生态**：唯一云端模型、没有本地回退、没有 IBus/Wayland 完整验证、没有多发行版包、没有 LLM 后处理/命令模式/词典，当前仍是 alpha。
6. **如果今天让普通 Linux 用户二选一**，fcitx5-vinput 或 VocoType 更可能胜出；Voice Stack 更适合作为“云端流式 + 高安全文本交付”的专项方案继续打磨，而不是现在宣布全面超越。

## 1. 样本与证据等级

| 项目 | 许可证 | 源码 HEAD | 证据等级 | 备注 |
|---|---|---|---|---|
| Voice Stack 5.0 | 本地工程 | `1a4914a` | A（本地源码/文档/实测） | alpha，Linux/Fcitx5 |
| fcitx5-vinput | GPL-3.0 | `a23b2f4`，2026-12-07 | A（源码/README） | 最接近的架构对手 |
| VocoType-linux | GPL-3.0 | `0561580`，2026-12-07 | A（源码/架构文档） | 最接近的产品对手 |
| dictee | GPL-3.0 | `14abcb3`，2026-11-25 | A（源码/架构文档） | 本地批式代表 |
| Speech Note (`dsnote`) | MPL-2.0 | `3455361`，2026-12-06 | A（源码/README） | 桌面应用，不是 IME |
| OpenTypeless | MIT | `c6f3212`，2026-12-08 | A（源码/README） | 跨平台语音层 |
| nerd-dictation | GPL-3.0 | `41f3727`，2025-10-10 | A（源码/readme） | 极简单文件参考 |

**未纳入**：NexTalk 只找到官网/Product Hunt 页面，GitHub 仓库地址未能可靠捕获，无法做源码核验；“Typeless”本身没有可审计的开源仓库，本轮用 OpenTypeless 作为开源近似样本。两者都不参与结论排序。

**证据等级**：A = 直接读源码/架构文档；B = 官方页面口径；C = 第三方文章。本文除 Voice Stack 实测外，不把 B/C 口径当成硬结论。

## 2. 三种架构族

```mermaid
flowchart TB
  subgraph IME["IME 原生族：addon/module + 常驻核心"]
    VS["Voice Stack<br/>Qt/QML UI + Rust ASR + Fcitx5 addon<br/>Unix socket broker"]
    FI["fcitx5-vinput<br/>Fcitx5 addon + daemon + GUI/CLI<br/>D-Bus"]
    VO["VocoType<br/>C++ core + FunASR workers<br/>Fcitx5 module / IBus engine"]
  end

  subgraph APP["桌面应用族：应用外壳 + 键盘/剪贴板注入"]
    OT["OpenTypeless<br/>Tauri + Rust + React<br/>keyboard / clipboard"]
    SN["Speech Note<br/>Qt/C++ 桌面应用<br/>D-Bus + xdo/ydo"]
  end

  subgraph SCRIPT["脚本/工具族：外部命令 + 注入工具"]
    DI["dictee<br/>shell 编排 + Rust ASR daemon<br/>dotool"]
    ND["nerd-dictation<br/>单文件 Python + Vosk<br/>xdotool / ydotool"]
  end

  IME -->|"原生 commitString"| TARGET["目标输入框"]
  APP -->|"模拟键盘 / 粘贴"| TARGET
  SCRIPT -->|"模拟键盘"| TARGET
```

这三族的分界线不是“用不用 AI”，而是**文本交付是否经过输入法框架**：

- IME 原生族拿到 `InputContext`，可以直接 `commitString`，焦点、预编辑、撤销行为最接近系统输入法。
- 桌面应用族靠模拟键盘或剪贴板，跨平台容易，但在 Wayland、焦点切换、密码框、终端等场景更脆弱。
- 脚本族最轻，适合个人工作流，不适合作为产品底座。

## 3. 逐项架构拆解

### 3.1 Voice Stack 5.0

**进程与数据流**：

```mermaid
flowchart LR
  K["F8 / Fcitx5 InputContext"] --> A["Fcitx5 addon<br/>target broker"]
  A -->|"Unix socket<br/>ticket / commit / cancel"| U["Qt UI 进程<br/>SessionCore"]
  U -->|"begin / end / lease"| C["PipeWire capture<br/>pre-roll 256 ms"]
  C -->|"feed_pcm 20 ms"| R["Rust ASR core<br/>3 slots / WebSocket"]
  R -->|"snapshot_cb"| U
  U -->|"commitString"| A
  R -->|"wss"| Q["DashScope<br/>Qwen-Audio-3.1-ASR-Flash-Message"]
```

**关键事实**：

- ASR 是 C ABI 动态库，UI/采集/ASR 三层解耦；一个句柄同一时刻一个 task、一个 writer。
- 三槽 A/B/C，每槽独立 WebSocket，空闲槽 `prewarm`，`canStartOverlap()` 只认真实 `prewarm_ready`。
- 采集是原生 PipeWire，pre-roll 256 ms、20 ms 帧、空闲保留 1 秒、锁屏停采。
- 文本交付是“会话开始绑定 TargetTicket，结束只向该目标提交”；敏感框阻断，失败不自动改投新焦点；有 AT-SPI/合成器/剪贴板的分级策略。
- 唯一模型是云端 Qwen Audio 3.1；没有本地模型回退，没有 IBus，Wayland 未完成产品级验收。

**优势**：进程边界清楚、目标安全策略强、热备链路罕见、原生 PipeWire、Qt 设置/托盘/密钥环完整。

**短板**：云依赖、单模型、功能面窄、发行版覆盖弱、alpha 成熟度。

### 3.2 fcitx5-vinput

**架构**：Fcitx5 addon + 常驻 `vinput-daemon` + `vinput` CLI + `vinput-gui`，addon 与 daemon 通过 D-Bus 通信；daemon 内部是 `LaneSupervisor` 管理多个 `SessionLane`，每个 lane 是单线程 actor，负责采集、识别、后处理、注入。

```mermaid
flowchart LR
  IC["Fcitx5 InputContext"] --> AD["vinput addon"]
  AD -->|D-Bus| D["vinput-daemon"]
  D --> LS["LaneSupervisor"]
  LS --> L1["IME lane"]
  LS --> L2["headless client lanes"]
  LS --> L3["TranscribeStream lanes"]
  L1 --> ASR["ASR backend<br/>sherpa local / command cloud"]
  ASR --> PP["LLM / scene postprocess"]
  PP --> AD
  AD -->|commitString| IC
```

**源码核对到的能力**：

- 本地 `sherpa-onnx` 流式/离线模型，云端 provider（豆包、阿里百炼、ElevenLabs、OpenAI-compatible 等），运行时切换。
- `RecognitionContract` 明确 `supports_streaming` / `supports_partial_results`；本地流式和命令流式后端都能发 partial。
- VAD 分段、音频 ring、输出 ducking、hotwords、命令模式、LLM scenes、GUI/CLI。
- 打包覆盖 Arch/Fedora/Ubuntu/Debian/Nix/Flatpak，README 给出完整安装矩阵。
- 采集走 libpulse（PipeWire 通过 `pipewire-pulse` 兼容），不是原生 PipeWire。

**判断**：这是本次样本里**综合最强**的 IME 架构。它把“本地/云端、流式/批式、IME/ headless/文件流”统一进一个 lane 模型，功能与发行版成熟度都高。代价是 D-Bus + daemon + addon 的复杂度，以及没有像 Voice Stack 那样的 target ticket/敏感框强约束（源码中未看到同等级的目标绑定与敏感框阻断）。

### 3.3 VocoType-linux

**架构**：共享 C++ Core + 两个 FunASR worker 子进程（streaming / offline），通过 Unix socket JSON 协议对接 Fcitx5 module、IBus engine 和 macOS InputMethodKit。

```mermaid
flowchart LR
  F["Fcitx5 module"] --> CORE["vocotype-core<br/>C++ Core"]
  I["IBus engine"] --> CORE
  M["macOS InputMethodKit"] --> CORE
  CORE -->|JSON socket| SW["streaming worker<br/>2-pass preview"]
  CORE -->|JSON socket| OW["offline worker<br/>final Paraformer"]
  OW --> N["ITN / 热词 / 术语保护"]
  N --> CORE
  CORE --> F
  CORE --> I
```

**源码核对到的能力**：

- 最终识别是本地 FunASR Contextual Paraformer，CPU-only；可选 2-pass 在线预览，但**预览只用于展示，最终文字仍由完整录音 + 热词 + 标点 + ITN 决定**。
- 按下快捷键时并行准备最终 ASR、标点模型和热词图，减少松键后的冷启动等待。
- Fcitx5 是全局 native module，不需要把语音输入加入输入法列表；IBus 是独立 engine；macOS 用 Palette Input Method。
- 语音编辑、AI 润色、热词/术语、ITN、图形设置中心、安装/修复/Doctor、Debian/RPM/Arch/Nix/macOS 包。
- 源码中未看到与 Voice Stack 同等级的敏感框阻断；文本最终走 `commitString`。

**判断**：这是**产品完整度最高**的对手。它不追求云端流式，而是“本地最终识别 + 可选预览”，在隐私、离线、中文热词和输入法适配上更强。缺点是本地模型体积/内存、最终识别仍有松键后延迟，且没有云端流式的边说边出字体验。

### 3.4 dictee

**架构**：shell 主脚本编排 + Rust `transcribe-daemon`（Parakeet/Canary/Nemotron 等 ONNX）+ 可选 Python faster-whisper/Vosk + 多个 systemd user service + Unix socket + `dotool` 注入。

```mermaid
flowchart LR
  PTT["F9 / evdev"] --> SH["dictee shell"]
  SH --> PW["pw-record / parecord"]
  SH --> CL["transcribe-client"]
  CL -->|Unix socket| DM["transcribe-daemon<br/>Rust ONNX"]
  DM --> TXT["raw text"]
  TXT --> PP["postprocess<br/>regex / dictionary / LLM"]
  PP --> DOT["dotool"]
```

**源码核对到的能力**：

- 4 个 ASR 后端：Parakeet-TDT、Canary、faster-whisper、Vosk；默认 Parakeet，本地离线。
- 12 步后处理、词典、语音命令、数字/日期、续接、Ollama 纠错、翻译、说话人分离、文件转写。
- 7 个 systemd user service；状态通过 `/dev/shm/.dictee_state`、socket、临时文件协调；`dotool` 模拟键盘。
- 没有真正的流式文本；录音结束后整段送 ASR，实时音频带只用于 UI 电平。

**判断**：功能很全、发行版包多、隐私强，但架构是“shell 编排 + 多进程 + 临时文件状态”，工程一致性和可维护性弱于前三个。它是“本地批式功能王”，不是“低延迟流式 IME”。

### 3.5 OpenTypeless

**架构**：Tauri 桌面壳 + Rust 后端 + React/TypeScript 前端；`cpal` 采集；STT provider 多路；LLM polish；键盘模拟/剪贴板输出。

```mermaid
flowchart LR
  MIC["cpal 麦克风"] --> CAP["audio capture"]
  CAP --> STT["STT provider<br/>Deepgram / AssemblyAI / Whisper-compatible / Cloud"]
  STT --> RAW["raw transcript"]
  RAW --> LLM["LLM polish<br/>OpenAI-compatible"]
  LLM --> OUT["keyboard simulation / clipboard"]
```

**源码核对到的能力**：

- Tauri/Rust/React，MIT；Linux/Windows/macOS 构建；AppImage/deb/rpm。
- STT provider 包括 Deepgram、AssemblyAI、Whisper-compatible、Cloud、豆包、阿里 Qwen3 ASR 等；LLM 后处理可配置。
- 部分 provider 走 WebSocket 流式（如 Deepgram），pipeline 有 `stt:partial` 和 streaming insert；但**不是所有 provider 都流式**，且流式插入与最终 LLM polish 之间要做前缀对账/恢复。
- 输出是键盘模拟或剪贴板，不是 Fcitx5/IBus 原生 commit。
- 产品功能强：app-aware polish、翻译、Ask Anything、词典、历史、设置、自动更新。

**判断**：它是“跨平台 AI 语音层”，不是 Linux 输入法。功能与 provider 灵活性领先，Linux 焦点/权限/原生集成弱于 IME 族。它证明了“流式 + LLM polish + 流式插入”可以共存，但工程复杂度高。

### 3.6 Speech Note

**架构**：Qt/C++ 桌面应用 + D-Bus 服务；本地 STT/TTS/翻译引擎；`start-listening-active-window` 入口 + `fake_keyboard`（xdo/ydo）把文本送进当前窗口。

**判断**：多引擎、离线、Flatpak 成熟，但本质是笔记/朗读应用，不是系统输入法。它的“active window”注入是应用级便利，不是 IME 级集成。适合作为本地模型与桌面 UI 的参考，不适合作为 Voice Stack 的直接竞品。

### 3.7 nerd-dictation

**架构**：单文件 Python + Vosk + `parec`/`sox`/`pw-cat` + `xdotool`/`ydotool`/`dotool`/`wtype`；前台进程，`begin`/`end` 命令控制。

**判断**：极简、可 hack、离线，但不是产品。它支持可选的 progressive typing（边说边改），不过默认是结束后一次性输入；没有后台 daemon、没有 IME 集成。它适合作为“最小可用参考”，不适合作为架构对标。

## 4. 横向对比

### 4.1 能力矩阵

| 维度 | Voice Stack | fcitx5-vinput | VocoType | dictee | OpenTypeless | Speech Note | nerd-dictation |
|---|---|---|---|---|---|---|---|
| 原生 IME | Fcitx5 addon | Fcitx5 addon | Fcitx5 module + IBus | 无（dotool） | 无（键盘/剪贴板） | 无（桌面应用） | 无（xdotool） |
| 流式 partial | 云端流式 | 本地+云端流式 | 2-pass 预览（非最终） | 无 | 部分 provider | 有 listening partial | 可选 progressive |
| 离线可用 | 否 | 是 | 是 | 是 | 部分 | 是 | 是 |
| 云 ASR | 唯一 Qwen | 多 provider | 可选 OpenAI-compatible 润色 | 可选 Remote API | 多 provider | Remote API 可选 | 无 |
| 本地 ASR | 无 | sherpa-onnx | FunASR Paraformer | Parakeet/Canary/Whisper/Vosk | Whisper-compatible 端点 | 多引擎 | Vosk |
| 音频采集 | 原生 PipeWire | libpulse | PortAudio | pw-record/parecord | cpal | Qt/系统音频 | parec/sox/pw-cat |
| 并发模型 | 3 槽预热池 | lane supervisor | core + worker 租约 | systemd 多服务 | 单 pipeline 状态机 | 应用内 | 单进程 |
| 文本交付安全 | target ticket + 敏感框阻断 | 当前 InputContext | 当前 InputContext | dotool | 键盘/剪贴板 | fake keyboard | xdotool |
| LLM 后处理 | 无 | 有 scenes | 有润色/语音编辑 | 有 Ollama 纠错 | 有 app-aware polish | 无 | 无 |
| 词典/热词 | 无 | 有 hotwords | 有热词/术语/ITN | 有词典/规则 | 有词典/纠正 | 模型级 | 有配置脚本 |
| 发行版覆盖 | alpha，单安装脚本 | Arch/Fedora/Ubuntu/Debian/Nix/Flatpak | Debian/RPM/Arch/Nix/macOS | deb/rpm/PKGBUILD | AppImage/deb/rpm | Flatpak/AUR/openSUSE | 源码/脚本 |
| 平台 | Linux/Fcitx5 | Linux/Fcitx5 | Linux/Fcitx5/IBus/macOS | Linux | Linux/Win/macOS | Linux/Sailfish | Linux |

### 4.2 延迟与“流式”的真实位置

Voice Stack 本机 5 条真人语料的 p256 基准：首字 P50 **238.6 ms**，范围 237.3–247.7 ms；按键→task-started 50.4–55.6 ms；音频送完→final P50 183.2 ms。这个数字的成立条件是**按键前 200 ms 已经有语音**，且 pre-roll 256 ms 已生效。真实“先按后说”的 press→first_partial 约 1 秒，日志无法拆分“开口等待”和链路损耗。

因此：

- **不能拿 238 ms 去和别人的“松键后 0.1 s”直接比**。比较口径不同：前者是“已有语音的首字”，后者常是“松键后的提交”。
- fcitx5-vinput 的本地流式、VocoType 的 2-pass 预览、OpenTypeless 的 provider 流式，都说明“流式”不是 Voice Stack 独有。
- Voice Stack 真正稀缺的是：**云端流式 + 三槽 WebSocket 预热 + 目标租约提交** 的组合；不是“流式”两个字。

### 4.3 成熟度与生态

| 维度 | 判断 |
|---|---|
| 安装/打包 | fcitx5-vinput、VocoType、dictee、OpenTypeless、Speech Note 都明显领先；Voice Stack 还是 alpha + 单安装脚本 |
| 发行版适配 | fcitx5-vinput 最广；VocoType 次之；Voice Stack 尚未形成矩阵 |
| 输入法框架 | Voice Stack/fcitx5-vinput 只做 Fcitx5；VocoType 同时做 IBus；这是 Voice Stack 的结构性缺口 |
| Wayland | fcitx5-vinput/VocoType/OpenTypeless/dictee 都有 Wayland 路径；Voice Stack 未完成产品级验收 |
| 崩溃恢复/诊断 | 对手有 doctor/日志/服务管理；Voice Stack 有 systemd 与日志，但产品级诊断还不完整 |
| 功能完整度 | VocoType/OpenTypeless/dictee 明显更全；Voice Stack 是“纯听写” |

## 5. Voice Stack 的真实优势与短板

### 5.1 优势（源码/实测支持）

1. **目标安全**：会话开始绑定 ticket，结束只向该目标提交；敏感框阻断；失败不自动改投。这个策略比“拿当前 InputContext 直接 commit”更严谨，是 Voice Stack 最值得保留的差异化。
2. **三槽热备**：每槽独立 WebSocket，空闲槽 prewarm；快速重按/连续两段时，第二段不必冷启动。本次样本里没有看到完全等价的实现。
3. **原生 PipeWire**：pre-roll、20 ms 帧、1 秒空闲 ring、锁屏停采都在采集层闭环；比 libpulse/PortAudio/外部 `pw-record` 更可控。
4. **进程边界**：UI 不碰 ASR/capture；addon 只做 target broker；C ABI 稳定。这个结构比 dictee 的 shell 编排、OpenTypeless 的 Tauri 单体更容易做长期维护。
5. **设置/密钥环**：Qt 设置页、托盘、开机自启、系统密钥环，已经具备产品化底座。

### 5.2 短板（必须承认）

1. **没有离线能力**：唯一云端模型，断网/隐私场景直接不可用；对手大多默认本地。
2. **没有本地回退**：网络抖动、云端限流、密钥失效时，没有降级路径。
3. **功能面窄**：没有 LLM 润色、命令模式、词典/热词、翻译、语音编辑、历史；对手已经把“听写”做成“写作/编辑工作流”。
4. **平台窄**：只有 Fcitx5；没有 IBus，没有 macOS/Windows，Wayland 未验收。
5. **发行版弱**：alpha、单安装脚本；对手有 deb/rpm/Arch/Flatpak/Nix 矩阵。
6. **基准不完整**：缺少“按键→目标应用上屏”的端到端墙钟、弱网、长稳、内存/CPU、崩溃恢复数据。

## 6. 对之前判断的修正

源码核对后，有三点需要修正此前偏乐观或偏简单的说法：

1. **“OpenTypeless 是批式”不准确**。它有 Deepgram WebSocket 流式、`stt:partial` 和 streaming insert；只是 provider 相关，不是所有路径都流式。
2. **“fcitx5-vinput 只是本地小插件”不准确**。它是 addon + daemon + GUI/CLI，本地/云端、流式/批式、命令模式、LLM scenes 都有；综合完整度高于此前的搜索摘要印象。
3. **“流式是我们的独特优势”不成立**。fcitx5-vinput 有本地流式 partial，VocoType 有 2-pass 预览，OpenTypeless 有 provider 流式。Voice Stack 的独特优势应表述为“云端流式 + 三槽预热 + 目标租约”的组合，而不是“流式”本身。

这些修正不改变“Voice Stack 不能整体宣布领先”的结论，反而让结论更可靠。

## 7. 建议：按优先级改什么

### P0：不补这三项，无法参与“整体优劣”讨论

1. **本地 ASR 回退**
   - 目标：云端不可用时自动切本地；隐私模式可强制本地。
   - 建议：优先评估 sherpa-onnx 流式中文/英文模型或 FunASR Paraformer；保持现有 `snapshot` 契约，不破坏 C ABI。
   - 不要：把本地模型做成第二个设置页大模块；UI 仍保持“一个主模型卡片”，本地只作为回退/隐私开关。

2. **端到端延迟基准**
   - 指标：`keydown → first_partial → release → commitString`，目标应用真实上屏；至少 20 次，报 P50/P90。
   - 现状：238.6 ms 是“已有语音的首字”，不是完整 UX；没有 release→commit 的墙钟，无法和 VocoType/fcitx5-vinput 比。
   - 产出：固定语料 + 固定机器 + 固定网络 + 固定按键节奏，写进 `docs/reports/`。

3. **可安装的发行版包**
   - 先做 `.deb`，再做 RPM/Arch/Flatpak；CI 构建 + 干净卸载 + 依赖检查。
   - 目标：普通用户不需要理解 `systemctl --user`、socket 权限、addon 路径。

### P1：决定能否成为“日常输入法”

4. **IBus 与 Wayland**
   - 先 Fcitx5 Wayland 产品级验收，再评估 IBus engine；VocoType 已经证明双框架可行。
   - 不要直接复制 VocoType 的 C++ core；Voice Stack 的 UI/ASR 分层可以保留，只增加 IBus target adapter。

5. **诊断与恢复**
   - `voice-stack doctor`：检查 Fcitx5/addon/socket/密钥环/模型连通性/麦克风/锁屏信号。
   - 崩溃恢复：UI 崩溃、addon 崩溃、ASR 租约硬到期、密钥失效，都要有明确状态与用户动作。
   - 日志：默认不记录音频/文本；诊断模式显式开启。

6. **能力描述与 provider 抽象**
   - 内部增加 `AsrProvider` 能力描述（streaming / partial / offline / languages），类似 fcitx5-vinput 的 `BackendCapabilities`；UI 仍只展示一个主模型。
   - 这样本地回退、未来模型替换、灰度发布都不需要改 UI 契约。

### P2：功能竞争，不要一次全抄

7. **LLM 后处理/命令模式**
   - 这是 VocoType/fcitx5-vinput/OpenTypeless 的强项，但会引入云端第二次请求、隐私与延迟。
   - 建议做成可选、默认关闭、独立服务；不要在 ASR 主链路里同步做。
8. **词典/热词**
   - 中文人名、术语、公司名是刚需；可在 UI 加轻量词典，先做本地替换，不做自动学习。
9. **长录音/VAD**
   - 当前 pre-roll/tail 适合短句；长听写需要 VAD 分段与静音裁剪，但要防止切断首字。
10. **历史/翻译/语音编辑**
    - 这些是产品方向选择，不是架构必需；在没有本地模型和稳定打包前，不建议扩。

## 8. 不建议复制的东西

| 做法 | 为什么不建议 |
|---|---|
| dictee 的 shell 编排 + `/dev/shm` 状态文件 | 可维护性差、状态分散、竞态难查；Voice Stack 已有更好的进程边界 |
| OpenTypeless 的 Tauri 单体用于 Linux IME | Web 壳 + 键盘模拟不适合做原生输入法；它的价值在跨平台产品层 |
| nerd-dictation 的单文件/渐进输入 | 适合个人脚本，不适合产品；渐进删除/重打在某些应用会破坏输入状态 |
| Speech Note 的应用内听写 | 不是 IME；只能作为本地模型/多引擎参考 |
| 把“流式”当唯一卖点 | 对手也有流式/预览；用户最终感知是“松手后多快上屏、准不准、会不会错焦点” |

## 9. 最终判断

**架构层面**：Voice Stack 的分层、C ABI、target ticket、三槽预热是本次样本里最有工程辨识度的设计之一；fcitx5-vinput 是最接近的架构对手，且在本地/云端统一、并发 lane、功能与打包上更完整。

**产品层面**：Voice Stack 仍是 alpha；VocoType 在“本地中文输入法”上更完整，fcitx5-vinput 在“通用 Linux 语音输入”上更完整，OpenTypeless 在“跨平台 AI 语音层”上更完整。Voice Stack 目前是“云端流式专项选手”，不是“全能冠军”。

**下一步最有价值的一件事**：不是再加 UI 功能，而是补**本地回退 + 端到端延迟基准 + 可安装包**。这三件事决定它能不能从“工程样机”变成“可推荐给别人的输入法”。

## 10. 资料来源

- fcitx5-vinput：<https://github.com/xifan2333/fcitx5-vinput>；README、`src/daemon/runtime/lane_supervisor.h`、`src/daemon/asr/runtime/recognition_contract.h`、`src/addon/dbus/vinput_dbus.cpp`、`src/daemon/audio/audio_capture.h`。
- VocoType-linux：<https://github.com/LeonardNJU/VocoType-linux>；README、`docs/architecture/core-runtime.md`、`docs/architecture/funasr-workers.md`、`src/integrations/fcitx5/module/vocotype_module.cpp`。
- dictee：<https://github.com/rcspam/dictee>；README、`docs/architecture-systeme.md`、`docs/architecture-pile.md`、`Cargo.toml`。
- Speech Note：<https://github.com/mkiol/dsnote>；README、`dbus/dsnote.xml.in`、`src/fake_keyboard.cpp`。
- OpenTypeless：<https://github.com/tover0314-w/opentypeless>；README、`src-tauri/src/pipeline.rs`、`src-tauri/src/stt/deepgram.rs`、`src-tauri/src/audio/capture.rs`。
- nerd-dictation：<https://github.com/ideasman42/nerd-dictation>；`readme.rst`、`nerd-dictation`。
- Voice Stack 本地文档：`docs/modules/asr.md`、`docs/modules/ui.md`、`docs/product/voice-stack-5.0.md`、`docs/contracts/capture.md`。

> 说明：除 Voice Stack 的 p256 基准外，本文没有做跨项目同机实测；竞品的延迟、内存、准确率数字均未作为结论依据。源码事实以 2026-12-09 的浅克隆 HEAD 为准。
