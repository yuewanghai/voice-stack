# src/ui — voice-stack 5.0 UI

本目录是 5.0 的 UI 实现。边界已经固定：`VoiceSessionController` 持有会话状态，独立 UI 进程持有 ASR/capture；Fcitx5 addon 只做薄 target broker，不直接持有 ASR。

当前主路径已接通：F8 → addon 捕获 `InputContext`/`TargetTicket` → Unix socket → UI → `BrokerTextDelivery` → addon `InputContext::commitString()`。Mock ASR + 真实 Fcitx5 + GTK 目标框的完整链路已在本机验证。

## 目录

```text
src/ui/
├── include/
│   ├── ui_contract.h          # SessionState / DeliveryOutcome / TargetTicket / UiError
│   ├── voice_backend.h        # ASR/capture 抽象
│   └── text_delivery.h        # 异步文本交付抽象
├── controller/
│   ├── voice_session_controller.h/.cpp
│   ├── mock_backend.h/.cpp
│   ├── mock_text_delivery.h/.cpp
│   └── asr_capture_backend.h/.cpp   # 可选，链接 libqwen_asr / libqwen_capture
├── broker/
│   ├── broker_protocol.h/.cpp       # Unix socket 行协议 + ticket JSON
│   ├── target_broker_server.h/.cpp  # UI 侧 QLocalServer
│   └── broker_text_delivery.h/.cpp  # ProtocolSink
├── fcitx5/
│   ├── voice_broker_addon.cpp       # F8 + InputContext + commitString
│   └── voicebroker.conf             # Fcitx5 addon 配置
├── qml/
│   ├── Main.qml
│   └── Capsule.qml
├── app/main.cpp                     # 参数、装配、HUD
├── tests/
│   ├── ui_contract_test.cpp         # 21 个契约测试
│   └── broker_test.cpp              # 7 个 broker 集成测试
└── CMakeLists.txt
```

## 构建与测试

```bash
cmake -S src/ui -B build/ui -DCMAKE_BUILD_TYPE=Debug
cmake --build build/ui -j4
ctest --test-dir build/ui --output-on-failure

# 无窗口冒烟
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo

# 渲染 HUD
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --demo --snapshot /tmp/voice-ui-hud.png

# 启动 broker，等待 Fcitx5 addon
QT_QPA_PLATFORM=offscreen ./build/ui/voice-ui --broker
```

`--demo` 在 0.6 s 模拟按下、4.2 s 模拟松开，便于观察 `Arming → Recording → Finalizing → Idle`。`--broker` 会创建 Unix socket；没有 addon 连接时不会用 mock target。

`--no-prearm` 关闭 Finalizing 期间的预开采集，用于 A/B。

## 快速松开再按的回归

`Finalizing` 中再按 F8 不再丢第二段：Controller 记 `PendingStart::AfterFinal`，按下即 `prearmSession()` 打开采集，旧 final 交付完成后才 `begin` ASR；`m_sessionTarget` 保证旧 final 只投旧窗口。用 broker 探针量化：

```bash
python3 tools/repress_probe.py --gap-ms 250 --runs 3
python3 tools/repress_probe.py --gap-ms 250 --runs 3 --no-prearm
```

探针会打印 `press1_to_recording_ms`、`release_to_finalizing_ms`、`finalizing_to_press2_ms`、`press2_to_recording_ms`、`release_to_recording2_ms`、`lost`、`prearm`。Mock 下 250 ms gap 的 press2 → Recording 中位约 124 ms；真实 ASR 下预开约 160 ms、不预开约 225 ms，冷启动约 365 ms，从松键到第二段 Recording 约 441 ms，`lost=false`。当前没有双 WebSocket/双并发 ASR 实现，探针不伪造双 WS 数字。

## 真实后端与真实 commit

CMake 默认尝试在 `src/asr/target/abi4/release` 与 `src/capture/target/release` 找 `libqwen_asr` / `libqwen_capture`。找到时编译 `AsrCaptureBackend`。

```bash
DASHSCOPE_API_KEY=... ./build/ui/voice-ui --real --broker
```

