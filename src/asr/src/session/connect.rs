//! 链路生命周期：握手、失败、退避、重连与拆除。写入 `ws` / 连接态的分支全部收在这里。

use super::*;

impl SessionTask {
    /// 轮询在途握手；无握手时挂起，避免 select 空转。
    pub(super) async fn poll_connect(
        pending: &mut Option<BoxTransportFuture>,
    ) -> Option<Result<Box<dyn Transport>, CoreError>> {
        match pending.as_mut() {
            Some(fut) => Some(fut.await),
            None => std::future::pending().await,
        }
    }

    /// 把握手挂入主循环并发分支；不在命令 / 定时器路径内 await，握手期间命令通道仍可被 poll。
    /// 每次进入都从共享区刷新最新配置，保证链路复用时热更参数在下一任务生效（§7.5）。
    pub(super) fn begin_connect(&mut self, intent: ConnectIntent) -> Result<(), CoreError> {
        if let Some(cfg) = self.shared.load_config() {
            self.config = Some(cfg);
        }
        if self.ws.is_some() {
            return Ok(());
        }
        let cfg = self
            .config
            .clone()
            .ok_or_else(|| CoreError::InvalidConfig("尚未注入配置".to_string()))?;

        if matches!(intent, ConnectIntent::Prewarm) {
            self.shared.set_prewarm_ready(false);
        }
        self.shared.set_conn(ConnState::Connecting);
        let factory = self.factory.clone().unwrap_or_else(default_factory);
        let timeout = Duration::from_millis(cfg.connect_timeout_ms.max(1));
        let endpoint_cfg = cfg.clone();
        let fut: BoxTransportFuture = Box::pin(async move {
            match tokio::time::timeout(timeout, factory(&endpoint_cfg)).await {
                Ok(t) => t,
                Err(_) => Err(CoreError::Timeout(format!(
                    "连接握手超时（{} ms）",
                    endpoint_cfg.connect_timeout_ms
                ))),
            }
        });
        self.pending_connect = Some(fut);
        self.pending_intent = Some(intent);
        Ok(())
    }

    /// 握手 future 完成：成功建链并按意图继续；失败统一复位归类。
    pub(super) async fn finish_connect(
        &mut self,
        result: Result<Box<dyn Transport>, CoreError>,
        intent: Option<ConnectIntent>,
    ) {
        // 释放已完成的握手 future，避免下一轮 select! 再次轮询已完成的 future。
        self.pending_connect = None;
        match result {
            Ok(transport) => {
                self.ws = Some(transport);
                self.reconnect_attempts = 0;
                self.reset_ping_state();
                self.shared.set_conn(ConnState::Connected);
                match intent {
                    Some(ConnectIntent::StartTask) => {
                        if let Err(e) = self.establish_task_on_link().await {
                            self.on_lost(e).await;
                        }
                    }
                    Some(ConnectIntent::Prewarm) => {
                        // 预热成功：链路就绪、任务仍 Idle；不发任务事件，避免宿主误判任务已开始。
                        self.shared.set_task(TaskState::Idle);
                        self.shared.set_prewarm_ready(true);
                        self.shared.handler.on_log(
                            LogLevel::Debug,
                            "连接预热完成，等待 start_task",
                        );
                    }
                    Some(ConnectIntent::Reconnect) => {
                        self.shared.handler.on_event(&AsrEvent::Reconnected);

                        if self.resume_pending {
                            if self.startup_buffer.len() > RESUME_MAX_BACKLOG_FRAMES {
                                // 积压超限：放弃这一句，把结果和原因交给宿主（§21.5）。
                                self.resume_pending = false;
                                self.resume_used = true;
                                self.startup_buffer.clear();
                                self.active_task_id = None;
                                self.refresh_depth();
                                self.shared.set_task(TaskState::Failed);
                                self.shared.handler.on_event(&AsrEvent::TaskFailed {
                                    code: "RESUME_ABANDONED".to_string(),
                                    message: format!(
                                        "断链期间积压超过 {} 帧，放弃续跑",
                                        RESUME_MAX_BACKLOG_FRAMES
                                    ),
                                });
                                return;
                            }
                            // 启动期续跑：新链路 + 新 task_id，重放未上行帧（§21.5）。
                            self.resume_pending = false;
                            self.task_announced = false;
                            self.startup_buffer
                                .retain(|(seq, _)| *seq > self.sent_seq);
                            self.active_task_id = Some(Uuid::new_v4().to_string());
                            self.shared.set_conn(ConnState::Connected);
                            if let Err(e) = self.establish_task_on_link().await {
                                self.on_lost(e).await;
                            }
                        } else {
                            self.shared.set_task(TaskState::Idle);
                        }
                    }
                    None => {}
                }
            }
            Err(e) => self.fail_connect(e, intent).await,
        }
    }

