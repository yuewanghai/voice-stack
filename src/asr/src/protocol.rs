//! 协议编解码与服务端事件解析（§3.2、§3.3、§3.5、§3.6）。
//!
//! 协议字段名集中在本模块，业务代码不散落裸字符串；解析结果为内部原始结构，
//! 归属路由与归一化在会话任务内完成。

use crate::config::{AsrConfig, ContextMessage};
use crate::error::CoreError;
use crate::event::TaskUsage;
use serde_json::{json, Value};

pub(crate) const MODEL_NAME: &str = "qwen-audio-3.1-asr-flash-message";

/// 解析后的句子原始载荷。
#[derive(Debug, Clone)]
pub(crate) struct SentenceRaw {
    pub sentence_id: u64,
    pub begin_time: Option<i64>,
    pub end_time: Option<i64>,
    pub text: String,
    pub sentence_begin: bool,
    pub sentence_end: bool,
}

/// 解析后的服务端事件。
#[derive(Debug, Clone)]
pub(crate) struct RawServerEvent {
    pub task_id: String,
    pub event: RawEvent,
}

#[derive(Debug, Clone)]
pub(crate) enum RawEvent {
    TaskStarted,
    ResultGenerated(Box<SentenceRaw>),
    TaskFinished { usage: Option<TaskUsage> },
    TaskFailed { code: String, message: String },
    /// 心跳等无需归一化的帧，调用方应忽略。
    Heartbeat,
}

/// 构造 `run-task` 文本帧。
pub(crate) fn build_run_task(task_id: &str, cfg: &AsrConfig) -> String {
    let mut parameters = json!({
        "format": "pcm",
        "sample_rate": 16000,
        "intermediate_result_enabled": cfg.intermediate_result_enabled,
        "disfluency_removal_enabled": cfg.disfluency_removal_enabled,
        "keep_dialect": cfg.keep_dialect,
        "vad_model": cfg.vad_model,
        "language_hints": cfg.language_hints,
        "max_sentence_silence": cfg.max_sentence_silence,
        "heartbeat": cfg.heartbeat,
    });

    if !cfg.vocabulary.is_empty() {
        let vocab: serde_json::Map<String, Value> = cfg
            .vocabulary
            .iter()
            .map(|(k, v)| (k.clone(), json!(v)))
            .collect();
        parameters["vocabulary"] = Value::Object(vocab);
    }
    if let Some(vid) = &cfg.vocabulary_id {
        parameters["vocabulary_id"] = json!(vid);
    }
    if let Some(t) = cfg.speech_noise_threshold {
        parameters["speech_noise_threshold"] = json!(t);
    }

    let body = json!({
        "header": { "action": "run-task", "task_id": task_id, "streaming": "duplex" },
        "payload": {
            "input": {},
            "task_group": "audio",
            "task": "asr",
            "function": "recognition",
            "model": MODEL_NAME,
            "parameters": parameters,
        }
    });
    body.to_string()
}

/// 构造 `continue-task` 文本帧。
pub(crate) fn build_continue_task(task_id: &str, context: &[ContextMessage]) -> String {
    let messages: Vec<Value> = context
        .iter()
        .map(|m| {
            if m.role == "user" {
                json!({ "role": "user", "input_text": m.text })
            } else {
                json!({ "role": "assistant", "text": m.text })
            }
        })
        .collect();
    let body = json!({
        "header": { "action": "continue-task", "task_id": task_id },
        "payload": { "input": { "context": messages } }
    });
    body.to_string()
}

/// 构造 `finish-task` 文本帧。
pub(crate) fn build_finish_task(task_id: &str) -> String {
    let body = json!({
        "header": { "action": "finish-task", "task_id": task_id },
        "payload": { "input": {} }
    });
    body.to_string()
}

fn as_u64(v: &Value) -> Option<u64> {
    if let Some(n) = v.as_u64() {
        return Some(n);
    }
    v.as_str().and_then(|s| s.parse::<u64>().ok())
}

