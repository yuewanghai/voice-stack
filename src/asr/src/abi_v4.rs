//! 4.0 的 C ABI（7 个符号）—— 已接真实会话层。
//!
//! 与 3.0.6 的 `abi.rs` 互斥：`Cargo.toml` 的 `abi-v4` feature 打开时编译本模块、
//! 关掉旧的 21 符号面，两者不共存（同名符号会打架）。
//!
//! 分工：
//! - **采集/重采样/聚合之外的一切都在这里**：命令解析、状态机、租约与墙钟、
//!   快照组装（2 KB 预算、`seq` 单调、`level` 只在变化帧与心跳帧出现）。
//! - **会话层（`session`）只负责线协议**：握手、run/continue/finish、收发、重连、
//!   背压。它不知道 4.0 的快照长什么样，只把 `AsrEvent` 抛给我们。
//!
//! 这样线协议（云端）与展示协议（UI）之间只有一层很薄的翻译，换 UI 或换服务端
//! 各自都不牵动对方。

use std::ffi::{c_char, c_int, c_void, CStr};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use crate::agg::Agg;
use crate::channel::Command;
use crate::config::AsrConfig;
use crate::event::AsrEvent;
use crate::session::{self, EventHandler, LogLevel, SessionShared};

pub const QWEN_ASR_VERSION: &str = "5.0.0-alpha.1";
pub const ABI_VERSION: c_int = 4;

const OK: c_int = 0;
const ERR_INVALID_HANDLE: c_int = 1001;
const ERR_INVALID_CONFIG: c_int = 1002;
const ERR_INVALID_STATE: c_int = 1003;
const ERR_QUEUE_FULL: c_int = 1004;
const ERR_CHANNEL_CLOSED: c_int = 1005;
const ERR_AUTH_FAILED: c_int = 1006;
const ERR_INTERNAL: c_int = 1010;
const ERR_LEASE_EXPIRED: c_int = 1012;
const ERR_WALLCLOCK_EXCEEDED: c_int = 1013;
const ERR_C_TIMEOUT: c_int = 1009;
const ERR_CAPTURE_LOST: c_int = 1014;

/// `feed_pcm` 的字节上限（4 秒 16k/mono/S16）。
const MAX_FEED_BYTES: usize = 65536;
const DEFAULT_FRAME_MS: u32 = 128;
/// 只允许全局配置改的三件套；任务级 `start.cfg` 与 `start.cfg` 内联块都不许碰。
const AUTH_KEYS: [&str; 3] = ["api_key", "endpoint", "model"];
const DEFAULT_LEASE_TTL_MS: u64 = 3000;
/// 异常兜底，不是“录音时长上限”：正常 PTT 由松键结束，不会触发。
/// 默认 5 分钟，可配 60 s–600 s；见定稿方案 §6.2。
const DEFAULT_MAX_TASK_MS: u64 = 300_000;
const MIN_MAX_TASK_MS: u64 = 60_000;
const MAX_MAX_TASK_MS: u64 = 600_000;
/// 收尾宽限：`stop` 或墙钟命中后，等云端最后一次 `task-finished` 的上限。
const FINISH_GRACE_MS: u64 = 1_500;
/// 快照硬上限（含 JSON 语法），见定稿方案 §5.5。
const SNAPSHOT_BUDGET: usize = 2048;
/// `composing.text` 的单段上限。
const COMPOSING_BUDGET: usize = 1200;
const MAGIC: u64 = 0x5157_4153_5200_0004;

pub type SnapshotCb = extern "C" fn(ud: *mut c_void, snapshot: *const c_char, len: usize);
pub type LogCb = extern "C" fn(ud: *mut c_void, level: c_int, msg: *const c_char, len: usize);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum State {
    Idle,
    Starting,
    Streaming,
    Finishing,
    Failed,
}

impl State {
    fn as_str(self) -> &'static str {
        match self {
            State::Idle => "idle",
            State::Starting => "starting",
            State::Streaming => "streaming",
            State::Finishing => "finishing",
            State::Failed => "failed",
        }
    }
}

/// 快照的单一取样点。所有字段的读写都在这一把锁里，`seq` 也只在这里递增。
struct SnapState {
    state: State,
    state_seq: u64,
    seq: u64,
    task: String,
    /// 宿主（voice-ui）为本次任务分配的单调会话号；0 表示 prewarm 等无任务帧。
    /// 快照回传后由宿主按槽位比对，迟到旧帧不会污染新会话。
    session_id: u64,
    committed_total: u64,
    /// 最近 ≤4 句，按时间正序。
    tail: Vec<(u64, String)>,
    composing: Option<(u64, String)>,
    last_error: Option<(c_int, String, u64)>,
    ended_seq: u64,
    level: u32,
}

impl Default for SnapState {
    fn default() -> Self {
        Self {
            state: State::Idle,
            state_seq: 0,
            seq: 0,
            task: String::new(),
            session_id: 0,
            committed_total: 0,
            tail: Vec::new(),
            composing: None,
            last_error: None,
            ended_seq: 0,
            level: 0,
        }
    }
}

struct Sink {
    snap: Mutex<SnapState>,
    /// 订阅者表：id 从 1 开始，create 的回调固定占 1 号；最多 4 个。
    subs: std::sync::RwLock<Vec<(u32, SnapshotCb, usize)>>,
    next_sub_id: AtomicU32,
    /// 已提交句尾保留条数，来自 `snapshot_commit_tail`（1–4，默认 4）。
    commit_tail: AtomicU64,
    dirty: AtomicBool,
    /// 下一次要推的帧是否带 `level`；电平变化只搭车，不单独推帧。
    level_frame: AtomicBool,
    /// 给 UI 60 Hz 轮询的无锁最新值（0–10 格）。
    level_value: AtomicU32,
    /// 回调串行化：同一时刻只允许一个线程进宿主回调。
    pushing: AtomicBool,
    /// 串行化期间又有新变化，当前这次推送结束后补一帧。
    pending: AtomicBool,
    /// 快照合并窗口与心跳周期，来自 `snapshot_push_min_ms` / `snapshot_heartbeat_ms`。
    push_min_ms: AtomicU64,
    heartbeat_ms: AtomicU64,
    last_push: Mutex<Instant>,
}

// 裸 `ud` 是宿主的东西；Sink 跨线程只读透传，生命周期由宿主保证。
unsafe impl Send for Sink {}
unsafe impl Sync for Sink {}

impl Sink {
    fn current_state(&self) -> State {
        self.snap.lock().unwrap().state
    }

    fn mark_dirty(&self) {
        self.dirty.store(true, Ordering::Release);
    }

    fn set_state(&self, s: State) {
        let mut g = self.snap.lock().unwrap();
        if g.state != s {
            g.state = s;
            g.state_seq += 1;
            drop(g);
            self.level_frame.store(true, Ordering::Release);
            self.mark_dirty();
        }
    }

    fn set_level(&self, level: u32) {
        let level = level.min(10);
        let mut g = self.snap.lock().unwrap();
        g.level = level;
        drop(g);
        // 不单独推帧，但让下一次已经要推的帧带上最新 level。
        // UI 另有 `qwen_asr_level` 无锁读数，不依赖这条快照路径。
        self.level_frame.store(true, Ordering::Release);
        self.level_value.store(level, Ordering::Release);
    }

    fn begin_task(&self, task: &str, session_id: u64) {
        let mut g = self.snap.lock().unwrap();
        g.state = State::Starting;
        g.state_seq += 1;
        g.task = task.to_string();
        g.session_id = session_id;
        g.committed_total = 0;
        g.tail.clear();
        g.composing = None;
        g.last_error = None;
        g.ended_seq = 0;
        drop(g);
        self.mark_dirty();
    }

    fn set_error(&self, code: c_int, msg: &str, state: Option<State>) {
        let mut g = self.snap.lock().unwrap();
        let at = g.seq + 1;
        g.last_error = Some((code, msg.to_string(), at));
        if let Some(s) = state {
            if g.state != s {
                g.state = s;
                g.state_seq += 1;
            }
        }
        drop(g);
        self.mark_dirty();
    }

    fn finish(&self, ok: bool) {
        let mut g = self.snap.lock().unwrap();
        if ok {
            g.ended_seq = g.seq + 1; // 本帧即结束帧，UI 只认领一次
        }
        g.state = State::Idle;
        g.state_seq += 1;
        g.composing = None;
        drop(g);
        self.mark_dirty();
    }

