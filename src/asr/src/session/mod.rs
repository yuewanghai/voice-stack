//! 会话任务：权威状态机、命令处理、传输层接入、task_id 路由与背压（§4、§5、§9）。
//!
//! 设计要点：
//! - C ABI 线程只投递命令 / 读状态快照；权威状态与二次校验只在本任务内（§5.3）；
//! - 回调经 `EventHandler` 桥接，先取出事件数据、释放内部锁后再调用（§5.4）；
//! - 启动缓冲保头部，稳态队列按配置策略背压；发送泵独立于命令通道出队上行。
//!
//! 文件划分（按状态机职责，不按行数）：
//! - `shared`：`SessionShared` 共享快照与投递入口，ABI 线程唯一可触达的部分；
//! - `connect`：链路生命周期（握手、失败、退避、重连、拆除）；
//! - `task`：宿主控制面（命令分发、启动、收尾、取消、上下文）；
//! - `audio`：音频带（入队、启动缓冲、排空、上送）与背压；
//! - `inbound`：服务端入站解析、事件归一化、中间结果节流；
//! - `keepalive`：Ping/Pong 与静默判死（§20）；
//! - `fault`：断链、启动期续跑判定、启动超时（§21.5）。
//
// 拆分为纯移动：函数体、条件分支、注释一字未改；只加了 `pub(super)` 可见性标注，
// 让兄弟模块能互相调用（`pub(self)` 只覆盖定义所在模块与其后代）。
// 结构体字段仍留在本模块，对后代天然可见，未加标注。

use crate::channel::{AudioQueue, Command, EnqueueOutcome};
use crate::config::AsrConfig;
use crate::error::CoreError;
use crate::event::AsrEvent;
use crate::protocol::{
    build_continue_task, build_finish_task, build_run_task, parse_server_message, RawEvent,
};
use crate::state::{backfill_task, ConnState, TaskState};
use crate::transport::{BoxTransportFuture, Incoming, Transport, TransportFactory};
use futures_util::FutureExt;
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicI64, AtomicU64, Ordering};
use std::sync::Arc;
use std::sync::Mutex;
use tokio::sync::mpsc;
use tokio::sync::Notify;
use tokio::time::{Duration, Instant};
use uuid::Uuid;

/// 启动期续跑允许的最大积压帧数（约 8 帧 ≈ 1 s）：超过即放弃续跑，直接判任务失败（§21.5）。
const RESUME_MAX_BACKLOG_FRAMES: usize = 8;

/// 对端 close 码中“重连也不会变好”的一类（§21.8）：
/// - 1008 policy violation：鉴权 / 参数 / 业务规则被拒；
/// - 1009 message too big：单帧或单条消息超服务端上限，重发同一包仍会被拒；
/// - 1011 internal error：服务端内部异常，同参数下不可恢复概率高；
/// - 4xxx：注册应用私有码（如 DashScope 的限流 / 配额类），语义由服务端定义，一律不自动重试。
/// 1006（异常关闭，无 close 帧）不在此列：它恰恰是半开链路的主要表现，必须允许重连。
pub(super) fn close_is_fatal(code: u16) -> bool {
    matches!(code, 1008 | 1009 | 1011) || (4000..=4999).contains(&code)
}

/// close 指纹归类（§21.8）：返回 `(新指纹, 连续次数, 是否 fatal)`。
/// 同一 `code|reason` 连续出现两次即 fatal；1008/1009/1011/4xxx 一次即 fatal。
pub(super) fn classify_close(
    code: u16,
    reason: &str,
    prev: Option<&str>,
    repeats: u32,
) -> (Option<String>, u32, bool) {
    let fp = format!("{code}|{reason}");
    let n = if prev == Some(fp.as_str()) {
        repeats.saturating_add(1)
    } else {
        1
    };
    let fatal = close_is_fatal(code) || n >= 2;
    (Some(fp), n, fatal)
}

mod audio;
mod connect;
mod fault;
mod inbound;
mod keepalive;
mod shared;
mod task;

pub(crate) use shared::SessionShared;

/// 事件 / 日志桥接抽象，由 ABI 层实现为 C 回调。
pub(crate) trait EventHandler: Send + Sync + std::any::Any {
    fn on_event(&self, evt: &AsrEvent);
    fn on_log(&self, level: LogLevel, msg: &str);
    /// 向下转型到具体实现（仅 ABI 层注册回调时使用）。
    fn as_any(&self) -> &dyn std::any::Any;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(dead_code)]
pub(crate) enum LogLevel {
    Debug,
    Info,
    Warn,
    Error,
}

/// 握手完成后的待执行意图：启动新任务，或仅恢复链路（重连）。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ConnectIntent {
    /// 握手成功后发送 `run-task` 并进入 `Starting`。
    StartTask,
    /// 仅预热链路：握手成功后保持 Connected+Idle，不发 `run-task`、不上抛事件。
    Prewarm,
    /// 握手成功后仅恢复链路，上抛 `Reconnected`。
    Reconnect,
}

