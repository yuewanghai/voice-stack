//! 定容环形缓冲：一块内存 + 两个单调计数器。
//!
//! 设计要点（对应《定稿方案》§4.1–§4.8）：
//!
//! 1. **不是"跟着水流走的窗口"**。`w` 由时钟驱动、无条件前进；`r` 只由四个事件改变：
//!    `begin`（定位 pre-roll）、`feed_pcm` 返回 0（前进 n）、`feed_pcm` 返回非 0（不动）、
//!    `end`（`r = w`，等价清空）。
//! 2. **两个计数器在同一条单调实数轴上**，`mod N` 只发生在取内存地址的最后一步。
//!    所以不存在"两个圈各自算错"的问题。`u64` 在 32 KB/s 下回绕周期以万年计，不处理。
//! 3. **容量必须是 2 的幂样本数**，用 `& (N-1)` 代替取模。16384 样本 = 1024 ms @16k。
//! 4. **`w` 与 `r` 必须落在不同 cache line**。否则 RT 线程每次推进 `w` 都会让消费者
//!    那侧的 cache line 失效，表现为偶发几十微秒的尖峰。
//!
//! 并发模型：单生产者（PipeWire RT 回调）+ 单消费者（drain 线程）。
//! 生产者只写 `w`，消费者只写 `r`，两者都读对方的计数器。
//! 内存序：写方用 Release、读方用 Acquire，保证"先写缓冲内容，后发布计数器"。

use std::cell::UnsafeCell;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};

/// 16 kHz / mono / S16 下 1024 ms 的样本数。必须是 2 的幂。
pub const DEFAULT_CAPACITY_SAMPLES: usize = 16_384;

/// 32 ms 预读的样本数（1024 ms 容量的 1/32）。仅用于测试对齐。
pub const SAMPLE_RATE: u64 = 16_000;

/// 语音起点检测帧长（5 ms @16k）。只用于判断“是否开始有声”，
/// 不做识别；命中点就是该帧在绝对样本轴上的起点，不把前面的静音带进去。
pub const VOICE_ONSET_FRAME_SAMPLES: usize = 80;

/// 把毫秒折算成样本数（16 kHz 域）。
pub const fn ms_to_samples(ms: u64) -> u64 {
    ms * SAMPLE_RATE / 1000
}

/// pre-roll 自适应裁切结果。
///
/// `samples` 是本次实际应上行的 pre 长度，按 64 ms 网格取整；`start` 是它在
/// 环形缓冲绝对样本轴上的起点。其余字段只用于诊断与回归，不参与发送。
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct PrerollSelection {
    pub start: u64,
    pub samples: u64,
    pub scan_samples: u64,
    pub floor_rms: f64,
    pub threshold_rms: f64,
    pub peak_threshold: f64,
    pub last_voice_gap_ms: u32,
    pub voiced_blocks: u32,
}

impl PrerollSelection {
    fn none() -> Self {
        PrerollSelection {
            start: 0,
            samples: 0,
            scan_samples: 0,
            floor_rms: 0.0,
            threshold_rms: 0.0,
            peak_threshold: 0.0,
            last_voice_gap_ms: u32::MAX,
            voiced_blocks: 0,
        }
    }
}

/// 独占一条 cache line 的计数器。x86/ARM 的 cache line 上限是 128 B，
/// 这里用 64 B（主流值），配合 `#[repr(align(64))]` 保证不与相邻字段共享。
#[repr(align(64))]
struct Padded(AtomicU64);

impl Padded {
    fn new(v: u64) -> Self {
        Padded(AtomicU64::new(v))
    }
}

/// 定容环形缓冲。
///
/// 生命周期：`Ring` 本身可被两个线程共享（`&Ring`），不提供 `Send` 包装——
/// 由调用方保证"单生产者 + 单消费者"这一约束不被破坏。
pub struct Ring {
    /// 写计数器（样本，单调）。只有生产者写。
    w: Padded,
    /// 读计数器（样本，单调）。只有消费者写。
    r: Padded,
    /// pre-roll 下限：锁屏等隐私边界推进到当时写位置，之后 seek 不得回退到它之前。
    floor: Padded,
    /// 本次 provisional 的起点；onset 是相对这条绝对样本轴记录的。
    voice_epoch_start: Padded,
    /// 本次 provisional 第一个有效能量帧的绝对起点；`u64::MAX` 表示尚未检测到。
    voice_onset: Padded,
    /// 是否允许生产者用原始 RMS/peak 直接发布 onset。
    /// VAD 就绪后由独立线程关闭，改由模型判决发布；VAD 失败时重新打开。
    raw_onset_enabled: AtomicBool,
    /// 定容样本区，长度恒为 2 的幂。
    ///
    /// 用 `UnsafeCell` 是因为生产者在写、消费者在读，两者在 Rust 的类型系统里
    /// 同时持有 `&Ring`。安全前提：写区间 `[w_new - n, w_new)` 与读区间
    /// `[r, min(r + n, w_old))` 不重叠——由 `w - r <= N` 这个不变量保证，
    /// 而它由生产者"覆盖最旧"的逻辑维持。
    buf: UnsafeCell<Box<[i16]>>,
    /// 样本容量 N（2 的幂）。
    cap: usize,
    /// `cap - 1`。
    mask: usize,
}

// SAFETY: 单生产者/单消费者模型由调用方保证；跨线程共享 `&Ring` 只读写原子计数器
// 与互不重叠的缓冲区间。详见各方法注释。
unsafe impl Sync for Ring {}
unsafe impl Send for Ring {}

