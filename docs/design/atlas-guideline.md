---
status: design
version: 5.0.0-alpha.1
verified_commit: v5.0.0-alpha.1
scope: Architecture Atlas / docs/design
---

# Architecture Atlas 设计稿指导方针（5.0）

本文是 Atlas 进入视觉设计与前端实现前的基线。它不定义具体页面像素，而是定义**信息层级、表达语言、下钻规则、交互约束和验收口径**。任何 Atlas 页面、节点、边、检查器、导出格式，都必须服从本文。

Atlas 要回答三个问题：

1. 系统由哪些模块组成，它们通过什么契约相连？
2. 每个模块内部由什么组成，状态怎么变，数据怎么流？
3. 失败落到哪里，证据在哪，哪些地方还没实现？

Atlas 不是代码调用图，也不是把所有函数画出来的“大屏”。它是**契约图 + 可下钻的运行时视图 + 证据索引**。

## 1. 整体性约束

以下六条先于任何视觉设计，不能为了好看而破坏。

1. **一个图，多种投影。** 只有一份图数据；L0/L1/L2/L3 是同一份图的不同分辨率，不是四张各自维护的图。
2. **语义缩放，不是几何缩放。** 拉远时切换表示层级，不是把同一层的字缩到看不清；拉近时增加语义细节，不是单纯放大像素。
3. **统一语法，不强行统一词汇。** 外部契约名和内部实现名可以不同，但必须用同一套节点/边本体、同一套检查器、同一套视觉语法，并通过 `exposes` / `implements` 边显式映射。
4. **边是一等对象。** 箭头不能只是装饰；每条边都要能选中，并回答方向、类型、线程、payload、返回码、超时、失败路径和证据。
5. **ASR 的状态机是 ASR 页的主脊。** 线程、队列、协议、看门狗都是执行体；对外五态和合法转换才是公共契约。
6. **细节可以隐藏，风险不能隐藏。** 缩放出去可以隐藏内部组件，但不能隐藏未实现项、已知缺口和失败分支；风险必须上卷成徽章。

## 2. 语义缩放模型

### 2.1 四个层级

| 层级 | 看到什么 | 隐藏什么 | 回答什么问题 |
| --- | --- | --- | --- |
| **L0 系统层** | 模块、公共端口、跨模块契约、通道 | 内部组件、线程、状态细节 | 谁和谁相连，边界在哪 |
| **L1 模块层** | 模块边界、内部组件、线程、队列、状态机主脊 | 转换的 guard/action、源码 | 这个模块怎么运转 |
| **L2 聚焦层** | 选中的状态、转换、组件展开；复合子状态、失败路径 | 无关模块、无关边 | 这个状态为什么变，失败怎么走 |
| **L3 证据层** | 源码符号、测试、ADR、提交、错误码 | 布局与大部分连线 | 这条边凭什么存在 |

### 2.2 层级切换规则

- 层级是离散的，缩放是连续的。滚轮在 L0 内只做平移和有限缩放；跨过阈值后切换为 L1，不允许把 L0 的标签无限缩小。
- 任何层级正文不得小于 11 px。放不下就聚合、省略或交给检查器，不缩小字号。
- L0 节点最多两行标签：模块名 + 一句职责。端口只显示契约名，不显示内部线程。
- L1 显示组件名、线程名、队列名和状态名；转换只显示主干，细节留给 L2。
- L2 显示 `event [guard] / action`、快照字段、错误码、超时和失败分支。
- L3 显示源码路径、符号名、测试 ID、ADR 编号和 `verified_commit`。
- 双击下钻，`Esc` 上一层，面包屑常驻，深链接可直达任意层级。

### 2.3 聚合与风险上卷

- 折叠的模块显示计数徽章，例如 `7 components · 3 threads · 5 states · 2 gaps`。
- 折叠的契约边按 `contract_id` 聚合，显示调用数、最坏状态和错误码集合；不能把无关边混成一条。
- 子节点有 `gap`、`design` 或 `failed` 状态时，父节点必须显示警告徽章，不能因为拉远就看不见。
- 聚合只合并同一契约下的内部路径；不同契约不合并。
- 点击徽章直接下钻到对应子节点或失败路径。

