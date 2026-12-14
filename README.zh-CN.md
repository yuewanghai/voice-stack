# voice-stack 5.0 — Linux 语音输入法工程

[English](README.md)

`voice-stack` 是面向 Linux 桌面的实时语音输入法工程：PipeWire 采集 → 16 kHz 单声道音频 → Qwen-Audio-3.1-ASR-Flash 云端会话 → 快照流 → Fcitx 5 preedit / commit。

5.0 的目标不是新增识别功能，而是把 2.x–4.x 的工作树收敛为一个**单一活跃源码树**：版本用 git tag/branch 管理，旧模块与旧文档归档，接口、状态机、线程与验收口径有唯一权威文档。

## 当前状态

| 模块 | 状态 | 代码 |
| --- | --- | --- |
| ASR 会话核心 | 可用，4.1 + 两阶段租约 | `src/asr/` |
| PipeWire 采集层 | 可用 | `src/capture/` |
| Fcitx 5 UI | 可用 | `src/ui/`；Fcitx5 addon、胶囊、设置页、托盘，`docs/modules/ui.md` |
| 产品级端到端验收 | 已通过本机真实 Fcitx5；待 `.deb` 与多桌面复测 | `docs/product/voice-stack-5.0.md` |

- 产品版本：`5.0.0-alpha.13`
- ASR ABI：`qwen_asr` ABI 4，SONAME `libqwen_asr.so.4`
- 采集 ABI：`qwen_capture` ABI 4，SONAME `libqwen_capture.so.4`

## 界面截图

| 语音输入 | 语音服务 |
| --- | --- |
| ![语音输入设置](docs/screenshots/settings-voice-input.png) | ![语音服务设置](docs/screenshots/settings-voice-service.png) |
| **系统** | **关于** |
| ![系统设置](docs/screenshots/settings-system.png) | ![关于设置](docs/screenshots/settings-about.png) |

设置页采用四页侧栏、行式表单、页内快捷键与 API Key 编辑，以及固定保存栏。
截图最后更新于 `5.0.0-alpha13-7`，窗口尺寸 840×720（2026-12-12）；alpha13-8
至 alpha13-10 主要修改会话归属、有序交付、诊断与打包，未改变这些设置页布局。

## 目录

```text
vs300/
├── src/
│   ├── asr/                 # 云端 ASR 会话核心（C ABI + Rust）
│   ├── capture/             # PipeWire 采集、重采样、ring、喂帧
│   └── ui/                  # Fcitx 5 addon、胶囊、设置页与托盘
├── docs/
│   ├── modules/asr.md       # ASR 模块唯一权威文档
│   ├── modules/ui.md        # UI 工程与交互设计
│   ├── contracts/capture.md # 采集层契约
│   ├── product/             # 整体输入法、指标与验收
│   ├── adr/                 # 架构决策
│   ├── reference/           # 术语、构建与诊断
│   └── diagrams/            # 文档 SVG
├── tools/
│   ├── dev_probe/           # 真机探针、mock 云端
│   ├── simtest/             # 14 条状态机/参数矩阵
│   ├── resample_bench/      # soxr 基准
│   └── docs/                # 文档图生成器
├── tests/data/              # 固定语料
├── config/                  # local.env.example；真实密钥不进库
├── licenses/
└── archive/                 # 2.x–4.x 旧模块、旧文档、旧结果；只读
```

依赖方向是单向的：

```text
UI  ──调用──▶  capture（begin/end/set_active/stats）
 │                 │
 │                 └──feed_pcm──▶  asr
 └──dispatch ───────────────────▶  asr ──WS──▶  DashScope
                                   │
                                   └──snapshot_cb──▶  UI
```

UI 不直接操作 PipeWire，ASR 不知道采集层存在；采集层只把 ASR 句柄当裸指针使用，不持有其所有权。

## 构建

```bash
export PATH=$HOME/.cargo/bin:$PATH \
  RUSTUP_HOME=$HOME/.rustup CARGO_HOME=$HOME/.cargo \
  RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu

cd src/asr
CARGO_TARGET_DIR=target/abi4 cargo build --release --features abi-v4

cd ../capture
cargo build --release
ln -sf libqwen_capture.so target/release/libqwen_capture.so.4
```

依赖：Rust 1.90、`libpipewire-0.3-dev`、`libspa-0.2-dev`、C 编译器。ASR 不链接 PipeWire；采集层链接 PipeWire 并静态链入 vendored soxr。

云端密钥：

```bash
cp config/local.env.example config/local.env
# 编辑 config/local.env，填入 QWEN_ASR_API_KEY
```

`config/local.env` 已被 `.gitignore` 排除。不要把密钥写进源码、文档或命令行历史。

## 测试基线

| 套件 | 命令 | 基线 |
| --- | --- | --- |
| ASR 默认回归 | `cd src/asr && cargo test --release` | 97 passed / 3 ignored |
| ASR ABI 4 | `CARGO_TARGET_DIR=target/abi4 cargo test --release --features abi-v4` | 22 passed / 2 ignored |
| 采集层 | `cd src/capture && cargo test --release` | 20 unit + 8 integration passed；C 头/ABI 冒烟单独编译 |
| 模拟矩阵 | `bash tools/simtest/run_matrix.sh` | 14/14 |
| 真机探针 | `bash tools/dev_probe/run_real.sh 10 mock` | 需本机 PipeWire |

详细口径见 `docs/reference/build-and-diagnostics.md`。

## 文档

- ASR：`docs/modules/asr.md`
- 采集契约：`docs/contracts/capture.md`
- UI：`docs/modules/ui.md`
- 整体产品：`docs/product/voice-stack-5.0.md`
- 打包：`docs/reference/deb-packaging.md`
- 术语：`docs/reference/glossary.md`
- 决策记录：`docs/adr/`
- 历史材料：`archive/docs-pre-5.0/`，只读，不具当前效力

## 版本与分支

- `v4.1.1-baseline`：5.0 正规化前的最后工作树快照，用于回滚。
- `release/5.0`：5.0 发布线。
- `refactor/5.0-normalize`：本次目录与文档正规化工作分支。
- `v5.0.0-alpha.1`：目录、文档、测试收口后的预发布 tag。
- `v5.0.0`：UI 接入并完成端到端验收后再打。

版本规则：产品版本可以前进，ABI 版本不动就不改 SONAME。5.0 沿用 ASR ABI 4 与采集 ABI 4。