    fn cancel(&self, clear_error: bool) {
        let mut g = self.snap.lock().unwrap();
        g.state = State::Idle;
        g.state_seq += 1;
        g.ended_seq = 0;
        g.composing = None;
        if clear_error {
            g.last_error = None;
        }
        drop(g);
        self.mark_dirty();
    }

    fn on_intermediate(&self, sid: u64, text: String) {
        let mut g = self.snap.lock().unwrap();
        if g.state == State::Idle || g.state == State::Failed {
            return;
        }
        g.composing = Some((sid, text));
        drop(g);
        self.mark_dirty();
    }

    fn on_final(&self, sid: u64, text: String) {
        let mut g = self.snap.lock().unwrap();
        if g.state == State::Idle || g.state == State::Failed {
            return;
        }
        // 云端会为静音段/无效段回空句尾；空句不能占 committed_total，
        // 也不能挤掉 committed_tail 里真正的文本，只需把 composing 收掉。
        if text.trim().is_empty() {
            g.composing = None;
            drop(g);
            self.mark_dirty();
            return;
        }
        g.committed_total += 1;
        g.tail.push((sid, text));
        let keep = self.commit_tail.load(Ordering::Relaxed).clamp(1, 4) as usize;
        while g.tail.len() > keep {
            g.tail.remove(0);
        }
        g.composing = None;
        drop(g);
        self.mark_dirty();
    }

    /// 把 0–1000 的满量程均方根映射成 UI 的 0–10 格。
    ///
    /// 这里是感知映射，不是线性百分比：语音的 RMS 通常只有满量程的
    /// 1%–10%，直接除以 100 会长期停在 0–1 格。把 -60…-20 dBFS 分成
    /// 10 段（4 dB 一格），正常说话落到 4–7 格；低于 -54 dBFS 直接归零，
    /// 避免底噪一直点亮一格。
    fn level_bars(level_permille: u32) -> u32 {
        if level_permille <= 2 {
            return 0;
        }
        let db = 20.0 * (level_permille as f64 / 1000.0).log10();
        (((db + 60.0) / 3.4).round() as i32).clamp(0, 10) as u32
    }

    /// 组装并推送一帧。`with_level` 为 true 时带 `level`（状态帧 / 文本帧 / 心跳帧）。
    fn push(&self, heartbeat: bool) {
        // 宿主回调不保证可重入：pusher 线程和 dispatch("sync") 可能同时到这里。
        // 抢不到“推送权”就把 dirty 挂起，由正在推的那次补发，绝不并发进回调。
        if self.pushing.swap(true, Ordering::AcqRel) {
            self.pending.store(true, Ordering::Release);
            return;
        }
        let mut heartbeat = heartbeat;
        loop {
            let with_level = heartbeat || self.level_frame.swap(false, Ordering::AcqRel);
            let text = {
                let mut g = self.snap.lock().unwrap();
                g.seq += 1;
                build_snapshot(&g, with_level)
            };
            let subs = self.subs.read().unwrap().clone();
            for (_, cb, ud) in subs {
                (cb)(ud as *mut c_void, text.as_ptr() as *const c_char, text.len());
            }
            *self.last_push.lock().unwrap() = Instant::now();
            // 先清 pending 再检查：清理之后进来的 push 会自己把 pending 置回 true。
            self.pending.store(false, Ordering::Release);
            if !self.pending.swap(false, Ordering::AcqRel) {
                break;
            }
            heartbeat = true;
        }
        self.pushing.store(false, Ordering::Release);
    }
}

fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 8);
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

/// 按 UTF-8 字符边界截断到 `max` 字节。返回（截断后的串，是否截断）。
fn truncate_utf8(s: &str, max: usize) -> (String, bool) {
    if s.len() <= max {
        return (s.to_string(), false);
    }
    let mut end = max;
    while end > 0 && !s.is_char_boundary(end) {
        end -= 1;
    }
    (s[..end].to_string(), true)
}

/// 在锁内调用，保证 `seq`/状态/文本来自同一时刻（§5.8）。
fn build_snapshot(g: &SnapState, with_level: bool) -> String {
    let mut truncated = false;

    let composing = g.composing.as_ref().map(|(sid, text)| {
        let (body, cut) = truncate_utf8(text, COMPOSING_BUDGET);
        truncated |= cut;
        (sid, json_escape(&body))
    });

    let mut head = format!(
        "{{\"v\":1,\"seq\":{},\"task\":\"{}\",\"session_id\":{},\"state\":\"{}\",\"state_seq\":{},\
\"committed_total\":{},\"ended_seq\":{}",
        g.seq,
        json_escape(&g.task),
        g.session_id,
        g.state.as_str(),
        g.state_seq,
        g.committed_total,
        g.ended_seq
    );
    if let Some((code, msg, at)) = &g.last_error {
        head.push_str(&format!(
            ",\"last_error\":{{\"code\":{},\"msg\":\"{}\",\"at_seq\":{}}}",
            code,
            json_escape(msg),
            at
        ));
    } else {
        head.push_str(",\"last_error\":null");
    }
    if with_level {
        head.push_str(&format!(",\"level\":{}", g.level));
    }

    // 预算：先把固定字段与 composing 占掉，剩余给 committed_tail（从最新往回填）。
    let composing_cost = composing
        .as_ref()
        .map(|(sid, t)| format!(",\"composing\":{{\"sid\":{},\"text\":\"{}\"}}", sid, t).len())
        .unwrap_or_else(|| ",\"composing\":null".len());
    let used = head.len() + composing_cost + ",\"committed_tail\":[]".len() + ",\"truncated\":false}".len();

    let mut tail_items: Vec<String> = Vec::new();
    let mut remaining = SNAPSHOT_BUDGET.saturating_sub(used + 8);
    for (sid, text) in g.tail.iter().rev() {
        let t = json_escape(text);
        let cost = t.len() + format!("{{\"sid\":{},\"text\":\"\"}},", sid).len();
        if cost > remaining {
            truncated = true;
            break;
        }
        remaining -= cost;
        tail_items.push(format!("{{\"sid\":{},\"text\":\"{}\"}}", sid, t));
    }
    tail_items.reverse();
    if tail_items.len() < g.tail.len() {
        truncated = true;
    }

    let composing_json = match composing {
        Some((sid, t)) => format!(",\"composing\":{{\"sid\":{},\"text\":\"{}\"}}", sid, t),
        None => ",\"composing\":null".to_string(),
    };

    format!(
        "{}{},\"committed_tail\":[{}],\"truncated\":{}}}",
        head,
        composing_json,
        tail_items.join(","),
        truncated
    )
}

/// 把会话层事件翻译成快照状态。**只改状态，不做序列化**。
struct Handler4 {
    sink: Arc<Sink>,
    watch: Arc<LeaseWatch>,
    log_cb: Option<LogCb>,
    ud: usize,
    done: Arc<AtomicU64>,
    failed: Arc<AtomicU64>,
}

impl EventHandler for Handler4 {
    fn on_event(&self, evt: &AsrEvent) {
        match evt {
            AsrEvent::TaskStarted => self.sink.set_state(State::Streaming),
            AsrEvent::SentenceBegin { sentence_id } => {
                self.sink.on_intermediate(*sentence_id, String::new())
            }
            AsrEvent::Intermediate {
                sentence_id,
                text,
            } => self.sink.on_intermediate(*sentence_id, text.clone()),
            AsrEvent::SentenceFinal {
                sentence_id,
                text,
                ..
            } => self.sink.on_final(*sentence_id, text.clone()),
            AsrEvent::TaskFinished { .. } => {
                self.done.fetch_add(1, Ordering::Relaxed);
                self.watch.on_task_end();
                self.sink.finish(true);
            }
            AsrEvent::TaskFailed { code, message } => {
                self.failed.fetch_add(1, Ordering::Relaxed);
                self.watch.on_task_end();
                let rc = map_remote_code(code);
                self.sink.set_error(rc, message, Some(State::Failed));
            }
            AsrEvent::ConnectionLost => {
                self.failed.fetch_add(1, Ordering::Relaxed);
                self.watch.on_task_end();
                self.sink.set_error(1007, "连接丢失", Some(State::Failed));
            }
            AsrEvent::Reconnected => self.sink.set_state(State::Starting),
            AsrEvent::Rms { level_permille, .. } => {
                self.sink.set_level(Sink::level_bars(*level_permille))
            }
            AsrEvent::AudioBlock { .. } => {}
        }
    }

