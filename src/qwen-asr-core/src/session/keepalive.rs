//! 保活与静默判死：Ping 节拍、Pong 超时、空闲超时（§20）。

use super::*;

impl SessionTask {
    /// 由配置折算下一次 Ping 时刻；间隔为 0（禁用）或未注入配置时返回 None。
    pub(super) fn next_ping_deadline(&self) -> Option<Instant> {
        let interval = self
            .config
            .as_ref()
            .map(|c| c.ping_interval_ms)
            .unwrap_or(0);
        (interval > 0).then(|| Instant::now() + Duration::from_millis(interval))
    }

    /// 上行是否卡住：有已提交未确认的帧，且成功上行时刻已超过 300 ms 没前进。
    /// 300 ms 取 2 个 128 ms 帧的余量，避免正常发送抖动被误判。
    pub(super) fn uplink_stalled(&self) -> bool {
        self.shared.uplink_backlog() > 0
            && self
                .last_audio_sent_at
                .map(|t| t.elapsed() > Duration::from_millis(300))
                .unwrap_or(true)
    }

    /// 按 `idle_timeout_ms` 武装静默判定；无链路或无在途任务时禁用。
    pub(super) fn arm_idle(&mut self) {
        let ms = self
            .config
            .as_ref()
            .map(|c| c.idle_timeout_ms)
            .unwrap_or(3_000);
        let window = Duration::from_millis(ms);
        // 已经进入“第二次判定”窗口时，绝不能用 last_inbound 重算截止点：
        // 首次到点后 last_inbound + ms 已经落在过去，重算会让下一个 tick 立刻二次到点，
        // 把 2×idle 退化成 1×idle（上行每帧都会调 arm_idle，所以这条路径必然被触发）。
        if self.idle_strikes > 0 {
            return;
        }
        // 只有“最近仍有音频在往上走”才计时：静默期交给 pong_deadline，
        // 否则用户按下键思考 6 s 就会被 2×idle 判死（3.0.3 缺陷，§19.1）。
        let audio_recent = self
            .last_audio_sent_at
            .map(|t| t.elapsed() <= window)
            .unwrap_or(false);
        // 上行被阻塞时 `last_audio_sent_at` 不再前进，但积压在涨——这同样是“在等外部推进”，
        // 必须继续计时，否则整个会话没有任何本地上界（T2 硬阻断暴露的活性缺陷）。
        let stalled = self.uplink_stalled();
        self.idle_deadline = if self.ws.is_some() && self.active_task_id.is_some() && (audio_recent || stalled)
        {
            let base = if audio_recent {
                self.last_inbound_at.unwrap_or_else(Instant::now)
            } else {
                // 阻塞期没有新入站，用“此刻”当基准，避免每隔一 tick 立即到点空转。
                Instant::now()
            };
            Some(base + window)
        } else {
            None
        };
    }

    /// 静默超时：第一次到点只重新武装（服务端可能只是慢一帧），第二次仍无入站消息判失败。
    pub(super) async fn on_idle_timeout(&mut self) {
        let ms = self
            .config
            .as_ref()
            .map(|c| c.idle_timeout_ms)
            .unwrap_or(3_000);
        let audio_recent = self
            .last_audio_sent_at
            .map(|t| t.elapsed() <= Duration::from_millis(ms))
            .unwrap_or(false);
        let stalled = self.uplink_stalled();
        if !audio_recent && !stalled {
            // 没有音频在途，静默不是故障：直接解除计时，不记 strike。
            self.idle_deadline = None;
            self.idle_strikes = 0;
            return;
        }
        if self.idle_strikes == 0 {
            self.idle_strikes = 1;
            // 从“此刻”再给一个完整窗口；不能用 arm_idle()——它会以 last_inbound
            // 为基准算出已经过期的截止点，导致同一 tick 立刻二次判定。
            self.idle_deadline = Some(Instant::now() + Duration::from_millis(ms));
            self.shared.handler.on_log(
                LogLevel::Debug,
                "服务端静默到达 idle_timeout_ms，重新武装一次",
            );
        } else {
            // 只有在“上行被堵住”时才把服务端静默当故障：帧发不出去、也收不到回应，
            // 这是本地/传输层死锁，必须止损。上行健康时的长时间无结果不能判死——
            // 真云端对连续口述会一直等到断句才出结果（实测 6 s 无任何 result-generated），
            // 按静默杀掉等于把用户正在说的整段话丢掉。
            if !self.uplink_stalled() {
                self.idle_deadline = None;
                self.idle_strikes = 0;
                return;
            }
            self.idle_deadline = None;
            self.idle_strikes = 0;
            let backlog = self.shared.uplink_backlog();
            self.on_lost(CoreError::Timeout(if backlog > 0 {
                format!(
                    "服务端静默超过 {} ms 且上行积压 {} 帧（出口阻塞 / 半开链路）",
                    ms.saturating_mul(2),
                    backlog
                )
            } else {
                format!("服务端静默超过 {} ms（idle_timeout_ms×2）", ms.saturating_mul(2))
            }))
            .await;
        }
    }

    /// 发送保活 Ping 并登记在途应答窗口；发送失败走断连流程。
    pub(super) async fn send_keepalive_ping(&mut self) {
        let Some(ws) = self.ws.as_mut() else {
            // 无链路：清空时刻，等建链或复位时重新排期。
            // 若不清理，过去的 deadline 会让 select! 立即返回、主循环空转。
            self.next_ping_at = None;
            return;
        };
        match ws.send_ping().await {
            Ok(()) => {
                let now = Instant::now();
                self.last_ping_sent = Some(now);
                self.unanswered_pings += 1;
                // 相对“本次发送”排下一次，避免发送耗时累积成漂移。
                self.next_ping_at = self.next_ping_deadline();
                // 仅在没有在途未应答 Ping 时设定应答窗口；后续 Ping 不刷新截止时刻，
                // 避免保活间隔短于超时窗口时 deadline 被一直推后、失步永不判定。
                if self.pong_deadline.is_none() {
                    self.pong_deadline = Some(now + self.pong_timeout());
                }
            }
            Err(e) => self.on_lost(e).await,
        }
    }

    /// Pong 应答超时窗口：独立配置 `pong_timeout_ms`（默认 15 s），不再由 Ping 间隔派生。
    /// 配置侧已校验其 <= `ping_interval_ms`，这里只需在 Ping 禁用时退出判定语义。
    pub(super) fn pong_timeout(&self) -> Duration {
        let interval = self
            .config
            .as_ref()
            .map(|c| c.ping_interval_ms)
            .unwrap_or(0);
        if interval == 0 {
            return Duration::from_secs(5);
        }
        let timeout = self
            .config
            .as_ref()
            .map(|c| c.pong_timeout_ms)
            .unwrap_or(15_000);
        Duration::from_millis(timeout.max(1))
    }

    /// 复位 Ping/Pong 在途状态（收到 Pong、新建链路、断连或重置时调用）。
    pub(super) fn reset_ping_state(&mut self) {
        self.last_ping_sent = None;
        self.next_ping_at = self.next_ping_deadline();
        self.pong_deadline = None;
        self.unanswered_pings = 0;
    }

    /// 在途 Ping 超时未收到 Pong：判定链路失步并走断连流程。
    pub(super) async fn on_pong_timeout(&mut self) {
        self.pong_deadline = None;
        if self.last_ping_sent.is_none() || self.ws.is_none() {
            return;
        }
        let err = CoreError::Network(format!(
            "Ping 后未收到 Pong 应答（连续 {} 次），判定链路失步",
            self.unanswered_pings
        ));
        self.on_lost(err).await;
    }
}