impl Ring {
    /// 以样本数创建。`cap` 必须是 2 的幂且 >= 2。
    pub fn new(cap: usize) -> Self {
        assert!(cap.is_power_of_two(), "cap 必须是 2 的幂，got {}", cap);
        assert!(cap >= 2, "cap 太小");
        Ring {
            w: Padded::new(0),
            r: Padded::new(0),
            floor: Padded::new(0),
            voice_epoch_start: Padded::new(0),
            voice_onset: Padded::new(u64::MAX),
            raw_onset_enabled: AtomicBool::new(true),
            buf: UnsafeCell::new(vec![0i16; cap].into_boxed_slice()),
            cap,
            mask: cap - 1,
        }
    }

    /// 默认容量（1024 ms @16k）。
    pub fn with_default_capacity() -> Self {
        Self::new(DEFAULT_CAPACITY_SAMPLES)
    }

    /// 容量（样本）。
    pub fn capacity(&self) -> usize {
        self.cap
    }

    /// 已写入的总样本数（单调）。
    pub fn write_pos(&self) -> u64 {
        self.w.0.load(Ordering::Acquire)
    }

    /// 当前读位置（单调）。
    pub fn read_pos(&self) -> u64 {
        self.r.0.load(Ordering::Acquire)
    }

    /// 未消费样本数 = `w - r`。
    pub fn available(&self) -> u64 {
        let w = self.w.0.load(Ordering::Acquire);
        let r = self.r.0.load(Ordering::Acquire);
        debug_assert!(w >= r, "读指针跑到写指针前面了：w={} r={}", w, r);
        w.saturating_sub(r)
    }

    /// 生产者：追加 `src` 个样本，环满时覆盖最旧。
    ///
    /// 返回本次写入导致丢失的样本数：被覆盖的未消费旧样本 + 因超过容量而写不下的新样本。
    /// 丢弃必须计入 `dropped_frames`，
    /// 调用方必须累加——静默丢样是排查"识别结果缺字"的第一现场。
    ///
    /// 只在生产者线程调用。
    pub fn write(&self, src: &[i16]) -> u64 {
        let n = src.len();
        if n == 0 {
            return 0;
        }
        // 一次写入超过整个环：只有最后 cap 个样本能活下来。
        let kept = if n > self.cap {
            &src[n - self.cap..]
        } else {
            src
        };
        let w = self.w.0.load(Ordering::Relaxed); // 只有本线程写 w，Relaxed 足够
        let start = w as usize & self.mask;

        // SAFETY: 本线程是唯一写者；写区间与消费者正在读的区间由
        //        "w - r <= cap" 不变量保证不重叠（消费者读的是 [r, w_old)）。
        unsafe {
            let buf = &mut *self.buf.get();
            let first = (self.cap - start).min(kept.len());
            buf[start..start + first].copy_from_slice(&kept[..first]);
            if kept.len() > first {
                let rest = kept.len() - first;
                buf[..rest].copy_from_slice(&kept[first..]);
            }
        }

        let new_w = w + kept.len() as u64;
        // 只在本轮 provisional 尚未命中时扫描；一旦命中就不再扫，避免 RT 线程
        // 对后续每条音频都做平方和。命中位置取帧起点，不回溯到静音区。
        let mut onset_candidate = None;
        if self.raw_onset_enabled.load(Ordering::Relaxed)
            && self.voice_onset.0.load(Ordering::Relaxed) == u64::MAX
        {
            let kept_start = new_w.saturating_sub(kept.len() as u64);
            for (i, chunk) in kept.chunks_exact(VOICE_ONSET_FRAME_SAMPLES).enumerate() {
                let sum: f64 = chunk.iter().map(|&x| (x as f64) * (x as f64)).sum();
                let rms = (sum / chunk.len() as f64).sqrt();
                let peak = chunk
                    .iter()
                    .map(|&x| x.unsigned_abs() as f64)
                    .fold(0.0, f64::max);
                // 低阈值负责弱起音，峰值路径负责短促清辅音；宁可多触发一次任务，
                // 也不把首字切掉。真正的空段由上层在松手时丢弃。
                if rms >= 90.0 || peak >= 500.0 {
                    onset_candidate =
                        Some(kept_start + (i * VOICE_ONSET_FRAME_SAMPLES) as u64);
                    break;
                }
            }
        }
        // Release：保证上面的缓冲写入对看到 new_w 的消费者可见。
        self.w.0.store(new_w, Ordering::Release);
        if let Some(pos) = onset_candidate {
            let _ = self.voice_onset.0.compare_exchange(
                u64::MAX,
                pos,
                Ordering::Release,
                Ordering::Relaxed,
            );
        }

        // 维持不变量 w - r <= cap：溢出时由**生产者**单向推进 r（只前不退）。
        // 这是 write 里唯一碰 r 的地方；正常路径 r 完全由消费者掌管。
        let mut r = self.r.0.load(Ordering::Acquire);
        let r_before = r;
        let target = new_w.saturating_sub(self.cap as u64);
        while r < target {
            match self
                .r
                .0
                .compare_exchange_weak(r, target, Ordering::Release, Ordering::Acquire)
            {
                Ok(_) => {
                    r = target;
                }
                Err(actual) => r = actual,
            }
        }

        // 丢弃量分两类，必须分开算：
        //   ① 覆盖的旧样本：本次写入把 w 推到 w+n，容量只能保到 w+n-cap，
        //      落在 [r, w+n-cap) 里的未消费样本被覆盖（不超过 w-r）；
        //   ② 写入自身超容量：n > cap 时，前面的 n-cap 个新样本也留不下。
        // 用 n - available 那种算法在"生产追上消费"时会算出 0，掩盖真实的丢音。
        let covered_old = (w + n as u64)
            .saturating_sub(self.cap as u64)
            .saturating_sub(r_before)
            .min(w.saturating_sub(r_before));
        let self_overflow = (n as u64).saturating_sub(self.cap as u64);
        covered_old + self_overflow
    }

