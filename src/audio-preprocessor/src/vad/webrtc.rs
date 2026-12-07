//! WebRTC VAD 适配层（libfvad，320 样本 / 20 ms，运行期 dlopen）。
//!
//! libfvad 暴露的是 `fvad_*` C API（`fvad_new/fvad_free/fvad_set_mode/
//! fvad_set_sample_rate/fvad_process`），不是 WebRTC 原生的 `WebRtcVad_*`。
//! 这里只按裸库名/环境变量路径加载，缺失时返回 `BackendUnavailable`，
//! 由上层决定回退 Energy 或显式报错，绝不伪装成 WebRTC。

use std::ffi::CString;
use std::os::raw::{c_char, c_int, c_void};

use crate::config::Config;
use crate::pipeline::PipeError;
use crate::vad::{probe, Vad, VadError};

const RTLD_NOW: c_int = 2;
const RTLD_LOCAL: c_int = 0;

extern "C" {
    fn dlopen(filename: *const c_char, flag: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> c_int;
}

/// libfvad 的不透明实例；Rust 侧不关心其布局。
#[repr(C)]
struct Fvad {
    _private: [u8; 0],
}

type FvadNew = unsafe extern "C" fn() -> *mut Fvad;
type FvadFree = unsafe extern "C" fn(*mut Fvad);
type FvadReset = unsafe extern "C" fn(*mut Fvad);
type FvadSetMode = unsafe extern "C" fn(*mut Fvad, c_int) -> c_int;
type FvadSetSampleRate = unsafe extern "C" fn(*mut Fvad, c_int) -> c_int;
type FvadProcess = unsafe extern "C" fn(*mut Fvad, *const i16, usize) -> c_int;

pub struct WebrtcVad {
    lib: *mut c_void,
    inst: *mut Fvad,
    fvad_free: FvadFree,
    fvad_reset: FvadReset,
    fvad_process: FvadProcess,
    frame_samples: usize,
}

fn open_library() -> Option<*mut c_void> {
    let mut candidates: Vec<String> = Vec::new();
    if let Some(p) = probe::fvad_path() {
        candidates.push(p.to_string_lossy().into_owned());
    }
    for name in ["libfvad.so.1", "libfvad.so.0", "libfvad.so"] {
        candidates.push(name.to_string());
    }
    for name in candidates {
        let Ok(c) = CString::new(name) else { continue };
        let h = unsafe { dlopen(c.as_ptr(), RTLD_NOW | RTLD_LOCAL) };
        if !h.is_null() {
            return Some(h);
        }
    }
    None
}

unsafe fn sym<T: Copy>(lib: *mut c_void, name: &str) -> Option<T> {
    let c = CString::new(name).ok()?;
    let p = dlsym(lib, c.as_ptr());
    if p.is_null() {
        None
    } else {
        Some(std::mem::transmute_copy::<*mut c_void, T>(&p))
    }
}

impl WebrtcVad {
    pub fn load(cfg: &Config) -> Result<Self, PipeError> {
        let lib = open_library().ok_or(PipeError::BackendUnavailable("libfvad 未安装或不可加载"))?;

        let (new, free, reset, set_mode, set_rate, process) = unsafe {
            (
                sym::<FvadNew>(lib, "fvad_new"),
                sym::<FvadFree>(lib, "fvad_free"),
                sym::<FvadReset>(lib, "fvad_reset"),
                sym::<FvadSetMode>(lib, "fvad_set_mode"),
                sym::<FvadSetSampleRate>(lib, "fvad_set_sample_rate"),
                sym::<FvadProcess>(lib, "fvad_process"),
            )
        };
        let (Some(new), Some(free), Some(reset), Some(set_mode), Some(set_rate), Some(process)) =
            (new, free, reset, set_mode, set_rate, process)
        else {
            unsafe { dlclose(lib) };
            return Err(PipeError::BackendUnavailable("libfvad 缺少 fvad_* 符号"));
        };

        let inst = unsafe { new() };
        if inst.is_null() {
            unsafe { dlclose(lib) };
            return Err(PipeError::BackendUnavailable("fvad_new 分配失败"));
        }
        // 重采样器统一输出 16 kHz；libfvad 在 16k 下 20 ms = 320 样本。
        if unsafe { set_rate(inst, 16_000) } != 0 {
            unsafe { free(inst) };
            unsafe { dlclose(lib) };
            return Err(PipeError::BackendUnavailable("libfvad 不接受 16 kHz"));
        }
        // webrtc_sensitivity 1–3 直接映射到 mode 1–3（越大越保守）。
        let mode = cfg.webrtc_sensitivity.clamp(1, 3) as c_int;
        if unsafe { set_mode(inst, mode) } != 0 {
            unsafe { free(inst) };
            unsafe { dlclose(lib) };
            return Err(PipeError::Internal("fvad_set_mode 失败"));
        }

        Ok(Self {
            lib,
            inst,
            fvad_free: free,
            fvad_reset: reset,
            fvad_process: process,
            frame_samples: 320,
        })
    }
}

impl Vad for WebrtcVad {
    fn frame_samples(&self) -> usize {
        self.frame_samples
    }

    fn is_speech(&mut self, frame: &[i16]) -> Result<bool, VadError> {
        if frame.len() != self.frame_samples {
            return Err("webrtc: 帧长与 20 ms 不一致");
        }
        match unsafe { (self.fvad_process)(self.inst, frame.as_ptr(), frame.len()) } {
            1 => Ok(true),
            0 => Ok(false),
            _ => Err("webrtc: fvad_process 返回错误"),
        }
    }

    fn reset(&mut self) {
        unsafe { (self.fvad_reset)(self.inst) };
    }
}

impl Drop for WebrtcVad {
    fn drop(&mut self) {
        unsafe {
            (self.fvad_free)(self.inst);
            dlclose(self.lib);
        }
    }
}
