//! 流水线编排（对应设计规范 §4、§5、§7、§9.5、§11）
//!
//! 全部逻辑在调用方工作线程同步执行：组件不建线程（§4 线程纪律）。
//! `feed_pcm` 内部完成重采样 → 切帧 → VAD → RMS → 聚合 → 门控/发出。

use std::collections::VecDeque;
use std::time::Instant;

use crate::config::{BackendPolicy, Config, FallbackPolicy, FramePolicy, DEFAULT_FRAME_MS};
use crate::resample::{downmix_to_mono, Resampler};
use crate::segment::{SegEvent, Segmenter};
use crate::vad::{rms_permille, Backend, Vad};
use crate::vad::energy::EnergyVad;
#[cfg(feature = "silero")]
use crate::vad::SileroVad;
use crate::vad::WebrtcVad;
use crate::vad::probe::Probe;

pub const GATE_OVERFLOW_DROPPED_MSG: &str = "gate buffer overflow";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EvKind {
    // 顺序必须与 audio_preproc.h 的 ApxEventType 一致
    Block = 0,
    SpeechStart = 1,
    SpeechEnd = 2,
    Rms = 3,
    TierChanged = 4,
    BackendFallback = 5,
    GateOverflow = 6,
    FlushCompleted = 7,
}

pub struct OutEvent<'a> {
    pub kind: EvKind,
    pub begin: u64,
    pub end: u64,
    pub rms_permille: u32,
    pub dropped: u64,
    pub frame_ms: i32,
    pub backend: i32,
    pub pcm: Option<&'a [u8]>,
}