    fn on_log(&self, level: LogLevel, msg: &str) {
        if let Some(cb) = self.log_cb {
            let lv = match level {
                LogLevel::Debug => 0,
                LogLevel::Info => 1,
                LogLevel::Warn => 2,
                LogLevel::Error => 3,
            };
            cb(self.ud as *mut c_void, lv, msg.as_ptr() as *const c_char, msg.len());
        }
    }

    fn as_any(&self) -> &dyn std::any::Any {
        self
    }
}

fn map_remote_code(code: &str) -> c_int {
    let c = code.to_ascii_uppercase();
    if c.contains("AUTH") || c.contains("KEY") || c.contains("PERMISSION") {
        1006
    } else if c.contains("NETWORK") || c.contains("TIMEOUT") {
        1007
    } else {
        1008
    }
}

/// 租约两阶段的共享时钟。看门狗线程与 ABI 调用路径都只动这里的原子量，
/// 不通过 `Inner` 互相等待。
struct LeaseWatch {
    stop: AtomicBool,
    active: AtomicBool,
    hard: AtomicBool,
    suspect: AtomicBool,
    closed: AtomicBool,
    last_ms: AtomicU64,
    soft_ms: AtomicU64,
    hard_ms: AtomicU64,
    close_at_ms: AtomicU64,
    late_count: AtomicU64,
    hard_count: AtomicU64,
}

/// 软到期后的观察窗：真崩溃最多多传这么长，UI 短暂卡顿则有机会恢复。
const LEASE_HARD_GRACE_MS: u64 = 1_500;
/// 硬到期后的收尾宽限，复用正常 `task-finished` 窗口。
const LEASE_CLOSE_GRACE_MS: u64 = 1_500;

fn epoch_ms() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

impl LeaseWatch {
    fn new(soft_ms: u64) -> Self {
        Self {
            stop: AtomicBool::new(false),
            active: AtomicBool::new(false),
            hard: AtomicBool::new(false),
            suspect: AtomicBool::new(false),
            closed: AtomicBool::new(false),
            last_ms: AtomicU64::new(epoch_ms()),
            soft_ms: AtomicU64::new(soft_ms),
            hard_ms: AtomicU64::new(soft_ms + LEASE_HARD_GRACE_MS),
            close_at_ms: AtomicU64::new(0),
            late_count: AtomicU64::new(0),
            hard_count: AtomicU64::new(0),
        }
    }

    fn on_start(&self) {
        self.last_ms.store(epoch_ms(), Ordering::Relaxed);
        self.active.store(true, Ordering::Release);
        self.hard.store(false, Ordering::Release);
        self.suspect.store(false, Ordering::Release);
        self.closed.store(false, Ordering::Release);
        self.close_at_ms.store(0, Ordering::Relaxed);
    }

    fn on_lease(&self) {
        self.last_ms.store(epoch_ms(), Ordering::Relaxed);
        if self.suspect.load(Ordering::Acquire) && !self.hard.load(Ordering::Acquire) {
            self.suspect.store(false, Ordering::Release);
            self.late_count.fetch_add(1, Ordering::Relaxed);
        }
    }

    fn on_stop(&self) {
        self.active.store(false, Ordering::Release);
        self.suspect.store(false, Ordering::Release);
    }

    /// 任务已经由正常路径收尾（服务端 task-finished / failed）：看门狗不要再补 Reset。
    fn on_task_end(&self) {
        self.active.store(false, Ordering::Release);
        self.suspect.store(false, Ordering::Release);
        self.closed.store(true, Ordering::Release);
    }

    fn set_soft(&self, soft_ms: u64) {
        self.soft_ms.store(soft_ms, Ordering::Relaxed);
        self.hard_ms.store(soft_ms + LEASE_HARD_GRACE_MS, Ordering::Relaxed);
    }
}

/// 16 kHz/mono/S16 PCM 的均方根，返回 0–1000 的满量程千分比。
fn pcm_rms_permille(pcm: &[u8]) -> u32 {
    let n = pcm.len() / 2;
    if n == 0 {
        return 0;
    }
    let mut acc: u64 = 0;
    for chunk in pcm.chunks_exact(2) {
        let v = i16::from_le_bytes([chunk[0], chunk[1]]) as i64;
        acc = acc.saturating_add((v * v) as u64);
    }
    let rms = (acc as f64 / n as f64).sqrt();
    ((rms / 32768.0) * 1000.0).round().clamp(0.0, 1000.0) as u32
}

struct Inner {
    state: State,
    task: String,
    /// create 时的全局配置（原样保存，`config`/`start` 在其上增量合并）。
    cfg: serde_json::Value,
    frame_ms: u32,
    lease_ttl_ms: u64,
    max_task_ms: u64,
    /// `finishing` 的收尾截止点；`None` 表示不在收尾期。
    finish_deadline: Option<Instant>,
    last_lease: Instant,
    task_started: Instant,
    agg: Agg,
    last_error: Option<(c_int, String)>,
    fed_bytes: u64,
    /// TaskStarted 之前喂进来的帧数（pre-roll 量），只用于 stats。
    preroll_frames: u64,
    killed: bool,
    shared: Arc<SessionShared>,
}

#[allow(non_camel_case_types)]
pub struct qwen_asr {
    magic: u64,
    inner: Arc<Mutex<Inner>>,
    watch: Arc<LeaseWatch>,
    watchdog: Mutex<Option<JoinHandle<()>>>,
    sink: Arc<Sink>,
    alive: Arc<AtomicBool>,
    done: Arc<AtomicU64>,
    failed: Arc<AtomicU64>,
    log_cb: Option<LogCb>,
    ud: usize,
    #[allow(dead_code)]
    seq_hint: AtomicU64,
}

// 裸指针只透传，句柄本身跨线程移动由宿主保证生命周期。
unsafe impl Send for qwen_asr {}
unsafe impl Sync for qwen_asr {}

impl qwen_asr {
    fn is_alive(&self) -> bool {
        self.magic == MAGIC
    }
}

fn with_guard<F: FnOnce() -> c_int>(f: F) -> c_int {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(rc) => rc,
        Err(_) => ERR_INTERNAL,
    }
}

unsafe fn handle<'a>(h: *mut qwen_asr) -> Option<&'a qwen_asr> {
    if h.is_null() {
        return None;
    }
    let h = &*h;
    if h.is_alive() {
        Some(h)
    } else {
        None
    }
}

/// 与 `abi.rs::gate` 同构的最小门禁：只判状态，不判帧长（3.0.6 的会话层本来就不判）。
fn post4(shared: &SessionShared, cmd: Command) -> c_int {
    let (conn, task) = shared.raw_states();
    use crate::state::{ConnState, TaskState};
    let ok = match &cmd {
        // 命令 FIFO 保证 StartTask 在 FinishTask 之后被消费；`raw_states` 的快照
        // 可能还停在上一任务的 Finishing，按它判会误拒紧接着的 start。
        Command::StartTask => true,
        // FinishTask / FeedPcm 不看会话侧任务态：命令在通道里 FIFO 排在 StartTask 之后，
        // 而 `raw_states` 可能还是 Idle（start 刚入队未被消费），按它判定会误报 1003。
        // 真正的状态门在 ABI 层（本地 Starting/Streaming/Finishing）和会话 feed 内。
        Command::FinishTask { .. } => true,
        Command::FeedPcm(_) | Command::FeedFrames(_) => true,
        Command::Cancel => conn == ConnState::Connecting || task == TaskState::Starting,
        Command::Reset | Command::Shutdown | Command::Prewarm => true,
        Command::UpdateContext(_) => task == TaskState::Streaming,
    };
    if !ok {
        return ERR_INVALID_STATE;
    }
    match shared.cmd_tx.try_send(cmd) {
        Ok(()) => OK,
        Err(tokio::sync::mpsc::error::TrySendError::Full(_)) => ERR_QUEUE_FULL,
        Err(tokio::sync::mpsc::error::TrySendError::Closed(_)) => ERR_CHANNEL_CLOSED,
    }
}

