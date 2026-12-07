# voice-stack 4.0 交互网关（ask-gateway）技术方案 v0.6

> 定位：把“我需要你做一次决定”从一行终端提问，升级成一个按题定制的本地窗口。
> 状态：v0.6 —— 宿主与 MCP 已改为**纯 C++（无 Python 依赖）**，并完成“开机自启 + Skill 自动注入 + MCP 配置”三层挂载；窗口渲染仍为骨架级，树状向导/队列/撤销等页面能力待 M3。
> 日期 2026-12-06。语音部分按你的决定：**只做按键式录音，不做 VAD 端点检测。**

---

## 1. 目标与非目标

**目标**

1. 我能在任意一步叫住你，把问题、候选、实测数据摆在一屏，点一下或说一句就返回。
2. 界面形态由问题决定：单选卡、对比表、滑杆、多选、diff、树状向导，按需组合。
3. 回传结构永远只有一种形状，不因界面复杂而变脆。
4. 高危问句能设成“不能快速通过”。
5. 少打断：能合并就合并，能自动就自动，只在例外时问你。
6. 语音复用已跑通的 `qwen_capture + qwen_asr 4.0 + 云端`，不另造链路。

**非目标**

- 不做常驻助手面板、不替代聊天窗口；窗口只在需要你时出现。
- 不做远程公网访问；手机端只走飞书卡片与局域网页面。
- 不做 VAD 自动断句（本期明确排除）。
- 不引入联网渲染：页面资源全本地，禁 CDN。

---

## 2. 关键决定

**D1 页面即协议。** 界面自由排版，但交互元素必须带 `data-choice` / `data-role`，页面只回传固定 JSON。

**D2 进程分离。** `askd`（Qt 宿主）+ `askctl`（阻塞命令行）+ `/run/user/1000/askd.sock`（0600）。宿主崩溃不影响调用方。

**D3 录音不重写。** 按钮只拉起/停止 `talk_rec`，音频仍是 `qwen_capture → bind → qwen_asr 4.0 → 云端`。

**D4 提问分级。** 每个 ask 自带 `level`（L0–L3），并受每小时打断预算约束；不按级乱弹。

**D5 浅树。** 链式问题用浅树 + 逐步向导，深度 ≤3，叶子 ≤8；更深的决策拆成两次问。

<img src="diagrams/gateway-arch.svg" width="100%">

```mermaid
flowchart LR
  A[Agent] -->|askctl 阻塞 或 post| C[askctl]
  C -->|Unix socket| D[askd Qt]
  D -->|setHtml blocks| P[QWebEngineView]
  P -->|submit answer| D
  D -->|spawn| T[talk_rec]
  T --> CAP[qwen_capture]
  T --> ASR[qwen_asr 4.0]
  ASR --> CLOUD[(DashScope)]
  D -->|飞书卡片| M[手机]
  M -->|webhook| D
```

---

## 3. 协议

### 3.1 请求

```json
{
  "id": "ask-0007",
  "level": "L2",
  "headline": "上行帧长定哪个",
  "detail": "3.0.6 同机实测；帧长只影响发包节奏",
  "mode": "choice",
  "gate": "none",
  "evidence": {
    "summary": "首字延迟取 3 次中位数",
    "items": [{"kind":"table","title":"实测","columns":["帧长","首字","CPU"],"rows":[["128","359.6","0.011%"]]},
              {"kind":"log","title":"探针输出","text":"A 组 23 字逐字一致，首字 517 ms"}]
  },
  "blocks": [
    {"type":"choice_cards","items":[
      {"id":"128","label":"128 ms","consequence":"改配置 + 重跑 91 项回归，约 6 分钟","metrics":{"首字":"359.6 ms"},"recommended":true},
      {"id":"100","label":"100 ms","consequence":"请求数最多，抖动最小"}
    ]}
  ],
  "allow_custom": true,
  "allow_unsure": true,
  "history": {"last":{"choice":"128","at":"2026-11-28"}},
  "voice": {"enabled": true, "max_record_s": 20, "vad": false},
  "default": "128",
  "timeout_s": 90,
  "undo_window_s": 60,
  "mobile": {"feishu_card": true, "lan_page": false}
}
```

### 3.2 应答

```json
{"id":"ask-0007","choice":"128","picks":[],"custom":"","path":[],"leaf":"",
 "via":"click","unsure":false,"acked":[],"hold_ms":0,"dwell_ms":11400,
 "device":"desktop","ts":"2026-12-06T04:26:03"}
```

- `path` / `leaf`：树状 ask 才有；单题为空。
- `via`：`click` / `voice` / `text` / `auto` / `cancel` / `mobile`。
- `dwell_ms`：页面出现到提交的时长，用于度量提问质量。
- `unsure=true`：表示“我不确定”，此时 `choice` 为空，我据此补数据/做实验/拆题。

### 3.3 命令行

