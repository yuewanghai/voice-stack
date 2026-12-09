//! Silero VAD v6 适配层：hop 512 + 64 context = 576 模型输入。
//!
//! 只做“第二道门”：原始 RMS/peak 仍是候选发现器，VAD 只负责否决按键声、
//! 底噪和启动瞬态。模型推理在独立线程里做，绝不进 PipeWire RT 回调。
//! ORT 缺失、模型损坏或版本不兼容时返回错误，由调用方回退到原始能量门。

use std::ffi::CString;
use std::os::raw::{c_char, c_int, c_void};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::PathBuf;
use std::sync::OnceLock;

use sha2::{Digest, Sha256};

const MODEL_BYTES: &[u8] = include_bytes!("../models/silero_vad.onnx");
pub const MODEL_SHA256: &str = "f6f4407b41e05e277e7f5cfd9b9ae957b1dfe763c6076a934734c0b448e09b31";
pub const FRAME_SAMPLES: usize = 512;
pub const CONTEXT_SAMPLES: usize = 64;
pub const INPUT_SAMPLES: usize = FRAME_SAMPLES + CONTEXT_SAMPLES;
pub const STATE_SAMPLES: usize = 2 * 1 * 128;

const RTLD_NOW: c_int = 2;
const RTLD_LOCAL: c_int = 0;

extern "C" {
    fn dlopen(filename: *const c_char, flag: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const u8) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> c_int;
}

static ORT_INIT: OnceLock<Result<(), String>> = OnceLock::new();

fn sha256_hex(bytes: &[u8]) -> String {
    let digest = Sha256::digest(bytes);
    let mut out = String::with_capacity(64);
    for b in digest {
        use std::fmt::Write;
        let _ = write!(out, "{b:02x}");
    }
    out
}

fn open_path(path: &std::path::Path) -> Option<*mut c_void> {
    let c = CString::new(path.to_string_lossy().as_bytes()).ok()?;
    let h = unsafe { dlopen(c.as_ptr(), RTLD_NOW | RTLD_LOCAL) };
    if h.is_null() {
        None
    } else {
        Some(h)
    }
}

/// ORT C API 入口。只用于版本判断，不用于推理。
#[repr(C)]
struct OrtApiBase {
    get_api: unsafe extern "C" fn(u32) -> *const c_void,
    get_version_string: unsafe extern "C" fn() -> *const c_char,
}

fn api_version_ok(h: *mut c_void) -> bool {
    let sym = match CString::new("OrtGetApiBase") {
        Ok(c) => c,
        Err(_) => return false,
    };
    let raw = unsafe { dlsym(h, sym.as_ptr() as *const u8) };
    if raw.is_null() {
        return false;
    }
    let get_base: unsafe extern "C" fn() -> *const OrtApiBase = unsafe { std::mem::transmute(raw) };
    let base = unsafe { get_base() };
    if base.is_null() {
        return false;
    }
    // rc.10 的 ORT_API_VERSION = 22。GetApi(22) 返回 NULL 说明库太旧。
    !unsafe { ((*base).get_api)(22) }.is_null()
}

