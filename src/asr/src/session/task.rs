//! 宿主控制面：命令分发、启动、收尾、取消、上下文更新与挂起收尾的落地。

use super::*;

impl SessionTask {
    pub(super) async fn handle_command(&mut self, cmd: Command) {
        let result = match cmd {
            Command::Prewarm => self.prewarm().await,
            Command::StartTask => self.start_task().await,
            Command::FinishTask { tail } => {
                let r = if tail.is_empty() { Ok(()) } else { self.feed(tail) };
                if r.is_ok() { self.finish_task().await } else { r }
            }
            Command::UpdateContext(ctx) => self.update_context(ctx).await,
            Command::Cancel => self.cancel().await,
            Command::Reset => self.reset().await,
            Command::FeedPcm(frame) => self.feed(frame),
            Command::FeedFrames(frames) => self.feed_batch(frames),
            Command::Shutdown => {
                self.shutdown = true;
                Ok(())
            }
        };
        if let Err(e) = result {
            self.handle_command_error(e).await;
        }
    }

    /// 命令路径错误归一化：本地错误记录后保持会话存活；链路类错误（含连接握手超时）走断连流程。
    pub(super) async fn handle_command_error(&mut self, e: CoreError) {
        match &e {
            CoreError::AuthFailed(_)
            | CoreError::Network(_)
            | CoreError::ChannelClosed
            | CoreError::Timeout(_) => {
                self.on_lost(e).await;
            }
            _ => {
                self.shared.record_error(&e);
                self.shared.handler.on_log(LogLevel::Warn, &e.message());
            }
        }
    }

    pub(super) fn current_task(&self) -> TaskState {
        *self.shared.task.lock().unwrap()
    }

    pub(super) async fn start_task(&mut self) -> Result<(), CoreError> {
        // 尾帧窗口内再次按键：撤销收尾，任务继续，不新建任务（§21.4）。
        if self.resume_pending {
            // 续跑窗口内再次按键：链路正在重建，音频已进启动缓冲，无需重复启动（§21.5）。
            return Ok(());
        }
        if self.tail_pending.is_some() && self.current_task() == TaskState::Streaming {
            self.tail_pending = None;
            self.tail_deadline = None;
            self.pending_finish = false;
            return Ok(());
        }
        // ABI 层在 post 成功后即乐观置 Starting（消除握手期 1003），这里接受 Idle|Starting。
        if !matches!(self.current_task(), TaskState::Idle | TaskState::Starting) {
            return Err(CoreError::InvalidState("当前状态不允许 start_task".to_string()));
        }
        // 新任务开始：上一任务遗留的收尾意图、节流 pending 与 usage 一律作废。
        self.pending_finish = false;
        self.drop_pending_intermediate();
        self.shared.set_last_task_audio_ms(None);
        if let Some(cfg) = self.shared.load_config() {
            self.config = Some(cfg);
        }
        let cfg = self
            .config
            .clone()
            .ok_or_else(|| CoreError::InvalidConfig("尚未注入配置".to_string()))?;

        // 启动缓冲与稳态队列共用同一容量上限（§3.4、§9）；任务边界队列应为空。
        self.queue.set_capacity(cfg.queue_capacity.max(1));
        // 容量按“帧数”计，块时长与积压窗口必须一起看待；任务边界打一条诊断，
        // 避免改块时长后缓冲时长静默漂移（§9.2）。
        self.shared.handler.on_log(
            LogLevel::Info,
            &format!(
                "音频分帧 {} ms；队列容量 {} 帧 ≈ {} ms 缓冲上限",
                cfg.audio_frame_ms,
                cfg.queue_capacity.max(1),
                cfg.queue_capacity.max(1) as u64 * cfg.audio_frame_ms
            ),
        );
        // 任务级状态归零：每次 start_task 都是一次全新的任务配额（§21.6）。
        self.task_attempts = 0;
        self.resume_pending = false;
        self.resume_used = false;
        self.tail_pending = None;
        self.tail_deadline = None;
        self.task_announced = false;
        // 统计与 close 指纹都按任务计：新任务从零开始（§21.9、§21.8）。
        self.shared.reset_lag();
        self.shared.reset_task_counters();
        self.last_close_fp = None;
        self.close_repeats = 0;

        let task_id = Uuid::new_v4().to_string();
        self.active_task_id = Some(task_id);

        if self.ws.is_some() {
            // 已有链路：直接在链路上建任务。
            self.establish_task_on_link().await?;
        } else {
            // 无链路：把握手挂并发分支，握手成功后由 `finish_connect` 发 `run-task`。
            self.begin_connect(ConnectIntent::StartTask)?;
        }
        Ok(())
    }