```
askctl "标题" --json ask.json --timeout 90        # 阻塞（默认）
askctl "标题" --json ask.json --post              # 投递即返回，答案进邮箱
askctl --mailbox list / take <id>                 # 取异步答案
askctl --batch pending.json                       # 一次投递多条，同屏作答
```

退出码：0 已答、2 取消、3 超时无默认、4 宿主异常。

---

## 4. 基元（blocks）

| type | 用途 | 关键字段 |
|---|---|---|
| `text` | 说明段落 | `md`（受限） |
| `choice_cards` | 2–4 张候选卡 | `label` `desc` `metrics` `consequence` `recommended` |
| `table` | 实测对比 | `columns` `rows` `highlight_col` |
| `diff` | 补丁审阅 | `file` `hunk` `lines[].kind/n/text` |
| `confirm_bar` | 是/否 | `yes_label` `no_label` `danger` |
| `multi_list` | 多选清单 | `items[].id label desc default_on` |
| `slider` | 数值选择 | `min` `max` `step` `unit` `derived` |
| `textarea` | 自由意见 | `placeholder` `max_len` |
| `ack_items` | 强制提醒必读项 | `items[].id title body` |
| `wizard` | 树状向导 | `nodes` `root` `breadcrumb` |
| `callout` | 风险/后果 | `level` `body` |
| `raw_html` | 兜底 | `html`（默认关闭，CSP 约束） |

原则：**能组合就不新增类型**；同一自由形态用第二次就提升为基元（`diff` 就是这么来的）。

---

## 5. 状态机

<img src="diagrams/gateway-states.svg" width="100%">

```mermaid
stateDiagram-v2
  [*] --> pending
  pending --> awaiting: 页面 ready
  awaiting --> answering: 录音/编辑/进下一步
  answering --> submitted: 提交
  awaiting --> submitted: 超时且有 default (via=auto)
  awaiting --> aborted: 取消/关窗
  pending --> failed: 加载失败/无 WebEngine
  failed --> awaiting: 降级 tkinter 重试一次
  submitted --> revoked: 60s 内撤销
  submitted --> closed: 回执 1.5s
  revoked --> awaiting
  aborted --> closed
```

三条硬规则：每条路径产出唯一答案；有 default 才允许自动回落；失败重试只一次。

---

## 6. 时序

<img src="diagrams/gateway-seq.svg" width="100%">

```mermaid
sequenceDiagram
  participant A as Agent
  participant C as askctl
  participant D as askd
  participant P as Page
  participant T as talk_rec
  A->>C: askctl 90
  C->>D: ask.json
  D->>P: setHtml
  P-->>D: ready
  D-->>C: delivered
  P->>D: record_start
  D->>T: spawn
  T-->>D: 快照文本
  D-->>P: fillText
  P->>D: submit(answer)
  D-->>C: answer.json
  C-->>A: ANSWER
```

---

## 7. 链式问答：浅树 + 逐步向导

<img src="diagrams/gateway-tree.svg" width="100%">

**数据模型**：`nodes` 字典 + `root` + `leaves`；每个 option 要么 `next` 指向下一节点，要么 `leaf` 指向终点。回传整条 `path` 与 `leaf`。

**渲染三形态**：逐步向导（默认）、展开树（配置类）、混合（先摘要后逐步）。

**强制约束**（加载时校验，不通过就拒绝渲染）：

1. 深度 ≤ 3，每节点选项 ≤ 5，叶子总数 ≤ 8；
2. 严格 DAG，禁环；
3. 每个节点必须有 `default`，并提供“剩余按默认走完”；
4. 每片叶子必须有 `consequence` + `action`；
5. 回溯时明确提示“已清空后续 N 步”；
6. 任意节点可点“我不确定”，树状态落盘，补完数据后从该节点续上。

超出这些约束的，不是 UI 该解决的事，是问题该拆。

---

## 8. 队列、打断分级与预算

**队列**：`askd` 维护 `pending[]`；同一时刻只显示一个，其余以顶部胶囊提示“另有 2 个待办”。批量模式（`--batch`）用分步向导一次走完。

**分级**

| 级别 | 表现 | 适用 |
|---|---|---|
| L0 | 只写任务日志，不弹 | 我采用了默认值 |
| L1 | 窗口出现，不发声 | 不紧急的选择 |
| L2 | 窗口 + 提示音 | 阻塞我继续 |
| L3 | 强制提醒 + 按住确认 | 不可逆、对外发版 |

**预算**：每小时 L2 以上最多 4 次，超出的自动降级为 L1 排队，并在回复里说明“已降级，不急可稍后答”。

---

## 9. 例外式提问（把“每次问”变成“只在例外问”）

同类问题问过三次且你从未改动过默认值，就写进规则表：

```json
{"rule":"frame_ms","policy":"auto","value":"128","since":"2026-12-01",
 "ask_again_if":"对外承诺类，或实测首字变化 > 15%"}
```

