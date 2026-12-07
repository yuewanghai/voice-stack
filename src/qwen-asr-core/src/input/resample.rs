//! 输入层：重采样（soxr）与下混。
//!
//! 3.0 把 2.0.4 `audio-preprocessor` 的自研 32-tap 多相内核换成 vendored soxr
//! （`third_party/soxr`，上游提交 945b592b，静态编入 cdylib，不链系统 libsoxr）。
//!
//! 选择理由与实测数据见 `docs/voice-stack-3.0-设计规范.md` §4.3：
//! 48k 下自研内核在 8.5 kHz 的最差抑制只有约 −13 dB，soxr HQ 是 −51 dB；
//! 代价是流式稳态滞后 15 ms（48k）/ 40 ms（44.1k），由 `latency_samples()` 上报。

use std::ffi::c_void;
use std::ptr;

/// soxr 质量档：`SOXR_HQ` == `SOXR_20_BITQ` == 4（不是 20，上游是位宽枚举）。
const SOXR_HQ: i32 = 4;
const OUT_RATE: u32 = 16_000;
/// 每次 `push` 给 soxr 的输出余量（样本）。见 `push` 内注释的实测数据。
const OUTPUT_HEADROOM: usize = 1024;

extern "C" {
    fn qasr_soxr_create(in_rate: f64, quality: i32, err: *mut i32) -> *mut c_void;
    fn qasr_soxr_process(
        handle: *mut c_void,
        input: *const f32,
        ilen: usize,
        idone: *mut usize,
        output: *mut f32,
        olen: usize,
        odone: *mut usize,
    ) -> i32;
    fn qasr_soxr_delay(handle: *mut c_void) -> f64;
    fn qasr_soxr_delete(handle: *mut c_void);
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ResampleError {
    /// soxr 句柄创建失败（采样率非法或内存不足）。
    Create,
    /// `soxr_process` 返回错误。
    Process,
}

/// 下混公式（§4.2 硬约束）：`clamp((L + R) / 2, -32768, 32767)`。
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
    handle: *mut c_void,
    /// 已接收的输入样本数（输入域）
    fed: u64,
    /// 已产出的输出样本数（16 kHz 域）
    got: u64,
    /// 16 kHz 输入直通：不滤波、零滞后、逐样本不变
    passthrough: bool,
    /// soxr 单次调用的输出缓冲，避免每次 push 都分配
    scratch: Vec<f32>,
}

// soxr 句柄内部无全局状态，句柄随会话迁移到工作线程是安全的；
// 但同一句柄只允许一个线程持有，因此只实现 Send，不实现 Sync。
unsafe impl Send for Resampler {}

impl Resampler {
    pub fn new(in_rate: u32) -> Result<Self, ResampleError> {
        if in_rate == OUT_RATE {
            return Ok(Self {
                in_rate,
                handle: ptr::null_mut(),
                fed: 0,
                got: 0,
                passthrough: true,
                scratch: Vec::new(),
            });
        }
        let mut err = 0i32;
        let handle = unsafe { qasr_soxr_create(in_rate as f64, SOXR_HQ, &mut err) };
        if handle.is_null() || err != 0 {
            return Err(ResampleError::Create);
        }
        Ok(Self {
            in_rate,
            handle,
            fed: 0,
            got: 0,
            passthrough: false,
            scratch: Vec::with_capacity(4096),
        })
    }

    pub fn in_rate(&self) -> u32 {
        self.in_rate
    }

    /// 流式稳态滞后，单位是 16 kHz 样本。
    ///
    /// 权威值取「按比例应产出 − 实际产出」，而不是 `soxr_delay()`：
    /// 后者在当前配置下恒为 0，只反映抽头中心对齐，不反映 soxr 必须攒够未来样本才能输出。
    pub fn latency_samples(&self) -> u32 {
        if self.passthrough {
            return 0;
        }
        let expected = self.fed as f64 * OUT_RATE as f64 / self.in_rate as f64;
        let lag = expected - self.got as f64;
        if lag <= 0.0 {
            0
        } else {
            lag.round() as u32
        }
    }

