//! Silero VAD V6 适配层：hop 512 样本（32 ms）+ 64 样本 context = 576 模型输入，
//! ONNX Runtime 1.22.x，load-dynamic。
//!
//! 模型默认内嵌（`models/silero_vad.onnx`，SHA256 固定），也可通过
//! `silero_model_path` 加载外部文件；外部文件若配置了 SHA256 则强校验。
//! 未接 ORT / 模型损坏时返回 `BackendUnavailable` / `ModelInvalid`，由上层
//! 决定回退 Energy 或显式报错，绝不伪装成 Silero。

use std::ffi::{CStr, CString};
use std::io::Read;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::{Mutex, OnceLock};

use sha2::{Digest, Sha256};

use crate::config::Config;
use crate::pipeline::PipeError;
use crate::vad::{Vad, VadError};

const MODEL_BYTES: &[u8] = include_bytes!("../../models/silero_vad.onnx");
pub const EMBEDDED_SHA256: &str = "f6f4407b41e05e277e7f5cfd9b9ae957b1dfe763c6076a934734c0b448e09b31";
pub const MODEL_SOURCE: &str = "embedded";

static ORT_INIT: OnceLock<Result<(), String>> = OnceLock::new();

/// 实际加载成功的模型元信息：source ∈ {"embedded","external"}，sha 为小写十六进制。
///
/// 两条硬约束：
/// 1. **可覆盖**：同一进程内先加载内嵌模型、后换外部模型时，必须报告最新那一份，
///    因此用 `Mutex<Option<..>>` 而不是 `OnceLock`（`set` 失败会被静默忽略）。
/// 2. **NUL 结尾**：对外暴露的是 C 字符串，`String` 的 64 字节十六进制没有 `\0`，
///    直接 `as_ptr()` 会让宿主的 `strlen` 越界读取，所以这里存 `&'static CStr`。
///
/// 每次加载成功都会 leak 一份 `CString`（约 70 B）：指针必须终身有效，
/// 否则宿主缓存的 `const char*` 会在下一次换模型后悬垂。
static LOADED_META: Mutex<Option<(&'static CStr, &'static CStr)>> = Mutex::new(None);

fn leak_cstr(s: &str) -> &'static CStr {
    let owned = CString::new(s).unwrap_or_default();
    Box::leak(Box::new(owned))
}

fn store_meta(source: &str, sha: &str) {
    let src = if source == "external" { "external" } else { "embedded" };
    if let Ok(mut g) = LOADED_META.lock() {
        *g = Some((leak_cstr(src), leak_cstr(sha)));
    }
}

/// 返回（source, SHA256）的 C 字符串指针。只反映"最近一次真实加载成功的那一份"。
pub fn loaded_meta() -> Option<(&'static CStr, &'static CStr)> {
    LOADED_META.lock().ok().and_then(|g| *g)
}

fn sha256_hex(bytes: &[u8]) -> String {
    let digest = Sha256::digest(bytes);
    let mut out = String::with_capacity(64);
    for b in digest {
        use std::fmt::Write;
        let _ = write!(out, "{b:02x}");
    }
    out
}

fn init_ort() -> Result<(), String> {
    ORT_INIT
        .get_or_init(|| {
            let path = crate::vad::probe::onnxruntime_path()
                .ok_or_else(|| "未找到 ONNX Runtime（1.22.x）".to_string())?;
            // rc.10 的版本检查在 commit 内会 panic；隔离在 catch_unwind 里，
            // 让上层可以安全回退 Energy，而不是把宿主进程带走。
            match catch_unwind(AssertUnwindSafe(|| {
                ort::init_from(path.to_string_lossy().to_string())
                    .commit()
                    .map(|_| ())
                    .map_err(|e| e.to_string())
            })) {
                Ok(v) => v,
                Err(_) => Err("ONNX Runtime 版本不兼容（需要 1.22.x）".to_string()),
            }
        })
        .clone()
}

pub struct SileroVad {
    session: ort::session::Session,
    input_tensor: ort::value::Tensor<f32>,
    state_tensor: ort::value::Tensor<f32>,
    sr_tensor: ort::value::Tensor<i64>,
    /// 官方 wrapper：512 新样本 + 64 历史 context = 576 模型输入。
    context: [f32; 64],
    threshold: f32,
    frame_samples: usize,
}

