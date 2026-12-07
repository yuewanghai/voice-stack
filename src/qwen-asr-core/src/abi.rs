//! C ABI 包装层（§7）：句柄管理、回调桥接、panic 隔离、内存契约。
//!
//! - 对外只暴露 C ABI，Rust 类型不穿透 FFI 边界；
//! - 所有导出入口包裹 `catch_unwind`，panic 转为错误码，不穿透到 C/C++ 栈（§5.5）；
//! - 传入字符串在调用期拷贝；事件输出字符串仅回调期间有效（§7.4）。

use crate::channel::Command;
use crate::config::{normalize_context, AsrConfig};
use crate::error::{
    CoreError, C_CHANNEL_CLOSED, C_INTERNAL, C_INVALID_STATE, C_OK, C_QUEUE_FULL,
};
use crate::event::AsrEvent;
use crate::session::{EventHandler, LogLevel, SessionShared};
use crate::state::{ConnState, TaskState};
use std::collections::HashMap;
use std::ffi::{c_char, c_void, CStr, CString};
use std::panic::catch_unwind;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex};
use tokio::sync::mpsc::error::TrySendError;

/// 与头文件 `QWEN_ASR_ABI_VERSION` 对齐。
pub(crate) const ABI_VERSION: i32 = 3;
/// 静态 NUL 结尾版本串，避免 `&str::as_ptr()` 无结尾符导致 C 侧越界读。
/// 直接取 Cargo 包版本，避免手工同步版本号时的遗漏（此前曾出现 `Cargo.toml` 与静态串不一致）。
static LIB_VERSION_C: &[u8] = concat!(env!("CARGO_PKG_VERSION"), "\0").as_bytes();

/// 有效句柄注册表：键为句柄指针地址，值为会话 Arc 本体。
/// 查表与取 Arc 在同一把锁内完成，消除“先查表、后 `from_raw`”的 TOCTOU 窗口（§7.1）。
static REGISTRY: std::sync::LazyLock<Mutex<HashMap<usize, Arc<SessionShared>>>> =
    std::sync::LazyLock::new(|| Mutex::new(HashMap::new()));

/// 输入管线：任意采样率/声道 → 16 kHz 单声道 → 按 `audio_frame_ms` 聚合后入队。
/// 与句柄同生命周期，按句柄地址索引；调用方线程持有，库内不做跨线程迁移。
struct InputPipeline {
    rate: u32,
    channels: u8,
    resampler: Option<crate::input::Resampler>,
    acc: Vec<u8>,
    frame_bytes: usize,
    mono: Vec<f32>,
    out: Vec<i16>,
    finished: bool,
    // 3.0.3：统计与事件时间轴
    input_samples_total: u64,
    output_samples_total: u64,
    frames_aggregated: u64,
    blocks_emitted: u64,
    resample_us_total: u64,
    resample_us_max: u64,
    out_samples_task: u64,
    emitted_samples_task: u64,
    rms_acc: u64,
    rms_n: u64,
}

impl InputPipeline {
    fn new() -> Self {
        Self {
            rate: 0,
            channels: 0,
            resampler: None,
            acc: Vec::new(),
            frame_bytes: 4096,
            mono: Vec::new(),
            out: Vec::new(),
            finished: false,
            input_samples_total: 0,
            output_samples_total: 0,
            frames_aggregated: 0,
            blocks_emitted: 0,
            resample_us_total: 0,
            resample_us_max: 0,
            out_samples_task: 0,
            emitted_samples_task: 0,
            rms_acc: 0,
            rms_n: 0,
        }
    }
}

static INPUTS: std::sync::LazyLock<Mutex<HashMap<usize, Arc<Mutex<InputPipeline>>>>> =
    std::sync::LazyLock::new(|| Mutex::new(HashMap::new()));

/// 不透明句柄占位（C 侧 `typedef struct QwenAsrSession QwenAsrSession;`）。
/// 指针由 `Arc::into_raw` 产出，Rust 侧不访问其字段。
pub struct QwenAsrSession;

#[repr(C)]
pub(crate) struct QwenAsrEventC {
    event_type: i32,
    sentence_id: u64,
    text: *const c_char,
    begin_ms: i64,
    end_ms: i64,
    error_code: *const c_char,
    error_msg: *const c_char,
    sample_begin: u64,
    sample_end: u64,
    level_permille: u32,
    reserved1: u32,
}

type EventCb = extern "C" fn(*mut c_void, *const QwenAsrEventC);
type LogCb = extern "C" fn(*mut c_void, i32, *const c_char);

/// `qwen_asr_session_get_stats` 的输出结构（与头文件 `QwenAsrStats` 逐字段对齐）。
/// `struct_size` 为版本化前缀长度：调用方先填自身结构的字节数，库按较小者写入并回填自身尺寸。
#[repr(C)]
pub(crate) struct QwenAsrStatsC {
    pub(crate) struct_size: u32,
    pub(crate) reserved0: u32,
    pub(crate) frames_submitted: u64,
    pub(crate) frames_buffered: u64,
    pub(crate) frames_sent: u64,
    pub(crate) queue_dropped: u64,
    pub(crate) queue_rejected: u64,
    pub(crate) channel_full: u64,
    pub(crate) queue_depth: u64,
    pub(crate) last_task_audio_ms: i64,
    pub(crate) input_samples_native: u64,
    pub(crate) output_samples_16k: u64,
    pub(crate) blocks_emitted: u64,
    pub(crate) frames_aggregated: u64,
    pub(crate) resample_us_total: u64,
    pub(crate) resample_us_max: u64,
    pub(crate) input_format_changes: u64,
    pub(crate) intermediates_coalesced: u64,
    /// 3.0.5：迟到 Pong 计数（>5 s 才应答），占用原 reserved[0]，字节数不变。
    pub(crate) pong_late_count: u64,
    /// 3.0.6：待发帧数峰值（本任务内），占用原 reserved[0]，字节数不变。
    pub(crate) lag_frames: u64,
}

