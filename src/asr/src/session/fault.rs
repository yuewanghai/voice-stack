//! 故障处理：断链、启动期续跑判定、启动超时（§21.5）。

use super::*;

impl SessionTask {
    pub(super) async fn on_lost(&mut self, err: CoreError) {
        // 幂等守卫：已处于断连终态时只记录错误，不重复清空缓冲、重复上抛事件或重置重连。
        let already_down = self.ws.is_none()
            && matches!(*self.shared.conn.lock().unwrap(), ConnState::Failed);
        if already_down {
            self.shared.record_error(&err);
            return;
        }

        // 启动期续跑判定必须在清缓冲之前做（§21.5）。
        let resume = self.resume_eligible(&err);
        if !resume {
            self.pending_finish = false;
        }
        // close 本身要发 close 帧，对端已不可达时会一直等 ACK / 写缓冲；
        // 这里必须给本地上界，否则整个会话 loop 被一次 close 卡死，所有定时器（idle/tail/starting）都不再触发。
        if let Some(ws) = self.ws.as_mut() {
            let _ = tokio::time::timeout(Duration::from_millis(500), ws.close()).await;
        }
        self.ws = None;
        self.starting_deadline = None;
        self.prestart_uplink = false;
        self.reset_ping_state();
        self.shared.set_prewarm_ready(false);
        self.shared.set_conn(ConnState::Failed);
        self.shared.record_error(&err);

        if resume {
            // 保留启动缓冲与 pending_finish；任务对外先落 Failed，重连成功后重发 run-task 继续。
            self.queue.clear();
            self.tail_pending = None;
        self.tail_deadline = None;
            self.tail_deadline = None;
            self.active_task_id = None;
            self.resume_pending = true;
            self.resume_used = true;
            self.task_attempts += 1;
            self.refresh_depth();
            self.shared.set_task(TaskState::Failed);
            self.shared.handler.on_event(&AsrEvent::ConnectionLost);
            self.schedule_reconnect();
            return;
        }

        self.clear_local_buffers();
        self.active_task_id = None;
        self.tail_pending = None;
        self.tail_deadline = None;
        let task_was_active = !matches!(self.current_task(), TaskState::Idle);
        if task_was_active {
            self.shared.set_task(TaskState::Failed);
        }
        self.shared.handler.on_event(&AsrEvent::ConnectionLost);
        // 任务已无救：给出任务失败终态，宿主不必再靠连接态推断（§21.6）。
        // fatal 带自己的对端 close 码（如 CLOSE_1009），便于宿主区分“网络抖动”与“被服务端拒绝”。
        if task_was_active {
            let code = match &err {
                CoreError::Fatal { code, .. } => code.clone(),
                _ => "CONNECTION_LOST".to_string(),
            };
            self.shared.handler.on_event(&AsrEvent::TaskFailed {
                code,
                message: err.message(),
            });
        }

        // 鉴权失败不自动重连（§10.1）；协议级 fatal 同样不重连（§21.8）；其余按配置退避重连。
        let allow = !matches!(err, CoreError::AuthFailed(_) | CoreError::Fatal { .. })
            && self.config.as_ref().map(|c| c.auto_reconnect).unwrap_or(true);
        if allow {
            self.schedule_reconnect();
        } else {
            self.reconnect_at = None;
        }
    }

    /// 启动期续跑是否可用：只在 buffer 期、只在首次、只对可恢复错误（§21.5、§21.6）。
    pub(super) fn resume_eligible(&self, err: &CoreError) -> bool {
        if self.resume_used || self.resume_pending || self.task_announced {
            return false;
        }
        if !matches!(self.current_task(), TaskState::Starting | TaskState::Streaming) {
            return false;
        }
        // 确定性错误不续跑：重连也不会变好，只会变成死循环。
        if matches!(
            err,
            CoreError::AuthFailed(_)
                | CoreError::InvalidConfig(_)
                | CoreError::InvalidParameter(_)
                | CoreError::InvalidState(_)
                | CoreError::Fatal { .. }
        ) {
            return false;
        }
        if !self.config.as_ref().map(|c| c.auto_reconnect).unwrap_or(true) {
            return false;
        }
        // 积压超过上限说明链路断得太久：旧任务的服务端上下文已作废，硬塞只会让服务端
        // 从句子中间切入、把前半段判成新句开头，因此宁可直接放弃这一句（§21.5）。
        if self.startup_buffer.len() > RESUME_MAX_BACKLOG_FRAMES {
            return false;
        }
        self.task_attempts < self.reconnect_max()
    }

    /// `task-started` 等待超时：归一化为 TIMEOUT 任务失败（§10.1），不自动恢复旧任务。
    pub(super) async fn on_starting_timeout(&mut self) {
        self.starting_deadline = None;
        if self.current_task() != TaskState::Starting {
            return;
        }
        self.clear_local_buffers();
        self.active_task_id = None;
        self.shared.set_task(TaskState::Failed);
        let err = CoreError::Timeout("等待 task-started 超时".to_string());
        self.shared.record_error(&err);
        self.shared.handler.on_event(&AsrEvent::TaskFailed {
            code: "TIMEOUT".to_string(),
            message: err.message(),
        });
    }
}
