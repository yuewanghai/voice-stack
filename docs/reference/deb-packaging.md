---
status: design
version: 5.0.0-alpha.1
verified_commit: b569e0b
scope: deb-packaging
---

# `.deb` 打包策略

**结论**：`.deb` 不是把 `install_voice_stack.sh` 包一层，而是把安装、服务、配置、升级、卸载的边界重新划清。包管理器管程序，用户管配置；root 不替用户启停服务；每个发行版单独构建。

本文是设计稿，尚未实现。当前安装脚本仍以 `/usr/local` 为目标，`.deb` 需要切换到 `/usr` 的 FHS 布局。

## 0. 六条原则

1. **一个 deb 不通吃所有发行版。** Qt、Fcitx5、Rust 版本在 Deepin 25、Debian 12、Ubuntu 24.04 之间不一致，必须在目标发行版的干净环境里分别构建。
2. **不打包 Qt。** Qt 动态链接目标发行版；只打包 `libqwen_asr.so.4`、`libqwen_capture.so.4` 这两个私有 Rust 库。
3. **不在 postinst 里碰用户 session。** `systemctl --user` 由用户登录后的 autostart 或用户自己执行；root 安装脚本不能假装能管理所有用户的服务。
4. **API Key 不进 deb。** 首次使用走 `voice-stack-config` 或设置页；优先系统密钥环，失败回退 0600 文件。
5. **升级不杀进程，卸载不删用户数据。** 包管理器只管理包文件；用户配置、密钥环条目、正在运行的会话不由 root 强行清理。
6. **先做 Deepin 25 的干净包，再复制到 Debian/Ubuntu。** 不要一开始就追求“通用 deb”。

## 1. 支持矩阵与版本策略

| 目标 | 定位 | Qt | Fcitx5 | Rust | 备注 |
| --- | --- | --- | --- | --- | --- |
| Deepin 25 crimson | 首个目标 | 6.8 | 5.1.12 | rustup 1.92 构建 | 当前开发机，先验收 |
| Debian 12 | 第二个目标 | 6.4 | 以目标仓库为准 | rustup 1.92 构建 | addon 的 `core:` 版本要按目标改 |
| Ubuntu 24.04 | 第三个目标 | 6.4 | 以目标仓库为准 | rustup 1.92 构建 | 与 Debian 类似，单独构建 |
| Ubuntu 22.04 | 暂不作为首个目标 | 6.2 | 以目标仓库为准 | 单独评估 | `qt_standard_project_setup` 等 CMake API 可能不够 |

版本用 Debian 语义：`5.0.0~alpha1-1`。

- `~` 让 `5.0.0` 正式版能正常升级；不要写 `5.0.0-alpha1`，连字符会被当成 Debian revision。
- Debian revision 可带发行版后缀，例如 `5.0.0~alpha1-1deepin1`；排序上高于 `-1`，适合发行版补丁。
- `voicebroker.conf` 里的 `Version=5.0.0-alpha.1` 和 `core:5.1.12` 不能手写死；构建时从包版本与目标 Fcitx5 版本生成。

## 2. 包边界：先一个包，别过度拆

alpha 阶段建议只做 `voice-stack` 一个二进制包，包含 UI、设置、密钥环、私有运行库、Fcitx5 addon、systemd user unit、autostart、桌面入口。

等 IBus、本地 ASR 真正落地后再拆：

| 未来包 | 内容 | 拆分理由 |
| --- | --- | --- |
| `voice-stack` | 核心 UI、设置、密钥环、运行库 | 所有前端共用 |
| `voice-stack-fcitx5` | addon + `voicebroker.conf` | Fcitx5 专属，IBus 用户不需要 |
| `voice-stack-ibus` | IBus engine | 另一个输入法框架 |
| `voice-stack-local-asr` | 本地模型与回退 | 模型体积大，按需安装 |

现在拆太细，安装组合、依赖关系和升级路径都会变复杂；alpha 先用单包把主路径跑通。

## 3. 文件系统布局

现有脚本装到 `/usr/local`，deb 不能继续这样。`/usr/local/bin` 在 PATH 中优先于 `/usr/bin`，旧安装会遮蔽新包；lintian 也会对 `/usr/local` 下的包文件报错。

