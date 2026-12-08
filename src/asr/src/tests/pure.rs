use super::*;


#[test]
fn queue_enqueue_when_not_full() {
    let mut q = AudioQueue::new(2);
    assert!(matches!(
        q.push(vec![1], BackpressurePolicy::Reject, true).unwrap(),
        EnqueueOutcome::Enqueued
    ));
}


#[test]
fn queue_drop_oldest_replaces_head() {
    let mut q = AudioQueue::new(2);
    q.push(vec![1], BackpressurePolicy::DropOldest, true).unwrap();
    q.push(vec![2], BackpressurePolicy::DropOldest, true).unwrap();
    let r = q.push(vec![3], BackpressurePolicy::DropOldest, true).unwrap();
    assert_eq!(r, EnqueueOutcome::DroppedOldest);
    assert_eq!(q.pop_oldest(), Some(vec![2]));
}


#[test]
fn queue_drop_newest_rejects_new_frame() {
    let mut q = AudioQueue::new(1);
    q.push(vec![1], BackpressurePolicy::DropNewest, true).unwrap();
    let r = q.push(vec![2], BackpressurePolicy::DropNewest, true).unwrap();
    assert_eq!(r, EnqueueOutcome::Rejected);
    assert_eq!(q.pop_oldest(), Some(vec![1]));
}


#[test]
fn queue_reject_errors_when_full() {
    let mut q = AudioQueue::new(1);
    q.push(vec![1], BackpressurePolicy::Reject, true).unwrap();
    assert!(matches!(
        q.push(vec![2], BackpressurePolicy::Reject, true),
        Err(CoreError::QueueFull)
    ));
}


#[test]
fn queue_startup_keeps_head_even_under_drop_oldest() {
    // 启动期保头部：不允许丢弃最旧帧，满队即拒新帧（§9.1）。
    let mut q = AudioQueue::new(1);
    q.push(vec![1], BackpressurePolicy::DropOldest, false).unwrap();
    let r = q.push(vec![2], BackpressurePolicy::DropOldest, false).unwrap();
    assert_eq!(r, EnqueueOutcome::Rejected);
    assert_eq!(q.pop_oldest(), Some(vec![1]));
}


#[test]
fn queue_stats_track_drop_oldest_and_reject() {
    // 内部背压计数：DropOldest 替换最旧累计 dropped，Reject 满队累计 rejected（§11.3）。
    let mut q = AudioQueue::new(1);
    q.push(vec![1], BackpressurePolicy::DropOldest, true).unwrap();
    q.push(vec![2], BackpressurePolicy::DropOldest, true).unwrap();
    let (enqueued, dropped, rejected) = q.stats();
    assert_eq!(dropped, 1);
    assert_eq!(rejected, 0);
    assert_eq!(enqueued, 2);

    let mut q2 = AudioQueue::new(1);
    q2.push(vec![1], BackpressurePolicy::Reject, true).unwrap();
    assert!(q2.push(vec![2], BackpressurePolicy::Reject, true).is_err());
    let (_, _, rejected2) = q2.stats();
    assert_eq!(rejected2, 1);
}

// ---- 双维度状态回填 ----


#[test]
fn backfill_matrix() {
    assert_eq!(
        backfill_task(ConnState::Connected, TaskState::Streaming),
        TaskState::Streaming
    );
    assert_eq!(
        backfill_task(ConnState::Connecting, TaskState::Streaming),
        TaskState::Idle
    );
    assert_eq!(
        backfill_task(ConnState::Disconnected, TaskState::Streaming),
        TaskState::Idle
    );
    assert_eq!(
        backfill_task(ConnState::Failed, TaskState::Streaming),
        TaskState::Failed
    );
}

// ---- 配置解析与校验 ----


#[test]
fn config_valid_minimal() {
    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    assert_eq!(cfg.api_key, "test-key");
    assert_eq!(cfg.queue_capacity, 64);
    assert_eq!(cfg.backpressure, BackpressurePolicy::DropOldest);
}


#[test]
fn config_rejects_bad_vad_model() {
    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["vad_model"] = json!("unknown");
    assert!(matches!(
        AsrConfig::from_json(&v.to_string(), true),
        Err(CoreError::InvalidConfig(_))
    ));
}


#[test]
fn config_rejects_silence_out_of_range() {
    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["max_sentence_silence"] = json!(10);
    assert!(matches!(
        AsrConfig::from_json(&v.to_string(), true),
        Err(CoreError::InvalidConfig(_))
    ));
}


#[test]
fn config_rejects_threshold_out_of_range() {
    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["speech_noise_threshold"] = json!(2.0);
    assert!(matches!(
        AsrConfig::from_json(&v.to_string(), true),
        Err(CoreError::InvalidConfig(_))
    ));
}