fn map_core_err(e: &crate::error::CoreError) -> c_int {
    use crate::error::CoreError;
    match e {
        CoreError::InvalidConfig(_) => ERR_INVALID_CONFIG,
        CoreError::InvalidState(_) => ERR_INVALID_STATE,
        CoreError::InvalidHandle => ERR_INVALID_HANDLE,
        CoreError::QueueFull => ERR_QUEUE_FULL,
        CoreError::ChannelClosed => ERR_CHANNEL_CLOSED,
        CoreError::AuthFailed(_) => ERR_AUTH_FAILED,
        CoreError::Network(_) => 1007,
        CoreError::Timeout(_) => 1009,
        _ => ERR_INTERNAL,
    }
}

/// 从 4.0 的 cfg JSON 造 3.0.6 会话层的配置：只映射键名，非法值落回默认（不报错）。
fn build_asr_cfg(
    v: &serde_json::Value,
    allow_auth: bool,
) -> Result<AsrConfig, crate::error::CoreError> {
    let mut obj = v.as_object().cloned().unwrap_or_default();
    // `uplink_frame_ms` 优先取顶层，其次 `debug` 子对象；非法值回落 128。
    let ms = obj
        .get("uplink_frame_ms")
        .and_then(|x| x.as_u64())
        .or_else(|| {
            obj.get("debug")
                .and_then(|d| d.get("uplink_frame_ms"))
                .and_then(|x| x.as_u64())
        })
        .map(|m| m as u32)
        .unwrap_or(DEFAULT_FRAME_MS);
    let ms = if crate::agg::FRAME_MS_ALLOWED.contains(&ms) {
        ms
    } else {
        DEFAULT_FRAME_MS
    };
    obj.insert("audio_frame_ms".to_string(), serde_json::json!(ms));
    // 未知键由 AsrConfig 自行忽略；这里只负责把 4.0 的名字翻译成 3.0 的名字。
    let json = serde_json::to_string(&serde_json::Value::Object(obj))
        .map_err(|e| crate::error::CoreError::InvalidConfig(format!("配置序列化失败: {e}")))?;
    AsrConfig::from_json(&json, allow_auth)
}

/// 帧长以会话层配置为准，改配置后重建聚合器。
fn rebuild_agg(inner: &mut Inner, cfg: &AsrConfig) {
    inner.frame_ms = cfg.audio_frame_ms as u32;
    inner.agg = Agg::new(inner.frame_ms).expect("frame_ms 已夹到白名单内");
}

fn spawn_pusher(sink: Arc<Sink>, alive: Arc<AtomicBool>) {
    let _ = std::thread::Builder::new()
        .name("qwen-asr-snap".to_string())
        .spawn(move || {
            while alive.load(Ordering::Acquire) {
                std::thread::sleep(Duration::from_millis(10));
                let last = *sink.last_push.lock().unwrap();
                let elapsed = last.elapsed();
                let push_min = sink.push_min_ms.load(Ordering::Relaxed);
                let heartbeat = sink.heartbeat_ms.load(Ordering::Relaxed);
                if sink.dirty.load(Ordering::Acquire) {
                    if elapsed >= Duration::from_millis(push_min) {
                        sink.dirty.store(false, Ordering::Release);
                        sink.push(false);
                    }
                } else if elapsed >= Duration::from_millis(heartbeat) {
                    sink.push(true); // 心跳帧带 level
                }
            }
        });
}

/// 新增一个快照订阅者（4.1）。返回订阅 id（≥1），超过 4 个返回 1004。
/// create 时传入的回调固定占 1 号；订阅者与主回调共享同一 `seq` 流与同一合并窗口。
#[no_mangle]
pub extern "C" fn qwen_asr_subscribe(
    h: *mut qwen_asr,
    cb: Option<SnapshotCb>,
    ud: *mut c_void,
) -> c_int {
    with_guard(|| {
        let Some(h) = (unsafe { handle(h) }) else {
            return ERR_INVALID_HANDLE;
        };
        let Some(cb) = cb else { return ERR_INVALID_CONFIG };
        let mut subs = match h.sink.subs.write() {
            Ok(g) => g,
            Err(_) => return ERR_INTERNAL,
        };
        if subs.len() >= 4 {
            return ERR_QUEUE_FULL;
        }
        let id = h.sink.next_sub_id.fetch_add(1, Ordering::Relaxed);
        subs.push((id, cb, ud as usize));
        drop(subs);
        // 新订阅者接入即收一帧全量：广播一次，既有订阅者也会各得一帧
        // （seq 递增，不回放历史）。不在这里按订阅者单独组装，避免文本分叉。
        h.sink.push(false);
        id as c_int
    })
}

/// 注销订阅者（4.1）。1 号是 create 的主回调，不允许单独注销。
#[no_mangle]
pub extern "C" fn qwen_asr_unsubscribe(h: *mut qwen_asr, sub_id: c_int) -> c_int {
    with_guard(|| {
        let Some(h) = (unsafe { handle(h) }) else {
            return ERR_INVALID_HANDLE;
        };
        if sub_id <= 1 {
            return ERR_INVALID_STATE;
        }
        let mut subs = match h.sink.subs.write() {
            Ok(g) => g,
            Err(_) => return ERR_INTERNAL,
        };
        let before = subs.len();
        subs.retain(|(id, _, _)| *id != sub_id as u32);
        if subs.len() == before {
            ERR_INVALID_STATE
        } else {
            OK
        }
    })
}

#[no_mangle]
pub extern "C" fn qwen_asr_version() -> *const c_char {
    static V: &[u8] = b"5.0.0-alpha.1\0";
    V.as_ptr() as *const c_char
}

#[no_mangle]
pub extern "C" fn qwen_asr_abi_version() -> c_int {
    ABI_VERSION
}

#[no_mangle]
pub extern "C" fn qwen_asr_create(
    cfg_json: *const c_char,
    snapshot_cb: Option<SnapshotCb>,
    log_cb: Option<LogCb>,
    ud: *mut c_void,
    out: *mut *mut qwen_asr,
) -> c_int {
    with_guard(|| {
        if out.is_null() {
            return ERR_INVALID_HANDLE;
        }
        unsafe { *out = std::ptr::null_mut() };
        let Some(cb) = snapshot_cb else {
            return ERR_INVALID_CONFIG;
        };

        let cfg = if cfg_json.is_null() {
            serde_json::json!({})
        } else {
            let s = unsafe { CStr::from_ptr(cfg_json) }.to_str().unwrap_or("");
            match serde_json::from_str::<serde_json::Value>(s) {
                Ok(v) if v.is_object() => v,
                _ => return ERR_INVALID_CONFIG,
            }
        };

        // 密钥可以在 create 的全局 cfg 里给，也可以走环境变量——但绝不写进任务级 cfg。
        let mut cfg = cfg;
        if cfg.get("api_key").and_then(|k| k.as_str()).is_none() {
            if let Ok(k) = std::env::var("QWEN_ASR_API_KEY") {
                if !k.is_empty() {
                    if let Some(obj) = cfg.as_object_mut() {
                        obj.insert("api_key".to_string(), serde_json::json!(k));
                    }
                }
            }
        }
        let has_auth = cfg.get("api_key").is_some();

        // create 只校验结构；鉴权留给 start（头文件：配置错误不阻断 create）。
        let asr_cfg = match build_asr_cfg(&cfg, has_auth) {
            Ok(c) => c,
            Err(e) => return map_core_err(&e),
        };

        let (lease_ttl_ms, max_task_ms) = tune_from_cfg(&cfg);
        let watch = Arc::new(LeaseWatch::new(lease_ttl_ms));
        let sink = Arc::new(Sink {
            snap: Mutex::new(SnapState::default()),
            subs: std::sync::RwLock::new(vec![(1, cb, ud as usize)]),
            next_sub_id: AtomicU32::new(2),
            commit_tail: AtomicU64::new(
                cfg.get("snapshot_commit_tail")
                    .and_then(|v| v.as_u64())
                    .filter(|v| (1..=4).contains(v))
                    .unwrap_or(4),
            ),
            dirty: AtomicBool::new(false),
            level_frame: AtomicBool::new(true),
            level_value: AtomicU32::new(0),
            pushing: AtomicBool::new(false),
            pending: AtomicBool::new(false),
            push_min_ms: AtomicU64::new(
                cfg.get("snapshot_push_min_ms")
                    .and_then(|v| v.as_u64())
                    .filter(|v| (5..=200).contains(v))
                    .unwrap_or(20),
            ),
            heartbeat_ms: AtomicU64::new(
                cfg.get("snapshot_heartbeat_ms")
                    .and_then(|v| v.as_u64())
                    .filter(|v| (100..=5000).contains(v))
                    .unwrap_or(500),
            ),
            last_push: Mutex::new(Instant::now() - Duration::from_secs(1)),
        });
        let done = Arc::new(AtomicU64::new(0));
        let failed = Arc::new(AtomicU64::new(0));
        let handler = Arc::new(Handler4 {
            sink: sink.clone(),
            watch: watch.clone(),
            log_cb,
            ud: ud as usize,
            done: done.clone(),
            failed: failed.clone(),
        });
        let shared = session::spawn(handler, 64, None);
        shared.store_config(asr_cfg.clone());

        let alive = Arc::new(AtomicBool::new(true));
        spawn_pusher(sink.clone(), alive.clone());

        let now = Instant::now();
        let inner = Arc::new(Mutex::new(Inner {
                state: State::Idle,
                task: String::new(),
                cfg,
                frame_ms: asr_cfg.audio_frame_ms as u32,
                lease_ttl_ms,
                max_task_ms,
                finish_deadline: None,
                last_lease: now,
                task_started: now,
                agg: Agg::new(asr_cfg.audio_frame_ms as u32).expect("已夹到白名单"),
                last_error: None,
                fed_bytes: 0,
                preroll_frames: 0,
                killed: false,
                shared,
            }));
        let watchdog = spawn_lease_watchdog(
            watch.clone(),
            inner.clone(),
            sink.clone(),
            failed.clone(),
        );
        let h = Box::new(qwen_asr {
            magic: MAGIC,
            inner,
            watch,
            watchdog: Mutex::new(Some(watchdog)),
            sink,
            alive,
            done,
            failed,
            log_cb,
            ud: ud as usize,
            seq_hint: AtomicU64::new(0),
        });
        unsafe { *out = Box::into_raw(h) };
        OK
    })
}

