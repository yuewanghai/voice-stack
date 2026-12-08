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
use std::sync::atomic::{AtomicU64, Ordering};

/// 16 kHz / mono / S16 下 1024 ms 的样本数。必须是 2 的幂。
pub const DEFAULT_CAPACITY_SAMPLES: usize = 16_384;

/// 32 ms 预读的样本数（1024 ms 容量的 1/32）。仅用于测试对齐。
pub const SAMPLE_RATE: u64 = 16_000;

/// 把毫秒折算成样本数（16 kHz 域）。
pub const fn ms_to_samples(ms: u64) -> u64 {
    ms * SAMPLE_RATE / 1000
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
        let kept = if n > self.cap { &src[n - self.cap..] } else { src };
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
        // Release：保证上面的缓冲写入对看到 new_w 的消费者可见。
        self.w.0.store(new_w, Ordering::Release);

        // 维持不变量 w - r <= cap：溢出时由**生产者**单向推进 r（只前不退）。
        // 这是 write 里唯一碰 r 的地方；正常路径 r 完全由消费者掌管。
        let mut r = self.r.0.load(Ordering::Acquire);
        let r_before = r;
        let target = new_w.saturating_sub(self.cap as u64);
        while r < target {
            match self.r.0.compare_exchange_weak(
                r,
                target,
                Ordering::Release,
                Ordering::Acquire,
            ) {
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
        let target = w
            .saturating_sub(preroll)
            .max(ring_floor)
            .max(floor);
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
