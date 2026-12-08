//! 音频带：入队与背压、启动缓冲（序号 + 排空节流）、上行发送。

use super::*;

impl SessionTask {
    pub(super) fn feed(&mut self, frame: Vec<u8>) -> Result<(), CoreError> {
        self.feed_batch(vec![frame])
    }

    /// 整批投递：要么全部接收，要么全部拒绝。ABI 的 `feed_pcm` 一次调用切出的
    /// 多帧必须走这里，避免“前几帧已入队、后几帧 1004”导致调用方重试时重复。
    pub(super) fn feed_batch(&mut self, frames: Vec<Vec<u8>>) -> Result<(), CoreError> {
        if frames.is_empty() {
            return Ok(());
        }
        self.shared.sub_cmd_pending(frames.len());
        // 帧长契约由 ABI 入口按 `block_samples × 2` 校验（§21.8）；到这里的帧已是整帧。
        // 续跑窗口：任务对外可见 `Failed`，但音频继续进启动缓冲，等新任务建立后重放（§21.5）。
        if self.resume_pending {
            return self.push_startup_batch(frames);
        }
        match self.current_task() {
            // 启动缓冲：保头部，缓冲满时拒绝新到帧（不丢最旧）。
            TaskState::Starting => self.push_startup_batch(frames),
            // 稳态队列：按配置背压策略入队。
            TaskState::Streaming => {
                let r = self.push_stream_batch(frames);
                if r.is_ok() {
                    if let Some(left) = self.tail_pending {
                        // 尾帧窗口：帧到齐立即收尾，窗口内再按由 start_task 撤销（§21.4）。
                        if left <= 1 {
                            self.tail_pending = None;
                            self.tail_deadline = None;
                            self.pending_finish = true;
                            self.notify.notify_one();
                        } else {
                            self.tail_pending = Some(left - 1);
                        }
                    }
                }
                r
            }
            // 已下发 start_task、链路仍在建立（任务态回填 Idle）：缓冲期已经开始（§21.1）。
            TaskState::Idle if self.active_task_id.is_some() => self.push_startup_batch(frames),
            // 任务外：内核不保存按键前的音频（预录归宿主，§21.3），直接拒收。
            TaskState::Idle => Err(CoreError::InvalidState(
                "空闲期不接收音频；预录请在宿主侧 ring 内完成".to_string(),
            )),
            TaskState::Finishing => Err(CoreError::InvalidState("Finishing 拒收新音频".to_string())),
            other => Err(CoreError::InvalidState(format!("当前任务态 {other:?} 不可喂帧"))),
        }
    }

    /// 启动缓冲入队：带单调序号，供续跑精确重放（§21.2、§21.5）。
    pub(super) fn push_startup(&mut self, frame: Vec<u8>) -> Result<(), CoreError> {
        if self.startup_buffer.len() >= self.capacity() {
            self.shared.bump_queue_rejected();
            self.refresh_depth();
            return Err(CoreError::QueueFull);
        }
        self.recv_seq += 1;
        self.startup_buffer.push_back((self.recv_seq, frame));
        self.shared.bump_frames_buffered();
        self.refresh_depth();
        Ok(())
    }

    /// 启动缓冲整批入队：先检查剩余容量，放不下就整批拒绝，不做部分入队。
    fn push_startup_batch(&mut self, frames: Vec<Vec<u8>>) -> Result<(), CoreError> {
        let cap = self.capacity();
        if self.startup_buffer.len() + frames.len() > cap {
            self.shared.bump_queue_rejected();
            self.refresh_depth();
            return Err(CoreError::QueueFull);
        }
        for frame in frames {
            self.recv_seq += 1;
            self.startup_buffer.push_back((self.recv_seq, frame));
            self.shared.bump_frames_buffered();
        }
        self.refresh_depth();
        if self.prestart_uplink {
            // `run-task` 已经发出：启动阶段的帧不必等 `task-started`，立刻交给发送泵。
            self.notify.notify_one();
        }
        Ok(())
    }

    /// 稳态整批入队：Reject 策略先整体预检；DropOldest 策略逐帧替换最旧，
    /// 语义上仍是“整批接收”。部分失败只可能来自链路错误，此时不再装成成功。
    fn push_stream_batch(&mut self, frames: Vec<Vec<u8>>) -> Result<(), CoreError> {
        let policy = self
            .config
            .as_ref()
            .map(|c| c.backpressure)
            .unwrap_or(crate::config::BackpressurePolicy::DropOldest);
        if !matches!(policy, crate::config::BackpressurePolicy::DropOldest)
            && self.queue.depth() + frames.len() > self.capacity()
        {
            self.shared.bump_queue_rejected();
            self.refresh_depth();
            return Err(CoreError::QueueFull);
        }
        for frame in frames {
            self.push_stream(frame)?;
        }
        Ok(())
    }

    /// 稳态入队：任务已建立，不再需要重放，`sent_seq` 随入队推进（§21.2）。
    pub(super) fn push_stream(&mut self, frame: Vec<u8>) -> Result<(), CoreError> {
        let policy = self
            .config
            .as_ref()
            .map(|c| c.backpressure)
            .unwrap_or(crate::config::BackpressurePolicy::DropOldest);
        let outcome = self.queue.push(frame, policy, true);
        match outcome {
            Ok(EnqueueOutcome::Enqueued) => {
                self.recv_seq += 1;
                self.sent_seq = self.recv_seq;
                self.shared.bump_frames_buffered();
                self.refresh_depth();
                self.notify.notify_one();
                Ok(())
            }
            Ok(EnqueueOutcome::DroppedOldest) => {
                self.recv_seq += 1;
                self.sent_seq = self.recv_seq;
                self.shared.bump_queue_dropped();
                self.shared.bump_frames_buffered();
                self.refresh_depth();
                self.notify.notify_one();
                Ok(())
            }
            Ok(EnqueueOutcome::Rejected) => {
                self.shared.bump_queue_rejected();
                self.refresh_depth();
                Err(CoreError::QueueFull)
            }
            Err(CoreError::QueueFull) => {
                self.shared.bump_queue_rejected();
                self.refresh_depth();
                Err(CoreError::QueueFull)
            }
            Err(e) => Err(e),
        }
    }