### 2.4 焦点与上下文

- 下钻时，父模块保留幽灵边框，兄弟模块降到 20% 透明度而不是完全消失。
- 面包屑显示 `System / ASR / streaming / stop`。
- 小地图显示当前视口和所在层级。
- 提供“聚焦模式”开关：打开后无关模块淡出，但面包屑和小地图仍在。
- 返回上一层时保留原视口位置，避免用户重新找路。

## 3. 统一表达语言

### 3.1 统一的是语法

外部语言是契约：端口、符号、payload、返回码、快照字段。  
内部语言是实现：线程、队列、组件、函数。  
两者不能强行合并，否则图会撒谎。正确做法是：

```text
外部端口 contract.asr.feed_pcm
  └─ implements → 内部 asr.audio_ingest.enqueue
                   └─ calls → asr.uplink.push
                              └─ calls → asr.protocol.send
```

Atlas 在 L0 只显示外部端口；L1 展开内部路径；L2 显示队列/线程/状态；L3 显示源码和测试。**同一条契约边，随层级展开，不换 ID。**

### 3.2 节点本体

全图只允许以下节点类型，新增类型必须先改本文件：

| 类型 | 用途 | 典型例子 |
| --- | --- | --- |
| `module` | 有独立边界的模块 | ASR、Capture、UI Process、Fcitx5 Bridge |
| `component` | 模块内部职责单元 | CommandQueue、AudioIngest、SnapshotStore |
| `thread` | 执行线程 | `asr.t0`、`asr.t1`、`asr.w`、`capture.rt` |
| `queue` | 有界/无界缓冲 | UplinkQueue、RingBuffer |
| `state` | 公共或复合状态 | `asr.task.streaming`、`ui.session.recording` |
| `port` | 公共契约入口/出口 | `contract.asr.feed_pcm` |
| `external_service` | 外部依赖 | DashScope、PipeWire、Fcitx5 |
| `test` | 验证证据 | 状态机矩阵、真机探针 |
| `adr` | 决策记录 | ADR-0002、ADR-0004 |
| `source_symbol` | 源码符号 | `qwen_asr_dispatch` |

### 3.3 边本体

边必须带类型，不能是裸箭头。允许的边类型：

| 边类型 | 语义 |
| --- | --- |
| `contains` | 父节点包含子节点 |
| `exposes` | 模块暴露公共端口 |
| `implements` | 内部实现支撑外部契约 |
| `calls` | 同步调用 |
| `emits` | 发出事件/快照 |
| `consumes` | 消费数据 |
| `reads` / `writes` | 读写状态或缓冲 |
| `transitions` | 状态转换 |
| `guards` | 转换守卫 |
| `verified_by` | 测试/证据验证节点或边 |
| `documented_by` | ADR/文档解释节点或边 |
| `supersedes` | 版本替代关系 |

每条边的检查器必须回答：

- 方向：从哪到哪；
- 类型：控制 / 音频 / 快照 / 生命周期 / 错误 / 证据；
- 调用线程与被调线程；
- payload / schema；
- 同步或异步；
- 超时；
- 成功返回码与失败返回码；
- 不变量；
- 源码符号；
- 测试与 ADR。

### 3.4 检查器五段

节点和边共用同一套检查器骨架，字段按类型条件显示：

1. **Identity**：`id`、`level`、`kind`、`name`、`parent`、`status`。
2. **Contract**：公共符号、输入/输出 schema、返回码、快照字段。
3. **Runtime**：线程、队列、状态、定时器、同步/异步、超时。
4. **Failure**：失败模式、恢复动作、错误码、相关测试。
5. **Evidence**：源码路径、测试 ID、ADR、`verified_commit`。

顺序不允许按页面随意调整。用户从 ASR 切到 Capture，检查器应该像同一份表格换了内容，而不是换了一套语言。

### 3.5 视觉语法