#[test]
fn config_rejects_too_many_language_hints() {
    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["language_hints"] = json!(["zh", "en", "ja", "ko", "fr"]);
    assert!(matches!(
        AsrConfig::from_json(&v.to_string(), true),
        Err(CoreError::InvalidConfig(_))
    ));
}


#[test]
fn config_rejects_auth_field_on_hot_update() {
    // 热更路径不接受鉴权字段（§7.5）。
    assert!(matches!(
        AsrConfig::from_json(&base_json(), false),
        Err(CoreError::InvalidState(_))
    ));
}


#[test]
fn config_rejects_type_mismatch() {
    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["keep_dialect"] = json!(1); // 期望布尔
    assert!(matches!(
        AsrConfig::from_json(&v.to_string(), true),
        Err(CoreError::InvalidConfig(_))
    ));
}


#[test]
fn config_hot_update_merges_partial_fields() {
    let old = AsrConfig::from_json(&base_json(), true).unwrap();
    // 热更只改 max_sentence_silence；其余任务级字段与鉴权字段应保留旧值（§7.5 部分 merge）。
    let partial = json!({"max_sentence_silence": 1000}).to_string();
    let merged = AsrConfig::merge_json(&old, &partial, false).unwrap();
    assert_eq!(merged.max_sentence_silence, 1000);
    assert_eq!(merged.vad_model, old.vad_model);
    assert_eq!(merged.language_hints, old.language_hints);
    assert_eq!(merged.queue_capacity, old.queue_capacity);
    assert_eq!(merged.api_key, old.api_key);
    assert_eq!(merged.endpoint, old.endpoint);
}

// ---- 音频分帧档位与队列容量折算（§3.4、§9.2） ----


#[test]
fn config_defaults_to_128ms_frame_and_derived_capacity() {
    let cfg = AsrConfig::from_json(MIN_JSON, true).unwrap();
    assert_eq!(cfg.audio_frame_ms, 128);
    assert_eq!(cfg.max_sentence_silence, 1200);
    assert!(cfg.queue_capacity_auto);
    // 20000 ms / 128 ms = 156 帧，保持 20 s 量级积压窗口。
    assert_eq!(cfg.queue_capacity, 156);
}


#[test]
fn config_frame_tier_rescales_capacity() {
    for (ms, expect) in [(100u64, 200usize), (128, 156), (160, 125)] {
        let json = format!(
            r#"{{"api_key":"k","endpoint":"wss://example.com/ws","audio_frame_ms":{ms}}}"#
        );
        let cfg = AsrConfig::from_json(&json, true).unwrap();
        assert_eq!(cfg.audio_frame_ms, ms);
        assert_eq!(cfg.queue_capacity, expect, "frame_ms={ms}");
    }
}


#[test]
fn config_rejects_unsupported_frame_tier() {
    let json =
        r#"{"api_key":"k","endpoint":"wss://example.com/ws","audio_frame_ms":120}"#;
    assert!(matches!(
        AsrConfig::from_json(json, true),
        Err(CoreError::InvalidConfig(_))
    ));
}


#[test]
fn config_explicit_capacity_wins_over_frame_tier() {
    let json = r#"{"api_key":"k","endpoint":"wss://example.com/ws","audio_frame_ms":160,"queue_capacity":300}"#;
    let cfg = AsrConfig::from_json(json, true).unwrap();
    assert_eq!(cfg.queue_capacity, 300);
    assert!(!cfg.queue_capacity_auto);
    // 热更改块时长不得覆盖显式容量。
    let merged =
        AsrConfig::merge_json(&cfg, &json!({"audio_frame_ms":100}).to_string(), false).unwrap();
    assert_eq!(merged.audio_frame_ms, 100);
    assert_eq!(merged.queue_capacity, 300);
}


#[test]
fn config_hot_update_frame_tier_rescales_auto_capacity() {
    let old = AsrConfig::from_json(MIN_JSON, true).unwrap();
    let merged =
        AsrConfig::merge_json(&old, &json!({"audio_frame_ms":160}).to_string(), false).unwrap();
    assert_eq!(merged.audio_frame_ms, 160);
    assert_eq!(merged.queue_capacity, 125);
}

// ---- 上下文裁剪 ----


#[test]
fn context_keeps_last_five_per_role_and_order() {
    // 7 轮交错：user1 a1, asst1 b1, ... 裁剪后每类保留最近 5 条，顺序仍交错。
    let mut msgs = Vec::new();
    for i in 1..=7 {
        msgs.push(json!({"role":"user","input_text":format!("u{i}")}));
        msgs.push(json!({"role":"assistant","text":format!("a{i}")}));
    }
    let body = serde_json::json!({"context": msgs}).to_string();
    let ctx = normalize_context(&body).unwrap();
    let users: Vec<&str> = ctx.iter().filter(|m| m.role == "user").map(|m| m.text.as_str()).collect();
    let assts: Vec<&str> = ctx.iter().filter(|m| m.role == "assistant").map(|m| m.text.as_str()).collect();
    assert_eq!(users, vec!["u3", "u4", "u5", "u6", "u7"]);
    assert_eq!(assts, vec!["a3", "a4", "a5", "a6", "a7"]);
    // 交错顺序：保留轮次先后，user 与 assistant 交替出现（未被按角色分堆）。
    for (i, m) in ctx.iter().enumerate() {
        if i % 2 == 0 {
            assert_eq!(m.role, "user");
        } else {
            assert_eq!(m.role, "assistant");
        }
    }
}