我自动决策并留痕（写进任务日志与 `decisions.jsonl`）；只有命中 `ask_again_if` 才再问你。这是长期最省你时间的一条。

---

## 10. 把单次问准：证据、后果、“不确定”

- **证据附页**：`evidence` 独立成折叠区，表格/日志/上一次结论放里面，正文只留一句话和选项。
- **后果预览**：每个选项一行 `consequence`，你评的是成本。
- **“我不确定”按钮**（`allow_unsure`）：按下去我做三选一——补数据、跑小实验、把题拆细；`unsure=true` 落档。
- **先做实验再问**：能自动测的（如 44.1k 质量）先跑，带数据回来再问。
- **历史一致性**：同题再问时标注“上次选 128（11-28）”，矛盾选择给黄条提示，不拦。

---

## 11. 撤销、回执、留档与度量

- **回执**：提交后 1.5 s 显示“已收到：128 · 点击”，再关窗。
- **撤销**：`undo_window_s=60`，期间页面顶部窄条“60 s 内可撤回”；`revoke(id)` 后任务回 `awaiting`。
- **执行证据**：我执行完写一行“据此做了 X，结果 Y”进任务日志，不弹窗。
- **留档三件套**：请求 JSON、页面 HTML 快照、答案 → `asks/<id>/`。
- **度量**：`dwell_ms`、skip 率、改答案率、unsure 比例、voice/click 比例；每两周看一眼，哪类问题总被跳过就合并或自动化。

---

## 12. 手机接管（不做 App）

<img src="diagrams/gateway-mobile.svg" width="100%">

**路径 1：飞书卡片（第一阶段只做这个）**
把 ask 降级成卡片：标题、要点、2–4 个按钮；点按钮 → webhook → `askd` 生效。适合 L1–L2 的简单选择，传输加密、推送可靠。

**路径 2：局域网页面（复杂形态）**
桌面窗口显示二维码；手机扫开同一套 HTML（`askd` 起只监听内网的端口）。支持表格、diff、滑杆、树状向导。约束：一次性 token（10 min、绑定 ask id、提交即失效）、只监听内网、不映射公网。

**双端抢占**：同一 ask 两处打开，先提交者生效，另一端显示“已在手机作答（iPhone，04:21）”并自动关闭。

**手机语音**：本期不做。手机麦克风不在本机 PipeWire 上，要另走 `MediaRecorder → 上传 → ffmpeg → ASR 文件模式`，属于另一条链路；手机端先只做点选与打字。

---

## 13. 宿主机形态：常驻、守护、开机自启

**默认常驻**。空闲退出可配：`idle_exit_s=600`，0 表示永不退出。L3 强提醒到来会阻止空闲退出。

**单实例**：socket 文件即锁。第二次启动检测到已有实例，只投递请求、不新开进程。

**守护怎么做**：不自建 supervisor 线程/看门狗，交给 systemd `--user` 单元：

```ini
[Unit]
Description=ask-gateway daemon
After=graphical-session.target
PartOf=graphical-session.target

[Service]
ExecStart=%h/.local/bin/askd --daemon
Restart=on-failure
RestartSec=2
StartLimitBurst=5
Environment=XDG_RUNTIME_DIR=/run/user/1000

[Install]
WantedBy=graphical-session.target
```

`Restart=on-failure` 负责崩溃拉起，`graphical-session.target` 保证有 DISPLAY 才启动——这是踩过的坑：纯 `default.target` 起来的进程没有图形环境，窗口必白。

**开机自启开关**：`askctl autostart enable|disable|status`，背后就是写/删这个 unit 再 `systemctl --user daemon-reload && enable --now`。备选方案是 XDG autostart 的 `.desktop`（登录时环境最完整），systemd 更好管状态，两者不并用。

**崩溃恢复**：`pending[]` 落盘；重启后恢复未答问题；已超过 `timeout_s + 60` 的标 `missed` 并回一条“有 2 个问题没等到你”。

**健康检查**：`askctl health` 返回 pid、uptime、pending 数、上次错误、WebEngine 内存。

---

## 14. 强提醒（L3）的自动弹窗与升级路径

强提醒不是“声音大一点”，而是一条升级阶梯：

| 时间 | 动作 |
|---|---|
| 0 s | 窗口置顶弹出 + 短提示音（`need_you.wav`） |
| 30 s | 再响一次，最多 3 次 |
| 90 s | 升级到飞书卡片 / 手机 |
| 5 min | 标 `missed` 落档，同题 15 min 内不再重复弹 |

**约束（防滥用）**：只允许 `level=L3`；每小时最多 1 次 L3；同一题连续 2 次被无视，自动降级为 L1 并把结论告诉我“这题该走异步，别再拦人”。

**置顶实现**：`Qt::WindowStaysOnTopHint` + `raise()` + `activateWindow()`；X11 下补 `_NET_WM_STATE_ABOVE`。**取消按钮前 3 秒禁用**，防反射性关窗；关窗记 `dismissed` 而不是 `cancel`。

