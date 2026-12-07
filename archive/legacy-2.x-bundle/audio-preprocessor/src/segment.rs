//! 语音段状态机（对应设计规范 §7.2、§7.3）
//!
//! 时间基准统一为「输出域全局样本索引」，不是"第几个 VAD 窗口"，因此碎片组合
//! （3.125× / 6.4×）只影响判定延迟上限，不影响时间戳正确性。

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SegState {
    Idle,
    Pending,
    Speech,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SegEvent {
    /// 判定进入语音段，起点已回填 pre-roll
    SpeechStart { begin: u64 },
    /// 判定段结束，终点为最后一个语音帧的末尾
    SpeechEnd { end: u64 },
}

pub struct Segmenter {
    pub state: SegState,
    frame_samples: u64,
    min_speech_frames: u32,
    pad_frames: u32,
    pre_roll_samples: u64,
    pending: u32,
    silence: u32,
    /// 当前段起点（已含 pre-roll，或为 0）
    seg_begin: u64,
    /// 最后一个语音帧的末尾
    last_voiced_end: u64,
}

impl Segmenter {
    pub fn new(frame_samples: usize, min_speech_ms: u32, pad_ms: u32, pre_roll_ms: u32) -> Self {
        let fs = frame_samples as u64;
        // 分钟级参数一律换算成"帧数"，按样本计数定义，保证换后端时行为不突变（§7.1）
        let min_ms = min_speech_ms.max(1) as u64;
        let pad_ms = pad_ms.max(1) as u64;
        let min_frames = (min_ms * 16).div_ceil(fs).max(1) as u32;
        let pad_frames = (pad_ms * 16).div_ceil(fs).max(1) as u32;
        Self {
            state: SegState::Idle,
            frame_samples: fs,
            min_speech_frames: min_frames,
            pad_frames,
            pre_roll_samples: (pre_roll_ms as u64) * 16,
            pending: 0,
            silence: 0,
            seg_begin: 0,
            last_voiced_end: 0,
        }
    }

    pub fn begin(&self) -> u64 {
        self.seg_begin
    }

    pub fn min_speech_frames(&self) -> u32 {
        self.min_speech_frames
    }

    pub fn reset(&mut self) {
        *self = Self::new(
            self.frame_samples as usize,
            (self.min_speech_frames as u64 * self.frame_samples / 16) as u32,
            (self.pad_frames as u64 * self.frame_samples / 16) as u32,
            (self.pre_roll_samples / 16) as u32,
        );
    }

    /// 送入一帧判定结果。`frame_begin` 是该帧在输出域的起始样本索引。
    pub fn feed(&mut self, speech: bool, frame_begin: u64) -> Option<SegEvent> {
        let frame_end = frame_begin + self.frame_samples;
        match self.state {
            SegState::Idle => {
                if speech {
                    self.state = SegState::Pending;
                    self.pending = 1;
                    self.seg_begin = frame_begin.saturating_sub(self.pre_roll_samples);
                    self.last_voiced_end = frame_end;
                }
                None
            }
            SegState::Pending => {
                if speech {
                    self.pending += 1;
                    self.last_voiced_end = frame_end;
                    if self.pending >= self.min_speech_frames {
                        self.state = SegState::Speech;
                        self.silence = 0;
                        return Some(SegEvent::SpeechStart {
                            begin: self.seg_begin,
                        });
                    }
                } else {
                    // 短促噪声被过滤，段不成立
                    self.state = SegState::Idle;
                    self.pending = 0;
                }
                None
            }
            SegState::Speech => {
                if speech {
                    self.silence = 0;
                    self.last_voiced_end = frame_end;
                } else {
                    self.silence += 1;
                    if self.silence >= self.pad_frames {
                        self.state = SegState::Idle;
                        self.pending = 0;
                        return Some(SegEvent::SpeechEnd {
                            end: self.last_voiced_end,
                        });
                    }
                }
                None
            }
        }
    }

    /// flush 时强制闭合当前段（若在语音段内）。
    pub fn close(&mut self) -> Option<SegEvent> {
        if self.state == SegState::Speech {
            self.state = SegState::Idle;
            self.pending = 0;
            self.silence = 0;
            return Some(SegEvent::SpeechEnd {
                end: self.last_voiced_end,
            });
        }
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn seg() -> Segmenter {
        // 32 ms 帧、96 ms 判入、96 ms 判出、192 ms pre-roll
        Segmenter::new(512, 96, 96, 192)
    }

    #[test]
    fn short_noise_is_filtered() {
        let mut s = seg();
        assert!(s.feed(true, 0).is_none());
        assert!(s.feed(false, 512).is_none());
        assert_eq!(s.state, SegState::Idle);
    }

    #[test]
    fn three_frames_trigger_speech_start_with_preroll() {
        let mut s = seg();
        let mut ev = None;
        for i in 0..3u64 {
            ev = s.feed(true, i * 512);
        }
        match ev {
            Some(SegEvent::SpeechStart { begin }) => assert_eq!(begin, 0), // 首帧起，pre-roll 回填到 0
            other => panic!("unexpected {other:?}"),
        }
        assert_eq!(s.state, SegState::Speech);
    }

    #[test]
    fn pad_closes_segment_at_last_voiced_end() {
        let mut s = seg();
        for i in 0..3u64 {
            s.feed(true, i * 512);
        }
        // 96ms / 32ms = 3 帧静音
        let mut ev = None;
        for i in 3..6u64 {
            ev = s.feed(false, i * 512);
        }
        match ev {
            Some(SegEvent::SpeechEnd { end }) => assert_eq!(end, 3 * 512),
            other => panic!("unexpected {other:?}"),
        }
        assert_eq!(s.state, SegState::Idle);
    }

    #[test]
    fn speech_within_pad_does_not_split() {
        let mut s = seg();
        for i in 0..3u64 {
            s.feed(true, i * 512);
        }
        s.feed(false, 3 * 512);
        s.feed(false, 4 * 512);
        let ev = s.feed(true, 5 * 512);
        assert!(ev.is_none());
        assert_eq!(s.state, SegState::Speech);
    }

    #[test]
    fn close_emits_end_for_open_segment() {
        let mut s = seg();
        for i in 0..3u64 {
            s.feed(true, i * 512);
        }
        assert!(matches!(s.close(), Some(SegEvent::SpeechEnd { .. })));
        assert_eq!(s.state, SegState::Idle);
    }
}