| 语义 | 形状 | 颜色 | 线型 |
| --- | --- | --- | --- |
| 模块 | 12 px 圆角矩形 | 白底、`#E5E7EB` 边框 | 实线 |
| 组件 | 8 px 圆角矩形 | 白底、浅灰边框 | 实线 |
| 线程 | 竖向泳道/侧条 | `#646A73` 灰 | 虚线 |
| 队列 | 圆柱 | `#FF8800` 琥珀 | 实线 |
| 状态 | 胶囊 | `#4D6BFE` 品牌蓝 | 实线 |
| 端口 | 小方块 | `#4D6BFE` | 实线 |
| 外部服务 | 六边形 | 中性灰 | 实线 |
| 契约/控制边 | 箭头 | 品牌蓝 | 实线，同步 |
| 音频边 | 箭头 | `#34C724` 绿 | 实线 |
| 快照/事件边 | 箭头 | `#FF8800` 橙 | 虚线，异步 |
| 生命周期边 | 箭头 | `#7B61FF` 紫 | 点划线 |
| 错误边 | 箭头 + 警告符号 | `#F54A45` 红 | 实线或点线 |
| 证据边 | 箭头 | `#646A73` 灰 | 点线 |

颜色不能是唯一编码。形状、线型、标签和图标必须同时表达语义，保证色觉障碍用户也能读。

### 3.6 命名空间

禁止裸名跨模块复用。所有 ID 带命名空间：

- 状态：`asr.task.idle`、`asr.task.streaming`、`ui.session.recording`、`capture.stream.running`。
- 线程：`asr.t0`、`asr.t1`、`asr.w`、`ui.main`、`capture.rt`、`fcitx.main`。
- 契约：`contract.asr.feed_pcm`、`contract.capture.end`、`contract.ui.snapshot`。
- 队列：`asr.uplink.queue`、`capture.ring`、`ui.snapshot.store`。

显示层可以用中文短标签，但 `id` 必须稳定、可搜索、可深链接。

### 3.7 外部与内部的映射

- 公共契约只暴露模块边界上的端口，不把内部线程名当 API。
- 内部组件通过 `implements` 边挂到它支撑的外部端口。
- 同一个外部端口可以有多个内部实现路径；Atlas 要显示“主路径”和“旁路/降级路径”，不能只画一条理想路径。
- 错误码是全局词汇。`1014` 在 L0 是契约边上的徽章，在 L1 是 Capture 的失败边，在 L2 是 ASR `failed` 转换的 effect，在 L3 是测试 ID。**同一个码，逐层展开，不换说法。**

## 4. 模块页统一模板

每个模块页都回答同样的九个问题，顺序固定。骨架相同，重心不同。

1. **它对外承诺什么？** 公共端口、ABI 符号、输入/输出、返回码。
2. **它明确不做什么？** 非目标、边界外的职责。
3. **它内部由什么组成？** 组件、线程、队列、状态存储。
4. **它在哪些线程上跑？** 线程归属、同步点、禁止跨线程的操作。
5. **它的状态怎么变？** 公共状态机、复合子状态、单写者。
6. **它的数据怎么流？** 主流水线、旁路、降级路径。
7. **它怎么失败、怎么恢复？** 错误码、失败路径、自止损、重试。
8. **它怎么被观测和验证？** stats、快照、日志、测试矩阵。
9. **它的证据在哪？** 源码、测试、ADR、`verified_commit`。

模块页头部还必须显示：`status`、`version`、`owner`、公共 ABI、`verified_commit`。

## 5. ASR 页设计规范

### 5.1 第一屏布局

ASR 的 L1 第一屏按以下顺序组织：

- **左侧**：9 个 ABI 符号 + 公共命令面（`start / stop / cancel / lease / sync / config`）。
- **中间**：`TaskState` 主脊，占最大面积。
- **右侧**：转换检查器。
- **下方**：状态 × 事件矩阵。
- **再下方**：T0/T1/W、UplinkQueue、Inbound、SnapshotAggregator、ProtocolAdapter、Stats，作为执行体挂在状态上。

状态机不是 ASR 页的一个子面板，它是主脊。线程和队列围绕它展开，不是反过来。

### 5.2 TaskState 主脊

对外只暴露五态：

