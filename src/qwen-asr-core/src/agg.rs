//! 上行聚合：把任意偶数字节的 PCM 攒成固定长度的上行帧。
//!
//! 4.0 的 `feed_pcm` 只校验"偶数字节"——帧长是 ASR 与云端之间的事，采集层不知道。
//! 所以这里承担两件事：
//!  1. 跨调用累积：一块不够一帧就留着，下次接着拼，**不清零、不丢弃**；
//!  2. 首帧直发：任务的第一块音频原样上行，否则首字要多等一个帧长。
//!
//! 可测不变量（开发指导 §7 那条）：`received = sent + queued + tail_dropped`。

/// 允许的上行帧长（毫秒）。与 `cfg.debug.uplink_frame_ms` 的取值范围一致。
pub const FRAME_MS_ALLOWED: [u32; 4] = [100, 128, 160, 192];

/// 16 kHz 下每毫秒 16 个样本，S16 每样本 2 字节 → 32 字节/毫秒。
pub const fn frame_bytes_for_ms(ms: u32) -> usize {
    ms as usize * 32
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AggError {
    /// 帧长不在 {100,128,160,192}
    BadFrameMs,
}

/// 一次 push 前的可回滚快照：队列拒收时恢复，保证“重试同一段音频”不重复、
/// 也不把半批状态留在聚合器里。
#[derive(Debug, Clone)]
pub struct AggSnapshot {
    pending: Vec<u8>,
    first_direct: bool,
    received: u64,
    sent: u64,
}

#[derive(Debug)]
pub struct Agg {
    frame_bytes: usize,
    /// 尚未凑满一帧的残留字节。
    pending: Vec<u8>,
    /// 首帧是否还没发过（首帧直发，不聚合）。
    first_direct: bool,
    pub received: u64,
    pub sent: u64,
    /// 任务结束被动丢掉的字节（只有在宿主选择"丢弃"策略时才会非零）。
    pub tail_dropped: u64,
}

impl Agg {
    pub fn new(frame_ms: u32) -> Result<Self, AggError> {
        if !FRAME_MS_ALLOWED.contains(&frame_ms) {
            return Err(AggError::BadFrameMs);
        }
        Ok(Self {
            frame_bytes: frame_bytes_for_ms(frame_ms),
            pending: Vec::with_capacity(frame_bytes_for_ms(192)),
            first_direct: true,
            received: 0,
            sent: 0,
            tail_dropped: 0,
        })
    }

    pub fn snapshot(&self) -> AggSnapshot {
        AggSnapshot {
            pending: self.pending.clone(),
            first_direct: self.first_direct,
            received: self.received,
            sent: self.sent,
        }
    }

    pub fn restore(&mut self, s: AggSnapshot) {
        self.pending = s.pending;
        self.first_direct = s.first_direct;
        self.received = s.received;
        self.sent = s.sent;
    }

    pub fn frame_bytes(&self) -> usize {
        self.frame_bytes
    }

    /// 当前残留字节数（不含已切出的整帧）。
    pub fn queued(&self) -> usize {
        self.pending.len()
    }

    /// 追加一块音频，把能切出的整帧追加到 `out`。
    ///
    /// `out` 里是**连续拼接**的整帧，调用方按 `frame_bytes` 自行切分上行。
    /// 返回本次切出的整帧数。`data` 必须是偶数字节（调用方已校验）。
    pub fn push(&mut self, data: &[u8], out: &mut Vec<u8>) -> usize {
        debug_assert!(data.len() % 2 == 0, "feed_pcm 已校验偶数字节");
        self.received += data.len() as u64;

        // 首帧直发：原样上行，不进聚合缓冲。长度可以不是 frame_bytes。
        if self.first_direct {
            if data.is_empty() {
                return 0;
            }
            out.extend_from_slice(data);
            self.sent += data.len() as u64;
            self.first_direct = false;
            return 1;
        }

        self.pending.extend_from_slice(data);
        let mut frames = 0;
        while self.pending.len() >= self.frame_bytes {
            // 只搬走一整帧，剩余留在 pending。
            let rest = self.pending.split_off(self.frame_bytes);
            out.extend_from_slice(&self.pending);
            self.pending = rest;
            // split_off 之后 self.pending 正好是一帧
            self.sent += self.frame_bytes as u64;
            frames += 1;
        }
        frames
    }

    /// 任务结束时取走不足一帧的残留（"直发"策略）。
    ///
    /// 取走后缓冲清空；返回的字节数可能是 0，也可能是 1..frame_bytes 之间的偶数。
    pub fn take_tail(&mut self) -> Vec<u8> {
        let tail = std::mem::take(&mut self.pending);
        self.sent += tail.len() as u64;
        self.pending = Vec::with_capacity(self.frame_bytes);
        tail
    }

    /// 任务结束时丢弃残留（只在服务端拒绝变长块时使用）。
    pub fn drop_tail(&mut self) -> usize {
        let n = self.pending.len();
        self.pending.clear();
        self.tail_dropped += n as u64;
        n
    }

    /// 新任务开始：首帧直发重新生效，残留清空（残留属于上一个任务，不能带过来）。
    pub fn reset_for_task(&mut self) {
        self.pending.clear();
        self.first_direct = true;
        self.received = 0;
        self.sent = 0;
        self.tail_dropped = 0;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_bytes_arithmetic() {
        assert_eq!(frame_bytes_for_ms(100), 3200);
        assert_eq!(frame_bytes_for_ms(128), 4096);
        assert_eq!(frame_bytes_for_ms(160), 5120);
        assert_eq!(frame_bytes_for_ms(192), 6144);
    }

    #[test]
    fn rejects_bad_frame_ms() {
        for ms in [0, 99, 120, 193, 250] {
            assert_eq!(Agg::new(ms).unwrap_err(), AggError::BadFrameMs);
        }
    }

    #[test]
    fn snapshot_restores_after_rejected_batch() {
        let mut a = Agg::new(128).unwrap();
        let mut out = Vec::new();
        a.push(&[7u8; 8192], &mut out);
        let before = a.snapshot();
        out.clear();
        let n = a.push(&[8u8; 8192], &mut out);
        assert_eq!(n, 2);
        a.restore(before);
        // 回滚后与拒绝前完全一致：再次 push 同一段生成同样的两帧，不重复。
        out.clear();
        let n2 = a.push(&[8u8; 8192], &mut out);
        assert_eq!(n2, 2);
        assert_eq!(out.len(), 8192);
    }

    #[test]
    fn first_chunk_goes_out_verbatim() {
        let mut a = Agg::new(128).unwrap();
        let mut out = Vec::new();
        let n = a.push(&[0u8; 122], &mut out); // 61 ms，不是整帧
        assert_eq!(n, 1);
        assert_eq!(out.len(), 122);
        assert_eq!(a.queued(), 0);
    }

    #[test]
    fn carries_remainder_across_calls() {
        let mut a = Agg::new(128).unwrap(); // 4096 B
        let mut out = Vec::new();
        a.push(&[0u8; 4096], &mut out); // 首帧直发
        out.clear();
        assert_eq!(a.push(&[1u8; 1000], &mut out), 0);
        assert_eq!(a.queued(), 1000);
        assert_eq!(a.push(&[2u8; 1000], &mut out), 0);
        assert_eq!(a.queued(), 2000);
        assert_eq!(a.push(&[3u8; 2000], &mut out), 0); // 累计 4000，还差 96
        assert_eq!(a.queued(), 4000);
        assert_eq!(a.push(&[4u8; 96], &mut out), 1); // 4096 → 出一帧
        assert_eq!(out.len(), 4096);
        assert_eq!(a.queued(), 0);
    }

    #[test]
    fn multiple_frames_in_one_call() {
        let mut a = Agg::new(128).unwrap();
        let mut out = Vec::new();
        a.push(&[0u8; 4096], &mut out);
        out.clear();
        let n = a.push(&[5u8; 4096 * 3 + 100], &mut out);
        assert_eq!(n, 3);
        assert_eq!(out.len(), 4096 * 3);
        assert_eq!(a.queued(), 100);
    }

    #[test]
    fn odd_soxr_clusters_work() {
        // soxr HQ 在 48k→16k 下每批吐 ~490 样本（980 B），成簇喂养必须能拼上
        let mut a = Agg::new(128).unwrap();
        let mut out = Vec::new();
        a.push(&[0u8; 980], &mut out);
        out.clear();
        let mut total = 0usize;
        for _ in 0..5 {
            let n = a.push(&[7u8; 980], &mut out);
            if n > 0 {
                total += n;
            }
        }
        // 5×980 = 4900 ≥ 4096 → 一帧
        assert_eq!(total, 1);
        assert_eq!(a.queued(), 4900 - 4096);
    }

    #[test]
    fn tail_taken_on_end() {
        let mut a = Agg::new(128).unwrap();
        let mut out = Vec::new();
        a.push(&[0u8; 4096], &mut out);
        out.clear();
        a.push(&[9u8; 1234], &mut out);
        assert_eq!(a.queued(), 1234);
        let tail = a.take_tail();
        assert_eq!(tail.len(), 1234);
        assert_eq!(a.queued(), 0);
        assert_eq!(a.tail_dropped, 0);
    }

    #[test]
    fn conservation_holds() {
        fn check(frame_ms: u32, chunks: &[(usize, u8)], use_tail: bool) {
            let fb = frame_bytes_for_ms(frame_ms);
            let mut a = Agg::new(frame_ms).unwrap();
            let mut out = Vec::new();
            for (len, fill) in chunks {
                let n = a.push(&vec![*fill; *len], &mut out);
                assert!(n <= (*len / fb) + 1);
            }
            let tail = if use_tail { a.take_tail() } else { Vec::new() };
            if !use_tail {
                a.drop_tail();
            }
            assert_eq!(
                a.received,
                (out.len() as u64) + (tail.len() as u64) + a.tail_dropped,
                "received = sent + tail + dropped 不成立（frame_ms={frame_ms}）"
            );
        }
        check(100, &[(1600, 1), (1600, 2), (1600, 3)], true);
        check(128, &[(980, 1), (980, 2), (980, 3), (980, 4)], true);
        check(192, &[(100, 1), (6100, 2)], false);
        check(160, &[(5120, 1), (100, 2)], false);
    }

    #[test]
    fn queue_never_exceeds_frame_minus_two() {
        const FB: usize = 4096;
        let mut a = Agg::new(128).unwrap();
        let mut out = Vec::new();
        a.push(&[0u8; FB], &mut out); // 首帧
        for _ in 0..100 {
            a.push(&[3u8; 4096], &mut out);
            assert!(a.queued() < FB, "残留必须小于一帧：{}", a.queued());
        }
    }
}
