use super::*;


#[cfg(not(feature = "abi-v4"))]
#[test]
fn abi_v3_struct_sizes_are_frozen() {
    // 事件 56 → 80（尾部 2×u64 + level/保留）；stats 88 → 152（+7 u64，保留位 2→1）；
    // input_info 32。尺寸变化必须显式断言，避免后续改动悄悄破坏宿主布局。
    assert_eq!(std::mem::size_of::<crate::abi::QwenAsrEventC>(), 80);
    assert_eq!(crate::abi::STATS_SIZE, 152);
    assert_eq!(crate::abi::INFO_SIZE, 32);
}


#[test]
fn config_303_keys_parse_and_validate() {
    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    assert_eq!(cfg.rms_emit_ms, 32);
    assert!(!cfg.emit_audio_blocks);
    assert_eq!(cfg.send_timeout_ms, 3_000);
    assert_eq!(cfg.idle_timeout_ms, 3_000);
    assert_eq!(cfg.intermediate_emit_ms, 0);
    assert!(!cfg.prewarm_connection);
    // 3.0.5：Pong 窗口与 Ping 间隔解耦，默认 15 s。
    assert_eq!(cfg.ping_interval_ms, 30_000);
    assert_eq!(cfg.pong_timeout_ms, 15_000);

    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["rms_emit_ms"] = json!(50);
    v["emit_audio_blocks"] = json!(true);
    v["send_timeout_ms"] = json!(1500);
    v["idle_timeout_ms"] = json!(2000);
    v["intermediate_emit_ms"] = json!(50);
    v["prewarm_connection"] = json!(true);
    v["pong_timeout_ms"] = json!(8000);
    v["ping_interval_ms"] = json!(20000);
    let cfg = AsrConfig::from_json(&v.to_string(), true).unwrap();
    assert_eq!(cfg.pong_timeout_ms, 8_000);
    assert_eq!(cfg.rms_emit_ms, 50);
    assert!(cfg.emit_audio_blocks);
    assert_eq!(cfg.send_timeout_ms, 1_500);
    assert_eq!(cfg.idle_timeout_ms, 2_000);
    assert_eq!(cfg.intermediate_emit_ms, 50);
    assert!(cfg.prewarm_connection);

    for (k, bad) in [
        ("rms_emit_ms", json!(1001)),
        ("send_timeout_ms", json!(100)),
        ("idle_timeout_ms", json!(9000)),
        ("intermediate_emit_ms", json!(1001)),
        ("pong_timeout_ms", json!(2_999)),
        ("pong_timeout_ms", json!(30_001)),
    ] {
        let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
        v[k] = bad;
        assert!(
            AsrConfig::from_json(&v.to_string(), true).is_err(),
            "{k} 越界应被拒绝"
        );
    }

    // 窗口不得大于 Ping 间隔：否则判定与发送失去一一对应。
    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["ping_interval_ms"] = json!(10000);
    v["pong_timeout_ms"] = json!(15000);
    let err = AsrConfig::from_json(&v.to_string(), true).unwrap_err();
    assert!(
        err.message().contains("pong_timeout_ms"),
        "应拒绝窗口大于间隔，实际 {err:?}"
    );
}

// ---- 3.0.6 任务边界：预录 / 尾帧 / 启动期续跑（§21.10） ----