/// 解析服务端文本帧。
pub(crate) fn parse_server_message(text: &str) -> Result<RawServerEvent, CoreError> {
    let v: Value = serde_json::from_str(text)
        .map_err(|e| CoreError::Internal(format!("事件 JSON 解析失败: {e}")))?;

    let header = v.get("header").ok_or_else(|| {
        CoreError::Internal("服务端事件缺 header".to_string())
    })?;
    let task_id = header
        .get("task_id")
        .and_then(|x| x.as_str())
        .unwrap_or_default()
        .to_string();
    let event_name = header
        .get("event")
        .and_then(|x| x.as_str())
        .unwrap_or_default();

    let payload = v.get("payload");

    let raw = match event_name {
        "task-started" => RawEvent::TaskStarted,
        "result-generated" => {
            let sentence = payload
                .and_then(|p| p.get("output"))
                .and_then(|o| o.get("sentence"));
            match sentence {
                Some(s) => RawEvent::ResultGenerated(Box::new(parse_sentence(s))),
                None => RawEvent::Heartbeat,
            }
        }
        "task-finished" => {
            let usage = payload.and_then(|p| p.get("usage")).map(parse_usage);
            RawEvent::TaskFinished { usage }
        }
        "task-failed" => {
            let (code, message) = extract_error(payload, header);
            RawEvent::TaskFailed { code, message }
        }
        other => {
            return Err(CoreError::Internal(format!("未知服务端事件: {other}")));
        }
    };

    Ok(RawServerEvent { task_id, event: raw })
}

fn parse_sentence(s: &Value) -> SentenceRaw {
    let sentence_id = as_u64(s.get("sentence_id").unwrap_or(&json!(0))).unwrap_or(0);
    let begin_time = s.get("begin_time").and_then(|x| x.as_i64());
    let end_time = s.get("end_time").and_then(|x| x.as_i64());
    let text = s.get("text").and_then(|x| x.as_str()).unwrap_or_default().to_string();
    let sentence_begin = s.get("sentence_begin").and_then(|x| x.as_bool()).unwrap_or(false);
    let sentence_end = s.get("sentence_end").and_then(|x| x.as_bool()).unwrap_or(false);
    SentenceRaw {
        sentence_id,
        begin_time,
        end_time,
        text,
        sentence_begin,
        sentence_end,
    }
}

fn parse_usage(u: &Value) -> TaskUsage {
    TaskUsage {
        duration: u.get("duration").and_then(|x| x.as_f64()),
        input_tokens: u.get("input_tokens").and_then(as_u64),
        output_tokens: u.get("output_tokens").and_then(as_u64),
        total_tokens: u.get("total_tokens").and_then(as_u64),
    }
}

fn extract_error(payload: Option<&Value>, header: &Value) -> (String, String) {
    let mut code = String::new();
    let mut message = String::new();
    if let Some(p) = payload {
        if let Some(e) = p.get("error") {
            code = e.get("code").and_then(|x| x.as_str()).unwrap_or_default().to_string();
            message = e.get("message").and_then(|x| x.as_str()).unwrap_or_default().to_string();
        }
        if code.is_empty() {
            code = p.get("code").and_then(|x| x.as_str()).unwrap_or_default().to_string();
            message = p.get("message").and_then(|x| x.as_str()).unwrap_or_default().to_string();
        }
    }
    if code.is_empty() {
        code = header.get("code").and_then(|x| x.as_str()).unwrap_or_default().to_string();
    }
    if message.is_empty() {
        message = header.get("message").and_then(|x| x.as_str()).unwrap_or_default().to_string();
    }
    // 真实端点 task-failed 的错误信息位于 header.error_code / header.error_message，
    // payload 为空对象（golden 样本第 15 条）；这里兜底补读。
    if code.is_empty() {
        code = header
            .get("error_code")
            .and_then(|x| x.as_str())
            .unwrap_or_default()
            .to_string();
    }
    if message.is_empty() {
        message = header
            .get("error_message")
            .and_then(|x| x.as_str())
            .unwrap_or_default()
            .to_string();
    }
    (code, message)
}
