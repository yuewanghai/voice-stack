//! 配置解析与校验（对应设计规范 §10、§10.1）
//!
//! 组件只解析属于自己的 JSON 配置；`session_connect_deadline_ms` 等宿主策略参数
//! 不在本结构体内（§10.1 明确由宿主持有）。

pub const DEFAULT_FRAME_MS: u32 = 128;
/// Route B：分帧档位与 VAD 后端强绑定（Silero→128，WebRTC→100）。
/// 160 ms 不再开放：它与两套 VAD 都无法形成稳定配对，仅在批量实验里出现过。
pub const ALLOWED_FRAME_MS: [u32; 2] = [100, 128];
pub const DEFAULT_PRE_ROLL_MS: u32 = 192;
pub const DEFAULT_MS_96: u32 = 96;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FramePolicy {
    Auto,
    Explicit(u32),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BackendPolicy {
    Auto,
    Silero,
    Webrtc,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FallbackPolicy {
    /// 联动切 webrtc + 100 ms（默认）
    Linked,
    /// 保持档位，允许碎片
    Keep,
    /// 不降级，返回 2005
    Off,
}

#[derive(Debug, Clone)]
pub struct Config {
    pub in_sample_rate: u32,
    pub in_channels: u8,
    pub frame: FramePolicy,
    pub vad_backend: BackendPolicy,
    pub fallback: FallbackPolicy,
    pub silero_model_path: String,
    pub silero_model_sha256: String,
    pub silero_threshold: f32,
    /// 0=error / 1=warn / 2=info / 3=debug，供宿主统一日志级别
    pub log_level: u8,
    pub min_speech_ms: u32,
    pub speech_pad_ms: u32,
    pub pre_roll_ms: u32,
    pub webrtc_sensitivity: u8,
    pub infer_budget_ms: u32,
    pub rms_emit_ms: u32,
    pub output_buffer_ms: u32,
    pub vad_gate_audio: bool,
}

impl Default for Config {
    fn default() -> Self {
        Self {
            in_sample_rate: 48_000,
            in_channels: 2,
            frame: FramePolicy::Auto,
            vad_backend: BackendPolicy::Auto,
            fallback: FallbackPolicy::Linked,
            silero_model_path: String::new(),
            silero_model_sha256: String::new(),
            silero_threshold: 0.5,
            log_level: 2,
            min_speech_ms: DEFAULT_MS_96,
            speech_pad_ms: DEFAULT_MS_96,
            pre_roll_ms: DEFAULT_PRE_ROLL_MS,
            webrtc_sensitivity: 2,
            infer_budget_ms: 3,
            rms_emit_ms: 32,
            output_buffer_ms: 3_000,
            vad_gate_audio: false,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ConfigError {
    Bad(String),
}

impl std::fmt::Display for ConfigError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            ConfigError::Bad(s) => write!(f, "{s}"),
        }
    }
}

fn bad<T>(msg: impl Into<String>) -> Result<T, ConfigError> {
    Err(ConfigError::Bad(msg.into()))
}

/// 极简 JSON 解析：只支持扁平对象的 string / number / bool。
/// 复杂嵌套或数组一律 `InvalidConfig`——配置文件是契约，不做容错猜测。
fn parse_flat_json(src: &str) -> Result<Vec<(String, JVal)>, ConfigError> {
    let b: Vec<char> = src.chars().collect();
    let mut i = 0usize;
    skip_ws(&b, &mut i);
    if i >= b.len() || b[i] != '{' {
        return bad("配置必须是 JSON 对象");
    }
    i += 1;
    let mut out = Vec::new();
    loop {
        skip_ws(&b, &mut i);
        if i >= b.len() {
            return bad("JSON 提前结束");
        }
        if b[i] == '}' {
            i += 1;
            break;
        }
        let key = parse_string(&b, &mut i)?;
        skip_ws(&b, &mut i);
        if i >= b.len() || b[i] != ':' {
            return bad(format!("键 {key} 后缺冒号"));
        }
        i += 1;
        skip_ws(&b, &mut i);
        let val = parse_value(&b, &mut i)?;
        out.push((key, val));
        skip_ws(&b, &mut i);
        if i < b.len() && b[i] == ',' {
            i += 1;
            continue;
        }
        if i < b.len() && b[i] == '}' {
            i += 1;
            break;
        }
        return bad("JSON 对象分隔符错误");
    }
    skip_ws(&b, &mut i);
    if i != b.len() {
        return bad("JSON 尾部有冗余内容");
    }
    Ok(out)
}

#[derive(Debug, Clone, PartialEq)]
enum JVal {
    Str(String),
    Num(f64),
    Bool(bool),
}

fn skip_ws(b: &[char], i: &mut usize) {
    while *i < b.len() && (b[*i] == ' ' || b[*i] == '\n' || b[*i] == '\t' || b[*i] == '\r') {
        *i += 1;
    }
}

fn parse_string(b: &[char], i: &mut usize) -> Result<String, ConfigError> {
    if *i >= b.len() || b[*i] != '"' {
        return bad("期望字符串");
    }
    *i += 1;
    let mut s = String::new();
    while *i < b.len() {
        let c = b[*i];
        *i += 1;
        match c {
            '"' => return Ok(s),
            '\\' => {
                if *i >= b.len() {
                    return bad("转义未闭合");
                }
                let e = b[*i];
                *i += 1;
                match e {
                    'n' => s.push('\n'),
                    't' => s.push('\t'),
                    '"' => s.push('"'),
                    '\\' => s.push('\\'),
                    _ => return bad("不支持的转义"),
                }
            }
            _ => s.push(c),
        }
    }
    bad("字符串未闭合")
}

fn parse_value(b: &[char], i: &mut usize) -> Result<JVal, ConfigError> {
    if *i >= b.len() {
        return bad("值缺失");
    }
    match b[*i] {
        '"' => Ok(JVal::Str(parse_string(b, i)?)),
        't' => {
            let t: String = b[*i..(*i + 4).min(b.len())].iter().collect();
            if t == "true" {
                *i += 4;
                Ok(JVal::Bool(true))
            } else {
                bad("非法字面量")
            }
        }
        'f' => {
            let t: String = b[*i..(*i + 5).min(b.len())].iter().collect();
            if t == "false" {
                *i += 5;
                Ok(JVal::Bool(false))
            } else {
                bad("非法字面量")
            }
        }
        _ => {
            let mut s = String::new();
            while *i < b.len()
                && (b[*i].is_ascii_digit() || b[*i] == '-' || b[*i] == '.' || b[*i] == '+' || b[*i] == 'e' || b[*i] == 'E')
            {
                s.push(b[*i]);
                *i += 1;
            }
            s.parse::<f64>()
                .map(JVal::Num)
                .map_err(|_| ConfigError::Bad(format!("非法数字: {s}")))
        }
    }
}

impl Config {
    /// 判断两份配置在"VAD / 重采样 / 档位"维度上是否等价。
    /// 等价时 `apx_update_config` 走原地热更新，不必重建 ONNX 会话（省 2 MB 模型重载 + ORT 会话）。
    /// 等价并不要求全字段相同 —— `log_level` / `rms_emit_ms` / `infer_budget_ms` 不参与比较。
    pub fn same_vad_setup(&self, o: &Config) -> bool {
        self.in_sample_rate == o.in_sample_rate
            && self.in_channels == o.in_channels
            && self.frame == o.frame
            && self.vad_backend == o.vad_backend
            && self.fallback == o.fallback
            && self.silero_model_path == o.silero_model_path
            && self.silero_model_sha256 == o.silero_model_sha256
            && self.silero_threshold == o.silero_threshold
            && self.min_speech_ms == o.min_speech_ms
            && self.speech_pad_ms == o.speech_pad_ms
            && self.pre_roll_ms == o.pre_roll_ms
            && self.webrtc_sensitivity == o.webrtc_sensitivity
            && self.output_buffer_ms == o.output_buffer_ms
    }
    pub fn from_json(src: &str) -> Result<Self, ConfigError> {
        let base = Config::default();
        Self::merge_json(base, src)
    }

    /// 部分合并：未出现的字段保持原值（用于 `apx_update_config` 的 Idle 热更）。
    pub fn merge_json(mut base: Config, src: &str) -> Result<Self, ConfigError> {
        for (k, v) in parse_flat_json(src)? {
            match k.as_str() {
                "in_sample_rate" => base.in_sample_rate = take_u32(&v, &k)?,
                "in_channels" => base.in_channels = take_u8(&v, &k)?,
                "audio_frame_ms" => {
                    base.frame = match &v {
                        JVal::Str(s) if s == "auto" => FramePolicy::Auto,
                        JVal::Num(n) if n.is_finite() && n.fract() == 0.0 && *n >= 0.0 && *n <= 128.0 => {
                            FramePolicy::Explicit(*n as u32)
                        }
                        _ => return bad("audio_frame_ms 只接受 \"auto\" 或 100/128（160 已在 Route B 关闭）"),
                    }
                }
                "vad_backend" => {
                    base.vad_backend = match &v {
                        JVal::Str(s) => match s.as_str() {
                            "auto" => BackendPolicy::Auto,
                            "silero_v6" => BackendPolicy::Silero,
                            "webrtc" => BackendPolicy::Webrtc,
                            _ => return bad("vad_backend 非法"),
                        },
                        _ => return bad("vad_backend 必须是字符串"),
                    }
                }
                "vad_fallback_policy" => {
                    base.fallback = match &v {
                        JVal::Str(s) => match s.as_str() {
                            "linked" => FallbackPolicy::Linked,
                            "keep" => FallbackPolicy::Keep,
                            "off" => FallbackPolicy::Off,
                            _ => return bad("vad_fallback_policy 非法"),
                        },
                        _ => return bad("vad_fallback_policy 必须是字符串"),
                    }
                }
                "silero_model_path" => base.silero_model_path = take_str(&v, &k)?,
                "silero_model_sha256" => base.silero_model_sha256 = take_str(&v, &k)?,
                "silero_threshold" => base.silero_threshold = take_f32(&v, &k)?,
                "min_speech_ms" => base.min_speech_ms = take_u32(&v, &k)?,
                "speech_pad_ms" => base.speech_pad_ms = take_u32(&v, &k)?,
                "pre_roll_ms" => base.pre_roll_ms = take_u32(&v, &k)?,
                "webrtc_sensitivity" => base.webrtc_sensitivity = take_u8(&v, &k)?,
                "infer_budget_ms" => base.infer_budget_ms = take_u32(&v, &k)?,
                "rms_emit_ms" => base.rms_emit_ms = take_u32(&v, &k)?,
                "output_buffer_ms" => base.output_buffer_ms = take_u32(&v, &k)?,
                "vad_gate_audio" => base.vad_gate_audio = take_bool(&v, &k)?,
                "log_level" => {
                    let s = take_str(&v, &k)?;
                    base.log_level = match s.as_str() {
                        "error" => 0,
                        "warn" => 1,
                        "info" => 2,
                        "debug" => 3,
                        _ => return bad("log_level 非法"),
                    };
                }
                // 宿主侧参数若误写进组件配置，明确拒绝，避免"以为生效了"
                "session_connect_deadline_ms" | "task_started_timeout_ms" => {
                    return bad(format!("{k} 属宿主策略参数（§10.1），不接受出现在组件配置中"))
                }
                // 2.0.4：实测确认与 speech_pad_ms 是同一个旋钮（§15 第 5 项），不提供独立参数；
                // 保留专门报错而不是笼统"未知配置项"，便于宿主立刻改对。
                "silence_hold_ms" => {
                    return bad("silence_hold_ms 已并入 speech_pad_ms（语义等价，见设计 §15 第 5 项 / §20.11）；请改用 speech_pad_ms")
                }
                other => return bad(format!("未知配置项 {other}")),
            }
        }
        base.validate()?;
        Ok(base)
    }

    /// Route B：后端与档位强绑定。返回该后端唯一允许的档位（None = auto 待定）。
    pub fn paired_frame_ms(&self) -> Option<u32> {
        match self.vad_backend {
            BackendPolicy::Silero => Some(128),
            BackendPolicy::Webrtc => Some(100),
            BackendPolicy::Auto => None,
        }
    }

    pub fn validate(&self) -> Result<(), ConfigError> {
        if !matches!(self.in_sample_rate, 16_000 | 32_000 | 44_100 | 48_000) {
            return bad("in_sample_rate 只支持 16000/32000/44100/48000");
        }
        if !matches!(self.in_channels, 1 | 2) {
            return bad("in_channels 只支持 1/2");
        }
        if let FramePolicy::Explicit(ms) = self.frame {
            if !ALLOWED_FRAME_MS.contains(&ms) {
                return bad(format!("audio_frame_ms 只支持 100/128，实际 {ms}"));
            }
            // Route B：后端决定档位，不接受"后端 X + 档位 Y"的交叉配置
            if let Some(paired) = self.paired_frame_ms() {
                if ms != paired {
                    return bad(format!(
                        "vad_backend 与 audio_frame_ms 不匹配：该后端只允许 {paired} ms，实际 {ms} ms（Route B）"
                    ));
                }
            }
        }
        if !(32..=2000).contains(&self.min_speech_ms) {
            return bad("min_speech_ms 越界（32–2000）");
        }
        if !(32..=2000).contains(&self.speech_pad_ms) {
            return bad("speech_pad_ms 越界（32–2000）");
        }
        if !(32..=2000).contains(&self.pre_roll_ms) {
            return bad("pre_roll_ms 越界（32–2000）");
        }
        if self.pre_roll_ms > self.output_buffer_ms {
            return bad("pre_roll_ms 不得超过 output_buffer_ms");
        }
        if !(2..=8).contains(&self.infer_budget_ms) {
            return bad("infer_budget_ms 越界（2–8）");
        }
        if !(1_000..=5_000).contains(&self.output_buffer_ms) {
            return bad("output_buffer_ms 越界（1000–5000）");
        }
        if !(1..=3).contains(&self.webrtc_sensitivity) {
            return bad("webrtc_sensitivity 越界（1–3）");
        }
        if !(0.0..=1.0).contains(&self.silero_threshold) {
            return bad("silero_threshold 越界（0–1）");
        }
        if !(8..=200).contains(&self.rms_emit_ms) {
            return bad("rms_emit_ms 越界（8–200）");
        }
        if !self.silero_model_sha256.is_empty()
            && !(self.silero_model_sha256.len() == 64
                && self.silero_model_sha256.chars().all(|c| c.is_ascii_hexdigit()))
        {
            return bad("silero_model_sha256 必须是 64 位十六进制");
        }
        Ok(())
    }

    pub fn frame_ms(&self) -> u32 {
        match self.frame {
            FramePolicy::Explicit(ms) => ms,
            FramePolicy::Auto => DEFAULT_FRAME_MS,
        }
    }
}

fn take_u8(v: &JVal, k: &str) -> Result<u8, ConfigError> {
    let n = take_u32(v, k)?;
    if n > u8::MAX as u32 {
        return bad(format!("{k} 超出 u8 范围"));
    }
    Ok(n as u8)
}

fn take_u32(v: &JVal, k: &str) -> Result<u32, ConfigError> {
    match v {
        JVal::Num(n) if n.is_finite() && n.fract() == 0.0 && *n >= 0.0 && *n <= u32::MAX as f64 => {
            Ok(*n as u32)
        }
        _ => bad(format!("{k} 必须是非负整数")),
    }
}

fn take_f32(v: &JVal, k: &str) -> Result<f32, ConfigError> {
    match v {
        JVal::Num(n) => Ok(*n as f32),
        _ => bad(format!("{k} 必须是数字")),
    }
}

fn take_bool(v: &JVal, k: &str) -> Result<bool, ConfigError> {
    match v {
        JVal::Bool(b) => Ok(*b),
        _ => bad(format!("{k} 必须是布尔值")),
    }
}

fn take_str(v: &JVal, k: &str) -> Result<String, ConfigError> {
    match v {
        JVal::Str(s) => Ok(s.clone()),
        _ => bad(format!("{k} 必须是字符串")),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn defaults_match_spec() {
        let c = Config::default();
        assert_eq!(c.frame_ms(), 128);
        assert_eq!(c.pre_roll_ms, 192);
        assert_eq!(c.output_buffer_ms, 3000);
        assert_eq!(c.infer_budget_ms, 3);
        assert!(!c.vad_gate_audio);
    }

    #[test]
    fn explicit_frame_must_be_in_set() {
        // Route B 后只保留 100/128；160 与两套 VAD 都无法稳定配对，已关闭
        assert!(Config::from_json(r#"{"audio_frame_ms":160}"#).is_err());
        assert!(Config::from_json(r#"{"audio_frame_ms":120}"#).is_err());
        assert!(Config::from_json(r#"{"audio_frame_ms":128.5}"#).is_err());
        assert!(Config::from_json(r#"{"audio_frame_ms":"auto"}"#).is_ok());
    }

    #[test]
    fn route_b_pairing_is_enforced() {
        assert!(Config::from_json(r#"{"vad_backend":"silero_v6","audio_frame_ms":128}"#).is_ok());
        assert!(Config::from_json(r#"{"vad_backend":"silero_v6","audio_frame_ms":100}"#).is_err());
        assert!(Config::from_json(r#"{"vad_backend":"webrtc","audio_frame_ms":100}"#).is_ok());
        assert!(Config::from_json(r#"{"vad_backend":"webrtc","audio_frame_ms":128}"#).is_err());
        assert!(Config::from_json(r#"{"vad_backend":"auto","audio_frame_ms":100}"#).is_ok());
    }

    #[test]
    fn numeric_fields_are_range_checked_before_cast() {
        assert!(Config::from_json(r#"{"in_channels":257}"#).is_err());
        assert!(Config::from_json(r#"{"webrtc_sensitivity":257}"#).is_err());
        assert!(Config::from_json(r#"{"webrtc_sensitivity":4}"#).is_err());
        assert!(Config::from_json(r#"{"in_channels":2.7}"#).is_err());
    }

    #[test]
    fn host_params_rejected() {
        assert!(Config::from_json(r#"{"session_connect_deadline_ms":2500}"#).is_err());
    }

    #[test]
    fn partial_merge_keeps_others() {
        let c = Config::merge_json(Config::default(), r#"{"min_speech_ms":128}"#).unwrap();
        assert_eq!(c.min_speech_ms, 128);
        assert_eq!(c.frame_ms(), 128);
    }

    #[test]
    fn buffer_and_preroll_bounds() {
        assert!(Config::from_json(r#"{"output_buffer_ms":9000}"#).is_err());
        assert!(Config::from_json(r#"{"output_buffer_ms":2000,"pre_roll_ms":2500}"#).is_err());
        assert!(Config::from_json(r#"{"output_buffer_ms":3000,"pre_roll_ms":192}"#).is_ok());
    }

    #[test]
    fn json_parser_rejects_nesting() {
        assert!(Config::from_json(r#"{"a":{"b":1}}"#).is_err());
    }
}
