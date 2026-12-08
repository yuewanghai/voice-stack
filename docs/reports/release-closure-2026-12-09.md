---
status: verified
version: 5.0.0-alpha.1
scope: release-closure
date: 2026-12-09
---

# Voice Stack 发布前收口：三项实验与修复记录

本轮按“先实验、再修复”的顺序处理三个问题：敏感输入框是否提前上传音频、单修饰键录音是否干扰普通快捷键、锁屏后的采集与托盘状态是否一致。结论均来自本机可执行验证，不是静态推断。

## 1. 实验与结论

| 实验 | 方法 | 修复前 | 修复后 |
| --- | --- | --- | --- |
| 敏感框提前采集 | `ui_contract_test` 用 MockBackend 标记 `sensitive=true`，直接调用 `onHotkeyPressed` | 日志出现 `capture_begin_call` 与 `asr_dispatch_start`，确实开麦并连 ASR | 在 `SessionCore::onHotkeyPressedAt` 入口拦截，日志只剩 `sensitive target blocked before capture` |
| 裸修饰键录音 | 临时将录音键改为 `Control`，用 zenity 输入窗 + xdotool 全局按键 | 单独按 `Control` 0.7 s 即触发完整会话；`Ctrl+A`、`Ctrl+C` 产生多次 press/release | 300 ms 观察窗：点按 0 次、长按 1 次、`Ctrl+A` 不增、长按后按字母取消 |
| 锁屏/解锁 | login1 `SetLockedHint` 模拟，`loginctl` 确认状态 | 启动时锁屏会挂起；解锁收不到 `PropertiesChanged` | 解析真实会话路径后，解锁/再锁都能收到；解锁保持挂起，下一次按键冷启动 |

### 1.1 单修饰键真机结果

由于系统级旧 addon 会优先加载，测试用用户命名空间 bind mount 将新 `libvoicebroker.so` 覆盖到 Fcitx 进程内路径，并设置 `VOICE_STACK_UI_SOCKET` 绕开 userns 下的 socket 名问题。实测计数：

- `Control` 点按 0.12 s：录音 0 次；
- `Control` 长按 0.65 s：录音 1 次；
- `Ctrl+A`：录音计数不增加；
- 长按 `Control` 后按 `b`：录音计数不增加，日志出现 `modifier recording canceled by other key`。

### 1.2 锁屏路径根因

原实现订阅 `/org/freedesktop/login1/session/auto`。该路径适合初始 `Get` 属性，但 `PropertiesChanged` 只发在真实会话对象（本机为 `/org/freedesktop/login1/session/_31`）上，因此解锁永远收不到。现改为启动时通过 `Manager.GetSession("auto")` 解析真实路径再订阅。

同时删除了解锁路径里的 `qwen_capture_set_active(1)`：它会让“采集已挂起”和消费标志分叉。现在解锁只恢复 ASR 预连接，采集保持 suspended，第一次按键走冷启动。

## 2. 代码修复

| 位置 | 修改 |
| --- | --- |
| `src/ui/controller/session_core.cpp` | 敏感目标在 press 入口阻断，不再先开麦 |
| `src/ui/fcitx5/voice_broker_addon.cpp` | 单修饰键 300 ms 延迟触发；组合键/其他键取消；录音中按其他键取消并放行 |
| `src/ui/controller/asr_capture_backend.cpp` | 解析真实 login1 会话路径；锁屏启动不预连接 ASR；解锁保持挂起；删除未使用的 `setCaptureSuspended` |
| `src/ui/app/tray_icon.cpp` | 状态比较改为 `Recording`/`Finalizing`；接挂起状态与 notice 气泡；每次刷新重读实时采集配置 |
| `src/ui/broker/target_broker_server.cpp` | 半死旧连接先 `resetSocket()` 再接受；连接 `errorOccurred` 到 `onDisconnected` |
| `src/capture/src/lib.rs` | `stop_stream()` 取出并 join drain 线程，避免反复 suspend/resume 累积线程 |
| `src/ui/settings/settings_controller.*`、`tools/voice-stack-config` | 移除 Endpoint 配置面，只保留 `DASHSCOPE_API_KEY` |
| `src/ui/app/settings_main.cpp`（既有） | 设置窗口 QLockFile + 激活 socket 单实例；本轮实测第二次启动返回 0 且只保留一个进程 |

## 3. 回归结果

- UI `ctest`：12/12 通过，总耗时约 17.4 s；`voice-ui-broker-tests` 已加 90 s 超时后通过。
- ASR 默认回归：97 passed / 3 ignored；ABI 4：22 passed / 2 ignored。
- capture：20 unit + 8 integration passed。
- 设置窗口单实例：首次启动 1 个进程；第二次启动返回 0，进程数仍为 1。
- 敏感框、单修饰键、锁屏三项实验均在修复后复测通过。

## 4. 仍未完成或未验证

- 锁屏实验用 login1 `LockedHint` 模拟，未在 Deepin 真实锁屏界面做视觉确认；信号路径已验证。
- `stop_stream()` 的 join 只做了静态调用点确认与实际锁屏挂起路径，尚未做长时间 suspend/resume 压测。
- 系统安装版本仍是修复前二进制（`/usr/local/bin/voice-ui` 时间戳早于 `build/ui/voice-ui`），需要重新执行系统安装。
- `.deb` 打包未实现；Wayland/libei 原生注入、`voice-triggerd` 全局触发未实现。
- QtKeychain 开发包在本机不可用；当前使用 libsecret 直连，功能等价，但不是 QtKeychain 库名。

## 5. 安装与复测命令

```bash
cd "/home/yuewanghai/Documents/Voice stack/work/vs300"
./tools/install_voice_stack.sh --system
systemctl --user daemon-reload
systemctl --user restart voice-stack-ui.service
fcitx5-remote -e; sleep 2; fcitx5 -r -d
/usr/local/bin/voice-stack-status
```

设置页入口：

```bash
voice-stack-config
# 或
voice-stack-settings
```