#[no_mangle]
pub extern "C" fn qwen_asr_destroy(h: *mut qwen_asr) {
    if h.is_null() {
        return;
    }
    let _ = with_guard(|| {
        if unsafe { handle(h) }.is_none() {
            return OK;
        }
        unsafe {
            let hh: &mut qwen_asr = &mut *h;
            hh.alive.store(false, Ordering::Release);
            hh.magic = 0;
            // 先停并 join 看门狗：它持有 `Inner` 的 Arc，必须在释放句柄前退出。
            hh.watch.stop.store(true, Ordering::Release);
            if let Ok(mut slot) = hh.watchdog.lock() {
                if let Some(handle) = slot.take() {
                    let _ = handle.join();
                }
            }
            // 优雅关闭会话线程；不等它退出（`destroy` 不应阻塞 UI）。
            let shared = hh.inner.lock().unwrap().shared.clone();
            let _ = post4(&shared, Command::Shutdown);
            drop(Box::from_raw(h));
        }
        OK
    });
}

/// 从全局 cfg 读取可调参数；非法值回落默认，不报错（与 `uplink_frame_ms` 同一口径）。
/// 1002 的字段级明细：ABI 只回 int，明细走 `log_cb`（level=2 视为 warn）。
fn log_detail(h: &qwen_asr, level: &str, code: c_int, field: &str, msg: &str) {
    let Some(cb) = h.log_cb else { return };
    let text = format!(
        "{{\"level\":\"{}\",\"code\":{},\"field\":\"{}\",\"msg\":\"{}\"}}",
        json_escape(level),
        code,
        json_escape(field),
        json_escape(msg)
    );
    (cb)(h.ud as *mut c_void, 2, text.as_ptr() as *const c_char, text.len());
}

fn tune_from_cfg(cfg: &serde_json::Value) -> (u64, u64) {
    let lease = cfg
        .get("lease_ttl_ms")
        .and_then(|x| x.as_u64())
        .filter(|ms| (500..=10_000).contains(ms))
        .unwrap_or(DEFAULT_LEASE_TTL_MS);
    let max = cfg
        .get("max_task_ms")
        .and_then(|x| x.as_u64())
        .filter(|ms| (MIN_MAX_TASK_MS..=MAX_MAX_TASK_MS).contains(ms))
        .unwrap_or(DEFAULT_MAX_TASK_MS);
    (lease, max)
}

/// 硬租约到期：把本地残尾取出来，连同 `finish-task` 一起投递；本地态先切 `Finishing`，
/// 后续 `feed_pcm` 立即返回 1003，采集层随之关麦。
fn perform_lease_hard(inner: &mut Inner, sink: &Sink, failed: &AtomicU64) {
    if !matches!(inner.state, State::Starting | State::Streaming) {
        return;
    }
    let tail = inner.agg.take_tail();
    inner.state = State::Finishing;
    inner.finish_deadline = Some(Instant::now() + Duration::from_millis(LEASE_CLOSE_GRACE_MS));
    inner.last_error = Some((ERR_LEASE_EXPIRED, "lease expired".to_string()));
    inner.killed = true;
    let shared = inner.shared.clone();
    if post4(&shared, Command::FinishTask { tail }) != OK {
        shared.handler.on_log(
            LogLevel::Warn,
            "硬租约：finish-task 投递失败，靠收尾宽限 Reset 兜底",
        );
    }
    sink.set_error(
        ERR_LEASE_EXPIRED,
        "lease expired",
        Some(State::Finishing),
    );
    failed.fetch_add(1, Ordering::Relaxed);
    shared
        .handler
        .on_log(LogLevel::Warn, "租约硬到期：停止接入音频，发送残尾并收尾");
}

/// 独立租约看门狗：250 ms 一跳，不依赖 `feed_pcm` / `dispatch` 是否被调用。
fn spawn_lease_watchdog(
    watch: Arc<LeaseWatch>,
    inner: Arc<Mutex<Inner>>,
    sink: Arc<Sink>,
    failed: Arc<AtomicU64>,
) -> JoinHandle<()> {
    std::thread::Builder::new()
        .name("lease-watchdog".to_string())
        .spawn(move || loop {
            if watch.stop.load(Ordering::Acquire) {
                break;
            }
            let now = epoch_ms();
            if watch.active.load(Ordering::Acquire) && !watch.hard.load(Ordering::Acquire) {
                let last = watch.last_ms.load(Ordering::Relaxed);
                let age = now.saturating_sub(last);
                let soft = watch.soft_ms.load(Ordering::Relaxed);
                let hard = watch.hard_ms.load(Ordering::Relaxed);
                if age >= soft {
                    if !watch.suspect.swap(true, Ordering::AcqRel) {
                        if let Ok(g) = inner.lock() {
                            g.shared.handler.on_log(
                                LogLevel::Warn,
                                &format!("租约软到期：已 {age} ms 未续租，进入观察窗"),
                            );
                        }
                    }
                    if age >= hard && !watch.hard.swap(true, Ordering::AcqRel) {
                        watch.active.store(false, Ordering::Release);
                        watch
                            .close_at_ms
                            .store(now + LEASE_CLOSE_GRACE_MS, Ordering::Relaxed);
                        watch.hard_count.fetch_add(1, Ordering::Relaxed);
                        if let Ok(mut g) = inner.lock() {
                            perform_lease_hard(&mut g, &sink, &failed);
                        }
                    }
                } else if watch.suspect.swap(false, Ordering::AcqRel) {
                    watch.late_count.fetch_add(1, Ordering::Relaxed);
                    if let Ok(g) = inner.lock() {
                        g.shared
                            .handler
                            .on_log(LogLevel::Warn, "租约在观察窗内恢复，任务继续");
                    }
                }
            }

            // 硬到期后的兜底：即使服务端不回 task-finished，也不让链路无限挂着。
            if watch.hard.load(Ordering::Acquire)
                && !watch.closed.load(Ordering::Acquire)
                && now >= watch.close_at_ms.load(Ordering::Relaxed)
            {
                if matches!(sink.current_state(), State::Idle | State::Failed) {
                    watch.closed.store(true, Ordering::Release);
                } else if let Ok(mut g) = inner.lock() {
                    if g.state == State::Finishing {
                        g.shared
                            .handler
                            .on_log(LogLevel::Warn, "硬租约收尾宽限到期：Reset 关链");
                        let _ = post4(&g.shared, Command::Reset);
                        g.state = State::Idle;
                        g.finish_deadline = None;
                        g.killed = true;
                        drop(g);
                        sink.finish(false);
                        watch.closed.store(true, Ordering::Release);
                    }
                }
            }

            std::thread::sleep(Duration::from_millis(250));
        })
        .expect("lease-watchdog 线程创建失败")
}