pub type Emit<'a> = &'a mut dyn FnMut(&OutEvent<'_>);

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum PipeError {
    UnsupportedFormat(&'static str),
    BackendUnavailable(&'static str),
    InvalidState(&'static str),
    InvalidConfig(&'static str),
    ModelInvalid(&'static str),
    Internal(&'static str),
}

#[derive(Default, Debug, Clone)]
pub struct Stats {
    pub input_samples: u64,
    pub output_blocks: u64,
    pub vad_frames: u64,
    pub speech_segments: u64,
    pub dropped_input_samples: u64,
    pub dropped_output_samples: u64,
    pub residual_flushes: u64,
    pub backend_switches: u32,
    pub infer_time_avg_us: u32,
    pub infer_time_p95_us: u32,
    pub infer_overrun_count: u32,
    /// VAD 推理失败次数（映射到 `ApxStats.reserved[0]`，不改变 C 布局）
    pub vad_error_count: u32,
}

pub struct Pipeline {
    pub cfg: Config,
    pub backend: Backend,
    pub frame_ms: u32,
    pub latency_samples: u32,
    probe: Probe,
    rs: Resampler,
    vad: Box<dyn Vad>,
    seg: Segmenter,

    /// 重采样后尚未凑满一个 VAD 帧的样本
    pending: Vec<i16>,
    /// 聚合中的 ASR 块
    block_acc: Vec<i16>,
    block_begin: u64,
    /// 输出域已产出的样本总数
    out_pos: u64,

    // RMS 聚合
    rms_sq: f64,
    rms_samples: usize,
    rms_begin: u64,

    // 门控
    pub gate_open: bool,
    gate_open_at: Instant,
    gate_allowance_samples: u64,
    gate_buf: VecDeque<(Vec<i16>, u64)>,
    gate_cap_blocks: usize,

    // 门控模式的历史环（pre-roll 用）
    hist: VecDeque<(Vec<i16>, u64)>,
    hist_cap_blocks: usize,
    in_segment: bool,

    // 降级
    consecutive_overrun: u32,
    consecutive_errors: u32,
    pub degrade_pending: bool,
    pending_fallback: Option<Backend>,
    /// 构造期就发生"档位随降级改变"时，首个事件批次要补发 FRAME_TIER_CHANGED
    pending_tier: Option<(u32, Backend)>,

    pub stats: Stats,
    /// flush 已执行：未 reset 前禁止再 feed；重复 flush 完全 no-op。
    flushed: bool,
    infer_ring: Vec<u32>,
    infer_ring_idx: usize,
    budget_ms: u64,
}

impl Pipeline {
    pub fn new(cfg: Config, probe: Probe) -> Result<Self, PipeError> {
        let (mut backend, mut frame_ms, mut fell_back) = decide_backend(&cfg, probe)?;
        let rs = Resampler::new(cfg.in_sample_rate);
        let latency_samples = rs.latency_samples();
        let vad: Box<dyn Vad> = match backend {
            #[cfg(feature = "silero")]
            Backend::Silero => match SileroVad::load(&cfg) {
                Ok(v) => Box::new(v),
                Err(e) => {
                    // auto：ORT 版本不兼容/模型不可用时回退 Energy，并发事件告知宿主。
                    // 显式 silero_v6：不静默替换，直接把错误返回。
                    if cfg.vad_backend == BackendPolicy::Auto {
                        backend = Backend::Energy;
                        frame_ms = Backend::Energy.linked_frame_ms();
                        fell_back = true;
                        Box::new(EnergyVad::new(Backend::Energy.frame_samples()))
                    } else {
                        return Err(e);
                    }
                }
            },
            #[cfg(not(feature = "silero"))]
            Backend::Silero => {
                return Err(PipeError::BackendUnavailable("Silero 适配层未编译"));
            }
            Backend::Webrtc => match WebrtcVad::load(&cfg) {
                Ok(v) => Box::new(v),
                Err(e) => {
                    if cfg.vad_backend == BackendPolicy::Auto {
                        backend = Backend::Energy;
                        frame_ms = Backend::Energy.linked_frame_ms();
                        fell_back = true;
                        Box::new(EnergyVad::new(Backend::Energy.frame_samples()))
                    } else {
                        return Err(e);
                    }
                }
            },
            Backend::Energy => Box::new(EnergyVad::new(Backend::Energy.frame_samples())),
        };
        let frame_samples = backend.frame_samples();
        let block_samples = (frame_ms as usize) * 16;
        // 构造期降级若把显式档位改掉（典型：auto+100 但 libfvad 运行期加载失败 → 128），
        // 宿主按 100 配了 ASR，必须同时收到档位变更事件
        let pending_tier = match cfg.frame {
            FramePolicy::Explicit(ms) if fell_back && ms != frame_ms => Some((frame_ms, backend)),
            _ => None,
        };
        Ok(Self {
            cfg: cfg.clone(),
            backend,
            frame_ms,
            latency_samples,
            probe,
            rs,
            vad,
            seg: Segmenter::new(frame_samples, cfg.min_speech_ms, cfg.speech_pad_ms, cfg.pre_roll_ms),
            pending: Vec::with_capacity(frame_samples * 2),
            block_acc: Vec::with_capacity(block_samples),
            block_begin: 0,
            out_pos: 0,
            rms_sq: 0.0,
            rms_samples: 0,
            rms_begin: 0,
            gate_open: false,
            gate_open_at: Instant::now(),
            gate_allowance_samples: 0,
            gate_buf: VecDeque::new(),
            gate_cap_blocks: (cfg.output_buffer_ms as usize / frame_ms as usize).max(1),
            hist: VecDeque::new(),
            hist_cap_blocks: ((cfg.pre_roll_ms as usize * 16).div_ceil(block_samples)).max(1),
            in_segment: false,
            consecutive_overrun: 0,
            consecutive_errors: 0,
            degrade_pending: false,
            pending_fallback: if fell_back { Some(backend) } else { None },
            pending_tier,
            stats: Stats::default(),
            flushed: false,
            infer_ring: Vec::with_capacity(256),
            infer_ring_idx: 0,
            budget_ms: cfg.infer_budget_ms as u64,
        })
    }

    pub fn gated(&self) -> bool {
        self.cfg.vad_gate_audio
    }

    pub fn latency_samples(&self) -> u32 {
        self.latency_samples
    }

    pub fn vad_samples(&self) -> u32 {
        self.vad.frame_samples() as u32
    }

    /// Idle 判定（§17.9）：gate 关闭 + 无待发块 + 无在途残块
    pub fn is_idle(&self) -> bool {
        !self.gate_open
            && self.gate_buf.is_empty()
            && self.hist.is_empty()
            && self.block_acc.is_empty()
            && self.pending.is_empty()
    }

    pub fn feed_pcm(&mut self, data: &[u8], emit: Emit<'_>) -> Result<(), PipeError> {
        if self.flushed {
            return Err(PipeError::InvalidState("flush 之后须 apx_reset 才能开始新会话"));
        }
        self.emit_pending_fallback(emit);
        if data.len() % 2 != 0 {
            return Err(PipeError::UnsupportedFormat("PCM 字节数必须为偶数（s16le）"));
        }
        let samples: Vec<i16> = data
            .chunks_exact(2)
            .map(|c| i16::from_le_bytes([c[0], c[1]]))
            .collect();
        let mut mono = Vec::with_capacity(samples.len());
        downmix_to_mono(&samples, self.cfg.in_channels, &mut mono);

        let mut out16 = Vec::with_capacity(mono.len());
        self.rs.push(&mono, &mut out16);
        self.pump_gate(emit);
        self.process_16k(&out16, emit);
        self.pump_gate(emit);
        Ok(())
    }

    /// 构造期发生的降级在首个数据事件前告知宿主（避免 apx_new 之后无任何提示）
    fn emit_pending_fallback(&mut self, emit: Emit<'_>) {
        if let Some((ms, be)) = self.pending_tier.take() {
            emit(&OutEvent {
                kind: EvKind::TierChanged,
                begin: self.out_pos,
                end: self.out_pos,
                rms_permille: 0,
                dropped: self.stats.dropped_output_samples,
                frame_ms: ms as i32,
                backend: be.as_i32(),
                pcm: None,
            });
        }
        if let Some(to) = self.pending_fallback.take() {
            self.stats.backend_switches += 1;
            emit(&OutEvent {
                kind: EvKind::BackendFallback,
                begin: self.out_pos,
                end: self.out_pos,
                rms_permille: 0,
                dropped: 0,
                frame_ms: self.frame_ms as i32,
                backend: to.as_i32(),
                pcm: None,
            });
        }
    }

    fn process_16k(&mut self, samples: &[i16], emit: Emit<'_>) {
        self.pending.extend_from_slice(samples);
        self.stats.input_samples += samples.len() as u64;
        let fs = self.vad.frame_samples();
        while self.pending.len() >= fs {
            let chunk: Vec<i16> = self.pending.drain(..fs).collect();
            let begin = self.out_pos;
            self.out_pos += fs as u64;
            self.handle_frame(chunk, fs, begin, emit);
        }
    }

    /// `valid_len`：本帧中属于真实音频的样本数（flush 尾部补零时为真实长度）
    fn handle_frame(&mut self, frame: Vec<i16>, valid_len: usize, begin: u64, emit: Emit<'_>) {
        // --- VAD 推理与预算（§4.1） ---
        let t0 = Instant::now();
        let verdict = self.vad.is_speech(&frame);
        let elapsed_us = t0.elapsed().as_micros() as u32;
        self.stats.vad_frames += 1;
        let speech = match verdict {
            Ok(v) => {
                self.consecutive_errors = 0;
                v
            }
            Err(_) => {
                // 推理失败既不能当"有语音"（会把纯静音送进 ASR），也不能无声吞掉：
                // 计一次错误、按静音处理，连续 3 次触发降级（§4.1 第 3 条）
                self.consecutive_errors += 1;
                self.stats.vad_error_count += 1;
                if self.consecutive_errors >= 3
                    && self.backend == Backend::Silero
                    && !self.degrade_pending
                {
                    self.degrade_pending = true;
                }
                false
            }
        };
        self.record_infer(elapsed_us, emit);

        // --- RMS（§8）：与 VAD 复用同一块样本 ---
        let r = rms_permille(&frame) as f64 / 1000.0;
        let p = (r * 32768.0).powi(2) * frame.len() as f64;
        self.rms_sq += p;
        self.rms_samples += frame.len();
        if self.rms_samples >= (self.cfg.rms_emit_ms as usize) * 16 {
            let mean_sq = self.rms_sq / self.rms_samples as f64;
            let permille = ((mean_sq.sqrt() / 32768.0) * 1000.0).round().clamp(0.0, 1000.0) as u32;
            emit(&OutEvent {
                kind: EvKind::Rms,
                begin: self.rms_begin,
                end: begin + frame.len() as u64,
                rms_permille: permille,
                dropped: self.stats.dropped_output_samples,
                frame_ms: 0,
                backend: 0,
                pcm: None,
            });
            self.rms_sq = 0.0;
            self.rms_samples = 0;
            self.rms_begin = begin + frame.len() as u64;
        }

        // --- 段状态机（§7.2） ---
        match self.seg.feed(speech, begin) {
            Some(SegEvent::SpeechStart { begin: b }) => {
                self.stats.speech_segments += 1;
                self.in_segment = true;
                emit(&OutEvent {
                    kind: EvKind::SpeechStart,
                    begin: b,
                    end: begin + frame.len() as u64,
                    rms_permille: 0,
                    dropped: self.stats.dropped_output_samples,
                    frame_ms: self.frame_ms as i32,
                    backend: self.backend.as_i32(),
                    pcm: None,
                });
                // 门控模式：pre-roll 历史环也必须过门控，不能在 gate=0 时直发（§7.1）
                if self.cfg.vad_gate_audio {
                    let fms = self.frame_ms as i32;
                    let be = self.backend.as_i32();
                    let blocks: Vec<(Vec<i16>, u64)> = self.hist.drain(..).collect();
                    for (blk, b0) in blocks {
                        self.route_block(blk, b0, fms, be, false, emit);
                    }
                }
            }
            Some(SegEvent::SpeechEnd { end }) => {
                self.in_segment = false;
                emit(&OutEvent {
                    kind: EvKind::SpeechEnd,
                    begin: self.seg.begin(),
                    end,
                    rms_permille: 0,
                    dropped: self.stats.dropped_output_samples,
                    frame_ms: self.frame_ms as i32,
                    backend: self.backend.as_i32(),
                    pcm: None,
                });
            }
            None => {}
        }

        // --- 聚合（§5）：输出块与 VAD 帧解耦，只切正好 bs 个样本 ---
        // 补零样本只进 VAD 推理，不进入输出流（flush 尾帧的 valid_len < frame.len()）
        self.block_acc.extend_from_slice(&frame[..valid_len]);
        let acc_end = begin + valid_len as u64;
        let bs = (self.frame_ms as usize) * 16;
        let fms = self.frame_ms as i32;
        let be = self.backend.as_i32();
        while self.block_acc.len() >= bs {
            let remaining = self.block_acc.len();
            let b0 = acc_end - remaining as u64;
            let blk: Vec<i16> = self.block_acc.drain(..bs).collect();
            self.route_block(blk, b0, fms, be, false, emit);
        }
    }


    fn deliver_block(&mut self, blk: Vec<i16>, begin: u64, emit: Emit<'_>) {
        let fms = self.frame_ms as i32;
        let be = self.backend.as_i32();
        let dropped = self.stats.dropped_output_samples;
        let bytes = i16_to_le_bytes(&blk);
        emit(&OutEvent {
            kind: EvKind::Block,
            begin,
            end: begin + blk.len() as u64,
            rms_permille: 0,
            dropped,
            frame_ms: fms,
            backend: be,
            pcm: Some(&bytes),
        });
        self.stats.output_blocks += 1;
    }

    /// `bypass_gate`：flush 的交付语义——门控关闭时也要把块送出去，而不是塞进缓冲/历史环
    fn route_block(&mut self, blk: Vec<i16>, begin: u64, fms: i32, be: i32, bypass_gate: bool, emit: Emit<'_>) {
        if bypass_gate {
            self.deliver_block(blk, begin, emit);
            return;
        }
        if self.cfg.vad_gate_audio && !self.in_segment {
            let _ = (fms, be);
            self.hist.push_back((blk, begin));
            while self.hist.len() > self.hist_cap_blocks {
                self.hist.pop_front();
            }
            return;
        }
        if self.gate_open {
            self.deliver_block(blk, begin, emit);
            return;
        }
        // gate=0：入缓冲，超限 DropOldest（§3.2）
        if self.gate_buf.len() >= self.gate_cap_blocks {
            if let Some((old, b0)) = self.gate_buf.pop_front() {
                self.stats.dropped_output_samples += old.len() as u64;
                emit(&OutEvent {
                    kind: EvKind::GateOverflow,
                    begin: b0,
                    end: b0 + old.len() as u64,
                    rms_permille: 0,
                    dropped: self.stats.dropped_output_samples,
                    frame_ms: fms,
                    backend: be,
                    pcm: None,
                });
            }
        }
        self.gate_buf.push_back((blk, begin));
    }

    /// 门控放行：按 ≤2× 实时的节奏补发（§3.2 "gate 0→1 时 ≤2× 补发"）
    pub fn pump_gate(&mut self, emit: Emit<'_>) {
        if !self.gate_open {
            return;
        }
        if self.gate_buf.is_empty() {
            self.gate_open_at = Instant::now();
            self.gate_allowance_samples = 0;
            return;
        }
        let elapsed = self.gate_open_at.elapsed().as_micros() as u64;
        let allowed = (elapsed * 32 / 1000).saturating_add(self.gate_allowance_samples); // 32 samples/ms = 2×
        let mut allowance = allowed;
        while let Some((blk, _)) = self.gate_buf.front() {
            if blk.len() as u64 > allowance {
                break;
            }
            allowance -= blk.len() as u64;
            let (blk, b0) = self.gate_buf.pop_front().unwrap();
            self.deliver_block(blk, b0, emit);
            self.gate_open_at = Instant::now();
            self.gate_allowance_samples = allowance;
        }
    }

    pub fn set_gate(&mut self, open: bool) {
        if open && !self.gate_open {
            self.gate_open = true;
            self.gate_open_at = Instant::now();
            // 开门即放行 1 块（避免专利式"等满 2× 时长才出声"的首块延迟）
            self.gate_allowance_samples = (self.frame_ms as u64) * 16;
        } else if !open {
            self.gate_open = false;
        }
    }

    pub fn set_gate_and_pump(&mut self, open: bool, emit: Emit<'_>) {
        self.set_gate(open);
        self.pump_gate(emit);
    }

    /// 残帧 flush（§3.3）：drain 重采样 → 跑完剩余帧 → 精确短残块 → 排空门控 → SPEECH_END
    pub fn flush_tail(&mut self, emit: Emit<'_>) -> Result<(), PipeError> {
        // 严格幂等：第二次及以后不碰重采样器/段机，也不再发事件。
        // 重复的 FLUSH_COMPLETED 会被宿主当成第二个任务边界，必须避免。
        if self.flushed {
            return Ok(());
        }
        self.emit_pending_fallback(emit);

        // 1) drain 重采样器
        let mut tail = Vec::new();
        self.rs.flush(&mut tail);
        self.stats.input_samples += tail.len() as u64;
        self.pending.extend_from_slice(&tail);

        // 2) 剩余不足一帧：补零只给 VAD 推理，valid_len 保证补零不进输出
        let fs = self.vad.frame_samples();
        while !self.pending.is_empty() {
            let mut chunk: Vec<i16> = std::mem::take(&mut self.pending);
            let begin = self.out_pos;
            let voiced_len = chunk.len();
            if voiced_len < fs {
                chunk.resize(fs, 0);
            }
            self.out_pos += voiced_len as u64;
            self.handle_frame(chunk, voiced_len, begin, emit);
        }

        // 3) 残块（不补零，允许短于 frame_ms；flush 为交付语义，绕过门控）
        if !self.block_acc.is_empty() {
            let blk: Vec<i16> = std::mem::take(&mut self.block_acc);
            let b0 = self.out_pos - blk.len() as u64;
            self.stats.residual_flushes += 1;
            let fms = self.frame_ms as i32;
            let be = self.backend.as_i32();
            self.route_block(blk, b0, fms, be, true, emit);
        }

        // 4) 排空门控缓冲：FLUSH_COMPLETED 之后不允许还有积压块
        while let Some((blk, b0)) = self.gate_buf.pop_front() {
            self.deliver_block(blk, b0, emit);
        }

        // 5) 强制闭合语音段（begin 必须取段起点，而不是最近一次聚合块的起点）
        if let Some(SegEvent::SpeechEnd { end }) = self.seg.close() {
            self.in_segment = false;
            emit(&OutEvent {
                kind: EvKind::SpeechEnd,
                begin: self.seg.begin(),
                end,
                rms_permille: 0,
                dropped: self.stats.dropped_output_samples,
                frame_ms: self.frame_ms as i32,
                backend: self.backend.as_i32(),
                pcm: None,
            });
        }

        emit(&OutEvent {
            kind: EvKind::FlushCompleted,
            begin: self.out_pos,
            end: self.out_pos,
            rms_permille: 0,
            dropped: self.stats.dropped_output_samples,
            frame_ms: self.frame_ms as i32,
            backend: self.backend.as_i32(),
            pcm: None,
        });
        // flush 后保留的 pre-roll 已属于已结束任务，不得带进下一任务；清掉才能
        // 让 is_idle() 在"flush 后未 reset"时如实反映可用状态。
        self.hist.clear();
        self.flushed = true;
        // flush 是"本次任务结束"的明确信号，降级在这里生效（§4.1 第 4 条），
        // 不在 feed 中途切换，避免同一条流里丢音频或半途改档
        self.apply_degradation(emit);
        Ok(())
    }

    /// 复位到 Idle；宿主在任务之间调用。降级若仍挂起，在此处兜底生效并补发事件。
    /// 非 VAD 字段的原地热更新（`apx_update_config` 的轻路径）。
    /// 调用方必须先确认 `Config::same_vad_setup`，否则档位/后端/重采样会不一致。
    pub fn apply_runtime_config(&mut self, cfg: Config) {
        self.budget_ms = cfg.infer_budget_ms as u64;
        self.cfg = cfg;
        // 轻路径也会替换 cfg：容量派生量必须跟着新配置重算（2.0.3）
        self.recompute_capacities();
    }

    /// 门控缓冲与历史环的容量都是“毫秒数 ÷ VAD 帧长”的派生量，
    /// 而帧长在运行期切档时会变（silero 128 ↔ webrtc 100），构造期算一次不够：
    /// 2.0.2 及更早版本切档后 `gate_cap_blocks` 仍按 128 ms 折算，
    /// 实际门控容量从 3000 ms 缩水到 2300 ms，S-08 的 3 s 积压会提前 GATE_OVERFLOW。
    fn recompute_capacities(&mut self) {
        let frame_ms = (self.frame_ms as usize).max(1);
        let block_samples = frame_ms * 16;
        self.gate_cap_blocks = (self.cfg.output_buffer_ms as usize / frame_ms).max(1);
        self.hist_cap_blocks = ((self.cfg.pre_roll_ms as usize * 16).div_ceil(block_samples)).max(1);
    }

    pub fn reset_with(&mut self, emit: Emit<'_>) {
        self.reset_inner();
        self.apply_degradation(emit);
    }

    pub fn reset(&mut self) {
        let mut sink = |_: &OutEvent<'_>| {};
        self.reset_with(&mut sink);
    }

    /// 当前是否处于 flush 后、等待 reset 的状态（配置重建时用于保留该边界）。
    pub fn is_flushed(&self) -> bool {
        self.flushed
    }

    /// 配置重建出的新 Pipeline 继承旧句柄的 flush 边界，避免绕过 `feed` 的 2003。
    pub fn inherit_flushed(&mut self) {
        self.flushed = true;
    }

    /// 输出域样本索引（`ApxEvent.begin_sample` 的基准），自句柄创建/上次 reset 起累计。
    pub fn out_pos(&self) -> u64 {
        self.out_pos
    }

    /// 累计统计快照：计数器是“句柄生命周期”口径。
    pub fn stats_snapshot(&self) -> Stats {
        self.stats.clone()
    }

    /// 配置重建：承接旧句柄的时间轴与累计统计。
    ///
    /// 契约（2.0.3 起显式声明）：`apx_configure` / `apx_update_config` 触发的 Pipeline
    /// 重建**不等于** `apx_reset()`——`begin_sample` 继续单调递增不回退，
    /// 统计计数不清零；唯一清零途径是 `apx_reset()`。
    pub fn adopt_state(&mut self, out_pos: u64, stats: Stats) {
        self.out_pos = out_pos;
        self.stats = stats;
    }

    fn reset_inner(&mut self) {
        self.rs.reset();
        self.vad.reset();
        self.seg.reset();
        self.pending.clear();
        self.block_acc.clear();
        self.block_begin = 0;
        self.out_pos = 0;
        self.rms_sq = 0.0;
        self.rms_samples = 0;
        self.rms_begin = 0;
        self.gate_buf.clear();
        self.hist.clear();
        // 门控状态必须一并复位，否则 is_idle() 永远为 false，且下一任务可能带着开着的门
        self.gate_open = false;
        self.gate_allowance_samples = 0;
        self.gate_open_at = Instant::now();
        self.in_segment = false;
        self.flushed = false;
        self.consecutive_overrun = 0;
        self.consecutive_errors = 0;
        self.infer_ring.clear();
        self.infer_ring_idx = 0;
        // 统计口径：自 reset 起累计；但 backend_switches 也清零，与 §7.2 一致
        self.stats = Stats::default();

    }

    /// 任务边界执行降级（§4.1 第 4 条）：必须发事件，不允许静默切后端
    pub fn apply_degradation(&mut self, emit: Emit<'_>) {
        if !self.degrade_pending {
            return;
        }
        self.degrade_pending = false;
        let next = self.degrade_target();
        self.apply_backend(next, emit);
    }

    fn apply_backend(&mut self, next: Backend, emit: Emit<'_>) {
        // 目标与当前一致（例如目标后端未接线、退回的还是 Energy）：不计数、不发事件
        if next == self.backend {
            return;
        }
        // Route B：档位由后端决定，切换后取新后端的配对值
        let old_backend = self.backend;
        let old_frame_ms = self.frame_ms;
        // 目标后端必须已接线且运行期依赖可用；否则落到 Energy，事件按实际后端发
        let mut next = if impl_ready(next) && self.runtime_ok(next) {
            next
        } else {
            Backend::Energy
        };
        let (vad, fs) = match make_vad(next, next.frame_samples(), &self.cfg) {
            Ok(v) => (v, next.frame_samples()),
            Err(_) => {
                // 运行期加载失败（探针与加载之间的竞态）：退回 Energy 并如实上报
                next = Backend::Energy;
                let fs = Backend::Energy.frame_samples();
                (Box::new(EnergyVad::new(fs)) as Box<dyn Vad>, fs)
            }
        };
        let frame_ms = next.linked_frame_ms();
        self.backend = next;
        self.frame_ms = frame_ms;
        self.block_begin = 0;
        self.block_acc.clear();
        self.gate_buf.clear();
        self.hist.clear();
        self.vad = vad;
        self.seg = Segmenter::new(fs, self.cfg.min_speech_ms, self.cfg.speech_pad_ms, self.cfg.pre_roll_ms);
        // 帧长变了 → 门控/历史环容量必须按新帧长重算（2.0.3 修：此前只在 new() 算一次）
        self.recompute_capacities();
        self.stats.backend_switches += 1;

        if old_frame_ms != frame_ms {
            emit(&OutEvent {
                kind: EvKind::TierChanged,
                begin: self.out_pos,
                end: self.out_pos,
                rms_permille: 0,
                dropped: self.stats.dropped_output_samples,
                frame_ms: frame_ms as i32,
                backend: next.as_i32(),
                pcm: None,
            });
        }
        if old_backend != next {
            emit(&OutEvent {
                kind: EvKind::BackendFallback,
                begin: self.out_pos,
                end: self.out_pos,
                rms_permille: 0,
                dropped: self.stats.dropped_output_samples,
                frame_ms: frame_ms as i32,
                backend: next.as_i32(),
                pcm: None,
            });
        }
    }

    fn record_infer(&mut self, us: u32, _emit: Emit<'_>) {
        if self.infer_ring.len() < 256 {
            self.infer_ring.push(us);
        } else {
            self.infer_ring[self.infer_ring_idx % 256] = us;
            self.infer_ring_idx = (self.infer_ring_idx + 1) % 256;
        }
        let sum: u64 = self.infer_ring.iter().map(|v| *v as u64).sum();
        self.stats.infer_time_avg_us = (sum / self.infer_ring.len().max(1) as u64) as u32;
        let mut sorted = self.infer_ring.clone();
        sorted.sort_unstable();
        let idx = ((sorted.len() as f64 * 0.95) as usize).min(sorted.len().saturating_sub(1));
        self.stats.infer_time_p95_us = sorted.get(idx).copied().unwrap_or(0);

        if us as u64 > self.budget_ms * 1000 {
            self.stats.infer_overrun_count += 1;
            self.consecutive_overrun += 1;
            if self.consecutive_overrun >= 3 && self.backend == Backend::Silero && !self.degrade_pending {
                self.degrade_pending = true;
            }
        } else {
            self.consecutive_overrun = 0;
        }
    }

    /// 该后端在当前进程里是否真的能构造（探针结论）
    fn runtime_ok(&self, b: Backend) -> bool {
        match b {
            Backend::Silero => self.probe.onnxruntime_available,
            Backend::Webrtc => self.probe.webrtc_available,
            Backend::Energy => true,
        }
    }

    /// 供上层的降级事件（若已触发，取走一次性标记）
    /// 降级目标：Silero 超预算时先退 WebRTC（已接线且本机可用），否则退 Energy
    fn degrade_target(&self) -> Backend {
        match self.backend {
            Backend::Silero
                if impl_ready(Backend::Webrtc) && self.runtime_ok(Backend::Webrtc) =>
            {
                Backend::Webrtc
            }
            _ => Backend::Energy,
        }
    }

    pub fn take_degrade(&mut self) -> Option<Backend> {
        if self.degrade_pending {
            Some(self.degrade_target())
        } else {
            None
        }
    }

    pub fn probe(&self) -> Probe {
        self.probe
    }
}

/// 按后端构造 VAD 实例。构造失败（库被卸载/版本不符）由调用方回退 Energy。
fn make_vad(b: Backend, fs: usize, cfg: &Config) -> Result<Box<dyn Vad>, PipeError> {
    match b {
        Backend::Energy => Ok(Box::new(EnergyVad::new(fs))),
        Backend::Webrtc => WebrtcVad::load(cfg).map(|v| Box::new(v) as Box<dyn Vad>),
        #[cfg(feature = "silero")]
        Backend::Silero => SileroVad::load(cfg).map(|v| Box::new(v) as Box<dyn Vad>),
        #[cfg(not(feature = "silero"))]
        Backend::Silero => Err(PipeError::BackendUnavailable("Silero 适配层未编译")),
    }
}

/// 推理适配层是否已接线。Silero 由 feature 控制；WebRTC 走 dlopen，始终编译。
fn impl_ready(b: Backend) -> bool {
    match b {
        Backend::Silero => cfg!(feature = "silero"),
        Backend::Webrtc => true,
        Backend::Energy => true,
    }
}

/// 返回（选中后端, 分帧档位, 是否发生了降级）
fn decide_backend(cfg: &Config, probe: Probe) -> Result<(Backend, u32, bool), PipeError> {
    let want = match cfg.frame {
        FramePolicy::Explicit(ms) => Some(ms),
        FramePolicy::Auto => None,
    };
    let deps_ok = |b: Backend| match b {
        Backend::Silero => probe.onnxruntime_available && impl_ready(b),
        Backend::Webrtc => probe.webrtc_available && impl_ready(b),
        Backend::Energy => true,
    };
    // Route B：显式档位在 auto 下充当筛选条件，避免"选中后端却仍按别的档位出块"
    let usable = |b: Backend| deps_ok(b) && want.is_none_or(|ms| ms == b.linked_frame_ms());

    let mut fell_back = false;
    let pick = match cfg.vad_backend {
        BackendPolicy::Silero => {
            if !deps_ok(Backend::Silero) {
                return Err(PipeError::BackendUnavailable(
                    "Silero 未接线或 ORT 缺失；显式指定时不做静默替换",
                ));
            }
            if !usable(Backend::Silero) {
                return Err(PipeError::InvalidConfig(
                    "Route B：silero_v6 只允许 128ms，显式档位与之不符",
                ));
            }
            Backend::Silero
        }
        BackendPolicy::Webrtc => {
            if !deps_ok(Backend::Webrtc) {
                return Err(PipeError::BackendUnavailable(
                    "WebRTC 未接线或 libfvad 缺失；显式指定时不做静默替换",
                ));
            }
            if !usable(Backend::Webrtc) {
                return Err(PipeError::InvalidConfig(
                    "Route B：webrtc 只允许 100ms，显式档位与之不符",
                ));
            }
            Backend::Webrtc
        }
        BackendPolicy::Auto => {
            // 候选按"档位偏好"排序：帧策略 Auto 视为 128（DEFAULT_FRAME_MS），
            // 不在档位维度上静默漂移 —— 否则宿主按 128 配了 ASR，却收到 100 ms 的块，
            // 队列容量与首字延迟悄悄变差，且没有任何档位变更事件。
            let wanted_tier = want.unwrap_or(DEFAULT_FRAME_MS);
            let prefer_silero = wanted_tier == 128;
            if prefer_silero && usable(Backend::Silero) {
                Backend::Silero
            } else if wanted_tier == 100 && usable(Backend::Webrtc) {
                Backend::Webrtc
            } else if cfg.fallback == FallbackPolicy::Off {
                return Err(PipeError::BackendUnavailable("无可用 VAD 后端且策略为 off"));
            } else if usable(Backend::Energy) {
                // 关键：auto 绝不因后端缺依赖而构造失败，否则有 ORT 的机器上 apx_new 会返回 NULL。
                // prefer_silero 且 Silero 不可用才算真降级；默认档位本就是 Energy 可达的 128
                fell_back = prefer_silero;
                Backend::Energy
            } else {
                // 显式档位与所有可用后端都不配对（如 auto + 100ms，而 WebRTC 未接线）
                return Err(PipeError::InvalidConfig(
                    "Route B：auto 下没有后端能产出该档位，auto 与显式档位冲突时请显式指定后端",
                ));
            }
        }
    };
    // 走到这里档位必然与后端配对（usable 已保证），直接用后端联动值
    let frame_ms = pick.linked_frame_ms();
    Ok((pick, frame_ms, fell_back))
}

fn i16_to_le_bytes(blk: &[i16]) -> Vec<u8> {
    let mut v = Vec::with_capacity(blk.len() * 2);
    for s in blk {
        v.extend_from_slice(&s.to_le_bytes());
    }
    v
}

#[cfg(test)]
mod boundary_tests {
    use super::*;

    fn mk() -> Pipeline {
        Pipeline::new(Config::default(), Probe::default()).expect("energy pipeline")
    }

    /// libfvad 是运行期 dlopen，测试里显式指向 vendor 内的构建产物
    fn enable_vendored_fvad() {
        let p = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("vendor/libfvad/libfvad.so");
        assert!(p.is_file(), "vendor/libfvad/libfvad.so 缺失，无法验证 100 ms 档");
        std::env::set_var("FVAD_DYLIB_PATH", p);
    }

    fn probe_with_webrtc() -> Probe {
        Probe {
            onnxruntime_available: false,
            webrtc_available: true,
            ort_api_compatible: false,
        }
    }

    /// 2.0.3 修：运行期切档（128 → 100）后门控/预卷容量必须按新帧长重算。
    /// 2.0.2 及更早：`gate_cap_blocks` 停在 3000/128=23，实际门控窗口缩水到 2300 ms，
    /// 3 s 积压会在 2.3 s 处提前 GATE_OVERFLOW。
    #[test]
    fn backend_switch_recomputes_gate_and_hist_capacity() {
        enable_vendored_fvad();
        let cfg = Config {
            frame: FramePolicy::Explicit(128),
            vad_backend: BackendPolicy::Auto,
            ..Config::default()
        };
        let mut p = Pipeline::new(cfg, probe_with_webrtc()).expect("energy pipeline");
        assert_eq!(p.frame_ms, 128);
        assert_eq!(p.gate_cap_blocks, 23, "3000/128");
        assert_eq!(p.hist_cap_blocks, 2, "ceil(192*16/2048)：2 块 = 256 ms ≥ pre_roll");

        let mut sink = |_: &OutEvent<'_>| {};
        p.apply_backend(Backend::Webrtc, &mut sink);
        assert_eq!(p.backend, Backend::Webrtc, "libfvad 是 vendor 内静态链接，测试环境必须可用");
        assert_eq!(p.frame_ms, 100);
        assert_eq!(p.gate_cap_blocks, 30, "3000/100：门控窗口必须仍等于 output_buffer_ms");
        assert_eq!(p.hist_cap_blocks, 2, "ceil(192*16/1600)");
        // 反向切回：容量同样要跟着回来
        p.apply_backend(Backend::Energy, &mut sink);
        assert_eq!(p.frame_ms, 128);
        assert_eq!(p.gate_cap_blocks, 23, "100 → 128 反向切档同样要重算");
        assert_eq!(p.hist_cap_blocks, 2);
    }

    /// 轻路径热更（不重建 Pipeline）同样要重算容量：窗口语义跟着 cfg 走，不跟着构造时刻走
    #[test]
    fn light_path_reconfig_recomputes_capacity() {
        enable_vendored_fvad();
        let cfg = Config {
            frame: FramePolicy::Explicit(100),
            vad_backend: BackendPolicy::Webrtc,
            ..Config::default()
        };
        let mut p = Pipeline::new(cfg, probe_with_webrtc()).expect("webrtc pipeline");
        assert_eq!(p.frame_ms, 100);
        assert_eq!(p.gate_cap_blocks, 30);

        let mut c2 = p.cfg.clone();
        c2.output_buffer_ms = 2000;
        p.apply_runtime_config(c2);
        assert_eq!(p.gate_cap_blocks, 20, "2000/100");
        assert_eq!(p.hist_cap_blocks, 2);
    }

    /// 降级只能发生在任务边界（flush / reset），feed 中途不得切后端、不得清缓冲
    #[test]
    fn degradation_waits_for_task_boundary() {
        let mut p = mk();
        // 模拟"当前跑在 Silero、连续超预算后挂起降级"的场景
        p.backend = Backend::Silero;
        p.degrade_pending = true;
        p.pending_fallback = None;
        let blocks_before = p.stats.backend_switches;

        let mut feed_kinds: Vec<u32> = Vec::new();
        {
            let mut sink = |ev: &OutEvent<'_>| feed_kinds.push(ev.kind as u32);
            p.feed_pcm(&[0u8; 640], &mut sink).expect("feed");
        }
        assert_eq!(p.stats.backend_switches, blocks_before, "feed 中途不得切后端");
        assert!(feed_kinds.is_empty(), "feed 中途不得发降级事件");

        let mut flush_kinds: Vec<u32> = Vec::new();
        {
            let mut sink = |ev: &OutEvent<'_>| flush_kinds.push(ev.kind as u32);
            p.flush_tail(&mut sink).expect("flush");
        }
        assert_eq!(p.stats.backend_switches, blocks_before + 1, "flush 是任务边界");
        assert!(
            flush_kinds.contains(&(EvKind::BackendFallback as u32)),
            "必须补发 BACKEND_FALLBACK"
        );
        // 契约（§9.10）：FLUSH_COMPLETED 先描述刚交付的音频，降级事件在其之后
        let f = flush_kinds.iter().position(|k| *k == EvKind::FlushCompleted as u32).unwrap();
        let b = flush_kinds.iter().position(|k| *k == EvKind::BackendFallback as u32).unwrap();
        assert!(b > f, "降级事件必须排在 FLUSH_COMPLETED 之后，避免状态字段自相矛盾");
    }

    /// 降级目标必须与 take_degrade 一致，不能固定 Energy
    #[test]
    fn degrade_target_matches_reported_backend() {
        let mut p = mk();
        p.backend = Backend::Silero;
        p.degrade_pending = true;
        let target = p.degrade_target();
        assert_eq!(p.take_degrade(), Some(target));
        // WebRTC 未接线 → 目标为 Energy；接线后此断言应改成 WebRtc
        assert_eq!(target, Backend::Energy);
    }
}