```text
idle ──start──▶ starting ──TaskStarted──▶ streaming
 ▲                  │                         │
 │                  │ stop/cancel             │ stop/cancel/wallclock/lease-hard
 │                  ▼                         ▼
 └──TaskFinished── finishing ◀────────────────┘
        │
        └──TaskFailed──▶ failed
```

Atlas 必须按 `docs/modules/asr.md` 的状态矩阵渲染，不允许另造一套。关键转换表：

| 当前态 | 事件 | 下一态 | 说明 |
| --- | --- | --- | --- |
| `idle` | `start` | `starting` | 只允许 idle 发 start；其他态返回 1003 |
| `starting` | `TaskStarted` | `streaming` | 云端任务已建立 |
| `starting` | `stop` / `cancel` | `finishing` | 未开始音频不承诺被识别 |
| `starting` | 鉴权/网络/任务失败/15 s 超时 | `failed` | 具体错误看 `last_error` |
| `streaming` | `stop` | `finishing` | 先 flush 残尾，再 finish-task |
| `streaming` | `cancel` | `finishing` | 丢弃未发送音频，尽快收尾 |
| `streaming` | 墙钟 300 s | `finishing` | `last_error.code=1013` |
| `streaming` | 租约硬到期 | `finishing` | `last_error.code=1012` |
| `streaming` | `TaskFailed` / `ConnectionLost` | `failed` | `1008` / `1007` |
| `finishing` | `TaskFinished` | `idle` | `ended_seq` 标记结束帧 |
| `finishing` | 1.5 s 宽限到期 | `idle` | 发 Reset 关链，不保证有 final |
| `finishing` | `TaskFailed` | `failed` | 服务端任务失败 |
| `failed` | `cancel` | `idle` | 清错；允许重新 start |
| `idle` | `stop` / `cancel` | `idle` | no-op，返回 0 |

### 5.3 复合子状态

不要把连接、队列、租约拉平成主状态。它们作为复合子状态，挂在 `starting / streaming / finishing` 内部：

- `ConnectionState`：`disconnected / connecting / ready / closed`。
- `QueueState`：`normal / high-water / full`。
- `LeaseState`：`ok / soft-warn / hard-expired`。

复合子状态是**内部可见**，不改变对外五态。L1 只显示折叠徽章；L2 展开显示。

### 5.4 单写者

- `TaskStateStore` 只有一个写者，放在 T1 事件循环。
- T0 命令、W 硬到期、网络错误、`TaskFinished` 都作为事件入队，不直接改状态。
- W 不直接改状态，只发 `HardLeaseExpired` 事件。
- 每次转换 `state_seq++`，快照原子读。
- `failed` 需要显式复位，不允许下一次 `start` 悄悄清掉 `last_error`。

Atlas 的线程视图必须标出“谁写状态”。不标写者的状态机图只是示意图，不是可实现契约。

### 5.5 转换检查器

每条转换边选中后显示：

- `from` / `to`；
- `event`；
- `guard`；
- `entry action` / `exit action`；
- 是否发快照、`state_seq` 是否递增；
- 是否 flush、是否关 WS、是否停租约；
- `last_error` 错误码；
- 超时；
- 对应测试 ID；
- 源码位置；
- 相关 ADR。

### 5.6 状态 × 事件矩阵

矩阵是 Atlas 的测试预言，不只是文档表格。每格至少包含：

| 字段 | 含义 |
| --- | --- |
| `from` | 当前状态 |
| `event` | 事件/命令 |
| `guard` | 守卫条件 |
| `to` | 期望下一状态 |
| `action` | 副作用 |
| `snapshot` | 期望快照字段变化 |
| `error` | 期望错误码 |
| `test` | 覆盖该格的测试 ID |

CI 必须检查：每个合法转换至少有一个测试；每个测试至少映射到一格；不存在没有测试的“孤儿转换”。

### 5.7 与 UI 状态不是一一对应