/// 租约 / 墙钟 / 收尾宽限的统一判定，入口在 `dispatch` 与 `feed_pcm`。
///
/// 三层职责不同，不能互相替代：
/// - 租约（3 s）：证明宿主事件循环还活着；宿主一死，数据面必须停。
/// - 墙钟（300 s）：证明“按键状态没有丢”——宿主还活着但收不到松键时，租约照样续。
/// - 收尾宽限（1.5 s）：`stop` 后给云端最后一次 `task-finished` 的机会。
fn check_watchdogs(h: &qwen_asr, inner: &mut Inner) -> Option<c_int> {
    // 快照已收尾时把本地态拉回来，避免宽限计时在新任务上误杀。
    let snap = h.sink.current_state();
    if inner.state == State::Finishing && matches!(snap, State::Idle | State::Failed) {
        inner.state = State::Idle;
        inner.finish_deadline = None;
    }
    // 快照已 failed（云端超时/鉴权失败等）时，本地态也要落地：
    // 否则宿主看到 failed 后调 stop，会对着已结束的会话再发 finish-task（1003 噪声）。
    if matches!(snap, State::Failed) && matches!(inner.state, State::Starting | State::Streaming) {
        inner.state = State::Idle;
        inner.finish_deadline = None;
    }

    let now = Instant::now();

    // 收尾期不看租约：松键后宿主停止续租是正常行为，不是故障。
    if inner.state == State::Finishing {
        if let Some(dl) = inner.finish_deadline {
            if now >= dl {
                let _ = post4(&inner.shared, Command::Reset);
                h.watch.on_stop();
                inner.agg.reset_for_task();
                inner.state = State::Idle;
                inner.finish_deadline = None;
                inner.killed = true;
                // 宽限到期仍没等到 task-finished：这是收尾超时（1009），
                // 不是墙钟命中；墙钟路径进来时 last_error 已是 1013，保持原值。
                if inner.last_error.is_none() {
                    inner.last_error = Some((ERR_C_TIMEOUT, "finish timeout".to_string()));
                    h.sink.set_error(ERR_C_TIMEOUT, "finish timeout", None);
                }
                let rc = inner
                    .last_error
                    .as_ref()
                    .map(|e| e.0)
                    .unwrap_or(ERR_C_TIMEOUT);
                h.sink.finish(false);
                h.failed.fetch_add(1, Ordering::Relaxed);
                return Some(rc);
            }
        }
        return None;
    }

    if !matches!(inner.state, State::Starting | State::Streaming) {
        return None;
    }

    // 墙钟：异常兜底。命中后不立即 Reset，先把残尾与 finish-task 发出去，
    // 交给收尾宽限——否则最后一句会被砍掉。
    let wall_due = now.duration_since(inner.task_started) >= Duration::from_millis(inner.max_task_ms);
    if wall_due {
        h.watch.on_stop();
        let tail = inner.agg.take_tail();
        let _ = post4(&inner.shared, Command::FinishTask { tail });
        inner.state = State::Finishing;
        inner.finish_deadline = Some(now + Duration::from_millis(FINISH_GRACE_MS));
        inner.last_error = Some((ERR_WALLCLOCK_EXCEEDED, "wallclock exceeded".to_string()));
        h.sink
            .set_error(ERR_WALLCLOCK_EXCEEDED, "wallclock exceeded", Some(State::Finishing));
        return None;
    }

    // 租约两阶段：软到期只观察，硬到期才收尾。
    // 观察窗内的续租由 `on_lease` 清除 suspect 并累计 late_count。
    let age_ms = now.duration_since(inner.last_lease).as_millis() as u64;
    let soft_ms = inner.lease_ttl_ms;
    let hard_ms = soft_ms.saturating_add(LEASE_HARD_GRACE_MS);
    if age_ms >= soft_ms {
        if !h.watch.suspect.swap(true, Ordering::AcqRel) {
            log_detail(h, "warn", ERR_LEASE_EXPIRED, "lease", "租约软到期，进入观察窗");
        }
        if age_ms >= hard_ms {
            if !h.watch.hard.swap(true, Ordering::AcqRel) {
                h.watch.active.store(false, Ordering::Release);
                h.watch.hard_count.fetch_add(1, Ordering::Relaxed);
                h.watch.close_at_ms.store(
                    epoch_ms() + LEASE_CLOSE_GRACE_MS,
                    Ordering::Relaxed,
                );
                perform_lease_hard(inner, &h.sink, &h.failed);
            }
            return Some(ERR_LEASE_EXPIRED);
        }
        return None;
    }
    if h.watch.suspect.swap(false, Ordering::AcqRel) {
        h.watch.late_count.fetch_add(1, Ordering::Relaxed);
        log_detail(h, "warn", OK, "lease", "租约在观察窗内恢复");
    }
    None
}

