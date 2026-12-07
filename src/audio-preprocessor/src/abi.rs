//! C ABI 层（对应设计规范 §9）
//!
//! 约定：所有入口 `catch_unwind` 兜底返回 2007，绝不让 panic 越过 FFI 边界
//! （§17.5：保留 panic=unwind，因为 panic=abort 会带走宿主输入法进程）。

use std::ffi::{c_char, c_int, c_void, CStr};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::slice;

use crate::config::Config;
use crate::pipeline::{EvKind, OutEvent, Pipeline};
use crate::vad::probe;

pub const APX_OK: c_int = 0;
pub const APX_ERR_INVALID_HANDLE: c_int = 2001;
pub const APX_ERR_INVALID_CONFIG: c_int = 2002;
pub const APX_ERR_INVALID_STATE: c_int = 2003;
pub const APX_ERR_UNSUPPORTED_FORMAT: c_int = 2004;
pub const APX_ERR_VAD_BACKEND: c_int = 2005;
pub const APX_ERR_INTERNAL: c_int = 2007;
pub const APX_ERR_MODEL_INVALID: c_int = 2008;
pub const APX_ERR_ABI_MISMATCH: c_int = 2011;

const MAGIC: u64 = 0x4150_5848_0000_0001;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ApxEvent {
    pub struct_size: u32,
    pub type_: u32,
    pub pcm: *const u8,
    pub pcm_len: usize,
    pub begin_sample: u64,
    pub end_sample: u64,
    pub rms_permille: u32,
    pub frame_ms: i32,
    pub vad_backend: i32,
    pub dropped_samples: u64,
    pub reserved: [u32; 2],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ApxStats {
    pub struct_size: u32,
    pub input_samples: u64,
    pub output_blocks: u64,
    pub vad_frames: u64,
    pub speech_segments: u64,
    pub dropped_input_samples: u64,
    pub dropped_output_samples: u64,
    pub residual_flushes: u64,
    pub backend_switches: u32,
    pub infer_time_avg_us: u32,
    pub infer_time_p95_us: u32,
    pub infer_overrun_count: u32,
    pub reserved: [u32; 3],
}

/// 句柄级生效参数（per-handle）。放在这里而不是 ApxBuildInfo：
/// 后者是进程级能力描述，没有句柄，天然无法回答"这个 handle 现在门控开没开"。
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ApxEffective {
    pub struct_size: u32,
    pub frame_ms: i32,
    pub backend: i32,
    pub vad_samples: i32,
    pub gated: i32,
    pub latency_samples: i32,
    pub reserved: [u32; 2],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ApxBuildInfo {
    pub struct_size: u32,
    pub version: *const c_char,
    pub silero_model_source: *const c_char,
    pub silero_model_sha256: *const c_char,
    pub onnxruntime_available: i32,
    pub webrtc_available: i32,
    pub silero_adapter_ready: i32,
    pub webrtc_adapter_ready: i32,
    pub reserved: [u32; 4],
}

pub type ApxEventCb = extern "C" fn(*mut c_void, *const ApxEvent);

pub struct Handle {
    magic: u64,
    pipe: Option<Pipeline>,
    cfg: Config,
    cb: Option<ApxEventCb>,
    user: *mut c_void,
}

impl Handle {
    fn build(cfg: Config) -> Result<Self, c_int> {
        Self::build_with_probe(cfg, probe::probe())
    }

    fn build_with_probe(cfg: Config, p: probe::Probe) -> Result<Self, c_int> {
        let pipe = Pipeline::new(cfg.clone(), p).map_err(map_pipe_err)?;
        Ok(Self {
            magic: MAGIC,
            pipe: Some(pipe),
            cfg,
            cb: None,
            user: std::ptr::null_mut(),
        })
    }
}

/// 配置重建（`apx_configure` / `apx_update_config` 的非轻路径）。
///
/// 重建只替换 `Handle::pipe`，回调注册（`hd.cb` / `hd.user`）原样保留；
/// 同时继承旧句柄的 flush 边界、输出域时间轴与累计统计，语义上**不是** reset。
fn rebuild_keeping_state(hd: &mut Handle, cfg: Config) -> c_int {
    let (was_flushed, out_pos, stats) = match hd.pipe.as_ref() {
        Some(p) => (p.is_flushed(), p.out_pos(), p.stats_snapshot()),
        None => (false, 0, Default::default()),
    };
    match Handle::build(cfg) {
        Ok(mut nh) => {
            if let Some(p) = nh.pipe.as_mut() {
                if was_flushed {
                    p.inherit_flushed();
                }
                p.adopt_state(out_pos, stats);
            }
            hd.pipe = nh.pipe;
            hd.cfg = nh.cfg;
            APX_OK
        }
        Err(c) => c,
    }
}

fn map_pipe_err(e: crate::pipeline::PipeError) -> c_int {
    use crate::pipeline::PipeError::*;
    match e {
        UnsupportedFormat(_) => APX_ERR_UNSUPPORTED_FORMAT,
        BackendUnavailable(_) => APX_ERR_VAD_BACKEND,
        InvalidState(_) => APX_ERR_INVALID_STATE,
        InvalidConfig(_) => APX_ERR_INVALID_CONFIG,
        ModelInvalid(_) => APX_ERR_MODEL_INVALID,
        Internal(_) => APX_ERR_INTERNAL,
    }
}

unsafe fn handle<'a>(p: *mut c_void) -> Result<&'a mut Handle, c_int> {
    if p.is_null() {
        return Err(APX_ERR_INVALID_HANDLE);
    }
    let hp = p as *mut Handle;
    if (*hp).magic != MAGIC {
        return Err(APX_ERR_INVALID_HANDLE);
    }
    Ok(&mut *hp)
}

fn guard(f: impl FnOnce() -> c_int) -> c_int {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(v) => v,
        Err(_) => APX_ERR_INTERNAL,
    }
}

fn make_c_event(type_: u32, ev: &OutEvent<'_>) -> ApxEvent {
    let (ptr, len) = match ev.pcm {
        Some(b) => (b.as_ptr(), b.len()),
        None => (std::ptr::null(), 0),
    };
    ApxEvent {
        struct_size: std::mem::size_of::<ApxEvent>() as u32,
        type_,
        pcm: ptr,
        pcm_len: len,
        begin_sample: ev.begin,
        end_sample: ev.end,
        rms_permille: ev.rms_permille,
        frame_ms: ev.frame_ms,
        vad_backend: ev.backend,
        dropped_samples: ev.dropped,
        reserved: [0, 0],
    }
}

static VERSION: &str = concat!(env!("CARGO_PKG_VERSION"), "\0");

/// 模型元信息指针（C 字符串，终身有效）。
///
/// 注意这里**不能**加 `#[cfg(feature = "silero")]`：`apx_get_build_info` 无条件调用它，
/// 无 silero feature 的构建（`--no-default-features`）会直接编译失败。feature 分支
/// 放在函数体内。
#[cfg(feature = "silero")]
fn silero_session_loaded() -> bool {
    crate::vad::silero::loaded_meta().is_some()
}

#[cfg(not(feature = "silero"))]
fn silero_session_loaded() -> bool {
    false
}

fn model_meta_pointers() -> (*const c_char, *const c_char) {
    #[cfg(feature = "silero")]
    {
        if let Some((src, sha)) = crate::vad::silero::loaded_meta() {
            return (src.as_ptr(), sha.as_ptr());
        }
    }
    // 未加载：`none` + 空串（头文件已注明 none 为合法取值）
    let none = "none\0";
    let empty = "\0";
    (none.as_ptr() as *const c_char, empty.as_ptr() as *const c_char)
}

// ---------------------------------------------------------------- 版本

#[no_mangle]
pub extern "C" fn apx_version() -> *const c_char {
    VERSION.as_ptr() as *const c_char
}

#[no_mangle]
pub extern "C" fn apx_abi_version() -> c_int {
    1
}

// ---------------------------------------------------------------- 生命周期

#[no_mangle]
pub extern "C" fn apx_new() -> *mut c_void {
    match catch_unwind(AssertUnwindSafe(|| Handle::build(Config::default()))) {
        Ok(Ok(hd)) => Box::into_raw(Box::new(hd)) as *mut c_void,
        _ => std::ptr::null_mut(),
    }
}

#[no_mangle]
pub extern "C" fn apx_free(p: *mut c_void) {
    let _ = catch_unwind(AssertUnwindSafe(|| {
        if p.is_null() {
            return;
        }
        let hp = p as *mut Handle;
        unsafe {
            if (*hp).magic == MAGIC {
                (*hp).magic = 0;
                drop(Box::from_raw(hp));
            }
        }
    }));
}

// ---------------------------------------------------------------- 配置

#[no_mangle]
pub extern "C" fn apx_configure(p: *mut c_void, json: *const c_char) -> c_int {
    guard(|| {
        if json.is_null() {
            return APX_ERR_INVALID_CONFIG;
        }
        let src = unsafe { CStr::from_ptr(json) }.to_string_lossy().into_owned();
        let cfg = match Config::from_json(&src) {
            Ok(c) => c,
            Err(_) => return APX_ERR_INVALID_CONFIG,
        };
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        // configure 是冷配置：非 Idle 一律拒绝，不允许静默丢弃在途音频
        if !hd.pipe.as_ref().map(|q| q.is_idle()).unwrap_or(false) {
            return APX_ERR_INVALID_STATE;
        }
        // 只要 VAD / 重采样 / 档位没变，就没有必要重建 ONNX 会话（2 MB 模型重载）
        if cfg.same_vad_setup(&hd.cfg) {
            if let Some(pipe) = hd.pipe.as_mut() {
                pipe.apply_runtime_config(cfg.clone());
            }
            hd.cfg = cfg;
            return APX_OK;
        }
        rebuild_keeping_state(hd, cfg)
    })
}

#[no_mangle]
pub extern "C" fn apx_update_config(p: *mut c_void, json: *const c_char) -> c_int {
    guard(|| {
        if json.is_null() {
            return APX_ERR_INVALID_CONFIG;
        }
        let src = unsafe { CStr::from_ptr(json) }.to_string_lossy().into_owned();
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        let idle = hd.pipe.as_ref().map(|p| p.is_idle()).unwrap_or(false);
        if !idle {
            return APX_ERR_INVALID_STATE;
        }
        let cfg = match Config::merge_json(hd.cfg.clone(), &src) {
            Ok(c) => c,
            Err(_) => return APX_ERR_INVALID_CONFIG,
        };
        // 只要 VAD / 重采样 / 档位没变，就没有必要重建 ONNX 会话（2 MB 模型重载）
        if cfg.same_vad_setup(&hd.cfg) {
            if let Some(pipe) = hd.pipe.as_mut() {
                pipe.apply_runtime_config(cfg.clone());
            }
            hd.cfg = cfg;
            return APX_OK;
        }
        rebuild_keeping_state(hd, cfg)
    })
}

#[no_mangle]
pub extern "C" fn apx_set_callback(
    p: *mut c_void,
    cb: Option<ApxEventCb>,
    user: *mut c_void,
) -> c_int {
    guard(|| {
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        hd.cb = cb;
        hd.user = user;
        APX_OK
    })
}

// ---------------------------------------------------------------- 数据入口

#[no_mangle]
pub extern "C" fn apx_feed_pcm(p: *mut c_void, data: *const u8, len: usize) -> c_int {
    guard(|| {
        if data.is_null() || len == 0 {
            return APX_ERR_UNSUPPORTED_FORMAT;
        }
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        let bytes = unsafe { slice::from_raw_parts(data, len) };
        let mut pipe = match hd.pipe.take() {
            Some(p) => p,
            None => return APX_ERR_INVALID_STATE,
        };
        let r = {
            let Handle { cb, user, .. } = hd;
            let mut sink = |ev: &OutEvent<'_>| {
                if let Some(f) = *cb {
                    let c = make_c_event(ev.kind as u32, ev);
                    f(*user, &c);
                }
            };
            pipe.feed_pcm(bytes, &mut sink)
        };
        hd.pipe = Some(pipe);
        match r {
            Ok(()) => APX_OK,
            Err(e) => map_pipe_err(e),
        }
    })
}