    /// 同步待发帧数快照：稳态队列 + 启动缓冲，供 `get_stats.queue_depth` 读取。
    pub(super) fn refresh_depth(&self) {
        self.shared.set_queue_depth(
            self.queue.depth() + self.startup_buffer.len() + self.shared.cmd_pending() as usize,
        );
    }

    pub(super) fn capacity(&self) -> usize {
        self.config.as_ref().map(|c| c.queue_capacity).unwrap_or(200)
    }

    pub(super) async fn send_text(&mut self, frame: String) -> Result<(), CoreError> {
        let limit = self
            .config
            .as_ref()
            .map(|c| Duration::from_millis(c.send_timeout_ms))
            .unwrap_or(Duration::from_millis(3_000));
        match self.ws.as_mut() {
            Some(ws) => match tokio::time::timeout(limit, ws.send_text(frame)).await {
                Ok(r) => r,
                Err(_) => Err(CoreError::Timeout(
                    "本地写阻塞超过 send_timeout_ms".to_string(),
                )),
            },
            None => Err(CoreError::ChannelClosed),
        }
    }

    /// 排空启动缓冲：边发边推进 `sent_seq`，中途失败时水位线停在最后一帧成功处，
    /// 续跑从下一帧开始重放，不重复也不丢帧（§21.2、§21.5）。
    ///
    /// 默认全量立即排空：积压的现实规模只有 2–3 帧（一次握手），显式节流只会拖慢本次话语。
    /// 仅当积压超过 `flush_backlog_frames`（且该值 > 0）时，按 `flush_catchup_x` 倍实时累计节拍，
    /// 防止长断链恢复后一次性灌入触发对端限流（§21.8）。
    pub(super) async fn flush_startup_buffer(&mut self) -> Result<(), CoreError> {
        let (batch, backlog, x, frame_ms) = self
            .config
            .as_ref()
            .map(|c| {
                (
                    c.flush_batch_frames.max(1),
                    c.flush_backlog_frames,
                    c.flush_catchup_x.max(1.0),
                    c.audio_frame_ms,
                )
            })
            .unwrap_or((crate::config::DEFAULT_FLUSH_BATCH_FRAMES, 0, 2.0, 128));
        let throttle = backlog > 0 && self.startup_buffer.len() > backlog;
        let started = Instant::now();
        let mut sent = 0usize;
        let mut in_batch = 0usize;
        // 先发后弹：发送失败时该帧仍在队首，续跑能把它重放出去（§21.2）。
        while let Some((seq, frame)) = self.startup_buffer.front() {
            let (seq, data) = (*seq, frame.clone());
            self.refresh_depth();
            self.send_binary(data).await?;
            self.startup_buffer.pop_front();
            self.sent_seq = seq;
            sent += 1;
            in_batch += 1;
            if in_batch >= batch {
                in_batch = 0;
                tokio::task::yield_now().await;
            }
            if throttle {
                // 累计节拍：第 n 帧最早在 n/x × frame_ms 时刻发出，即 x 倍实时。
                let due = Duration::from_millis(((sent as f64 / x) * frame_ms as f64) as u64);
                if let Some(rest) = due.checked_sub(started.elapsed()) {
                    if !rest.is_zero() {
                        tokio::time::sleep(rest).await;
                    }
                }
            }
        }
        Ok(())
    }

    pub(super) async fn send_binary(&mut self, frame: Vec<u8>) -> Result<(), CoreError> {
        let limit = self
            .config
            .as_ref()
            .map(|c| Duration::from_millis(c.send_timeout_ms))
            .unwrap_or(Duration::from_millis(3_000));
        match self.ws.as_mut() {
            Some(ws) => {
                match tokio::time::timeout(limit, ws.send_binary(frame)).await {
                    Ok(r) => r?,
                    Err(_) => {
                        return Err(CoreError::Timeout(
                            "本地写阻塞超过 send_timeout_ms".to_string(),
                        ))
                    }
                }
                self.shared.bump_frames_sent();
                self.last_audio_sent_at = Some(Instant::now());
                self.arm_idle();
                Ok(())
            }
            None => Err(CoreError::ChannelClosed),
        }
    }

    /// 发送泵：从稳态队列弹出最旧帧上行；发送失败交由断连流程处理。
    /// 启动阶段（`run-task` 已发、`task-started` 未回）优先排空启动缓冲，
    /// 让服务端在确认任务前先拿到音频（§21.10）。
    pub(super) async fn pump_outbound(&mut self) {
        if self.prestart_uplink && self.current_task() == TaskState::Starting {
            if let Err(e) = self.flush_startup_buffer().await {
                self.on_lost(e).await;
            }
            return;
        }
        while let Some(frame) = self.queue.pop_oldest() {
            self.refresh_depth();
            if let Err(e) = self.send_binary(frame).await {
                self.on_lost(e).await;
                return;
            }
        }
    }

    /// 清空本地待发缓冲，防止上一任务残留帧泄漏到下一次任务（§11.4）。
    pub(super) fn clear_local_buffers(&mut self) {
        self.queue.clear();
        self.startup_buffer.clear();
        self.prestart_uplink = false;
        self.refresh_depth();
    }
}
