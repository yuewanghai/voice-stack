//! `SessionShared`：ABI 线程唯一可触达的共享快照与投递入口（§5.3）。
//!
//! 内部锁只保护单值快照：调用回调前必须先取出数据、释放锁（§5.4）。

use super::*;

/// ABI 线程可读的共享快照与投递入口。
pub(crate) struct SessionShared {
    pub cmd_tx: mpsc::Sender<Command>,
    /// 输入层事件（RMS / AUDIO_BLOCK）专用无界通道：周期性、可丢弃，不占音频命令通道容量。
    pub input_tx: mpsc::UnboundedSender<AsrEvent>,
    pub(super) conn: Mutex<ConnState>,
    pub(super) task: Mutex<TaskState>,
    pub(super) config: Mutex<Option<AsrConfig>>,
    last_error: Mutex<String>,
    pub done: crate::runtime::DoneSignal,
    pub handler: Arc<dyn EventHandler>,
    /// 退出兜底标志：`free` 时即使 `Shutdown` 命令未能入队，置位后任务在下一次
    /// 被任何事件唤醒即退出，避免会话任务滞留全局 Runtime（§5.6）。
    pub quit: Arc<AtomicBool>,
    /// 背压 / 通道拥塞内部计数（§11.3）。
    /// 1. 音频队列累计丢弃最旧帧数；2. 音频队列累计拒绝新帧数；3. 一级命令通道满（1004）次数。
    queue_dropped: AtomicU64,
    queue_rejected: AtomicU64,
    channel_full: AtomicU64,
    /// 2.0.0 起经 `qwen_asr_session_get_stats` 只读上抛，供宿主做丢样对账（§11.3、§11.5）：
    /// 4. 已投递到命令通道的音频帧数（1004 未投递不计）；
    /// 5. 成功进入待发缓冲的帧数（启动缓冲 / 稳态队列，含 DropOldest 替换后的新帧）；
    /// 6. 成功上行（WS binary 发送返回 Ok）的帧数；
    /// 7. 当前待发帧数快照（稳态队列 + 启动缓冲）；
    /// 8. 上一任务服务端 `usage.duration` 折算毫秒，-1 表示服务端未提供。
    frames_submitted: AtomicU64,
    frames_buffered: AtomicU64,
    frames_sent: AtomicU64,
    queue_depth: AtomicU64,
    /// 已投进命令通道、尚未被会话任务取走的音频帧数。
    /// 批命令让一个通道槽承载多帧，若不单列，`lag_ms` 会低估积压。
    cmd_pending_frames: AtomicU64,
    last_task_audio_ms: AtomicI64,
    /// 最近一次 Ping→Pong 往返毫秒，0 表示还没有样本。
    rtt_ms: AtomicU64,
    /// 中间结果被节流覆盖的条数（§19.4）。
    intermediates_coalesced: AtomicU64,
    /// 迟到 Pong 计数：自 Ping 发出起超过 5 s 才收到应答的次数（§4.5.4）。
    /// 只做诊断，不参与判定；用于判断 `pong_timeout_ms=15000` 是否过于激进。
    pub pong_late_count: AtomicU64,
    /// 本任务内待发帧数峰值（3.0.6）：入队后由 `refresh_depth` 采样，任务启动时归零。
    /// 用于回答“排空是否跟上”——`queue_depth` 只给快照，抓不到瞬时的积压尖峰。
    lag_frames: AtomicU64,
    /// 预连接是否已完成且仍空闲。只用于宿主选择备用槽，不参与任务状态判定。
    prewarm_ready: AtomicBool,
    /// 任务启动（`TaskState::Starting`）与首帧成功上行的时刻。
    /// 只用 `Instant` 做差，不依赖绝对墙钟：宿主拿到的是“任务启动→首包上行”的
    /// 毫秒差，可以直接与自己的按键时刻相加，用来把首字延迟拆成
    /// “本端上行链路”与“服务端识别”两段。
    task_started_at: Mutex<Option<Instant>>,
    first_uplink_at: Mutex<Option<Instant>>,
}

/// `qwen_asr_session_get_stats` 的取值快照；字段语义与 C 侧 `QwenAsrStats` 一一对应。
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(crate) struct StatsSnapshot {
    pub frames_submitted: u64,
    pub frames_buffered: u64,
    pub frames_sent: u64,
    /// 任务启动到首帧成功上行的毫秒数；-1 表示本次任务还没有成功上行。
    pub first_uplink_ms: i64,
    pub queue_dropped: u64,
    pub queue_rejected: u64,
    pub channel_full: u64,
    pub queue_depth: u64,
    pub last_task_audio_ms: i64,
    pub rtt_ms: u64,
    pub intermediates_coalesced: u64,
    pub pong_late_count: u64,
    pub lag_frames: u64,
    pub prewarm_ready: bool,
}