#[no_mangle]
pub extern "C" fn qwen_asr_dispatch(h: *mut qwen_asr, json: *const c_char, len: usize) -> c_int {
    with_guard(|| {
        let Some(h) = (unsafe { handle(h) }) else {
            return ERR_INVALID_HANDLE;
        };
        if json.is_null() || len == 0 {
            return ERR_INVALID_CONFIG;
        }
        let bytes = unsafe { std::slice::from_raw_parts(json as *const u8, len) };
        let Ok(v) = serde_json::from_slice::<serde_json::Value>(bytes) else {
            return ERR_INVALID_CONFIG;
        };
        let Some(cmd) = v.get("cmd").and_then(|c| c.as_str()) else {
            return ERR_INVALID_CONFIG;
        };

        let mut inner = match h.inner.lock() {
            Ok(g) => g,
            Err(_) => return ERR_INTERNAL,
        };
        if let Some(code) = check_watchdogs(h, &mut inner) {
            return code;
        }
        let now = Instant::now();

        match cmd {
            "prewarm" => {
                // 只握手、保持 Connected+Idle，不发 run-task。用于双句柄热备：
                // 第二句柄在空闲时先把 TLS/WS 建好，按下时只付 run-task 的钱。
                // 已 Connected 时核心的 begin_connect 是幂等空操作。
                if inner.state != State::Idle {
                    return ERR_INVALID_STATE;
                }
                let rc = post4(&inner.shared, Command::Prewarm);
                if rc != OK {
                    return rc;
                }
                OK
            }
            "start" => {
                // 4.1：只接受 16 kHz 输入。别的速率不能“按 16k 静默解释”，
                // 否则识别结果全错且没有任何错误码。
                if inner
                    .cfg
                    .get("input_rate")
                    .and_then(|v| v.as_u64())
                    .map(|v| v != 16_000)
                    .unwrap_or(false)
                {
                    drop(inner);
                    log_detail(h, "warn", ERR_INVALID_CONFIG, "input_rate", "只支持 16000");
                    return ERR_INVALID_CONFIG;
                }
                // 本地 state 由命令驱动，快照 state 由事件驱动，两者之间有时差
                // （finish-task 发出去后要等服务端回 task-finished）。以快照为准：
                // 快照已回 idle/failed 时允许重新 start，否则会卡在 finishing 再也起不来。
                let snap_state = {
                    let g = h.sink.snap.lock().unwrap();
                    g.state
                };
                let effective = if matches!(snap_state, State::Idle | State::Failed) {
                    State::Idle
                } else {
                    inner.state
                };
                if effective != State::Idle {
                    return ERR_INVALID_STATE;
                }
                inner.state = State::Idle;
                // 任务级覆盖：`task.cfg` 与顶层 `cfg` 依次并入全局配置。
                // 安全边界：任务级配置不许覆盖鉴权三件套，否则第三方 UI 能把流量
                // 指向任意端点、替换密钥。命中即 1002，并通过 log_cb 带上字段名。
                let mut merged = inner.cfg.clone();
                let obj = merged.as_object_mut().expect("create 已保证是对象");
                let mut blocked: Option<String> = None;
                if let Some(t) = v.get("task").and_then(|t| t.as_object()) {
                    if let Some(c) = t.get("cfg").and_then(|c| c.as_object()) {
                        for (k, val) in c {
                            if AUTH_KEYS.contains(&k.as_str()) {
                                blocked = Some(k.clone());
                                break;
                            }
                            obj.insert(k.clone(), val.clone());
                        }
                    }
                }
                if blocked.is_none() {
                    if let Some(c) = v.get("cfg").and_then(|c| c.as_object()) {
                        for (k, val) in c {
                            if AUTH_KEYS.contains(&k.as_str()) {
                                blocked = Some(k.clone());
                                break;
                            }
                            obj.insert(k.clone(), val.clone());
                        }
                    }
                }
                if let Some(k) = blocked {
                    log_detail(h, "warn", 1002, &k, "auth keys are global-only");
                    return ERR_INVALID_CONFIG;
                }
                let cfg = match build_asr_cfg(&merged, true) {
                    Ok(c) => c,
                    Err(e) => return map_core_err(&e),
                };
                if cfg.api_key.is_empty() {
                    h.sink.set_error(ERR_AUTH_FAILED, "api_key 为空", None);
                    return ERR_AUTH_FAILED;
                }
                let task = v
                    .get("task")
                    .and_then(|t| t.get("name"))
                    .and_then(|n| n.as_str())
                    .unwrap_or("default")
                    .to_string();
                let session_id = v
                    .get("session_id")
                    .and_then(|x| x.as_u64())
                    .unwrap_or(0);
                let lease_ms = match v.get("lease_ms").and_then(|x| x.as_u64()) {
                    Some(ms) if (500..=10_000).contains(&ms) => ms,
                    Some(_) => return ERR_INVALID_CONFIG,
                    None => inner.lease_ttl_ms,
                };

                inner.shared.store_config(cfg.clone());
                rebuild_agg(&mut inner, &cfg);
                inner.cfg = merged;
                inner.lease_ttl_ms = lease_ms;
                h.watch.set_soft(lease_ms);
                // 任务级 `cfg` 也允许调小/调大墙钟，范围校验同全局。
                inner.max_task_ms = tune_from_cfg(&inner.cfg).1;
                inner.task = task.clone();
                inner.last_lease = now;
                inner.task_started = now;
                inner.last_error = None;
                inner.killed = false;
                inner.finish_deadline = None;
                inner.fed_bytes = 0;
                inner.preroll_frames = 0;

                let rc = post4(&inner.shared, Command::StartTask);
                if rc != OK {
                    return rc;
                }
                inner.state = State::Starting;
                h.watch.on_start();
                h.sink.begin_task(&task, session_id);
                OK
            }
            "stop" => {
                // 幂等：idle/failed 下无操作（头文件如此约定）。
                if !matches!(inner.state, State::Starting | State::Streaming | State::Finishing) {
                    return OK;
                }
                // §13.2 已实测直发：残尾不再攒齐，按实际字节投递一次。
                let tail = inner.agg.take_tail();
                let rc = post4(&inner.shared, Command::FinishTask { tail });
                if rc != OK {
                    return rc;
                }
                inner.state = State::Finishing;
                inner.finish_deadline = Some(Instant::now() + Duration::from_millis(FINISH_GRACE_MS));
                h.watch.on_stop();
                h.sink.set_state(State::Finishing);
                OK
            }
            "cancel" => {
                // `reason:"capture_lost"` 是采集层设备掉线时的专用收尾，错误码记 1014。
                let capture_lost = v.get("reason").and_then(|r| r.as_str()) == Some("capture_lost");
                // cancel 要能中断任何阶段：Reset 关链清缓冲，代价是下次 start 重连。
                let _ = post4(&inner.shared, Command::Reset);
                inner.agg.reset_for_task();
                inner.state = State::Idle;
                inner.last_error = None;
                inner.killed = false;
                // 采集层掉线时保留 1014 作为 `last_error`，其余 cancel 仍清错误。
                h.sink.cancel(!capture_lost);
                if capture_lost {
                    inner.last_error = Some((ERR_CAPTURE_LOST, "capture lost".to_string()));
                    h.sink.set_error(ERR_CAPTURE_LOST, "capture lost", None);
                    h.failed.fetch_add(1, Ordering::Relaxed);
                }
                OK
            }
            "sync" => {
                // 丢帧重同步：立刻推一帧，不等 20 ms 合并窗口（§5.4）。
                drop(inner);
                h.sink.push(true);
                OK
            }
            "lease" => {
                if matches!(inner.state, State::Starting | State::Streaming | State::Finishing) {
                    inner.last_lease = now;
                    h.watch.on_lease();
                }
                OK
            }
            "config" => {
                if inner.state != State::Idle {
                    return ERR_INVALID_STATE;
                }
                let Some(cfg) = v.get("cfg").and_then(|c| c.as_object()) else {
                    return ERR_INVALID_CONFIG;
                };
                let mut merged = inner.cfg.clone();
                if let Some(obj) = merged.as_object_mut() {
                    for (k, val) in cfg {
                        obj.insert(k.clone(), val.clone());
                    }
                }
                let asr_cfg = match build_asr_cfg(&merged, true) {
                    Ok(c) => c,
                    Err(e) => return map_core_err(&e),
                };
                inner.shared.store_config(asr_cfg.clone());
                rebuild_agg(&mut inner, &asr_cfg);
                inner.cfg = merged;
                let (lease_ttl_ms, max_task_ms) = tune_from_cfg(&inner.cfg);
                if let Some(v) = inner.cfg.get("snapshot_push_min_ms").and_then(|x| x.as_u64()) {
                    if (5..=200).contains(&v) {
                        h.sink.push_min_ms.store(v, Ordering::Relaxed);
                    }
                }
                if let Some(v) = inner.cfg.get("snapshot_heartbeat_ms").and_then(|x| x.as_u64()) {
                    if (100..=5000).contains(&v) {
                        h.sink.heartbeat_ms.store(v, Ordering::Relaxed);
                    }
                }
                if let Some(v) = inner.cfg.get("snapshot_commit_tail").and_then(|x| x.as_u64()) {
                    if (1..=4).contains(&v) {
                        h.sink.commit_tail.store(v, Ordering::Relaxed);
                    }
                }
                inner.lease_ttl_ms = lease_ttl_ms;
                h.watch.set_soft(lease_ttl_ms);
                inner.max_task_ms = max_task_ms;
                OK
            }
            _ => ERR_INVALID_CONFIG,
        }
    })
}

#[no_mangle]
pub extern "C" fn qwen_asr_level(h: *mut qwen_asr) -> c_int {
    with_guard(|| {
        let Some(h) = (unsafe { handle(h) }) else {
            return 0;
        };
        h.sink.level_value.load(Ordering::Acquire) as c_int
    })
}

#[no_mangle]
pub extern "C" fn qwen_asr_feed_pcm(h: *mut qwen_asr, pcm: *const c_void, bytes: usize) -> c_int {
    with_guard(|| {
        let Some(h) = (unsafe { handle(h) }) else {
            return ERR_INVALID_HANDLE;
        };
        if pcm.is_null() || bytes == 0 || bytes % 2 != 0 || bytes > MAX_FEED_BYTES {
            return ERR_INVALID_CONFIG;
        }
        let mut inner = match h.inner.lock() {
            Ok(g) => g,
            Err(_) => return ERR_INTERNAL,
        };
        if let Some(code) = check_watchdogs(h, &mut inner) {
            return code;
        }
        if !matches!(inner.state, State::Starting | State::Streaming) {
            return ERR_INVALID_STATE;
        }

        let slice = unsafe { std::slice::from_raw_parts(pcm as *const u8, bytes) };
        // ABI4 的喂帧入口原样接收 16 kHz/mono/S16，没有走旧版 abi.rs 的
        // 重采样链，因此这里的 RMS 必须自己算。每个 feed 块更新一次电平即可；
        // set_level 不单独推帧，只让下一次文本/心跳帧带上最新值。
        h.sink.set_level(Sink::level_bars(pcm_rms_permille(slice)));
        let frame_bytes = inner.agg.frame_bytes();
        let snap = inner.agg.snapshot();
        let mut out: Vec<u8> = Vec::with_capacity(bytes + frame_bytes);
        let frames = inner.agg.push(slice, &mut out);

        // 一次调用的所有整帧走同一条批命令：队列满时整批拒绝，绝不部分入队。
        // 拒绝后回滚聚合器，宿主按契约重试同一段音频时不会重复切帧。
        let batch: Vec<Vec<u8>> = out.chunks(frame_bytes).map(|c| c.to_vec()).collect();
        let rc = if batch.is_empty() {
            OK
        } else {
            let n = batch.len();
            // 先记账再投递：会话侧可能在一投进去就取走并减账，后加会永久多计。
            inner.shared.add_cmd_pending(n);
            let rc = post4(&inner.shared, Command::FeedFrames(batch));
            if rc != OK {
                inner.shared.sub_cmd_pending(n);
            }
            rc
        };
        if rc != OK {
            inner.agg.restore(snap);
            return rc;
        }
        inner.fed_bytes += bytes as u64;
        // TaskStarted 之前切出的帧是 pre-roll；只用于 stats，不参与任何判定。
        // 本地 `inner.state` 只由命令驱动，TaskStarted 不会改它（一直是 Starting），
        // 所以这里看快照态，否则整场录音都会被算成 preroll。
        if h.sink.current_state() == State::Starting {
            inner.preroll_frames += frames as u64;
        }
        OK
    })
}