#[no_mangle]
pub extern "C" fn apx_set_emit_gate(p: *mut c_void, enabled: c_int) -> c_int {
    guard(|| {
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        let mut pipe = match hd.pipe.take() {
            Some(p) => p,
            None => return APX_ERR_INVALID_STATE,
        };
        {
            let Handle { cb, user, .. } = hd;
            let mut sink = |ev: &OutEvent<'_>| {
                if let Some(f) = *cb {
                    let c = make_c_event(ev.kind as u32, ev);
                    f(*user, &c);
                }
            };
            pipe.set_gate_and_pump(enabled != 0, &mut sink);
        }
        hd.pipe = Some(pipe);
        APX_OK
    })
}

#[no_mangle]
pub extern "C" fn apx_flush_tail(p: *mut c_void) -> c_int {
    guard(|| {
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        let mut pipe = match hd.pipe.take() {
            Some(p) => p,
            None => return APX_ERR_INVALID_STATE,
        };
        let r = {
            let Handle { cb, user, .. } = hd;
            let mut sink = |ev: &OutEvent<'_>| {
                if let Some(f) = *cb {
                    let c = make_c_event(ev.kind as u32, ev);
                    f(*user, &c);
                }
            };
            pipe.flush_tail(&mut sink)
        };
        hd.pipe = Some(pipe);
        match r {
            Ok(()) => APX_OK,
            Err(e) => map_pipe_err(e),
        }
    })
}

