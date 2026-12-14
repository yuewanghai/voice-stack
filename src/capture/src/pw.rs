//! PipeWire 后端：C 垫片负责开麦与格式协商，这里负责重采样、写 ring 与喂帧。
//!
//! 线程分工：
//! - PipeWire RT 线程（垫片创建）：`on_pcm` → soxr → `ring.write`。全程无分配、无锁。
//! - drain 线程（本库创建）：`ring.peek` → `qwen_asr_feed_pcm` → 成功才 `commit`。
//!
//! `on_pcm` 里唯一"可能分配"的动作是首次创建 soxr 句柄。它在格式协商完成后的第一个
//! 回调里发生，一次性，之后不再有分配。

use std::ffi::{c_int, c_void};
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU64, Ordering};
use std::sync::Arc;

use crate::ring::Ring;

pub const OUT_RATE: u32 = 16_000;
const OUTPUT_HEADROOM: usize = 1024;

extern "C" {
    fn pwshim_start(name: *const u8, target: *const u8, cb: PwCb, out_err: *mut c_int) -> c_int;
    fn pwshim_stop();
    fn pwshim_rate() -> c_int;
    fn pwshim_channels() -> c_int;
    // 预留的垫片格式诊断接口；当前 Rust 侧重采样器自行维护输入格式。
    #[allow(dead_code)]
    fn pwshim_format() -> c_int;
    fn pwshim_state() -> c_int;
    fn pwshim_target_lost() -> c_int;
    fn pwshim_error() -> *const u8;
    fn pwshim_callbacks() -> u64;
    fn pwshim_missed() -> u64;
    fn pwshim_overflow() -> u64;

    fn qasr_soxr_create(in_rate: f64, quality: c_int, err: *mut c_int) -> *mut c_void;
    fn qasr_soxr_process(
        handle: *mut c_void,
        input: *const f32,
        ilen: usize,
        idone: *mut usize,
        output: *mut f32,
        olen: usize,
        odone: *mut usize,
    ) -> c_int;
    fn qasr_soxr_delete(handle: *mut c_void);
}

/// 与 C 侧 `pwshim_cb` 逐字段对齐。
#[repr(C)]
#[derive(Clone, Copy)]
pub struct PwCb {
    pub on_pcm: Option<unsafe extern "C" fn(ud: *mut c_void, mono: *const f32, frames: u32, rate: u32)>,
    pub ud: *mut c_void,
}

/// RT 回调共享状态。以裸指针交给 C，生命周期由 `Resampler` 的 Box 保证。
struct Hot {
    ring: Arc<Ring>,
    active: Arc<AtomicBool>,
    dropped: Arc<AtomicU64>,
    xruns: Arc<AtomicU64>,
    pub diag_rc_err: Arc<AtomicU64>,
    pub diag_zero: Arc<AtomicU64>,
    pub diag_clip: Arc<AtomicU64>,
    pub diag_frames_in: Arc<AtomicU64>,
    pub diag_cb: Arc<AtomicU64>,
    pub diag_frames_max: Arc<AtomicU64>,
    soxr: *mut c_void,
    in_rate: u32,
    f32_out: Vec<f32>,
    i16_out: Vec<i16>,
}

unsafe impl Send for Hot {}

/// 一次录音会话的采集后端。
pub struct Resampler {
    hot: *mut Hot,
    started: bool,
}

// SAFETY: `hot` 指向的堆对象只被两条路径访问：PipeWire RT 线程（经 on_pcm 的裸指针）
// 与持有本结构的线程（`stop()` / 只读查询）。两者不会同时触碰同一个可变字段：
// stop 先 `pwshim_stop()` 让 RT 线程退出，再 Box::from_raw 释放。`Resampler` 本身
// 被 `Mutex<Option<_>>` 串行化，因此可以安全跨线程移动（例如由 drain 线程收尾）。
unsafe impl Send for Resampler {}