| ASR 状态 | UI 状态 | HUD |
| --- | --- | --- |
| `idle` | `Idle` | 隐藏 |
| `starting` | `Arming` | “正在连接…” |
| `streaming` | `Recording` | 红点、电平、partial |
| `finishing`（正常收尾） | `Finalizing` | “正在收尾…” |
| `finishing`（已发 cancel） | `Cancelling` | “正在取消…” |
| `failed` | `Error` | 错误文案 + 主动作 |

UI 另有 `Disabled`、`Cancelling`，以及本地 capture 错误 2001/2002/1014，这些不是 ASR 五态。`Cancelling` 表示 UI 已发 `cancel()`、尚未收到 ASR `idle`，用于阻止 `cancel → 立刻 begin` 的 1003 竞态。Atlas 用“映射边”连接两套状态，不合并。

## 6. 其他模块页

所有模块共用第 4 节的九问模板。各自的第一屏重心：

| 模块 | L1 第一屏重心 | 核心状态/结构 | 主要证据 |
| --- | --- | --- | --- |
| **Fcitx5 Bridge** | 按键/焦点事件到 UI 命令的薄桥接 | 事件映射，无音频 | 桥接测试、输入法集成测试 |
| **UI Process** | Controller + HUD + Workbench | `ui.session` 六态 | UI 验收、HUD 状态矩阵 |
| **Capture** | 生命周期 + 数据面 | `stream_state`：running/paused/idle | Rust 测试、真机探针、`dropped_bytes/xruns` |
| **ASR** | TaskState 主脊 | 对外五态 + 三个复合子状态 | 状态矩阵、ABI 4 测试、模拟矩阵 |
| **Config / Secrets** | 配置加载、校验、轮换 | 配置生命周期、密钥状态 | 配置测试、启动诊断 |
| **Observability** | stats / 日志 / 快照 | 指标字典，无任务状态 | 指标定义、探针输出 |
| **Test Harness** | 覆盖矩阵与探针 | 测试状态、覆盖缺口 | 测试 ID、结果 |
| **Build / Release** | tag / branch / artifact | 构建与发布状态 | git 记录、构建日志 |
| **Docs / Contract Registry** | 文档索引与 ADR | 文档状态、契约版本 | `docs/README.md`、ADR |

Capture 页必须显式标注“无 `arm` 接口”的已知缺口：不能承诺按键前常开采集；pre-roll 只能靠 `begin` 时 ring 已有历史。UI 页必须显式标注本地错误与 ASR 错误的边界。

## 7. 跨模块契约与边

### 7.1 关键契约边

| From → To | 类型 | payload | 主要失败 |
| --- | --- | --- | --- |
| Fcitx5 Bridge → UI | 控制/事件 | 按键、焦点、取消 | 桥接断开，UI 进 `Disabled` |
| UI → Capture | 生命周期 | `begin(task)` / `end()` / `set_active` | 2001/2002/1014 |
| Capture → ASR | 音频 | 偶数字节 PCM | 1003/1004/1001 |
| UI → ASR | 控制 | `dispatch` JSON、`lease` | 1003/1004/1006 |
| ASR → UI | 快照 | 完整 JSON | 旧 `seq` 丢弃、`truncated` |
| Config → UI/ASR | 配置/密钥 | key、endpoint、参数 | 1006/1002 |
| ASR/Capture → Observability | 观测 | stats JSON、日志 | 指标缺失 |
| Test Harness → 所有模块 | 证据 | 测试 ID、结果 | 覆盖缺口 |

### 7.2 边的展开

以 `UI → ASR` 为例：

```text
L0：UI ──dispatch(start/stop)──▶ ASR
L1：UI.controller → ASR.command_queue → ASR.task_state
L2：idle ──start──▶ starting
```

同一条契约边在 L0 是箭头，L1 展开为内部路径，L2 落到状态转换。不是三张图，是同一张图的三种分辨率。

### 7.3 边不能丢的东西

- 方向与调用线程；
- payload / schema；
- 同步/异步；
- 超时；
- 成功/失败返回码；
- 不变量；
- 失败路径；
- 源码符号；
- 测试/ADR。

缺任何一项，边就只能算“示意连线”，不能进 L0 主图。

## 8. 交互与导航