- `beginSession` 先 `capture_begin` 再 `dispatch(start)`；`endAndStop` 先 `capture_end` 再 `dispatch(stop)`。
- 采集流首次 `begin` 后保持常开：`end` 只停喂、收 tail，不关 PipeWire、不清 ring；下一次 `begin` 直接复用并 `seek_preroll`。默认 `preroll_ms=256`；512 仍可显式配置，但实测会把“按键前已开口 200 ms”场景的首字拖到约 500 ms。begin 时若 pre-roll 窗口全静音，采集层会直接退化为 0。
- 松键立即 `endAndStopWithTail(tail_ms)`；`Finalizing` 期间再按且距 release 小于 `tail_ms` 时，`beginSplit()` 在 press 点切分旧段：旧段仍在 ending 就 `endAndStopNow`，随后 `startSession(true)` 切到下一个 ABC 句柄。旧 final 按旧 `session_seq` 走后台交付，不阻塞新段。`G` 续接窗已删除；`hold<64ms` 的 rapid 新会话仍丢弃。press 切点在“第二段首字已出现在 press 之前”的场景会重复首字，见 `dist/boundary/press_cut_matrix.json`，切点结论待定。
- 锁屏隐私边界已提供 `qwen_capture_mark_preroll_floor`，UI 尚未接系统锁屏信号。
- `--real` 只替换 ASR/capture；文本交付由 `--broker` 决定。两者都开才是“真实 ASR + 真实 commit”。
- 若只要 mock 构建：`cmake -S src/ui -B build/ui-mock -DVOICE_UI_WITH_REAL_BACKEND=OFF`。

### 安装完整产品

系统级安装（所有用户可用，不需要 `FCITX_ADDON_DIRS`）：

```bash
./tools/install_voice_stack.sh --system
```

脚本会做五件事：

1. 通过 `sudo` 把 `voice-ui` 安装到 `/usr/local/bin`，运行库安装到 `/usr/local/lib/voice-stack`，安装后的 RUNPATH 为 `$ORIGIN/../lib/voice-stack`，不再依赖源码目录。
2. 安装 `voice-stack-ui` 包装器、`voice-stack-config`、`voice-stack-settings`、`voice-stack-status`、`voice-stack-diagnostics`、`voice-stack-autostart`。
3. 安装 systemd user unit `/usr/lib/systemd/user/voice-stack-ui.service`，`Restart=on-failure`；配置缺失时退出码 78，不进入重启循环。
4. 安装 XDG autostart `/etc/xdg/autostart/voice-stack-ui.desktop`，登录后自动拉起，不需要手工跑 UI。
5. 复用 `tools/install_fcitx_addon.sh --system` 安装系统级 addon。

每个用户首次使用执行：

```bash
voice-stack-config          # 终端配置，适合首次/无桌面环境
voice-stack-status
voice-stack-settings        # 图形化设置：主题、快捷键、Key、Endpoint、状态与重启
```

`voice-stack-config` 把 `DASHSCOPE_API_KEY` 和默认 `QWEN_ASR_ENDPOINT`（`wss://dashscope.aliyuncs.com/api-ws/v1/inference`）写到 `~/.config/voice-stack/voice-ui.env`，权限 600；不把 Key 写进系统目录。只配 Key 也能启动，UI 侧对空 endpoint 有同一个默认值。配置完成后会自动 `systemctl --user restart voice-stack-ui.service`（如果 systemd 可用）。

图形化设置 `voice-stack-settings` 写 `~/.config/voice-stack/settings.json`（主题与录音/设置快捷键）、写同一个 `voice-ui.env`（Key/Endpoint）、调用 `voice-stack-status` 与 `systemctl --user restart voice-stack-ui.service`。Key 只在 C++ 后端内存中保留，QML 只看到掩码；留空表示保留已有 Key。设置窗口不常驻，也不会和胶囊抢焦点；用 `QLockFile + QLocalServer` 保证同一用户只有一个设置窗口，重复启动会把已有窗口带到前台后退出。

`voice-ui` 常驻后只保留系统托盘入口（Deepin dock 的折叠区），菜单为“打开设置 / 重启语音服务”，左键单击或双击直接打开设置；不再创建桌面右下角浮动角标。托盘只是 `voice-stack-settings` 的启动入口，不持有会话状态。