    /// 消费者：从当前读位置起拷贝最多 `dst.len()` 个样本，**不推进读指针**。
    ///
    /// 返回实际拷出的样本数。调用方拿到返回值后，只有在 `feed_pcm` 成功时
    /// 才调用 [`commit`](Self::commit)——这是 pre-roll 能成立的前提。
    pub fn peek(&self, dst: &mut [i16]) -> usize {
        let w = self.w.0.load(Ordering::Acquire);
        let r = self.r.0.load(Ordering::Acquire);
        let avail = w.saturating_sub(r) as usize;
        let n = avail.min(dst.len());
        if n == 0 {
            return 0;
        }
        let start = r as usize & self.mask;
        // SAFETY: 读区间 [r, r+n) 全部落在 [r, w) 内，生产者不会回写这段
        //        （它只会写到 >= w 的位置，最多覆盖到 w - cap，而 r >= w - cap）。
        unsafe {
            let buf = &*self.buf.get();
            let first = (self.cap - start).min(n);
            dst[..first].copy_from_slice(&buf[start..start + first]);
            if n > first {
                let rest = n - first;
                dst[first..first + rest].copy_from_slice(&buf[..rest]);
            }
        }
        n
    }

    /// 消费者：推进读指针。只在 `feed_pcm` 返回 0 之后调用。
    ///
    /// 不允许越过写指针（越过后 `available` 会下溢，属于调用方 bug）。
    pub fn commit(&self, n: usize) {
        if n == 0 {
            return;
        }
        let w = self.w.0.load(Ordering::Acquire);
        let r = self.r.0.load(Ordering::Acquire);
        let new_r = (r + n as u64).min(w);
        // Release：保证"已消费"这件事对生产者可见（它据此算覆盖量）。
        self.r.0.store(new_r, Ordering::Release);
    }

    /// 开始一轮 provisional：把当前写位置作为绝对起点，清掉上一轮命中。
    ///
    /// 只由控制线程在按下时调用。生产者在同一时刻可能正在写；旧写入即使把
    /// onset 抢在 reset 之后写进来，也会因为落在 `voice_epoch_start` 之前而被
    /// `voice_onset_ms` 判为无效，不会把上一段误算成本段。
    pub fn reset_voice_marker(&self) {
        let w = self.w.0.load(Ordering::Acquire);
        self.voice_onset.0.store(u64::MAX, Ordering::Release);
        self.voice_epoch_start.0.store(w, Ordering::Release);
    }

    /// 本次 provisional 的绝对起点（按下时的写位置）。
    pub fn voice_epoch_samples(&self) -> u64 {
        self.voice_epoch_start.0.load(Ordering::Acquire)
    }

    /// VAD 就绪后关闭原始能量 onset，避免按键声/底噪先于模型把任务拉起。
    pub fn set_raw_onset_enabled(&self, enabled: bool) {
        self.raw_onset_enabled.store(enabled, Ordering::Release);
    }

    /// 由 VAD 线程发布已确认的起点；只接受落在当前 epoch 之后的位置。
    /// 返回值是否真正抢到了 `u64::MAX`，便于诊断。
    pub fn publish_vad_onset(&self, pos: u64) -> bool {
        let epoch = self.voice_epoch_start.0.load(Ordering::Acquire);
        if pos < epoch {
            return false;
        }
        self.voice_onset
            .0
            .compare_exchange(u64::MAX, pos, Ordering::Release, Ordering::Relaxed)
            .is_ok()
    }

    /// 只读快照：把绝对区间 `[start, start+len)` 拷出来；越界部分补零。
    /// 供 VAD 线程读取，不推进读指针。调用方保证 len <= cap。
    pub(crate) fn copy_abs_maybe(&self, start: u64, len: usize) -> Vec<i16> {
        let mut out = vec![0i16; len];
        if len == 0 {
            return out;
        }
        let w = self.w.0.load(Ordering::Acquire);
        let floor = w.saturating_sub(self.cap as u64);
        let s = start.max(floor);
        if s >= w {
            return out;
        }
        let available = (w - s) as usize;
        let copy_len = available.min(len);
        let offset = (s - start) as usize;
        if offset >= len {
            return out;
        }
        let n = copy_len.min(len - offset);
        let ring_start = s as usize & self.mask;
        // SAFETY: 区间 [s, s+n) 落在 [w-cap, w) 内；生产者只写 >= w 的区域。
        unsafe {
            let src = &*self.buf.get();
            let first = (self.cap - ring_start).min(n);
            out[offset..offset + first].copy_from_slice(&src[ring_start..ring_start + first]);
            if n > first {
                let rest = n - first;
                out[offset + first..offset + first + rest].copy_from_slice(&src[..rest]);
            }
        }
        out
    }

    /// 本次 provisional 首个有效能量帧距起点的毫秒数；未检测到返回 None。
    pub fn voice_onset_ms(&self) -> Option<u64> {
        let onset = self.voice_onset.0.load(Ordering::Acquire);
        if onset == u64::MAX {
            return None;
        }
        let epoch = self.voice_epoch_start.0.load(Ordering::Acquire);
        if onset < epoch {
            // reset 与生产者写 onset 之间的窗口：生产者可能把旧 epoch 的起点
            // 抢在新 epoch 发布之后写入。这里把无效值清回 MAX，让下一次 write
            // 重新扫描；否则 voice_onset 会永久停在旧值，provisional 再也提交不了。
            let _ = self.voice_onset.0.compare_exchange(
                onset,
                u64::MAX,
                Ordering::AcqRel,
                Ordering::Relaxed,
            );
            return None;
        }
        Some((onset - epoch) * 1000 / SAMPLE_RATE)
    }