- **下钻**：双击节点/边进入下一层；`Esc` 返回上一层；面包屑常驻。
- **深链接**：`#/module/asr/state/streaming`、`#/edge/contract.asr.feed_pcm`，可复制、可分享。
- **搜索**：按符号、错误码、状态名、模块名搜索；结果按层级分组，选中后自动切到对应层级并居中。
- **过滤**：按通道（控制/音频/快照/生命周期/错误/证据）、状态徽章、模块、线程过滤；过滤条件跨层级保持。
- **检查器**：悬停显示一行摘要；单击选中并在右侧打开五段检查器；双击下钻。
- **图层**：控制层、音频层、快照层、生命周期层、错误层、证据层，可单独开关。
- **图例**：常驻可折叠；颜色、形状、线型同时表达语义。
- **键盘**：支持 Tab 遍历节点、Enter 选中、Esc 返回；不依赖鼠标悬停才能读关键信息。
- **小地图**：显示当前视口、层级和未展开的 `gap` 徽章。
- **导出**：L0/L1 可导出 SVG/PDF；同时导出 Mermaid/Graphviz 源，供 AI 和 PR diff 使用。

搜索 `1014` 时，必须同时高亮：

1. Capture 的失败边；
2. ASR `streaming → failed` 的转换；
3. UI 的 `Error` 展示与“重按”动作。

不是只搜当前画布。

## 9. 数据与构建约束

- **唯一数据源**：`atlas.yaml`。页面不直接维护节点坐标和文案；坐标由布局引擎生成，文案从 YAML 读。
- **构建产物**：`atlas.yaml → atlas.json → 页面`。页面只读 JSON，不读 YAML。
- **布局**：React Flow + ELK.js；DOM/SVG 无限画布，不用位图 `<canvas>`。
- **导出**：同一份数据导出 Mermaid / Graphviz，给 AI 阅读和 PR diff；导出物不是第二套手工图。
- **稳定 ID**：节点、边、契约、状态、线程都有稳定 ID；ID 一旦发布，不随文案改变。
- **Schema 版本**：`atlas.yaml` 带 `schema_version`；破坏性字段变更必须升版本并写迁移说明。
- **CI 校验**：
  - 每条边有 `kind`、方向、调用线程、payload、返回码；
  - 每个公共符号至少有一条契约边；
  - 每个状态转换有 `event/guard/action` 和至少一个测试；
  - 没有孤儿节点、没有无父节点的内部组件；
  - 边引用的源码符号存在；
  - 节点/边的 `status` 合法；
  - `verified_commit` 可解析。
- **禁止手改 SVG/PNG 作为源**。图必须从数据生成；手改会在下一次构建被覆盖，也会制造漂移。

## 10. 状态、证据与治理

### 10.1 状态徽章

| 徽章 | 含义 |
| --- | --- |
| `design` | 已设计，未实现 |
| `implemented` | 已实现，未验收 |
| `verified` | 有测试/实测证据 |
| `deprecated` | 已废弃，保留追溯 |
| `archived` | 已归档，不参与当前图 |
| `gap` | 已知缺口，未实现或不承诺 |

父节点状态取子节点最坏值：任一子节点 `gap`，父节点至少显示 `gap` 警告；任一子节点 `design`，父节点不能标 `verified`。

### 10.2 证据

每个节点和边都必须能挂：

- `source`：源码路径 + 符号；
- `tests`：测试 ID / 套件；
- `adr`：相关决策；
- `verified_commit`：验证时的提交；
- `notes`：已知限制。

没有证据的节点只能标 `design`，不能标 `verified`。Atlas 不是宣传图，不能把“设计过”画成“已验证”。

### 10.3 文档与图不漂移

- 模块文档是语义权威；Atlas 是导航与契约视图。两者冲突时，以模块文档为准，并修 Atlas 数据。
- 每次模块契约变更，必须同时更新：模块文档、`atlas.yaml`、相关测试；CI 检查公共符号和错误码是否对得上。
- `docs/README.md` 是文档索引入口；Atlas 页面从同一份索引读取模块状态。

## 11. 第一版范围与验收

### 11.1 V1 范围

