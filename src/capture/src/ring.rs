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

use std::sync::atomic::{AtomicBool, AtomicI16, AtomicU64, Ordering};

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

/// 一次 peek 的窗口快照：`r` 是本次拷贝起点，`seq` 是当时的重定位代际。
pub struct PeekWindow {
    pub n: usize,
    pub r: u64,
    pub seq: u64,
}

/// 定容环形缓冲。
///
/// 生命周期：`Ring` 本身可被两个线程共享（`&Ring`）。样本区是逐样本原子，
/// 生产者/消费者可以并发触碰同一块内存；读窗口的有效性由 `r_seq` 与写指针
/// 覆盖下界共同校验，调用方不再需要 unsafe 切片访问。
pub struct Ring {
    /// 写计数器（样本，单调）。只有生产者写。
    w: Padded,
    /// 读计数器（样本，单调）。正常由消费者推进；生产者溢出覆盖时也会
    /// `fetch_max` 把 r 推到覆盖下界，避免消费者读到已被覆盖的样本。
    r: Padded,
    /// pre-roll 下限：锁屏等隐私边界推进到当时写位置，之后 seek 不得回退到它之前。
    floor: Padded,
    /// 显式重定位 `r` 的代际；消费者用于拒绝已经失效的读窗口。
    r_seq: Padded,
    /// 本次 provisional 的起点；onset 是相对这条绝对样本轴记录的。
    voice_epoch_start: Padded,
    /// 本次 provisional 第一个有效能量帧的绝对起点；`u64::MAX` 表示尚未检测到。
    voice_onset: Padded,
    /// 仅用于诊断的原始能量起点：即使 VAD 已接管，也记录第一个超过阈值的 5 ms 帧。
    raw_onset: Padded,
    /// 是否允许生产者用原始 RMS/peak 直接发布 onset。
    /// VAD 就绪后由独立线程关闭，改由模型判决发布；VAD 失败时重新打开。
    raw_onset_enabled: AtomicBool,
    /// 定容样本区，长度恒为 2 的幂。
    ///
    /// 用 `AtomicI16` 而不是 `UnsafeCell<[i16]>`：生产者和消费者可能因为
    /// 溢出覆盖而短暂重叠访问同一块内存。逐样本原子读写消除了 Rust 层面的
    /// 数据竞争/UB；逻辑上是否会读到被覆盖的样本，由 `r` 前后校验处理。
    buf: Box<[AtomicI16]>,
    /// 样本容量 N（2 的幂）。
    cap: usize,
    /// `cap - 1`。
    mask: usize,
}

// `Ring` 的字段全部是原子类型，`AtomicI16` 的逐样本读写不需要额外的
// `unsafe impl Sync`；生产者/消费者的逻辑约束仍由调用方保证。