---

## 15. MCP 接口（给 CLI 用）

把 ask-gateway 暴露成一个 MCP server，任何支持 MCP 的 CLI（Claude Code、其他 Agent 客户端）都能调用“问人”这件事。

- **传输**：stdio 为主（本机 CLI 最省事）；可选 HTTP+SSE 给别的客户端。
- **server 名**：`ask-gateway`。

| 工具 | 入参 | 返回 |
|---|---|---|
| `ask` | `headline` `detail` `mode` `blocks?` `level?` `timeout_s?` `default?` `gate?` | `{status, answer}`，阻塞 |
| `ask_post` | 同上 | `{id}`，立即返回 |
| `ask_answer` | `id` | `{status, answer}`，轮询 |
| `ask_cancel` | `id` | `{ok}` |
| `notify` | `text` `level` | `{ok}`，只喊不答 |
| `pending` | — | `[{id, headline, level, age_s}]` |

映射规则：`ask` 直接把 §3 的请求体传下去；超时返回 `{status:"timeout"}`，**不抛异常**，让客户端自己决定重试还是走默认。资源 `ask://pending` 只读，方便客户端展示待办。

**安全**：仅本地 stdio、同 uid；调用频率 10 次/分；`detail` 含敏感内容时可配 `redact_log`。askd 没起时 MCP server 自动拉起（走 `askctl health`）。

**实现落点**：`tools/askd/askd.cpp` 的 `--mcp` 模式 —— 与守护进程同一个二进制，纯 stdio JSON-RPC，不依赖 mcp SDK，也不依赖 Python；`tools/mcp/ask_mcp.py` 仅作历史存档。

---

## 15.1 纯 C++ 化与“启动即挂载”（v0.4）

### 一个二进制，三种角色

| 模式 | 命令 | 作用 |
|---|---|---|
| 守护 | `askd --daemon` | `QLocalServer` 监听 `/run/user/1000/askd.sock`（0600），每请求拉起一次 `askwin`，返回答案 JSON |
| MCP | `askd --mcp` | stdio 逐行 JSON-RPC：`initialize` / `tools/list` / `tools/call` / `ping`；宿主没起时自拉 |
| 一次性 | `askd --ask <req.json>` 或 `askd --ask -` | 不常驻，供 shell 直接管道调用；退出码 0 已答 / 3 超时 |

另加 `askd --health` 查宿主。`askwin` 仍是独立窗口进程，两者都在 `tools/askd/`，共用 `build.sh` 一次编译。

**依赖收敛**：运行时只需系统 Qt 6.8（Core/Network/Widgets/WebEngine）+ glibc；不再需要 `python3`、`mcp` SDK 或任何 pip 包。二进制 `askd` 约 91 KB，`askwin` 约 51 KB（动态链接系统 Qt）。

**MCP 实现要点**：请求按行读取、应答按行写出并 flush；未知方法回 `-32601` 而不是静默；`notifications/*` 直接忽略；`tools/call` 里 `ask` 阻塞到答完或超时，超时回 `status:"timeout"` 而非抛异常。

### 三层“不用再提示”的挂载

1. **开机自启（守护常在）**：`install.sh enable` 写 `~/.config/systemd/user/askd.service`，`After/PartOf=graphical-session.target`、`Restart=on-failure`、`RestartSec=2`，`ExecStart` 直接指向 C++ 二进制。已验证 `kill -9` 后 2 秒内新 PID 拉起。
2. **Skill 自动注入（豆包 CLI 这条线）**：`install.sh register` 写 `~/Doubao/skills/ask-gateway/SKILL.md`。豆包 CLI 每次会话会把该目录的 skill 描述注入上下文，所以“要不要/选哪个/确认一下”这类场景会默认走弹窗，不需要你再打一句“用 ask-gateway”。skill 里同时给出三种调用方式（MCP 工具 / `askd --ask -` 管道 / 只喊人的 `notify.sh`），保证客户端不支持 MCP 也能用。
3. **MCP 配置（支持 MCP 的客户端）**：`install.sh register` 写 `~/.config/ask-gateway/mcp.json` 作为可合并 fragment；检测到 `claude` 命令时直接 `claude mcp add ask-gateway -s user -- <bin> --mcp`，user scope 对每次启动生效。

**边界必须说清**：配置层能保证“工具可用、无需提示即被发现”，但**不能保证模型 100% 每次都调用** —— 调用与否仍是模型的策略判断。提高命中率靠三件事：skill 描述写清触发条件、`ask` 工具描述里写明“会改变下一步时才问”、项目级指令文件（`AGENTS.md` / `CLAUDE.md`）里加一条硬规则。若要“物理上不可能绕过”，只能在宿主侧加拦截（例如包装 `doubao` 启动脚本、或在 hook 里强制先问），代价是侵入性与维护成本，暂不做。