    /// 握手失败：复位连接态，按错误类型归类；本地配置错误不重连，链路类错误走断连流程。
    pub(super) async fn fail_connect(&mut self, err: CoreError, intent: Option<ConnectIntent>) {
        let prewarm = matches!(intent, Some(ConnectIntent::Prewarm));
        self.pending_intent = None;
        // 续跑窗口内握手再失败：缓冲必须保留，否则这一句音频就真的丢了（§21.5）。
        if !self.resume_pending {
            self.clear_local_buffers();
        }
        self.active_task_id = None;
        self.starting_deadline = None;
        if prewarm {
            // 预热失败只是“没提前建链”，不改变可用性，也不进重连循环。
            self.shared.set_prewarm_ready(false);
            self.shared.set_conn(ConnState::Disconnected);
            self.shared.set_task(TaskState::Idle);
            self.shared.handler.on_log(LogLevel::Debug, "连接预热失败，留待 start_task 建链");
            self.reconnect_at = None;
            return;
        }
        match &err {
            CoreError::InvalidConfig(_) => {
                // 本地配置错误：复位 Failed，不抛链路事件、不自动重连（§10.1）。
                self.shared.set_conn(ConnState::Failed);
                self.shared.set_task(TaskState::Idle);
                self.shared.record_error(&err);
                self.shared.handler.on_log(LogLevel::Warn, &err.message());
                self.reconnect_at = None;
            }
            _ => {
                self.on_lost(err).await;
            }
        }
    }

    /// 已建链路上发送 `run-task` 并进入 `Starting`。
    pub(super) async fn establish_task_on_link(&mut self) -> Result<(), CoreError> {
        let cfg = self
            .config
            .clone()
            .ok_or_else(|| CoreError::InvalidConfig("尚未注入配置".to_string()))?;
        // 启动缓冲与稳态队列共用同一容量上限（§3.4、§9）；任务边界队列应为空。
        self.queue.set_capacity(cfg.queue_capacity.max(1));
        let task_id = self
            .active_task_id
            .clone()
            .unwrap_or_else(|| Uuid::new_v4().to_string());
        self.active_task_id = Some(task_id.clone());

        // 预连接链路被真正用于任务：它不再是“可切换的备用槽”。
        self.shared.set_prewarm_ready(false);
        let frame = build_run_task(&task_id, &cfg);
        // 先置 Starting 再发包：send_text 是 await 点，期间 feed 必须仍进启动缓冲，
        // 不能因任务态还是 Idle 被拒（§21.5）。
        self.shared.set_task(TaskState::Starting);
        // 启动预算从“准备发 run-task”开始算，发送本身也在这段预算内；否则
        // send_text 阻塞时，实际等待会变成“发送耗时 + task_started_timeout”。
        self.starting_deadline =
            Some(Instant::now() + Duration::from_millis(cfg.task_started_timeout_ms.max(1)));
        if let Err(e) = self.send_text(frame).await {
            self.starting_deadline = None;
            return Err(e);
        }
        // 协议实测：服务端会缓冲 `run-task` 后、`task-started` 前的二进制音频，
        // 因此可把启动缓冲直接推上去，把 `run-task` 往返藏进首包。capture 的
        // 自适应 pre 首帧可能是 64/128/192 ms，128 ms 产品档也能吃到收益（§21.10）。
        if cfg.send_audio_before_task_started {
            self.prestart_uplink = true;
            self.notify.notify_one();
        }
        Ok(())
    }

