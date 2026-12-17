//! qwen-capture：PipeWire 采集 → ring → 16k/mono/s16 → `qwen_asr_feed_pcm`。
//!
//! 依赖方向是单向的：本库引用 `qwen_asr*` 句柄（裸指针，不持有所有权），
//! `qwen-asr-core` 不引用本库。`qwen_asr_feed_pcm` 用 `dlsym(RTLD_DEFAULT)` 解析，
//! 因此**不产生 DT_NEEDED**，两个 `.so` 的加载顺序无关；解不到就返回 `1011`，
//! 不会出现"开了麦但没人收"的半死状态。
//!
//! 控制线独立：宿主发 `dispatch(start)` 给 ASR、发 `begin` 给采集层，两者无先后约束。
//! `begin` 先发生时 `feed_pcm` 返回 1003，帧被拒且**不推进读指针**，音频留在 ring 里
//! 等任务起来——这就是 pre-roll 的全部意义。

pub mod pw;
pub mod ring;
mod vad;

use std::ffi::{c_char, c_int, c_void, CStr};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use ring::Ring;

/* ------------------------------------------------------------------ 错误码 */

pub const OK: c_int = 0;
pub const ERR_INVALID_HANDLE: c_int = 1001;
pub const ERR_INVALID_CONFIG: c_int = 1002;
pub const ERR_INVALID_STATE: c_int = 1003;
pub const ERR_INTERNAL: c_int = 1010;
pub const ERR_ABI_MISMATCH: c_int = 1011;
pub const ERR_CAPTURE_UNAVAILABLE: c_int = 2001;
pub const ERR_CAPTURE_PERMISSION_DENIED: c_int = 2002;

/// drain 线程单块上限（16k 下 2048 = 128 ms）。只是防止单次喂太多，
/// 与上行帧长无关；ASR 侧负责把任意字节数攒成整帧。
const DRAIN_CHUNK: usize = 2048;
const DRAIN_IDLE_MS: u64 = 2;
const DRAIN_BACKOFF_MS: u64 = 5;
// 设备拔掉/蓝牙断链时，PW 有时只把流打成 PAUSED，不触发 registry remove；
// 真实麦克风不会连续 1.2 s 完全没有 buffer。超过这个窗口就按设备掉线收尾。
const CAPTURE_STALL_MS: u64 = 1200;
/// Silero V6 单窗判决阈值。第一版取 0.5；不要用双窗，避免额外 32 ms。
const VAD_THRESHOLD: f32 = 0.5;
/// 快速起点门：连续两个 512 帧（64 ms）都有语音级能量才拉起任务。
/// Silero 单窗判决通常要 300–600 ms 才稳定，直接把它放在 run-task 前面会
/// 把首字延迟整体推后；这里用 64 ms 持续能量先开门，VAD 仍继续跑，
/// 负责软起音和“按键声 vs 真语音”的兜底判断。
const VAD_FAST_GATE_RMS: f64 = 90.0;
const VAD_FAST_GATE_PEAK: f64 = 500.0;
/// 5–10 ms 按键声只占一帧，不会连续命中两帧。
const VAD_FAST_GATE_FRAMES: u32 = 2;

/* ------------------------------------------------------------- 配置与状态 */

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ResamplerKind {
    /// vendored soxr HQ，在采集层自己做 设备率→16k。
    Sw,
    /// 交给 pipewire-pulse，声明 16k stream 让 graph 转换（experimental，当前未实现）。
    Pw,
}

#[derive(Clone, Copy, Debug)]
pub struct Cfg {
    pub ring_ms: u32,
    pub preroll_ms: u32,
    /// 松键后额外采集并投喂的时长。0 表示只投喂 ring 里已有的残留。
    pub tail_ms: u32,
    /// 自适应 tail 的最短墙钟窗口；窗口内已无语音时提前收尾。
    /// 0 表示不启用提前收尾，始终等满 `tail_ms`。
    pub tail_min_ms: u32,
    pub resampler: ResamplerKind,
}

impl Default for Cfg {
    fn default() -> Self {
        Cfg {
            ring_ms: 1024,
            preroll_ms: 256,
            tail_ms: 256,
            tail_min_ms: 128,
            resampler: ResamplerKind::Sw,
        }
    }
}

impl Cfg {
    /// 严格校验：未知字段、类型不符、取值越界一律 1002。
    ///
    /// 不做"非法值静默降级为默认"——那是已经否决过的做法。配置写错了必须当场知道。
    pub fn parse(json: Option<&str>) -> Result<Cfg, String> {
        let Some(text) = json else {
            return Ok(Cfg::default());
        };
        if text.trim().is_empty() {
            return Ok(Cfg::default());
        }
        let v: serde_json::Value =
            serde_json::from_str(text).map_err(|e| format!("JSON 解析失败: {e}"))?;
        let obj = v
            .as_object()
            .ok_or_else(|| "配置必须是 JSON 对象".to_string())?;

        let mut cfg = Cfg::default();

        for k in obj.keys() {
            if !matches!(
                k.as_str(),
                "ring_ms"
                    | "preroll_ms"
                    | "tail_ms"
                    | "tail_min_ms"
                    | "resampler"
                    | "target_rate"
                    | "target_channels"
                    | "target_format"
            ) {
                return Err(format!("未知配置项 {k}"));
            }
        }

        if let Some(x) = obj.get("ring_ms") {
            let ms = x.as_u64().ok_or("ring_ms 必须是整数")? as u32;
            let samples = ms as u64 * 16; // 16kHz 下 1ms = 16 样本
            if samples < 1600 || !samples.is_power_of_two() {
                return Err(format!(
                    "ring_ms={ms} 非法：16k 下必须是 2 的幂样本数且 >=100ms（1024 合法，640 不合法）"
                ));
            }
            cfg.ring_ms = ms;
        }

        // 内部按 64 ms 网格取整（16k×64ms = 1024 样本，与 pre 决策块对齐）。
        // 不报错、不静默改成默认值：取整后的真实值会出现在 stats 里。
        if let Some(x) = obj.get("preroll_ms") {
            let ms = x.as_u64().ok_or("preroll_ms 必须是整数")? as u32;
            if ms > cfg.ring_ms {
                return Err(format!("preroll_ms={ms} 不能大于 ring_ms={}", cfg.ring_ms));
            }
            cfg.preroll_ms = (ms / 64) * 64;
        }

        if let Some(x) = obj.get("tail_ms") {
            let ms = x.as_u64().ok_or("tail_ms 必须是整数")? as u32;
            if ms > 640 {
                return Err(format!("tail_ms={ms} 超出 0–640"));
            }
            cfg.tail_ms = (ms / 32) * 32;
        }

        // tail 自适应提前收尾的最短窗口，按 64 ms 网格，且不得超过 tail_ms。
        // 0 保留“始终等满 tail_ms”的旧行为。
        if let Some(x) = obj.get("tail_min_ms") {
            let ms = x.as_u64().ok_or("tail_min_ms 必须是整数")? as u32;
            if ms > 640 {
                return Err(format!("tail_min_ms={ms} 超出 0–640"));
            }
            cfg.tail_min_ms = ((ms / 64) * 64).min(cfg.tail_ms);
        }
        cfg.tail_min_ms = cfg.tail_min_ms.min(cfg.tail_ms);

        if let Some(x) = obj.get("resampler") {
            let s = x.as_str().ok_or("resampler 必须是字符串")?;
            cfg.resampler = match s {
                "sw" => ResamplerKind::Sw,
                // "pw" 在契约里保留，但当前构建没实现：显式拒绝，不静默按 sw 跑。
                "pw" => return Err("resampler=\"pw\" 在当前构建未实现，请用 \"sw\"".into()),
                other => {
                    return Err(format!(
                        "resampler=\"{other}\" 未知，只接受 \"sw\" / \"pw\""
                    ))
                }
            };
        }

        if let Some(x) = obj.get("target_rate") {
            if x.as_u64() != Some(16_000) {
                return Err("4.0 只支持 target_rate=16000".into());
            }
        }
        if let Some(x) = obj.get("target_channels") {
            if x.as_u64() != Some(1) {
                return Err("4.0 只支持 target_channels=1".into());
            }
        }
        if let Some(x) = obj.get("target_format") {
            if x.as_str() != Some("s16") {
                return Err("4.0 只支持 target_format=\"s16\"".into());
            }
        }

        Ok(cfg)
    }
}

/* ------------------------------------------------------------------ 内核 */

pub struct Capture {
    ring: Arc<Ring>,
    cfg: Cfg,
    /// 绑定的 ASR 句柄（裸指针存成 usize）。
    bound: AtomicUsize,
    /// `qwen_asr_feed_pcm` 地址，begin 时解析一次。
    feed_fn: AtomicUsize,
    /// 写阀门：当前实现保持 true，PipeWire 流常开、ring 常写。
    /// 焦点/锁屏只应影响 `feed_enabled`，不应停止写入。
    active: Arc<AtomicBool>,
    /// 消费阀门：false 时 drain 不调用 `feed_pcm`，但 ring 仍继续写。
    /// 恢复时只移动读指针丢弃暂停期积压，不擦除 pre-roll 样本。
    feed_enabled: AtomicBool,
    /// provisional 等待阀门：true 时 drain 暂停消费，但不清 ring、不算“无首帧”。
    /// 用于按下到首个能量帧之间 ASR 任务尚未 run-task 的窗口，避免采集看门狗
    /// 把正常的静默等待误判为“任务没起来”而关麦。
    defer_consume: AtomicBool,
    /// 本次会话的 pre-roll / tail（样本毫秒）。begin_ex 可覆盖全局配置；
    /// 快速重按用 0/0，让旧 tail 与新 pre-roll 都按 release/press 截断。
    session_preroll_ms: AtomicU64,
    session_tail_ms: AtomicU64,
    /// 切分/立即收尾：让正在睡的 tail 线程提前进入 flush。
    tail_cut: AtomicBool,
    /// release 时钉住的写位置。正常收尾 flush 到 anchor+实际 tail；
    /// 快速重按则 flush 到 anchor，保证旧段不含 release 之后的第二段音频。
    end_anchor_w: AtomicU64,
    // 上一次收尾真正 flush 到的绝对写位置；用于“旧段已结束”时给新段选边界，
    // 避免从 release 重新回捞已经进了旧 ASR 的音频。
    last_end_w: AtomicU64,
    /// 本次 end 是否按 release 对齐截断（end_now 路径置 true）。
    cut_at_release: AtomicBool,
    recording: Arc<AtomicBool>,
    /// VAD 线程停止标志与句柄；模型加载失败时线程退出并回退原始能量门。
    vad_stop: Arc<AtomicBool>,
    vad_thread: Mutex<Option<JoinHandle<()>>>,
    /// end 之后、真正关麦之前的收尾窗口（由 drain 线程完成）。
    ending: AtomicBool,
    /// 每次 end/adopt 递增；收尾线程发现代际变化就放弃关麦。
    end_generation: AtomicU64,
    /// 保护「收尾线程最终关麦」与「begin 取消收尾并接管」的临界区。
    end_gate: Mutex<()>,
    end_thread: Mutex<Option<JoinHandle<()>>>,
    /// 每次 begin/adopt 递增；drain 线程据此重置 first_fed，避免新句柄
    /// 尚未 start 时被 1003 误判为“任务已结束”而关麦。
    feed_generation: AtomicU64,
    /// 显式挂起：关闭 PipeWire 流、清空 ring。下一次 begin 必须冷启动重开。
    suspended: AtomicBool,
    state: AtomicI32,
    neg_rate: AtomicU64,
    neg_channels: AtomicU64,
    task: Mutex<String>,
    last_error: Mutex<String>,
    /// 当前流钉住的默认源节点 id。默认源切换后，下一次 begin 必须重开流。
    pinned_source: Mutex<Option<String>>,
    backend: Mutex<Option<pw::Resampler>>,
    drain: Mutex<Option<JoinHandle<()>>>,
    stop_drain: Arc<AtomicBool>,
    counters: Arc<Counters>,
}

