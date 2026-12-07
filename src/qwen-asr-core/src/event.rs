//! 归一化事件模型（§6.1）。事件与服务端协议解耦，C ABI 层只消费本枚举。

/// 累计用量快照；仅内部记录与后期指标，本期不跨 C ABI 上抛（§6.1）。
#[derive(Debug, Clone, Default)]
#[allow(dead_code)]
pub(crate) struct TaskUsage {
    pub duration: Option<f64>,
    pub input_tokens: Option<u64>,
    pub output_tokens: Option<u64>,
    pub total_tokens: Option<u64>,
}

/// 归一化事件，对应 C 侧 `QwenAsrEventType`（§6.2 一一对应）。
#[derive(Debug, Clone)]
#[allow(dead_code)]
pub(crate) enum AsrEvent {
    /// 任务已就绪（收到 task-started）。
    TaskStarted,
    /// 任务正常结束（收到 task-finished）。
    TaskFinished { usage: Option<TaskUsage> },
    /// 任务失败（收到 task-failed）。
    TaskFailed { code: String, message: String },
    /// 链路丢失。
    ConnectionLost,
    /// 链路已重连成功（不代表旧任务已恢复）。
    Reconnected,
    /// 句子开始。
    SentenceBegin { sentence_id: u64 },
    /// 流式中间结果。
    Intermediate { sentence_id: u64, text: String },
    /// 输入电平（16k 输出域，每 `rms_emit_ms` 一条）。
    Rms {
        level_permille: u32,
        sample_begin: u64,
        sample_end: u64,
    },
    /// 已交付一个上行块（含收尾残块）。
    AudioBlock {
        samples: u32,
        sample_begin: u64,
        sample_end: u64,
    },
    /// 句子最终结果。
    SentenceFinal {
        sentence_id: u64,
        text: String,
        begin_ms: Option<i64>,
        end_ms: Option<i64>,
    },
}

impl AsrEvent {
    /// 事件是否携带句子文本（用于 C 侧填充 text 指针）。
    pub(crate) fn sentence_id(&self) -> Option<u64> {
        match self {
            AsrEvent::SentenceBegin { sentence_id }
            | AsrEvent::Intermediate { sentence_id, .. }
            | AsrEvent::SentenceFinal { sentence_id, .. } => Some(*sentence_id),
            _ => None,
        }
    }

    pub(crate) fn text(&self) -> Option<&str> {
        match self {
            AsrEvent::Intermediate { text, .. } | AsrEvent::SentenceFinal { text, .. } => Some(text),
            _ => None,
        }
    }

    pub(crate) fn begin_ms(&self) -> Option<i64> {
        match self {
            AsrEvent::SentenceFinal { begin_ms, .. } => *begin_ms,
            _ => None,
        }
    }

    pub(crate) fn end_ms(&self) -> Option<i64> {
        match self {
            AsrEvent::SentenceFinal { end_ms, .. } => *end_ms,
            _ => None,
        }
    }

    /// RMS / AUDIO_BLOCK 的 16k 样本区间（半开）。
    pub(crate) fn sample_range(&self) -> Option<(u64, u64)> {
        match self {
            AsrEvent::Rms {
                sample_begin,
                sample_end,
                ..
            }
            | AsrEvent::AudioBlock {
                sample_begin,
                sample_end,
                ..
            } => Some((*sample_begin, *sample_end)),
            _ => None,
        }
    }

    /// 仅 RMS 携带电平（0–1000 千分比）。
    pub(crate) fn level_permille(&self) -> Option<u32> {
        match self {
            AsrEvent::Rms { level_permille, .. } => Some(*level_permille),
            _ => None,
        }
    }

    pub(crate) fn error(&self) -> Option<(&str, &str)> {
        match self {
            AsrEvent::TaskFailed { code, message } => Some((code, message)),
            _ => None,
        }
    }
}
