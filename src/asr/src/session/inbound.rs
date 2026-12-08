//! 服务端入站处理：帧解析、事件归一化、中间结果节流。

use super::*;

impl SessionTask {
    /// 中间结果入节流管道：interval=0 直接上抛；否则只留最新 pending。
    pub(super) fn queue_intermediate(&mut self, evt: AsrEvent) {
        let interval = self
            .config
            .as_ref()
            .map(|c| c.intermediate_emit_ms)
            .unwrap_or(0);
        if interval == 0 {
            self.shared.handler.on_event(&evt);
            return;
        }
        if self.pending_intermediate.is_some() {
            self.shared.bump_intermediates_coalesced();
        }
        self.pending_intermediate = Some(evt);
        if self.intermediate_deadline.is_none() {
            self.intermediate_deadline =
                Some(Instant::now() + Duration::from_millis(interval as u64));
        }
    }

    /// 到点发 pending（尾沿），并清空截止时刻。
    pub(super) fn flush_intermediate(&mut self) {
        self.intermediate_deadline = None;
        if let Some(evt) = self.pending_intermediate.take() {
            self.shared.handler.on_event(&evt);
        }
    }

    /// 丢弃 pending：final、任务结束、断链时由权威事件取代。
    pub(super) fn drop_pending_intermediate(&mut self) {
        self.intermediate_deadline = None;
        self.pending_intermediate = None;
    }

    /// 无连接时挂起，避免 select 空转；独立借用 `ws` 字段。
    pub(super) async fn recv_inbound(
        ws: &mut Option<Box<dyn Transport>>,
    ) -> Option<Result<Incoming, CoreError>> {
        match ws.as_mut() {
            Some(w) => Some(w.next().await),
            None => std::future::pending().await,
        }
    }

    pub(super) async fn handle_incoming(&mut self, msg: Incoming) {
        self.last_inbound_at = Some(Instant::now());
        self.idle_strikes = 0;
        self.arm_idle();
        match msg {
            Incoming::Pong => {
                // 本端 Ping 的应答：清在途窗口与未应答计数（§4.5.4）。
                // 迟到统计：超过 5 s 才回的 Pong 计入 `pong_late_count`，
                // 用于判断 15 s 窗口是否过于激进（数据兜底，不影响判定）。
                if let Some(sent_at) = self.last_ping_sent {
                    self.shared
                        .set_rtt_ms((sent_at.elapsed().as_millis() as u64).clamp(1, u64::MAX));
                    if sent_at.elapsed() > Duration::from_millis(5_000) {
                        self.shared
                            .pong_late_count
                            .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                    }
                }
                self.reset_ping_state();
                self.shared.handler.on_log(LogLevel::Debug, "收到 Pong 应答");
            }
            Incoming::Closed(reason) => {
                // close code / reason 留存到 last_error 与日志；对外事件仍为 ConnectionLost。
                // 归类（§21.8）：1008/1009/1011/4xxx 一次即 fatal；其余码同一指纹连续两次
                // 也升级为 fatal —— 避免“重连成功、同因再死”的空转。
                let err = match reason {
                    Some((code, reason)) => {
                        let (fp, n, fatal) = classify_close(
                            code,
                            &reason,
                            self.last_close_fp.as_deref(),
                            self.close_repeats,
                        );
                        self.last_close_fp = fp;
                        self.close_repeats = n;
                        if fatal {
                            CoreError::Fatal {
                                code: format!("CLOSE_{code}"),
                                message: format!(
                                    "对端关闭链路: close {code} {reason}（同类第 {n} 次）",
                                ),
                            }
                        } else {
                            CoreError::Network(format!(
                                "对端关闭链路: close {code} {reason}"
                            ))
                        }
                    }
                    None => CoreError::ChannelClosed,
                };
                self.on_lost(err).await;
            }
            Incoming::Binary(_) => (),
            Incoming::Text(t) => self.handle_text_frame(t).await,
        }
    }