#[derive(Default)]
struct Counters {
    fed_bytes: Arc<AtomicU64>,
    rejected_bytes: Arc<AtomicU64>,
    dropped_bytes: Arc<AtomicU64>,
    /// 本次 begin 实际可回捞的 pre-roll 时长（ms）。
    preroll_ms: Arc<AtomicU64>,
    /// 本次 pre-roll 声学门控诊断：噪声底、门限、末次语音距按键的间隔、
    /// 被判定为有语音的 64 ms 块数。只用于观测，不参与控制。
    preroll_floor_rms: Arc<AtomicU64>,
    preroll_threshold_rms: Arc<AtomicU64>,
    preroll_voice_gap_ms: Arc<AtomicU64>,
    preroll_voiced_blocks: Arc<AtomicU64>,
    /// 本次收尾实际等待的 tail 墙钟（ms），以及是否触发提前收尾。
    tail_actual_ms: Arc<AtomicU64>,
    tail_early_cuts: Arc<AtomicU64>,
    /// PipeWire 掉队 / 重采样失败次数。
    xruns: Arc<AtomicU64>,
    /// 诊断：soxr 返回错误 / 输出为 0 / 截断样本数。与 xruns 分开，便于定位。
    diag_rc_err: Arc<AtomicU64>,
    diag_zero: Arc<AtomicU64>,
    diag_clip: Arc<AtomicU64>,
    diag_frames_in: Arc<AtomicU64>,
    diag_cb: Arc<AtomicU64>,
    diag_frames_max: Arc<AtomicU64>,
    /// Silero VAD 探针：0=加载/不可用，1=加载中，2=就绪；只在诊断里读。
    vad_state: Arc<AtomicU64>,
    vad_prob_milli: Arc<AtomicU64>,
    vad_windows: Arc<AtomicU64>,
    vad_errors: Arc<AtomicU64>,
    vad_last_onset_ms: Arc<AtomicU64>,
    vad_infer_us_max: Arc<AtomicU64>,
    vad_fallback: Arc<AtomicU64>,
    /// 本次 begin 的时刻与首帧真正进入 ring 的时刻。
    /// 只做 Instant 相减，给宿主一个“采集启动 → 首帧可用”的毫秒数，
    /// 用于区分“没出字”是采集没流还是后续链路慢。不参与任何控制判定。
    begin_at: Mutex<Option<Instant>>,
    first_fed_at: Mutex<Option<Instant>>,
}

impl Capture {
    pub fn new(cfg: Cfg) -> Self {
        let cap_samples = (cfg.ring_ms as usize) * 16;
        Capture {
            ring: Arc::new(Ring::new(cap_samples)),
            cfg,
            bound: AtomicUsize::new(0),
            feed_fn: AtomicUsize::new(0),
            active: Arc::new(AtomicBool::new(true)),
            feed_enabled: AtomicBool::new(true),
            defer_consume: AtomicBool::new(false),
            session_preroll_ms: AtomicU64::new(cfg.preroll_ms as u64),
            session_tail_ms: AtomicU64::new(cfg.tail_ms as u64),
            tail_cut: AtomicBool::new(false),
            end_anchor_w: AtomicU64::new(0),
            last_end_w: AtomicU64::new(0),
            cut_at_release: AtomicBool::new(false),
            recording: Arc::new(AtomicBool::new(false)),
            vad_stop: Arc::new(AtomicBool::new(false)),
            vad_thread: Mutex::new(None),
            ending: AtomicBool::new(false),
            end_generation: AtomicU64::new(0),
            end_gate: Mutex::new(()),
            end_thread: Mutex::new(None),
            feed_generation: AtomicU64::new(0),
            suspended: AtomicBool::new(false),
            state: AtomicI32::new(0),
            neg_rate: AtomicU64::new(0),
            neg_channels: AtomicU64::new(0),
            task: Mutex::new(String::from("default")),
            last_error: Mutex::new(String::new()),
            pinned_source: Mutex::new(None),
            backend: Mutex::new(None),
            drain: Mutex::new(None),
            stop_drain: Arc::new(AtomicBool::new(false)),
            counters: Arc::default(),
        }
    }

    pub fn cfg(&self) -> Cfg {
        self.cfg
    }

    /// 启动 Silero V6 旁路线程。模型加载失败时线程退出，ring 仍走原始能量门。
    /// 线程只读 ring 快照，不推进读指针，也不在 PipeWire RT 回调里做推理。
    pub fn start_vad(&self) {
        let mut guard = self.vad_thread.lock().unwrap_or_else(|e| e.into_inner());
        if guard.is_some() {
            return;
        }
        self.vad_stop.store(false, Ordering::Release);
        self.counters.vad_state.store(1, Ordering::Relaxed);
        let ring = self.ring.clone();
        let recording = self.recording.clone();
        let counters = self.counters.clone();
        let stop = self.vad_stop.clone();
        match std::thread::Builder::new()
            .name("qwen-vad-silero".into())
            .spawn(move || vad_loop(ring, recording, counters, stop))
        {
            Ok(h) => *guard = Some(h),
            Err(e) => {
                self.counters.vad_state.store(0, Ordering::Relaxed);
                self.set_error(&format!("VAD 线程启动失败: {e}"));
            }
        }
    }

    pub fn stop_vad(&self) {
        self.vad_stop.store(true, Ordering::Release);
        if let Some(h) = self
            .vad_thread
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take()
        {
            let _ = h.join();
        }
    }

    pub fn ring(&self) -> &Arc<Ring> {
        &self.ring
    }

    /// 生产者入口（测试直接注入；真实路径由 PipeWire 回调驱动）。返回丢弃样本数。
    ///
    /// ring 是常写的：焦点/锁屏只影响 ASR 消费，不影响这里写入。
    pub fn push_pcm(&self, pcm: &[i16]) -> u64 {
        let d = self.ring.write(pcm);
        self.counters
            .dropped_bytes
            .fetch_add(d * 2, Ordering::Relaxed);
        d
    }

    /// 消费者单步：取一帧交给 `feed`（模拟 `qwen_asr_feed_pcm`）。成功才 commit。
    pub fn pump_once(
        &self,
        frame_samples: usize,
        mut feed: impl FnMut(&[i16]) -> Option<c_int>,
    ) -> PumpOutcome {
        if self.bound.load(Ordering::Acquire) == 0 {
            return PumpOutcome::NoTarget;
        }
        let mut scratch = vec![0i16; frame_samples];
        let window = self.ring.peek_window(&mut scratch);
        let n = window.n;
        if n == 0 {
            return PumpOutcome::RingEmpty;
        }
        match feed(&scratch[..n]) {
            None => {
                self.ring.commit_if_same(&window);
                self.counters
                    .fed_bytes
                    .fetch_add((n * 2) as u64, Ordering::Relaxed);
                self.note_first_fed();
                PumpOutcome::Fed(n)
            }
            Some(rc) => {
                self.counters
                    .rejected_bytes
                    .fetch_add((n * 2) as u64, Ordering::Relaxed);
                PumpOutcome::Rejected { rc, samples: n }
            }
        }
    }