impl Resampler {
    #[allow(clippy::too_many_arguments)]
    pub fn start(
        name: &str,
        target: Option<&str>,
        ring: Arc<Ring>,
        active: Arc<AtomicBool>,
        dropped: Arc<AtomicU64>,
        xruns: Arc<AtomicU64>,
        diag_rc_err: Arc<AtomicU64>,
        diag_zero: Arc<AtomicU64>,
        diag_clip: Arc<AtomicU64>,
        diag_frames_in: Arc<AtomicU64>,
        diag_cb: Arc<AtomicU64>,
        diag_frames_max: Arc<AtomicU64>,
    ) -> Result<Resampler, String> {
        let hot = Box::into_raw(Box::new(Hot {
            ring,
            active,
            dropped,
            xruns,
            diag_rc_err,
            diag_zero,
            diag_clip,
            diag_frames_in,
            diag_cb,
            diag_frames_max,
            soxr: std::ptr::null_mut(),
            in_rate: 0,
            f32_out: vec![0.0; 4096],
            i16_out: vec![0; 4096],
        }));

        let cb = PwCb {
            on_pcm: Some(on_pcm),
            ud: hot as *mut c_void,
        };
        let mut err: c_int = 0;
        // C 侧按 NUL 结尾读，必须用 CString，不能直接传 &[u8]。
        let target_c = target.and_then(|t| std::ffi::CString::new(t).ok());
        let target_ptr = target_c
            .as_ref()
            .map(|c| c.as_ptr() as *const u8)
            .unwrap_or(std::ptr::null());
        let rc = unsafe { pwshim_start(name.as_ptr(), target_ptr, cb, &mut err) };
        if rc != 0 {
            let msg = last_error();
            let msg = if msg.is_empty() {
                format!("pwshim_start 失败 (rc={rc}, err={err})")
            } else {
                msg
            };
            unsafe { drop(Box::from_raw(hot)) };
            return Err(msg);
        }
        Ok(Resampler { hot, started: true })
    }

    pub fn stop(&mut self) {
        if !self.started {
            return;
        }
        unsafe {
            pwshim_stop();
            // RT 线程已停，这里独占 hot。
            let hot = Box::from_raw(self.hot);
            if !hot.soxr.is_null() {
                qasr_soxr_delete(hot.soxr);
            }
            drop(hot);
        }
        self.started = false;
    }

    /// 等格式协商完成（垫片在 param_changed 里填 rate）。
    pub fn wait_negociated(&self, timeout_ms: u64) -> Option<u32> {
        let step = std::time::Duration::from_millis(5);
        let mut waited = 0;
        while waited < timeout_ms {
            let r = unsafe { pwshim_rate() };
            if r > 0 {
                return Some(r as u32);
            }
            std::thread::sleep(step);
            waited += 5;
        }
        None
    }

    pub fn neg_rate(&self) -> u32 {
        unsafe { pwshim_rate() as u32 }
    }

    pub fn neg_channels(&self) -> u32 {
        unsafe { pwshim_channels() as u32 }
    }

    pub fn state(&self) -> c_int {
        unsafe { pwshim_state() }
    }

    pub fn target_lost(&self) -> bool {
        unsafe { pwshim_target_lost() != 0 }
    }

    pub fn callbacks(&self) -> u64 {
        unsafe { pwshim_callbacks() }
    }

    pub fn missed(&self) -> u64 {
        unsafe { pwshim_missed() }
    }

    pub fn overflow(&self) -> u64 {
        unsafe { pwshim_overflow() }
    }
}

impl Drop for Resampler {
    fn drop(&mut self) {
        self.stop();
    }
}

pub fn last_error() -> String {
    unsafe {
        let p = pwshim_error();
        if p.is_null() {
            return String::new();
        }
        let mut n = 0;
        while *p.add(n) != 0 && n < 255 {
            n += 1;
        }
        String::from_utf8_lossy(std::slice::from_raw_parts(p, n)).to_string()
    }
}

