//! 会话配置、参数校验与上下文裁剪（§3.5、§3.6、§7.5、§9）。

use crate::error::CoreError;
use serde_json::Value;
use std::collections::HashMap;
use tokio_tungstenite::tungstenite::http::Uri;

/// 宿主音频分帧的默认档位（ms）。
///
/// 核心库不校验帧长、不做分块（§3.4），该值只用于两件事：按块时长折算 `queue_capacity`
/// 默认值，以及在整个任务启动时打一条容量诊断日志。实测三档对比见 §9.2。
pub(crate) const DEFAULT_AUDIO_FRAME_MS: u64 = 128;

/// 允许配置的音频分帧档位（ms）：100 / 128 / 160。三档实测结论见 §9.2。
pub(crate) const ALLOWED_AUDIO_FRAME_MS: [u64; 4] = [100, 128, 160, 192];

/// 音频缓冲目标时长（ms）：`queue_capacity` 的默认值按此目标折算，保持 20 s 量级的
/// 积压窗口不随块时长漂移（§9）。
pub(crate) const TARGET_QUEUE_MS: u64 = 20_000;

/// 尾帧帧数上限（§21.4）。
pub(crate) const MAX_TAIL_FRAMES: u32 = 8;

/// 启动期排空的单批帧数上限范围与默认值（§21.8）。
pub(crate) const MIN_FLUSH_BATCH_FRAMES: usize = 4;
pub(crate) const MAX_FLUSH_BATCH_FRAMES: usize = 64;
pub(crate) const DEFAULT_FLUSH_BATCH_FRAMES: usize = 16;

/// 节流闸门的积压阈值上限（§21.8）。
pub(crate) const MAX_FLUSH_BACKLOG_FRAMES: usize = 64;

/// 按块时长折算音频队列容量（帧数），至少 1。
pub(crate) fn capacity_for_frame_ms(frame_ms: u64) -> usize {
    let frames = TARGET_QUEUE_MS / frame_ms.max(1);
    (frames as usize).max(1)
}

/// 背压策略（§9）。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum BackpressurePolicy {
    /// 丢弃最旧音频帧，放入新帧（默认，实时语音优先）。
    DropOldest,
    /// 拒绝当前新帧，保留已入队内容完整。
    DropNewest,
    /// 不入队，返回队列满错误。
    Reject,
}

impl BackpressurePolicy {
    fn parse(s: &str) -> Result<Self, CoreError> {
        match s {
            "DropOldest" => Ok(Self::DropOldest),
            "DropNewest" => Ok(Self::DropNewest),
            "Reject" => Ok(Self::Reject),
            other => Err(CoreError::InvalidConfig(format!(
                "unknown backpressure policy: {other}"
            ))),
        }
    }
}