impl Ring {
    /// 以样本数创建。`cap` 必须是 2 的幂且 >= 2。
    pub fn new(cap: usize) -> Self {
        assert!(cap.is_power_of_two(), "cap 必须是 2 的幂，got {}", cap);
        assert!(cap >= 2, "cap 太小");
        Ring {
            w: Padded::new(0),
            r: Padded::new(0),
            r_seq: Padded::new(0),
            floor: Padded::new(0),
            voice_epoch_start: Padded::new(0),
            voice_onset: Padded::new(u64::MAX),
            raw_onset: Padded::new(u64::MAX),
            raw_onset_enabled: AtomicBool::new(true),
            buf: (0..cap).map(|_| AtomicI16::new(0)).collect::<Vec<_>>().into_boxed_slice(),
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

    /// 读指针/写指针之外的重定位代际：`seek_*`、`clear`、`trim_to` 等
    /// 显式改 `r` 的操作会递增。消费者用它判断自己读到的窗口是否已经失效。
    pub fn read_seq(&self) -> u64 {
        self.r_seq.0.load(Ordering::Acquire)
    }

    /// 从环形区间的 `[start, start+len)` 逐样本拷到 `dst[offset..]`。
    /// `start` 是环内下标，调用方已经取模；越界回绕由本函数处理。
    fn copy_ring_range(&self, start: usize, len: usize, dst: &mut [i16], offset: usize) {
        let first = (self.cap - start).min(len);
        for i in 0..first {
            dst[offset + i] = self.buf[start + i].load(Ordering::Relaxed);
        }
        let rest = len - first;
        for i in 0..rest {
            dst[offset + first + i] = self.buf[i].load(Ordering::Relaxed);
        }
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

        // 逐样本 Relaxed 存储：`w` 的 Release store 会把这些写发布给消费者；
        // 消费者用 Acquire load `w`。样本本身不走 slice，避免在溢出窗口里
        // 与读者的 `&[i16]` 形成 Rust 数据竞争。
        let first = (self.cap - start).min(kept.len());
        for i in 0..first {
            self.buf[start + i].store(kept[i], Ordering::Relaxed);
        }
        let rest = kept.len() - first;
        for i in 0..rest {
            self.buf[i].store(kept[first + i], Ordering::Relaxed);
        }

        let new_w = w + kept.len() as u64;
        // 只在本轮 provisional 尚未命中时扫描；一旦命中就不再扫，避免 RT 线程
        // 对后续每条音频都做平方和。命中位置取帧起点，不回溯到静音区。
        let mut onset_candidate = None;
        // raw_onset 只做诊断，不参与任务启动；它帮助区分“用户按下后没马上说话”
        // 与“VAD 模型自身确认慢”。只有还没命中时才扫，命中后不再做平方和。
        if self.raw_onset.0.load(Ordering::Relaxed) == u64::MAX {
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
            let _ = self.raw_onset.0.compare_exchange(
                u64::MAX,
                pos,
                Ordering::Release,
                Ordering::Relaxed,
            );
            if self.raw_onset_enabled.load(Ordering::Relaxed)
                && self.voice_onset.0.load(Ordering::Relaxed) == u64::MAX
            {
                let _ = self.voice_onset.0.compare_exchange(
                    u64::MAX,
                    pos,
                    Ordering::Release,
                    Ordering::Relaxed,
                );
            }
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
                    self.r_seq.0.fetch_add(1, Ordering::Release);
                    r = target;
                    self.r_seq.0.fetch_add(1, Ordering::Release);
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
        self.peek_window(dst).n
    }

    /// 带窗口快照的 peek。`r`/`seq` 是本次拷贝对应的读位置和重定位代际；
    /// 提交时必须把这两个值一起带回，不能用提交时刻的新 r 重新计算。
    pub fn peek_window(&self, dst: &mut [i16]) -> PeekWindow {
        for _ in 0..3 {
            let seq = self.r_seq.0.load(Ordering::Acquire);
            let w = self.w.0.load(Ordering::Acquire);
            let r = self.r.0.load(Ordering::Acquire);
            let avail = w.saturating_sub(r) as usize;
            let n = avail.min(dst.len());
            if n == 0 {
                return PeekWindow { n: 0, r, seq };
            }
            let start = r as usize & self.mask;
            self.copy_ring_range(start, n, dst, 0);
            let seq_after = self.r_seq.0.load(Ordering::Acquire);
            let r_after = self.r.0.load(Ordering::Acquire);
            if seq_after == seq && r_after == r {
                return PeekWindow { n, r, seq };
            }
        }
        PeekWindow { n: 0, r: 0, seq: 0 }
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
        // 单调推进：生产者在溢出时也可能把 r 推到更前面；绝不能把 r 写回去。
        // `fetch_max` 保证并发覆盖时读指针只前进或保持，不会回退。
        let _ = self.r.0.fetch_max(new_r, Ordering::Release);
    }

    /// 带代际和窗口起点校验的 commit：`peek_window` 之后如果控制线程做了
    /// seek/clear，或生产者溢出把 r 推走，这一帧的数据已经不属于新窗口，
    /// 不能再用新 r 加 n 推进读指针。
    pub fn commit_if_same(&self, window: &PeekWindow) -> bool {
        if window.n == 0 {
            return true;
        }
        if self.r_seq.0.load(Ordering::Acquire) != window.seq {
            return false;
        }
        let w = self.w.0.load(Ordering::Acquire);
        let new_r = window.r.saturating_add(window.n as u64).min(w);
        if new_r <= window.r {
            return false;
        }
        // 只在窗口起点仍然等于 peek 时的 r 才推进；若生产者已经溢出推进，
        // CAS 失败，调用方下一轮从新窗口重新开始。
        self.r
            .0
            .compare_exchange(window.r, new_r, Ordering::Release, Ordering::Acquire)
            .is_ok()
    }

    /// 开始一轮 provisional：把当前写位置作为绝对起点，清掉上一轮命中。
    ///
    /// 只由控制线程在按下时调用。生产者在同一时刻可能正在写；旧写入即使把
    /// onset 抢在 reset 之后写进来，也会因为落在 `voice_epoch_start` 之前而被
    /// `voice_onset_ms` 判为无效，不会把上一段误算成本段。
    pub fn reset_voice_marker(&self) {
        let w = self.w.0.load(Ordering::Acquire);
        self.voice_onset.0.store(u64::MAX, Ordering::Release);
        self.raw_onset.0.store(u64::MAX, Ordering::Release);
        self.voice_epoch_start.0.store(w, Ordering::Release);
    }

    /// 从“当前写位置往前 preroll”开始重新找首个有效语音。
    /// 快速重按的第二段需要把 epoch 起点放回 release，否则 press 之前
    /// 已经出现的首字会被 floor 挡掉。
    pub fn reset_voice_marker_at(&self, preroll: u64) {
        let w = self.w.0.load(Ordering::Acquire);
        let start = w.saturating_sub(preroll);
        self.voice_onset.0.store(u64::MAX, Ordering::Release);
        self.raw_onset.0.store(u64::MAX, Ordering::Release);
        self.voice_epoch_start.0.store(start, Ordering::Release);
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
        // 若生产者在拷贝期间溢出并推进了 r，[s, s+n) 可能已被覆盖：
        // 丢弃这次结果并重试，宁可晚一窗，也不把撕裂音频送进 VAD。
        for _ in 0..3 {
            let w_before = self.w.0.load(Ordering::Acquire);
            let ring_start = s as usize & self.mask;
            self.copy_ring_range(ring_start, n, &mut out, offset);
            let w_after = self.w.0.load(Ordering::Acquire);
            // 生产者的覆盖下界是 w - cap；只要它没有越过 s，[s,s+n) 就仍然有效。
            if s >= w_after.saturating_sub(self.cap as u64) {
                return out;
            }
            if w_after == w_before {
                return out;
            }
        }
        // 连续与生产者竞争，返回零填充；VAD 会把它当成静音，不会误触发。
        out.fill(0);
        out
    }

    /// 本次 provisional 首个有效能量帧距起点的毫秒数；未检测到返回 None。
    /// 仅诊断：原始 5 ms 能量起点距 epoch 的毫秒数；未命中返回 None。
    pub fn raw_onset_ms(&self) -> Option<u64> {
        let onset = self.raw_onset.0.load(Ordering::Acquire);
        if onset == u64::MAX {
            return None;
        }
        let epoch = self.voice_epoch_start.0.load(Ordering::Acquire);
        if onset < epoch {
            return None;
        }
        Some((onset - epoch) * 1000 / SAMPLE_RATE)
    }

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
        self.seek_voice_onset_gated(lead_ms, 0.0)
    }

    /// 同 `seek_voice_onset`，但对 `lead_ms` 的前导段做一次能量有声检查。
    /// 前导段没有超过 `threshold` 的 20 ms 帧时，回退到 onset 本身，不把
    /// 按键静音或环境底噪当作 pre-roll 上传。`threshold <= 0` 表示不检查。
    pub fn seek_voice_onset_gated(&self, lead_ms: u64, threshold: f64) -> Option<u64> {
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
        let mut target = onset
            .saturating_sub(lead)
            .max(epoch)
            .max(floor)
            .max(ring_floor)
            .min(w);
        if threshold > 0.0 && target < onset
            && !self.range_has_voice(target, onset, threshold)
        {
            target = onset;
        }
        self.r_seq.0.fetch_add(1, Ordering::Release);
        self.r.0.store(target, Ordering::Release);
        self.r_seq.0.fetch_add(1, Ordering::Release);
        Some(target)
    }

    /// 只读检查绝对区间 `[start, end)` 是否有超过阈值的 20 ms 帧。
    fn range_has_voice(&self, start: u64, end: u64, threshold: f64) -> bool {
        let w = self.w.0.load(Ordering::Acquire);
        let floor = w.saturating_sub(self.cap as u64);
        let s = start.max(floor);
        let e = end.min(w);
        if e <= s {
            return false;
        }
        let len = (e - s) as usize;
        let buf = self.copy_abs_maybe(s, len);
        let frame = (SAMPLE_RATE / 50) as usize; // 20 ms
        for chunk in buf.chunks(frame) {
            if chunk.len() < frame / 2 {
                break;
            }
            let sum: f64 = chunk.iter().map(|&x| (x as f64) * (x as f64)).sum();
            let rms = (sum / chunk.len() as f64).sqrt();
            if rms >= threshold {
                return true;
            }
        }
        false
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
        // 读区间可能在拷贝途中被生产者覆盖；r 一变就重来。
        for _ in 0..3 {
            let r_before = self.r.0.load(Ordering::Acquire);
            self.copy_ring_range(start, n, &mut buf, 0);
            if self.r.0.load(Ordering::Acquire) == r_before {
                break;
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
        // 调用方通常已把窗口限制在 [w-cap, w)；这里仍做一次 r 校验，
        // 防止生产者在我们拷贝时溢出覆盖。校验失败时重试，最多三次。
        for _ in 0..3 {
            let w_before = self.w.0.load(Ordering::Acquire);
            self.copy_ring_range(offset, len, &mut out, 0);
            let w_after = self.w.0.load(Ordering::Acquire);
            if start >= w_after.saturating_sub(self.cap as u64) {
                return out;
            }
            if w_after == w_before {
                return out;
            }
        }
        out.fill(0);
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
            self.r_seq.0.fetch_add(1, Ordering::Release);
            self.r.0.store(target, Ordering::Release);
            self.r_seq.0.fetch_add(1, Ordering::Release);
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
            self.r_seq.0.fetch_add(1, Ordering::Release);
            self.r.0.store(w, Ordering::Release);
            self.r_seq.0.fetch_add(1, Ordering::Release);
        }
    }

    /// 清空：`r = w`。用于 `end` 与 `set_active(1)`。
    pub fn clear(&self) {
        let w = self.w.0.load(Ordering::Acquire);
        self.r_seq.0.fetch_add(1, Ordering::Release);
        self.r.0.store(w, Ordering::Release);
        self.r_seq.0.fetch_add(1, Ordering::Release);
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
            self.r_seq.0.fetch_add(1, Ordering::Release);
            self.r.0.store(target, Ordering::Release);
            self.r_seq.0.fetch_add(1, Ordering::Release);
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
#[path = "ring_tests.rs"]
mod tests;
