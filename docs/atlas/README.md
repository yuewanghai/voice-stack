# Architecture Atlas V1

`docs/atlas/index.html` 是 Voice Stack 5.0 的可交互架构图。它把系统层、模块层和 ASR TaskState 聚焦层放进同一份图数据，用语义缩放和检查器代替一张平铺的超级大图。

## 入口与数据

| 文件 | 作用 |
| --- | --- |
| `docs/atlas/atlas.yaml` | 唯一手写数据源。节点、边、布局、证据、状态都在这里。 |
| `tools/atlas/build_atlas.py` | 校验、布局、生成 `atlas.json` 和 `index.html`。 |
| `tools/atlas/template.html` | 单页交互模板；不含业务数据。 |
| `docs/atlas/atlas.json` | 机器可读图数据，供后续工具或 AI 读取。 |
| `docs/atlas/index.html` | 单文件页面，直接打开即可。 |

构建：

```bash
python3 tools/atlas/build_atlas.py
```

脚本会检查：

- `schema_version`、`verified_commit` 可解析。
- 节点/边 ID 唯一，`level`、`kind`、`status`、`filter` 合法。
- 非 L0 节点有 `parent`，边端点存在，边必填字段完整。
- transition 必须有 `event/guard/action/snapshot/tests`。
- 每个 L0 模块至少接一条边。
- 公共头文件里的 ABI 符号确实存在。
- 每条边引用的源码路径与符号确实存在。
- 每条边的两个端点必须出现在同一个视图里，否则绘制会丢失。
- 每个节点至少出现在一个视图里，避免孤儿节点。

## 层级与视图

| 层 | 视图 | 内容 |
| --- | --- | --- |
| L0 | `L0` | 10 个系统模块、公共契约和外部服务。 |
| L1 | `L1/asr` | ASR 的命令面、T0/T1/W、上行/入站、快照、队列、租约、已知缺口。 |
| L1 | `L1/capture` | PipeWire、DeviceSource/RT、Ring、Resampler、ActiveGate、FeedWorker、`feed_pcm` 端口、stats、缺口。 |
| L1 | `L1/ui` | Fcitx5 端口、Controller、Adapters、SnapshotStore、ComposingModel、HUD、Workbench、ErrorPresenter、缺口。 |
| L2 | `L2/asr` | `idle / starting / streaming / finishing / failed` 五态与 14 条转换。 |

V1 不展开 Config、Observability、Test Harness、Build/Release、Docs 的内部；它们只在 L0 出现。

## 页面能力

- **语义缩放**：页面用离散层级，不用一张图几何缩小。L0 看模块和契约，L1 看模块内部，L2 看 ASR 状态机。
- **下钻**：双击模块进入 `L1/<module>`；点击 Inspector 的“下钻”进入节点的 `drill` 目标；Esc 返回上一层。
- **边检查器**：选中箭头查看身份、契约、运行时、失败分支和证据五段。转换边额外显示 `event/guard/action/snapshot`。
- **状态 × 事件矩阵**：L2 的 Inspector 概览把 5 个 TaskState 和 8 类事件压成矩阵；点击格子直接定位转换边。并行转换（如 `stop` / `cancel`）在矩阵里是独立按钮，可精确选中。
- **边标签的显示规则**：L2 在 `k < 1.45` 时隐藏转换标签，放大后显示；L0/L1 在端点间隙小于 56 px 或标签会压到节点时自动隐藏，选中边时仍显示。
- **L2 的视觉主脊**：`idle → starting → streaming → finishing` 在同一行；`failed` 位于 `streaming` 上方；`starting → finishing`、`finishing → idle` 和 `1.5 s 宽限` 走下方 U 形通道，避免穿过主脊。
- **搜索**：跨层搜索节点名、边标签、错误码、源码符号和测试 ID；命中项在当前视图中高亮。
- **图层过滤**：控制、音频、快照、生命周期、错误、证据六类可单独开关。
- **深链接**：`#/L0`、`#/L1/asr`、`#/L2/asr/n/asr.state.streaming`、`#/L1/capture/e/capture.feed.port`。
- **小地图**：显示当前视口位置，点击可快速跳转。
- **风险上卷**：L0 模块卡会读取子节点中的 `gap`，缩放后也不会把已知缺口藏掉。