/// 本库 `QwenAsrStats` 的完整字节数（2.0.0 为 88）。
pub(crate) const STATS_SIZE: usize = std::mem::size_of::<QwenAsrStatsC>();

/// `qwen_asr_session_get_input_info` 的输出结构（32 B，与头文件逐字段对齐）。
#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct QwenAsrInputInfoC {
    pub struct_size: u32,
    pub input_rate: u32,
    pub input_channels: u32,
    pub out_rate: u32,
    pub frame_ms: u32,
    pub block_samples: u32,
    pub resample_latency_samples: u32,
    pub reserved0: u32,
}

pub(crate) const INFO_SIZE: usize = std::mem::size_of::<QwenAsrInputInfoC>();

impl QwenAsrStatsC {
    /// 测试与内部使用：按指定前缀长度构造零值结构。
    #[cfg(test)]
    pub(crate) fn zeroed(struct_size: u32) -> Self {
        Self {
            struct_size,
            reserved0: 0,
            frames_submitted: 0,
            frames_buffered: 0,
            frames_sent: 0,
            queue_dropped: 0,
            queue_rejected: 0,
            channel_full: 0,
            queue_depth: 0,
            last_task_audio_ms: -1,
            input_samples_native: 0,
            output_samples_16k: 0,
            blocks_emitted: 0,
            frames_aggregated: 0,
            resample_us_total: 0,
            resample_us_max: 0,
            input_format_changes: 0,
            intermediates_coalesced: 0,
            pong_late_count: 0,
            lag_frames: 0,
        }
    }
}

/// 宿主提供的不透明 user_data。C 侧自行保证回调线程安全；库内仅按指针透传。
#[derive(Clone, Copy)]
struct UserData(*mut c_void);
unsafe impl Send for UserData {}
unsafe impl Sync for UserData {}

/// 回调桥接：把 Rust 归一化事件 / 日志转发到宿主 C 函数指针。
struct AbiHandler {
    event_cb: std::sync::Mutex<Option<EventCb>>,
    event_ud: std::sync::Mutex<UserData>,
    log_cb: std::sync::Mutex<Option<LogCb>>,
    log_ud: std::sync::Mutex<UserData>,
}

impl AbiHandler {
    fn new() -> Self {
        Self {
            event_cb: std::sync::Mutex::new(None),
            event_ud: std::sync::Mutex::new(UserData(std::ptr::null_mut())),
            log_cb: std::sync::Mutex::new(None),
            log_ud: std::sync::Mutex::new(UserData(std::ptr::null_mut())),
        }
    }
}

impl EventHandler for AbiHandler {
    fn on_event(&self, evt: &AsrEvent) {
        let (cb, ud) = {
            let cb = *self.event_cb.lock().unwrap();
            let ud = *self.event_ud.lock().unwrap();
            (cb, ud)
        };
        if let Some(cb) = cb {
            // 事件字符串在本次回调期间由 `EventStrings` 持有（NUL 结尾）；
            // C 结构体只借指针，回调返回后不得再解引用（§7.4）。
            let strings = EventStrings::from_event(evt);
            let c_evt = fill_event(evt, &strings);
            cb(ud.0, &c_evt);
        }
    }

    fn on_log(&self, level: LogLevel, msg: &str) {
        let (cb, ud) = {
            let cb = *self.log_cb.lock().unwrap();
            let ud = *self.log_ud.lock().unwrap();
            (cb, ud)
        };
        if let Some(cb) = cb {
            let c_msg = std::ffi::CString::new(msg).unwrap_or_default();
            cb(ud.0, level as i32, c_msg.as_ptr());
        }
    }

    fn as_any(&self) -> &dyn std::any::Any {
        self
    }
}

fn event_code(e: &AsrEvent) -> i32 {
    match e {
        AsrEvent::TaskStarted => 0,
        AsrEvent::TaskFinished { .. } => 1,
        AsrEvent::TaskFailed { .. } => 2,
        AsrEvent::ConnectionLost => 3,
        AsrEvent::Reconnected => 4,
        AsrEvent::SentenceBegin { .. } => 5,
        AsrEvent::Intermediate { .. } => 6,
        AsrEvent::SentenceFinal { .. } => 7,
        AsrEvent::AudioBlock { .. } => 8,
        AsrEvent::Rms { .. } => 9,
    }
}

/// 单次回调期间持有的事件字符串（NUL 结尾）。
///
/// Rust `String` 不保证末尾 NUL，直接把 `as_ptr()` 交给按 `const char*`
/// 约定读取的 C 宿主会越界读；这里在回调栈上持有 `CString` 所有者，
/// 指针仅在本次回调期间有效。
struct EventStrings {
    text: Option<CString>,
    code: Option<CString>,
    msg: Option<CString>,
}