| 现有安装项 | deb 路径 | 说明 |
| --- | --- | --- |
| `/usr/local/bin/voice-ui` | `/usr/lib/voice-stack/voice-ui` | 真实二进制，避免通用名冲突 |
| `/usr/local/bin/voice-stack-ui` | `/usr/bin/voice-stack-ui` | 公开入口/wrapper；service 用它 |
| `voice-stack-config` 等脚本 | `/usr/bin/voice-stack-*` | 统一 `voice-stack-` 前缀 |
| `libqwen_asr.so.4` | `/usr/lib/voice-stack/` | 私有 Rust 库 |
| `libqwen_capture.so.4` | `/usr/lib/voice-stack/` | 私有 Rust 库，链接 PipeWire |
| `libvoicebroker.so` | `/usr/lib/${DEB_HOST_MULTIARCH}/fcitx5/` | 必须用 multiarch 路径，不能硬编码 `x86_64-linux-gnu` |
| `voicebroker.conf` | `/usr/share/fcitx5/addon/` | Fcitx5 自动发现 |
| `voice-stack-ui.service` | `/usr/lib/systemd/user/` | 用户级 unit |
| autostart desktop | `/etc/xdg/autostart/` | 所有用户登录后拉起 |
| 设置/配置 desktop | `/usr/share/applications/` | 用户可见入口 |
| 文档/许可证 | `/usr/share/doc/voice-stack/` | `copyright`、changelog、示例配置 |

**RPATH/RUNPATH**：

- 真实 `voice-ui` 在 `/usr/lib/voice-stack/` 时，私有库可以在同目录或 `../lib/voice-stack`；建议统一放 `/usr/lib/voice-stack/`，用 `$ORIGIN`。
- 如果 `voice-ui` 留在 `/usr/bin`，用 `$ORIGIN/../lib/voice-stack`。当前 CMake 已经是这个规则。
- 不要保留构建树的绝对 RPATH；用 `readelf -d` 检查，确保是 `RUNPATH` 而不是旧的 `RPATH`。

**命名**：`voice-ui` 太通用，建议公开二进制统一 `voice-stack-` 前缀。如果移动真实二进制，`voice-stack-ui` wrapper 的 `SELF_DIR` 逻辑要同步改，`voice-stack-status` 里的 `pgrep -x voice-ui` 也要跟着改。

## 4. 依赖策略

`debian/control` 用 `${shlibs:Depends}`、`${misc:Depends}`，不要手写 Qt 小版本。额外补：

```text
Depends: ${shlibs:Depends}, ${misc:Depends},
         fcitx5 (>= 5.1.12),
         qml6-module-qtquick
Recommends: pipewire, gnome-keyring | kwalletmanager
```

- `fcitx5`：addon 运行必需；版本下限按目标发行版调整，不能拿 Deepin 25 的 5.1.12 硬套 Debian 12。
- `qml6-module-qtquick`：QML 运行时模块，`shlibs` 抓不到。
- `pipewire`：采集依赖 PipeWire 守护进程；用 `Recommends`，避免无桌面/兼容层环境被硬卡。
- `libsecret-1-0`：由 `shlibs` 带出；Secret Service 不可用时已有 0600 文件回退，不要硬依赖某个钥匙串实现。
- 不打包 Qt、不打包 Fcitx5；`libqwen_asr.so.4`、`libqwen_capture.so.4` 作为私有库随包分发。

如果 `dpkg-shlibdeps` 找不到私有库，用：

```make
override_dh_shlibdeps:
	dh_shlibdeps -- -l$(CURDIR)/debian/voice-stack/usr/lib/voice-stack
```

## 5. 构建策略

```mermaid
flowchart LR
  SRC["源码<br/>Cargo.lock + vendor"] --> BUILD["目标发行版干净容器/chroot"]
  BUILD --> DEB["voice-stack_5.0.0~alpha1-1_amd64.deb"]
  DEB --> LINT["lintian + dpkg -c"]
  LINT --> REPO["apt 仓库 / GPG 签名"]
  REPO --> USER["用户 apt 安装"]
  USER --> CFG["voice-stack-config / 密钥环"]
  USER --> SVC["systemd --user / autostart"]
  SVC --> ADDON["Fcitx5 addon"]
```

**构建环境**

- 每个目标发行版一个干净容器/chroot；用 `dpkg-buildpackage -us -uc -b` 或 `sbuild`。
- `SOURCE_DATE_EPOCH` 固定，保证可复现；`DEB_BUILD_OPTIONS=reproducible=yes`。
- 用目标发行版的 Qt/Fcitx5/PipeWire/libsecret 头文件，不要用开发机的 Qt 6.8 交叉构建。
- 构建依赖至少：`debhelper-compat (= 13)`、`cmake`、`ninja-build`、`g++`、`pkg-config`、`qt6-base-dev`、`qt6-declarative-dev`、`libfcitx5core-dev`、`libpipewire-0.3-dev`、`libspa-0.2-dev`、`libsecret-1-dev`、`libx11-dev`、`libxcb1-dev`。