#[tokio::test]
async fn resume_abandoned_when_backlog_exceeds_cap() {
    // 断链时启动缓冲已超过 8 帧：旧任务上下文作废，宁可直接判失败也不续跑（§21.5）。
    let cfg = AsrConfig {
        auto_reconnect: true,
        send_audio_before_task_started: false,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    // 连接序号从 1 起：第 1 条链路在上行时即失败。
    state.lock().unwrap().fail_conns = vec![1];
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 16, Some(rec_factory_delay(state.clone(), true, 500)));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || shared.raw_states().1 == TaskState::Starting,
        "进入 Starting",
    )
    .await;
    for i in 1u8..=10 {
        shared.cmd_tx.try_send(Command::FeedPcm(vec![i])).unwrap();
    }
    poll_until(
        || {
            let ev = events.lock().unwrap();
            ev.iter()
                .any(|e| matches!(e, AsrEvent::TaskFailed { code, .. } if code == "CONNECTION_LOST"))
        },
        "判任务失败",
    )
    .await;
    tokio::time::sleep(Duration::from_millis(150)).await;

    let st = state.lock().unwrap();
    assert_eq!(st.run_task_ids.len(), 1, "积压超限时不得再换 task_id 续跑");
    assert!(st.frames.is_empty(), "积压帧不应重放");
    drop(st);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn tail_frames_delay_finish_task() {
    // tail_frames=2：finish_task 后不发 finish-task，再收满 2 帧才发（§21.4）。
    let cfg = AsrConfig {
        tail_frames: 2,
        auto_reconnect: false,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    shared.cmd_tx.try_send(Command::FeedPcm(vec![1])).unwrap();
    shared.cmd_tx.try_send(Command::FinishTask { tail: Vec::new() }).unwrap();
    tokio::time::sleep(Duration::from_millis(120)).await;
    assert!(
        !state.lock().unwrap().texts.iter().any(|t| t == "finish-task"),
        "尾帧未到齐不得发 finish-task"
    );

    shared.cmd_tx.try_send(Command::FeedPcm(vec![2])).unwrap();
    shared.cmd_tx.try_send(Command::FeedPcm(vec![3])).unwrap();
    poll_until(
        || state.lock().unwrap().texts.iter().any(|t| t == "finish-task"),
        "finish-task",
    )
    .await;
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn start_task_inside_tail_window_cancels_finish() {
    // 尾帧窗口内再次按键：撤销收尾，任务继续，不新建任务、不发 finish-task（§21.4）。
    let cfg = AsrConfig {
        tail_frames: 3,
        auto_reconnect: false,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    shared.cmd_tx.try_send(Command::FeedPcm(vec![1])).unwrap();
    shared.cmd_tx.try_send(Command::FinishTask { tail: Vec::new() }).unwrap();
    tokio::time::sleep(Duration::from_millis(80)).await;
    shared.cmd_tx.try_send(Command::FeedPcm(vec![2])).unwrap();
    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    tokio::time::sleep(Duration::from_millis(200)).await;

    let st = state.lock().unwrap();
    assert_eq!(st.run_task_ids.len(), 1, "不得新建任务");
    assert!(!st.texts.iter().any(|t| t == "finish-task"), "收尾应被撤销");
    drop(st);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[cfg(not(feature = "abi-v4"))]
#[tokio::test]
async fn idle_feed_rejected_1003() {
    // 预录归宿主（§21.3）：内核在空闲期不接收音频，ABI 门禁直接 1003。
    let cfg = AsrConfig::default();
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(cfg);

    let code = shared.cmd_tx.capacity();
    let _ = code;
    // 直接走 ABI 门禁：任务态 Idle 时喂帧必须被拒。
    let gate_code = crate::abi::gate_for_test(&shared, &Command::FeedPcm(vec![0u8; 4096]));
    assert_eq!(gate_code, Some(crate::error::C_INVALID_STATE));
    assert!(state.lock().unwrap().frames.is_empty());
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[cfg(not(feature = "abi-v4"))]
#[tokio::test]
async fn frame_len_mismatch_rejected_1002() {
    // 按帧透传契约：长度必须等于该档位整帧（128 ms → 4096 B），不等即 1002（§21.8）。
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(AsrConfig::default());

    let want = crate::abi::expected_frame_bytes_for_test(&shared);
    assert_eq!(want, 4096, "默认 128 ms 档整帧应为 4096 字节");
    assert!(crate::abi::frame_len_ok_for_test(&shared, want));
    assert!(!crate::abi::frame_len_ok_for_test(&shared, want * 4), "48 kHz 立体声一段应被拒");
    assert!(!crate::abi::frame_len_ok_for_test(&shared, 3_200), "100 ms 档长度不得混入 128 ms 档");
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[cfg(not(feature = "abi-v4"))]
#[tokio::test]
async fn frame_tier_192ms_accepted_and_len_enforced() {
    // 3.0.6 起 192 ms 进白名单（真云 A-14 实测：10 s / 17.9 s 均正常收尾）：
    // 整帧 192 × 32 = 6144 B，其它档位长度一律 1002。
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(AsrConfig::from_json(
        r#"{"api_key":"k","endpoint":"wss://example.com/ws","audio_frame_ms":192}"#,
        true,
    ).unwrap());

    let want = crate::abi::expected_frame_bytes_for_test(&shared);
    assert_eq!(want, 6_144, "192 ms 档整帧应为 6144 字节");
    assert!(crate::abi::frame_len_ok_for_test(&shared, want));
    assert!(!crate::abi::frame_len_ok_for_test(&shared, 4_096), "128 ms 档长度不得混入 192 ms 档");
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn flush_backlog_throttle_engages() {
    // 启动缓冲积压 8 帧：不限速时几乎瞬时排空；阈值为 2、按 2× 节流时总耗时约 (8/2)×128≈512 ms（§21.8）。
    let run = |backlog: usize, x: f64| async move {
        let state = Arc::new(Mutex::new(RecState::default()));
        let shared = spawn(
            test_handler(Arc::new(Mutex::new(Vec::new()))),
            8,
            Some(rec_factory_delay(state.clone(), true, 300)),
        );
        shared.store_config(AsrConfig {
            auto_reconnect: false,
            send_audio_before_task_started: false,
            flush_backlog_frames: backlog,
            flush_catchup_x: x,
            ..Default::default()
        });
        shared.cmd_tx.try_send(Command::StartTask).unwrap();
        // 必须等会话真正进入 Starting（已建立链路、run-task 已发），否则 feed 会按 Idle 拒绝。
        poll_until(
            || shared.raw_states().1 == TaskState::Starting,
            "进入 Starting",
        )
        .await;
        for _ in 0..6 {
            shared.cmd_tx.try_send(Command::FeedPcm(vec![1])).unwrap();
        }
        poll_until(
            || {
                let n = state.lock().unwrap().frames.len();
                n >= 6
            },
            "启动缓冲排空",
        )
        .await;
        let st = state.lock().unwrap();
        let span = st
            .frame_times
            .last()
            .unwrap()
            .duration_since(*st.frame_times.first().unwrap());
        let n = st.frames.len();
        drop(st);
        let _ = shared.cmd_tx.try_send(Command::Shutdown);
        (n, span)
    };

    let (n_fast, span_fast) = run(0, 2.0).await;
    assert_eq!(n_fast, 6);
    assert!(span_fast < Duration::from_millis(150), "不限速时应瞬时排空，实际 {:?}", span_fast);

    let (n_slow, span_slow) = run(2, 2.0).await;
    assert_eq!(n_slow, 6);
    assert!(
        span_slow > Duration::from_millis(250),
        "阈值触发后应按 2× 节流，实际总跨度 {:?} 过短",
        span_slow
    );
}


#[tokio::test]
async fn prestart_audio_is_sent_before_task_started() {
    // 协议实测：服务端允许 run-task 后、task-started 前接收二进制音频。
    // 这里用 auto_start=false 模拟“ack 尚未返回”，验证音频已经上行而不是留在启动缓冲。
    let cfg = AsrConfig {
        auto_reconnect: false,
        send_audio_before_task_started: true,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), false)));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || shared.raw_states().1 == TaskState::Starting,
        "进入 Starting",
    )
    .await;
    for i in 1u8..=3 {
        shared.cmd_tx.try_send(Command::FeedPcm(vec![i])).unwrap();
    }
    poll_until(
        || state.lock().unwrap().frames.len() >= 3,
        "task-started 前音频已上行",
    )
    .await;
    let st = state.lock().unwrap();
    assert_eq!(st.frames, vec![vec![1], vec![2], vec![3]]);
    assert!(
        !events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "mock 未发 task-started，音频仍应已上行"
    );
    drop(st);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

#[tokio::test]
async fn prestart_audio_can_be_disabled() {
    // 关闭开关时必须保持旧语义：音频留在启动缓冲，等 task-started 后 flush。
    let cfg = AsrConfig {
        auto_reconnect: false,
        send_audio_before_task_started: false,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(
        test_handler(events.clone()),
        8,
        Some(rec_factory_delay(state.clone(), true, 100)),
    );
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || shared.raw_states().1 == TaskState::Starting,
        "进入 Starting",
    )
    .await;
    shared.cmd_tx.try_send(Command::FeedPcm(vec![1])).unwrap();
    tokio::time::sleep(Duration::from_millis(40)).await;
    assert!(
        state.lock().unwrap().frames.is_empty(),
        "开关关闭时不得在 task-started 前上行"
    );
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;
    poll_until(
        || state.lock().unwrap().frames.len() >= 1,
        "task-started 后补发",
    )
    .await;
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

#[tokio::test]
async fn task_started_event_is_emitted_before_startup_flush() {
    // TaskStarted 表示云端任务已建立，不应被启动缓冲的发送耗时拖后。
    // 让每帧二进制发送延迟 300 ms；事件必须在 250 ms 内到达，音频随后才上行。
    let cfg = AsrConfig {
        auto_reconnect: false,
        send_audio_before_task_started: false,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    state.lock().unwrap().binary_delay_ms = 300;
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    for i in 1u8..=2 {
        shared.cmd_tx.try_send(Command::FeedPcm(vec![i])).unwrap();
    }
    let started = Instant::now();
    poll_until(
        || {
            events
                .lock()
                .unwrap()
                .iter()
                .any(|e| matches!(e, AsrEvent::TaskStarted))
        },
        "TaskStarted",
    )
    .await;
    assert!(
        started.elapsed() < Duration::from_millis(250),
        "TaskStarted 被启动缓冲 flush 拖后：{:?}",
        started.elapsed()
    );
    poll_until(
        || state.lock().unwrap().frames.len() >= 2,
        "启动缓冲随后上行",
    )
    .await;
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

#[tokio::test]
async fn startup_send_failure_resumes_once_with_new_task() {
    // 以为链路可用、发包失败：重连后新 task_id 重放未上行帧，且只续一次（§21.5）。
    let cfg = AsrConfig {
        auto_reconnect: true,
        send_audio_before_task_started: false,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    state.lock().unwrap().fail_conns = vec![1];
    let events = Arc::new(Mutex::new(Vec::new()));
    // 关键：让 4 个 FeedPcm 先落到 startup_buffer，再回 task-started。
    // 若 mock 立即回 task-started，flush 成功后才到达的 FeedPcm 已不属于
    // “启动期续跑”窗口，task_announced=true 时会按设计直接失败，测试就变成
    // 在赌 FeedPcm 与 task-started 的调度顺序（整包并行时约 1/8 偶发超时）。
    let shared = spawn(
        test_handler(events.clone()),
        8,
        Some(rec_factory_delay(state.clone(), true, 300)),
    );
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    for i in 1u8..=4 {
        shared.cmd_tx.try_send(Command::FeedPcm(vec![i])).unwrap();
    }
    poll_until(
        || state.lock().unwrap().run_task_ids.len() >= 2,
        "续跑重发 run-task",
    )
    .await;
    poll_until(
        || state.lock().unwrap().frames.len() >= 4,
        "重放未上行帧",
    )
    .await;

    let st = state.lock().unwrap();
    assert_ne!(st.run_task_ids[0], st.run_task_ids[1], "续跑必须换新 task_id");
    assert_eq!(
        st.frames,
        vec![vec![1], vec![2], vec![3], vec![4]],
        "重放顺序与原顺序一致，且不重复"
    );
    drop(st);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn startup_resume_stops_after_retry_quota() {
    // 每条连接发包都失败：重试配额（3）耗尽后停止续跑，不得死循环（§21.6）。
    let cfg = AsrConfig {
        auto_reconnect: true,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    state.lock().unwrap().fail_conns = vec![1, 2, 3, 4, 5, 6];
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    shared.cmd_tx.try_send(Command::FeedPcm(vec![1])).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskFailed { .. })),
        "任务失败终态",
    )
    .await;
    tokio::time::sleep(Duration::from_millis(1_500)).await;
    let n = state.lock().unwrap().run_task_ids.len();
    assert!(n <= 3, "重试次数应受配额约束，实际 {}", n);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

// ---- 3.0.6：close 码归类与积压峰值 ----


#[test]
fn classify_close_rules() {
    use crate::session::{classify_close, close_is_fatal};
    // 一次即 fatal：1008 / 1009 / 1011 / 4xxx
    assert!(close_is_fatal(1008) && close_is_fatal(1009) && close_is_fatal(1011));
    assert!(close_is_fatal(4004) && close_is_fatal(4999));
    // 1000 正常关闭、1006 异常关闭（半开链路的主要表现）都不 fatal
    assert!(!close_is_fatal(1000) && !close_is_fatal(1006));
    assert!(classify_close(1009, "message too big", None, 0).2);

    // 1006 首次不 fatal，同指纹第二次升级
    let (fp, n, fatal) = classify_close(1006, "abnormal closure", None, 0);
    assert!(!fatal);
    assert_eq!(n, 1);
    let (fp2, n2, fatal2) = classify_close(1006, "abnormal closure", fp.as_deref(), n);
    assert_eq!(fp2, fp);
    assert_eq!(n2, 2);
    assert!(fatal2, "同指纹重复两次必须升级为 fatal");

    // 指纹不同即重新计数，不叠加
    let (_, n3, fatal3) = classify_close(1006, "another reason", fp2.as_deref(), n2);
    assert_eq!(n3, 1);
    assert!(!fatal3);
}


#[tokio::test]
async fn close_1009_fails_task_without_reconnect() {
    // 服务端以 1009（message too big）拒绝：即便 auto_reconnect=true 也不允许重连（§21.8）。
    let cfg = AsrConfig {
        auto_reconnect: true,
        task_started_timeout_ms: 1500,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let close = Arc::new(Mutex::new(Some((1009u16, "message too big".to_string()))));
    let factory = probe_factory(Arc::new(AtomicUsize::new(0)), close, true);
    let shared = spawn(test_handler(events.clone()), 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || {
            events.lock().unwrap().iter().any(|e| {
                matches!(e, AsrEvent::TaskFailed { code, .. } if code == "CLOSE_1009")
            })
        },
        "TaskFailed CLOSE_1009",
    )
    .await;

    tokio::time::sleep(Duration::from_millis(200)).await;
    assert!(
        !events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::Reconnected)),
        "fatal close 不应触发重连"
    );
    assert_eq!(shared.raw_states().1, TaskState::Failed);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn lag_frames_records_peak_backlog() {
    // 启动期积压 8 帧：`lag_frames` 应记录到峰值，排空后 `queue_depth` 归零但峰值保留。
    let state = Arc::new(Mutex::new(RecState::default()));
    let shared = spawn(
        test_handler(Arc::new(Mutex::new(Vec::new()))),
        8,
        Some(rec_factory_delay(state.clone(), true, 300)),
    );
    shared.store_config(AsrConfig {
        auto_reconnect: false,
        send_audio_before_task_started: false,
        ..Default::default()
    });
    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || shared.raw_states().1 == TaskState::Starting,
        "进入 Starting",
    )
    .await;
    for _ in 0..8 {
        shared.cmd_tx.try_send(Command::FeedPcm(vec![1])).unwrap();
    }
    poll_until(
        || state.lock().unwrap().frames.len() >= 8,
        "启动缓冲排空",
    )
    .await;

    let snap = shared.stats_snapshot();
    assert!(
        snap.lag_frames >= 8,
        "峰值应至少记录到 8 帧积压，实际 {}",
        snap.lag_frames
    );
    // 排空已推进（快照深度明显低于峰值），但峰值不被回落覆盖。
    assert!(
        snap.queue_depth < snap.lag_frames,
        "排空后快照深度 {} 应低于峰值 {}",
        snap.queue_depth,
        snap.lag_frames
    );
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn silent_server_does_not_kill_healthy_uplink() {
    // 回归：上行每帧都会调 `arm_idle`，曾把“首次到点后重新武装”的截止点按 last_inbound
    // 重算成已过期，导致 2×idle 退化为 1×idle（实测 3.0 s 窗口在 3.06 s 就判死）。
    // 这里把窗口压到 500 ms：首窗 500 ms 到点只记 strike，第二窗再满 500 ms才允许失败。
    let cfg = AsrConfig {
        idle_timeout_ms: 500,
        auto_reconnect: false,
        task_started_timeout_ms: 1500,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let state = Arc::new(Mutex::new(RecState::default()));
    let shared = spawn(
        test_handler(events.clone()),
        8,
        Some(rec_factory(state, true)),
    );
    shared.store_config(cfg);
    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    let start = Instant::now();
    let mut failed_at = None;
    // v1.16 判据：上行健康（帧持续送出、积压为 0）时，服务端长时间不出结果
    // 不能判死——真云端会等断句。这里持续上行 1.8 s 且服务端全程不回，必须活着。
    while start.elapsed() < Duration::from_millis(1800) {
        let _ = shared.cmd_tx.try_send(Command::FeedPcm(vec![1]));
        if failed_at.is_none()
            && events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskFailed { .. }))
        {
            failed_at = Some(start.elapsed());
        }
        tokio::time::sleep(Duration::from_millis(40)).await;
    }
    assert!(
        failed_at.is_none(),
        "上行健康时服务端静默不应判死，实际在 {failed_at:?} 失败"
    );
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn tail_window_times_out_when_host_stops_feeding() {
    // 回归：宿主松手后不再喂帧，尾帧窗口必须自己到点收尾，否则任务永久停在 Streaming
    // （真云验收 tail_2 / tail_8 曾在 12 s 内既无 finished 也无 failed）。
    let cfg = AsrConfig { tail_frames: 2, auto_reconnect: false, ..Default::default() };
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    shared.cmd_tx.try_send(Command::FeedPcm(vec![1])).unwrap();
    shared.cmd_tx.try_send(Command::FinishTask { tail: Vec::new() }).unwrap();
    // 不再喂任何帧：窗口应是 ~2×frame_ms（默认 256 ms），给 800 ms 余量。
    let deadline = tokio::time::Instant::now() + Duration::from_millis(800);
    loop {
        if state.lock().unwrap().texts.iter().any(|t| t == "finish-task") {
            break;
        }
        assert!(tokio::time::Instant::now() < deadline, "尾帧窗口未兜底，finish-task 一直没发");
        tokio::time::sleep(Duration::from_millis(20)).await;
    }
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn tail_window_scales_with_tail_frames() {
    // 回归：兜底窗口曾固定为 2×frame_ms，tail_frames=6 在第 2 帧前就被掐断，
    // 语义上退化成 tail=2。窗口必须随 N 放大：宿主按实时节奏补帧时，N 帧都要被收下。
    let cfg = AsrConfig {
        tail_frames: 6,
        audio_frame_ms: 100,
        auto_reconnect: false,
        ..Default::default()
    };
    let state = Arc::new(Mutex::new(RecState::default()));
    let events = Arc::new(Mutex::new(Vec::new()));
    let shared = spawn(test_handler(events.clone()), 8, Some(rec_factory(state.clone(), true)));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    shared.cmd_tx.try_send(Command::FeedPcm(vec![1])).unwrap();
    shared.cmd_tx.try_send(Command::FinishTask { tail: Vec::new() }).unwrap();
    // 按 100 ms 实时节奏补 5 帧（=500 ms < 窗口 900 ms）：期间不得发 finish-task。
    for i in 0..5 {
        tokio::time::sleep(Duration::from_millis(100)).await;
        shared.cmd_tx.try_send(Command::FeedPcm(vec![i as u8 + 2])).unwrap();
    }
    assert!(
        !state.lock().unwrap().texts.iter().any(|t| t == "finish-task"),
        "只补了 5 帧（< 6），窗口未到点就发了 finish-task，说明窗口被压到了 2 帧"
    );

    // 第 6 帧到齐 → 立即收尾。
    shared.cmd_tx.try_send(Command::FeedPcm(vec![9])).unwrap();
    poll_until(
        || state.lock().unwrap().texts.iter().any(|t| t == "finish-task"),
        "finish-task",
    )
    .await;
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}