#[test]
fn context_truncates_when_total_chars_exceed_limit() {
    // 两段各 250 字，合计 500 > 400，必须触发尾部截断。
    let long = "字".repeat(250);
    let body = serde_json::json!({"context": [
        {"role":"user","input_text": long},
        {"role":"assistant","text": long}
    ]})
    .to_string();
    let ctx = normalize_context(&body).unwrap();
    let total: usize = ctx.iter().map(|m| m.text.chars().count()).sum();
    assert!(total <= 400, "截断后合计应不超过 400，实际 {total}");
    assert!(total < 500, "应当发生截断，原始合计 500");
}

// ---- 协议解析 ----


#[test]
fn parse_task_started() {
    let text = r#"{"header":{"event":"task-started","task_id":"t1"}}"#;
    let raw = parse_server_message(text).unwrap();
    assert_eq!(raw.task_id, "t1");
    assert!(matches!(raw.event, crate::protocol::RawEvent::TaskStarted));
}


#[test]
fn parse_result_intermediate_and_final() {
    let inter = r#"{"header":{"event":"result-generated","task_id":"t1"},"payload":{"output":{"sentence":{"sentence_id":7,"text":"中","sentence_begin":true,"sentence_end":false}}}}"#;
    let raw = parse_server_message(inter).unwrap();
    match raw.event {
        crate::protocol::RawEvent::ResultGenerated(s) => {
            assert_eq!(s.text, "中");
            assert!(s.sentence_begin && !s.sentence_end);
        }
        other => panic!("unexpected {other:?}"),
    }
}


#[test]
fn parse_task_finished_usage() {
    let text = r#"{"header":{"event":"task-finished","task_id":"t1"},"payload":{"usage":{"duration":1.5,"input_tokens":10,"output_tokens":3,"total_tokens":13}}}"#;
    let raw = parse_server_message(text).unwrap();
    match raw.event {
        crate::protocol::RawEvent::TaskFinished { usage } => {
            let u = usage.unwrap();
            assert_eq!(u.input_tokens, Some(10));
            assert_eq!(u.total_tokens, Some(13));
        }
        other => panic!("unexpected {other:?}"),
    }
}


#[test]
fn parse_task_failed_code_message() {
    let text = r#"{"header":{"event":"task-failed","task_id":"t1"},"payload":{"error":{"code":"RECOGNIZE_ERROR","message":"识别失败"}}}"#;
    let raw = parse_server_message(text).unwrap();
    match raw.event {
        crate::protocol::RawEvent::TaskFailed { code, message } => {
            assert_eq!(code, "RECOGNIZE_ERROR");
            assert_eq!(message, "识别失败");
        }
        other => panic!("unexpected {other:?}"),
    }
}


#[test]
fn parse_task_failed_header_error_fields() {
    // golden 样本第 15 条：payload 为空对象，错误字段位于 header.error_code / error_message。
    let text = r#"{"header":{"task_id":"31f4ae30-...","event":"task-failed","error_code":"InvalidParameter","error_message":"run-task received while another task is active"},"payload":{}}"#;
    let raw = parse_server_message(text).unwrap();
    match raw.event {
        crate::protocol::RawEvent::TaskFailed { code, message } => {
            assert_eq!(code, "InvalidParameter");
            assert_eq!(message, "run-task received while another task is active");
        }
        other => panic!("unexpected {other:?}"),
    }
}


#[test]
fn parse_heartbeat_without_sentence() {
    let text = r#"{"header":{"event":"result-generated","task_id":"t1"},"payload":{}}"#;
    let raw = parse_server_message(text).unwrap();
    assert!(matches!(raw.event, crate::protocol::RawEvent::Heartbeat));
}


#[test]
fn parse_unknown_event_errors() {
    let text = r#"{"header":{"event":"weird","task_id":"t1"}}"#;
    assert!(parse_server_message(text).is_err());
}

// ---- 错误码映射 ----


#[test]
fn error_code_mapping() {
    assert_eq!(CoreError::InvalidState("x".into()).c_code(), C_INVALID_STATE);
    assert_eq!(CoreError::QueueFull.c_code(), C_QUEUE_FULL);
    assert_eq!(CoreError::AuthFailed("x".into()).c_code(), C_AUTH_FAILED);
    assert_eq!(CoreError::Timeout("x".into()).c_code(), C_TIMEOUT);
}

// ---- 集成：Mock 传输层全链路 ----