**Rust**

- 提交 `Cargo.lock`；`cargo vendor` 后 `.cargo/config.toml` 指向 vendor 目录；构建时 `CARGO_NET_OFFLINE=true`。
- 目标 shell 里 `PATH=$HOME/.cargo/bin:$PATH`，`rustup` 1.92；系统 rustc 1.81 不满足 `rust-version = 1.85`。
- ASR 必须带 ABI4：`CARGO_TARGET_DIR=target/abi4 cargo build --release --offline --features abi-v4`。
- 采集：`cargo build --release --offline`；按 SONAME 生成 `libqwen_capture.so.4` 软链。

**CMake**

```bash
cmake -S src/ui -B build/ui \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build/ui --target voice-ui voice-stack-settings voice-stack-keyring voicebroker
DESTDIR="$PWD/debian/voice-stack" cmake --install build/ui --prefix /usr --component ui
DESTDIR="$PWD/debian/voice-stack" cmake --install build/ui --prefix /usr --component addon
```

安装后 strip；`dh_strip` 默认处理。`dh_missing --fail-missing` 防止漏装。

## 6. systemd、autostart 与首启

**unit 放 `/usr/lib/systemd/user/`，但 postinst 不要 enable/start。** root 看不到每个用户的 `XDG_RUNTIME_DIR`，`systemctl --user` 在 root 下会失败或落到错误的总线。

首启链路：

1. 用户登录桌面。
2. `/etc/xdg/autostart/voice-stack-ui.desktop` 调 `/usr/bin/voice-stack-autostart`。
3. 该脚本检查配置；有 Key 则 `systemctl --user daemon-reload` + `start`；没有则 `notify-send` 提示，退出 0。
4. 没有 systemd user session 时，脚本 fallback 到直接 `exec voice-stack-ui`。

service 保留现有契约：

```ini
[Unit]
Description=Voice Stack UI
After=graphical-session.target
PartOf=graphical-session.target

[Service]
Type=simple
EnvironmentFile=-%h/.config/voice-stack/voice-ui.env
ExecStart=/usr/bin/voice-stack-ui
Restart=on-failure
RestartSec=2
SuccessExitStatus=78
KillMode=control-group

[Install]
WantedBy=default.target
```

- `SuccessExitStatus=78` 让“未配置 Key”不被 systemd 反复重启。
- `KillMode=control-group` 确保 UI 退出时子进程一起收掉。
- 低风险 hardening 可以加 `NoNewPrivileges=yes`、`PrivateTmp=yes`、`ProtectSystem=full`、`RestrictSUIDSGID=yes`；不要一上来 `ProtectHome=strict`，会读不到配置/密钥环。
- Fcitx5 addon 不会被自动重载。安装或升级后要提示“重启 Fcitx5 或重新登录”；设置页/`voice-stack-setup` 应检测 addon 是否真的映射进 Fcitx5，而不是假设已加载。

## 7. 配置与密钥

- **不使用 debconf 问 API Key。** deb 是系统级安装，Key 是每个用户自己的；root 代填会带来权限和隐私问题。
- 包只提供 `/usr/share/doc/voice-stack/examples/voice-ui.env.example`，不含真实 Key。
- 首次使用：`voice-stack-config` 或设置页；优先 `voice-stack-keyring set`，失败回退 `~/.config/voice-stack/voice-ui.env`，目录 700、文件 600。
- `EnvironmentFile=-%h/.config/voice-stack/voice-ui.env` 里的 `-` 表示可选；service 不会因为文件不存在而启动失败。
- 包不修改用户的 Fcitx5 输入法配置、不自动设为默认输入法、不写用户 home。

## 8. 迁移、升级、卸载

**迁移旧 `/usr/local` 安装**

- `.deb` 安装前检测 `/usr/local/bin/voice-ui`、`/usr/local/bin/voice-stack-ui`、`/usr/local/lib/voice-stack`、旧 user unit。
- `/usr/local/bin` 在 PATH 中优先，旧 wrapper 会遮蔽新包；必须做一次 `voice-stack-migrate`：停旧服务、备份配置、确认后删除旧文件，再启动新服务。
- 不要静默删除；用户可能还在用旧版本。

**升级**

- 包管理器不能替所有用户重启 session；升级后提示“重新登录或 `systemctl --user restart voice-stack-ui`”。
- 提供 `voice-stack-upgrade` 小脚本，检测当前用户 session 并重启自己的服务；不要 `pkill` 所有用户。
- addon 升级后旧 `.so` 可能仍在 Fcitx5 内存里；提示重启 Fcitx5。