### 实测（2026-12-06，本机 client 环境）

| 项 | 数值 |
|---|---|
| 守护 `--health` 往返 | < 20 ms（本地 socket） |
| 一问一答（socat → 守护 → askwin → 落盘） | 172 ms |
| MCP `tools/call ask` 全链路 | 180 ms |
| systemd 守护常驻内存 | 约 2.5 MB |
| `kill -9` 后恢复 | 2 s 内新 PID，`active` |
| 编译产物 | askd 93,152 B / askwin 51,880 B |

复现：

```bash
bash tools/askd/build.sh
bash tools/askd/install.sh enable && bash tools/askd/install.sh register
echo '{"headline":"自检","mode":"choice","blocks":[{"type":"choice_cards","items":[{"id":"A","label":"OK"}]}]}' \
  | tools/askd/askd --ask -
```

---

## 15.2 桥接换 QWebChannel、树状向导、串行队列、L3 按住确认（v0.5）

v0.4 的窗口还是骨架：单选卡 + `document.title` 回传、一次只处理一问。v0.5 把四件事补上。

### 桥：QWebChannel 为主，title 仅作降级

- C++ 侧 `Bridge : QObject`，`Q_INVOKABLE submit(json)`、`ping()`；`QWebChannel::registerObject("gateway")` 挂到 page。
- 页面加载后注入官方 `qwebchannel.js`（462 行，随仓库放在 `tools/askd/qwebchannel.js`，不依赖系统安装），再 `new QWebChannel(qt.webChannelTransport, …)`。
- `submit()` 优先 `gateway.submit(JSON.stringify(d))`；桥不可用时退回 `document.title = "ASK:"…`。答案里带 `bridge: "webchannel" | "title-fallback"`，出问题一眼能定位。
- 注意 moc 的坑：`askwin.cpp` 里有大段 raw string，moc 解析不到类，报 “No relevant classes found”；把 `Bridge` 拆到 `bridge.h` 单独 moc，问题消失。

### 树状向导（浅树，逐步可退）

请求里放 `{"type":"wizard","root":"s1","nodes":{...}}`，每个节点 `{q, options:[{id,label,consequence,next}]}`；`next` 指向下一节点，没有 `next` 即叶子。页面渲染当前步、面包屑（第 N 步 + 已选路径）、上一步按钮；答案回传 `path[]` 与 `leaf`。

约束沿用方案：深度 ≤3、每节点 ≤5 选项、每叶必须有 `consequence`。回退实现是从 root 重放剩余路径，不做栈快照，状态单一来源。

### 串行队列（不再“第二问把连接挂死”）

v0.4 的守护是 `waitForFinished` 同步阻塞：第二个请求连上来只能干等，客户端还可能先断开。v0.5 改成异步状态机：

- 连接进来即入队 `Job{sock, ask, timeout}`，`pump()` 一次只拉起一个 `askwin`。
- `QProcess::finished` 读答案、回写 socket、`pump()` 下一个；`QTemporaryDir` 随 Job 释放。
- 客户端提前断开用 `QPointer` 判空，答案照常算完但丢弃，不崩溃。
- 回传里多了 `queue_ms`（排队时长）与 `elapsed_ms`（窗口时长）两个口径，便于判断“慢在排队还是慢在渲染”。
- `pending` op 现在返回真实列表：`state: running` / `queued` + headline。

### L3 按住确认

`level=L3` 时，标题旁出现“强制确认”徽标，提交按钮改为“按住 1.2 秒确认”：按住期间底部进度条推进，提前松手归零，满 1.2 s 才提交。这是防误触，不是防恶意——本机单用户场景够用。

### 实测（2026-12-06）

| 项 | 数值 |
|---|---|
| 桥接往返（含通道初始化 + 150 ms 轮询） | 376 ms；纯问答 172 ms 不变 |
| 三步向导点穿（cap → soxr → auto） | 3.1 s，`path:["cap","soxr","auto"]`、`leaf:"auto"` |
| 两问并发 | 第一问 `queue_ms=0`、`elapsed_ms=399`；第二问 `queue_ms=397`、`elapsed_ms=447` |
| `pending` 中途查询 | `[{headline:"问题 1",state:"running"},{headline:"问题 2",state:"queued"}]` |
| L3 界面 | 徽标 + “按住 1.2 秒确认” + 底部进度条 |

**截图注意**：`QWebEngineView::grab()` 对含动态重排的页面会抓到残缺帧（向导页只画出文本框区域），不代表窗口真实状态；验收一律用 `x11grab` 按窗口几何截屏。两张实拍图：`docs/proto/askwin-wizard.png`、`docs/proto/askwin-l3.png`。

---

## 15.3 日常可用性硬化（v0.6）

四件 P0，全部已落地并实测：