    pub fn push(&mut self, mono: &[f32], out: &mut Vec<i16>) {
        if mono.is_empty() {
            return;
        }
        if self.passthrough {
            out.extend(mono.iter().map(|v| v.round().clamp(-32768.0, 32767.0) as i16));
            self.fed += mono.len() as u64;
            self.got += mono.len() as u64;
            return;
        }

        // 输出余量直接决定稳态滞后：soxr 只在缓冲还有空位时继续吐样本，
        // 余量给足它就把能算的都算完。实测（10 ms 回调，2 s 素材）：
        //   +16  → 滞后 506 样本（32 ms）
        //   +64  → 458
        //   +512 → 通过预算
        //   +1024 → 193（48k，12 ms）/ 150（44.1k，9.4 ms）
        // 因此固定留 1024 样本余量，代价是每次 push 多 4 KB 的临时缓冲。
        let cap = ((mono.len() as f64) * OUT_RATE as f64 / self.in_rate as f64).ceil() as usize + OUTPUT_HEADROOM;
        self.scratch.resize(cap, 0.0);
        let mut idone = 0usize;
        let mut odone = 0usize;
        let rc = unsafe {
            qasr_soxr_process(
                self.handle,
                mono.as_ptr(),
                mono.len(),
                &mut idone,
                self.scratch.as_mut_ptr(),
                cap,
                &mut odone,
            )
        };
        self.fed += idone as u64;
        if rc == 0 {
            push_i16(&self.scratch[..odone], out);
            self.got += odone as u64;
        }
    }

    /// 排空 soxr 内部缓冲。返回本次补出的样本数（16 kHz 域）。
    pub fn flush(&mut self, out: &mut Vec<i16>) -> usize {
        if self.passthrough {
            return 0;
        }
        let mut total = 0usize;
        for _ in 0..32 {
            self.scratch.resize(4096, 0.0);
            let mut idone = 0usize;
            let mut odone = 0usize;
            let rc = unsafe {
                qasr_soxr_process(
                    self.handle,
                    ptr::null(),
                    0,
                    &mut idone,
                    self.scratch.as_mut_ptr(),
                    self.scratch.len(),
                    &mut odone,
                )
            };
            if rc != 0 || odone == 0 {
                break;
            }
            push_i16(&self.scratch[..odone], out);
            self.got += odone as u64;
            total += odone;
        }
        total
    }

    /// 有效延迟，仅供诊断与交叉校验（单位：16 kHz 样本）。
    pub fn reported_delay(&self) -> f64 {
        if self.passthrough {
            return 0.0;
        }
        unsafe { qasr_soxr_delay(self.handle) }
    }

    pub fn reset(&mut self) -> Result<(), ResampleError> {
        self.fed = 0;
        self.got = 0;
        if self.passthrough {
            return Ok(());
        }
        if !self.handle.is_null() {
            unsafe { qasr_soxr_delete(self.handle) };
            self.handle = ptr::null_mut();
        }
        let mut err = 0i32;
        let handle = unsafe { qasr_soxr_create(self.in_rate as f64, SOXR_HQ, &mut err) };
        if handle.is_null() || err != 0 {
            return Err(ResampleError::Create);
        }
        self.handle = handle;
        Ok(())
    }
}

impl Drop for Resampler {
    fn drop(&mut self) {
        if !self.handle.is_null() {
            unsafe { qasr_soxr_delete(self.handle) };
            self.handle = ptr::null_mut();
        }
    }
}

