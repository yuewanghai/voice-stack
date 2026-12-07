# voice-stack 2.0.4

Fcitx5 语音输入法的双库联合发行包：`audio-preprocessor`（VAD 预处理）+ `qwen-asr-core`（云端 ASR 会话核心）。两个 `.so` 独立加载、互不链接；包把**库、头文件、源码、文档**绑在同一个版本号上。

## 包内布局

```text
voice-stack-2.0.4/
├── VERSION                 # 产品版本 / 两库 ABI 版本 / SONAME
├── MANIFEST.sha256         # 全包校验和
├── README.md               # 本文件
├── CHANGELOG.md            # 2.0.4 发布记录
├── include/
│   ├── audio_preproc.h     # 14 符号，APX_ABI_VERSION=1，APX_VERSION="2.0.4"
│   └── qwen_asr.h          # 18 符号，QWEN_ASR_ABI_VERSION=1，QWEN_ASR_VERSION="2.0.4"
├── lib/
│   ├── libaudio_preprocessor.so.1（SONAME .so.1）+ .so 软链
│   ├── libqwen_asr.so.1（SONAME .so.1）+ .so 软链
│   └── libfvad.so          # WebRTC VAD 降级用，运行期 dlopen
├── docs/                   # 设计规范、测试方案、联调路线图、2.0.4 变更与核实（md + html）
│                         # docs/diagrams/ 绘图源码（4 张 svg，md 与 html 共用）
├── src/                    # 两库完整源码（不含 target）
├── examples/               # 两个 C 冒烟示例
└── scripts/verify.sh       # 一键自检：校验和 / 版本 / 符号 / SONAME / 可链接性
```

## 版本规则

1. **产品版本 2.0.4 与 ABI 版本分离**：两库 ABI 都仍是 1。本次只统一发版号与交付形态，没有结构体布局、枚举、函数签名变更，因此 **SONAME 保持 `.so.1`**。
2. `VERSION.product_version` = 两个 `Cargo.toml` 的 `version` = `apx_version()` / `qwen_asr_version()` = 头文件 `APX_VERSION` / `QWEN_ASR_VERSION`。
3. 头文件只认包内这一份；不要在宿主编译时混用系统里其他版本的 `audio_preproc.h` / `qwen_asr.h`。
4. 文档随包走，包外单独发送的文档必须标注所绑定 `product_version`。
5. **联合发版**：任一方有变更就整包升版，不允许只升单库；两库版本号出现分叉即视为打包失败（`build_bundle.sh` 会拒绝）。

## 宿主接入

```bash
# 编译期
gcc -I voice-stack-2.0.4/include app.c \
    -L voice-stack-2.0.4/lib -laudio_preprocessor -lqwen_asr -lm

# 运行期（或安装到 /usr/lib 后由 ldconfig 解析）
export LD_LIBRARY_PATH=/path/to/voice-stack-2.0.4/lib
```

- `libaudio_preprocessor.so.1` 运行期按 `$ORIGIN` 找同目录 `libfvad.so`；ORT 仍从系统 `libonnxruntime.so.1`（1.22.x）动态加载，找不到就降级 WebRTC/Energy，不影响库加载。
- 两个库无共享全局状态，加载顺序无关；建议先加载 core、再加载组件，便于宿主启动期就把 ASR 能力探明。
- 验收：`bash scripts/verify.sh`，退出码 0 才算包完整（含 12 份文档、4 张 svg、结构体尺寸与头文件宏一致性）。

## 文档索引

| 文档 | 内容 |
| --- | --- |
| `docs/audio-preprocessor-design.md/.html` | 组件设计规范 v2.4（契约、状态机、门控、降级、发布形态；含 §20.10–§20.11 修复记录） |
| `docs/qwen-asr-core-README.md` | ASR 核心能力、18 符号、统计出口、构建 |
| `docs/vad-asr-test-plan.md/.html` | 测试方案 v2.4（12 族用例、门禁 13 条；V-08 重建不等于 reset、V-09 `silence_hold_ms` 非独立参数） |
| `docs/vad-asr-integration-roadmap.md/.html` | 先联调后插件的执行路线（G1–G8、C1–C7） |
| `docs/audio-preprocessor-README.md` | 组件构建与配置项速查 |
| `docs/voice-stack-2.0.4-变更与核实.md/.html` | 2.0.4：`silence_hold_ms` 与 `speech_pad_ms` 的 API 级等价性核实、`ApxStats.struct_size` 契约更正 |
| `docs/voice-stack-2.0.3-变更与核实.md/.html` | 2.0.3 修的两个 P1 缺陷、5 处契约/文档收敛（历史件，文件名不随版本改） |
| `docs/voice-stack-2.0.2-评审核实与处置.md/.html` | 第二轮评审 16 项判据的核实结论、证据与处置（历史件，文件名不随版本改） |