/// 内存可清零的密钥封装：drop 时覆写堆字节，避免残留在转储中（§11.7.7）。
/// 本期为占位封装，待接入 zeroize 后替换 `api_key` 普通 String 字段。
/// 会话配置。鉴权参数只在 `configure()` 时从内存接收，库不落盘（§11.7.1）。
#[derive(Debug, Clone)]
pub(crate) struct AsrConfig {
    pub api_key: String,
    pub endpoint: String,
    /// 是否请求云端下发中间结果（partial）。语音输入需要实时预编辑，默认开；
    /// 关掉后云端只在断句时回 final，`idle_timeout` 就只能靠 final 判活（v1.9 的教训）。
    pub intermediate_result_enabled: bool,
    pub disfluency_removal_enabled: bool,
    pub keep_dialect: bool,
    pub vad_model: String,
    pub vocabulary: HashMap<String, i64>,
    pub vocabulary_id: Option<String>,
    pub language_hints: Vec<String>,
    pub max_sentence_silence: i64,
    pub speech_noise_threshold: Option<f64>,
    pub heartbeat: bool,
    pub backpressure: BackpressurePolicy,
    pub queue_capacity: usize,
    /// 宿主音频分帧档位（ms）：100 / 128 / 160，默认 128（§3.4、§9.2）。
    /// 核心库按帧透传，不校验实际帧长；该值仅用于容量折算与诊断日志。
    pub audio_frame_ms: u64,
    /// `queue_capacity` 是否由 `audio_frame_ms` 自动折算（未显式配置时为 true）。
    /// 显式写入 `queue_capacity` 后置 false，后续改块时长不再覆盖该值。
    pub queue_capacity_auto: bool,
    /// 传输层 Ping 间隔（ms）；0 表示禁用（§4.5.4）。默认 30 s。
    pub ping_interval_ms: u64,
    /// Pong 应答等待窗口（ms），与 Ping 间隔解耦；默认 15 s，须 <= ping_interval_ms（§4.5.4）。
    pub pong_timeout_ms: u64,
    /// RMS 事件周期（毫秒）；0 关闭（§4.5）。
    pub rms_emit_ms: u32,
    /// 是否逐块发 `AUDIO_BLOCK`（调试/落盘用，默认关，§4.6.1）。
    pub emit_audio_blocks: bool,
    /// 本地写阻塞上界（毫秒），超时走断链（§18.3）。
    pub send_timeout_ms: u64,
    /// 服务端静默上界（毫秒），仅在有音频在途时生效，判定按 2×（§19.1）。
    pub idle_timeout_ms: u64,
    /// 中间结果节流周期（毫秒）；0 = 按服务端节奏（§19.4）。
    pub intermediate_emit_ms: u32,
    /// 连接预热：configure 后先建链不建任务（默认关，§19.3）。
    pub prewarm_connection: bool,
    /// `task-started` 前是否允许把启动缓冲立即上行（默认开，§21.10）。
    /// 服务端会把 `run-task` 后、`task-started` 前收到的二进制音频先缓冲；
    /// 仅当帧长短于 `run-task` 往返时才有实际首字收益，128 ms 档通常无增量。
    pub send_audio_before_task_started: bool,
    /// 断连后是否自动重连（§4.5.5）。
    pub auto_reconnect: bool,
    /// 自动重连次数上限。
    pub reconnect_max_attempts: u32,
    /// 连接握手超时（ms）。
    pub connect_timeout_ms: u64,
    /// 等待 task-started 超时（ms），兜底走 TIMEOUT 失败路径（§10.1）。
    pub task_started_timeout_ms: u64,
    /// 尾帧帧数：`finish_task` 后再补收 N 帧才发 finish-task；0 立即收尾（§21.4）。
    pub tail_frames: u32,
    /// 启动期排空的单批帧数：每批连发到此上限即让出执行权（§21.8）。
    pub flush_batch_frames: usize,
    /// 节流闸门：积压超过该帧数才按 `flush_catchup_x` 分批发；0 = 不限速（§21.8）。
    pub flush_backlog_frames: usize,
    /// 节流时的上行倍率（相对实时），仅当 `flush_backlog_frames > 0` 生效（§21.8）。
    pub flush_catchup_x: f64,
}

impl Default for AsrConfig {
    fn default() -> Self {
        Self {
            api_key: String::new(),
            endpoint: String::new(),
            intermediate_result_enabled: true,
            disfluency_removal_enabled: false,
            keep_dialect: false,
            vad_model: "far_field_meeting_16k".to_string(),
            vocabulary: HashMap::new(),
            vocabulary_id: None,
            language_hints: Vec::new(),
            // 按压式语音输入默认 1200 ms：容忍句中换气/思考停顿，同时保留
            // 真实句末停顿的切句能力；松键收尾仍由 finish-task 兜底。
            max_sentence_silence: 1200,
            speech_noise_threshold: None,
            heartbeat: false,
            backpressure: BackpressurePolicy::DropOldest,
            // 默认 128 ms × 20 s ≈ 156 帧：块时长变更不再让积压窗口静默漂移（§9、§9.2）。
            queue_capacity: capacity_for_frame_ms(DEFAULT_AUDIO_FRAME_MS),
            audio_frame_ms: DEFAULT_AUDIO_FRAME_MS,
            queue_capacity_auto: true,
            // 默认 30 s：实测本端点空闲约 61–66 s 回收，30 s ping 可越过断点且 pong 无丢失；
            // 静音音频保活（heartbeat）默认关闭，配置插槽保留，是否启用待账单核对（§4.5.4）。
            ping_interval_ms: 30_000,
            // 15 s：实测首个 Pong 最慢 4.0 s（服务端对控制帧处理有惰性），15 s 留约 4 倍余量；
            // 窗口必须短于 Ping 间隔，否则 deadline 会跨到下一次发送之后、失去“一 Ping 一判”的对应关系。
            pong_timeout_ms: 15_000,
            rms_emit_ms: 32,
            emit_audio_blocks: false,
            send_timeout_ms: 3_000,
            idle_timeout_ms: 3_000,
            intermediate_emit_ms: 0,
            prewarm_connection: false,
            send_audio_before_task_started: true,
            auto_reconnect: true,
            reconnect_max_attempts: 3,
            connect_timeout_ms: 10_000,
            task_started_timeout_ms: 15_000,
            // 任务边界默认关闭：行为与 3.0.5 完全一致，由宿主显式开启（§21.9）。
            tail_frames: 0,
            // 排空默认不限速：积压的现实规模只有 2–3 帧，显式节流只会拖慢本次话语上行（§21.8）。
            flush_batch_frames: DEFAULT_FLUSH_BATCH_FRAMES,
            flush_backlog_frames: 0,
            flush_catchup_x: 2.0,
        }
    }
}

