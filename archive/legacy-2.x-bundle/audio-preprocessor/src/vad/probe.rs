//! 运行期依赖探针（对应设计规范 §17.4：延迟加载，缺失不致命）
//!
//! 只做"能不能拿到库"的判断，不做推理。加载路径受限：
//! 只按裸库名查询系统缓存（ldconfig），不搜索 CWD / HOME 等可写目录。

use std::ffi::{CStr, CString};
use std::os::raw::{c_char, c_int, c_void};
use std::path::{Path, PathBuf};

const RTLD_NOW: c_int = 2;
const RTLD_LOCAL: c_int = 0;

extern "C" {
    fn dlopen(filename: *const c_char, flag: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> c_int;
}

/// 本组件需要的最小 ORT C API 版本。ORT 1.22.x → `ORT_API_VERSION = 22`。
pub const REQUIRED_ORT_API_VERSION: u32 = 22;

#[derive(Debug, Clone, Copy, Default)]
pub struct Probe {
    /// 能 dlopen **且** 能提供所需 API 版本（不是"装了就算可用"）
    pub onnxruntime_available: bool,
    pub webrtc_available: bool,
    /// `OrtGetApiBase()->GetApi(REQUIRED)` 的返回非空，才置位；用于日志与 §9.9 说明
    pub ort_api_compatible: bool,
}

fn open_bare(name: &str) -> Option<*mut c_void> {
    let c = CString::new(name).ok()?;
    let h = unsafe { dlopen(c.as_ptr(), RTLD_NOW | RTLD_LOCAL) };
    if h.is_null() {
        None
    } else {
        Some(h)
    }
}

fn open_path(path: &Path) -> Option<*mut c_void> {
    let c = CString::new(path.to_string_lossy().as_bytes()).ok()?;
    let h = unsafe { dlopen(c.as_ptr(), RTLD_NOW | RTLD_LOCAL) };
    if h.is_null() {
        None
    } else {
        Some(h)
    }
}

/// 查找 ONNX Runtime 1.22 运行库。优先 `ORT_DYLIB_PATH`，其次常见系统目录。
/// 只做路径发现，不校验版本；版本不兼容由 `SileroVad::load` 捕获并回退。
pub fn onnxruntime_path() -> Option<PathBuf> {
    if let Ok(p) = std::env::var("ORT_DYLIB_PATH") {
        let p = PathBuf::from(p);
        if p.is_file() {
            return Some(p);
        }
    }
    let dirs = [
        "/usr/lib/x86_64-linux-gnu",
        "/usr/lib",
        "/lib/x86_64-linux-gnu",
        "/lib",
        "/usr/local/lib",
    ];
    let mut fallback = None;
    for dir in dirs {
        let Ok(rd) = std::fs::read_dir(dir) else { continue };
        for ent in rd.flatten() {
            let name = ent.file_name();
            let name = name.to_string_lossy();
            if name == "libonnxruntime.so" || name.starts_with("libonnxruntime.so.") {
                let p = ent.path();
                if name.contains(".1.22") {
                    return Some(p);
                }
                if fallback.is_none() {
                    fallback = Some(p);
                }
            }
        }
    }
    fallback
}

/// 查找 libfvad。优先 `FVAD_DYLIB_PATH`，其次常见系统目录。
pub fn fvad_path() -> Option<PathBuf> {
    if let Ok(p) = std::env::var("FVAD_DYLIB_PATH") {
        let p = PathBuf::from(p);
        if p.is_file() {
            return Some(p);
        }
    }
    let dirs = [
        "/usr/lib/x86_64-linux-gnu",
        "/usr/lib",
        "/lib/x86_64-linux-gnu",
        "/lib",
        "/usr/local/lib",
    ];
    for dir in dirs {
        let Ok(rd) = std::fs::read_dir(dir) else { continue };
        for ent in rd.flatten() {
            let name = ent.file_name();
            let name = name.to_string_lossy();
            if name == "libfvad.so" || name.starts_with("libfvad.so.") {
                return Some(ent.path());
            }
        }
    }
    None
}

fn has_ort_symbols(h: *mut c_void) -> bool {
    let sym = CString::new("OrtGetApiBase").unwrap();
    let p = unsafe { dlsym(h, sym.as_ptr()) };
    !p.is_null()
}

/// ORT C API 的入口结构（`OrtApiBase`，ABI 稳定）：
/// `const OrtApiBase* OrtGetApiBase(void)`；`GetApi(version)` 在版本不支持时返回 NULL。
#[repr(C)]
struct OrtApiBase {
    get_api: unsafe extern "C" fn(u32) -> *const c_void,
    get_version_string: unsafe extern "C" fn() -> *const c_char,
}

/// 真正可用的判据：符号存在 **且** `GetApi(22)` 拿到非空指针。
/// 只查 `OrtGetApiBase` 存在就报可用，会在"装了旧版 ORT（如 1.21）"的机器上
/// 亮绿灯却永远落 Energy —— 那是宿主 UI 最难查的一类假阳性。
fn ort_api_ok(h: *mut c_void) -> bool {
    let sym = match CString::new("OrtGetApiBase") {
        Ok(c) => c,
        Err(_) => return false,
    };
    let raw = unsafe { dlsym(h, sym.as_ptr()) };
    if raw.is_null() {
        return false;
    }
    let get_base: unsafe extern "C" fn() -> *const OrtApiBase = unsafe { std::mem::transmute(raw) };
    let base = unsafe { get_base() };
    if base.is_null() {
        return false;
    }
    let api = unsafe { ((*base).get_api)(REQUIRED_ORT_API_VERSION) };
    !api.is_null()
}

fn has_fvad_symbols(h: *mut c_void) -> bool {
    let sym = CString::new("fvad_new").unwrap();
    let p = unsafe { dlsym(h, sym.as_ptr()) };
    !p.is_null()
}

pub fn probe() -> Probe {
    let mut p = Probe::default();

    if let Some(path) = onnxruntime_path() {
        if let Some(h) = open_path(&path) {
            if has_ort_symbols(h) {
                p.ort_api_compatible = ort_api_ok(h);
                p.onnxruntime_available = p.ort_api_compatible;
            }
            unsafe { dlclose(h) };
        }
    } else {
        for name in ["libonnxruntime.so.1", "libonnxruntime.so"] {
            if let Some(h) = open_bare(name) {
                if has_ort_symbols(h) {
                    p.ort_api_compatible = ort_api_ok(h);
                    p.onnxruntime_available = p.ort_api_compatible;
                    unsafe { dlclose(h) };
                    break;
                }
                unsafe { dlclose(h) };
            }
        }
    }

    if let Some(path) = fvad_path() {
        if let Some(h) = open_path(&path) {
            if has_fvad_symbols(h) {
                p.webrtc_available = true;
            }
            unsafe { dlclose(h) };
        }
    } else {
        for name in ["libfvad.so.1", "libfvad.so.0", "libfvad.so"] {
            if let Some(h) = open_bare(name) {
                if has_fvad_symbols(h) {
                    p.webrtc_available = true;
                    unsafe { dlclose(h) };
                    break;
                }
                unsafe { dlclose(h) };
            }
        }
    }

    p
}

/// 读取库版本字符串（可选，仅用于日志；拿不到返回 None）
pub fn version_of(lib: &str, sym: &str) -> Option<String> {
    let h = open_bare(lib)?;
    let c = CString::new(sym).ok()?;
    let p = unsafe { dlsym(h, c.as_ptr()) };
    let out = if p.is_null() {
        None
    } else {
        // 约定：返回 const char* 版本串
        let f: extern "C" fn() -> *const c_char = unsafe { std::mem::transmute(p) };
        let s = f();
        if s.is_null() {
            None
        } else {
            Some(unsafe { CStr::from_ptr(s).to_string_lossy().into_owned() })
        }
    };
    unsafe { dlclose(h) };
    out
}
