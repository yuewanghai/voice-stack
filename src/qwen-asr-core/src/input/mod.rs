//! 输入层（3.0 新增）：从麦克风字节流到 16 kHz 单声道块的规范化。
//!
//! 迁自 2.0.4 `audio-preprocessor`，但删掉全部本地 VAD 判决逻辑（§1 变更摘要）。
//! 当前已落地：下混与 soxr 重采样。块聚合 / RMS / 门控 / flush 编排在 M2 后续提交接入。

pub mod resample;

// 输入层门面：统一导出下混与重采样，供 ABI 的 feed_pcm_ex 使用。
pub use resample::{downmix_to_mono, Resampler};
