# src/ui（5.0 占位）

5.0 不包含 UI 代码。本目录只声明模块边界，避免 UI 逻辑散落到 `src/asr` 或 `src/capture`。

- 工程与交互设计：`docs/modules/ui.md`
- 唯一持有 ASR/capture 句柄的对象：`VoiceSessionController`
- 视图：`VoiceHud`（悬浮条）、`Workbench`（调试窗）
- 硬约束：一个 ASR 句柄一个 writer；`end` 先于 `stop`；lease 在 UI 线程；快照按 `seq` 去重、文本按 `sid` 去重。

后续代码建议布局：

```text
src/ui/
├── controller/       # VoiceSessionController、AppConfig、Diagnostics
├── hud/              # QML/Quick 悬浮条
├── workbench/        # 调试窗
├── fcitx5/           # Fcitx 5 插件适配
└── tests/            # mock source + 端到端壳
```