    /// 预热建链：只在 Idle 且无链路时发起，失败按 Debug 记录、不重连。
    pub(super) async fn prewarm(&mut self) -> Result<(), CoreError> {
        if let Some(cfg) = self.shared.load_config() {
            self.config = Some(cfg);
        }
        let enabled = self
            .config
            .as_ref()
            .map(|c| c.prewarm_connection)
            .unwrap_or(false);
        let (conn, task) = self.shared.raw_states();
        if !enabled || task != TaskState::Idle {
            return Ok(());
        }
        // 已在同一链路上跑完任务：保持 Connected+Idle，本身就是可复用热槽。
        // 不能因为 ws.is_some() 就静默返回而不恢复 prewarm_ready，否则池里用过的槽
        // 会一直显示未就绪，连续重按最终无槽可切。
        if conn == ConnState::Connected && self.ws.is_some() {
            self.shared.set_prewarm_ready(true);
            return Ok(());
        }
        if conn != ConnState::Disconnected || self.ws.is_some() {
            return Ok(());
        }
        self.begin_connect(ConnectIntent::Prewarm)
    }

    /// 排定一次退避重连；配额耗尽即放弃，停留在 `Failed`（§21.6）。
    pub(super) fn schedule_reconnect(&mut self) {
        if self.reconnect_attempts < self.reconnect_max() {
            let backoff = Self::backoff(self.reconnect_attempts);
            self.reconnect_attempts += 1;
            self.reconnect_at = Some(Instant::now() + backoff);
        } else {
            self.reconnect_at = None;
            // 配额耗尽：续跑窗口一并作废，缓冲音频彻底放弃，并给出任务失败终态（§21.6）。
            if self.resume_pending {
                self.resume_pending = false;
                self.startup_buffer.clear();
                self.refresh_depth();
                self.shared.set_task(TaskState::Failed);
                self.shared.handler.on_event(&AsrEvent::TaskFailed {
                    code: "RETRY_EXHAUSTED".to_string(),
                    message: "启动期续跑重试配额耗尽".to_string(),
                });
            }
        }
    }

    /// 到退避时刻尝试重建链路；重连只恢复链路，不自动恢复旧任务（§4.5.5）。
    /// 握手同样挂并发分支，期间命令通道仍可被 poll；结果由 `finish_connect` / `fail_connect` 收口。
    pub(super) async fn try_reconnect(&mut self) {
        self.reconnect_at = None;
        if self.ws.is_some() || self.shutdown {
            return;
        }
        if let Err(e) = self.begin_connect(ConnectIntent::Reconnect) {
            self.shared.record_error(&e);
            self.shared.set_conn(ConnState::Failed);
            self.reconnect_at = None;
        }
    }

    pub(super) fn reconnect_max(&self) -> u32 {
        self.config.as_ref().map(|c| c.reconnect_max_attempts).unwrap_or(3)
    }

    /// 指数退避：1s / 2s / 4s / 封顶 8s。
    pub(super) fn backoff(attempt: u32) -> Duration {
        let secs = 1u64 << attempt.min(3);
        Duration::from_secs(secs.min(8))
    }

    /// 会话退出：关闭链路、释放缓冲与通道占用。
    pub(super) async fn teardown(&mut self) {
        if let Some(ws) = self.ws.as_mut() {
            ws.close().await;
        }
        self.ws = None;
        self.pending_connect = None;
        self.pending_intent = None;
        self.clear_local_buffers();
        self.active_task_id = None;
        self.reset_ping_state();
    }
}