| 项 | 做法 | 验证 |
|---|---|---|
| 单实例锁 | `QLockFile("/run/user/1000/askd.sock.lock")`，`tryLock(0)` 失败即退出 0 | 第二个 `askd --daemon` 打印 `already running`，退出码 0，不抢 socket |
| L2/L3 置顶 | `Qt::WindowStaysOnTopHint` + `show` 后 `raise()`/`activateWindow()` | `xprop` 显示 `_NET_WM_STATE_ABOVE, _NET_WM_STATE_STAYS_ON_TOP, _NET_WM_STATE_FOCUSED` |
| 请求校验 | headline ≤200、detail ≤4000、blocks ≤12、选项 ≤80、wizard 节点 ≤20、timeout 5–600 s、请求体 ≤64 KB、`raw_html` 拒收 | 空 headline 返回 `{"status":"error","code":"bad_request"}`，不崩 |
| 审计留档 | `~/.local/share/ask-gateway/answers.jsonl`，一行一条：ts/id/headline(≤120)/level/status/choice/path/leaf/via/custom_len/elapsed_ms/queue_ms；**不落 detail 原文**，权限 0600 | `askd --log 20` 可查最近记录 |

留档的用途不是“记录一切”，是算三个比率：接受率、平均停留、L3 被拖到超时的次数。比率坏了先调门槛，不要加功能。

---

## 15.4 两个“看起来像卡死”的客户端问题（v0.6.2）

用户实点“我不确定”后窗口正常关闭、答案正常落库（`via:"unsure"`、`elapsed_ms:37609`），但发起方一直转圈。复盘后确认不是宿主或窗口的问题，而是**客户端读请求的姿势**把整条链路拖住了，另外还牵出一个协议入口的兼容缺口。

| 问题 | 触发条件 | 根因 | 修法 |
|---|---|---|---|
| 发不出去 | 用管道喂请求且写端不关闭（`(cat req; sleep N) \| ...`、`socat` 长连） | `--ask -` / `--send -` 原先 `while getline` 读到 EOF 才发送 | 改为**读到第一个完整 JSON 对象就发**；`select` 3 秒无新行即收手，不再依赖 EOF |
| 裸请求被拒 | 直接给 socket 发扁平请求（`{"op":"ask","headline":...}`） | socket 层只认 `{op:ask, request:{...}}` 封装 | `--send` 自动补封装；校验失败时错误文案改为“请求未被识别：需要封装，或改用 --send” |

实测（2026-12-06，FIFO 保持写端打开 20 秒）：

| 场景 | 结果 |
|---|---|
| `askd --send -`，管道一直开着 | 0.47 s 返回 `{"status":"ok","via":"unsure","elapsed_ms":462}` |
| 扁平请求经 `--send` | 正常弹窗作答，不再报 `headline 必填` |
| 正常 `--ask <file>` | 行为不变 |

由此定一条硬规矩：**任何自动化调用都用 `--ask <file>` 或 `--send <file|->`，不要自己 `socat` 拼 socket，也不要在管道里挂 `sleep` 保持连接**。需要“投递完就走、稍后再取”的异步能力，是下一步 `--post` / `--result` 的事，不是靠拖住 stdin 解决。

---

## 15.5 托盘、角标、标题栏与位置记忆（v0.7）

这一版解决的是“日常手感”，协议没动。

### 控制面（asktray）
`tools/asktray/asktray` 是独立进程（systemd `asktray.service`），只做控制面，不承载提问窗口——窗口仍是 askwin 的一次性进程，托盘崩了不会丢问题。

菜单项：守护状态（运行中/队列 N）、主题（graphite/aurora/cyber/paper）、标题栏（跟随主题 / 系统原生）、记住窗口位置、右下角角标、重置位置、开机自启（守护 / 托盘）、重启/停止守护、最近记录、退出托盘。主题与自启状态都落在 `~/.config/ask-gateway/config.json`，`asktray --set-theme aurora`、`--set-decor native` 可直接脚本化。

### 为什么有“右下角角标”
Deepin 这套 dde-shell 的托盘对接第三方图标是不完整的：Qt 的 SNI 项注册成功（`org.kde.StatusNotifierWatcher` 能列出、IconName/ToolTip/DBusMenu 都正常），但 dock 不渲染；改用 XEmbed 直连 `org.deepin.dde.TrayManager1` 后，图标会被挂到一个 24×40 的宿主窗口里、漂在屏幕左上角（53,69），而不是进托盘区。

因此做双后端：

| 后端 | 适用 | 表现 |
|---|---|---|
| 系统托盘（QSystemTrayIcon/SNI） | KDE/GNOME/多数桌面 | 正常托盘图标 + 菜单 |
| 右下角角标（46×46 圆角钮） | 本机 dde-shell 这类托盘不完整的桌面 | 贴在屏右下、可拖动、点一下出同一个菜单 |

两者共用同一份菜单与配置；“右下角角标”可在菜单里关掉。角标位置也记在 `config.json` 的 `chip_pos`。

