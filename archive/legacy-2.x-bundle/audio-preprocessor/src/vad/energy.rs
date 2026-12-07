//! 内置能量兜底 VAD（非规范后端）
//!
//! 用途：ORT / libfvad 都不可用时的最后一道兜底，保证流水线不至于完全没有 VAD。
//! 特性差异必须可见：不做噪声建模、不抗稳态噪声，强噪声环境下误判率显著高于
//! Silero；因此它永远以 `energy` 上报，不允许伪装成 `silero_v6` / `webrtc`。

use super::{rms_permille, Vad, VadError};

pub struct EnergyVad {
    frame: usize,
    /// 起始门限（permille），与 Silero 的 threshold 语义不同，单独标定
    threshold: u32,
    /// 迟滞：低于 threshold * 0.8 才判静音，避免边界抖动
    release: u32,
    speaking: bool,
}

impl EnergyVad {
    pub fn new(frame_samples: usize) -> Self {
        Self {
            frame: frame_samples,
            threshold: 18,
            release: 14,
            speaking: false,
        }
    }
}

impl Vad for EnergyVad {
    fn frame_samples(&self) -> usize {
        self.frame
    }

    fn is_speech(&mut self, frame: &[i16]) -> Result<bool, VadError> {
        let r = rms_permille(frame);
        if self.speaking {
            if r < self.release {
                self.speaking = false;
            }
        } else if r > self.threshold {
            self.speaking = true;
        }
        Ok(self.speaking)
    }

    fn reset(&mut self) {
        self.speaking = false;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn silence_then_loud() {
        let mut v = EnergyVad::new(512);
        assert!(!v.is_speech(&[0; 512]).unwrap());
        assert!(!v.is_speech(&vec![1; 512]).unwrap());
        assert!(v.is_speech(&[i16::MAX; 512]).unwrap());
        // 迟滞：中等音量维持语音
        assert!(v.is_speech(&vec![1000; 512]).unwrap());
        assert!(!v.is_speech(&[0; 512]).unwrap());
    }
}
