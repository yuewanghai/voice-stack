---
status: design
version: 5.0.0-alpha.1
verified_commit: v5.0.0-alpha.1
scope: src/ui
---

# UI 工程与交互设计（src/ui）

5.0 的 UI 尚未写代码。本文锁定第一版实现边界，避免“边写边改接口”把 ASR/capture 的契约拖坏。

## 1. 形态

三个部件，职责分离：

| 部件 | 技术 | 职责 |
| --- | --- | --- |
| `VoiceSessionController` | C++/Qt，无界面 | 唯一持有 ASR/capture 句柄；管 lease、writer epoch、状态机 |
| `VoiceHud` | Qt Quick 悬浮条 | 按键时出现；显示电平、partial、计时、错误 |
| `Workbench` | Qt Widgets/Quick 调试窗 | 转写时间线、诊断指标、错误详情；非日常路径 |

视图**不直接调用** `qwen_asr_*` 或 `qwen_capture_*`。所有调用经 controller，保证“一个句柄一个 writer”。

```mermaid
flowchart LR
  Key[Fcitx5 按键/焦点] --> C[VoiceSessionController]
  C -->|create/bind/begin/end/set_active| CAP[capture]
  C -->|dispatch/feed?/subscribe| ASR[asr]
  ASR -->|snapshot_cb| C
  C -->|state/text/level/error| HUD[VoiceHud]
  C -->|timeline/diagnostics| WB[Workbench]
```

> controller 不直接 feed：真实音频路径是 capture → asr。controller 只在测试壳里用 mock 音源时直接 feed。

## 2. UI 状态机

```mermaid
stateDiagram-v2
  [*] --> Disabled
  Disabled --> Idle: 设备/密钥就绪
  Idle --> Arming: 按下热键
  Arming --> Recording: capture begin + start 已接受
  Recording --> Finalizing: 松开热键 / Esc
  Finalizing --> Idle: final 或收尾超时
  Recording --> Error: 1012/1014/2001/2002
  Finalizing --> Error: 1006/1007/1008/1009
  Error --> Idle: 用户确认 / 自动复位
  Idle --> Disabled: 设备移除 / 密钥失效
```

| UI 态 | 对应 ASR 快照 | HUD |
| --- | --- | --- |
| `Disabled` | 无 | 不显示，或托盘提示 |
| `Idle` | `idle` | 隐藏 |
| `Arming` | `starting` | 小条“正在连接…” |
| `Recording` | `streaming` | 红点、计时、电平、partial |
| `Finalizing` | `finishing` | “正在收尾…” |
| `Error` | `failed` 或本地错误 | 文案 + 主动作 + 详情 |

硬约束：

- 一个 ASR 句柄一个 writer；controller 用 epoch 丢弃旧回调。
- `start` 只在 `Idle` 发；`stop` 幂等；`end` 必须在 `stop` 之前。
- lease 定时器必须在 UI 线程；每 1 s 一次，不能依赖网络线程。
- 快照按 `seq` 去重；文本按 `sid` 去重；`ended_seq` 只认领一次。
- UI 线程不做重活：重采样、网络、文件 IO 全在库或后台线程。

## 3. HUD

### 3.1 四态尺寸

| 态 | 尺寸 | 内容 |
| --- | --- | --- |
| 待命 | 约 360×56 | 话筒图标 + “按住说话” |
| 录音中 | 约 420×72 | 红点、计时、12 格电平、单行 partial、“松开发送 · Esc 取消” |
| 收尾中 | 约 420×72 | “正在收尾…”，按钮禁用，保留最后 partial |
| 错误 | 约 440×88 | 用户文案、主动作、详情入口 |

### 3.2 交互

- 按下热键：显示 HUD，进入 `Arming`；`begin` 可以先于 `start`，让 pre-roll 有地方落。
- 说话：电平 12 格，按 32 ms RMS 更新；partial 单行截断，超出用省略号，不滚动。
- 松开：`end()` → `dispatch("stop")` → `Finalizing`；HUD 保留最后 partial，避免闪空。
- Esc：`dispatch("cancel")` + `capture_end()`；丢弃本次，不提交。
- 错误：HUD 不自动消失；用户按 Enter/点击主动作复位。

### 3.3 视觉 token

| 用途 | 值 |
| --- | --- |
| 页面背景 | `#F7F8FA` |
| 卡片 | `#FFFFFF` |
| 边框 | `#E5E7EB` |
| 主文字 | `#1F2329` |
| 次要文字 | `#646A73` |
| 强调 | `#4D6BFE` |
| 录音红 | `#F54A45` |
| 警告 | `#FF8800` |
| 成功 | `#34C724` |
| 圆角 | 12 px |
| 主字号 | 13 px |
| 动效 | 120–160 ms |