    pub(super) async fn handle_text_frame(&mut self, text: String) {
        let raw = match parse_server_message(&text) {
            Ok(r) => r,
            Err(e) => {
                self.shared.handler.on_log(LogLevel::Warn, &e.message());
                return;
            }
        };

        // task_id 归属路由：含 task-started；陈旧 id 事件不驱动状态迁移（§3.3）。
        let active = self.active_task_id.clone();
        let belongs = match &active {
            Some(id) => raw.task_id == *id,
            None => false,
        };
        if !belongs {
            self.shared
                .handler
                .on_log(LogLevel::Debug, "丢弃陈旧 task_id 事件");
            return;
        }

        match raw.event {
            RawEvent::TaskStarted => {
                if self.current_task() == TaskState::Starting {
                    self.starting_deadline = None;
                    // 启动阶段提前上行到此为止；切 Streaming 后由稳态队列接管。
                    self.prestart_uplink = false;
                    self.shared.set_task(TaskState::Streaming);
                    // 事件先发、积压后冲：TaskStarted 表示云端任务已建立，不应被
                    // 启动缓冲的发送耗时拖后。flush 失败仍走断连，UI 会收到 TaskFailed。
                    self.shared.handler.on_event(&AsrEvent::TaskStarted);
                    if let Err(e) = self.flush_startup_buffer().await {
                        self.on_lost(e).await;
                        return;
                    }
                    // `task_announced` 仍要在 flush 成功后置位：它同时是续跑资格判据，
                    // 提前置位会让启动缓冲发送失败时失去唯一的续跑机会。
                    self.task_announced = true;
                    self.resume_pending = false;
                    self.idle_strikes = 0;
                    self.arm_idle();
                    if self.pending_finish {
                        self.pending_finish = false;
                        if let Err(e) = self.finish_task().await {
                            self.on_lost(e).await;
                            return;
                        }
                    }
                }
            }
            RawEvent::ResultGenerated(s) => {
                let evt = normalize_sentence(&s);
                match &evt {
                    AsrEvent::Intermediate { .. } => self.queue_intermediate(evt),
                    _ => {
                        // final / begin 是权威边界：pending 直接作废，final 立即发。
                        self.drop_pending_intermediate();
                        self.shared.handler.on_event(&evt);
                    }
                }
            }
            RawEvent::TaskFinished { usage } => {
                // 2.0.0：服务端 usage.duration 折算毫秒上抛（`get_stats.last_task_audio_ms`），
                // 供宿主把本地音频时长与服务端结算时长对账，暴露静默丢样。
                let audio_ms = usage
                    .as_ref()
                    .and_then(|u| u.duration)
                    .map(|d| (d * 1000.0).round() as i64);
                self.shared.set_last_task_audio_ms(audio_ms);
                self.clear_local_buffers();
                self.drop_pending_intermediate();
                self.active_task_id = None;
                self.tail_pending = None;
        self.tail_deadline = None;
            self.tail_deadline = None;
                self.resume_pending = false;
                self.resume_used = false;
                self.task_announced = false;
                self.shared.set_task(TaskState::Idle);
                // 同一链路收尾后仍是 Connected+Idle，可直接承载下一任务；
                // 恢复 prewarm_ready，否则槽池只认“新握手”，复用槽会被误判为不可用。
                if self.ws.is_some()
                    && self
                        .config
                        .as_ref()
                        .map(|c| c.prewarm_connection)
                        .unwrap_or(false)
                {
                    self.shared.set_prewarm_ready(true);
                }
                self.shared.handler.on_event(&AsrEvent::TaskFinished { usage });
            }
            RawEvent::TaskFailed { code, message } => {
                self.clear_local_buffers();
                self.drop_pending_intermediate();
                self.active_task_id = None;
                self.pending_finish = false;
                self.tail_pending = None;
        self.tail_deadline = None;
            self.tail_deadline = None;
                self.resume_pending = false;
                self.resume_used = false;
                self.task_announced = false;
                self.shared.set_task(TaskState::Failed);
                self.shared
                    .handler
                    .on_event(&AsrEvent::TaskFailed { code, message });
            }
            RawEvent::Heartbeat => {}
        }
    }
}

/// 句子原始载荷 → 归一化事件（按 sentence_begin / sentence_end 区分）。
fn normalize_sentence(s: &crate::protocol::SentenceRaw) -> AsrEvent {
    if s.sentence_begin && !s.sentence_end {
        AsrEvent::SentenceBegin {
            sentence_id: s.sentence_id,
        }
    } else if s.sentence_end {
        AsrEvent::SentenceFinal {
            sentence_id: s.sentence_id,
            text: s.text.clone(),
            begin_ms: s.begin_time,
            end_ms: s.end_time,
        }
    } else {
        AsrEvent::Intermediate {
            sentence_id: s.sentence_id,
            text: s.text.clone(),
        }
    }
}