fn to_c_string(s: &str) -> CString {
    // 剔除内部 NUL，保证 CString 构造成功；内部 NUL 不合法于 C 字符串语义。
    CString::new(s.replace('\0', "")).unwrap_or_default()
}

impl EventStrings {
    fn from_event(evt: &AsrEvent) -> Self {
        let (code, msg) = evt.error().map_or((None, None), |(c, m)| {
            (Some(to_c_string(c)), Some(to_c_string(m)))
        });
        Self {
            text: evt.text().map(to_c_string),
            code,
            msg,
        }
    }
}

fn fill_event(evt: &AsrEvent, s: &EventStrings) -> QwenAsrEventC {
    let text = s.text.as_ref().map_or(std::ptr::null(), |c| c.as_ptr());
    let ec = s.code.as_ref().map_or(std::ptr::null(), |c| c.as_ptr());
    let em = s.msg.as_ref().map_or(std::ptr::null(), |c| c.as_ptr());
    QwenAsrEventC {
        event_type: event_code(evt),
        sentence_id: evt.sentence_id().unwrap_or(0),
        text,
        begin_ms: evt.begin_ms().unwrap_or(0),
        end_ms: evt.end_ms().unwrap_or(0),
        error_code: ec,
        error_msg: em,
        sample_begin: evt.sample_range().map(|(b, _)| b).unwrap_or(0),
        sample_end: evt.sample_range().map(|(_, e)| e).unwrap_or(0),
        level_permille: evt.level_permille().unwrap_or(0),
        reserved1: 0,
    }
}

/// 裸指针 → 借用 Arc（不转移所有权）；锁内查表并 clone Arc，释放 / 非法句柄返回 1001。
fn borrow_shared(ptr: *mut QwenAsrSession) -> Result<Arc<SessionShared>, CoreError> {
    if ptr.is_null() {
        return Err(CoreError::InvalidHandle);
    }
    let key = ptr as usize;
    let reg = REGISTRY.lock().unwrap();
    reg.get(&key).cloned().ok_or(CoreError::InvalidHandle)
}

fn read_str(ptr: *const c_char) -> Result<String, CoreError> {
    if ptr.is_null() {
        return Err(CoreError::InvalidConfig("字符串入参为空指针".to_string()));
    }
    let c = unsafe { CStr::from_ptr(ptr) };
    let s = c
        .to_str()
        .map_err(|_| CoreError::InvalidConfig("字符串非合法 UTF-8".to_string()))?;
    Ok(s.to_string())
}

/// 第一道防线：C 入口按状态快照做快速门禁，不允许的操作直接返错误码、不入队（§5.3）。
/// 任务内二次校验仍作为第二道防线。
fn gate(shared: &SessionShared, cmd: &Command) -> Option<i32> {
    let (conn, task) = shared.raw_states();
    let ok = match cmd {
        Command::Prewarm => task == TaskState::Idle && conn == ConnState::Disconnected,
        // Streaming 也放行：尾帧窗口内再次按键要能撤销收尾（由会话线程判定，非窗口内仍回 1003）。
        Command::StartTask => matches!(task, TaskState::Idle | TaskState::Streaming),
        Command::FinishTask { .. } => matches!(task, TaskState::Starting | TaskState::Streaming),
        Command::UpdateContext(_) => task == TaskState::Streaming,
        // 预录归宿主（§21.3）：内核只在任务内接收音频，空闲期一律 1003。
        Command::FeedPcm(_) | Command::FeedFrames(_) => {
            matches!(task, TaskState::Starting | TaskState::Streaming)
        }
        // 中止启动尝试：握手期（Connecting，任务态回填 Idle）或 Starting；纯 Connected+Idle 拒绝。
        Command::Cancel => conn == ConnState::Connecting || task == TaskState::Starting,
        Command::Reset | Command::Shutdown => true,
    };
    if ok {
        None
    } else {
        Some(C_INVALID_STATE)
    }
}

#[cfg(test)]
pub(crate) fn gate_for_test(shared: &SessionShared, cmd: &Command) -> Option<i32> {
    gate(shared, cmd)
}

#[cfg(test)]
pub(crate) fn expected_frame_bytes_for_test(shared: &SessionShared) -> usize {
    expected_frame_bytes(shared)
}

#[cfg(test)]
pub(crate) fn frame_len_ok_for_test(shared: &SessionShared, len: usize) -> bool {
    len == expected_frame_bytes(shared)
}

fn post(shared: &SessionShared, cmd: Command) -> i32 {
    if let Some(code) = gate(shared, &cmd) {
        return code;
    }
    match shared.cmd_tx.try_send(cmd) {
        Ok(()) => C_OK,
        Err(TrySendError::Full(_)) => {
            shared.bump_channel_full();
            C_QUEUE_FULL
        }
        Err(TrySendError::Closed(_)) => C_CHANNEL_CLOSED,
    }
}

// ---- 版本 ----

#[no_mangle]
pub extern "C" fn qwen_asr_version() -> *const c_char {
    LIB_VERSION_C.as_ptr() as *const c_char
}

#[no_mangle]
pub extern "C" fn qwen_asr_abi_version() -> i32 {
    ABI_VERSION
}

// ---- 生命周期 ----