    /// 启动异步收尾：松键后 tail 由收尾线程完成，UI 线程不再 sleep。
    /// 返回 0 只表示收尾已排队；真正关麦要等 `qwen_capture_is_ending` 变 0。
    fn end_async_impl(arc: &Arc<Capture>, cut_at_release: bool) -> c_int {
        let s: &Capture = arc;
        if !s.recording.swap(false, Ordering::AcqRel) {
            return OK;
        }
        if s.ending.load(Ordering::Acquire) {
            return OK;
        }
        s.ending.store(true, Ordering::Release);
        s.tail_cut.store(false, Ordering::Release);
        s.cut_at_release.store(cut_at_release, Ordering::Release);
        // release 之后不再实时喂旧 ASR：tail 先留在 ring，等自然到期或下一次
        // press 决定切点。否则 release→press 的音频已经进了旧任务，无法撤回，
        // 快速重按必然重复第二段首字。
        s.end_anchor_w.store(s.ring.write_pos(), Ordering::Release);
        s.feed_enabled.store(false, Ordering::Release);
        let generation = s.end_generation.fetch_add(1, Ordering::AcqRel) + 1;
        let me = arc.clone();
        let handle = std::thread::Builder::new()
            .name("qwen-capture-end".into())
            .spawn(move || {
                let tail_ms = me.session_tail_ms.load(Ordering::Acquire);
                let tail_min_ms = me.cfg.tail_min_ms.min(tail_ms as u32);
                let started_at = Instant::now();
                let mut early_cut = false;
                if tail_ms > 0 {
                    // 切成 5 ms 粒度，允许切分路径用 end_now 提前结束 tail。
                    let deadline = started_at + Duration::from_millis(tail_ms);
                    while Instant::now() < deadline {
                        if me.tail_cut.load(Ordering::Acquire) {
                            break;
                        }
                        // 自适应 tail：至少等 tail_min_ms，之后如果最后一段已经
                        // 没有语音（末次语音结束点距当前 >64 ms），说明尾音已经
                        // 收完，提前 flush。全静音也会在 tail_min_ms 截止。
                        let elapsed_ms = started_at.elapsed().as_millis() as u32;
                        if tail_min_ms > 0 && elapsed_ms >= tail_min_ms {
                            let sel = me.ring.select_preroll((elapsed_ms as u64) * 16);
                            if sel.samples == 0 {
                                early_cut = true;
                                break;
                            }
                        }
                        let remain = deadline.saturating_duration_since(Instant::now());
                        std::thread::sleep(remain.min(Duration::from_millis(5)));
                    }
                }
                me.counters
                    .tail_actual_ms
                    .store(started_at.elapsed().as_millis() as u64, Ordering::Relaxed);
                if early_cut {
                    me.counters.tail_early_cuts.fetch_add(1, Ordering::Relaxed);
                }
                // 与 begin 的「取消收尾并接管」互斥；谁先拿到 gate 谁决定
                // 这次是真正关麦，还是让新会话复用同一条 PipeWire 流。
                let _gate = me.end_gate.lock().unwrap_or_else(|e| e.into_inner());
                if me.end_generation.load(Ordering::Acquire) != generation
                    || !me.ending.load(Ordering::Acquire)
                {
                    return;
                }
                // 先钉住本次 tail 的终点，再停 drain。流常开后 `flush_ring`
                // 不可能再“追到空”，必须按样本位置有界收尾，否则会吞掉后续
                // 已经进入 pre-roll 的新音频。
                let anchor_w = me.end_anchor_w.load(Ordering::Acquire);
                let actual_tail = me.counters.tail_actual_ms.load(Ordering::Relaxed);
                let end_w = if me.cut_at_release.load(Ordering::Acquire) {
                    anchor_w
                } else {
                    anchor_w.saturating_add(actual_tail.saturating_mul(16))
                };
                let end_w = end_w.min(me.ring.write_pos());
                me.last_end_w.store(end_w, Ordering::Release);
                me.stop_drain.store(true, Ordering::Release);
                if let Some(h) = me.drain.lock().unwrap_or_else(|e| e.into_inner()).take() {
                    let _ = h.join();
                }
                me.flush_ring_to(end_w);
                // 不 stop backend、不 clear ring：流保持热态，ring 继续写，
                // 下一段 begin 直接用 seek_preroll 回捞按键前音频。
                me.state.store(0, Ordering::Release);
                // 收尾真正完成后才清 ending，避免 begin 在 flush 中途并发接管。
                me.ending.store(false, Ordering::Release);
            });
        match handle {
            Ok(h) => {
                *s.end_thread.lock().unwrap_or_else(|e| e.into_inner()) = Some(h);
                OK
            }
            Err(e) => {
                s.ending.store(false, Ordering::Release);
                s.set_error(&format!("收尾线程创建失败：{e}"));
                // 线程起不来就退回同步收尾，不能让流悬空。
                s.stop_drain.store(true, Ordering::Release);
                if let Some(h) = s.drain.lock().unwrap_or_else(|x| x.into_inner()).take() {
                    let _ = h.join();
                }
                if let Some(mut b) = s.backend.lock().unwrap_or_else(|x| x.into_inner()).take() {
                    b.stop();
                }
                s.flush_ring();
                s.ring.clear();
                s.state.store(0, Ordering::Release);
                OK
            }
        }
    }

    fn end_impl(arc: &Arc<Capture>) -> c_int {
        let rc = Capture::end_async_impl(arc, false);
        arc.finish_ending();
        rc
    }

    /// 同步等待收尾线程；只用于 destroy / 兼容旧调用点。
    fn finish_ending(&self) {
        if let Some(h) = self
            .end_thread
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take()
        {
            let _ = h.join();
        }
        self.ending.store(false, Ordering::Release);
    }

    /// 把 ring 里已经采到、还没被 ASR 取走的样本喂完（有界：最多当前 backlog）。
    fn flush_ring(&self) {
        self.flush_ring_to(self.ring.write_pos());
    }

    /// 只喂到固定的写位置 `end_w`。流常开时写指针会继续前进，必须用快照上界，
    /// 否则 flush 会一直追新样本，把下一段 pre-roll 也喂给旧任务。
    fn flush_ring_to(&self, end_w: u64) {
        let asr = self.bound.load(Ordering::Acquire);
        let d = self.feed_fn.load(Ordering::Acquire);
        if asr == 0 || d == 0 {
            return;
        }
        let f: FeedFn = unsafe { std::mem::transmute::<usize, FeedFn>(d) };
        let mut buf = vec![0i16; 2048];
        loop {
            let window = self.ring.peek_window(&mut buf);
            if window.r >= end_w || window.n == 0 {
                break;
            }
            let limit = end_w.saturating_sub(window.r) as usize;
            let n = window.n.min(limit);
            if n == 0 {
                break;
            }
            let rc = unsafe { f(asr as *mut c_void, buf.as_ptr() as *const u8, n * 2) };
            if rc != 0 {
                self.counters
                    .rejected_bytes
                    .fetch_add((n * 2) as u64, Ordering::Relaxed);
                break;
            }
            let mut commit_window = window;
            commit_window.n = n;
            if !self.ring.commit_if_same(&commit_window) {
                break;
            }
            self.counters
                .fed_bytes
                .fetch_add((n * 2) as u64, Ordering::Relaxed);
            self.note_first_fed();
        }
    }

    fn set_defer_consume_impl(&self, on: bool) -> c_int {
        self.defer_consume.store(on, Ordering::Release);
        OK
    }

    fn set_active_impl(&self, on: bool) -> c_int {
        let was = self.feed_enabled.swap(on, Ordering::AcqRel);
        if was != on {
            // 只移动读指针，丢弃“暂停期间不该再送 ASR”的积压；不擦样本。
            // 后续 begin 的 seek_preroll 仍能把最近 N ms 回捞起来。
            self.ring.clear();
        }
        OK
    }

    fn set_error(&self, msg: &str) {
        if let Ok(mut e) = self.last_error.lock() {
            e.clear();
            e.push_str(msg);
        }
    }

    #[doc(hidden)]
    pub fn bind_for_test(&self, asr_raw: usize) {
        self.bound.store(asr_raw, Ordering::Release);
    }

    #[doc(hidden)]
    pub fn set_feed_for_test(&self, f: usize) {
        self.feed_fn.store(f, Ordering::Release);
    }

    pub fn set_active(&self, on: bool) -> c_int {
        self.set_active_impl(on)
    }

    /// provisional 等待：true 时暂停 drain 消费但保留 ring；false 恢复消费。
    pub fn set_defer_consume(&self, on: bool) -> c_int {
        self.set_defer_consume_impl(on)
    }

    /// 隐私边界：锁屏/隐藏时调用，禁止此前的音频进入后续 pre-roll。
    pub fn mark_preroll_floor(&self) -> c_int {
        self.ring.mark_floor();
        OK
    }

    /// 空闲裁剪：只保留最近 `keep_ms`，只在非录音/非收尾态有效。
    pub fn trim_idle(&self, keep_ms: c_int) -> c_int {
        if self.recording.load(Ordering::Acquire) || self.ending.load(Ordering::Acquire) {
            return ERR_INVALID_STATE;
        }
        let keep = keep_ms.clamp(0, self.cfg.ring_ms as c_int) as u64;
        self.ring.trim_to(keep * 16);
        OK
    }

    /// 真正挂起采集流：停 PipeWire、清 ring，下一次 begin 冷启动。
    ///
    /// 与 `set_active(0)` 不同：后者只停 ASR 消费，流和 ring 仍继续写。
    /// 这里用于“关闭实时采集”和锁屏等必须停止采麦的边界。
    pub fn suspend_idle(&self) -> c_int {
        if self.recording.load(Ordering::Acquire) || self.ending.load(Ordering::Acquire) {
            return ERR_INVALID_STATE;
        }
        self.suspended.store(true, Ordering::Release);
        self.stop_stream();
        self.ring.clear();
        self.ring.mark_floor();
        self.state.store(0, Ordering::Release);
        OK
    }

    pub fn resume_idle(&self) -> c_int {
        self.suspended.store(false, Ordering::Release);
        // 挂起期间没有写入；清一次读指针，避免恢复后误用陈旧窗口。
        self.ring.clear();
        OK
    }

    pub fn is_suspended(&self) -> bool {
        self.suspended.load(Ordering::Acquire)
    }

    /// 真正关闭 PipeWire 流。只用于 destroy/设备错误；正常 end 必须保持流常开。
    fn stop_stream(&self) {
        self.feed_generation.fetch_add(1, Ordering::AcqRel);
        *self.pinned_source.lock().unwrap_or_else(|e| e.into_inner()) = None;
        if let Some(mut b) = self
            .backend
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take()
        {
            b.stop();
        }
        self.stop_drain.store(true, Ordering::Release);
        // drain 线程可能仍在 sleep/peek；必须回收，否则反复 suspend/resume 会累积。
        if let Some(h) = self.drain.lock().unwrap_or_else(|e| e.into_inner()).take() {
            let _ = h.join();
        }
    }

    pub fn is_active(&self) -> bool {
        self.feed_enabled.load(Ordering::Acquire)
    }

    /// 开始一轮 provisional：以当前写位置为绝对起点，清掉上一轮语音命中。
    pub fn reset_voice_marker(&self) {
        self.ring.reset_voice_marker();
    }

    /// 仅诊断：原始 5 ms 能量起点，不受 VAD 门控影响；未检测到返回 -1。
    pub fn raw_onset_ms(&self) -> i32 {
        match self.ring.raw_onset_ms() {
            Some(ms) => ms.min(i32::MAX as u64) as i32,
            None => -1,
        }
    }

    /// 本轮 provisional 首个有效能量帧距起点的毫秒数；未检测到返回 -1。
    pub fn voice_onset_ms(&self) -> i32 {
        match self.ring.voice_onset_ms() {
            Some(ms) => ms.min(i32::MAX as u64) as i32,
            None => -1,
        }
    }

    /// 把读指针裁到首个能量帧起点。尚未检测到能量时返回 -1，读指针不变。
    pub fn trim_to_voice_onset(&self, lead_ms: i32) -> i32 {
        self.trim_to_voice_onset_gated(lead_ms, 0)
    }

    /// `lead_ms` 的前导段只有在能量达到 `threshold_rms` 时才保留；
    /// 否则从 onset 本身开始消费，避免把按键静音/底噪当作 pre-roll 上传。
    pub fn trim_to_voice_onset_gated(&self, lead_ms: i32, threshold_rms: i32) -> i32 {
        let lead = lead_ms.max(0) as u64;
        let threshold = threshold_rms.max(0) as f64;
        match self.ring.seek_voice_onset_gated(lead, threshold) {
            Some(_) => self.voice_onset_ms(),
            None => -1,
        }
    }

