//! 输入层（3.0 新增）：从麦克风字节流到 16 kHz 单声道块的规范化。
//!
//! 迁自 2.0.4 `audio-preprocessor`，但删掉全部本地 VAD 判决逻辑（§1 变更摘要）。
//! 当前已落地：下混与 soxr 重采样。块聚合 / RMS / 门控 / flush 编排在 M2 后续提交接入。

pub mod resample;

// ABI 通过 `input::resample::{downmix_to_mono, Resampler}` 使用这些类型。
