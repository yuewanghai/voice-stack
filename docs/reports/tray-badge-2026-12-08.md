> 历史方案：右下角 `DesktopBadge` 已被移除，当前只保留系统托盘入口；本报告仅记录当时的验收过程。

# 托盘与右下角设置角标验收（2026-12-08）

## 目标

在已完成设置 UI 的基础上，给 `voice-ui` 常驻进程增加可随时打开设置的桌面入口，不新增独立常驻进程，不影响胶囊的焦点契约。

## 实现

- 新增 `src/ui/app/tray_icon.h/.cpp`：`QSystemTrayIcon` + `QMenu`，菜单项“打开设置”“重启语音服务”；左键单击/双击直接打开设置。
- 新增 `src/ui/app/desktop_badge.h/.cpp`：40×40 蓝色齿轮角标，`Qt::Tool | Frameless | StaysOnTop | WindowDoesNotAcceptFocus`，点击调用同一个 `VoiceSessionController::openSettings()`。
- `src/ui/app/main.cpp` 从 `QGuiApplication` 改为 `QApplication`，在非 `--snapshot` 模式创建 `TrayIcon` 和 `DesktopBadge`。
- `src/ui/CMakeLists.txt` 增加 `Qt6::Widgets`，加入两个新源文件，并显式关闭 `CMAKE_AUTOUIC`，避免 `ui_contract.h` 被误判为 `.ui` 文件。
- 两个入口都不持有会话状态，也不创建输入窗口；设置程序仍是独立进程。

## 验证结果

- `cmake --build build/ui --target voice-ui -j$(nproc)`：成功。
- `ctest --test-dir build/ui`：12/12 通过，总耗时 17.81 s。
- `voice-ui --demo --snapshot`：在临时 HOME/临时 `XDG_RUNTIME_DIR` 下渲染 760×150 PNG 正常，`QApplication` 改造没有破坏 QML 渲染。
- 真实桌面（Deepin 25 / X11 / 2560×1440）：
  - 自绘蓝色齿轮角标在屏幕右下角、dock 上方可见，位置 40×40，不抢占焦点。
  - 点击角标后 `voice-stack-settings` 成功启动，窗口标题“Voice Stack 设置”，680×720。
- 托盘项通过 `org.kde.StatusNotifierWatcher` 注册成功（`RegisteredStatusNotifierItems` 中出现对应的 `StatusNotifierItem`）。Deepin dock 会把托盘图标折进“展开”区，因此截图不能直接证明图标在首层可见；这正是补充常驻角标的原因。

## 已知限制

- 系统级安装仍受当前沙箱 `no_new_privileges` 限制，`sudo` 无法在本环境提权；需要用户在桌面终端执行 `./tools/install_voice_stack.sh --system`。安装前，系统服务 `/usr/local/bin/voice-ui` 仍是旧二进制，不会出现角标。
- 角标是 `WindowStaysOnTopHint`，按“常驻”需求设计；全屏视频/游戏场景可能希望隐藏，目前没有单独的开关。
- 托盘菜单目前只有“打开设置”“重启语音服务”，没有“退出语音输入”和状态详情，避免误触导致服务停止。

## 下一步

1. 用户在桌面终端执行系统级安装并 `systemctl --user daemon-reload && systemctl --user restart voice-stack-ui.service`。
2. 安装后确认 `/usr/local/bin/voice-ui`、`/usr/local/bin/voice-stack-settings` 与新二进制一致，并复核角标与托盘入口。