    /// 记录首帧真正进入 ring 的时刻；只记一次，之后是空检查。
    fn note_first_fed(&self) {
        let begin = *self
            .counters
            .begin_at
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if begin.is_none() {
            return;
        }
        let mut slot = self
            .counters
            .first_fed_at
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        if slot.is_none() {
            *slot = Some(Instant::now());
        }
    }

    /// `begin → 首帧进 ring` 的毫秒数；-1 表示本次还没喂进任何帧。
    fn first_fed_ms(&self) -> i64 {
        let begin = *self
            .counters
            .begin_at
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        let fed = *self
            .counters
            .first_fed_at
            .lock()
            .unwrap_or_else(|e| e.into_inner());
        match (begin, fed) {
            (Some(b), Some(f)) => f.saturating_duration_since(b).as_millis() as i64,
            _ => -1,
        }
    }

    pub fn stats_json(&self) -> String {
        let first_fed_ms = self.first_fed_ms();
        let fill_ms = self.ring.available() / 16;
        let state = match self.state.load(Ordering::Acquire) {
            1 => "running",
            _ => "idle",
        };
        let err = self
            .last_error
            .lock()
            .map(|e| e.clone())
            .unwrap_or_default();
        let diag = format!(
            "\"diag\":{{\"rc_err\":{},\"zero_out\":{},\"clipped\":{},\"cb\":{},\"frames_in\":{},\"frames_max\":{}}}",
            self.counters.diag_rc_err.load(Ordering::Relaxed),
            self.counters.diag_zero.load(Ordering::Relaxed),
            self.counters.diag_clip.load(Ordering::Relaxed),
            self.counters.diag_cb.load(Ordering::Relaxed),
            self.counters.diag_frames_in.load(Ordering::Relaxed),
            self.counters.diag_frames_max.load(Ordering::Relaxed),
        );
        let vad = format!(
            "\"vad\":{{\"state\":{},\"prob_milli\":{},\"windows\":{},\"errors\":{},\"last_onset_ms\":{},\"infer_us_max\":{},\"fast_gate_onsets\":{},\"fallback\":{}}}",
            self.counters.vad_state.load(Ordering::Relaxed),
            self.counters.vad_prob_milli.load(Ordering::Relaxed),
            self.counters.vad_windows.load(Ordering::Relaxed),
            self.counters.vad_errors.load(Ordering::Relaxed),
            self.counters.vad_last_onset_ms.load(Ordering::Relaxed),
            self.counters.vad_infer_us_max.load(Ordering::Relaxed),
            self.counters.vad_fallback.load(Ordering::Relaxed),
            // fallback 是旧版 stats 字段名，实际表示快速能量门先于模型确认的起点数。
            self.counters.vad_fallback.load(Ordering::Relaxed),
        );
        format!(
            "{{\"ring_fill_ms\":{},\"preroll_ms\":{},\"preroll_floor_rms\":{},\
             \"preroll_threshold_rms\":{},\"preroll_voice_gap_ms\":{},\
             \"preroll_voiced_blocks\":{},\"tail_actual_ms\":{},\"tail_early_cuts\":{},\
             \"fed_bytes\":{},\"rejected_bytes\":{},\"first_fed_ms\":{first_fed_ms},\
             \"dropped_bytes\":{},\"xruns\":{},\"active\":{},\"feed_active\":{},\"write_active\":{},\
             \"stream_state\":\"{}\",\"suspended\":{},\
             \"neg_rate\":{},\"neg_channels\":{},\"resampler\":\"{}\",\"task\":\"{}\",\
             \"last_error\":\"{}\",{},{}}}",
            fill_ms,
            self.counters.preroll_ms.load(Ordering::Relaxed),
            self.counters.preroll_floor_rms.load(Ordering::Relaxed),
            self.counters.preroll_threshold_rms.load(Ordering::Relaxed),
            self.counters.preroll_voice_gap_ms.load(Ordering::Relaxed),
            self.counters.preroll_voiced_blocks.load(Ordering::Relaxed),
            self.counters.tail_actual_ms.load(Ordering::Relaxed),
            self.counters.tail_early_cuts.load(Ordering::Relaxed),
            self.counters.fed_bytes.load(Ordering::Relaxed),
            self.counters.rejected_bytes.load(Ordering::Relaxed),
            self.counters.dropped_bytes.load(Ordering::Relaxed),
            self.counters.xruns.load(Ordering::Relaxed),
            self.feed_enabled.load(Ordering::Relaxed) as u8,
            self.feed_enabled.load(Ordering::Relaxed) as u8,
            self.active.load(Ordering::Relaxed) as u8,
            state,
            self.suspended.load(Ordering::Relaxed) as u8,
            self.neg_rate.load(Ordering::Relaxed),
            self.neg_channels.load(Ordering::Relaxed),
            match self.cfg.resampler {
                ResamplerKind::Sw => "sw",
                ResamplerKind::Pw => "pw",
            },
            self.task.lock().map(|t| t.clone()).unwrap_or_default(),
            err.replace('"', "'"),
            diag,
            vad,
        )
    }
}

/// 解析 pre-roll：按 64 ms 网格保留“结束点靠近按键”的连续语音后缀。
///
/// 旧实现只做 `has_voice` 二值门控：全静音发 0，否则整段 256 ms 全发。
/// 现在改成自适应裁切——前导静音会被裁掉，孤立的上一句尾巴也会被拒绝。
/// 这不是为了减少字节数，而是为了避免把无语音上下文和上一句尾音带进当前句。
fn clamp_preroll_to_last_end(s: &Capture, preroll: u64) -> u64 {
    // 上一段已经 flush 到的样本位置是硬边界。若本次 pre-roll 会跨过它，
    // 把回捞长度压到“上次终点到现在”，避免把上一句尾巴重新送进新任务，
    // 表现为新句开头又出现上一句。
    let last = s.last_end_w.load(Ordering::Acquire);
    let write = s.ring.write_pos();
    if last > 0 && last < write {
        let since = write - last;
        if since < preroll {
            return since;
        }
    }
    preroll
}

fn seek_preroll_gated(s: &Capture, preroll: u64) {
    let preroll = clamp_preroll_to_last_end(s, preroll);
    let selection = s.ring.select_preroll(preroll);
    s.ring.seek_preroll(selection.samples);
    s.counters
        .preroll_ms
        .store(s.ring.available() / 16, Ordering::Relaxed);
    s.counters
        .preroll_floor_rms
        .store(selection.floor_rms.round() as u64, Ordering::Relaxed);
    s.counters
        .preroll_threshold_rms
        .store(selection.threshold_rms.round() as u64, Ordering::Relaxed);
    s.counters.preroll_voice_gap_ms.store(
        if selection.last_voice_gap_ms == u32::MAX {
            0
        } else {
            selection.last_voice_gap_ms as u64
        },
        Ordering::Relaxed,
    );
    s.counters
        .preroll_voiced_blocks
        .store(selection.voiced_blocks as u64, Ordering::Relaxed);
}