/// 会话任务内部权威状态。
struct SessionTask {
    cmd_rx: mpsc::Receiver<Command>,
    input_rx: mpsc::UnboundedReceiver<AsrEvent>,
    shared: Arc<SessionShared>,
    config: Option<AsrConfig>,
    active_task_id: Option<String>,
    queue: AudioQueue,
    startup_buffer: VecDeque<(u64, Vec<u8>)>,
    ws: Option<Box<dyn Transport>>,
    notify: Arc<Notify>,
    factory: Option<TransportFactory>,
    shutdown: bool,
    reconnect_attempts: u32,
    starting_deadline: Option<Instant>,
    /// 握手期收到 finish-task：等 TaskStarted 落地后再发，避免 1003（§4.10）
    pending_finish: bool,
    reconnect_at: Option<Instant>,
    /// 在途握手 future；挂主循环并发分支，握手期间命令通道仍可被 poll（§4.3 握手期可 cancel）。
    pending_connect: Option<BoxTransportFuture>,
    /// 握手完成后的待执行意图。
    pending_intent: Option<ConnectIntent>,
    /// 最近一次本端发出 Ping 的时刻；用于保活失步判定（§4.5.4）。
    last_ping_sent: Option<Instant>,
    /// 下一次 Ping 的绝对时刻；禁用或链路未建立时为 None。
    /// 必须是绝对时刻而非 `sleep(interval)`：后者在 `select!` 每轮重建，
    /// 任何其它分支（上行泵、入站帧、命令）先就绪都会把计时器重置，
    /// 导致活跃说话期间 Ping 永不发出（§4.5.4）。
    next_ping_at: Option<Instant>,
    /// 等待 Pong 应答的截止时刻；超时未收到 Pong 判定链路失步。
    pong_deadline: Option<Instant>,
    /// 连续未收到 Pong 应答的 Ping 次数。
    unanswered_pings: u32,
    /// 服务端静默判定截止时刻（§18.3）：首次到点只重新武装，第二次仍未收到任何
    /// 入站消息才判失败，等价于 2×`idle_timeout_ms`。
    idle_deadline: Option<Instant>,
    idle_strikes: u8,
    /// 最近一次成功上行音频的时刻；静默期不武装 idle（§19.1）。
    last_audio_sent_at: Option<Instant>,
    /// 最近一次入站消息的时刻；idle 截止点以它为基准。
    last_inbound_at: Option<Instant>,
    /// 中间结果节流：只保留最新一条 pending（§19.4）。
    pending_intermediate: Option<AsrEvent>,
    intermediate_deadline: Option<Instant>,
    /// 收帧单调序号；帧长固定，序号即时间轴（§21.2）。启动缓冲按 (seq, payload) 保存，
    /// 续跑时据此只重放“未上行”的部分（§21.5）。
    recv_seq: u64,
    /// 已成功上行的最大帧号；预录与续跑都以此判定“未上行”（§21.2）。
    sent_seq: u64,
    /// 单个任务内的可恢复失败次数；不随握手成功归零（§21.6）。
    task_attempts: u32,
    /// 尾帧收尾剩余帧数；`Some` 表示处于收尾窗口（§21.4）。
    tail_pending: Option<u32>,
    /// 尾帧窗口的兜底截止：宿主松手后不再喂帧时，不能无限等（§21.4）。
    tail_deadline: Option<Instant>,
    /// 本任务是否已对外发出 `TaskStarted`；只有在这之前才允许启动期续跑（§21.5）。
    task_announced: bool,
    /// 启动期续跑待执行（§21.5）。
    resume_pending: bool,
    /// `run-task` 已发出、`task-started` 尚未返回：允许启动缓冲提前上行（§21.10）。
    prestart_uplink: bool,
    /// 本次任务是否已用过续跑（只允许一次）。
    resume_used: bool,
    /// 上一次对端 close 的指纹（`code|reason`）：同一指纹连续出现两次即升级为 fatal（§21.8）。
    last_close_fp: Option<String>,
    /// 当前指纹已连续出现的次数。
    close_repeats: u32,
}

impl SessionTask {
    fn new(
        cmd_rx: mpsc::Receiver<Command>,
        input_rx: mpsc::UnboundedReceiver<AsrEvent>,
        shared: Arc<SessionShared>,
        factory: Option<TransportFactory>,
    ) -> Self {
        Self {
            cmd_rx,
            input_rx,
            shared,
            config: None,
            active_task_id: None,
            queue: AudioQueue::new(200),
            startup_buffer: VecDeque::new(),
            ws: None,
            notify: Arc::new(Notify::new()),
            factory,
            shutdown: false,
            reconnect_attempts: 0,
            starting_deadline: None,
            pending_finish: false,
            reconnect_at: None,
            pending_connect: None,
            pending_intent: None,
            last_ping_sent: None,
            next_ping_at: None,
            pong_deadline: None,
            unanswered_pings: 0,
            idle_deadline: None,
            idle_strikes: 0,
            last_audio_sent_at: None,
            last_inbound_at: None,
            pending_intermediate: None,
            intermediate_deadline: None,
            recv_seq: 0,
            sent_seq: 0,
            task_attempts: 0,
            tail_pending: None,
            tail_deadline: None,
            task_announced: false,
            resume_pending: false,
            prestart_uplink: false,
            resume_used: false,
            last_close_fp: None,
            close_repeats: 0,
        }
    }