默认快捷键为录音 `F8`、打开设置 `Control+Alt+V`，可在设置窗口内直接按键修改，保存后写入 `settings.json`；addon 在启动和 `hello_ack` 后读取该文件。字母/数字快捷键必须带 Ctrl、Alt 或 Super，F1–F24 可单独使用；录音键与设置键不能相同。

`voice-stack-status` 检查 `fcitx5`、`libvoicebroker.so` 是否加载、`voice-ui` 是否运行、broker socket 是否 `ESTAB`、配置文件是否存在；任一项失败返回非零。

`voice-stack-capslock-osd-guard` 是热键感知的 Caps Lock 守护：每 3 秒重读 `settings.json` 的 `recording_hotkey`，录音键为 `F13` 时把 keycode 66 收敛到 `~/.Xmodmap` 的 F13 映射（fcitx5 启动或切换布局会重设 X 键盘映射，漂移后实测 2 秒内恢复）；录音键是其他键（如 `Insert`、`F8`）时把 keycode 66 还原为 `Caps_Lock NoSymbol Caps_Lock`，保证物理 Caps Lock 仍能切换大小写，而不是变成只发 F13 的死键。在设置页切换录音键后无需重启守护，下一个轮询周期自动收敛。守护同时屏蔽 Deepin 的大写锁定 OSD。`voice-stack-status` 的 `caps` 一行在两种情况下都显示：录音键为 F13 时比对 `~/.Xmodmap` 期望值与实时值，其他录音键时检查实时映射首符号为 `Caps_Lock`；不符合时报 FAIL 并给出重启守护的动作。

`voice-stack-status --sessions [N]` 直接读会话流水，不跑健康检查。每条会话收口时（`completed`/`cancelled`/`focus_lost`/`failed`/`rapid`/`no_voice`/`dismissed`）都会往 `$XDG_RUNTIME_DIR/voice-stack/sessions.jsonl` 追加一条 `session_end`，带 `outcome`、`hold_ms`、`first_partial_ms`、`first_streaming_ms` 和按键计数；取消/失焦等不发 release 的路径按隐式配对处理，不会再让 `pairing_warn` 刷屏；文件只保留最近 32 条，写入走 `QSaveFile` 原子替换，进程被杀不会留下半行。打开 `VOICE_STACK_PROBE=1` 时同一条记录也会出现在 journal 的 `probe` 行里，`pairing_warn` 只进 journal、不进这个文件。

排查难以复现的问题时，运行 `voice-stack-diagnostics [输出.tar.gz]` 可生成脱敏诊断包；其中包含版本、服务状态、最近 24 小时用户服务日志、Fcitx 日志尾部和脱敏配置，不导出系统密钥环或 API Key 原文。

如果只想安装当前用户：

```bash
./tools/install_voice_stack.sh --user
```

用户级安装默认不装 addon；Fcitx5 不会自动搜索 `$HOME/.local/lib/fcitx5`，需要按下面的 `FCITX_ADDON_DIRS` 方式启动。系统级安装不需要这一步。

### 只安装 addon（旧路径）

```bash
./tools/install_fcitx_addon.sh --system
fcitx5-remote -e
sleep 2
fcitx5 -r -d
```

脚本会通过 `sudo` 写入 `/usr/lib/x86_64-linux-gnu/fcitx5` 和 `/usr/share/fcitx5/addon`，并备份旧 `.so`。这只会装 addon，不会装 UI、运行库和自启动；正常产品安装应优先用 `install_voice_stack.sh --system`。

用户级安装：

```bash
./tools/install_fcitx_addon.sh
```

Fcitx5 不会自动搜索 `$HOME/.local/lib/fcitx5`。手工启动等价于：

```bash
export FCITX_ADDON_DIRS="/usr/lib/x86_64-linux-gnu/fcitx5:$HOME/.local/lib/fcitx5"
fcitx5-remote -e
sleep 2
fcitx5 -r -d
```

`FCITX_ADDON_DIRS` 必须同时包含系统 addon 库目录和用户目录；只写用户目录会导致 `dbus`、`clipboard` 等系统 addon 加载失败。重启要用 `-r/--replace`；普通 `fcitx5 -d` 在已有实例仍占用 DBus 名时会卸载全部 addon。

