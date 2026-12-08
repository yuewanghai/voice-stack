---
status: current
version: 5.0.0-alpha.1
scope: docs
---

# 术语表

| 术语 | 含义 | 不要混淆 |
| --- | --- | --- |
| ASR | 本工程的云端会话核心 `src/asr` | 不是采集层，也不是 UI |
| capture | PipeWire 采集层 `src/capture` | 不持有 ASR 所有权 |
| 句柄 | `qwen_asr*` / `qwen_capture*` 不透明指针 | 不是任务 id；一个 ASR 句柄同一时刻一个任务 |
| writer | 调用 `feed_pcm` 的唯一执行者 | 多订阅者不是多 writer |
| task | 一次 `start` 到 `finish` 的识别会话 | 与 UI 的“录音”不完全等价 |
| snapshot | 库推给宿主的完整 JSON 状态 | 不是增量 diff |
| `seq` | 快照序号 | 用于去重，不用于文本定位 |
| `sid` | 句子 id | 用于文本去重；重连可能重放 |
| `composing` | 当前未定句 | 映射为 preedit，不直接上屏 |
| `committed_tail` | 最近已定句 | UI 只取新增句提交 |
| `ended_seq` | 结束帧序号 | 只认领一次，避免重复 commit |
| 软 TTL | 3 s 未续租，进入观察窗 | 不杀任务 |
| 硬 TTL | 4.5 s 未续租，强制收尾 | `last_error=1012` |
| 收尾宽限 | 硬到期/stop 后 1.5 s 等 final | 超时 Reset |
| 墙钟 | 单任务 300 s 上限 | 与租约独立 |
| pre-roll | begin 时回捞的历史音频 | 不是“按键前常开录音” |
| tail | 松键后继续采的尾音 | `end` 先于 `stop` 才能收全 |
| ring | 采集层环形缓冲（库默认 1024 ms，5.0 UI 配 8192 ms） | 与 ASR 内部队列不是同一个 |
| RTF | 本地处理耗时 / 音频时长 | 不含云端网络等待 |
| HUD | 悬浮语音条 | 不是 Fcitx 候选窗 |
| Workbench | 调试/测试窗 | 非日常输入路径 |
| P0/P1/P2 | 缺陷优先级 | P0 阻断，P1 严重，P2 一般 |

## 版本术语

- **产品版本**：`5.0.0-alpha.1`，对外发布号。
- **ABI 版本**：ASR 4、采集 1；决定 SONAME，不随产品版本自动变。
- **SONAME**：`libqwen_asr.so.4`、`libqwen_capture.so.4`。
- **baseline tag**：`v4.1.1-baseline`，正规化前快照。
- **alpha tag**：`v5.0.0-alpha.1`，文档/目录/测试收口，UI 未接入。
