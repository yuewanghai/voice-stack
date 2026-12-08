---
title: Voice Stack 设置 UI
date: 2026-12-08
status: implemented, system install pending user terminal
---

# Voice Stack 设置 UI

## 结论

已新增独立图形化设置程序 `voice-stack-settings`，覆盖当前产品化所需的基础配置：胶囊主题、API Key、Endpoint、运行状态自检、重启 UI 服务。设置程序是独立 Qt Quick 进程，不常驻、不和胶囊抢焦点；`OpenSettings` 错误动作已从“知道了”改为真正启动设置程序。

## 交互范围

| 能力 | 行为 |
| --- | --- |
| 主题 | 三选一：经典白、极简光带、极光玻璃；保存到 `~/.config/voice-stack/settings.json` |
| API Key | 掩码显示已有 Key；输入新 Key 覆盖，留空保留旧 Key |
| Endpoint | 编辑并校验 `ws://` / `wss://`，写回 `voice-ui.env` |
| 状态自检 | 调 `voice-stack-status`，显示 Fcitx5/addon/UI/socket/配置结果 |
| 重启 | 调 `systemctl --user restart voice-stack-ui.service`，随后自动自检 |
| 安全 | Key 不出 C++ 后端；环境文件 `QSaveFile` 原子写 + `chmod 0600` |

`voice-ui` 的主题优先级为：命令行 `--capsule-theme` > `VOICE_UI_CAPSULE_THEME` > `settings.json` > `classic`。

## 关键文件

- `src/ui/app/settings_main.cpp`：设置窗口入口与 `--snapshot`。
- `src/ui/settings/settings_controller.{h,cpp}`：配置读写、状态自检、服务重启。
- `src/ui/qml/Settings.qml`、`SettingsCard.qml`、`SettingsThemeCard.qml`、`SettingsField.qml`、`SettingsButton.qml`：无 Qt Quick Controls 依赖的浅色界面。
- `src/ui/tests/settings_controller_test.cpp`：主题/Key/Endpoint 与权限测试。
- `packaging/voice-stack-settings.desktop`、`tools/install_voice_stack.sh`：桌面入口与安装。

## 验证

```bash
cmake -S src/ui -B build/ui
cmake --build build/ui --target voice-stack-settings voice-ui -j
ctest --test-dir build/ui --output-on-failure
QT_QPA_PLATFORM=offscreen ./build/ui/voice-stack-settings --snapshot /tmp/vs-settings.png
```

结果：

- `ctest`：12/12 通过，总耗时约 17.7 s。
- 设置窗口离屏快照：680×720 PNG，主题卡片、Key 掩码、Endpoint、滚动条正常。
- 临时 HOME 验证：读取 `aurora` 主题与旧 Endpoint；保存后 `settings.json` 与 `voice-ui.env` 同步更新，环境文件保持 0600。
- 临时前缀安装：`/tmp/vs-settings-prefix/bin/voice-stack-settings` 可启动并出快照。
- `voice-ui --demo --snapshot` 在临时 HOME 下正确渲染 aurora 主题。

## 未完成

- 当前执行环境带 `no_new_privileges`，`sudo` 无法提权；系统级安装需要在用户桌面终端执行：

```bash
cd "/home/yuewanghai/Documents/Voice stack/work/vs300"
./tools/install_voice_stack.sh --system
```

- 设置 UI 还没有输入设备枚举与热键修改；这些不影响当前主题/Key/Endpoint/状态/重启主路径。托盘与右下角设置角标已另行落地，见 `docs/reports/tray-badge-2026-12-08.md`。
- GTK4 密码框敏感缺口仍在，属于 Fcitx5 GTK4 前端能力问题。