**卸载 / purge**

- `remove` 删除二进制、库、addon、unit、autostart、desktop。
- `purge` 额外删除包生成的 `/etc` 配置（如果有）；**不删除** `~/.config/voice-stack`、密钥环条目、用户历史。
- 卸载后提示重启 Fcitx5；不要强杀用户进程。

## 9. 验收矩阵

| 场景 | 预期 |
| --- | --- |
| 干净机器 `apt install ./voice-stack_*.deb` | 依赖自动解析，无手工 `systemctl` 步骤 |
| 无 API Key 首次登录 | autostart 提示配置，不反复重启，不崩溃 |
| 密钥环可用 | Key 写入密钥环，配置文件为空/600 |
| 密钥环锁定/不可用 | 回退 0600 文件，状态页明确提示 |
| Fcitx5 重启后 | addon 已加载，F8 可用，`voice-stack-status` 全 OK |
| 多用户 | 每个用户独立配置、独立 user service，互不影响 |
| 升级 | 旧进程不被 root 强杀；提示重新登录/重启 |
| 卸载 | 包文件清理，用户配置保留，无残留 socket/进程 |
| 旧 `/usr/local` 迁移 | 旧路径不再遮蔽新包，配置保留 |
| `lintian` | 无 error；warning 有解释 |

## 10. 发布工程

- `debian/changelog`、`debian/copyright`、`debian/control`、`debian/rules`、`debian/install`、`debian/voice-stack-ui.service`、`debian/voice-stack-ui.desktop` 全部进仓库。
- `licenses/` 与 vendored soxr、Rust crates 的许可证要进 `debian/copyright`；`lintian` 会查。
- 至少补 `voice-stack(1)`、`voice-stack-config(1)`、`voice-stack-status(1)` 三个 man page；没有 man page 的 lintian warning 可以暂时接受，但不要长期留着。
- 如果只给测试者一个 `.deb`，`apt install ./file.deb` 可用；如果要自动更新，建 apt 仓库（`reprepro`/`aptly`），签 `Release`，给 GPG key。
- CI 矩阵：Deepin 25、Debian 12、Ubuntu 24.04 各构建一次；每次跑 `lintian`、`dpkg -c`、干净 VM 安装/卸载。

## 11. 明确不做

- 不把 Qt 或 Fcitx5 打进包。
- 不做一个“所有发行版通用”的 deb。
- 不在 postinst 里 `systemctl --user enable/start`。
- 不在 deb 里写 API Key、不自动注册模型、不发起网络请求。
- 不自动修改用户的 Fcitx5 配置或默认输入法。
- 不在卸载时删除用户配置、密钥环、历史数据。

## 12. 待决问题

1. 首个正式支持目标是否只锁 Deepin 25，Debian/Ubuntu 作为“实验包”？
2. 现在是否就拆 `voice-stack-fcitx5`，还是 alpha 继续单包？
3. 是否接受把真实 `voice-ui` 移到 `/usr/lib/voice-stack/`，公开入口统一 `voice-stack-ui`？
4. 是否自建 apt 仓库，还是先只发 `.deb` 给测试者？
5. 密钥环不可用时，是否允许 0600 文件回退长期存在，还是在设置页强制提醒？

## 13. 最小 deb 目录骨架

```text
debian/
├── changelog
├── control
├── copyright
├── rules
├── install
├── voice-stack-ui.service
├── voice-stack-ui.desktop
└── source/
    └── format
```

`debian/install` 示例：

```text
usr/bin/voice-stack-ui
usr/bin/voice-stack-config
usr/bin/voice-stack-status
usr/bin/voice-stack-autostart
usr/bin/voice-stack-settings
usr/bin/voice-stack-keyring
usr/lib/voice-stack/voice-ui
usr/lib/voice-stack/libqwen_asr.so.4
usr/lib/voice-stack/libqwen_capture.so.4
usr/lib/*/fcitx5/libvoicebroker.so
usr/share/fcitx5/addon/voicebroker.conf
usr/lib/systemd/user/voice-stack-ui.service
etc/xdg/autostart/voice-stack-ui.desktop
usr/share/applications/voice-stack-config.desktop
usr/share/applications/voice-stack-settings.desktop
```

> 说明：本文只定义策略与边界，不包含完整 `debian/` 实现。真正落地时，先在 Deepin 25 的干净环境做一版，跑通安装、首启、Fcitx5 重载、升级、卸载，再复制到其他发行版。
