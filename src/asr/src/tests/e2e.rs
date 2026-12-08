use super::*;


#[tokio::test]
async fn end_to_end_via_mock() {
    let mut cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    // 模拟产品三槽池：任务结束后同一链路应重新成为 ready 热槽。
    cfg.prewarm_connection = true;
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = Arc::new(TestHandler { events: events.clone(), probe: Mutex::new(None) });
    let outbound_text = Arc::new(Mutex::new(Vec::new()));
    let outbound_binary = Arc::new(Mutex::new(Vec::new()));
    let scripted = Arc::new(Mutex::new(VecDeque::new()));
    let factory = mock_factory(outbound_text.clone(), outbound_binary.clone(), scripted, true);

    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    // 稳态喂帧：应进入发送泵并由 Mock 记录为二进制上行。
    for _ in 0..3 {
        shared.cmd_tx.try_send(Command::FeedPcm(vec![0u8; 320])).unwrap();
    }
    poll_until(
        || !outbound_binary.lock().unwrap().is_empty(),
        "音频帧上行",
    )
    .await;

    shared.cmd_tx.try_send(Command::FinishTask { tail: Vec::new() }).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskFinished { .. })),
        "TaskFinished",
    )
    .await;

    // 运行指令帧齐全。
    let texts = outbound_text.lock().unwrap();
    assert!(texts.iter().any(|t| t.contains("run-task")));
    assert!(texts.iter().any(|t| t.contains("finish-task")));
    drop(texts);

    // 终态回到 Idle，链路保持 Connected；复用槽必须恢复 prewarm_ready。
    let (conn, task) = shared.snapshot();
    assert_eq!(conn, ConnState::Connected);
    assert_eq!(task, TaskState::Idle);
    assert!(shared.prewarm_ready(), "TaskFinished 后同一链路应恢复 ready");

    // 收到最终结果事件。
    let ev = events.lock().unwrap();
    assert!(ev.iter().any(|e| matches!(e, AsrEvent::SentenceFinal { .. })));
}