impl SessionShared {
    pub(crate) fn new(
        cmd_tx: mpsc::Sender<Command>,
        input_tx: mpsc::UnboundedSender<AsrEvent>,
        handler: Arc<dyn EventHandler>,
        done: crate::runtime::DoneSignal,
    ) -> Arc<Self> {
        Arc::new(Self {
            cmd_tx,
            input_tx,
            conn: Mutex::new(ConnState::Disconnected),
            task: Mutex::new(TaskState::Idle),
            config: Mutex::new(None),
            last_error: Mutex::new(String::new()),
            done,
            handler,
            quit: Arc::new(AtomicBool::new(false)),
            queue_dropped: AtomicU64::new(0),
            queue_rejected: AtomicU64::new(0),
            channel_full: AtomicU64::new(0),
            frames_submitted: AtomicU64::new(0),
            frames_buffered: AtomicU64::new(0),
            frames_sent: AtomicU64::new(0),
            queue_depth: AtomicU64::new(0),
            cmd_pending_frames: AtomicU64::new(0),
            last_task_audio_ms: AtomicI64::new(-1),
            rtt_ms: AtomicU64::new(0),
            intermediates_coalesced: AtomicU64::new(0),
            pong_late_count: AtomicU64::new(0),
            lag_frames: AtomicU64::new(0),
            prewarm_ready: AtomicBool::new(false),
            task_started_at: Mutex::new(None),
            first_uplink_at: Mutex::new(None),
        })
    }

    /// 对外快照：非 Connected 时任务态按连接态回填（§4.1）。
    pub(crate) fn snapshot(&self) -> (ConnState, TaskState) {
        let (conn, task) = self.raw_states();
        (conn, backfill_task(conn, task))
    }

    /// 内部权威双态原始值（供 C 入口快速门禁判断）。
    pub(crate) fn raw_states(&self) -> (ConnState, TaskState) {
        (*self.conn.lock().unwrap(), *self.task.lock().unwrap())
    }

    pub(crate) fn set_conn(&self, conn: ConnState) {
        *self.conn.lock().unwrap() = conn;
    }

    /// 预连接完成标记：只在链路已建立且任务仍 Idle 时为真。
    pub(crate) fn set_prewarm_ready(&self, ready: bool) {
        self.prewarm_ready.store(ready, Ordering::Release);
    }

    pub(crate) fn prewarm_ready(&self) -> bool {
        self.prewarm_ready.load(Ordering::Acquire)
    }

    pub(crate) fn set_task(&self, task: TaskState) {
        // 每次进入 Starting 都重新锚定：首包上行延迟只对本次任务有意义。
        if task == TaskState::Starting {
            *self
                .task_started_at
                .lock()
                .unwrap_or_else(|e| e.into_inner()) = Some(Instant::now());
            *self
                .first_uplink_at
                .lock()
                .unwrap_or_else(|e| e.into_inner()) = None;
        }
        *self.task.lock().unwrap() = task;
    }

    pub(crate) fn store_config(&self, cfg: AsrConfig) {
        *self.config.lock().unwrap() = Some(cfg);
    }

    pub(crate) fn load_config(&self) -> Option<AsrConfig> {
        self.config.lock().unwrap().clone()
    }

    pub(crate) fn record_error(&self, err: &CoreError) {
        *self.last_error.lock().unwrap() = err.message();
    }

    pub(crate) fn last_error(&self) -> String {
        self.last_error.lock().unwrap().clone()
    }