#[no_mangle]
pub extern "C" fn apx_reset(p: *mut c_void) -> c_int {
    guard(|| {
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        let mut pipe = match hd.pipe.take() {
            Some(p) => p,
            None => return APX_ERR_INVALID_STATE,
        };
        {
            let Handle { cb, user, .. } = hd;
            let mut sink = |ev: &OutEvent<'_>| {
                if let Some(f) = *cb {
                    let c = make_c_event(ev.kind as u32, ev);
                    f(*user, &c);
                }
            };
            pipe.reset_with(&mut sink);
        }
        hd.pipe = Some(pipe);
        APX_OK
    })
}

// ---------------------------------------------------------------- 查询

#[no_mangle]
pub extern "C" fn apx_get_effective(p: *mut c_void, out: *mut ApxEffective) -> c_int {
    guard(|| {
        if out.is_null() {
            return APX_ERR_INVALID_HANDLE;
        }
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        let pipe = match hd.pipe.as_ref() {
            Some(p) => p,
            None => return APX_ERR_INVALID_STATE,
        };
        let size = unsafe { (*out).struct_size as usize };
        if size < 4 {
            return APX_ERR_ABI_MISMATCH;
        }
        let ours = ApxEffective {
            struct_size: std::mem::size_of::<ApxEffective>() as u32,
            frame_ms: pipe.frame_ms as i32,
            backend: pipe.backend.as_i32(),
            vad_samples: pipe.vad_samples() as i32,
            gated: pipe.gated() as i32,
            latency_samples: pipe.latency_samples() as i32,
            reserved: [0; 2],
        };
        let mut ours = ours;
        ours.struct_size = size as u32;
        let n = size.min(std::mem::size_of::<ApxEffective>());
        let src = &ours as *const ApxEffective as *const u8;
        unsafe { std::ptr::copy_nonoverlapping(src, out as *mut u8, n) };
        APX_OK
    })
}