/// `begin` 需要 `Arc<Capture>` 以便交给 drain 线程，所以它是自由函数而不是方法。
fn begin_impl(arc: &Arc<Capture>, task: &str, trim: Option<(u32, u32)>, exact_preroll: bool) -> c_int {
    let s: &Capture = arc;
    let (preroll_ms, tail_ms) = trim.unwrap_or((s.cfg.preroll_ms, s.cfg.tail_ms));
    if s.recording.load(Ordering::Acquire) {
        return ERR_INVALID_STATE;
    }
    if s.bound.load(Ordering::Acquire) == 0 {
        return ERR_INVALID_STATE;
    }
    if s.cfg.resampler != ResamplerKind::Sw {
        return ERR_INVALID_CONFIG;
    }

    // 显式挂起后的首次 begin 走冷启动：清掉旧窗口，重新开麦。
    if s.suspended.swap(false, Ordering::AcqRel) {
        s.ring.clear();
    }

    // 每次 begin 重新锚定“采集启动 → 首帧可用”的计时起点。
    *s.counters
        .begin_at
        .lock()
        .unwrap_or_else(|e| e.into_inner()) = Some(Instant::now());
    *s.counters
        .first_fed_at
        .lock()
        .unwrap_or_else(|e| e.into_inner()) = None;

    // 1. 解析喂帧入口。必须在开麦之前——开了麦却没人消费，ring 立刻绕圈。
    let feed = resolve_feed_fn();
    if feed == 0 {
        s.set_error("链上没有 qwen_asr_feed_pcm（ASR 库未加载或版本不匹配）");
        return ERR_ABI_MISMATCH;
    }
    s.feed_fn.store(feed, Ordering::Release);

    // 只有确定能进入 begin 才改会话 trim；失败不污染当前会话。
    s.session_preroll_ms
        .store(preroll_ms as u64, Ordering::Release);
    s.session_tail_ms.store(tail_ms as u64, Ordering::Release);

    if let Ok(mut t) = s.task.lock() {
        *t = if task.is_empty() {
            "default".to_string()
        } else {
            task.chars().take(63).collect()
        };
    }
    s.set_error("");

    // 上一次 end 的 tail 还没收完时，begin 可以接管同一条 PipeWire 流：
    // 取消收尾线程、清 ring、复用现有 drain/backend，不重新开麦。
    // 这是快速重按第二段开头不丢的关键；真正的热窗口上限由 tail_ms 决定。
    if s.ending.load(Ordering::Acquire) {
        let _gate = s.end_gate.lock().unwrap_or_else(|e| e.into_inner());
        if s.ending.load(Ordering::Acquire) {
            let has_backend = s
                .backend
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .is_some();
            let has_drain = s.drain.lock().unwrap_or_else(|e| e.into_inner()).is_some();
            if has_backend && has_drain {
                s.end_generation.fetch_add(1, Ordering::AcqRel);
                s.ending.store(false, Ordering::Release);
                if let Some(h) = s
                    .end_thread
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .take()
                {
                    // 收尾线程会在 sleep 结束后看到代际变化并退出；这里不 join，
                    // 否则又把 UI 拉回 tail_ms 的阻塞。
                    drop(h);
                }
                s.feed_generation.fetch_add(1, Ordering::AcqRel);
                s.feed_enabled.store(true, Ordering::Release);
                s.recording.store(true, Ordering::Release);
                s.stop_drain.store(false, Ordering::Release);
                // 不清 ring：pre-roll 本来就要把按下前（或上一段尾巴附近）的
                // 音频带上。清掉会让“pending 段 start→stop”变成空会话。
                let preroll = clamp_preroll_to_last_end(
                    s,
                    s.session_preroll_ms.load(Ordering::Acquire) * 16,
                );
                if exact_preroll {
                    s.ring.seek_preroll(preroll);
                } else {
                    seek_preroll_gated(s, preroll);
                }
                s.state.store(1, Ordering::Release);
                return OK;
            }
            // 收尾线程已经把流停掉：取消残余状态，走正常重开路径。
            s.end_generation.fetch_add(1, Ordering::AcqRel);
            s.ending.store(false, Ordering::Release);
            if let Some(h) = s
                .end_thread
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .take()
            {
                drop(h);
            }
        }
    } else {
        s.finish_ending();
    }

    // 流已经常开：end 不再 stop backend。下一次 begin 直接复用同一条流，
    // 只重置 feed 代际、seek pre-roll、重起 drain。
    let mut reusable = {
        let b = s.backend.lock().unwrap_or_else(|e| e.into_inner());
        match b.as_ref() {
            Some(x) => x.state() != 4 && !x.target_lost(),
            None => false,
        }
    };
    // 默认源在两次按键之间被切换时，旧流仍钉在旧节点。这里主动重开，
    // 而不是等设备报错；只在默认源确实变化时付出一次冷启动成本。
    if reusable {
        let pinned = s
            .pinned_source
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone();
        if source_changed(pinned.as_deref(), default_source_target().as_deref()) {
            s.stop_stream();
            s.ring.clear();
            s.ring.mark_floor();
            reusable = false;
        }
    }
    if reusable {
        s.feed_generation.fetch_add(1, Ordering::AcqRel);
        s.feed_enabled.store(true, Ordering::Release);
        s.recording.store(true, Ordering::Release);
        let preroll = clamp_preroll_to_last_end(
            s,
            s.session_preroll_ms.load(Ordering::Acquire) * 16,
        );
        if exact_preroll {
            s.ring.seek_preroll(preroll);
        } else {
            seek_preroll_gated(s, preroll);
        }
        s.state.store(1, Ordering::Release);
        return start_drain_thread(arc);
    }
    // 复用失败：把死流清掉，走冷启动重开。
    if let Some(mut b) = s.backend.lock().unwrap_or_else(|e| e.into_inner()).take() {
        b.stop();
    }

    // 2. 开麦。按下时解析当前默认源并钉住它：跟随默认源会让设备拔插被 PipeWire
    // 静默转接，流状态不报错，1014 永远触发不了。
    let name = format!("qwen-capture-{}", std::process::id());
    let target = default_source_target();
    let mut backend = match pw::Resampler::start(
        &name,
        target.as_deref(),
        s.ring.clone(),
        s.active.clone(),
        s.counters.dropped_bytes.clone(),
        s.counters.xruns.clone(),
        s.counters.diag_rc_err.clone(),
        s.counters.diag_zero.clone(),
        s.counters.diag_clip.clone(),
        s.counters.diag_frames_in.clone(),
        s.counters.diag_cb.clone(),
        s.counters.diag_frames_max.clone(),
    ) {
        Ok(b) => b,
        Err(msg) => {
            s.set_error(&msg);
            s.state.store(0, Ordering::Release);
            // PipeWire 的权限拒绝（无音频设备/无会话权限）单独归 2002，
            // 其余开流失败仍是 2001，便于 UI 给不同的引导文案。
            let low = msg.to_ascii_lowercase();
            if low.contains("permission") || low.contains("denied") || low.contains("eacces") {
                return ERR_CAPTURE_PERMISSION_DENIED;
            }
            return ERR_CAPTURE_UNAVAILABLE;
        }
    };

    // 3. 等格式协商（param_changed 在 RT 线程填 rate）。
    let Some(rate) = backend.wait_negociated(300) else {
        s.set_error(&format!(
            "300ms 内没拿到协商采样率（state={}）",
            pw::running_state_name(backend.state())
        ));
        backend.stop();
        return ERR_CAPTURE_UNAVAILABLE;
    };
    s.neg_rate.store(rate as u64, Ordering::Release);
    s.neg_channels
        .store(backend.neg_channels() as u64, Ordering::Release);

    // 4. 定位 pre-roll（只前不退；冷启动能捞多少捞多少）。
    let preroll = s.session_preroll_ms.load(Ordering::Acquire) * 16;
    seek_preroll_gated(s, preroll);

    s.state.store(1, Ordering::Release);
    *s.pinned_source.lock().unwrap_or_else(|e| e.into_inner()) = target.clone();
    *s.backend.lock().unwrap_or_else(|e| e.into_inner()) = Some(backend);
    s.feed_enabled.store(true, Ordering::Release);
    s.recording.store(true, Ordering::Release);

    // 5. 起 drain 线程。
    start_drain_thread(arc)
}

fn start_drain_thread(arc: &Arc<Capture>) -> c_int {
    let s: &Capture = arc;
    s.stop_drain.store(false, Ordering::Release);
    let me = arc.clone();
    let stop = s.stop_drain.clone();
    match std::thread::Builder::new()
        .name("qwen-capture-drain".into())
        .spawn(move || drain_loop(me, stop))
    {
        Ok(h) => {
            *s.drain.lock().unwrap_or_else(|e| e.into_inner()) = Some(h);
            OK
        }
        Err(e) => {
            // 线程起不来就没人消费：必须马上关麦回滚，不能留“麦开着、没人收”的状态。
            s.set_error(&format!("drain 线程创建失败：{e}"));
            s.stop_drain.store(true, Ordering::Release);
            if let Some(mut b) = s.backend.lock().unwrap_or_else(|x| x.into_inner()).take() {
                b.stop();
            }
            s.recording.store(false, Ordering::Release);
            s.state.store(0, Ordering::Release);
            ERR_CAPTURE_UNAVAILABLE
        }
    }
}

pub enum PumpOutcome {
    Fed(usize),
    Rejected { rc: c_int, samples: usize },
    RingEmpty,
    NoTarget,
}

/* --------------------------------------------------------------- drain 线程 */

type FeedFn = unsafe extern "C" fn(*mut c_void, *const u8, usize) -> c_int;
type DispatchFn = unsafe extern "C" fn(*mut c_void, *const c_char, usize) -> c_int;

extern "C" {
    fn dlsym(handle: *mut c_void, symbol: *const u8) -> *mut c_void;
}

/// `RTLD_DEFAULT` 在 glibc 上就是空指针。
fn resolve_dispatch_fn() -> usize {
    let sym = b"qwen_asr_dispatch\0";
    unsafe { dlsym(std::ptr::null_mut(), sym.as_ptr()) as usize }
}

fn resolve_feed_fn() -> usize {
    let sym = b"qwen_asr_feed_pcm\0";
    unsafe { dlsym(std::ptr::null_mut(), sym.as_ptr()) as usize }
}

/// Silero V6 旁路线程：512-hop 单窗，只发布“模型确认的起点”。
///
/// 关键约束：
/// 1. 不在 RT 回调里推理；只读 ring 的绝对快照，不推进读指针。
/// 2. 每轮 provisional 从 epoch 重新对齐，state 清零，context 取按下前 64 样本；
///    这样不会因线程调度落后而漏掉按下后的第一个 512 窗口。
/// 3. 单窗、无滑窗：第一窗就足够判断按键声/短清辅音；不做双窗，避免 +32 ms。
fn vad_loop(
    ring: Arc<Ring>,
    recording: Arc<AtomicBool>,
    counters: Arc<Counters>,
    stop: Arc<AtomicBool>,
) {
    let mut backoff_ms = 500u64;
    'vad: loop {
        if stop.load(Ordering::Relaxed) {
            return;
        }
        let mut model = match vad::SileroVad::load(VAD_THRESHOLD) {
            Ok(m) => {
                backoff_ms = 500;
                m
            }
            Err(msg) => {
                counters.vad_state.store(0, Ordering::Relaxed);
                counters.vad_errors.fetch_add(1, Ordering::Relaxed);
                ring.set_raw_onset_enabled(true);
                eprintln!("voice-capture: VAD 加载失败，回退原始能量门并退避重试：{msg}");
                std::thread::sleep(Duration::from_millis(backoff_ms));
                backoff_ms = (backoff_ms * 2).min(8_000);
                continue 'vad;
            }
        };
        counters.vad_state.store(2, Ordering::Relaxed);
        // VAD 就绪后，原始 RMS/peak 不再直接拉起任务；模型只做否决。
        ring.set_raw_onset_enabled(false);

        let mut last_epoch = u64::MAX;
        let mut cursor = 0u64;
        let mut onset_sent = false;
        let mut loud_run = 0u32;
        let mut loud_start = 0u64;

        loop {
            if stop.load(Ordering::Relaxed) {
                return;
            }
            if !recording.load(Ordering::Acquire) {
                std::thread::sleep(Duration::from_millis(5));
                continue;
            }

            let epoch = ring.voice_epoch_samples();
            if epoch != last_epoch {
                last_epoch = epoch;
                cursor = epoch;
                onset_sent = false;
                loud_run = 0;
                loud_start = epoch;
                let ctx_pcm = ring.copy_abs_maybe(
                    epoch.saturating_sub(vad::CONTEXT_SAMPLES as u64),
                    vad::CONTEXT_SAMPLES,
                );
                let mut ctx = [0.0f32; vad::CONTEXT_SAMPLES];
                for (i, &s) in ctx_pcm.iter().enumerate() {
                    ctx[i] = s as f32 / 32768.0;
                }
                model.reset_with_context(&ctx);
            }

            if onset_sent {
                std::thread::sleep(Duration::from_millis(5));
                continue;
            }

            let w = ring.write_pos();
            let mut processed = 0u32;
            while cursor + vad::FRAME_SAMPLES as u64 <= w && processed < 4 {
                let frame = ring.copy_abs_maybe(cursor, vad::FRAME_SAMPLES);
                if frame.len() != vad::FRAME_SAMPLES {
                    break;
                }

                // 先做 64 ms 持续能量门：它只决定“何时拉起 run-task”，
                // 不替代 Silero。这样首字不用等模型 300–600 ms 的确认，
                // 同时 5 ms 按键声也不会因为单帧峰值而误开任务。
                let sum: f64 = frame.iter().map(|&x| (x as f64) * (x as f64)).sum();
                let rms = (sum / frame.len() as f64).sqrt();
                let peak = frame
                    .iter()
                    .map(|&x| x.unsigned_abs() as f64)
                    .fold(0.0, f64::max);
                if rms >= VAD_FAST_GATE_RMS || peak >= VAD_FAST_GATE_PEAK {
                    if loud_run == 0 {
                        loud_start = cursor;
                    }
                    loud_run += 1;
                    if loud_run >= VAD_FAST_GATE_FRAMES {
                        if ring.publish_vad_onset(loud_start) {
                            counters.vad_fallback.fetch_add(1, Ordering::Relaxed);
                            let ms =
                                loud_start.saturating_sub(epoch) * 1000 / ring::SAMPLE_RATE;
                            counters.vad_last_onset_ms.store(ms, Ordering::Relaxed);
                        }
                        onset_sent = true;
                        break;
                    }
                } else {
                    loud_run = 0;
                }

                let t0 = Instant::now();
                let prob = match model.infer(&frame) {
                    Ok(p) => p,
                    Err(msg) => {
                        counters.vad_state.store(0, Ordering::Relaxed);
                        counters.vad_errors.fetch_add(1, Ordering::Relaxed);
                        ring.set_raw_onset_enabled(true);
                        eprintln!("voice-capture: VAD 推理失败，回退原始能量门并退避重试：{msg}");
                        std::thread::sleep(Duration::from_millis(backoff_ms));
                        backoff_ms = (backoff_ms * 2).min(8_000);
                        continue 'vad;
                    }
                };
            let us = t0.elapsed().as_micros() as u64;
            counters.vad_infer_us_max.fetch_max(us, Ordering::Relaxed);
            counters.vad_windows.fetch_add(1, Ordering::Relaxed);
            counters
                .vad_prob_milli
                .store((prob.clamp(0.0, 1.0) * 1000.0) as u64, Ordering::Relaxed);

            if prob >= model.threshold() {
                // 若原始门已经抢先把 onset 置位，模型不应覆盖；本段只保留一个
                // 起点，避免 VAD 把一个更晚的窗口再写进去。
                let published = ring.publish_vad_onset(cursor);
                if published {
                    let ms = cursor.saturating_sub(epoch) * 1000 / ring::SAMPLE_RATE;
                    counters.vad_last_onset_ms.store(ms, Ordering::Relaxed);
                }
                onset_sent = true;
                break;
            }

            cursor += vad::FRAME_SAMPLES as u64;
            processed += 1;
        }
        if processed == 0 {
            std::thread::sleep(Duration::from_millis(5));
        } else if !onset_sent {
            // 一批最多 4 个 32 ms 窗；跑完让出 CPU，避免 VAD 线程空转抢核。
            std::thread::sleep(Duration::from_millis(1));
        }
        }
    }
}