#[no_mangle]
pub extern "C" fn qwen_asr_session_new() -> *mut QwenAsrSession {
    let result = catch_unwind(|| {
        let handler = Arc::new(AbiHandler::new());
        let shared = crate::session::spawn(handler, 64, None);
        // 裸指针仅作地址标识（key），不承担 Arc 所有权；会话 Arc 由注册表持有。
        let ptr = Arc::as_ptr(&shared) as *mut QwenAsrSession;
        REGISTRY.lock().unwrap().insert(ptr as usize, shared);
        INPUTS.lock().unwrap().insert(ptr as usize, Arc::new(Mutex::new(InputPipeline::new())));
        ptr
    });
    result.unwrap_or(std::ptr::null_mut())
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_free(session: *mut QwenAsrSession) {
    let _ = catch_unwind(|| {
        if session.is_null() {
            return;
        }
        let key = session as usize;
        // 锁内摘除并取回 Arc；重复释放 / 非法句柄直接返回，不再重建 Arc。
        INPUTS.lock().unwrap().remove(&key);
        let entry = REGISTRY.lock().unwrap().remove(&key);
        let Some(entry) = entry else {
            return;
        };
        // 优雅关闭：先置退出兜底标志，再投递 Shutdown，等待任务退出（超时兜底，不跨线程 drop JoinHandle，§5.6）。
        // 即使命令通道持续拥塞、Shutdown 未能入队，任务下一次被唤醒后见到 quit 标志即退出，
        // 不滞留全局 Runtime；命令通道满时短暂等待重试，给退出指令留出入队窗口；不做 abort 兜底。
        entry.quit.store(true, Ordering::Relaxed);
        for _ in 0..5 {
            if entry.cmd_tx.try_send(Command::Shutdown).is_ok() {
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
        let _ = entry
            .done
            .wait_timeout(std::time::Duration::from_millis(1500));
        drop(entry);
    });
}

// ---- 配置 ----

#[no_mangle]
pub extern "C" fn qwen_asr_session_configure(
    session: *mut QwenAsrSession,
    json_config: *const c_char,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        let json = read_str(json_config)?;
        let cfg = AsrConfig::from_json(&json, true)?;
        let prewarm = cfg.prewarm_connection;
        shared.store_config(cfg);
        if prewarm {
            // 预热是尽力而为：命令没投进去也不影响后续 start_task 正常建链。
            let _ = shared.cmd_tx.try_send(Command::Prewarm);
        }
        Ok::<_, CoreError>(C_OK)
    });
    unwrap_or_internal(result, session)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_update_config(
    session: *mut QwenAsrSession,
    json_config: *const c_char,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        let (conn, task) = shared.raw_states();
        // 仅 Idle 且非握手期可热更；握手进行中的在途启动已使用握手时快照，
        // 此时接受热更不会作用于本次启动，故拒绝，避免配置被静默忽略（§7.5）。
        if task != TaskState::Idle || conn == ConnState::Connecting {
            return Err(CoreError::InvalidState("仅 Idle 且非握手期可更新配置".to_string()));
        }
        let old = shared
            .load_config()
            .ok_or_else(|| CoreError::InvalidConfig("尚未注入配置，无法热更".to_string()))?;
        let json = read_str(json_config)?;
        // 部分 merge：仅覆盖 JSON 出现的字段，未提及项沿用旧配置；鉴权字段不参与热换。
        let new_cfg = AsrConfig::merge_json(&old, &json, false)?;
        shared.store_config(new_cfg);
        Ok::<_, CoreError>(C_OK)
    });
    unwrap_or_internal(result, session)
}

// ---- 回调注册 ----

#[no_mangle]
pub extern "C" fn qwen_asr_session_set_callback(
    session: *mut QwenAsrSession,
    cb: Option<EventCb>,
    user_data: *mut c_void,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        if let Some(handler) = shared.handler.as_any().downcast_ref::<AbiHandler>() {
            *handler.event_cb.lock().unwrap() = cb;
            *handler.event_ud.lock().unwrap() = UserData(user_data);
        }
        Ok::<_, CoreError>(C_OK)
    });
    unwrap_or_internal(result, session)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_set_log_callback(
    session: *mut QwenAsrSession,
    cb: Option<LogCb>,
    user_data: *mut c_void,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        if let Some(handler) = shared.handler.as_any().downcast_ref::<AbiHandler>() {
            *handler.log_cb.lock().unwrap() = cb;
            *handler.log_ud.lock().unwrap() = UserData(user_data);
        }
        Ok::<_, CoreError>(C_OK)
    });
    unwrap_or_internal(result, session)
}

// ---- 会话控制 ----