impl SileroVad {
    pub fn load(cfg: &Config) -> Result<Self, PipeError> {
        init_ort().map_err(|_| PipeError::BackendUnavailable("ONNX Runtime 加载失败或版本不兼容"))?;

        let (bytes, source) = if cfg.silero_model_path.is_empty() {
            (MODEL_BYTES.to_vec(), MODEL_SOURCE)
        } else {
            let mut f = std::fs::File::open(&cfg.silero_model_path)
                .map_err(|_| PipeError::ModelInvalid("Silero 模型文件不存在"))?;
            let mut buf = Vec::new();
            f.read_to_end(&mut buf)
                .map_err(|_| PipeError::ModelInvalid("Silero 模型读取失败"))?;
            (buf, "external")
        };

        let actual = sha256_hex(&bytes);
        let expected = if cfg.silero_model_sha256.is_empty() {
            if source == MODEL_SOURCE {
                EMBEDDED_SHA256
            } else {
                ""
            }
        } else {
            cfg.silero_model_sha256.as_str()
        };
        if !expected.is_empty() && !actual.eq_ignore_ascii_case(expected) {
            return Err(PipeError::ModelInvalid("Silero 模型 SHA256 校验失败"));
        }

        let session = ort::session::Session::builder()
            .map_err(|_| PipeError::BackendUnavailable("ONNX Runtime 会话创建失败"))?
            .with_intra_threads(1)
            .map_err(|_| PipeError::Internal("ORT 线程配置失败"))?
            .with_inter_threads(1)
            .map_err(|_| PipeError::Internal("ORT 线程配置失败"))?
            .commit_from_memory(&bytes)
            .map_err(|_| PipeError::ModelInvalid("Silero 模型加载失败"))?;

        // 预分配张量：每帧只做 memcpy，不再构造/丢弃 Tensor。
        let input_tensor = ort::value::Tensor::from_array((
            [1usize, 576usize],
            vec![0.0f32; 576].into_boxed_slice(),
        ))
        .map_err(|_| PipeError::Internal("Silero 输入张量创建失败"))?;
        let state_tensor = ort::value::Tensor::from_array((
            [2usize, 1usize, 128usize],
            vec![0.0f32; 256].into_boxed_slice(),
        ))
        .map_err(|_| PipeError::Internal("Silero 状态张量创建失败"))?;
        let sr_tensor = ort::value::Tensor::from_array((
            (),
            vec![16_000i64].into_boxed_slice(),
        ))
        .map_err(|_| PipeError::Internal("Silero sr 张量创建失败"))?;

        store_meta(source, &actual);
        Ok(Self {
            session,
            input_tensor,
            state_tensor,
            sr_tensor,
            context: [0.0; 64],
            threshold: cfg.silero_threshold,
            frame_samples: 512,
        })
    }

    fn infer(&mut self, frame: &[i16]) -> ort::Result<f32> {
        // 512 新样本 + 64 历史 context = 576 模型输入；全部写进预分配张量。
        let mut next_context = [0.0f32; 64];
        {
            let (_, input) = self.input_tensor.try_extract_tensor_mut::<f32>()?;
            input[..64].copy_from_slice(&self.context);
            for (i, &s) in frame.iter().enumerate() {
                input[64 + i] = s as f32 / 32768.0;
            }
            next_context.copy_from_slice(&input[512..576]);
        }

        let outputs = self.session.run(ort::inputs![
            "input" => &self.input_tensor,
            "state" => &self.state_tensor,
            "sr" => &self.sr_tensor,
        ])?;
        let (_, probs) = outputs["output"].try_extract_tensor::<f32>()?;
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
}

impl Vad for SileroVad {
    fn frame_samples(&self) -> usize {
        self.frame_samples
    }

    fn is_speech(&mut self, frame: &[i16]) -> Result<bool, VadError> {
        if frame.len() != self.frame_samples {
            return Err("silero: 帧长与 hop 不一致");
        }
        match self.infer(frame) {
            Ok(prob) => Ok(prob >= self.threshold),
            Err(_) => Err("silero: ONNX 会话推理失败"),
        }
    }

    fn reset(&mut self) {
        if let Ok((_, state)) = self.state_tensor.try_extract_tensor_mut::<f32>() {
            state.fill(0.0);
        }
        self.context.fill(0.0);
    }
}

#[cfg(test)]
mod meta_tests {
    use super::*;

    #[test]
    fn meta_is_nul_terminated_and_overwrites() {
        let sha = "a".repeat(64);
        store_meta("embedded", &sha);
        let (src, got) = loaded_meta().expect("meta");
        assert_eq!(src.to_str().unwrap(), "embedded");
        // C 字符串契约：必须能直接 to_str，长度恰 64（不依赖分配器运气）
        assert_eq!(got.to_str().unwrap().len(), 64);

        store_meta("external", "b".repeat(64).as_str());
        let (src2, got2) = loaded_meta().expect("meta");
        assert_eq!(src2.to_str().unwrap(), "external", "后一次加载必须覆盖前一次");
        assert!(got2.to_str().unwrap().starts_with('b'));
    }
}
