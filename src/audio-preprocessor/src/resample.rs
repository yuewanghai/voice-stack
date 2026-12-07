//! 下混 + 重采样（对应设计规范 §2 硬约束、§7.3 群延迟）
//!
//! 实现：窗口化 sinc 多相插值（32 taps，Hann 窗，截止频率按目标奈奎斯特归一）。
//! 为什么不用 rubato：本 crate 必须在离线/无第三方依赖环境可构建；算法语义与
//! rubato 的 `SincFixedIn` 同类，群延迟以常量 `latency_samples` 暴露给宿主。

const TAPS: usize = 32;
const HALF: isize = (TAPS / 2) as isize;

/// 下混公式（§2 硬约束）：`clamp((L + R) / 2, -32768, 32767)`。
pub fn downmix_to_mono(samples: &[i16], channels: u8, out: &mut Vec<f32>) {
    match channels {
        1 => out.extend(samples.iter().map(|s| *s as f32)),
        2 => {
            out.reserve(samples.len() / 2);
            let mut i = 0;
            while i + 1 < samples.len() {
                let s = samples[i] as i32 + samples[i + 1] as i32;
                let m = (s / 2).clamp(i16::MIN as i32, i16::MAX as i32);
                out.push(m as f32);
                i += 2;
            }
        }
        _ => {}
    }
}

pub struct Resampler {
    in_rate: u32,
    /// 输入样本 / 输出样本的比值（48k→16k 为 3.0）
    step: f64,
    /// 输入域历史
    buf: Vec<f32>,
    /// buf[0] 对应的绝对输入样本索引
    base: u64,
    /// 下一个待产出的绝对输出样本索引
    next_out: u64,
    /// 输入侧已接收的绝对样本数
    in_count: u64,
    pub out_count: u64,
    taps: Vec<f32>, // 预计算的窗函数 + sinc 表，按 1/256 相位细分
    /// 16 kHz 输入走直通：不滤波、零延迟、零额外样本，避免"无需重采样时反而引入延迟"
    passthrough: bool,
}

const PHASES: usize = 256;

impl Resampler {
    pub fn new(in_rate: u32) -> Self {
        let step = in_rate as f64 / 16_000.0;
        // 截止：目标 8 kHz 相对输入奈奎斯特的比例
        let cutoff = (16_000.0 / in_rate as f64).min(1.0) * 0.95;
        let mut taps = vec![0.0f32; PHASES * TAPS];
        for p in 0..PHASES {
            let frac = p as f64 / PHASES as f64;
            for t in 0..TAPS {
                let off = t as f64 - HALF as f64 + frac;
                let sinc = if off.abs() < 1e-9 {
                    1.0
                } else {
                    let x = std::f64::consts::PI * off * cutoff;
                    x.sin() / x
                };
                // Hann 窗
                let w = 0.5 - 0.5 * (2.0 * std::f64::consts::PI * (t as f64 + frac) / (TAPS as f64 - 1.0)).cos();
                taps[p * TAPS + t] = (sinc * cutoff * w) as f32;
            }
        }
        Self {
            in_rate,
            step,
            buf: Vec::with_capacity(4096),
            base: 0,
            next_out: 0,
            in_count: 0,
            out_count: 0,
            taps,
            passthrough: in_rate == 16_000,
        }
    }

    /// 16 kHz 输出域里的群延迟（样本数），对应输入侧 HALF 个样本。
    pub fn latency_samples(&self) -> u32 {
        if self.passthrough {
            return 0;
        }
        ((HALF as f64) * 16_000.0 / self.in_rate as f64).round() as u32
    }

    pub fn push(&mut self, mono: &[f32], out: &mut Vec<i16>) {
        if self.passthrough {
            out.extend(mono.iter().map(|v| v.round().clamp(-32768.0, 32767.0) as i16));
            self.in_count += mono.len() as u64;
            self.out_count += mono.len() as u64;
            return;
        }
        self.buf.extend_from_slice(mono);
        self.in_count += mono.len() as u64;
        self.produce(out, false);
    }

    fn produce(&mut self, out: &mut Vec<i16>, draining: bool) {
        // 输出绝对索引 n 需要输入位置 pos = n * step
        loop {
            let pos = self.next_out as f64 * self.step;
            let center = pos.floor() as u64;
            let need_hi = center as i64 + HALF as i64 + 1;
            let avail_hi = self.base as i64 + self.buf.len() as i64 - 1;
            if !draining && need_hi > avail_hi {
                break;
            }
            if draining && need_hi > avail_hi + HALF as i64 * 8 {
                break;
            }
            let frac_idx = (((pos - center as f64) * PHASES as f64) as usize).min(PHASES - 1);
            let mut acc = 0.0f32;
            for t in 0..TAPS {
                let idx = center as i64 - HALF as i64 + t as i64;
                let v = if idx < self.base as i64 {
                    0.0
                } else if (idx - self.base as i64) < self.buf.len() as i64 {
                    self.buf[(idx - self.base as i64) as usize]
                } else {
                    0.0
                };
                acc += v * self.taps[frac_idx * TAPS + t];
            }
            let s = acc.round().clamp(i16::MIN as f32, i16::MAX as f32) as i16;
            out.push(s);
            self.out_count += 1;
            self.next_out += 1;
            // 回收历史：保留 center - HALF 之前的已不再需要
            let keep_from = center.saturating_sub(HALF as u64 + 1);
            if keep_from > self.base {
                let drop_n = (keep_from - self.base) as usize;
                if drop_n > 0 && drop_n <= self.buf.len() {
                    self.buf.drain(..drop_n);
                    self.base = keep_from;
                }
            }
        }
    }

    /// flush：用零尾把重采样器内部延迟吐干净，返回补充输出的样本数。
    pub fn flush(&mut self, out: &mut Vec<i16>) -> usize {
        if self.passthrough {
            return 0;
        }
        let before = out.len();
        // 补足够尾巴直到能算完最后一段
        let pad = TAPS * 2;
        for _ in 0..pad {
            self.buf.push(0.0);
        }
        self.in_count += pad as u64;
        self.produce(out, true);
        out.len() - before
    }

    pub fn reset(&mut self) {
        self.buf.clear();
        self.base = 0;
        self.next_out = 0;
        self.in_count = 0;
        self.out_count = 0;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn downmix_averages_and_clips() {
        let mut out = Vec::new();
        downmix_to_mono(&[100, 300, i16::MAX, i16::MAX], 2, &mut out);
        assert_eq!(out, vec![200.0, 32767.0]);
    }

    #[test]
    fn resample_48k_to_16k_length_ratio() {
        let mut r = Resampler::new(48_000);
        let mut out = Vec::new();
        let mono = vec![0.0f32; 48_000 * 2]; // 2 秒
        r.push(&mono, &mut out);
        assert!((out.len() as i32 - 32_000).abs() < 400, "got {}", out.len());
    }

    #[test]
    fn resample_passthrough_silence_is_zero() {
        let mut r = Resampler::new(16_000);
        let mut out = Vec::new();
        r.push(&vec![0.0f32; 4096], &mut out);
        assert!(out.iter().all(|s| *s == 0));
    }

    #[test]
    fn flush_drains_without_panic() {
        let mut r = Resampler::new(44_100);
        let mut out = Vec::new();
        r.push(&vec![0.0f32; 1000], &mut out);
        let n = r.flush(&mut out);
        assert!(n > 0);
    }
}