#[no_mangle]
pub extern "C" fn qwen_asr_session_start_task(session: *mut QwenAsrSession) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        let was_idle = shared.raw_states().1 == TaskState::Idle;
        let code = post(&shared, Command::StartTask);
        // 乐观推进到 Starting：命令是异步的，若等会话线程处理后再置位，宿主在
        // 握手期喂入的第一批音频仍会被 ABI 门禁判为 Idle 并返回 1003（实测 2×/3×
        // 丢 0.5–0.77 s，表现为开头缺字）。失败时由会话线程回落状态。
        if code == C_OK && was_idle {
            shared.set_task(TaskState::Starting);
            if let Some(p) = INPUTS.lock().unwrap().get(&(session as usize)) {
                let mut p = p.lock().unwrap();
                p.finished = false;
                // 句边界必须干净：上一任务被 cancel/reset 打断时，聚合残块与 soxr
                // 历史会残留到下一句开头（≤64 ms@16k），表现为首字吃字或串音。
                p.acc.clear();
                p.out_samples_task = 0;
                p.emitted_samples_task = 0;
                p.rms_acc = 0;
                p.rms_n = 0;
                if let Some(rs) = p.resampler.as_mut() {
                    let _ = rs.reset();
                }
            }
        }
        Ok::<_, CoreError>(code)
    });
    unwrap_or_internal(result, session)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_finish_task(session: *mut QwenAsrSession) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        Ok::<_, CoreError>(post(&shared, Command::FinishTask { tail: Vec::new() }))
    });
    unwrap_or_internal(result, session)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_update_context(
    session: *mut QwenAsrSession,
    json_context: *const c_char,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        let json = read_str(json_context)?;
        let ctx = normalize_context(&json)?;
        Ok::<_, CoreError>(post(&shared, Command::UpdateContext(ctx)))
    });
    unwrap_or_internal(result, session)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_cancel(session: *mut QwenAsrSession) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        Ok::<_, CoreError>(post(&shared, Command::Cancel))
    });
    unwrap_or_internal(result, session)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_reset(session: *mut QwenAsrSession) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        Ok::<_, CoreError>(post(&shared, Command::Reset))
    });
    unwrap_or_internal(result, session)
}

// ---- 音频帧 ----

/// 16 kHz 单声道 s16le 每毫秒字节数（16000 × 2 / 1000）。
const BYTES_PER_MS: usize = 32;

fn frame_bytes_for(shared: &SessionShared) -> usize {
    shared
        .load_config()
        .map(|c| (c.audio_frame_ms as usize) * BYTES_PER_MS)
        .unwrap_or(4096)
}

/// 输入层事件投递：不占用 `channel_full` 计数（RMS 周期性，丢一条不算背压）。
fn post_input_event(shared: &SessionShared, evt: AsrEvent) {
    let _ = shared.input_tx.send(evt);
}

fn append_i16(acc: &mut Vec<u8>, samples: &[i16]) {
    for v in samples {
        acc.extend_from_slice(&v.to_le_bytes());
    }
}

fn pipeline_of(session: *mut QwenAsrSession) -> Result<Arc<Mutex<InputPipeline>>, CoreError> {
    INPUTS
        .lock()
        .unwrap()
        .get(&(session as usize))
        .cloned()
        .ok_or(CoreError::InvalidHandle)
}

/// 任意采样率 / 声道 → 16 kHz 单声道 → 按 `audio_frame_ms` 聚合 → 入队。
///
/// 3.0 的推荐入口：宿主直接丢采集到的原始帧，下混、重采样、切块、握手期缓冲
/// 都在库内完成（§4.10）。`feed_pcm_frame` 的旧契约保留给已适配的宿主。
///
/// # Safety
/// `data` 必须指向 `len` 字节可读内存。
#[no_mangle]
pub unsafe extern "C" fn qwen_asr_session_feed_pcm_ex(
    session: *mut QwenAsrSession,
    data: *const u8,
    len: usize,
    rate: u32,
    channels: u32,
) -> i32 {
    let result = catch_unwind(|| {
        if session.is_null() || data.is_null() || len == 0 {
            return Err(CoreError::InvalidConfig("音频帧为空".to_string()));
        }
        if !(8000..=192_000).contains(&rate) {
            return Err(CoreError::InvalidConfig(format!("采样率不支持: {rate}")));
        }
        if !(1..=8).contains(&channels) {
            return Err(CoreError::InvalidConfig(format!("声道数不支持: {channels}")));
        }
        let shared = borrow_shared(session)?;
        let raw = std::slice::from_raw_parts(data, len);
        let usable = len - (len % 2);
        let mut samples = Vec::with_capacity(usable / 2);
        for chunk in raw[..usable].chunks_exact(2) {
            samples.push(i16::from_le_bytes([chunk[0], chunk[1]]));
        }

        let handle = pipeline_of(session)?;
        let mut p = handle.lock().unwrap();

        let mut resampler = p.resampler.take();
        if p.rate != rate || p.channels != channels as u8 {
            if let Some(rs) = resampler.as_mut() {
                let mut tmp: Vec<i16> = Vec::new();
                rs.flush(&mut tmp);
                append_i16(&mut p.acc, &tmp);
            }
            resampler = if rate == 16_000 {
                None
            } else {
                Some(crate::input::Resampler::new(rate).map_err(|e| {
                    CoreError::InvalidConfig(format!("重采样器创建失败: {e:?}"))
                })?)
            };
            p.rate = rate;
            p.channels = channels as u8;
        }

        p.mono.clear();
        crate::input::downmix_to_mono(&samples, channels as u8, &mut p.mono);
        let mut out: Vec<i16> = Vec::new();
        let mut resample_us = 0u64;
        match resampler.as_mut() {
            None => out.extend(
                p.mono
                    .iter()
                    .map(|f| (f.clamp(-1.0, 1.0) * 32767.0).round() as i16),
            ),
            Some(rs) => {
                let t0 = std::time::Instant::now();
                rs.push(&p.mono, &mut out);
                resample_us = t0.elapsed().as_micros() as u64;
            }
        }
        if resample_us > 0 {
            p.resample_us_total = p.resample_us_total.saturating_add(resample_us);
            p.resample_us_max = p.resample_us_max.max(resample_us);
        }
        if std::env::var("QASR_DEBUG").is_ok() {
            eprintln!(
                "chunk in={} mono={} out={} acc={}",
                samples.len(),
                p.mono.len(),
                out.len(),
                p.acc.len()
            );
        }
        p.input_samples_total = p.input_samples_total.saturating_add(samples.len() as u64);
        p.output_samples_total = p.output_samples_total.saturating_add(out.len() as u64);

        let cfg = shared.load_config().unwrap_or_default();
        if cfg.rms_emit_ms > 0 && !out.is_empty() {
            let window = (cfg.rms_emit_ms as u64).saturating_mul(16).max(1);
            let base = p.out_samples_task;
            for (i, v) in out.iter().enumerate() {
                let f = *v as i64;
                p.rms_acc += (f * f) as u64;
                p.rms_n += 1;
                if p.rms_n >= window {
                    let mean = p.rms_acc as f64 / p.rms_n as f64;
                    let level = (mean.sqrt() / 32768.0 * 1000.0).round() as u32;
                    let end = base + i as u64 + 1;
                    post_input_event(
                        &shared,
                        AsrEvent::Rms {
                            level_permille: level.min(1000),
                            sample_begin: end.saturating_sub(p.rms_n),
                            sample_end: end,
                        },
                    );
                    p.rms_acc = 0;
                    p.rms_n = 0;
                }
            }
        }
        p.out_samples_task = p.out_samples_task.saturating_add(out.len() as u64);

        append_i16(&mut p.acc, &out);
        p.out = out;
        p.resampler = resampler;

        let frame_bytes = frame_bytes_for(&shared);
        p.frame_bytes = frame_bytes;
        let emit_blocks = cfg.emit_audio_blocks;
        let mut first_err = C_OK;
        while p.acc.len() >= frame_bytes {
            let frame: Vec<u8> = p.acc.drain(..frame_bytes).collect();
            let n = (frame.len() / 2) as u64;
            let code = post(&shared, Command::FeedPcm(frame));
            if code == C_OK {
                shared.bump_frames_submitted();
                p.frames_aggregated += 1;
                p.blocks_emitted += 1;
                if emit_blocks {
                    post_input_event(
                        &shared,
                        AsrEvent::AudioBlock {
                            samples: n.min(u32::MAX as u64) as u32,
                            sample_begin: p.emitted_samples_task,
                            sample_end: p.emitted_samples_task.saturating_add(n),
                        },
                    );
                }
                p.emitted_samples_task = p.emitted_samples_task.saturating_add(n);
            } else if first_err == C_OK {
                first_err = code;
            }
        }
        Ok::<_, CoreError>(first_err)
    });
    unwrap_or_internal(result, session)
}