Fcitx5 5.1.12 已验证能加载 `libvoicebroker.so`，日志出现 `voicebroker: connected to voice-stack UI`。F8 是默认热键；UI 不在线时 F8 原样放行，避免变成死键。X11 下 addon 在按下 F8 时从 `_NET_ACTIVE_WINDOW` / `_NET_WM_PID` 取真实 `window_id` 和 `pid`，写入 ticket；Wayland 下这两个字段仍为空，AT-SPI/Compositor 会按设计降级。

## 胶囊主题

- `classic`（默认）：白底细边、状态点、12 格电平。
- `ribbon`：磨砂白长胶囊、蓝青连续波形。
- `aurora`：浅色玻璃面、蓝紫渐变细边、状态圆环、微型频谱。
- 切换：默认读取 `~/.config/voice-stack/settings.json`；也可用 `voice-ui --capsule-theme ribbon` 或 `VOICE_UI_CAPSULE_THEME=aurora` 临时覆盖。优先级为命令行 > 环境变量 > 设置文件 > `classic`；非法值回退 `classic`。
- 三套主题都走 `Capsule.qml` 的同一个 `Loader`，共享 `voiceController` 和尺寸契约（正常 460×68，Error 540×92），不复制会话状态机。

## 当前边界

- `VoiceSessionController` 是唯一持有会话状态的对象；QML 只读属性和调 `Q_INVOKABLE`。
- 一个 ASR 句柄一个 writer；`end` 必须先于 `stop`。
- lease 1 s，finishing 6 s，300 s 墙钟；ticket TTL 330 s，比墙钟多 30 s。
- 快照按 `seq` 去重；`committed_tail` 按 `sid` 去重。
- `TextDelivery` 已异步化；实现必须回调恰好一次；`m_deliveryInFlight` 挡住重复重试。
- `BrokerTextDelivery` 800 ms 未收到 `commit_result` 返回 `OutcomeUnknown`，不自动重试。
- `OutcomeUnknown` 不自动重试、不自动复制；`SensitiveBlocked` 不复制。
- 胶囊 `Qt::WindowDoesNotAcceptFocus`，避免抢焦点导致 ticket 作废；窗口按胶囊/toast 动态 `setMask`，Idle 为 1×1，透明区域输入穿透。
- UI 用 `QLockFile` 单实例；第二个进程直接退出，不抢 broker socket。
- 会话中途失败统一走 `failSession()`：停表、`sessionActive=false`、进 Error、再 `cancel()`。
- 取消/焦点切换/错误复位先进 `Cancelling`，等 ASR `idle` 或 2 s 兜底再回 `Idle`；期间按 F8 记为 `PendingStart::AfterCancel`，松手则不重开。
- `m_deliveryInFlight` 时不接受取消：commit 已发出，不能撤回目标框里已写入的文字。
- `Arming/Recording` 时按 Esc 取消（addon 拦截并发送 `cancel`；空闲 Esc 原样放行）；胶囊不再显示鼠标“取消”入口。`OpenSettings` 现在会启动 `voice-stack-settings`，启动成功后关闭错误提示。
- addon 用 `SO_PEERCRED` 只接受同 uid；socket 权限 0600。
- X11 下 `pid/window_id` 已接通；AT-SPI 在真实桌面上已完成注入验收，但仍默认关闭，需显式 `VOICE_DELIVERY_ENABLE_ATSPI=1`。
- Compositor 仅在 `VOICE_DELIVERY_ENABLE_COMPOSITOR=1`、X11、`xdotool`、纯 ASCII 时启用；真实 Qt 目标已验收。
- 已知缺口：Fcitx5 GTK4 前端（如 `zenity --password`）不会上报 `PasswordOrSensitive`，addon 看到 `sensitive=0`，目前无法保证这类 GTK4 密码框被阻断；Qt5/Qt6 密码框会上报 `sensitive=1`。这属于前端能力缺口，不是交付路由的 `SensitiveBlocked` 逻辑问题。

未实现/未验收：Wayland/libei/Portal 注入、`voice-triggerd` 全局触发、每会话 nonce、GTK4 密码框敏感检测。X11、AT-SPI、Compositor、剪贴板兜底、Qt 密码框、设置 UI、托盘入口、设置单实例与可配置快捷键已验收；详见 `docs/reports/fcitx-delivery-acceptance-2026-12-08.md` 与 `docs/reports/tray-badge-2026-12-08.md`。
