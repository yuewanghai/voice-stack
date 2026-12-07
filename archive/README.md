# archive/：已退出 4.0 主路径的历史模块

这里只存"以后可能想翻出来看，但 4.0 不再依赖"的东西。不是版本库，不参与 `verify.sh`。

## audio-preprocessor-2.0.4.tar.gz

- 来源：`src/audio-preprocessor/`（v2.0.4，2026-12 冻结快照）
- 体积：4.2 MB（含 `models/silero_vad.onnx` 2.2 MB 与 `dist/` 里已编好的 `.so`）
- SHA256：`dae2b51f002595699b6e0005a83d29272473235e75143e57f92f4405163bf20b`
- 对应设计文档：`docs/audio-preprocessor-design.md`（规范 v2.4）

### 为什么退出 4.0

它做三件事：重采样到 16 k、VAD 断句、RMS 与 ASR 分块聚合。4.0 把这三件各有归属：

| 它做的事 | 4.0 的归属 |
|---|---|
| 重采样到 16 k | `qwen-capture`（采集层），默认 vendored soxr HQ |
| RMS / 电平 | `qwen_asr` 的 `snapshot.level`（从 feed 的音频自己算） |
| 分块聚合 | `qwen_asr` 内部，帧长由 `dispatch(start).cfg.debug.uplink_frame_ms` 决定 |
| VAD 断句 | v3.0 已移除独立 VAD 模块，4.0 不恢复 |

留着它会多出一条"到底谁在降采样"的路径：采集层已经降到 16 k，它再降一次就是 16 k → 16 k 的空转重采样，多付一次滤波群延迟。所以 4.0 的依赖图里没有它。

### 仍在树内的引用

`examples/audio_preproc_smoke.c`、`examples/silence_hold_probe.c`、`scripts/verify.sh` 还引用 `apx_*`，那是 3.0 时代的样例与校验脚本，**本次没有动**（改它们会把 3.0.6 的回滚路径一并扯断）。等 3.0.6 包正式退役时再一起删。真实宿主路径（`demo/run.sh`）已经不碰它——这一点在决定归档前核过引用面。

### 怎么取回

```bash
cd "/home/yuewanghai/Documents/Voice stack/work/vs300"
mkdir -p /tmp/apx && tar -xzf archive/audio-preprocessor-2.0.4.tar.gz -C /tmp/apx
cd /tmp/apx/audio-preprocessor && cargo build --release   # 需要 1.90 工具链
```

注意它自带 `Cargo.lock` 与 `vendor/`，离线也能编；`silero` feature 默认开，依赖 `onnxruntime` 动态库，缺库时会退到 Energy 兜底。