/// RT 线程回调。约束：不分配（除首次建 soxr）、不加锁、不打印。
unsafe extern "C" fn on_pcm(ud: *mut c_void, mono: *const f32, frames: u32, rate: u32) {
    if ud.is_null() || mono.is_null() || frames == 0 || rate == 0 {
        return;
    }
    let hot = &mut *(ud as *mut Hot);
    let ring = &hot.ring;
    hot.diag_cb.fetch_add(1, Ordering::Relaxed);
    hot.diag_frames_in.fetch_add(frames as u64, Ordering::Relaxed);
    // 记录最大单次帧数（松散比较即可，诊断用）
    let prev = hot.diag_frames_max.load(Ordering::Relaxed);
    if frames as u64 > prev {
        hot.diag_frames_max.store(frames as u64, Ordering::Relaxed);
    }

    // 写阀门：只有设备级失败才关；焦点/锁屏走 feed 闸门，不在这里丢音频。
    if !hot.active.load(Ordering::Relaxed) {
        // `dropped_bytes` 的账本统一用 16k/mono/S16 字节数，和 drain 侧一致：
        // 原生率帧数先折算到 16k 采样数，再乘 2 变成字节。
        let n16 = frames as u64 * OUT_RATE as u64 / rate as u64;
        hot.dropped.fetch_add(n16 * 2, Ordering::Relaxed);
        return;
    }

    let need = ((frames as u64 * OUT_RATE as u64 / rate as u64) as usize) + OUTPUT_HEADROOM;

    // 首次（或设备换了采样率时）建 soxr。只在 RT 线程上发生，一次性分配。
    if hot.soxr.is_null() || hot.in_rate != rate {
        if !hot.soxr.is_null() {
            qasr_soxr_delete(hot.soxr);
            hot.soxr = std::ptr::null_mut();
        }
        let mut err: c_int = 0;
        let h = qasr_soxr_create(rate as f64, 4 /* HQ */, &mut err);
        if h.is_null() {
            hot.xruns.fetch_add(1, Ordering::Relaxed);
            return;
        }
        hot.soxr = h;
        hot.in_rate = rate;
    }

    if hot.f32_out.len() < need {
        // 只在 quantum 异常大时发生；重分配一次后不再增长。
        hot.f32_out.resize(need, 0.0);
        hot.i16_out.resize(need, 0);
    }

    let mut idone: usize = 0;
    let mut odone: usize = 0;
    let rc = qasr_soxr_process(
        hot.soxr,
        mono,
        frames as usize,
        &mut idone,
        hot.f32_out.as_mut_ptr(),
        hot.f32_out.len(),
        &mut odone,
    );
    if rc != 0 {
        hot.diag_rc_err.fetch_add(1, Ordering::Relaxed);
        hot.xruns.fetch_add(1, Ordering::Relaxed);
        return;
    }
    if odone == 0 {
        hot.diag_zero.fetch_add(1, Ordering::Relaxed);
        return;
    }

    // f32 → i16，饱和截断。0.5 的源幅度下这一步是精确的。
    let mut clipped = 0u64;
    for i in 0..odone {
        let v = hot.f32_out[i];
        let s = if v >= 1.0 {
            clipped += 1;
            32767.0
        } else if v <= -1.0 {
            clipped += 1;
            -32768.0
        } else {
            v * 32767.0
        };
        hot.i16_out[i] = s as i16;
    }
    if clipped > 0 {
        hot.diag_clip.fetch_add(clipped, Ordering::Relaxed);
    }

    // ring 溢出丢的是 16k 样本，账本要乘 2 记成字节。
    let dropped = ring.write(&hot.i16_out[..odone]);
    if dropped > 0 {
        hot.dropped.fetch_add(dropped as u64 * 2, Ordering::Relaxed);
    }
}

/// 静音/非法格式的兜底计数用：外部只需要知道"是否在跑"。
pub fn running_state_name(state: c_int) -> &'static str {
    match state {
        0 => "unconnected",
        1 => "connecting",
        2 => "paused",
        3 => "streaming",
        4 => "error",
        _ => "unknown",
    }
}

/// 占位，避免 `AtomicI32` 未使用的告警（后续热插拔监测要用）。
#[allow(dead_code)]
fn _unused(a: &AtomicI32) -> i32 {
    a.load(Ordering::Relaxed)
}