    pub(super) async fn finish_task(&mut self) -> Result<(), CoreError> {
        // 握手期收尾：先挂起，TaskStarted 后补发（启动缓冲里的音频要先排干）。
        if self.current_task() == TaskState::Starting {
            self.pending_finish = true;
            return Ok(());
        }
        if self.current_task() != TaskState::Streaming {
            return Err(CoreError::InvalidState("仅 Streaming 可 finish_task".to_string()));
        }
        // 尾帧收尾：松手后再收 tail_frames 帧，帧到齐立即发 finish-task（§21.4）。
        let tail = self.config.as_ref().map(|c| c.tail_frames).unwrap_or(0);
        if tail > 0 && self.tail_pending.is_none() {
            self.tail_pending = Some(tail);
            // 兜底截止必须按“帧到齐所需时间”算，不能固定成 2 帧：宿主按实时节奏补帧，
            // tail=N 需要 N×frame_ms；窗口短于它就会在第 2 帧前掐断，N 退化成 2。
            // 额外留 3 帧余量吸收抖动，并封顶 3000 ms 防止宿主停喂时长时间挂起。
            let frame_ms = self.config.as_ref().map(|c| c.audio_frame_ms).unwrap_or(128);
            let window_ms = ((tail as u64 + 3) * frame_ms).min(3000);
            self.tail_deadline = Some(Instant::now() + Duration::from_millis(window_ms));
            return Ok(());
        }
        self.tail_pending = None;
        self.tail_deadline = None;
        self.send_finish_now().await
    }

    /// 尾帧窗口到点：还没等齐 N 帧也强制收尾，避免宿主停喂后任务永久停在 Streaming。
    pub(super) async fn on_tail_timeout(&mut self) {
        self.tail_deadline = None;
        if self.tail_pending.is_none() || self.current_task() != TaskState::Streaming {
            return;
        }
        self.tail_pending = None;
        self.tail_deadline = None;
        let _ = self.send_finish_now().await;
    }

    /// 真正发 `finish-task`：不再经过尾帧判定，避免尾帧到齐后被再次挂起（§21.4）。
    pub(super) async fn send_finish_now(&mut self) -> Result<(), CoreError> {
        // 发送前排空待发音频，避免 finish-task 在音频未推完时发出（§4.4 时序）。
        self.pump_outbound().await;
        // 发送泵阶段已断连：不再补发 finish-task，避免重复走断连流程。
        if self.ws.is_none() {
            return Ok(());
        }
        let task_id = self.active_task_id.clone().unwrap_or_default();
        self.send_text(build_finish_task(&task_id)).await?;
        self.shared.set_task(TaskState::Finishing);
        Ok(())
    }

    pub(super) async fn update_context(&mut self, ctx: Vec<crate::config::ContextMessage>) -> Result<(), CoreError> {
        if self.current_task() != TaskState::Streaming {
            return Err(CoreError::InvalidState("仅 Streaming 可 update_context".to_string()));
        }
        let task_id = self.active_task_id.clone().unwrap_or_default();
        self.send_text(build_continue_task(&task_id, &ctx)).await?;
        Ok(())
    }

    pub(super) async fn cancel(&mut self) -> Result<(), CoreError> {
        let (conn, task) = self.shared.raw_states();
        // 握手期（Connecting，任务态回填 Idle）或 Starting 可中止；纯 Connected+Idle 拒绝（§4.3）。
        if !(conn == ConnState::Connecting || task == TaskState::Starting) {
            return Err(CoreError::InvalidState("当前状态不允许 cancel".to_string()));
        }
        let connecting = conn == ConnState::Connecting;
        if connecting {
            // 丢弃握手 future：drop 即取消在途 TCP/TLS 握手，并取消待执行意图。
            self.pending_connect = None;
            self.pending_intent = None;
        }
        self.clear_local_buffers();
        self.tail_pending = None;
        self.tail_deadline = None;
        self.resume_pending = false;
        self.resume_used = false;
        self.task_announced = false;
        self.active_task_id = None;
        self.starting_deadline = None;
        self.pending_finish = false;
        // 取消本次启动尝试：一并撤销已排定的退避重连，避免到点自动重建链路（§4.5.5）。
        self.reconnect_at = None;
        self.reconnect_attempts = 0;
        if connecting {
            // 握手尚未建立：回到 Disconnected，不保留伪链路。
            self.shared.set_conn(ConnState::Disconnected);
        }
        self.shared.set_task(TaskState::Idle);
        Ok(())
    }

    pub(super) async fn reset(&mut self) -> Result<(), CoreError> {
        if let Some(ws) = self.ws.as_mut() {
            ws.close().await;
        }
        self.ws = None;
        // 丢弃在途握手及其意图，避免握手完成后回调已 reset 的会话。
        self.pending_connect = None;
        self.pending_intent = None;
        self.clear_local_buffers();
        self.tail_pending = None;
        self.tail_deadline = None;
        self.resume_pending = false;
        self.resume_used = false;
        self.task_announced = false;
        self.active_task_id = None;
        self.reconnect_attempts = 0;
        self.starting_deadline = None;
        self.reconnect_at = None;
        self.pending_finish = false;
        self.reset_ping_state();
        self.shared.set_conn(ConnState::Disconnected);
        self.shared.set_task(TaskState::Idle);
        Ok(())
    }

    /// 尾帧到齐后的延迟收尾：先把队列排干，再发 `finish-task`（§21.4）。
    pub(super) async fn try_deferred_finish(&mut self) {
        if !self.pending_finish
            || self.tail_pending.is_some()
            || self.current_task() != TaskState::Streaming
        {
            return;
        }
        self.pending_finish = false;
        if let Err(e) = self.send_finish_now().await {
            self.shared.record_error(&e);
            self.on_lost(e).await;
        }
    }
}