fn push_i16(samples: &[f32], out: &mut Vec<i16>) {
    out.reserve(samples.len());
    for v in samples {
        out.push(v.round().clamp(-32768.0, 32767.0) as i16);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::f64::consts::PI;

    fn sine_i16(rate: u32, secs: f64, freq: f64, amp: f64) -> Vec<f32> {
        let n = (rate as f64 * secs) as usize;
        (0..n)
            .map(|i| {
                let v = amp * (2.0 * PI * freq * i as f64 / rate as f64).sin();
                (v * 32767.0) as f32
            })
            .collect()
    }

    fn rms_db(out: &[i16], skip: usize, ref_amp: f64) -> f64 {
        let mut s = 0.0f64;
        let mut c = 0usize;
        for v in &out[skip..] {
            let x = *v as f64;
            s += x * x;
            c += 1;
        }
        let rms = (s / c as f64).sqrt();
        let reference = ref_amp * 32767.0 / 2.0f64.sqrt();
        20.0 * (rms / reference).log10()
    }

    #[test]
    fn downmix_averages_and_clips() {
        let mut out = Vec::new();
        downmix_to_mono(&[100, 300, i16::MAX, i16::MAX], 2, &mut out);
        assert_eq!(out, vec![200.0, 32767.0]);
    }

    #[test]
    fn passthrough_is_bit_exact_and_zero_latency() {
        let mut r = Resampler::new(16_000).expect("passthrough");
        let mut out = Vec::new();
        let input: Vec<f32> = (0..4096).map(|i| (i % 200) as f32 - 100.0).collect();
        r.push(&input, &mut out);
        assert_eq!(out.len(), input.len());
        for (o, i) in out.iter().zip(input.iter()) {
            assert_eq!(*o, i.round() as i16);
        }
        assert_eq!(r.latency_samples(), 0);
    }

    #[test]
    fn output_length_matches_theory_for_both_main_rates() {
        for rate in [48_000u32, 44_100] {
            let mut r = Resampler::new(rate).expect("create");
            let mut out = Vec::new();
            let input = sine_i16(rate, 3.0, 440.0, 0.3);
            r.push(&input, &mut out);
            r.flush(&mut out);
            let expected = (rate as f64 * 3.0 * 16_000.0 / rate as f64) as i64;
            let got = out.len() as i64;
            assert!(
                (got - expected).abs() <= 2,
                "{rate}: got {got}, expected {expected}"
            );
        }
    }

    /// 设计规范 §11.3 第 6 条：8–12 kHz 折回抑制 ≥ 45 dB。
    #[test]
    fn stopband_rejection_meets_45db() {
        let rate = 48_000;
        for f in [8_000.0, 9_000.0, 10_000.0, 11_000.0, 12_000.0] {
            let mut r = Resampler::new(rate).expect("create");
            let mut out = Vec::new();
            let input = sine_i16(rate, 3.0, f, 0.5);
            r.push(&input, &mut out);
            r.flush(&mut out);
            let db = rms_db(&out, (rate as usize / 3) * 16_000 / rate as usize, 0.5);
            assert!(db <= -45.0, "{f} Hz 折回只有 {db:.1} dB");
        }
    }

    /// 通带 0–7 kHz 必须平坦（≤ 0.5 dB 掉落）。
    #[test]
    fn passband_is_flat_to_7k() {
        let rate = 48_000;
        for f in [1_000.0, 4_000.0, 6_000.0, 7_000.0] {
            let mut r = Resampler::new(rate).expect("create");
            let mut out = Vec::new();
            let input = sine_i16(rate, 3.0, f, 0.5);
            r.push(&input, &mut out);
            r.flush(&mut out);
            let db = rms_db(&out, (rate as usize / 3) * 16_000 / rate as usize, 0.5);
            assert!(db >= -0.5, "{f} Hz 通带掉了 {db:.2} dB");
        }
    }

    /// 流式稳态滞后：48k ≤ 20 ms，44.1k ≤ 45 ms（§4.3.2）。
    #[test]
    fn streaming_latency_within_budget() {
        let cases = [(48_000u32, 320u32), (44_100, 720)];
        for (rate, budget) in cases {
            let mut r = Resampler::new(rate).expect("create");
            let mut out = Vec::new();
            let chunk = (rate / 100) as usize; // 10 ms 回调
            let input = sine_i16(rate, 2.0, 1_000.0, 0.3);
            for c in input.chunks(chunk) {
                r.push(c, &mut out);
            }
            let lag = r.latency_samples();
            assert!(lag <= budget, "{rate}: 滞后 {lag} 样本，预算 {budget}");
        }
    }

    #[test]
    fn flush_emits_remaining_tail() {
        let mut r = Resampler::new(44_100).expect("create");
        let mut out = Vec::new();
        let input = sine_i16(44_100, 1.0, 500.0, 0.3);
        r.push(&input, &mut out);
        let before = out.len();
        let extra = r.flush(&mut out);
        assert!(extra > 0);
        assert_eq!(out.len(), before + extra);
    }

    #[test]
    fn reset_clears_counters() {
        let mut r = Resampler::new(44_100).expect("create");
        let mut out = Vec::new();
        r.push(&sine_i16(44_100, 0.2, 500.0, 0.3), &mut out);
        r.reset().expect("reset");
        assert_eq!(r.latency_samples(), 0);
    }
}

/// 块长矩阵微基准（T1-01 的本地部分）：10 ms 回调 → 重采样 → 按 100/128 ms 聚块，
/// 统计"每块 CPU 时间"与"首块就绪时刻"。忽略不跑，由 tests/run_t0.py 显式触发。
#[test]
#[ignore]
fn bench_block_matrix() {
    use std::time::Instant;

    fn pct(sorted: &[f64], p: f64) -> f64 {
        if sorted.is_empty() {
            return f64::NAN;
        }
        let idx = ((sorted.len() as f64 - 1.0) * p).round() as usize;
        sorted[idx]
    }

    for rate in [48_000u32, 44_100, 16_000] {
        for block in [1600usize, 2048] {
            let chunk = (rate / 100) as usize; // 10 ms
            let chunks = 1000; // 10 s
            let mut rs = Resampler::new(rate).expect("resampler");
            let mono: Vec<f32> = (0..chunk)
                .map(|i| ((i as f64 * 0.05).sin() * 8000.0) as f32)
                .collect();
            let mut out: Vec<i16> = Vec::with_capacity(chunk * 2);
            let mut acc = 0usize;
            let mut blocks = 0usize;
            let mut per_block = Vec::new();
            let mut acc_us = 0.0f64;
            let mut first_block_ms = f64::NAN;
            let t_all = Instant::now();

            for _ in 0..chunks {
                out.clear();
                let t = Instant::now();
                rs.push(&mono, &mut out);
                acc_us += t.elapsed().as_secs_f64() * 1e6;
                acc += out.len();
                while acc >= block {
                    per_block.push(acc_us);
                    acc_us = 0.0;
                    acc -= block;
                    blocks += 1;
                    if blocks == 1 {
                        first_block_ms = t_all.elapsed().as_secs_f64() * 1e3;
                    }
                }
            }

            let total_ms = t_all.elapsed().as_secs_f64() * 1e3;
            per_block.sort_by(|a, b| a.partial_cmp(b).unwrap());
            println!(
                "BENCH rate={} block={} blocks={} per_block_us_p50={:.1} p99={:.1} max={:.1} \
                 total_ms={:.2} rtf={:.4} first_block_ms={:.1} latency_blk={}",
                rate,
                block,
                blocks,
                pct(&per_block, 0.50),
                pct(&per_block, 0.99),
                per_block.last().copied().unwrap_or(f64::NAN),
                total_ms,
                total_ms / 10_000.0,
                first_block_ms,
                rs.latency_samples()
            );
        }
    }
}

#[test]
#[ignore]
fn probe_lag_vs_duration() {
    for rate in [48_000u32, 44_100] {
        for chunk_ms in [10usize, 20, 100] {
            for secs in [10.0f64, 30.0, 60.0, 120.0] {
                let mut r = Resampler::new(rate).expect("create");
                let mut out = Vec::new();
                let chunk = (rate as usize * chunk_ms) / 1000;
                let input = vec![0.1f32; (rate as f64 * secs) as usize];
                for c in input.chunks(chunk) {
                    r.push(c, &mut out);
                }
                println!("LAG rate={} chunk_ms={} secs={} lag={} out={}", rate, chunk_ms, secs, r.latency_samples(), out.len());
            }
        }
    }
}