/// 只按裸库名/常见目录查找，不搜索当前目录或可写目录。
fn onnxruntime_path() -> Option<PathBuf> {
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

fn init_ort() -> Result<(), String> {
    ORT_INIT
        .get_or_init(|| {
            let path = onnxruntime_path()
                .ok_or_else(|| "未找到 ONNX Runtime（需要 1.22.x / API 22）".to_string())?;
            // 先自己 dlopen 检查 API 版本，避免 ort 内部版本检查 panic 直接带走进程。
            let h = open_path(&path).ok_or_else(|| "ONNX Runtime 无法 dlopen".to_string())?;
            let ok = api_version_ok(h);
            unsafe { dlclose(h) };
            if !ok {
                return Err(format!(
                    "ONNX Runtime 版本不兼容（需要 1.22.x / API 22）：{}",
                    path.display()
                ));
            }
            match catch_unwind(AssertUnwindSafe(|| {
                ort::init_from(path.to_string_lossy().to_string())
                    .commit()
                    .map(|_| ())
                    .map_err(|e| e.to_string())
            })) {
                Ok(v) => v,
                Err(_) => Err("ONNX Runtime 初始化崩溃（版本不兼容）".to_string()),
            }
        })
        .clone()
}

pub struct SileroVad {
    session: ort::session::Session,
    input_tensor: ort::value::Tensor<f32>,
    state_tensor: ort::value::Tensor<f32>,
    sr_tensor: ort::value::Tensor<i64>,
    /// 官方 wrapper：512 新样本 + 64 历史 context = 576。
    context: [f32; CONTEXT_SAMPLES],
    threshold: f32,
}

impl SileroVad {
    pub fn load(threshold: f32) -> Result<Self, String> {
        init_ort()?;
        let actual = sha256_hex(MODEL_BYTES);
        if !actual.eq_ignore_ascii_case(MODEL_SHA256) {
            return Err("Silero 模型 SHA256 校验失败".to_string());
        }

        let session = ort::session::Session::builder()
            .map_err(|e| format!("ONNX Runtime 会话创建失败: {e}"))?
            .with_intra_threads(1)
            .map_err(|e| format!("ORT 线程配置失败: {e}"))?
            .with_inter_threads(1)
            .map_err(|e| format!("ORT 线程配置失败: {e}"))?
            .commit_from_memory(MODEL_BYTES)
            .map_err(|e| format!("Silero 模型加载失败: {e}"))?;

        let input_tensor = ort::value::Tensor::from_array((
            [1usize, INPUT_SAMPLES],
            vec![0.0f32; INPUT_SAMPLES].into_boxed_slice(),
        ))
        .map_err(|e| format!("Silero 输入张量创建失败: {e}"))?;
        let state_tensor = ort::value::Tensor::from_array((
            [2usize, 1usize, 128usize],
            vec![0.0f32; STATE_SAMPLES].into_boxed_slice(),
        ))
        .map_err(|e| format!("Silero 状态张量创建失败: {e}"))?;
        let sr_tensor = ort::value::Tensor::from_array((
            (),
            vec![16_000i64].into_boxed_slice(),
        ))
        .map_err(|e| format!("Silero sr 张量创建失败: {e}"))?;

        Ok(Self {
            session,
            input_tensor,
            state_tensor,
            sr_tensor,
            context: [0.0; CONTEXT_SAMPLES],
            threshold,
        })
    }

    /// 每轮 provisional 开始时重置 state，并把按下前 64 个样本作为 context。
    /// 只重置模型状态，不改变音频路径；不会给 ASR 增加 pre-roll。
    pub fn reset_with_context(&mut self, context: &[f32]) {
        let n = context.len().min(CONTEXT_SAMPLES);
        self.context.fill(0.0);
        self.context[..n].copy_from_slice(&context[..n]);
        if let Ok((_, state)) = self.state_tensor.try_extract_tensor_mut::<f32>() {
            state.fill(0.0);
        }
    }

    /// 512 个新样本 + 64 context = 576。返回 speech probability。
    pub fn infer(&mut self, frame: &[i16]) -> Result<f32, String> {
        if frame.len() != FRAME_SAMPLES {
            return Err("silero: 帧长必须是 512".to_string());
        }
        let mut next_context = [0.0f32; CONTEXT_SAMPLES];
        {
            let (_, input) = self
                .input_tensor
                .try_extract_tensor_mut::<f32>()
                .map_err(|e| format!("Silero 输入张量读取失败: {e}"))?;
            input[..CONTEXT_SAMPLES].copy_from_slice(&self.context);
            for (i, &s) in frame.iter().enumerate() {
                input[CONTEXT_SAMPLES + i] = s as f32 / 32768.0;
            }
            next_context.copy_from_slice(&input[FRAME_SAMPLES..INPUT_SAMPLES]);
        }

        let outputs = self
            .session
            .run(ort::inputs![
                "input" => &self.input_tensor,
                "state" => &self.state_tensor,
                "sr" => &self.sr_tensor,
            ])
            .map_err(|e| format!("Silero 推理失败: {e}"))?;
        let (_, probs) = outputs["output"]
            .try_extract_tensor::<f32>()
            .map_err(|e| format!("Silero 输出读取失败: {e}"))?;
        let prob = probs.first().copied().unwrap_or(0.0);
        if let Ok((_, next)) = outputs["stateN"].try_extract_tensor::<f32>() {
            if let Ok((_, state)) = self.state_tensor.try_extract_tensor_mut::<f32>() {
                if next.len() == state.len() {
                    state.copy_from_slice(next);
                }
            }
        }
        self.context = next_context;
        Ok(prob)
    }

    pub fn threshold(&self) -> f32 {
        self.threshold
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn embedded_model_sha_matches() {
        assert_eq!(sha256_hex(MODEL_BYTES), MODEL_SHA256);
        assert_eq!(INPUT_SAMPLES, 576);
    }

    #[test]
    #[ignore = "需要 ORT_DYLIB_PATH 指向 1.22.x；用于本机冒烟"]
    fn silero_loads_and_scores_silence() {
        let mut vad = SileroVad::load(0.5).expect("Silero V6 应能加载");
        vad.reset_with_context(&[0.0; CONTEXT_SAMPLES]);
        let frame = vec![0i16; FRAME_SAMPLES];
        for i in 0..8 {
            let p = vad.infer(&frame).expect("推理应成功");
            println!("silence window {i}: prob={p:.4}");
            assert!(p < 0.5, "纯静音不应被判为语音");
        }
    }
}