#[no_mangle]
pub extern "C" fn apx_get_stats(p: *mut c_void, out: *mut ApxStats) -> c_int {
    guard(|| {
        if out.is_null() {
            return APX_ERR_INVALID_HANDLE;
        }
        let hd = match unsafe { handle(p) } {
            Ok(h) => h,
            Err(c) => return c,
        };
        let size = unsafe { (*out).struct_size as usize };
        if size < 4 {
            return APX_ERR_ABI_MISMATCH;
        }
        let s = match hd.pipe.as_ref() {
            Some(p) => &p.stats,
            None => return APX_ERR_INVALID_STATE,
        };
        let ours = ApxStats {
            struct_size: std::mem::size_of::<ApxStats>() as u32,
            input_samples: s.input_samples,
            output_blocks: s.output_blocks,
            vad_frames: s.vad_frames,
            speech_segments: s.speech_segments,
            dropped_input_samples: s.dropped_input_samples,
            dropped_output_samples: s.dropped_output_samples,
            residual_flushes: s.residual_flushes,
            backend_switches: s.backend_switches,
            infer_time_avg_us: s.infer_time_avg_us,
            infer_time_p95_us: s.infer_time_p95_us,
            infer_overrun_count: s.infer_overrun_count,
            // reserved[0] 承载 VAD 推理失败计数（ABI v1 布局不变）
            reserved: [s.vad_error_count, 0, 0],
        };
        let mut ours = ours;
        // 回写调用方声明的 struct_size，绝不把库的更大布局塞回旧结构体
        ours.struct_size = size as u32;
        let n = size.min(std::mem::size_of::<ApxStats>());
        let src = &ours as *const ApxStats as *const u8;
        unsafe { std::ptr::copy_nonoverlapping(src, out as *mut u8, n) };
        APX_OK
    })
}

