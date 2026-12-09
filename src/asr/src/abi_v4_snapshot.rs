use std::ffi::{c_char, c_int, c_void};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::Mutex;
use std::time::Instant;

use super::{SnapshotCb, COMPOSING_BUDGET, SNAPSHOT_BUDGET};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum State {
    Idle,
    Starting,
    Streaming,
    Finishing,
    Failed,
}

impl State {
    pub(crate) fn as_str(self) -> &'static str {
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
pub(crate) struct SnapState {
    pub(crate) state: State,
    pub(crate) state_seq: u64,
    pub(crate) seq: u64,
    pub(crate) task: String,
    /// 宿主（voice-ui）为本次任务分配的单调会话号；0 表示 prewarm 等无任务帧。
    /// 快照回传后由宿主按槽位比对，迟到旧帧不会污染新会话。
    pub(crate) session_id: u64,
    pub(crate) committed_total: u64,
    /// 最近 ≤4 句，按时间正序。
    pub(crate) tail: Vec<(u64, String)>,
    pub(crate) composing: Option<(u64, String)>,
    pub(crate) last_error: Option<(c_int, String, u64)>,
    pub(crate) ended_seq: u64,
    pub(crate) level: u32,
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

pub(crate) struct Sink {
    pub(crate) snap: Mutex<SnapState>,
    /// 订阅者表：id 从 1 开始，create 的回调固定占 1 号；最多 4 个。
    pub(crate) subs: std::sync::RwLock<Vec<(u32, SnapshotCb, usize)>>,
    pub(crate) next_sub_id: AtomicU32,
    /// 已提交句尾保留条数，来自 `snapshot_commit_tail`（1–4，默认 4）。
    pub(crate) commit_tail: AtomicU64,
    pub(crate) dirty: AtomicBool,
    /// 下一次要推的帧是否带 `level`；电平变化只搭车，不单独推帧。
    pub(crate) level_frame: AtomicBool,
    /// 给 UI 60 Hz 轮询的无锁最新值（0–10 格）。
    pub(crate) level_value: AtomicU32,
    /// 回调串行化：同一时刻只允许一个线程进宿主回调。
    pub(crate) pushing: AtomicBool,
    /// 串行化期间又有新变化，当前这次推送结束后补一帧。
    pub(crate) pending: AtomicBool,
    /// 快照合并窗口与心跳周期，来自 `snapshot_push_min_ms` / `snapshot_heartbeat_ms`。
    pub(crate) push_min_ms: AtomicU64,
    pub(crate) heartbeat_ms: AtomicU64,
    pub(crate) last_push: Mutex<Instant>,
}

// 裸 `ud` 是宿主的东西；Sink 跨线程只读透传，生命周期由宿主保证。
unsafe impl Send for Sink {}
unsafe impl Sync for Sink {}

impl Sink {
    pub(crate) fn current_state(&self) -> State {
        self.snap.lock().unwrap().state
    }

    pub(crate) fn mark_dirty(&self) {
        self.dirty.store(true, Ordering::Release);
    }

    pub(crate) fn set_state(&self, s: State) {
        let mut g = self.snap.lock().unwrap();
        if g.state != s {
            g.state = s;
            g.state_seq += 1;
            drop(g);
            self.level_frame.store(true, Ordering::Release);
            self.mark_dirty();
        }
    }

    pub(crate) fn set_level(&self, level: u32) {
        let level = level.min(10);
        let mut g = self.snap.lock().unwrap();
        g.level = level;
        drop(g);
        // 不单独推帧，但让下一次已经要推的帧带上最新 level。
        // UI 另有 `qwen_asr_level` 无锁读数，不依赖这条快照路径。
        self.level_frame.store(true, Ordering::Release);
        self.level_value.store(level, Ordering::Release);
    }

    pub(crate) fn begin_task(&self, task: &str, session_id: u64) {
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

    pub(crate) fn set_error(&self, code: c_int, msg: &str, state: Option<State>) {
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

    pub(crate) fn finish(&self, ok: bool) {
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

    pub(crate) fn cancel(&self, clear_error: bool) {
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

    pub(crate) fn on_intermediate(&self, sid: u64, text: String) {
        let mut g = self.snap.lock().unwrap();
        if g.state == State::Idle || g.state == State::Failed {
            return;
        }
        g.composing = Some((sid, text));
        drop(g);
        self.mark_dirty();
    }

    pub(crate) fn on_final(&self, sid: u64, text: String) {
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
    pub(crate) fn level_bars(level_permille: u32) -> u32 {
        if level_permille <= 2 {
            return 0;
        }
        let db = 20.0 * (level_permille as f64 / 1000.0).log10();
        (((db + 60.0) / 3.4).round() as i32).clamp(0, 10) as u32
    }

    /// 组装并推送一帧。`with_level` 为 true 时带 `level`（状态帧 / 文本帧 / 心跳帧）。
    pub(crate) fn push(&self, heartbeat: bool) {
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

pub(crate) fn json_escape(s: &str) -> String {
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
pub(crate) fn build_snapshot(g: &SnapState, with_level: bool) -> String {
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