    /// 把读指针定位到本次首个能量帧的起点，可选向前留 `lead_ms` 的帧边界保护。
    ///
    /// 不回溯到 `voice_epoch_start`、隐私 floor 或 ring 可用窗口之前。返回定位后
    /// 的绝对样本位置；尚未检测到能量时返回 None，读指针不变。
    pub fn seek_voice_onset(&self, lead_ms: u64) -> Option<u64> {
        let onset = self.voice_onset.0.load(Ordering::Acquire);
        if onset == u64::MAX {
            return None;
        }
        let epoch = self.voice_epoch_start.0.load(Ordering::Acquire);
        if onset < epoch {
            let _ = self.voice_onset.0.compare_exchange(
                onset,
                u64::MAX,
                Ordering::AcqRel,
                Ordering::Relaxed,
            );
            return None;
        }
        let w = self.w.0.load(Ordering::Acquire);
        let floor = self.floor.0.load(Ordering::Acquire);
        let ring_floor = w.saturating_sub(self.cap as u64);
        let lead = ms_to_samples(lead_ms);
        let target = onset
            .saturating_sub(lead)
            .max(epoch)
            .max(floor)
            .max(ring_floor)
            .min(w);
        self.r.0.store(target, Ordering::Release);
        Some(target)
    }

    /// 当前可读窗口里是否有超过 `threshold` 的 20 ms 帧（RMS，S16 绝对值）。
    ///
    /// 只读不推进。用于 begin 时判断 pre-roll 是否全是静音：全静音就没有必要
    /// 把 256 ms 的空白送进 ASR，直接退化为 0。阈值取 300（约 -41 dBFS），
    /// 宁可漏判（退化成无 pre-roll），也不要把噪声当语音。
    pub fn has_voice(&self, frame_samples: usize, threshold: i16) -> bool {
        let w = self.w.0.load(Ordering::Acquire);
        let r = self.r.0.load(Ordering::Acquire);
        let n = w.saturating_sub(r) as usize;
        if n == 0 {
            return false;
        }
        let mut buf = vec![0i16; n];
        let start = r as usize & self.mask;
        // SAFETY: 读区间 [r, r+n) 落在 [r, w) 内，与生产者写入区间不重叠。
        unsafe {
            let src = &*self.buf.get();
            let first = (self.cap - start).min(n);
            buf[..first].copy_from_slice(&src[start..start + first]);
            if n > first {
                buf[first..].copy_from_slice(&src[..n - first]);
            }
        }
        let frame = frame_samples.max(1);
        for chunk in buf.chunks(frame) {
            if chunk.len() < frame / 2 {
                break;
            }
            let sum: f64 = chunk.iter().map(|&x| (x as f64) * (x as f64)).sum();
            let rms = (sum / chunk.len() as f64).sqrt();
            if rms >= threshold as f64 {
                return true;
            }
        }
        false
    }