- L0 系统图：全部模块与公共契约边。
- L1：ASR、Capture、UI Process 三个模块。
- L2：ASR `TaskState` 主脊 + 转换检查器 + 状态 × 事件矩阵。
- L3：ASR 的源码/测试/ADR 证据。
- 交互：语义缩放、面包屑、深链接、搜索、图层过滤、图例、小地图。
- 数据：`atlas.yaml` + `atlas.json` + 构建脚本 + CI schema 校验。

V1 不做：场景播放器、版本 diff、所有模块的 L3、导出 PDF 的精细排版。这些放 V2/V3。

### 11.2 验收清单

1. L0 能在不展开内部的情况下回答“谁和谁相连、边界在哪”。
2. L1 的 ASR 页第一眼能看到 `TaskState` 五态和主干转换，而不是先看到线程和队列。
3. 点开任一条 ASR 转换，检查器能显示 `event/guard/action`、快照变化、错误码、测试和源码。
4. 搜索 `1014` 能同时定位 Capture 失败边、ASR `failed` 转换、UI 错误展示。
5. 缩放出去后，未实现项和已知缺口仍以徽章可见，不能消失。
6. 任意层级正文不小于 11 px；放不下时聚合，不缩小。
7. 同一条契约边在 L0/L1/L2 使用同一个 `contract_id`，下钻不换图。
8. CI schema 校验通过；没有孤儿节点、没有无证据的 `verified` 节点。
9. 深链接能直达指定状态/转换/边，刷新后仍可复现。
10. 色觉障碍模式下，形状/线型/标签仍能区分通道和状态。

## 12. 禁止模式

以下做法直接判定为设计不合格：

1. **一张平铺所有模块和内部组件的超级大图。**
2. **几何缩放同一层，把字缩到 6–8 px。**
3. **每个层级维护一套独立图，靠手工同步。**
4. **把代码调用图当 Atlas 主图，画成毛线团。**
5. **把外部契约名强行套到内部实现，制造“统一”的假象。**
6. **只用颜色区分通道，没有形状/线型/标签冗余。**
7. **拉远后隐藏失败分支和 `gap`，只留漂亮模块框。**
8. **箭头没有方向、类型、线程或返回码。**
9. **用 PNG/SVG 手绘图当唯一数据源。**
10. **不同模块共用裸名 `idle`、`main thread`、`queue`，造成歧义。**

## 13. 设计阶段待确认

以下不阻塞本文作为设计基线，但进入视觉设计前应拍板：

1. **双语策略**：建议中文显示名 + 英文稳定 ID；不把英文 ID 直接当主标签。
2. **L2 默认展开**：建议 composite substates 默认折叠，点击 `streaming` 后展开；不默认铺满。
3. **V1 是否带场景播放器**：建议不带，先保证静态下钻和检查器正确。
4. **聚合徽章阈值**：建议超过 7 个子节点或 3 条同类边时折叠为徽章，阈值可在设计阶段调。
5. **状态矩阵生成方式**：建议从 `atlas.yaml` 生成，不手写表格，避免与 ASR 文档漂移。

## 13.1 V1 技术实现偏离

V1 实际交付采用**单文件原生 HTML + SVG**，不把 React Flow / ELK.js 作为运行依赖。原因是 V1 要能双击打开、无构建依赖、直接发布为单页 HTML；49 节点 / 60 边的规模用确定性网格布局已经够用。React Flow + ELK.js 保留为后续独立应用化选型：当出现自动布局、拖拽编辑、版本 diff 或图规模显著增长时，再以 `atlas.json` 为契约源接入。该偏离不改变第 1、3、12 节的原则。

## 14. 变更与评审

- 本文是设计基线，不是最终页面规格。视觉设计可以在不违反第 1、3、12 节的前提下细化布局。
- 任何新增节点/边类型、改变层级定义、改变检查器五段顺序，必须先改本文并评审。
- 评审时按第 11.2 节逐条验收；不接受“看起来很清楚”作为通过理由。
- 文档更新后重新生成 HTML，不手改 HTML；`verified_commit` 随仓库提交更新。