fn drain_loop(cap: Arc<Capture>, stop: Arc<AtomicBool>) {
    let feed: FeedFn = {
        let raw = cap.feed_fn.load(Ordering::Acquire);
        if raw == 0 {
            return;
        }
        unsafe { std::mem::transmute::<usize, FeedFn>(raw) }
    };
    let mut buf = vec![0i16; DRAIN_CHUNK];
    // 不攒整块：soxr 的输出天然按 ~490 样本成簇（48k→16k HQ，见开发指导 §10.4），
    // 攒到 128 ms 反而白添最多一个帧长的时延。残留由 ASR 侧跨调用累积。
    let mut started = std::time::Instant::now();
    let deadline_ms = cap.cfg.ring_ms as u64;
    let mut first_fed = false;
    let mut last_fed_at = std::time::Instant::now();
    let mut last_rc: c_int = 0;
    let mut stop_stream = false;
    let mut feed_generation = cap.feed_generation.load(Ordering::Acquire);
    let mut deferred = false;

    loop {
        if stop.load(Ordering::Relaxed) || cap.stop_drain.load(Ordering::Relaxed) {
            break;
        }
        // provisional 的能量门：ASR 还没有 run-task，drain 不能拿 1003 反复
        // 撞门，也不能让“begin 后无成功 feed”的看门狗把采集关掉。这里只暂停，
        // ring 仍由 RT 线程继续写，提交后再从 onset 位置正常消费。
        if cap.defer_consume.load(Ordering::Acquire) {
            if !deferred {
                deferred = true;
                started = std::time::Instant::now();
                last_fed_at = std::time::Instant::now();
            }
            std::thread::sleep(std::time::Duration::from_millis(DRAIN_IDLE_MS));
            continue;
        }
        if deferred {
            deferred = false;
            started = std::time::Instant::now();
            last_fed_at = std::time::Instant::now();
        }
        // begin 接管收尾窗口后 bound 会换成新句柄；必须每轮重读，
        // 否则 route/热接管只改了原子变量，drain 仍喂旧 ASR。
        let current_gen = cap.feed_generation.load(Ordering::Acquire);
        if current_gen != feed_generation {
            feed_generation = current_gen;
            first_fed = false;
            started = std::time::Instant::now();
            last_fed_at = std::time::Instant::now();
        }
        // 焦点/锁屏只停消费，不停写入。ring 继续累积最近音频，供下一次
        // begin 的 seek_preroll 使用；暂停期的积压已由 set_active 跳过。
        if !cap.feed_enabled.load(Ordering::Acquire) {
            std::thread::sleep(std::time::Duration::from_millis(DRAIN_IDLE_MS));
            continue;
        }
        let asr = cap.bound.load(Ordering::Acquire) as *mut c_void;
        if asr.is_null() {
            std::thread::sleep(std::time::Duration::from_millis(DRAIN_IDLE_MS));
            continue;
        }
        // 设备被拔掉/蓝牙断链：PW 把流打成 ERROR，此刻再喂就是喂一潭死水。
        // 采集层主动通知 ASR 收尾（cancel + reason），由 ASR 记 1014 并推失败快照。
        let stream_err = {
            let b = cap.backend.lock().unwrap_or_else(|e| e.into_inner());
            b.as_ref()
                .map(|x| x.state() == 4 || x.target_lost())
                .unwrap_or(false)
        };
        if stream_err {
            cap.set_error("采集流进入 ERROR 或目标节点消失（设备掉线或断链）");
            cap.active.store(false, Ordering::Release);
            cap.feed_enabled.store(false, Ordering::Release);
            stop_stream = true;
            let d = resolve_dispatch_fn();
            if d != 0 && !asr.is_null() {
                let f: DispatchFn = unsafe { std::mem::transmute::<usize, DispatchFn>(d) };
                let json = br#"{"cmd":"cancel","reason":"capture_lost"}"#;
                unsafe { f(asr, json.as_ptr() as *const c_char, json.len()) };
            }
            cap.stop_drain.store(true, Ordering::Release);
            break;
        }
        let window = cap.ring.peek_window(&mut buf);
        let n = window.n;
        if n == 0 {
            if first_fed && last_fed_at.elapsed().as_millis() as u64 >= CAPTURE_STALL_MS {
                // 已经成功喂过帧，却连续 1.2 s 没有新 buffer：设备掉线/流被暂停。
                cap.set_error("采集流连续 1.2 s 无新帧，判定设备掉线");
                cap.active.store(false, Ordering::Release);
                cap.feed_enabled.store(false, Ordering::Release);
                stop_stream = true;
                let d = resolve_dispatch_fn();
                if d != 0 && !asr.is_null() {
                    let f: DispatchFn = unsafe { std::mem::transmute::<usize, DispatchFn>(d) };
                    let json = br#"{"cmd":"cancel","reason":"capture_lost"}"#;
                    unsafe { f(asr, json.as_ptr() as *const c_char, json.len()) };
                }
                cap.stop_drain.store(true, Ordering::Release);
                break;
            }
            // 起麦后一直没成功喂帧：任务没起来（UI 漏发 start），ring 会绕圈把
            // pre-roll 冲掉，必须主动止损。
            if !first_fed && started.elapsed().as_millis() as u64 > deadline_ms {
                cap.set_error(&format!(
                    "begin 后 {deadline_ms}ms 无成功喂帧（last_rc={last_rc}），自动关麦"
                ));
                cap.active.store(false, Ordering::Release);
                cap.feed_enabled.store(false, Ordering::Release);
                stop_stream = true;
                // 一帧都没喂进去也要通知 ASR 收尾，否则 UI 只看到租约到期，不知道是设备问题。
                let d = resolve_dispatch_fn();
                if d != 0 && !asr.is_null() {
                    let f: DispatchFn = unsafe { std::mem::transmute::<usize, DispatchFn>(d) };
                    let json = br#"{"cmd":"cancel","reason":"capture_lost"}"#;
                    unsafe { f(asr, json.as_ptr() as *const c_char, json.len()) };
                }
                cap.stop_drain.store(true, Ordering::Release);
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(DRAIN_IDLE_MS));
            continue;
        }

        let rc = unsafe { feed(asr, buf.as_ptr() as *const u8, n * 2) };
        if rc == 0 {
            if !cap.ring.commit_if_same(&window) {
                // 控制线程在 feed 期间重定位了读指针：这帧已经送出，但不能再
                // 用旧窗口推进 r；让下一轮从新窗口重新开始。
                continue;
            }
            cap.counters
                .fed_bytes
                .fetch_add((n * 2) as u64, Ordering::Relaxed);
            // 与 flush_ring_to 对齐：实时 drain 成功喂帧也要记下首帧时刻，
            // 否则 capture_stats.first_fed_ms 在生产路径恒为 -1。
            cap.note_first_fed();
            first_fed = true;
            last_fed_at = std::time::Instant::now();
        } else {
            last_rc = rc;
            cap.counters
                .rejected_bytes
                .fetch_add((n * 2) as u64, Ordering::Relaxed);
            // 1003 = 已喂过帧后任务结束；1012 = 租约到期 ASR 自毁；1014 = 采集侧异常。
            // 三种都是"再喂也没意义"，直接止损关麦。例外：end tail 期间或
            // begin 刚接管、新句柄尚未 start 时，1003 是正常等待，不能关麦。
            if first_fed && matches!(rc, 1003 | 1012 | 1014) {
                if cap.ending.load(Ordering::Acquire) {
                    std::thread::sleep(std::time::Duration::from_millis(DRAIN_BACKOFF_MS));
                    continue;
                }
                cap.set_error(&format!("feed_pcm 返回 {rc}，任务已结束，自动关麦"));
                cap.active.store(false, Ordering::Release);
                cap.stop_drain.store(true, Ordering::Release);
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(DRAIN_BACKOFF_MS));
        }
    }

    // 收尾顺序：先钉住本次可喂的终点，再按需停流，最后有界 flush。
    // 正常松键不停流、不清 ring：保持热态，后续 begin 直接 seek_preroll。
    if cap.recording.swap(false, Ordering::AcqRel) {
        let end_w = cap.ring.write_pos();
        if stop_stream {
            if let Some(mut b) = cap.backend.lock().unwrap_or_else(|e| e.into_inner()).take() {
                b.stop();
            }
        }
        cap.flush_ring_to(end_w);
        cap.state.store(0, Ordering::Release);
    }
}

/* --------------------------------------------------------------- C ABI */