/// 收尾：排干重采样器与残块，作为短块交付一次，再发 `finish-task`。幂等。
///
/// # Safety
/// `session` 必须是 `qwen_asr_session_new` 返回且未释放的句柄。
#[no_mangle]
pub unsafe extern "C" fn qwen_asr_session_flush_and_finish(
    session: *mut QwenAsrSession,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        let handle = pipeline_of(session)?;
        let mut p = handle.lock().unwrap();
        if p.finished {
            return Ok(C_OK);
        }
        if let Some(rs) = p.resampler.as_mut() {
            let mut tmp: Vec<i16> = Vec::new();
            rs.flush(&mut tmp);
            append_i16(&mut p.acc, &tmp);
        }
        if !p.acc.is_empty() {
            // 先投递、成功后再清空：投递失败时保留残块，下次收尾还能补上。
            let frame: Vec<u8> = p.acc.clone();
            let n = (frame.len() / 2) as u64;
            let code = post(&shared, Command::FeedPcm(frame));
            if code != C_OK {
                return Ok::<_, CoreError>(code);
            }
            shared.bump_frames_submitted();
            p.frames_aggregated += 1;
            p.blocks_emitted += 1;
            if shared.load_config().map(|c| c.emit_audio_blocks).unwrap_or(false) {
                post_input_event(
                    &shared,
                    AsrEvent::AudioBlock {
                        samples: n.min(u32::MAX as u64) as u32,
                        sample_begin: p.emitted_samples_task,
                        sample_end: p.emitted_samples_task.saturating_add(n),
                    },
                );
            }
            p.emitted_samples_task = p.emitted_samples_task.saturating_add(n);
            // 尾窗不足一个 RMS 周期也要交付，避免结尾电平永远不更新。
            if p.rms_n > 0 {
                let mean = p.rms_acc as f64 / p.rms_n as f64;
                let level = (mean.sqrt() / 32768.0 * 1000.0).round() as u32;
                let end = p.out_samples_task;
                post_input_event(
                    &shared,
                    AsrEvent::Rms {
                        level_permille: level.min(1000),
                        sample_begin: end.saturating_sub(p.rms_n),
                        sample_end: end,
                    },
                );
                p.rms_acc = 0;
                p.rms_n = 0;
            }
            p.acc.clear();
        }
        let code = post(&shared, Command::FinishTask { tail: Vec::new() });
        if code == C_OK {
            p.finished = true;
        }
        Ok::<_, CoreError>(code)
    });
    unwrap_or_internal(result, session)
}

