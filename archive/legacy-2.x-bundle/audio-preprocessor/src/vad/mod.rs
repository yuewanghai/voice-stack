//! VAD 后端（对应设计规范 §6、§4.1）
//!
//! 本期代码交付三种实现：
//! - `Silero`：ONNX Runtime 运行期探针（`dlopen libonnxruntime.so.1.22`）。探针失败即
//!   不可用，不允许把"没加载到 ORT"伪装成可用。
//! - `Webrtc`：libfvad 运行期探针（`dlopen libfvad.so`），320 样本 / 20 ms。
//! - `Energy`：内置兜底，**非规范后端**，仅在探测失败且策略允许时启用；必须在
//!   日志与 `ApxBuildInfo` 中显式标记，不得冒充 Silero/WebRTC。

pub mod energy;
pub mod probe;
pub mod webrtc;

#[cfg(feature = "silero")]
pub mod silero;

pub use energy::EnergyVad;
pub use webrtc::WebrtcVad;
#[cfg(feature = "silero")]
pub use silero::SileroVad;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Backend {
    Silero,
    Webrtc,
    /// 非规范兜底，仅当 Silero/WebRTC 都不可用
    Energy,
}

impl Backend {
    pub fn as_i32(self) -> i32 {
        match self {
            Backend::Silero => 0,
            Backend::Webrtc => 1,
            Backend::Energy => 2,
        }
    }
    pub fn name(self) -> &'static str {
        match self {
            Backend::Silero => "silero_v6",
            Backend::Webrtc => "webrtc",
            Backend::Energy => "energy",
        }
    }
    /// 推理帧样本数：Silero 512（32 ms）、WebRTC 320（20 ms）、Energy 与 Silero 同为 32 ms。
    pub fn frame_samples(self) -> usize {
        match self {
            Backend::Silero | Backend::Energy => 512,
            Backend::Webrtc => 320,
        }
    }
    /// 该后端在 auto 策略下联动的 ASR 档位（§6.3）
    pub fn linked_frame_ms(self) -> u32 {
        match self {
            Backend::Silero | Backend::Energy => 128,
            Backend::Webrtc => 100,
        }
    }
    pub fn is_canonical(self) -> bool {
        !matches!(self, Backend::Energy)
    }
}

/// VAD 推理失败的原因（不暴露底层细节，只保证"失败可见"）。
pub type VadError = &'static str;

pub trait Vad {
    fn frame_samples(&self) -> usize;
    /// 只消费布尔结果；概率阈值由后端内部实现（§6.2）。
    /// 推理失败必须返回 `Err`，不得静默当作静音 —— 否则 gated 模式会永久闭嘴，
    /// 且 §4.1 的"连续 3 次推理错误 → 降级"永远无法触发。
    fn is_speech(&mut self, frame: &[i16]) -> Result<bool, VadError>;
    fn reset(&mut self);
}

/// RMS：0–1000 permille（对应 §8 的 `rms_permille` 事件），同时用于能量兜底后端。
pub fn rms_permille(frame: &[i16]) -> u32 {
    if frame.is_empty() {
        return 0;
    }
    let sum: f64 = frame.iter().map(|s| (*s as f64) * (*s as f64)).sum();
    let rms = (sum / frame.len() as f64).sqrt();
    ((rms / 32768.0) * 1000.0).round().clamp(0.0, 1000.0) as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rms_of_silence_is_zero() {
        assert_eq!(rms_permille(&[0; 512]), 0);
    }

    #[test]
    fn rms_of_full_scale_is_1000() {
        assert_eq!(rms_permille(&[i16::MAX; 64]), 1000);
    }

    #[test]
    fn backend_frame_samples_match_spec_matrix() {
        assert_eq!(Backend::Silero.frame_samples(), 512);
        assert_eq!(Backend::Webrtc.frame_samples(), 320);
    }

    #[test]
    fn linked_tiers_match_spec() {
        assert_eq!(Backend::Silero.linked_frame_ms(), 128);
        assert_eq!(Backend::Webrtc.linked_frame_ms(), 100);
    }
}