    /// 主循环：命令通道、入站帧、出站发送泵、保活 Ping、超时与重连并发驱动。
    async fn run(mut self) {
        loop {
            tokio::select! {
                cmd = self.cmd_rx.recv() => {
                    match cmd {
                        Some(c) => self.handle_command(c).await,
                        None => { self.shutdown = true; }
                    }
                }
                incoming = Self::recv_inbound(&mut self.ws) => {
                    match incoming {
                        Some(Ok(msg)) => self.handle_incoming(msg).await,
                        Some(Err(e)) => self.on_lost(e).await,
                        None => continue,
                    }
                }
                _ = self.notify.notified() => {
                    self.pump_outbound().await;
                    self.try_deferred_finish().await;
                }
                _ = Self::wait_option(self.next_ping_at) => {
                    self.send_keepalive_ping().await;
                }
                _ = Self::wait_option(self.pong_deadline) => {
                    self.on_pong_timeout().await;
                }
                evt = self.input_rx.recv() => {
                    if let Some(evt) = evt {
                        self.shared.handler.on_event(&evt);
                    }
                }
                _ = Self::wait_option(self.intermediate_deadline) => {
                    self.flush_intermediate();
                }
                _ = Self::wait_option(self.idle_deadline) => {
                    self.on_idle_timeout().await;
                }
                _ = Self::wait_option(self.tail_deadline) => {
                    self.on_tail_timeout().await;
                }
                _ = Self::wait_option(self.starting_deadline) => {
                    self.on_starting_timeout().await;
                }
                _ = Self::wait_option(self.reconnect_at) => {
                    self.try_reconnect().await;
                }
                connect = Self::poll_connect(&mut self.pending_connect) => {
                    let intent = self.pending_intent.take();
                    match connect {
                        Some(result) => self.finish_connect(result, intent).await,
                        None => continue,
                    }
                }
            }
            if self.shutdown || self.shared.quit.load(Ordering::Relaxed) {
                break;
            }
        }
        self.teardown().await;
    }

    /// 等待到指定时刻；无时刻则挂起，避免 select 空转。
    async fn wait_option(deadline: Option<Instant>) {
        match deadline {
            Some(d) => tokio::time::sleep_until(d).await,
            None => std::future::pending().await,
        }
    }
}

/// 生产传输层工厂：rustls WSS 握手 + Bearer 鉴权。
fn default_factory() -> TransportFactory {
    Arc::new(|cfg: &AsrConfig| {
        let endpoint = cfg.endpoint.clone();
        let key = cfg.api_key.clone();
        Box::pin(async move {
            let ws = crate::connection::WsConn::connect(&endpoint, &key).await?;
            Ok(Box::new(ws) as Box<dyn Transport>)
        })
    })
}

/// 创建会话：打开命令通道、挂载任务到全局 Runtime，返回共享句柄。
pub(crate) fn spawn(
    handler: Arc<dyn EventHandler>,
    cmd_capacity: usize,
    factory: Option<TransportFactory>,
) -> Arc<SessionShared> {
    let (cmd_tx, cmd_rx) = mpsc::channel(cmd_capacity);
    let (input_tx, input_rx) = mpsc::unbounded_channel();
    let (done, done_notify) = crate::runtime::DoneSignal::new();
    let shared = SessionShared::new(cmd_tx, input_tx, handler, done);
    let task = SessionTask::new(cmd_rx, input_rx, shared.clone(), factory);
    let shared_for_task = shared.clone();
    crate::runtime::spawn_session(async move {
        // 任务内 panic 隔离（§5.5）：catch_unwind 捕获后复位状态、上抛内部错误事件，
        // 并照常置结束信号，避免 `free` 白等；任务持有的链路 / 队列随 drop 释放。
        let panicked = std::panic::AssertUnwindSafe(task.run())
            .catch_unwind()
            .await
            .is_err();
        if panicked {
            shared_for_task.set_conn(ConnState::Failed);
            shared_for_task.set_task(TaskState::Failed);
            let err = CoreError::Internal("会话任务内部 panic，已隔离".to_string());
            shared_for_task.record_error(&err);
            shared_for_task.handler.on_event(&AsrEvent::TaskFailed {
                code: "INTERNAL".to_string(),
                message: err.message(),
            });
        }
        shared_for_task.handler.on_log(LogLevel::Debug, "会话任务已退出");
        done_notify.mark_done();
    });
    shared
}