/// 该档位下一整帧的字节数（16 kHz 单声道 s16le：`frame_ms × 16 样本 × 2 字节`）。
fn expected_frame_bytes(shared: &SessionShared) -> usize {
    let frame_ms = shared
        .load_config()
        .map(|c| c.audio_frame_ms)
        .unwrap_or(crate::config::DEFAULT_AUDIO_FRAME_MS);
    (frame_ms as usize).saturating_mul(32)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_feed_pcm_frame(
    session: *mut QwenAsrSession,
    data: *const u8,
    len: usize,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        if data.is_null() || len == 0 {
            return Err(CoreError::InvalidConfig("音频帧为空".to_string()));
        }
        // 契约：按帧透传，必须是该档位的整帧。长度不符属调用方违约，当场报 1002，
        // 不静默上行（否则错位音频会被服务端判成乱码或 1009，污染重试计数，§21.8）。
        let want = expected_frame_bytes(&shared);
        if len != want {
            return Err(CoreError::InvalidParameter(format!(
                "帧长 {} 字节与该档位整帧 {} 字节不符（audio_frame_ms={}）",
                len,
                want,
                want / 32
            )));
        }
        let frame = unsafe { std::slice::from_raw_parts(data, len).to_vec() };
        let code = post(&shared, Command::FeedPcm(frame));
        if code == C_OK {
            shared.bump_frames_submitted();
        }
        Ok::<_, CoreError>(code)
    });
    unwrap_or_internal(result, session)
}

/// 只读统计快照（2.0.0 新增，加法式 ABI 扩展，不改变既有结构体布局与枚举取值）。
///
/// 用途：让宿主把「本地喂入 / 缓冲 / 上行 / 丢弃 / 拒绝」四本账对上，并把服务端
/// `usage.duration` 折算的音频时长与本地音频时长对账，暴露 core 内部队列的静默丢样。
///
/// 契约：
/// - `out->struct_size` 由调用方填写自身结构字节数；库按 `min(struct_size, 自身尺寸)` 写入，
///   并把 `struct_size` 回填为自身尺寸（调用方可据此判断字段可用范围）；
/// - 小于 8 字节（连 `struct_size` 都放不下）→ 1002；`out` 为空 → 1001；
/// - 各字段独立原子读，非跨字段强一致快照；判据以事件与统计趋势为准。
/// 查询当前输入管线格式与重采样延迟（3.0.3 新增，第 21 个 ABI 符号）。
///
/// 契约同 `get_stats`：调用方先填 `struct_size`；不足 8 字节 → 1002；`out` 为空 → 1001；
/// 库按 `min(struct_size, 32)` 写入并回填自身尺寸。
///
/// # Safety
/// `session` 必须是 `qwen_asr_session_new` 返回且未释放的句柄；`out` 须指向可写结构。
#[no_mangle]
pub unsafe extern "C" fn qwen_asr_session_get_input_info(
    session: *const QwenAsrSession,
    out: *mut QwenAsrInputInfoC,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session as *mut QwenAsrSession)?;
        if out.is_null() {
            return Err(CoreError::InvalidHandle);
        }
        let caller_size = unsafe { (*out).struct_size } as usize;
        if caller_size < 8 {
            return Err(CoreError::InvalidConfig(
                "input_info.struct_size 小于前缀长度 8".to_string(),
            ));
        }
        let cfg = shared.load_config().unwrap_or_default();
        let (rate, channels, latency) = {
            let map = INPUTS.lock().unwrap();
            match map.get(&(session as usize)) {
                Some(p) => {
                    let p = p.lock().unwrap();
                    (
                        p.rate,
                        p.channels,
                        p.resampler
                            .as_ref()
                            .map(|r| r.latency_samples() as u32)
                            .unwrap_or(0),
                    )
                }
                None => (16_000, 1, 0),
            }
        };
        let block_samples = (cfg.audio_frame_ms * 16).min(u32::MAX as u64) as u32;
        let full = QwenAsrInputInfoC {
            struct_size: INFO_SIZE as u32,
            input_rate: rate,
            input_channels: channels as u32,
            out_rate: 16_000,
            frame_ms: cfg.audio_frame_ms as u32,
            block_samples,
            resample_latency_samples: latency,
            reserved0: 0,
        };
        let n = caller_size.min(INFO_SIZE);
        unsafe {
            std::ptr::copy_nonoverlapping(
                &full as *const QwenAsrInputInfoC as *const u8,
                out as *mut u8,
                n,
            );
            (*out).struct_size = INFO_SIZE as u32;
        }
        Ok::<_, CoreError>(C_OK)
    });
    unwrap_or_internal(result, session as *mut QwenAsrSession)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_get_stats(
    session: *const QwenAsrSession,
    out: *mut QwenAsrStatsC,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session as *mut QwenAsrSession)?;
        if out.is_null() {
            return Err(CoreError::InvalidHandle);
        }
        // 先读调用方声明长度，再决定写入范围；不足 8 字节无法承载 struct_size 前缀。
        let caller_size = unsafe { (*out).struct_size } as usize;
        if caller_size < 8 {
            return Err(CoreError::InvalidConfig(
                "stats.struct_size 小于前缀长度 8".to_string(),
            ));
        }
        let snap = shared.stats_snapshot();
        let (in_native, out_16k, blocks, aggregated, rs_total, rs_max, fmt_changes) = {
            let map = INPUTS.lock().unwrap();
            match map.get(&(session as usize)) {
                Some(p) => {
                    let p = p.lock().unwrap();
                    (
                        p.input_samples_total,
                        p.output_samples_total,
                        p.blocks_emitted,
                        p.frames_aggregated,
                        p.resample_us_total,
                        p.resample_us_max,
                        0u64,
                    )
                }
                None => (0, 0, 0, 0, 0, 0, 0),
            }
        };
        let full = QwenAsrStatsC {
            struct_size: STATS_SIZE as u32,
            reserved0: 0,
            frames_submitted: snap.frames_submitted,
            frames_buffered: snap.frames_buffered,
            frames_sent: snap.frames_sent,
            queue_dropped: snap.queue_dropped,
            queue_rejected: snap.queue_rejected,
            channel_full: snap.channel_full,
            queue_depth: snap.queue_depth,
            last_task_audio_ms: snap.last_task_audio_ms,
            input_samples_native: in_native,
            output_samples_16k: out_16k,
            blocks_emitted: blocks,
            frames_aggregated: aggregated,
            resample_us_total: rs_total,
            resample_us_max: rs_max,
            input_format_changes: fmt_changes,
            intermediates_coalesced: snap.intermediates_coalesced,
            pong_late_count: snap.pong_late_count,
            lag_frames: snap.lag_frames,
        };
        // 只写调用方声明的字节数，绝不超过其结构容量（旧宿主用小结构调用也安全）。
        let n = caller_size.min(STATS_SIZE);
        unsafe {
            std::ptr::copy_nonoverlapping(
                &full as *const QwenAsrStatsC as *const u8,
                out as *mut u8,
                n,
            );
        }
        Ok::<_, CoreError>(C_OK)
    });
    unwrap_or_internal(result, session as *mut QwenAsrSession)
}

