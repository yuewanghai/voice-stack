# Fcitx5 交付链路补充验收报告

日期：2026-12-08  
环境：Deepin 25 / X11 / Fcitx5 5.1.12 / Qt 6.8.0  
范围：AT-SPI、Compositor、真实 TargetUnavailable、敏感输入框、系统级 addon 加载

## 结论

除 GTK4 密码框外，已实现的交付路径均完成真实验收。AT-SPI、Compositor、剪贴板兜底和 Qt6 密码框阻断都有目标侧回读证据，不是只看 UI 日志。系统级 addon 的“无环境变量加载”机制已跑通，但当前系统目录里的 `libvoicebroker.so` 还是旧二进制，需要用 `--system` 脚本更新到本轮构建。

## 验收矩阵

| 场景 | 结果 | 证据 |
|---|---|---|
| AT-SPI 真实注入 | 通过 | UI `delivery Inserted AT-SPI 光标处插入`；目标剪贴板回读 `你好，这是语音输入的测试文本。` |
| Compositor 真实注入 | 通过 | UI `delivery Inserted xdotool type 完成`；目标文件回读 `hello voice delivery` |
| 真实 Fcitx5 commit 失败 → 剪贴板 | 通过 | addon 强制 `TargetUnavailable`；UI `ProtocolSink 3 → ClipboardSink 2 → CopiedFallback`；剪贴板回读完整文本 |
| Qt6 密码框敏感阻断 | 通过 | addon `sensitive=1`；UI `SensitiveBlocked`；无 `committed`；剪贴板仍为 `SENTINEL` |
| 假 ticket 敏感阻断 | 通过 | `commit_count=0`；UI `SensitiveBlocked` |
| GTK4 `zenity --password` | 失败 | addon `sensitive=0`，随后 `committed15chars`，文本被写入密码框 |
| 系统级 addon 无环境变量加载 | 机制通过 | 不带 `FCITX_ADDON_DIRS` 启动，`Loaded addon voicebroker` + `connected` + F8 `committed15chars` |
| 全量回归 | 通过 | `ctest` 11/11，17.85 s |

## 关键发现：GTK4 密码框未上报敏感

同一套 addon 和 UI：

- Qt6 `QLineEdit::Password`：`sensitive=1`，`SensitiveBlocked`，剪贴板未被污染。
- GTK4 `zenity --password`：`sensitive=0`，`committed15chars`，文本实际进入密码框。

进一步检查：

- `zenity` 4.0.2 链接的是 `libgtk-4.so.1`。
- Fcitx5 GTK4 前端模块存在 `gtk_text_get_visibility`、`notify::input-purpose`、`fcitx_g_client_set_capability` 相关符号，但在这个密码框上没有把 `PasswordOrSensitive` 传到 addon。
- AT-SPI 侧普通输入框和密码框的 `role` 都是 `text`（枚举 61），默认文本属性也没有可用的 password 标记，不能靠 AT-SPI 属性可靠补救。

结论：这是 Fcitx5 GTK4 前端的敏感能力缺口，不是 `BrokerTextDelivery` / `DeliveryRouter` 的 `SensitiveBlocked` 逻辑问题。Qt5/Qt6 路径已阻断；GTK4 路径目前无法保证。

## 系统级安装

`tools/install_fcitx_addon.sh` 已增加 `--system`：

```bash
./tools/install_fcitx_addon.sh --system
fcitx5-remote -e
sleep 2
fcitx5 -r -d
```

写入：

- `/usr/lib/x86_64-linux-gnu/fcitx5/libvoicebroker.so`
- `/usr/share/fcitx5/addon/voicebroker.conf`

系统级安装后不需要 `FCITX_ADDON_DIRS`，所有用户可用。本次已用**现有**系统级 addon 验证加载和 F8 提交；但系统文件 sha256 为 `46debbf...`，本轮构建为 `786ce44...`，需要用 `--system` 更新，更新动作需要 root 授权，当前 agent shell 被 `NoNewPrivs` 限制，无法直接 sudo。

## 当前边界

- Wayland/libei/Portal 注入未验收：当前是 X11 会话；Compositor 在 `XDG_SESSION_TYPE=wayland` 时直接不可用。
- `voice-triggerd` 全局触发未实现。
- AT-SPI 依赖 `org.a11y.Bus`；当前桌面可用，但无可访问性总线的精简桌面需要降级。
- 真实 `TargetUnavailable` 本次由 addon 环境开关强制触发，不是“目标窗口在 commit 前被销毁”的有机场景；链路本身是真实 addon → 真实 UI → 真实剪贴板。
- GTK4 密码框敏感缺口未修复，建议单独立项，优先评估 Fcitx5 GTK4 前端补丁或独立的敏感目标探测。

## 建议下一步

1. 用 `--system` 更新系统 addon，并检查 `sha256` 与 `build/ui/libvoicebroker.so` 一致。
2. 决定 GTK4 密码框缺口是否在本项目内修：可选“补 Fcitx5 GTK4 前端”或“接受为已知限制并在 UI 提示”。
3. Wayland 验收需要真实 Wayland 会话；在此之前不要把 Wayland 标为已支持。