    pub(crate) fn bump_queue_dropped(&self) {
        self.queue_dropped.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn bump_queue_rejected(&self) {
        self.queue_rejected.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn bump_channel_full(&self) {
        self.channel_full.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn bump_frames_submitted(&self) {
        self.frames_submitted.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn bump_frames_buffered(&self) {
        self.frames_buffered.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn bump_frames_sent(&self) {
        self.frames_sent.fetch_add(1, Ordering::Relaxed);
        self.note_first_uplink();
    }

    /// 记录本次任务首帧成功上行的时刻；只记一次，后续帧走原子的自增快路径。
    fn note_first_uplink(&self) {
        let mut slot = self
            .first_uplink_at
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if slot.is_none() {
            *slot = Some(Instant::now());
        }
    }

    /// 任务启动 → 首帧成功上行的毫秒数；-1 表示还没有成功上行。
    pub(crate) fn first_uplink_ms(&self) -> i64 {
        let started = *self
            .task_started_at
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        let first = *self
            .first_uplink_at
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        match (started, first) {
            (Some(s), Some(f)) => f.saturating_duration_since(s).as_millis() as i64,
            _ => -1,
        }
    }

    /// 已提交但未确认上行的帧数：上行泵被阻塞（对端不回 ACK / 出口被切断）时它会只涨不落，
    /// 是“本端在尝试推进、但外部不推进”的唯一内部证据（§19.1）。
    pub(crate) fn uplink_backlog(&self) -> u64 {
        self.frames_submitted
            .load(Ordering::Relaxed)
            .saturating_sub(self.frames_sent.load(Ordering::Relaxed))
    }

    pub(crate) fn bump_intermediates_coalesced(&self) {
        self.intermediates_coalesced.fetch_add(1, Ordering::Relaxed);
    }

    pub(crate) fn set_rtt_ms(&self, ms: u64) {
        self.rtt_ms.store(ms, Ordering::Relaxed);
    }

    pub(crate) fn add_cmd_pending(&self, n: usize) {
        self.cmd_pending_frames.fetch_add(n as u64, Ordering::Relaxed);
    }

    pub(crate) fn sub_cmd_pending(&self, n: usize) {
        let mut cur = self.cmd_pending_frames.load(Ordering::Relaxed);
        loop {
            let next = cur.saturating_sub(n as u64);
            match self
                .cmd_pending_frames
                .compare_exchange_weak(cur, next, Ordering::Relaxed, Ordering::Relaxed)
            {
                Ok(_) => return,
                Err(v) => cur = v,
            }
        }
    }

    pub(crate) fn cmd_pending(&self) -> u64 {
        self.cmd_pending_frames.load(Ordering::Relaxed)
    }

    pub(crate) fn set_queue_depth(&self, depth: usize) {
        self.queue_depth.store(depth as u64, Ordering::Relaxed);
        // 顺带采样峰值：待发帧数只在这里更新，入队 / 出队都经过它（§11.3）。
        self.lag_frames.fetch_max(depth as u64, Ordering::Relaxed);
    }

    /// 新任务启动时清零峰值，使 `lag_frames` 的口径是“本任务内”的（§21.9）。
    pub(crate) fn reset_lag(&self) {
        self.lag_frames.store(0, Ordering::Relaxed);
    }

    /// 新任务启动时清零统计计数，使 `stats_snapshot` 的 sent/dropped/rejected
    /// 口径是“本任务”。`frames_submitted` 与 `frames_sent` 必须同批清零，
    /// 否则 `uplink_backlog()`（两者之差）会失真；`task_started_at` 不在此处动，
    /// 它由进入 Starting 时的 `set_task` 重新锚定。
    pub(crate) fn reset_task_counters(&self) {
        self.frames_submitted.store(0, Ordering::Relaxed);
        self.frames_sent.store(0, Ordering::Relaxed);
        self.queue_dropped.store(0, Ordering::Relaxed);
        self.queue_rejected.store(0, Ordering::Relaxed);
    }

    /// 任务结束时写入服务端 `usage.duration` 折算毫秒；未提供写 -1（不清零历史调用方的判断）。
    pub(crate) fn set_last_task_audio_ms(&self, ms: Option<i64>) {
        self.last_task_audio_ms.store(ms.unwrap_or(-1), Ordering::Relaxed);
    }

    /// 只读统计快照；各字段独立原子读，不保证跨字段强一致（与 `get_states` 同约定）。
    pub(crate) fn stats_snapshot(&self) -> StatsSnapshot {
        StatsSnapshot {
            frames_submitted: self.frames_submitted.load(Ordering::Relaxed),
            frames_buffered: self.frames_buffered.load(Ordering::Relaxed),
            frames_sent: self.frames_sent.load(Ordering::Relaxed),
            first_uplink_ms: self.first_uplink_ms(),
            queue_dropped: self.queue_dropped.load(Ordering::Relaxed),
            queue_rejected: self.queue_rejected.load(Ordering::Relaxed),
            channel_full: self.channel_full.load(Ordering::Relaxed),
            queue_depth: self.queue_depth.load(Ordering::Relaxed),
            last_task_audio_ms: self.last_task_audio_ms.load(Ordering::Relaxed),
            rtt_ms: self.rtt_ms.load(Ordering::Relaxed),
            intermediates_coalesced: self.intermediates_coalesced.load(Ordering::Relaxed),
            pong_late_count: self.pong_late_count.load(Ordering::Relaxed),
            lag_frames: self.lag_frames.load(Ordering::Relaxed),
            prewarm_ready: self.prewarm_ready(),
        }
    }

}
