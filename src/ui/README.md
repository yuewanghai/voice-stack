# src/ui — voice-stack 5.0 UI 骨架

本目录是 5.0 的 UI 第一版实现。目标不是立即替代 Fcitx5，而是先把边界固定下来：谁持有 ASR/capture、谁管会话状态、文本交付结果如何表达、HUD 如何呈现。

当前可运行的是 **Mock 后端** 的 HUD 测试壳；真实 ASR/capture 通过 `AsrCaptureBackend` 可选接入。Fcitx5 addon、AT-SPI/libei 交付通道尚未实现，见 `docs/adr/0005-text-delivery.md`。

## 目录

```text
src/ui/
├── include/
│   ├── ui_contract.h          # SessionState / DeliveryOutcome / TargetTicket / UiError
│   ├── voice_backend.h        # ASR/capture 抽象
│   └── text_delivery.h        # 文本交付抽象
├── controller/
│   ├── voice_session_controller.h/.cpp
│   ├── mock_backend.h/.cpp
│   ├── mock_text_delivery.h/.cpp
│   └── asr_capture_backend.h/.cpp   # 可选，链接 libqwen_asr / libqwen_capture
├── qml/
│   ├── Main.qml               # 透明窗口 + toast
│   └── Capsule.qml            # 胶囊四类渲染
├── app/main.cpp               # Mock/真实后端入口
├── tests/ui_contract_test.cpp # 9 个契约测试
└── CMakeLists.txt
```

## 构建与运行

```bash
cmake -S src/ui -B build/ui -DCMAKE_BUILD_TYPE=Debug
cmake --build build/ui -j4

# 契约测试：begin/stop 顺序、focus-out 取消、敏感目标拒绝、OutcomeUnknown 不自动重试
./build/ui/voice-ui-tests

# 无窗口环境冒烟；有桌面时直接运行会弹出底部胶囊
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo

# 渲染一帧 HUD 到 PNG 后退出（用于文档/回归对比）
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo --snapshot /tmp/voice-ui-hud.png
```

`--demo` 会在启动后 0.6 s 模拟按下、4.2 s 模拟松开，便于观察 Arming → Recording → Finalizing → Idle 的完整链路。

## 真实后端

CMake 默认会尝试在 `src/asr/target/abi4/release` 与 `src/capture/target/release` 找 `libqwen_asr` / `libqwen_capture`。找到时编译 `AsrCaptureBackend`，并给 `voice-ui` 写入 rpath。

```bash
DASHSCOPE_API_KEY=... ./build/ui/voice-ui --real --demo
# 或
QWEN_ASR_CFG='{"api_key":"...","endpoint":"..."}' \
QWEN_CAPTURE_CFG='{"ring_ms":1024,"preroll_ms":256}' \
./build/ui/voice-ui --real --demo
```

真实后端只负责 C ABI 转换：`begin` 先 `capture_begin` 再 `dispatch(start)`；`endAndStop` 先 `capture_end` 再 `dispatch(stop)`。文本交付仍走 `MockTextDelivery`，因为 Fcitx5 target broker 尚未实现。

如果只想要无 C ABI 依赖的构建：

```bash
cmake -S src/ui -B build/ui-mock -DVOICE_UI_WITH_REAL_BACKEND=OFF
```

## 当前边界

- `VoiceSessionController` 是唯一持有会话状态的对象；QML 只读属性和调 `Q_INVOKABLE`。
- 一个 ASR 句柄一个 writer；`end` 必须先于 `stop`。
- lease 定时器在 UI 线程，1 s 一次；finishing 6 s 超时。
- 快照按 `seq` 去重；`committed_tail` 按 `sid` 去重。
- `OutcomeUnknown` 不自动重试、不自动复制；`SensitiveBlocked` 不复制。
- 胶囊窗口 `Qt::WindowDoesNotAcceptFocus`，避免抢焦点导致 target ticket 作废。

未实现：Fcitx5 addon、Unix socket target broker、AT-SPI/libei/剪贴板 sink、Workbench、真实 target ticket 捕获。产品级验收前必须补齐。