    /// 以 64 ms 为决策网格、16 ms 为子窗，选出一段“结束点靠近按键”的连续
    /// 语音后缀，作为本次 pre-roll。
    ///
    /// 与旧的 `has_voice` 二值门控相比，这里解决三个问题：
    /// 1. 不再把 256 ms 整段送上去，而是按实际语音起点裁掉前导静音；
    /// 2. 用按键前约 1 s 的 20 分位噪声底做相对门限，避免固定阈值在安静/嘈杂
    ///    环境下一边漏判、一边把噪声当语音；
    /// 3. 只接受结束点距写指针不超过 64 ms 的连续语音段，孤立的旧语音块视为
    ///    上一句尾巴，直接返回 0，避免把上一句文字带进当前会话。
    ///
    /// 只读不推进读指针；调用方拿到 `samples` 后再 `seek_preroll(samples)`。
    pub fn select_preroll(&self, preroll: u64) -> PrerollSelection {
        const SUB_MS: u64 = 16;
        const BLOCK_MS: u64 = 64;
        const EDGE_GAP_MS: u64 = 64;
        const MAX_INTERNAL_GAP_SUBS: usize = 2; // 允许段内 32 ms 的辅音/停顿空隙

        let w = self.w.0.load(Ordering::Acquire);
        let floor = self.floor.0.load(Ordering::Acquire);
        let ring_floor = w.saturating_sub(self.cap as u64);
        let pre_start = w.saturating_sub(preroll).max(ring_floor).max(floor);
        let pre_n = w.saturating_sub(pre_start);
        if preroll == 0 || pre_n == 0 {
            return PrerollSelection::none();
        }

        let sub_len = ms_to_samples(SUB_MS) as usize;

        // 噪声底取 pre 窗口之前约 1 s；不用 pre 窗口内的样本，避免本句起始音
        // 把门限自己抬高。冷启动没有足够历史时退化为绝对门限。
        let floor_scan = preroll.max(ms_to_samples(1_000));
        let floor_start = w.saturating_sub(floor_scan).max(ring_floor).max(floor);
        let floor_n = pre_start.saturating_sub(floor_start) as usize;
        let (floor_rms, floor_peak) = if floor_n >= sub_len {
            let buf = self.copy_abs(floor_start, floor_n);
            let mut rms = Vec::with_capacity(floor_n / sub_len);
            let mut peaks = Vec::with_capacity(floor_n / sub_len);
            for chunk in buf.chunks_exact(sub_len) {
                let sum: f64 = chunk.iter().map(|&x| (x as f64) * (x as f64)).sum();
                rms.push((sum / sub_len as f64).sqrt());
                peaks.push(
                    chunk
                        .iter()
                        .map(|&x| x.unsigned_abs() as f64)
                        .fold(0.0, f64::max),
                );
            }
            rms.sort_by(|a, b| a.total_cmp(b));
            peaks.sort_by(|a, b| a.total_cmp(b));
            (percentile(&rms, 0.20), percentile(&peaks, 0.50))
        } else {
            (0.0, 0.0)
        };

        // +9.5 dB 高门限、+5 dB 低门限；同时保留绝对下限，数字静音不会因
        // 相对门限变成 0 而漏掉。峰值路径用于接住 20–30 ms 的短促辅音。
        let threshold_rms = (floor_rms * 3.0).max(140.0);
        let low_rms = (floor_rms * 1.8).max(90.0);
        let peak_threshold = (floor_peak * 3.0).max(500.0);

        // pre 子窗以写指针为右边界反向对齐，保证最后 64 ms 恰好是四个子窗；
        // 用 scan 的绝对网格会因 pre_start 不落在 256 样本边界而错位。
        let pre = self.copy_abs(pre_start, pre_n as usize);
        let pre_sub_count = pre_n as usize / sub_len;
        if pre_sub_count == 0 {
            return PrerollSelection::none();
        }
        let mut rms = Vec::with_capacity(pre_sub_count);
        let mut peaks = Vec::with_capacity(pre_sub_count);
        for chunk in pre.chunks_exact(sub_len) {
            let sum: f64 = chunk.iter().map(|&x| (x as f64) * (x as f64)).sum();
            rms.push((sum / sub_len as f64).sqrt());
            peaks.push(
                chunk
                    .iter()
                    .map(|&x| x.unsigned_abs() as f64)
                    .fold(0.0, f64::max),
            );
        }

        let mut voiced = vec![false; pre_sub_count];
        for i in 0..pre_sub_count {
            voiced[i] =
                rms[i] >= threshold_rms || (rms[i] >= low_rms && peaks[i] >= peak_threshold);
        }

        let voiced_blocks = voiced.chunks(4).filter(|b| b.iter().any(|&v| v)).count() as u32;

        let Some(last) = (0..pre_sub_count).rev().find(|&i| voiced[i]) else {
            return PrerollSelection {
                start: w,
                samples: 0,
                scan_samples: pre_n,
                floor_rms,
                threshold_rms,
                peak_threshold,
                last_voice_gap_ms: u32::MAX,
                voiced_blocks: 0,
            };
        };

        let last_end = pre_start + ((last + 1) as u64) * ms_to_samples(SUB_MS);
        let last_voice_gap_ms = ((w.saturating_sub(last_end)) * 1000 / SAMPLE_RATE) as u32;
        if last_voice_gap_ms as u64 > EDGE_GAP_MS {
            return PrerollSelection {
                start: w,
                samples: 0,
                scan_samples: pre_n,
                floor_rms,
                threshold_rms,
                peak_threshold,
                last_voice_gap_ms,
                voiced_blocks,
            };
        }

        // 从最后一个有 voice 的子窗往回找连续段，允许段内最多两个静音子窗
        // （32 ms）跨过辅音或极短停顿；遇到更长静音就断句，不把上一句拼进来。
        let mut first = last;
        let mut gap = 0usize;
        while first > 0 {
            let prev = first - 1;
            if voiced[prev] {
                first = prev;
                gap = 0;
            } else {
                gap += 1;
                if gap > MAX_INTERNAL_GAP_SUBS {
                    break;
                }
            }
        }

        // 在首个有声子窗之前再保留 32 ms 护栏：爆破音、擦音的起始能量常低于
        // 稳态元音，纯按“首个有声子窗”切会削掉声母。护栏只影响起点，最终长度
        // 仍按 64 ms 网格取整。
        let guarded_first = first.saturating_sub(MAX_INTERNAL_GAP_SUBS);
        let start = pre_start + (guarded_first as u64) * ms_to_samples(SUB_MS);
        let mut samples = w.saturating_sub(start);
        // 64 ms 网格向上取整：不足 64 ms 的有效短词也至少给一块，避免又回到
        // “32 ms 孤立首帧”那种服务端拿不到上下文的状态。
        let block = ms_to_samples(BLOCK_MS);
        samples = samples.div_ceil(block) * block;
        let max_grid = (pre_n / block) * block;
        let min_block = block.min(max_grid);
        samples = if max_grid == 0 {
            pre_n
        } else {
            samples.min(max_grid).max(min_block)
        };
        let start = w.saturating_sub(samples);

        PrerollSelection {
            start,
            samples,
            scan_samples: pre_n,
            floor_rms,
            threshold_rms,
            peak_threshold,
            last_voice_gap_ms,
            voiced_blocks,
        }
    }

    pub(crate) fn copy_abs(&self, start: u64, len: usize) -> Vec<i16> {
        let mut out = vec![0i16; len];
        if len == 0 {
            return out;
        }
        let offset = start as usize & self.mask;
        // SAFETY: 调用方保证 [start, start+len) 落在 [w-cap, w) 内；生产者只写
        //        >= w 的区域，不会回写这段。单次拷贝长度不超过环容量。
        unsafe {
            let src = &*self.buf.get();
            let first = (self.cap - offset).min(len);
            out[..first].copy_from_slice(&src[offset..offset + first]);
            if len > first {
                out[first..].copy_from_slice(&src[..len - first]);
            }
        }
        out
    }