#[no_mangle]
pub extern "C" fn qwen_asr_stats(h: *mut qwen_asr, buf: *mut c_char, len: *mut usize) -> c_int {
    with_guard(|| {
        let Some(h) = (unsafe { handle(h) }) else {
            return ERR_INVALID_HANDLE;
        };
        if len.is_null() {
            return ERR_INVALID_HANDLE;
        }
        let (fed_bytes, frame_ms, agg_bytes, preroll, err, st) = {
            let inner = match h.inner.lock() {
                Ok(g) => g,
                Err(_) => return ERR_INTERNAL,
            };
            let st = inner.shared.stats_snapshot();
            (
                inner.fed_bytes,
                inner.frame_ms as u64,
                inner.agg.queued() as u64,
                inner.preroll_frames,
                inner.last_error.clone(),
                st,
            )
        };
        let done = h.done.load(Ordering::Relaxed);
        let failed = h.failed.load(Ordering::Relaxed);
        let frame_bytes = frame_ms * 32;
        let fed_frames = fed_bytes / frame_bytes.max(1);
        // `in_ring_frames`：还没凑成整帧的 agg 字节 + 已进会话队列的整帧。
        let in_ring_frames = agg_bytes / frame_bytes.max(1) + st.queue_depth;
        // `lag_ms` 仍是估算（队列深度 × 帧长），没有逐帧时间戳。
        let lag_ms = st.queue_depth * frame_ms;
        let err_code = err.as_ref().map(|(c, _)| *c).unwrap_or(0);
        let err_msg = err.as_ref().map(|(_, m)| m.clone()).unwrap_or_default();
        let text = format!(
            "{{\"lag_ms\":{lag_ms},\"sent_frames\":{},\"fed_frames\":{fed_frames},\
\"dropped_frames\":{},\"in_ring_frames\":{in_ring_frames},\"rtt_ms\":{},\
\"preroll_frames\":{preroll},\"queue_dropped\":{},\"tasks_done\":{done},\
\"tasks_failed\":{failed},\"lease_suspect\":{},\"lease_late_count\":{},\"lease_hard_count\":{},\"prewarm_ready\":{},\"last_error\":\"{}\",\"last_error_code\":{err_code}}}",
            st.frames_sent,
            st.rtt_ms,
            st.queue_dropped + st.queue_rejected,
            st.queue_dropped,
            h.watch.suspect.load(Ordering::Relaxed) as u8,
            h.watch.late_count.load(Ordering::Relaxed),
            h.watch.hard_count.load(Ordering::Relaxed),
            st.prewarm_ready as u8,
            json_escape(&err_msg)
        );
        let need = text.len() + 1;
        let cap = unsafe { *len };
        unsafe { *len = need };
        if buf.is_null() || cap < need {
            return OK;
        }
        let bytes = text.as_bytes();
        unsafe {
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), buf as *mut u8, bytes.len());
            *buf.add(bytes.len()) = 0;
        }
        OK
    })
}

#[cfg(test)]
mod watchdog_tests {
    use super::*;

    fn cfg(v: serde_json::Value) -> serde_json::Value {
        v
    }

    extern "C" fn noop(_ud: *mut c_void, _s: *const c_char, _n: usize) {}

    fn sink_for_test(commit_tail: u64) -> Sink {
        Sink {
            snap: Mutex::new(SnapState::default()),
            subs: std::sync::RwLock::new(vec![(1, noop, 0)]),
            next_sub_id: AtomicU32::new(2),
            commit_tail: AtomicU64::new(commit_tail),
            dirty: AtomicBool::new(false),
            level_frame: AtomicBool::new(false),
            level_value: AtomicU32::new(0),
            pushing: AtomicBool::new(false),
            pending: AtomicBool::new(false),
            push_min_ms: AtomicU64::new(20),
            heartbeat_ms: AtomicU64::new(500),
            last_push: Mutex::new(Instant::now()),
        }
    }

    #[test]
    fn pcm_rms_reads_16k_s16() {
        assert_eq!(pcm_rms_permille(&[]), 0);
        let silence = vec![0u8; 320];
        assert_eq!(pcm_rms_permille(&silence), 0);
        let mut speech = Vec::new();
        for _ in 0..160 {
            speech.extend_from_slice(&1000i16.to_le_bytes());
        }
        assert_eq!(pcm_rms_permille(&speech), 31);
        assert_eq!(Sink::level_bars(pcm_rms_permille(&speech)), 9);
    }

    #[test]
    fn level_maps_speech_rms_to_ten_bars() {
        // 0 是静音；1‰ 已经在 -60 dBFS 以下，不应该点亮。
        assert_eq!(Sink::level_bars(0), 0);
        assert_eq!(Sink::level_bars(1), 0);
        // 安静语音约 3‰，正常说话 10–30‰，大声 100–300‰。
        assert_eq!(Sink::level_bars(3), 3);
        assert_eq!(Sink::level_bars(10), 6);
        assert_eq!(Sink::level_bars(30), 9);
        assert_eq!(Sink::level_bars(100), 10);
        assert_eq!(Sink::level_bars(300), 10);
        assert_eq!(Sink::level_bars(1000), 10);
    }

    #[test]
    fn set_level_rides_next_frame_without_extra_push() {
        let s = sink_for_test(1);
        s.set_level(5);
        assert!(s.level_frame.swap(false, Ordering::AcqRel), "电平变化要在下一帧被带上");
        assert!(!s.dirty.load(Ordering::Relaxed), "电平变化自己不推帧");
        assert_eq!(s.level_value.load(Ordering::Acquire), 5, "无锁读数要立即可见");
        s.set_level(99);
        assert_eq!(s.level_value.load(Ordering::Acquire), 10, "显示格数钳在 10");
    }

    #[test]
    fn snapshot_carries_host_session_id() {
        let s = sink_for_test(4);
        s.begin_task("t", 42);
        let json = {
            let g = s.snap.lock().unwrap();
            build_snapshot(&g, false)
        };
        assert!(
            json.contains("\"session_id\":42"),
            "快照必须回传宿主会话号，UI 才能丢弃迟到旧帧: {json}"
        );
    }

    #[test]
    fn commit_tail_is_configurable_and_capped() {
        let s = sink_for_test(1);
        s.begin_task("t", 1);
        for i in 1..=4 {
            s.on_final(i, format!("句{i}"));
        }
        assert_eq!(s.snap.lock().unwrap().tail.len(), 1, "commit_tail=1 只保最后一句");

        let s = sink_for_test(4);
        s.begin_task("t", 1);
        for i in 1..=6 {
            s.on_final(i, format!("句{i}"));
        }
        assert_eq!(s.snap.lock().unwrap().tail.len(), 4, "commit_tail=4 保最后四句");
    }

    #[test]
    fn tune_uses_defaults_when_absent() {
        let (lease, max) = tune_from_cfg(&cfg(serde_json::json!({})));
        assert_eq!(lease, 3000);
        assert_eq!(max, 300_000);
    }

    #[test]
    fn tune_accepts_range_and_falls_back_on_outliers() {
        let (lease, max) = tune_from_cfg(&cfg(serde_json::json!({
            "lease_ttl_ms": 5000, "max_task_ms": 600_000
        })));
        assert_eq!((lease, max), (5000, 600_000));

        // 越界一律回落默认：60 s 以下、600 s 以上、非数字。
        for bad in [serde_json::json!(10), serde_json::json!(900_000), serde_json::json!("60s")] {
            let (_, max) = tune_from_cfg(&cfg(serde_json::json!({"max_task_ms": bad})));
            assert_eq!(max, 300_000);
        }
    }
}