// ---- 状态与错误查询 ----

#[no_mangle]
pub extern "C" fn qwen_asr_session_get_states(
    session: *mut QwenAsrSession,
    out_conn: *mut i32,
    out_task: *mut i32,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        let (conn, task) = shared.snapshot();
        if !out_conn.is_null() {
            unsafe { *out_conn = conn.to_c() };
        }
        if !out_task.is_null() {
            unsafe { *out_task = task.to_c() };
        }
        Ok::<_, CoreError>(C_OK)
    });
    unwrap_or_internal(result, session)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_get_state_text(
    session: *mut QwenAsrSession,
    out: *mut c_char,
    buf_len: usize,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        let (conn, task) = shared.snapshot();
        let text = format!("conn={conn:?} task={task:?}");
        let needed = write_buf(out, buf_len, &text);
        Ok::<_, CoreError>(len_to_i32(needed))
    });
    unwrap_string(result)
}

#[no_mangle]
pub extern "C" fn qwen_asr_session_last_error(
    session: *mut QwenAsrSession,
    out: *mut c_char,
    buf_len: usize,
) -> i32 {
    let result = catch_unwind(|| {
        let shared = borrow_shared(session)?;
        let err = shared.last_error();
        let needed = write_buf(out, buf_len, &err);
        Ok::<_, CoreError>(len_to_i32(needed))
    });
    unwrap_string(result)
}

/// 写入宿主缓冲区，返回完整文本所需字节数（不含末尾 NUL）；缓冲不足时按 UTF-8
/// 字符边界截断并补 NUL，避免切断多字节字符（§7.4）。
fn write_buf(out: *mut c_char, buf_len: usize, text: &str) -> usize {
    let total = text.len();
    if out.is_null() || buf_len == 0 {
        return total;
    }
    let cap = buf_len - 1;
    let mut byte_len = total.min(cap);
    while byte_len > 0 && !text.is_char_boundary(byte_len) {
        byte_len -= 1;
    }
    unsafe {
        std::ptr::copy_nonoverlapping(text.as_ptr(), out as *mut u8, byte_len);
        *out.add(byte_len) = 0;
    }
    total
}

/// 字节数转对外 `i32` 返回值；超出 `i32` 范围时饱和到上限（文案长度现实中不会触达）。
fn len_to_i32(len: usize) -> i32 {
    i32::try_from(len).unwrap_or(i32::MAX)
}

/// 统一处理 `catch_unwind` 双层 `Result`：业务错误记录并返回码；panic 归为 INTERNAL。
fn unwrap_or_internal(
    result: Result<Result<i32, CoreError>, Box<dyn std::any::Any + Send>>,
    session: *mut QwenAsrSession,
) -> i32 {
    match result {
        Ok(inner) => match inner {
            Ok(code) => code,
            Err(e) => {
                if let Ok(shared) = borrow_shared(session) {
                    shared.record_error(&e);
                }
                e.c_code()
            }
        },
        Err(_) => {
            let e = CoreError::Internal("捕获到 panic，已隔离在 C ABI 边界".to_string());
            if let Ok(shared) = borrow_shared(session) {
                shared.record_error(&e);
            }
            C_INTERNAL
        }
    }
}

/// 字符串查询接口的返回归一化：成功返回非负的所需字节数；错误返回负的错误码（取绝对值对照错误码表），
/// 避免长度与 1001/1009 等错误码在同一非负值域内歧义（§7.4）。
fn unwrap_string(
    result: Result<Result<i32, CoreError>, Box<dyn std::any::Any + Send>>,
) -> i32 {
    match result {
        Ok(Ok(n)) => n,
        Ok(Err(e)) => -e.c_code(),
        Err(_) => -C_INTERNAL,
    }
}

// 保留引用，避免未使用告警；ABI 错配码本期预留。