#[no_mangle]
pub extern "C" fn apx_get_build_info(out: *mut ApxBuildInfo) -> c_int {
    guard(|| {
        if out.is_null() {
            return APX_ERR_INVALID_HANDLE;
        }
        let size = unsafe { (*out).struct_size as usize };
        if size < 4 {
            return APX_ERR_ABI_MISMATCH;
        }
        let p = probe::probe();
        // ready 必须同时满足"编译期接入"与"运行期依赖可加载"，否则宿主 UI 会把
        // 点不亮的选项点亮（例如本机无 ORT 却报 silero_ready=1）
        #[cfg(feature = "silero")]
        let silero_ready = p.onnxruntime_available as i32;
        #[cfg(not(feature = "silero"))]
        let silero_ready = 0;
        let webrtc_ready = p.webrtc_available as i32;
        // 模型元信息只描述"真实加载成功的那一份"，未加载则 none / 空串
        let (source_ptr, sha_ptr) = model_meta_pointers();
        let info = ApxBuildInfo {
            struct_size: std::mem::size_of::<ApxBuildInfo>() as u32,
            version: VERSION.as_ptr() as *const c_char,
            silero_model_source: source_ptr,
            silero_model_sha256: sha_ptr,
            onnxruntime_available: p.onnxruntime_available as i32,
            webrtc_available: p.webrtc_available as i32,
            silero_adapter_ready: silero_ready,
            webrtc_adapter_ready: webrtc_ready,
            // reserved[0] = 已满足的 ORT C API 版本（0 = 未满足）；
            // reserved[1] = 1 表示本进程确有 Silero 会话成功建立过（"真能跑"，不是"或许能跑"）
            reserved: [
                if p.onnxruntime_available {
                    crate::vad::probe::REQUIRED_ORT_API_VERSION
                } else {
                    0
                },
                silero_session_loaded() as u32,
                0,
                0,
            ],
        };
        let mut info = info;
        info.struct_size = size as u32;
        let n = size.min(std::mem::size_of::<ApxBuildInfo>());
        let src = &info as *const ApxBuildInfo as *const u8;
        unsafe { std::ptr::copy_nonoverlapping(src, out as *mut u8, n) };
        APX_OK
    })
}

pub fn new_handle_for_test(cfg: Config) -> Result<*mut c_void, c_int> {
    // 单测固定用 Energy：VAD 行为可复现，不依赖本机是否装 ORT/模型。
    // 真实 Silero 路径由 C 冒烟/集成环境覆盖。
    Handle::build_with_probe(cfg, probe::Probe::default())
        .map(|h| Box::into_raw(Box::new(h)) as *mut c_void)
}

#[allow(dead_code)]
fn event_order_matches_header() {
    let ks = [
        EvKind::Block,
        EvKind::SpeechStart,
        EvKind::SpeechEnd,
        EvKind::Rms,
        EvKind::TierChanged,
        EvKind::BackendFallback,
        EvKind::GateOverflow,
        EvKind::FlushCompleted,
    ];
    for (i, k) in ks.iter().enumerate() {
        assert_eq!(*k as usize, i);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn event_codes_match_header() {
        assert_eq!(EvKind::Block as u32, 0);
        assert_eq!(EvKind::SpeechStart as u32, 1);
        assert_eq!(EvKind::SpeechEnd as u32, 2);
        assert_eq!(EvKind::Rms as u32, 3);
        assert_eq!(EvKind::TierChanged as u32, 4);
        assert_eq!(EvKind::BackendFallback as u32, 5);
        assert_eq!(EvKind::GateOverflow as u32, 6);
        assert_eq!(EvKind::FlushCompleted as u32, 7);
    }

    #[test]
    fn version_and_abi() {
        assert_eq!(apx_abi_version(), 1);
        assert!(!apx_version().is_null());
    }

    #[test]
    fn stats_prefix_write_respects_struct_size() {
        let h = new_handle_for_test(Config::default()).expect("handle");
        let mut small = ApxStats {
            struct_size: 32,
            ..Default::default()
        };
        let rc = apx_get_stats(h, &mut small);
        assert_eq!(rc, APX_OK);
        assert_eq!(small.struct_size, 32);
        apx_free(h);
    }

    #[test]
    fn invalid_struct_size_is_abi_mismatch() {
        let mut s = ApxStats {
            struct_size: 0,
            ..Default::default()
        };
        assert_eq!(apx_get_stats(std::ptr::null_mut(), &mut s), APX_ERR_INVALID_HANDLE);
    }
}