![托盘菜单](../docs/proto/tray-menu.png)

### 标题栏：跟主题，不再白条压深色
默认 `decor=integrated`：窗口去系统边框，顶部一条 36 px 自绘标题栏——底色取主题的深色/纸色，左侧双色竖条，标题按宽度省略，右侧关闭按钮；L3 时标题栏右侧出现橙色“强制确认”徽标。

拖动用 `QWindow::startSystemMove()`，不靠 `-webkit-app-region`（WebEngine 里不可靠）。`decor=native` 可退回系统原生边框，托盘菜单一键切。

![整合标题栏（Aurora）](../docs/proto/win-integrated.png)

### 位置记忆
窗口关闭/移动后 600 ms 落盘 `position:{x,y}`；下次启动前先校验这块矩形是否还与某块屏幕相交 ≥30%，不相交（比如拔了副屏）就回退居中，避免“窗口跑到不存在的显示器上”。托盘可关掉记忆或重置。

### 配置字段

| 键 | 取值 | 默认 |
|---|---|---|
| `theme` | graphite / aurora / cyber / paper | aurora |
| `decor` | integrated / native | integrated |
| `remember_position` | bool | true |
| `position` | `{x,y}` | 无（居中） |
| `chip` | bool | true |
| `chip_pos` | `{x,y}` | 屏右下 |

---

## 16. 语音（本期范围）

- **做**：点一下开始、再点一下结束；识别结果填入文本框可编辑；录前 200 ms 电平自检，过低直接提示“靠近麦克风”；提示音后延迟 300 ms 再开录，避免录到自己的提示音。
- **不做**：VAD 端点自动断句、常驻监听、唤醒词。理由：误触与环境音在现阶段不划算，按键式已经够用。

### 16.1 语音按钮的进程与线程模型（设计稿）

结论：**不放 GUI 线程，也不单开 QThread，放独立 helper 进程**。窗口是控制面，`askvoice` 是数据面，中间走 stdin/stdout 的行式 JSON。

理由：

1. GUI 线程绝不能碰采集与网络。哪怕只阻塞 200 ms，窗口就会掉帧、按钮无响应。
2. 数据路径本来就不在 Qt 手里：`libqwen_capture` 有自己的回调线程，`libqwen_asr` 有自己的 worker，再包一层 QThread 只是多一层状态，不解决问题。
3. 退出语义：Qt 应用关闭时若库线程没清干净，`QThread::wait` 超时后没有安全下一步（`terminate()` 会留下锁和未释放的 PipeWire 节点）。独立进程可以直接 `SIGTERM`，设备随进程销毁。
4. 复用已验证链路：`ask.sh` 那套“采集→电平自检→云端识别”已经在真机上跑出过正确文本，helper 直接沿用，不在 Qt 里重接 ABI。
5. 可单独调试：`askvoice --json` 在终端就能看电平与识别结果，不必先起窗口。

代价：进程启动 + IPC 约几十毫秒；多一个二进制约 100 KB；两个进程不共享内存（也不需要）。

协议（草案，一行一条）：

```
窗口 → helper:  {"cmd":"start"} | {"cmd":"stop"} | {"cmd":"cancel"}
helper → 窗口:  {"ev":"ready"}
                {"ev":"level","rms":0.42,"peak":0.91}
                {"ev":"recording","t":0}
                {"ev":"partial","text":"…"}
                {"ev":"final","text":"…","ms":1234}
                {"ev":"error","code":"mic|net|cloud|timeout","msg":"…"}
```

stdout 只走协议，日志走 stderr，避免污染解析。

状态机：`idle → arm（提示音 + 300 ms 静默）→ rec（电平条，硬上限 15 s）→ finalize（停采集、flush 1.5 s）→ recog → filled / error`。取消与关窗在任何状态都可用。

关键约束：

- **首 200 ms 电平自检**：RMS 低于阈值直接 error，提示“靠近麦克风”，不发云端。
- **不做 VAD 断句**：按键起停，15 s 硬上限兜底（你已否掉 VAD）。
- **回声**：`pw-play record.wav` 播完 + 300 ms 再开录，避免录进提示音。
- **key**：helper 自己读 `~/.config/voice-stack/asr.key`（0600），不进 argv、不进日志、不经过窗口进程。
- **生命周期**：helper 监听 stdin EOF（窗口崩溃或关闭 → 管道断 → 自退并释放设备），另设 20 s 看门狗。
- **并发**：daemon 串行队列保证同时只有一个窗口，不会两个 helper 抢麦。
- **设备丢失**：自动跟随默认设备重开一次，仍失败则 error，输入框兜底。
- **结果落地**：识别文本插入 `#remark` 光标处、可编辑；提交时带 `via:"voice"`，若提交前被改过再带 `voice_edited:true`，用来衡量识别准确率。