impl AsrConfig {
    /// 从 JSON 解析并校验。`allow_auth` 为 false 时（热更路径）不接受鉴权字段。
    pub(crate) fn from_json(json: &str, allow_auth: bool) -> Result<Self, CoreError> {
        let mut cfg = Self::default();
        Self::apply_json(&mut cfg, json, allow_auth)?;
        Ok(cfg)
    }

    /// 基于既有配置做部分 merge：仅覆盖 JSON 中出现的任务级字段，未提及字段保留旧值（§7.5）。
    /// 鉴权字段在 `allow_auth=false` 时不参与 merge，沿用旧值。
    pub(crate) fn merge_json(base: &Self, json: &str, allow_auth: bool) -> Result<Self, CoreError> {
        let mut cfg = base.clone();
        Self::apply_json(&mut cfg, json, allow_auth)?;
        Ok(cfg)
    }

    /// 把 JSON 中出现的字段写入既有配置；未提及字段保持不变。
    fn apply_json(cfg: &mut Self, json: &str, allow_auth: bool) -> Result<(), CoreError> {
        let v: Value = serde_json::from_str(json)
            .map_err(|e| CoreError::InvalidConfig(format!("JSON 解析失败: {e}")))?;
        let obj = v
            .as_object()
            .ok_or_else(|| CoreError::InvalidConfig("配置须为 JSON 对象".to_string()))?;

        for (key, value) in obj {
            match key.as_str() {
                "api_key" => {
                    if !allow_auth {
                        return Err(CoreError::InvalidState(
                            "鉴权参数 api_key 不可热换，需重建会话".to_string(),
                        ));
                    }
                    let s = value
                        .as_str()
                        .ok_or_else(|| CoreError::InvalidConfig("api_key 须为字符串".to_string()))?;
                    cfg.api_key = s.to_string();
                }
                "endpoint" => {
                    if !allow_auth {
                        return Err(CoreError::InvalidState(
                            "鉴权参数 endpoint 不可热换，需重建会话".to_string(),
                        ));
                    }
                    let s = value
                        .as_str()
                        .ok_or_else(|| CoreError::InvalidConfig("endpoint 须为字符串".to_string()))?;
                    cfg.endpoint = s.to_string();
                }
                "intermediate_result_enabled" => {
                    cfg.intermediate_result_enabled = value.as_bool().ok_or_else(|| {
                        CoreError::InvalidConfig("intermediate_result_enabled 须为布尔".to_string())
                    })?;
                }
                "disfluency_removal_enabled" => {
                    cfg.disfluency_removal_enabled = value.as_bool().ok_or_else(|| {
                        CoreError::InvalidConfig("disfluency_removal_enabled 须为布尔".to_string())
                    })?;
                }
                "keep_dialect" => {
                    cfg.keep_dialect = value
                        .as_bool()
                        .ok_or_else(|| CoreError::InvalidConfig("keep_dialect 须为布尔".to_string()))?;
                }
                "vad_model" => {
                    let s = value
                        .as_str()
                        .ok_or_else(|| CoreError::InvalidConfig("vad_model 须为字符串".to_string()))?;
                    cfg.vad_model = s.to_string();
                }
                "vocabulary" => {
                    let map = value
                        .as_object()
                        .ok_or_else(|| CoreError::InvalidConfig("vocabulary 须为对象".to_string()))?;
                    for (word, weight) in map {
                        let w = weight
                            .as_i64()
                            .ok_or_else(|| CoreError::InvalidConfig("热词权重须为整数".to_string()))?;
                        cfg.vocabulary.insert(word.clone(), w);
                    }
                }
                "vocabulary_id" => {
                    cfg.vocabulary_id = match value.as_str() {
                        Some(s) => Some(s.to_string()),
                        None if value.is_null() => None,
                        None => {
                            return Err(CoreError::InvalidConfig("vocabulary_id 须为字符串".to_string()))
                        }
                    };
                }
                "language_hints" => {
                    let arr = value
                        .as_array()
                        .ok_or_else(|| CoreError::InvalidConfig("language_hints 须为数组".to_string()))?;
                    cfg.language_hints = arr
                        .iter()
                        .map(|x| {
                            x.as_str()
                                .map(|s| s.to_string())
                                .ok_or_else(|| CoreError::InvalidConfig("language_hints 项须为字符串".to_string()))
                        })
                        .collect::<Result<Vec<_>, _>>()?;
                }
                "max_sentence_silence" => {
                    cfg.max_sentence_silence = value.as_i64().ok_or_else(|| {
                        CoreError::InvalidConfig("max_sentence_silence 须为整数".to_string())
                    })?;
                }
                "speech_noise_threshold" => {
                    cfg.speech_noise_threshold = match value {
                        Value::Null => None,
                        _ => Some(value.as_f64().ok_or_else(|| {
                            CoreError::InvalidConfig("speech_noise_threshold 须为数值".to_string())
                        })?),
                    };
                }
                "heartbeat" => {
                    cfg.heartbeat = value
                        .as_bool()
                        .ok_or_else(|| CoreError::InvalidConfig("heartbeat 须为布尔".to_string()))?;
                }
                "backpressure" => {
                    let s = value
                        .as_str()
                        .ok_or_else(|| CoreError::InvalidConfig("backpressure 须为字符串".to_string()))?;
                    cfg.backpressure = BackpressurePolicy::parse(s)?;
                }
                "audio_frame_ms" => {
                    cfg.audio_frame_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("audio_frame_ms 须为正整数".to_string())
                    })?;
                }
                "queue_capacity" => {
                    cfg.queue_capacity = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("queue_capacity 须为正整数".to_string())
                    })? as usize;
                    // 显式配置后不再随块时长折算，避免热更块时长时静默改写容量。
                    cfg.queue_capacity_auto = false;
                }
                "ping_interval_ms" => {
                    cfg.ping_interval_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("ping_interval_ms 须为非负整数".to_string())
                    })?;
                }
                "pong_timeout_ms" => {
                    cfg.pong_timeout_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("pong_timeout_ms 须为非负整数".to_string())
                    })?;
                }
                "rms_emit_ms" => {
                    cfg.rms_emit_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("rms_emit_ms 须为非负整数".to_string())
                    })? as u32;
                }
                "emit_audio_blocks" => {
                    cfg.emit_audio_blocks = value.as_bool().ok_or_else(|| {
                        CoreError::InvalidConfig("emit_audio_blocks 须为布尔".to_string())
                    })?;
                }
                "send_timeout_ms" => {
                    cfg.send_timeout_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("send_timeout_ms 须为非负整数".to_string())
                    })?;
                }
                "idle_timeout_ms" => {
                    cfg.idle_timeout_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("idle_timeout_ms 须为非负整数".to_string())
                    })?;
                }
                "intermediate_emit_ms" => {
                    cfg.intermediate_emit_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("intermediate_emit_ms 须为非负整数".to_string())
                    })? as u32;
                }
                "prewarm_connection" => {
                    cfg.prewarm_connection = value.as_bool().ok_or_else(|| {
                        CoreError::InvalidConfig("prewarm_connection 须为布尔".to_string())
                    })?;
                }
                "send_audio_before_task_started" => {
                    cfg.send_audio_before_task_started = value.as_bool().ok_or_else(|| {
                        CoreError::InvalidConfig(
                            "send_audio_before_task_started 须为布尔".to_string(),
                        )
                    })?;
                }
                "auto_reconnect" => {
                    cfg.auto_reconnect = value.as_bool().ok_or_else(|| {
                        CoreError::InvalidConfig("auto_reconnect 须为布尔".to_string())
                    })?;
                }
                "reconnect_max_attempts" => {
                    cfg.reconnect_max_attempts = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("reconnect_max_attempts 须为非负整数".to_string())
                    })? as u32;
                }
                "connect_timeout_ms" => {
                    cfg.connect_timeout_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("connect_timeout_ms 须为正整数".to_string())
                    })?;
                }
                "task_started_timeout_ms" => {
                    cfg.task_started_timeout_ms = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("task_started_timeout_ms 须为正整数".to_string())
                    })?;
                }
                "tail_frames" => {
                    cfg.tail_frames = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("tail_frames 须为非负整数".to_string())
                    })? as u32;
                }
                "flush_batch_frames" => {
                    cfg.flush_batch_frames = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("flush_batch_frames 须为正整数".to_string())
                    })? as usize;
                }
                "flush_backlog_frames" => {
                    cfg.flush_backlog_frames = value.as_u64().ok_or_else(|| {
                        CoreError::InvalidConfig("flush_backlog_frames 须为非负整数".to_string())
                    })? as usize;
                }
                "flush_catchup_x" => {
                    cfg.flush_catchup_x = value.as_f64().ok_or_else(|| {
                        CoreError::InvalidConfig("flush_catchup_x 须为数字".to_string())
                    })?;
                }
                // 未知字段向前兼容：忽略，不阻断后续 ABI 演进。
                _ => {}
            }
        }

        // 未显式配置容量时按块时长折算，保持 20 s 目标窗口（§9）。
        if cfg.queue_capacity_auto {
            cfg.queue_capacity = capacity_for_frame_ms(cfg.audio_frame_ms);
        }

        cfg.validate(allow_auth)?;
        Ok(())
    }

    /// 字段取值范围校验（§3.5），热更路径复用同一套规则。
    /// `require_auth` 为 true（configure 路径）时校验 api_key / endpoint 非空；
    /// 热更路径不强制鉴权字段（沿用旧值），但显式传入鉴权字段已在解析阶段拒绝。
    fn validate(&self, require_auth: bool) -> Result<(), CoreError> {
        if require_auth {
            if self.api_key.is_empty() {
                return Err(CoreError::InvalidConfig("api_key 不能为空".to_string()));
            }
            if self.endpoint.is_empty() {
                return Err(CoreError::InvalidConfig("endpoint 不能为空".to_string()));
            }
            // 前置校验端点协议与可解析性，非法端点在 configure 阶段即拒绝，不进入握手路径（§10.1）。
            let uri: Uri = self
                .endpoint
                .parse()
                .map_err(|e| CoreError::InvalidConfig(format!("endpoint 地址非法: {e}")))?;
            let scheme = uri.scheme_str().unwrap_or("");
            if scheme != "ws" && scheme != "wss" {
                return Err(CoreError::InvalidConfig(format!(
                    "endpoint 协议须为 ws:// 或 wss://，实际 {scheme:?}"
                )));
            }
            let host = uri.host().unwrap_or("");
            if host.is_empty() {
                return Err(CoreError::InvalidConfig("endpoint 缺少主机名".to_string()));
            }
            // 明文 ws:// 仅允许回环地址供本地回归；公网端点必须使用 wss://，避免 Bearer 凭证明文传输（§11.7.8）。
            if scheme == "ws" && !is_loopback_host(host) {
                return Err(CoreError::InvalidConfig(format!(
                    "明文 ws:// 仅允许回环地址，公网端点须使用 wss://，实际主机 {host:?}"
                )));
            }
        }
        if self.rms_emit_ms > 1000 {
            return Err(CoreError::InvalidConfig(format!(
                "rms_emit_ms 须在 0–1000，实际 {}",
                self.rms_emit_ms
            )));
        }
        if !(500..=60_000).contains(&self.send_timeout_ms) {
            return Err(CoreError::InvalidConfig(format!(
                "send_timeout_ms 须在 500–60000，实际 {}",
                self.send_timeout_ms
            )));
        }
        if !(3_000..=30_000).contains(&self.pong_timeout_ms) {
            return Err(CoreError::InvalidConfig(format!(
                "pong_timeout_ms 须在 3000–30000，实际 {}",
                self.pong_timeout_ms
            )));
        }
        // 窗口必须短于 Ping 间隔：否则一次 Ping 的截止点落到下一次发送之后，
        // 判定与发送失去一一对应，且迟到 Pong 会与下一轮配对、掩盖真实失步（§4.5.4）。
        if self.ping_interval_ms > 0 && self.pong_timeout_ms > self.ping_interval_ms {
            return Err(CoreError::InvalidConfig(format!(
                "pong_timeout_ms 不得大于 ping_interval_ms（{} > {}）",
                self.pong_timeout_ms, self.ping_interval_ms
            )));
        }
        if self.intermediate_emit_ms > 1_000 {
            return Err(CoreError::InvalidConfig(format!(
                "intermediate_emit_ms 须在 0–1000，实际 {}",
                self.intermediate_emit_ms
            )));
        }
        if !(500..=8_000).contains(&self.idle_timeout_ms) {
            return Err(CoreError::InvalidConfig(format!(
                "idle_timeout_ms 须在 500–8000，实际 {}",
                self.idle_timeout_ms
            )));
        }
        if !ALLOWED_AUDIO_FRAME_MS.contains(&self.audio_frame_ms) {
            return Err(CoreError::InvalidConfig(format!(
                "audio_frame_ms 须为 {:?}，实际 {}",
                ALLOWED_AUDIO_FRAME_MS, self.audio_frame_ms
            )));
        }
        if self.vad_model != "near_meeting_16k" && self.vad_model != "far_field_meeting_16k" {
            return Err(CoreError::InvalidConfig(format!(
                "非法 vad_model: {}",
                self.vad_model
            )));
        }
        if !(200..=6000).contains(&self.max_sentence_silence) {
            return Err(CoreError::InvalidConfig(
                "max_sentence_silence 须在 [200, 6000] ms".to_string(),
            ));
        }
        if let Some(t) = self.speech_noise_threshold {
            if !(-1.0..=1.0).contains(&t) {
                return Err(CoreError::InvalidConfig(
                    "speech_noise_threshold 须在 [-1.0, 1.0]".to_string(),
                ));
            }
        }
        if self.language_hints.len() > 4 {
            return Err(CoreError::InvalidConfig("language_hints 最多 4 种".to_string()));
        }
        if self.vocabulary.len() > 50 {
            return Err(CoreError::InvalidConfig("热词数量最多 50".to_string()));
        }
        for (word, &weight) in &self.vocabulary {
            let ok = (1..=5).contains(&weight) || weight == 50;
            if !ok {
                return Err(CoreError::InvalidConfig(format!(
                    "热词「{word}」权重须为 1–5 或 50"
                )));
            }
        }
        if self.queue_capacity == 0 {
            return Err(CoreError::InvalidConfig("queue_capacity 须大于 0".to_string()));
        }
        // 任务边界参数（§21.9）。
        if self.tail_frames > MAX_TAIL_FRAMES {
            return Err(CoreError::InvalidConfig(format!(
                "tail_frames 须在 0–{}，实际 {}",
                MAX_TAIL_FRAMES, self.tail_frames
            )));
        }
        if !(MIN_FLUSH_BATCH_FRAMES..=MAX_FLUSH_BATCH_FRAMES).contains(&self.flush_batch_frames) {
            return Err(CoreError::InvalidConfig(format!(
                "flush_batch_frames 须在 {}–{}，实际 {}",
                MIN_FLUSH_BATCH_FRAMES, MAX_FLUSH_BATCH_FRAMES, self.flush_batch_frames
            )));
        }
        if self.flush_backlog_frames > MAX_FLUSH_BACKLOG_FRAMES {
            return Err(CoreError::InvalidConfig(format!(
                "flush_backlog_frames 须在 0–{}，实际 {}",
                MAX_FLUSH_BACKLOG_FRAMES, self.flush_backlog_frames
            )));
        }
        if !(1.0..=4.0).contains(&self.flush_catchup_x) {
            return Err(CoreError::InvalidConfig(format!(
                "flush_catchup_x 须在 1.0–4.0，实际 {}",
                self.flush_catchup_x
            )));
        }
        Ok(())
    }
}