/// 不透明句柄。布局对 C 侧不可见，只按指针传递。
#[allow(non_camel_case_types)]
#[repr(C)]
pub struct qwen_capture {
    inner: Arc<Capture>,
}

fn handle<'a>(p: *mut qwen_capture) -> Option<&'a qwen_capture> {
    if p.is_null() {
        None
    } else {
        Some(unsafe { &*p })
    }
}

fn guard<F: FnOnce() -> c_int>(f: F) -> c_int {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(rc) => rc,
        Err(_) => ERR_INTERNAL,
    }
}

/// 运行时 ABI 版本（与 `QWEN_CAPTURE_ABI_VERSION` 宏同值）。
#[no_mangle]
pub extern "C" fn qwen_capture_abi_version() -> c_int {
    4
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_create(
    cfg_json: *const c_char,
    out: *mut *mut qwen_capture,
) -> c_int {
    guard(|| {
        if out.is_null() {
            return ERR_INVALID_HANDLE;
        }
        unsafe { *out = std::ptr::null_mut() };
        let text = if cfg_json.is_null() {
            None
        } else {
            match CStr::from_ptr(cfg_json).to_str() {
                Ok(s) => Some(s),
                Err(_) => return ERR_INVALID_CONFIG,
            }
        };
        let cfg = match Cfg::parse(text) {
            Ok(c) => c,
            Err(_) => return ERR_INVALID_CONFIG,
        };
        let inner = Arc::new(Capture::new(cfg));
        inner.start_vad();
        let boxed = Box::new(qwen_capture { inner });
        unsafe { *out = Box::into_raw(boxed) };
        OK
    })
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_destroy(cap: *mut qwen_capture) {
    if cap.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        let boxed = unsafe { Box::from_raw(cap) };
        boxed.inner.stop_vad();
        let _ = Capture::end_impl(&boxed.inner);
        boxed.inner.finish_ending();
        boxed.inner.stop_stream();
        drop(boxed);
    }));
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_bind(cap: *mut qwen_capture, asr: *mut c_void) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        if asr.is_null() {
            return ERR_INVALID_HANDLE;
        }
        if h.inner.recording.load(Ordering::Acquire) {
            // 录音中换绑一律拒绝：隐式重开会让宿主以为无缝，实际丢 200ms + pre-roll。
            return ERR_INVALID_STATE;
        }
        h.inner.bound.store(asr as usize, Ordering::Release);
        OK
    })
}

/// 只在两次都拿得到默认源、且稳定目标名确实不同的时候重开流。
/// 探测失败（None）不重开，避免把一次 wpctl/pactl 抖动变成用户可感知的冷启动。
fn source_changed(pinned: Option<&str>, current: Option<&str>) -> bool {
    matches!((pinned, current), (Some(old), Some(cur)) if old != cur)
}

/// 解析 `wpctl inspect` 输出中的 `node.name`。
///
/// `target.object` 接受节点名或 `object.serial`，不接受 `wpctl` 首行打印的
/// PipeWire global id；把 `111` 这类 id 传进去会导致目标解析失败，并被会话
/// 管理器静默回退到其他 monitor 源。
fn parse_wpctl_node_name(text: &str) -> Option<String> {
    for line in text.lines() {
        let Some((raw_key, raw_value)) = line.split_once('=') else {
            continue;
        };
        let key = raw_key.trim().trim_start_matches('*').trim();
        if key != "node.name" {
            continue;
        }
        let value = raw_value.trim().trim_matches('"').trim();
        if !value.is_empty() {
            return Some(value.to_string());
        }
    }
    None
}

fn default_source_from_wpctl() -> Option<String> {
    let out = std::process::Command::new("wpctl")
        .args(["inspect", "@DEFAULT_AUDIO_SOURCE@"])
        .output()
        .ok()?;
    if !out.status.success() {
        return None;
    }
    parse_wpctl_node_name(&String::from_utf8_lossy(&out.stdout))
}

fn default_source_from_pactl() -> Option<String> {
    let out = std::process::Command::new("pactl")
        .arg("get-default-source")
        .output()
        .ok()?;
    if !out.status.success() {
        return None;
    }
    let name = String::from_utf8_lossy(&out.stdout).trim().to_string();
    (!name.is_empty()).then_some(name)
}

/// 取当前默认源的稳定目标名；探测失败返回 None，调用方不因此重开流。
fn default_source_target() -> Option<String> {
    default_source_from_wpctl().or_else(default_source_from_pactl)
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_route(cap: *mut qwen_capture, asr: *mut c_void) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        if asr.is_null() {
            return ERR_INVALID_HANDLE;
        }
        // 录音中允许切换；调用方负责旧句柄生命周期，至少保留到 end。
        h.inner.bound.store(asr as usize, Ordering::Release);
        // 新句柄可能还没 start：让 drain 重置 first_fed，1003 只等待、不关麦。
        h.inner.feed_generation.fetch_add(1, Ordering::AcqRel);
        OK
    })
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_begin(cap: *mut qwen_capture, task: *const c_char) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        let t = if task.is_null() {
            String::new()
        } else {
            match CStr::from_ptr(task).to_str() {
                Ok(s) => s.to_string(),
                Err(_) => return ERR_INVALID_CONFIG,
            }
        };
        begin_impl(&h.inner, &t, None, false)
    })
}

/// 带 per-session trim 的 begin。`preroll_ms`/`tail_ms` 传 -1 表示用全局配置；
/// 快速重按传 0/0：旧 tail 与新 pre-roll 都按 release/press 截断，不做桥接。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_begin_ex(
    cap: *mut qwen_capture,
    task: *const c_char,
    preroll_ms: c_int,
    tail_ms: c_int,
) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        let t = if task.is_null() {
            String::new()
        } else {
            match CStr::from_ptr(task).to_str() {
                Ok(s) => s.to_string(),
                Err(_) => return ERR_INVALID_CONFIG,
            }
        };
        let p = if preroll_ms < 0 {
            h.inner.cfg.preroll_ms
        } else {
            ((preroll_ms as u32) / 64) * 64
        };
        let tl = if tail_ms < 0 {
            h.inner.cfg.tail_ms
        } else {
            (((tail_ms as u32) / 32) * 32).min(640)
        };
        begin_impl(&h.inner, &t, Some((p, tl)), false)
    })
}

/// 精确 pre-roll 的 begin：不做 64 ms 网格对齐，也不做语音门控裁切。
/// 只用于快速重按的第二段——切点已经由 release/press 事件钉死，
/// 再按 64 ms 取整会把切点提前或推后，重新引入重复/吞字。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_begin_exact(
    cap: *mut qwen_capture,
    task: *const c_char,
    preroll_ms: c_int,
    tail_ms: c_int,
) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        let t = if task.is_null() {
            String::new()
        } else {
            match CStr::from_ptr(task).to_str() {
                Ok(s) => s.to_string(),
                Err(_) => return ERR_INVALID_CONFIG,
            }
        };
        let p = preroll_ms.max(0) as u32;
        let tl = tail_ms.max(0) as u32;
        begin_impl(&h.inner, &t, Some((p, tl)), true)
    })
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_end(cap: *mut qwen_capture) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => Capture::end_impl(&h.inner),
    })
}

/// 异步结束：tail 由独立线程完成，立即返回；调用方用 `qwen_capture_is_ending`
/// 判断真正关麦是否完成。新 `begin` 可以在 tail 窗口内接管同一条流。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_end_async(cap: *mut qwen_capture) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => Capture::end_async_impl(&h.inner, false),
    })
}

/// 带 per-session tail 的异步结束。`tail_ms` 传 -1 表示沿用当前会话 trim。
/// 快速重按在松键时即可传 0，不必等下一段 begin 才发现这是一次快速重按。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_end_async_ex(
    cap: *mut qwen_capture,
    tail_ms: c_int,
) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => {
            if tail_ms >= 0 {
                let t = (((tail_ms as u32) / 32) * 32).min(640);
                h.inner.session_tail_ms.store(t as u64, Ordering::Release);
            }
            Capture::end_async_impl(&h.inner, false)
        }
    })
}

/// 立即结束当前 tail：把正在睡的收尾线程叫醒，按当前写位置 flush。
/// 仅用于“切分窗口内下一次按下”——旧段必须在 press 点收尾，不能继续等满 tail。
/// 把 provisional 的语音起点回退到当前写位置前 `preroll_ms`。
/// 只用于快速重按第二段：press 之前已经出现的首字必须仍算在本轮。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_reset_voice_marker_at(
    cap: *mut qwen_capture,
    preroll_ms: c_int,
) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        let p = preroll_ms.max(0) as u64 * 16;
        h.inner.ring.reset_voice_marker_at(p);
        OK
    })
}

/// 精确移动读指针到当前写位置前 `preroll_ms`，不做 64 ms 取整与语音门控。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_seek_preroll(
    cap: *mut qwen_capture,
    preroll_ms: c_int,
) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        let p = preroll_ms.max(0) as u64 * 16;
        let p = clamp_preroll_to_last_end(&h.inner, p);
        h.inner.ring.seek_preroll(p);
        OK
    })
}

/// 上次收尾终点到当前写位置之间的毫秒数。
/// 旧段已经结束、press 落在 tail 窗口内时，新段应从旧段终点接着走，
/// 而不是从 release 重捞已经进了旧 ASR 的音频。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_last_end_preroll_ms(cap: *mut qwen_capture) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return 0;
        };
        let w = h.inner.ring.write_pos();
        let last = h.inner.last_end_w.load(Ordering::Acquire);
        if last == 0 {
            return 0;
        }
        let ms = w.saturating_sub(last) / 16;
        ms.min(i32::MAX as u64) as c_int
    })
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_end_now(cap: *mut qwen_capture) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        h.inner.session_tail_ms.store(0, Ordering::Release);
        h.inner.tail_cut.store(true, Ordering::Release);
        h.inner.cut_at_release.store(true, Ordering::Release);
        // release 已经发过 end_async：叫醒收尾线程，flush 到 release 锚点。
        if h.inner.ending.load(Ordering::Acquire) {
            return OK;
        }
        // 还没进收尾（例如 release 丢失）：现在起一个 release 对齐的零 tail 收尾。
        Capture::end_async_impl(&h.inner, true)
    })
}

/// 返回 1 表示 tail/关麦尚未完成；0 表示已结束或从未开始收尾。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_is_ending(cap: *mut qwen_capture) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => h.inner.ending.load(Ordering::Acquire) as c_int,
    })
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_set_active(cap: *mut qwen_capture, active: c_int) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => h.inner.set_active_impl(active != 0),
    })
}