## 数据约定

节点：

```yaml
- id: asr.state
  level: L1
  kind: component        # module/component/thread/queue/state/port/external_service/test/adr/source_symbol
  module: asr
  parent: mod.asr
  name: TaskStateStore 主脊
  label: idle → starting → streaming → finishing → failed
  layout: {col: 2, row: 0, w: 200, h: 92}
  status: implemented    # design/implemented/verified/gap/external
  thread: asr.t1
  source: {path: src/asr/src/session/state.rs, symbol: TaskState}
  tests: [abi4:state_matrix]
  notes: 单写者；每次转换 state_seq++。
```

边：

```yaml
- id: e.asr.audio
  level: L1
  kind: audio            # control/audio/snapshot/lifecycle/error/evidence/transitions
  module: asr
  filter: audio          # 图层过滤
  from: asr.port.audio
  to: asr.ingest
  direction: forward
  sync: async
  caller: asr.t1
  callee: asr.t1
  payload: 128 ms PCM
  returns: 0 / 1003 / 1004 / 1001
  failure: 1004 退让重试；1001 立即关麦
  timeout: none
  label: feed_pcm
  status: verified
  source: {path: src/asr/src/session/audio.rs, symbol: feed}
  tests: [abi4:feed_contract]
```

转换边额外要求：

```yaml
event: stop
guard: 当前 state == streaming
action: begin_finish(); flush_audio(); send_finish_task()
snapshot: state_seq++ / level=finishing
```

## 设计取舍

V1 采用**单文件原生 HTML + SVG**，不引入 React Flow 或 ELK.js。原因是当前交付要求页面可双击打开、无构建依赖、可直接发布为单页 HTML；49 节点/60 边的规模用固定布局已经足够。`docs/design/atlas-guideline.md` 里写的 React Flow + ELK.js 是后续独立应用化的选型，不是 V1 的运行依赖。等图规模、拖拽编辑或自动布局成为真实需求时，再把 `atlas.json` 作为契约源接过去。

## 已知边界

- L3 证据目前是 Inspector 的 Evidence 段，不是独立画布层。
- 场景播放器、版本 diff、所有模块的 L3、精细 PDF 导出不在 V1。
- L2 只做 ASR；Capture/UI 的状态机留在各自 L1 的节点与说明里。
- L2 的 Inspector 矩阵固定 8 列，在 340 px 宽度下需要横向滚动；`stop/cancel` 后面的列不一定在首屏。
- L2 的并行转换边共享同一对端点，直接点线可能选中其中一条；要精确选择请用矩阵或搜索。
- 页面是只读视图，不提供拖拽改图或在线编辑。
- 布局是手写 `col/row` 的确定性网格，不是自动布局；新增节点需要同时检查视图内不重叠。
- 页面不修改 `atlas.yaml`；编辑入口仍是 YAML + 构建脚本。

## 验收

```bash
python3 tools/atlas/build_atlas.py
python3 tools/build_docs.py docs/design/atlas-guideline.md docs/design/atlas-guideline.html \
  "Architecture Atlas 设计稿指导方针" \
  "voice-stack 5.0 · 设计前基线 · 语义缩放、统一表达语言、模块页模板与 ASR 状态机页规范" \
  "Atlas" "语义缩放" "统一表达语言" "ASR 状态机" "5.0"
```

页面验收重点：

1. L0 能看到 10 个模块与 15 条契约边，无孤立模块。
2. 双击 ASR 进入 L1，能看到 `TaskStateStore`（主脊 · 五态），再下钻进入 L2。
3. L2 能选中 `streaming + stop → finishing`，检查器显示 event/guard/action/snapshot、错误码和测试；并行转换用矩阵按钮或搜索定位。
4. 搜索 `1012` 能找到租约相关边/节点；搜索 `feed_pcm` 能定位音频边。
5. 关闭“音频”图层后，音频边消失，节点保留。
6. 深链接刷新后仍落在同一节点/边。