风格：浅色、紧凑、接近豆包网页工具条；不用深色底、不用大面积渐变。

## 4. Workbench

三栏：

1. **转写时间线**：每句一行，显示 `sid`、final 文本、到达时间；partial 单独灰显。
2. **当前状态**：partial、电平、ASR 五态、capture `stream_state`。
3. **诊断面板**：首字延迟、末字到 final、`sent_frames`、`queue_depth`、`lease_suspect`、`rtt_ms`、`dropped_bytes`、`xruns`。

Workbench 只读，不提供“直接 feed”按钮；测试壳可以另开一个 `MockSource` 面板，避免日常路径被测试逻辑污染。

## 5. 错误文案与动作

| 码 | 文案 | 主动作 | 详情 |
| --- | --- | --- | --- |
| 1006 | 密钥失效，语音输入暂不可用 | 打开设置 | 重新填 Key |
| 1007 | 网络中断，请重试 | 重试 | 检查代理/DNS |
| 1008 | 识别失败，请再说一次 | 重试 | 服务端任务错误 |
| 1009 | 没等到最终结果 | 重试 | 查看 Workbench |
| 1012 | 连接确认超时 | 重试 | 检查 UI 事件循环/lease |
| 1013 | 单次录音过长，请分段 | 知道了 | 300 s 上限 |
| 1014 | 麦克风连接中断 | 重试 | 重新 arm，不自动 start |
| 2001 | 未找到麦克风 | 打开设置 | PipeWire/设备 |
| 2002 | 没有麦克风权限 | 打开设置 | 系统权限 |

原则：用户文案不出现错误码；错误码只进详情和日志。1014 不自动重新 start，避免用户没按就录音。

## 6. Controller 接口（计划）

```cpp
class VoiceSessionController : public QObject {
  Q_OBJECT
public:
  enum class State { Disabled, Idle, Arming, Recording, Finalizing, Error };

  bool initialize(const AppConfig&);
  void shutdown();                 // 后台线程 destroy

  void onHotkeyPressed();
  void onHotkeyReleased();
  void onCancel();

  State state() const;
signals:
  void stateChanged(State);
  void partialChanged(QString text, quint64 sid);
  void committed(QString text, quint64 sid);
  void levelChanged(int bars);
  void errorChanged(int code, QString userText);
  void diagnosticsChanged(Diagnostics);
};
```

实现要点：

- `initialize` 读 `config/local.env`，create ASR、create capture、bind；失败进 `Disabled`。
- `onHotkeyPressed` 先 `capture_begin`，再 `dispatch(start)`；两步都成功才进 `Recording`，否则回滚 `end`。
- `onHotkeyReleased` 先 `capture_end`，再 `dispatch(stop)`；进 `Finalizing`。
- lease 定时器 1 s；只在 `Arming/Recording` 运行。
- 快照回调只做拷贝与投递到 UI 线程；不在回调里碰 QWidget。
- `shutdown` 先 `cancel`，再后台 `destroy`，最后 `capture_destroy`。

## 7. 待决问题

1. **先独立测试壳还是直接 Fcitx 5 面板**：建议先 Workbench + 全局热键测试壳，再接 Fcitx 5 面板；否则输入法框架的问题会掩盖 ASR 问题。
2. **X11 还是 Wayland**：Wayland 下全局抓键与悬浮窗置顶需要 layer-shell 或输入法框架能力；5.0 先以 X11 验证，Wayland 作为 beta。
3. **pre-roll 是否新增 capture `arm`**：当前 capture 只有 begin/end，没有常开 arm；不新增就只能承诺“begin 后已采到的历史”，不能承诺“按键前 256 ms”。这是 5.0 的已知缺口。
4. **1014 语义**：提示重按，还是自动重新 arm（不自动 start）。当前建议提示重按。
5. **`stats.active` 契约**：end 后仍可能为 1；UI 只看快照，不依赖该字段。
6. **队列高水位**：当前无“队列持续高水位就暂停采集”的策略；5.0 先只告警，不自动暂停。

## 8. 验收

UI 接入后必须跑：

1. 按住 3 s 说话，松开 1 s 内出 final；partial 不闪空。
2. 说话中拔麦克风：HUD 显示 1014，不崩溃，不继续上传。
3. 录音中杀 UI：4.5 s 内 ASR 硬到期，采集层关麦，云端任务收尾。
4. 录音中锁屏/切焦点：`set_active(0)` 清 ring，恢复后不混入旧音频。
5. 连续 20 次短句：无句重复、无 `sid` 乱序、无内存增长。
6. 300 s 长录音：1013 前正常，到点提示分段。