/// 锁屏/隐私边界：把当前写位置设为 pre-roll 下限，之后 seek 不得回捞更早音频。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_set_defer_consume(cap: *mut qwen_capture, defer: c_int) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => h.inner.set_defer_consume(defer != 0),
    })
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_mark_preroll_floor(cap: *mut qwen_capture) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => h.inner.mark_preroll_floor(),
    })
}

/// 空闲裁剪：只保留最近 keep_ms；录音/收尾中返回 1003。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_reset_voice_marker(cap: *mut qwen_capture) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        h.inner.reset_voice_marker();
        OK
    })
}

/// 本轮 provisional 首个有效能量帧距起点的毫秒数；未检测到返回 -1。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_voice_onset_ms(cap: *mut qwen_capture) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        h.inner.voice_onset_ms() as c_int
    })
}

/// 仅诊断：原始 5 ms 能量起点；未检测到返回 -1。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_raw_onset_ms(cap: *mut qwen_capture) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        h.inner.raw_onset_ms() as c_int
    })
}

/// 把读指针裁到首个能量帧起点；`lead_ms` 为帧边界保护，传 0 表示严格从起点开始。
/// 尚未检测到能量时返回 -1，读指针不变；成功返回 onset 距起点的毫秒数。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_trim_to_voice(
    cap: *mut qwen_capture,
    lead_ms: c_int,
) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        h.inner.trim_to_voice_onset(lead_ms) as c_int
    })
}

/// 带 pre-roll 有声检查的版本：只有 `lead_ms` 前导段里存在 RMS >= `threshold_rms`
/// 的 20 ms 帧时才保留 pre-roll，否则从 onset 本身开始送。传 `threshold_rms<=0`
/// 等价于不检查。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_trim_to_voice_gated(
    cap: *mut qwen_capture,
    lead_ms: c_int,
    threshold_rms: c_int,
) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        h.inner
            .trim_to_voice_onset_gated(lead_ms, threshold_rms) as c_int
    })
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_trim_idle(cap: *mut qwen_capture, keep_ms: c_int) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => h.inner.trim_idle(keep_ms),
    })
}

/// 显式挂起：停流、清 ring；下一次 begin 冷启动。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_suspend(cap: *mut qwen_capture) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => h.inner.suspend_idle(),
    })
}

/// 解除挂起；不立即开麦。
#[no_mangle]
pub unsafe extern "C" fn qwen_capture_resume(cap: *mut qwen_capture) -> c_int {
    guard(|| match handle(cap) {
        None => ERR_INVALID_HANDLE,
        Some(h) => h.inner.resume_idle(),
    })
}

#[no_mangle]
pub unsafe extern "C" fn qwen_capture_stats(
    cap: *mut qwen_capture,
    buf: *mut c_char,
    len: *mut usize,
) -> c_int {
    guard(|| {
        let Some(h) = handle(cap) else {
            return ERR_INVALID_HANDLE;
        };
        if len.is_null() {
            return ERR_INVALID_HANDLE;
        }
        let json = h.inner.stats_json();
        // 与 qwen_asr_stats 统一：need 含结尾 NUL，容量 >= need 即可写；
        // 容量不足时只回填 need，不写 buf。
        let need = json.len() + 1;
        if buf.is_null() {
            unsafe { *len = need };
            return OK;
        }
        let cap_len = unsafe { *len };
        if cap_len < need {
            unsafe { *len = need };
            return OK;
        }
        unsafe {
            std::ptr::copy_nonoverlapping(json.as_ptr(), buf as *mut u8, json.len());
            *buf.add(json.len()) = 0;
            *len = need;
        }
        OK
    })
}

#[cfg(test)]
mod vad_integration_tests {
    use super::*;

    #[test]
    #[ignore = "需要 ORT_DYLIB_PATH + VAD_TEST_RAW；本机真实语料冒烟"]
    fn real_speech_publishes_onset_and_silence_does_not() {
        let path = std::env::var("VAD_TEST_RAW").expect("VAD_TEST_RAW");
        let bytes = std::fs::read(path).expect("raw");
        let pcm: Vec<i16> = bytes
            .chunks_exact(2)
            .map(|c| i16::from_le_bytes([c[0], c[1]]))
            .collect();
        let cap = Capture::new(Cfg::default());
        cap.start_vad();
        for _ in 0..200 {
            if cap.counters.vad_state.load(Ordering::Relaxed) == 2 { break; }
            std::thread::sleep(Duration::from_millis(10));
        }
        assert_eq!(cap.counters.vad_state.load(Ordering::Relaxed), 2, "VAD 未就绪");

        cap.recording.store(true, Ordering::Release);
        cap.reset_voice_marker();
        for (i, chunk) in pcm.chunks(160).enumerate() {
            cap.push_pcm(chunk);
            if i % 8 == 0 {
                std::thread::sleep(Duration::from_millis(2));
            }
        }
        let mut onset = None;
        for _ in 0..100 {
            let ms = cap.voice_onset_ms();
            if ms >= 0 {
                onset = Some(ms);
                break;
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        println!(
            "vad onset={:?} prob={} infer_us_max={}",
            onset,
            cap.counters.vad_prob_milli.load(Ordering::Relaxed),
            cap.counters.vad_infer_us_max.load(Ordering::Relaxed)
        );
        assert!(onset.is_some(), "真实语音应被 VAD 确认");

        cap.recording.store(false, Ordering::Release);
        cap.stop_vad();
    }

    #[test]
    fn stats_json_contains_vad_and_is_valid_json() {
        let cap = Capture::new(Cfg::default());
        let text = cap.stats_json();
        let v: serde_json::Value = serde_json::from_str(&text).expect("stats_json 必须是合法 JSON");
        assert_eq!(v["vad"]["state"], 0, "未启动时应为不可用/未加载");
        assert!(text.contains("\"vad\""));
    }

    #[test]
    fn stats_c_api_accepts_exact_and_rejects_short_buffer() {
        let cap = Box::into_raw(Box::new(qwen_capture {
            inner: Arc::new(Capture::new(Cfg::default())),
        }));
        // 探长度：buf=null，只回填 need（含 NUL）。
        let mut need = 0usize;
        assert_eq!(unsafe { qwen_capture_stats(cap, std::ptr::null_mut(), &mut need) }, OK);
        assert!(need > 1);
        let mut exact = vec![0u8; need];
        let mut exact_len = need;
        assert_eq!(
            unsafe { qwen_capture_stats(cap, exact.as_mut_ptr() as *mut c_char, &mut exact_len) },
            OK
        );
        assert_eq!(exact_len, need, "精确容量也应可写，并回填完整 need");
        assert_eq!(exact[need - 1], 0, "必须写结尾 NUL");
        let v: serde_json::Value = serde_json::from_slice(&exact[..need - 1]).expect("JSON");
        assert_eq!(v["vad"]["state"], 0);

        // 少 1 字节：不得写入，*len 仍回填 need。
        let mut short = vec![0xAAu8; need - 1];
        let mut short_len = short.len();
        assert_eq!(
            unsafe { qwen_capture_stats(cap, short.as_mut_ptr() as *mut c_char, &mut short_len) },
            OK
        );
        assert_eq!(short_len, need, "容量不足时回填完整 need");
        assert!(short.iter().all(|b| *b == 0xAA), "容量不足时不得写 buf");

        unsafe { qwen_capture_destroy(cap) };
    }

    #[test]
    #[ignore = "需要 ORT_DYLIB_PATH 指向 1.22.x；本机真实语料冒烟"]
    fn short_click_does_not_publish_vad_onset() {
        let cap = Capture::new(Cfg::default());
        cap.start_vad();
        for _ in 0..200 {
            if cap.counters.vad_state.load(Ordering::Relaxed) == 2 { break; }
            std::thread::sleep(Duration::from_millis(10));
        }
        assert_eq!(cap.counters.vad_state.load(Ordering::Relaxed), 2, "VAD 未就绪");
        cap.recording.store(true, Ordering::Release);
        cap.reset_voice_marker();
        // 模拟按键声：5 ms 满幅脉冲 + 35 ms 静音，后面继续静音。
        let mut click = vec![0i16; 512];
        for x in click.iter_mut().take(80) {
            *x = 30_000;
        }
        cap.push_pcm(&click);
        for _ in 0..60 {
            cap.push_pcm(&vec![0i16; 160]);
            std::thread::sleep(Duration::from_millis(2));
        }
        std::thread::sleep(Duration::from_millis(100));
        let onset = cap.voice_onset_ms();
        println!("click onset={onset} prob={}", cap.counters.vad_prob_milli.load(Ordering::Relaxed));
        assert_eq!(onset, -1, "短按键声不应发布 onset");
        cap.recording.store(false, Ordering::Release);
        cap.stop_vad();
    }

    #[test]
    #[ignore = "需要 ORT_DYLIB_PATH 指向 1.22.x；本机真实语料冒烟"]
    fn silence_does_not_publish_vad_onset() {
        let cap = Capture::new(Cfg::default());
        cap.start_vad();
        for _ in 0..200 {
            if cap.counters.vad_state.load(Ordering::Relaxed) == 2 { break; }
            std::thread::sleep(Duration::from_millis(10));
        }
        assert_eq!(cap.counters.vad_state.load(Ordering::Relaxed), 2, "VAD 未就绪");
        cap.recording.store(true, Ordering::Release);
        cap.reset_voice_marker();
        for _ in 0..100 {
            cap.push_pcm(&vec![0i16; 160]);
            std::thread::sleep(Duration::from_millis(2));
        }
        std::thread::sleep(Duration::from_millis(100));
        assert_eq!(cap.voice_onset_ms(), -1, "纯静音不应发布 onset");
        cap.recording.store(false, Ordering::Release);
        cap.stop_vad();
    }
}


#[cfg(test)]
mod source_switch_tests {
    use super::{parse_wpctl_node_name, source_changed};

    #[test]
    fn detects_only_real_source_change() {
        assert!(source_changed(Some("echo-cancel-source"), Some("alsa-mic")));
        assert!(!source_changed(Some("echo-cancel-source"), Some("echo-cancel-source")));
        assert!(!source_changed(None, Some("alsa-mic")));
        assert!(!source_changed(Some("alsa-mic"), None));
        assert!(!source_changed(None, None));
    }

    #[test]
    fn parses_node_name_not_global_id() {
        let text = r#"
id 111, type PipeWire:Interface:Node
  * object.serial = "118"
    media.class = "Audio/Source"
    node.description = "Echo-Cancel Source"
  * node.name = "echo-cancel-source"
"#;
        assert_eq!(parse_wpctl_node_name(text).as_deref(), Some("echo-cancel-source"));
    }
}