    /// 定位 pre-roll：把读指针拉到"最近 `preroll` 个样本"的起点。
    ///
    /// 规则：
    /// - `target = w - preroll`，下界是 ring 容量和隐私 floor；
    /// - 允许回退，但不得早于 floor。end 后流常开、r 已追到 w 时，
    ///   下一次 begin 必须能回退到按键前音频；floor 负责锁屏边界。
    ///
    /// 返回定位后的读位置。冷启动时 ring 里不足 `preroll`，能回捞多少算多少——
    /// "少给就少给，不能给错"。
    pub fn seek_preroll(&self, preroll: u64) -> u64 {
        let w = self.w.0.load(Ordering::Acquire);
        let r = self.r.0.load(Ordering::Acquire);
        let floor = self.floor.0.load(Ordering::Acquire);
        let ring_floor = w.saturating_sub(self.cap as u64);
        let target = w.saturating_sub(preroll).max(ring_floor).max(floor);
        if target != r {
            self.r.0.store(target, Ordering::Release);
            target
        } else {
            r
        }
    }

    /// 隐私边界：禁止此前的音频再被 pre-roll 回捞。只推进 floor/读指针，
    /// 不擦缓冲内容；锁屏时调用一次即可，之后 seek 不会跨过这条线。
    pub fn mark_floor(&self) {
        let w = self.w.0.load(Ordering::Acquire);
        self.floor.0.store(w, Ordering::Release);
        let r = self.r.0.load(Ordering::Acquire);
        if w > r {
            self.r.0.store(w, Ordering::Release);
        }
    }

    /// 清空：`r = w`。用于 `end` 与 `set_active(1)`。
    pub fn clear(&self) {
        let w = self.w.0.load(Ordering::Acquire);
        self.r.0.store(w, Ordering::Release);
    }

    /// 空闲裁剪：只保留最近 `keep` 个样本，把更早的可回捞窗口丢弃。
    ///
    /// 只前移读指针，不后退；只在空闲态调用（录音/收尾中调用会跳过未消费音频）。
    /// 不擦缓冲内容，下一次写入会自然覆盖旧样本。
    pub fn trim_to(&self, keep: u64) {
        let w = self.w.0.load(Ordering::Acquire);
        let r = self.r.0.load(Ordering::Acquire);
        let target = w.saturating_sub(keep).min(w);
        if target > r {
            self.r.0.store(target, Ordering::Release);
        }
    }

    /// 本次 `seek_preroll` 实际回捞到的样本数（调用前后 `w - r`）。
    pub fn backlog(&self) -> u64 {
        self.available()
    }

    /// 诊断用：`w` 与 `r` 是否在不同 cache line 上。
    pub fn counters_are_separate(&self) -> bool {
        let dw = &self.w as *const _ as usize;
        let dr = &self.r as *const _ as usize;
        dw.abs_diff(dr) >= 64
    }
}