/// free 退出兜底：命令通道打满、Shutdown 无法入队时，置 quit 标志后任务在下一次
/// 被命令消费唤醒即退出，`done` 应在超时前置位（§5.6）。
#[tokio::test]
async fn free_quit_fallback_exits_when_command_channel_full() {
    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = Arc::new(TestHandler { events: events.clone(), probe: Mutex::new(None) });
    let outbound_text = Arc::new(Mutex::new(Vec::new()));
    let outbound_binary = Arc::new(Mutex::new(Vec::new()));
    let scripted = Arc::new(Mutex::new(VecDeque::new()));
    let factory = mock_factory(outbound_text, outbound_binary, scripted, true);

    // 命令通道容量 2，便于打满。
    let shared = spawn(handler, 2, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    // 打满命令通道：持续喂帧直到 try_send 返回 Full。
    let mut channel_full = false;
    for _ in 0..64 {
        if let Err(tokio::sync::mpsc::error::TrySendError::Full(_)) =
            shared.cmd_tx.try_send(Command::FeedPcm(vec![0u8; 320]))
        {
            channel_full = true;
            break;
        }
    }
    assert!(channel_full, "命令通道应被打满以模拟 Shutdown 入队失败");

    // 复刻 free 兜底：置 quit，且不再尝试入队 Shutdown（此时入队必失败）。
    shared.quit.store(true, Ordering::Relaxed);

    // 任务消费已入队命令后在主循环末尾见到 quit 即退出；done 应在 2s 内置位。
    assert!(
        shared.done.wait_timeout(Duration::from_secs(2)),
        "quit 兜底置位后任务应在超时前退出"
    );
}


#[tokio::test]
async fn stale_task_id_events_are_dropped() {
    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = Arc::new(TestHandler { events: events.clone(), probe: Mutex::new(None) });
    let outbound_text = Arc::new(Mutex::new(Vec::new()));
    let outbound_binary = Arc::new(Mutex::new(Vec::new()));
    let scripted = Arc::new(Mutex::new(VecDeque::new()));
    let factory = mock_factory(outbound_text, outbound_binary, scripted.clone(), true);
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    // 注入一条 task_id 不属于当前任务的句子事件，归属路由应将其丢弃，不驱动状态迁移。
    let stale = json!({
        "header": {"event": "result-generated", "task_id": "stale-id"},
        "payload": {"output": {"sentence": {"sentence_id": 9, "text": "陈旧", "sentence_begin": true, "sentence_end": false}}}
    });
    scripted.lock().unwrap().push_back(stale.to_string());

    tokio::time::sleep(Duration::from_millis(150)).await;

    let ev = events.lock().unwrap();
    assert!(
        !ev.iter().any(|e| matches!(
            e,
            AsrEvent::Intermediate { .. } | AsrEvent::SentenceBegin { .. } | AsrEvent::SentenceFinal { .. }
        )),
        "陈旧 task_id 事件不应上抛"
    );
    let (_conn, task) = shared.snapshot();
    assert_eq!(task, TaskState::Streaming);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn concurrent_feed_and_snapshot_no_deadlock() {
    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = Arc::new(TestHandler {
        events: events.clone(),
        probe: Mutex::new(None),
    });
    let outbound_binary = Arc::new(Mutex::new(Vec::new()));
    let factory = mock_factory(
        Arc::new(Mutex::new(Vec::new())),
        outbound_binary.clone(),
        Arc::new(Mutex::new(VecDeque::new())),
        true,
    );

    let shared = spawn(handler.clone(), 64, Some(factory));
    shared.store_config(cfg.clone());
    *handler.probe.lock().unwrap() = Some(shared.clone());

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    // 多线程并发喂帧；主线程并发查询快照，验证无死锁、无竞争 panic。
    let mut workers = Vec::new();
    for _ in 0..4 {
        let tx = shared.cmd_tx.clone();
        workers.push(std::thread::spawn(move || {
            for _ in 0..50 {
                let _ = tx.try_send(Command::FeedPcm(vec![0u8; 160]));
            }
        }));
    }
    for _ in 0..200 {
        let _ = shared.snapshot();
    }
    for w in workers {
        w.join().unwrap();
    }

    // 等待在途帧被消费后再投递 finish；通道满时短暂重试，避免 finish 被静默丢弃。
    for _ in 0..20 {
        if shared.cmd_tx.try_send(Command::FinishTask { tail: Vec::new() }).is_ok() {
            break;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskFinished { .. })),
        "TaskFinished",
    )
    .await;

    let (_conn, task) = shared.snapshot();
    assert_eq!(task, TaskState::Idle);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn feed_and_cancel_race_leaks_no_frame() {
    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = Arc::new(TestHandler { events: events.clone(), probe: Mutex::new(None) });
    let outbound_binary = Arc::new(Mutex::new(Vec::new()));
    let scripted = Arc::new(Mutex::new(VecDeque::new()));
    // auto_start=false：不回 task-started，任务停在 Starting，覆盖 Starting 窗口的 feed/cancel 竞态。
    let factory = mock_factory(
        Arc::new(Mutex::new(Vec::new())),
        outbound_binary.clone(),
        scripted,
        false,
    );
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    let _ = shared.cmd_tx.try_send(Command::StartTask);

    let tx = shared.cmd_tx.clone();
    let h = std::thread::spawn(move || {
        for _ in 0..30 {
            let _ = tx.try_send(Command::FeedPcm(vec![0u8; 160]));
        }
    });
    tokio::time::sleep(Duration::from_millis(20)).await;
    let _ = shared.cmd_tx.try_send(Command::Cancel);
    h.join().unwrap();

    poll_until(
        || {
            let (_, t) = shared.snapshot();
            t == TaskState::Idle
        },
        "cancel 后回到 Idle",
    )
    .await;

    // 下一任务不得带上一任务残留帧（cancel 已清空本地缓冲）。
    outbound_binary.lock().unwrap().clear();
    let _ = shared.cmd_tx.try_send(Command::StartTask);
    tokio::time::sleep(Duration::from_millis(120)).await;
    assert!(
        outbound_binary.lock().unwrap().is_empty(),
        "cancel 后残留帧不得泄漏到下一任务"
    );
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn connect_failure_emits_connection_lost() {
    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = Arc::new(TestHandler { events: events.clone(), probe: Mutex::new(None) });
    let fail = Arc::new(Mutex::new(true));
    let fail_clone = fail.clone();
    let factory: TransportFactory = Arc::new(move |_cfg: &AsrConfig| {
        let fail = fail_clone.clone();
        Box::pin(async move {
            let mut f = fail.lock().unwrap();
            if *f {
                *f = false;
                Err(CoreError::Network("模拟首次握手失败".to_string()))
            } else {
                Ok(Box::new(MockTransport {
                    outbound_text: Arc::new(Mutex::new(Vec::new())),
                    outbound_binary: Arc::new(Mutex::new(Vec::new())),
                    scripted: Arc::new(Mutex::new(VecDeque::new())),
                    task_id: Arc::new(Mutex::new(None)),
                    auto_start: false,
                }) as Box<dyn Transport>)
            }
        })
    });
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    let _ = shared.cmd_tx.try_send(Command::StartTask);
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "ConnectionLost",
    )
    .await;

    let (conn, task) = shared.snapshot();
    assert_eq!(conn, ConnState::Failed);
    assert_eq!(task, TaskState::Failed);
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

// ---- 本地裸 WS 握手回归（真实传输层，不经 Mock 注入）----