/// 判断主机名是否为回环地址；明文 `ws://` 仅对回环放行（§11.7.8）。
fn is_loopback_host(host: &str) -> bool {
    let host = host.trim_matches(|c| c == '[' || c == ']');
    host == "127.0.0.1" || host == "::1" || host.eq_ignore_ascii_case("localhost")
}

/// 上下文消息（continue-task）。
#[derive(Debug, Clone)]
pub(crate) struct ContextMessage {
    pub role: String,
    pub text: String,
}

const MAX_PER_ROLE: usize = 5;
const MAX_CONTEXT_CHARS: usize = 400;

/// 解析并裁剪上下文：每类最多保留最近 5 条，整批合计不超过 400 字符（§3.6）。
pub(crate) fn normalize_context(json: &str) -> Result<Vec<ContextMessage>, CoreError> {
    let v: Value = serde_json::from_str(json)
        .map_err(|e| CoreError::InvalidConfig(format!("上下文 JSON 解析失败: {e}")))?;
    let arr = v
        .get("context")
        .and_then(|x| x.as_array())
        .ok_or_else(|| CoreError::InvalidConfig("上下文须含 context 数组".to_string()))?;

    let mut messages: Vec<ContextMessage> = Vec::new();
    for item in arr {
        let role = item
            .get("role")
            .and_then(|x| x.as_str())
            .ok_or_else(|| CoreError::InvalidConfig("上下文消息缺 role".to_string()))?;
        if role != "user" && role != "assistant" {
            return Err(CoreError::InvalidConfig(format!("非法上下文 role: {role}")));
        }
        let text = match role {
            "user" => item.get("input_text").and_then(|x| x.as_str()),
            _ => item.get("text").and_then(|x| x.as_str()),
        }
        .ok_or_else(|| CoreError::InvalidConfig("上下文消息缺文本字段".to_string()))?;
        messages.push(ContextMessage {
            role: role.to_string(),
            text: text.to_string(),
        });
    }

    // 每类仅保留最近 MAX_PER_ROLE 条；在原始轮次序列上过滤，保留 user/assistant 交错顺序。
    let mut user_idx: Vec<usize> = Vec::new();
    let mut asst_idx: Vec<usize> = Vec::new();
    for (i, m) in messages.iter().enumerate() {
        if m.role == "user" {
            user_idx.push(i);
        } else {
            asst_idx.push(i);
        }
    }
    let keep_user = keep_last_index(user_idx, MAX_PER_ROLE);
    let keep_asst = keep_last_index(asst_idx, MAX_PER_ROLE);
    let mut merged: Vec<ContextMessage> = messages
        .into_iter()
        .enumerate()
        .filter(|(i, m)| match m.role.as_str() {
            "user" => keep_user.contains(i),
            _ => keep_asst.contains(i),
        })
        .map(|(_, m)| m)
        .collect();

    // 整批合计超长，从尾部截断文本（按字符计数）。
    let mut total: usize = merged.iter().map(|m| m.text.chars().count()).sum();
    while total > MAX_CONTEXT_CHARS {
        let last = match merged.last_mut() {
            Some(m) => m,
            None => break,
        };
        if last.text.pop().is_some() {
            total -= 1;
        }
    }

    Ok(merged)
}

/// 保留给定索引列表中最近 `n` 个，返回索引集合。
fn keep_last_index(mut idx: Vec<usize>, n: usize) -> std::collections::HashSet<usize> {
    if idx.len() > n {
        idx.drain(0..idx.len() - n);
    }
    idx.into_iter().collect()
}