延迟目标（待实测，不先写死）：按下到开录 ≤150 ms；停止到 `final` ≤2 s。实施顺序：helper CLI 先跑通 → 接窗口按钮与状态机 → 真机 10 次量延迟与失败率 → 再决定要不要 partial 流式。



---

## 17. 安全模型

socket 0600 且路径带 uid；页面用 `qrc://` 内嵌资源；CSP `default-src 'none'`；禁 `file://` 与网络；`raw_html` 默认关；密钥不进页面；局域网端口只监听内网 + token 一次性。

---

## 18. 性能预算

| 指标 | 目标 |
|---|---|
| 宿主冷启 | ≤ 1.5 s |
| 二次弹窗 | ≤ 350 ms |
| 页面首屏 | ≤ 250 ms |
| 点选 → askctl 返回 | ≤ 120 ms |
| 常驻内存（空窗） | ≤ 180 MB |
| 100 次问答 RSS 增长 | ≤ 30 MB |

常驻策略：空闲 10 分钟自动退出。

---

## 19. 依赖与打包（本机实测）

| 项 | 现状 |
|---|---|
| Qt 运行时 | 6.8.0，`libQt6WebEngineCore.so.6` 已存在 |
| 开发头 | `qt6-webengine-dev` 系统未装，且本机 `sudo` 被 `no_new_privs` 挡住；**改用 `apt-get download` + `dpkg-deb -x` 解到 `/tmp/qtwedev`**，链接仍用系统运行时，版本 6.8.0 完全对齐 |
| 输入法 | `libfcitx5-qt6-1 5.1.9` 已装（页面内输入需实测） |
| 构建 | cmake 3.31.4 / qmake6 6.8.0 / g++ 12.3；骨架用 g++ 直编，51 KB |
| 磁盘 | 506 GB 可用 |

**骨架已跑通（`tools/askd/askwin.cpp`）**：QApplication 55–61 ms、页面加载 93–100 ms、提交→落盘 103 ms；offscreen 自测能完整回传 `{"choice":"100","via":"click"}`；真窗口正常显示与超时退出。桥接暂用 `document.title`，正式版换 QWebChannel。

路线建议 A（C++ 复用系统 Qt，二进制小，直连两个 C 库）；B（PySide6）自带 Qt 6.12，双版本长期麻烦。

---

## 20. 里程碑

| 期 | 内容 | 验收 |
|---|---|---|
| M1 | 协议 v1 + 现有窗口按 blocks 渲染；后果预览、证据附页、“不确定”、留档 | 四类真实问句跑通；字段齐全；退出码正确 |
| M2 | Qt WebEngine 宿主 + askctl + **常驻 daemon + systemd 自启开关 + 崩溃恢复** | 冷启 ≤1.5 s、二次 ≤350 ms；`autostart enable` 后重启复用；杀进程 2 s 内拉起 |
| M3 | 浅树向导、队列/批量、分级与预算、撤销、**L3 自动弹窗与升级阶梯** | 3 层树走通且可回退；批量 3 题一屏完成；L3 90 s 未答升级到飞书 |
| M4 | 飞书卡片接管、度量看板、**MCP server**、主题与打磨 | 手机点选回传生效；双端抢占正确；MCP `ask` 一次往返成功 |

---

## 21. 风险

| 风险 | 缓解 |
|---|---|
| 树写深了，认知过载 | 深度/叶子硬限制 + 加载校验 |
| 弹窗过多被无视 | 分级 + 预算 + 例外式自动化 |
| WebEngine 中文输入不通 | 先 20 分钟验证；不行则文本域弹原生对话框 |
| `qt6-webengine-dev` 装不上 | 退 PySide6，协议不变 |
| 手机端形态割裂 | 卡片只做简单题，复杂题扫码，共用 blocks |

---

## 22. 待拍板（不阻塞文档）

1. 常驻 vs 按需（建议常驻 + 空闲退出）
2. C++ vs PySide6（已定 C++）
3. 强制提醒边界（建议只用于对外承诺/不可逆）
4. **发布形态**：只本机自用（依赖系统 Qt），还是要发给别人（需打包 Qt 运行时）
5. **自启默认**：`autostart enable` 装完就开，还是留给你手动开（建议前者，但第一次弹一次告知）
6. **MCP 客户端**：已核实本机 `doubao` CLI 不含 MCP 客户端，因此豆包这条线走 Skill 注入；`~/.config/ask-gateway/mcp.json` 供 Claude Code 等支持 MCP 的客户端合并。若你以后换 CLI，再决定是否加 HTTP+SSE。
7. **Skill 自动调用 vs 强制拦截**：当前是“默认被发现 + 策略提示”，要不要升级到宿主侧强制（包装启动脚本 / hook）待你定。

---

## 附：原型

`docs/proto/ask-gateway-proto.html`：可点原型，覆盖单选+实测、强制提醒、多选+滑杆、审补丁 diff、三步向导、证据与“不确定”、手机接管与撤销条。数据取 3.0.6 实测值。
