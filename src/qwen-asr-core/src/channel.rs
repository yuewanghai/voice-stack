//! 命令通道与有界音频队列（§5.2、§9）。
//!
//! C ABI 线程通过 `try_send` 投递命令与帧，不阻塞音频线程；
//! 权威状态与二次校验只在会话异步任务内进行（§5.3）。

use crate::config::ContextMessage;
use crate::error::CoreError;
use std::collections::VecDeque;

/// 投递到会话任务的命令。
#[derive(Debug, Clone)]
pub(crate) enum Command {
    /// start_task()
    StartTask,
    /// finish_task()；`tail` 是与 finish 同一条命令的残尾，保证尾帧先于 finish-task。
    FinishTask { tail: Vec<u8> },
    /// update_context()
    UpdateContext(Vec<ContextMessage>),
    /// configure 后预热建链（不建任务）；失败静默（§19.3）。
    Prewarm,
    /// cancel()：中止当前启动尝试，保留可复用链路。
    Cancel,
    /// reset()：全量清理。
    Reset,
    /// 音频帧（16k / mono / 裸 s16le）。单帧命令，保留给内部/兼容路径。
    FeedPcm(Vec<u8>),
    /// 一次调用切出的整帧批。要么整批入队，要么整批拒绝（禁止部分入队）。
    FeedFrames(Vec<Vec<u8>>),
    /// free()：优雅关闭。
    Shutdown,
}

/// 音频帧队列的入队结果。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum EnqueueOutcome {
    /// 已入队。
    Enqueued,
    /// 丢弃最旧帧后放入新帧（DropOldest）。
    DroppedOldest,
    /// 拒绝新帧（DropNewest / Reject 语义下不入队）。
    Rejected,
}

/// 有界音频队列，按背压策略处理溢出。
pub(crate) struct AudioQueue {
    frames: VecDeque<Vec<u8>>,
    capacity: usize,
    /// 累计成功入队帧数（含替换最旧后的新帧）。
    enqueued: u64,
    /// 累计被丢弃的最旧帧数（DropOldest 替换路径）。
    dropped_oldest: u64,
    /// 累计被拒绝的新帧数（Reject / DropNewest / 启动期保头部拒新）。
    rejected: u64,
}

impl AudioQueue {
    pub(crate) fn new(capacity: usize) -> Self {
        Self {
            frames: VecDeque::with_capacity(capacity),
            capacity,
            enqueued: 0,
            dropped_oldest: 0,
            rejected: 0,
        }
    }

    /// 调整容量上限；超容量时保尾部（最新帧）丢弃最旧。仅在队列为空的任务边界调用。
    pub(crate) fn set_capacity(&mut self, capacity: usize) {
        self.capacity = capacity.max(1);
        while self.frames.len() > self.capacity {
            self.frames.pop_front();
        }
    }

    pub(crate) fn is_full(&self) -> bool {
        self.frames.len() >= self.capacity
    }

    /// 当前队列深度（待发帧数）。
    #[allow(dead_code)]
    pub(crate) fn depth(&self) -> usize {
        self.frames.len()
    }

    /// 内部背压统计：(累计入队, 丢弃最旧, 拒绝新帧)。本期仅内部可读，不跨 C ABI 上抛（§11.3）。
    #[allow(dead_code)]
    pub(crate) fn stats(&self) -> (u64, u64, u64) {
        (self.enqueued, self.dropped_oldest, self.rejected)
    }

    /// 弹出最旧一帧供发送。
    pub(crate) fn pop_oldest(&mut self) -> Option<Vec<u8>> {
        self.frames.pop_front()
    }

    /// 清空队列（cancel / reset 路径）。
    pub(crate) fn clear(&mut self) {
        self.frames.clear();
    }

    /// 按策略入队。`drop_oldest_allowed` 为 false 时（启动期保头部），
    /// 不允许丢弃最旧帧，等价拒新帧。
    pub(crate) fn push(
        &mut self,
        frame: Vec<u8>,
        policy: crate::config::BackpressurePolicy,
        drop_oldest_allowed: bool,
    ) -> Result<EnqueueOutcome, CoreError> {
        if !self.is_full() {
            self.frames.push_back(frame);
            self.enqueued += 1;
            return Ok(EnqueueOutcome::Enqueued);
        }
        match policy {
            crate::config::BackpressurePolicy::Reject => {
                self.rejected += 1;
                Err(CoreError::QueueFull)
            }
            crate::config::BackpressurePolicy::DropNewest => {
                self.rejected += 1;
                Ok(EnqueueOutcome::Rejected)
            }
            crate::config::BackpressurePolicy::DropOldest => {
                if drop_oldest_allowed {
                    self.frames.pop_front();
                    self.dropped_oldest += 1;
                    self.frames.push_back(frame);
                    self.enqueued += 1;
                    Ok(EnqueueOutcome::DroppedOldest)
                } else {
                    // 启动期保头部：不丢最旧，拒绝新帧。
                    self.rejected += 1;
                    Ok(EnqueueOutcome::Rejected)
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn feed_frames_is_all_or_nothing() {
        let rt = tokio::runtime::Builder::new_current_thread().build().unwrap();
        rt.block_on(async {
            let (tx, mut rx) = tokio::sync::mpsc::channel::<Command>(1);
            tx.try_send(Command::FeedFrames(vec![vec![1u8; 4], vec![2u8; 4]]))
                .unwrap();
            // 通道已满：第二条批命令必须整体拒绝，不能只进一半。
            assert!(matches!(
                tx.try_send(Command::FeedFrames(vec![vec![3u8; 4], vec![4u8; 4]])),
                Err(tokio::sync::mpsc::error::TrySendError::Full(_))
            ));
            let first = rx.recv().await.unwrap();
            match first {
                Command::FeedFrames(f) => assert_eq!(f.len(), 2),
                _ => panic!("应为 FeedFrames"),
            }
            // 队列里只剩第一条批命令，没有半条残留。
            assert!(rx.try_recv().is_err());
        });
    }
}