fn percentile(sorted: &[f64], p: f64) -> f64 {
    if sorted.is_empty() {
        return 0.0;
    }
    let idx = (((sorted.len() - 1) as f64) * p).round() as usize;
    sorted[idx.min(sorted.len() - 1)]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn write_then_read_roundtrip() {
        let ring = Ring::new(1024);
        let data: Vec<i16> = (0..100).collect();
        assert_eq!(ring.write(&data), 0);
        assert_eq!(ring.available(), 100);

        let mut out = vec![0i16; 100];
        assert_eq!(ring.peek(&mut out), 100);
        assert_eq!(out, data);
        // peek 不推进
        assert_eq!(ring.available(), 100);
        ring.commit(100);
        assert_eq!(ring.available(), 0);
    }

    #[test]
    fn peek_does_not_advance_without_commit() {
        let ring = Ring::new(1024);
        let data: Vec<i16> = (0..40).collect();
        ring.write(&data);

        // 模拟 feed_pcm 三次失败：读指针原地不动，重读同一段
        for _ in 0..3 {
            let mut out = vec![0i16; 40];
            assert_eq!(ring.peek(&mut out), 40);
            assert_eq!(out, data, "重试必须读到完全相同的内容");
            assert_eq!(ring.read_pos(), 0);
        }
        ring.commit(40);
        assert_eq!(ring.read_pos(), 40);
    }

    #[test]
    fn overflow_drops_oldest_and_counts() {
        let cap = 64;
        let ring = Ring::new(cap);
        // 写 100 个，前 36 个应被覆盖
        let data: Vec<i16> = (0..100).collect();
        let dropped = ring.write(&data);
        assert_eq!(dropped, 36, "丢最旧：100 - 64");
        assert_eq!(ring.available(), 64);

        let mut out = vec![0i16; 64];
        ring.peek(&mut out);
        assert_eq!(out[0], 36, "最旧的 0..36 被覆盖，起点应为 36");
        assert_eq!(out[63], 99);
    }

    #[test]
    fn has_voice_detects_silence_and_speech() {
        let ring = Ring::new(1024);
        ring.write(&vec![0i16; 320]);
        assert!(!ring.has_voice(320, 300), "全静音不应判为有语音");

        let mut speech = vec![0i16; 320];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);
        assert!(ring.has_voice(320, 300), "周期信号应判为有语音");
    }

    fn tone(n: usize, amp: i16) -> Vec<i16> {
        (0..n)
            .map(|i| if i % 2 == 0 { amp } else { -amp })
            .collect()
    }

    fn speech_then_silence(pre_speech_ms: u64, trailing_silence_ms: u64) -> Vec<i16> {
        let mut v = tone(ms_to_samples(pre_speech_ms) as usize, 800);
        v.extend(std::iter::repeat_n(
            0,
            ms_to_samples(trailing_silence_ms) as usize,
        ));
        v
    }

    #[test]
    fn preroll_selects_128ms_for_short_word_at_edge_after_guard() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(64, 0));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(
            sel.samples,
            ms_to_samples(128),
            "64 ms 短词 + 32 ms 起点护栏应保留 128 ms"
        );
        assert_eq!(sel.last_voice_gap_ms, 0);
        assert_eq!(sel.voiced_blocks, 1);
    }

    #[test]
    fn preroll_rounds_short_voice_up_to_64ms() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(24, 0));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(
            sel.samples,
            ms_to_samples(64),
            "不足 64 ms 应向上补到 64 ms"
        );
        assert_eq!(sel.last_voice_gap_ms, 0);
    }

    #[test]
    fn preroll_trims_leading_silence_but_keeps_contiguous_tail() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        // 128 ms 语音 + 128 ms 静音：语音结束点距按键 128 ms，属于上一句尾巴。
        ring.write(&speech_then_silence(128, 128));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, 0, "末次语音距按键超过 64 ms 应判为上一句尾巴");

        // 192 ms 语音 + 64 ms 静音：结束点仍在 64 ms 窗口内，保留完整后缀。
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(192, 64));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, ms_to_samples(256));
        assert_eq!(sel.last_voice_gap_ms, 64);
    }

    #[test]
    fn preroll_selects_192ms_then_256ms() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(128, 0));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, ms_to_samples(192));
        assert_eq!(sel.voiced_blocks, 2);

        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(256, 0));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, ms_to_samples(256));
        assert_eq!(sel.voiced_blocks, 4);
    }

    #[test]
    fn preroll_rejects_low_level_noise_only() {
        let ring = Ring::new(16_384);
        let mut v = vec![0i16; ms_to_samples(1_000) as usize];
        v.extend(tone(ms_to_samples(256) as usize, 50));
        ring.write(&v);
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, 0, "低电平噪声不应被当成语音");
    }

    #[test]
    fn preroll_adaptive_floor_does_not_swallow_speech_after_noise() {
        let ring = Ring::new(16_384);
        let mut v = tone(ms_to_samples(1_000) as usize, 60); // 持续底噪
        v.extend(tone(ms_to_samples(128) as usize, 900)); // 明显高于底噪的语音
        ring.write(&v);
        let sel = ring.select_preroll(ms_to_samples(128));
        assert_eq!(sel.samples, ms_to_samples(128));
        assert!(
            sel.threshold_rms > 140.0,
            "门限应随底噪抬高：{}",
            sel.threshold_rms
        );
        assert!(
            sel.threshold_rms < 900.0,
            "门限不应高到吞掉语音：{}",
            sel.threshold_rms
        );
    }

    #[test]
    fn write_larger_than_capacity_keeps_tail() {
        let ring = Ring::new(64);
        let data: Vec<i16> = (0..1000).collect();
        let dropped = ring.write(&data);
        assert_eq!(dropped, 1000 - 64);
        let mut out = vec![0i16; 64];
        ring.peek(&mut out);
        assert_eq!(out[0], 1000 - 64);
        assert_eq!(out[63], 999);
    }

    #[test]
    fn preroll_cold_start_gives_what_it_has() {
        let ring = Ring::new(16384);
        // 只有 100 ms（1600 样本），要 320 ms
        let data = vec![7i16; 1600];
        ring.write(&data);
        let pos = ring.seek_preroll(ms_to_samples(320));
        // 起点被夹到 w - cap 的下界之上；实际可回捞 1600，所以 r 应为 0
        assert_eq!(pos, 0);
        assert_eq!(ring.backlog(), 1600);
    }

    #[test]
    fn preroll_exact_320ms() {
        let ring = Ring::new(16384);
        // 写 1 s，读指针停在 0
        let data = vec![1i16; 16000];
        ring.write(&data);
        let pos = ring.seek_preroll(ms_to_samples(320));
        assert_eq!(pos, 16000 - 5120);
        assert_eq!(ring.backlog(), 5120);
    }

    #[test]
    fn preroll_can_rewind_but_not_before_floor() {
        let ring = Ring::new(16384);
        ring.write(&vec![1i16; 16000]);
        let _pos1 = ring.seek_preroll(ms_to_samples(320));
        ring.commit(1000);
        // 再 seek：允许回退到 w-320ms，保证 end 后流常开也能回捞按键前音频。
        let pos2 = ring.seek_preroll(ms_to_samples(320));
        assert_eq!(pos2, ring.write_pos() - ms_to_samples(320));
        // floor 之后不得再回退。
        ring.mark_floor();
        let pos3 = ring.seek_preroll(ms_to_samples(320));
        assert_eq!(pos3, ring.write_pos(), "锁屏 floor 之后不允许回捞更早音频");
    }

    #[test]
    fn preroll_clamped_by_capacity() {
        let cap = 1024;
        let ring = Ring::new(cap);
        // 写 10 个整环，r 仍在 0，w - cap 早已超过 preroll
        for _ in 0..10 {
            ring.write(&vec![3i16; cap]);
        }
        let w = ring.write_pos();
        let pos = ring.seek_preroll(ms_to_samples(320)); // 5120 > cap
        assert_eq!(pos, w - cap as u64, "preroll 大于容量时夹到 w - cap");
    }

    #[test]
    fn wrap_around_preserves_order() {
        let cap = 128;
        let ring = Ring::new(cap);
        let mut expect: i16 = 0;
        for round in 0..50 {
            let chunk: Vec<i16> = (0..cap as i16).map(|i| i + round * 128).collect();
            let d = ring.write(&chunk);
            assert_eq!(d, 0, "恰好整环写入不丢弃（r 同步跟进）");
            let mut out = vec![0i16; cap];
            assert_eq!(ring.peek(&mut out), cap);
            for (i, v) in out.iter().enumerate() {
                assert_eq!(*v, chunk[i], "round {} idx {}", round, i);
            }
            ring.commit(cap);
            expect = chunk[cap - 1];
        }
        let _ = expect;
    }

    #[test]
    fn clear_sets_r_to_w() {
        let ring = Ring::new(1024);
        ring.write(&vec![5i16; 500]);
        assert_eq!(ring.available(), 500);
        ring.clear();
        assert_eq!(ring.available(), 0);
        let mut out = vec![0i16; 16];
        assert_eq!(ring.peek(&mut out), 0);
    }

    #[test]
    fn idle_trim_keeps_latest_window() {
        let ring = Ring::new(16384);
        ring.write(&vec![7i16; 24_000]);
        assert_eq!(ring.available(), 16_384);
        ring.trim_to(ms_to_samples(1_000));
        assert_eq!(
            ring.available(),
            ms_to_samples(1_000),
            "空闲裁剪只保留最近 1 秒"
        );
        // 下一次 begin 仍能在 1 秒窗口内回捞 256 ms 的 pre-roll。
        let pos = ring.seek_preroll(ms_to_samples(256));
        assert_eq!(pos, ring.write_pos() - ms_to_samples(256));
        // 更短的保留窗口只会继续丢弃，不会把读指针拉回到更早位置。
        ring.trim_to(ms_to_samples(64));
        assert_eq!(
            ring.available(),
            ms_to_samples(64),
            "trim_to 只前移读指针，不回退"
        );
        ring.trim_to(0);
        assert_eq!(ring.available(), 0, "keep=0 等价清空");
    }


    #[test]
    fn voice_marker_finds_first_energy_frame() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; 1_600]); // 100 ms 旧音频，不能算进本轮
        ring.reset_voice_marker();
        ring.write(&vec![0i16; 800]); // 50 ms 前导静音
        let mut speech = vec![0i16; 800];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);

        assert_eq!(ring.voice_onset_ms(), Some(50));
        let pos = ring.seek_voice_onset(0).expect("应能定位到能量起点");
        assert_eq!(pos, 2_400, "100 ms 旧音频 + 50 ms 静音后才是起点");
        assert_eq!(ring.read_pos(), pos);
    }

    #[test]
    fn voice_marker_reset_ignores_previous_speech() {
        let ring = Ring::new(16_384);
        let mut speech = vec![0i16; 800];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);
        // 构造后写入的语音会自然命中；provisional 的语义由 reset 重新划界。
        ring.reset_voice_marker();
        ring.write(&vec![0i16; 1_600]);
        assert!(ring.voice_onset_ms().is_none(), "reset 后的静音不能触发");
        assert!(ring.seek_voice_onset(0).is_none(), "无能量时读指针不应移动");
    }

    #[test]
    fn stale_onset_is_cleared_and_rescanned() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; 1_600]);
        ring.reset_voice_marker();
        // 模拟 reset 与生产者发布之间的窗口：旧 epoch 的 onset 落在新 epoch 之前。
        ring.voice_onset.0.store(1_500, Ordering::Release);
        assert!(ring.voice_onset_ms().is_none());
        assert_eq!(
            ring.voice_onset.0.load(Ordering::Acquire),
            u64::MAX,
            "无效 onset 必须被清回 MAX，否则后续写入永远不再扫描"
        );

        ring.write(&vec![0i16; 800]);
        let mut speech = vec![0i16; 800];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);
        assert_eq!(ring.voice_onset_ms(), Some(50), "清回 MAX 后必须重新命中");
    }

    #[test]
    fn vad_mode_suppresses_raw_onset_and_accepts_external_publish() {
        let ring = Ring::new(16_384);
        ring.set_raw_onset_enabled(false);
        ring.reset_voice_marker();
        let mut speech = vec![0i16; 800];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);
        assert!(
            ring.voice_onset_ms().is_none(),
            "VAD 模式下原始 RMS/peak 不得直接发布 onset"
        );
        assert!(ring.publish_vad_onset(0), "模型确认后应能发布起点");
        assert_eq!(ring.voice_onset_ms(), Some(0));
        assert!(!ring.publish_vad_onset(0), "onset 只能发布一次");
    }

    #[test]
    fn copy_abs_maybe_pads_before_ring_floor() {
        let ring = Ring::new(64);
        ring.write(&vec![7i16; 64]);
        let out = ring.copy_abs_maybe(32, 64);
        assert_eq!(out.len(), 64);
        assert_eq!(out[0], 7);
        assert_eq!(out[31], 7);
        assert_eq!(out[32], 0, "越过写指针的部分补零");
        assert_eq!(out[63], 0);
    }

    #[test]
    fn counters_on_separate_cache_lines() {
        let ring = Ring::new(64);
        assert!(ring.counters_are_separate(), "w 与 r 必须不同 cache line");
        assert_eq!(std::mem::align_of::<Padded>(), 64);
    }

    #[test]
    fn peek_across_boundary_splits_correctly() {
        let cap = 16;
        let ring = Ring::new(cap);
        // 先消耗 10，让 r = 10；再写 10 个绕回的开头
        ring.write(&vec![0i16; 10]);
        ring.commit(10);
        let data: Vec<i16> = (100..110).collect();
        ring.write(&data);
        // r=10, w=20，跨 N 边界（10..16 + 0..4）
        let mut out = vec![0i16; 10];
        assert_eq!(ring.peek(&mut out), 10);
        assert_eq!(out, data);
    }
}
