---
title: 设置 UI：成功提示收敛、固定模型与系统密钥环
date: 2026-12-09
status: implemented, 系统级安装待用户终端执行
---

# 设置 UI：成功提示收敛、固定模型与系统密钥环

## 结论

本轮把三件已经确认的事落地了：

1. 录音成功提交不再弹 `commitString 已发送`，只在剪贴板兜底或失败时提示。
2. 设置页移除可编辑 Endpoint，固定展示唯一内置模型 `Qwen-Audio-3.1-ASR-Flash-Message`，旁边给出百炼控制台入口；底层仍保留 `QWEN_ASR_ENDPOINT` 覆盖能力。
3. API Key 优先写入系统 Secret Service（libsecret），密钥环不可用时回退到 0600 的本地 env；新增 `voice-stack-keyring` CLI，让设置程序、启动脚本和状态自检共用同一份密钥。

没有引入 QtKeychain。QtKeychain 在 Linux 上同样是 Secret Service 的封装，安全模型与直接调 libsecret 等价，但会多一个第三方源码/构建依赖。当前方案复用系统已有的 `libsecret-1` 和 `gnome-keyring`，成本更低，也没有异步 Job 带来的生命周期复杂度。

## 改动

| 位置 | 改动 |
| --- | --- |
| `src/ui/qml/Main.qml` | `onDeliveryEvent` 过滤 `Inserted` / `None`，成功路径不再弹 toast |
| `src/ui/fcitx5/voice_broker_addon.cpp` | 成功 detail 从 `commitString 已发送` 改为 `已插入`，仅用于日志 |
| `src/ui/qml/Settings.qml` | 删除 Endpoint 输入；加入内置模型卡片、控制台链接、存储位置与配置文件路径 |
| `src/ui/qml/SettingsField.qml` | 密码框增加“显示/隐藏”，不改动 Key 的 C++ 内存边界 |
| `src/ui/settings/settings_controller.*` | 删除公开 Endpoint 属性；保存时优先写密钥环，失败回退 env；新增 `keyStorageLabel`、`modelName`、`modelUrl` |
| `src/ui/secret/secret_store.*` | libsecret / Secret Service 的同步封装；schema `com.voicestack.ApiKey`，按 `USER` 隔离 |
| `src/ui/app/keyring_main.cpp` | `voice-stack-keyring get/has/set/clear/status`，供 shell 脚本调用 |
| `src/ui/app/main.cpp` | 直接启动 `--real` 时，如果 env 没有 Key，补读一次密钥环 |
| `tools/voice-stack-ui` | env 为空时从密钥环读取；两处都为空才返回 78 |
| `tools/voice-stack-config` | 优先写密钥环；失败回退 env；`--check` 同时识别两种来源 |
| `tools/voice-stack-status` | 配置检查识别密钥环，不把“env 为空但密钥环有 Key”误报为 FAIL |
| `src/ui/CMakeLists.txt` | 新增 `voice_secret` 静态库与 `voice-stack-keyring` 可执行文件；libsecret 可选，缺失时自动走 env 回退 |

## 密钥环行为

- 读取顺序：密钥环 → env → 空。密钥环里有 Key 时优先使用；env 只作为回退。
- 保存：先尝试 `secret_password_store_sync`。成功则把 env 中的 `DASHSCOPE_API_KEY` 写为空，只保留 Endpoint；失败则把 Key 写回 0600 env。
- 迁移是惰性的：打开设置不会改文件；第一次点“保存”时才把旧 env Key 搬进密钥环并清空 env。
- 多用户：Secret Service 本身按登录用户隔离；schema 里再带 `account=USER`，避免同一密钥环内的命名冲突。
- 构建回退：`VOICE_UI_WITH_KEYRING=OFF` 或系统没有 `libsecret-1` 时，所有路径都退回 env，功能不中断。

## 验证

```bash
cmake -S src/ui -B build/ui
cmake --build build/ui -j4
ctest --test-dir build/ui --output-on-failure
```

结果：

- 编译通过；`voice-ui`、`voice-stack-settings`、`voice-stack-keyring` 均生成。
- `ctest`：12/12 通过，总耗时约 18 s。
- `voice-stack-keyring status`：`available`；`set → get → clear → has` 往返成功，清理后 `has` 返回 1。
- 设置页 680×980 快照：模型卡片、控制台链接、Key 显示/隐藏、存储位置均正常。
- 临时前缀 `cmake --install ... --component ui`：产物包含 `voice-stack-keyring`。
- `ldd`：`voice-stack-keyring`、`voice-stack-settings`、`voice-ui` 均只依赖系统 `libsecret-1.so.0`，无缺失库。

![设置页](assets/settings-ui-keyring-2026-12-09.png)

## 未完成 / 需要用户终端执行

当前执行环境带 `no_new_privileges`，`sudo` 无法提权；系统级安装需要在用户桌面终端执行：

```bash
cd "/home/yuewanghai/Documents/Voice stack/work/vs300"
./tools/install_voice_stack.sh --system
systemctl --user daemon-reload
systemctl --user restart voice-stack-ui.service
/usr/local/bin/voice-stack-status
```

安装后首次使用：

```bash
voice-stack-config          # 写入密钥环；失败才回退 env
voice-stack-status
```

本轮没有做 P1 的“测试连接”和“快捷键保存即生效”改造；当前仍通过“保存并重启”让快捷键生效。
