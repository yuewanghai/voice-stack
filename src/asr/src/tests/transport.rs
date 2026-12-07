use super::*;


#[tokio::test]
async fn local_ws_handshake_succeeds() {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();

    // 服务端：完成 WS 握手，收到 run-task 后回 task-started。
    let server = tokio::spawn(async move {
        let (stream, _) = listener.accept().await.unwrap();
        let mut ws = accept_async(stream).await.unwrap();
        let msg = ws.next().await.unwrap().unwrap();
        let text = msg.into_text().unwrap();
        let v: serde_json::Value = serde_json::from_str(&text).unwrap();
        let task_id = v["header"]["task_id"].as_str().unwrap().to_string();
        let started = json!({"header": {"event": "task-started", "task_id": task_id}});
        ws.send(Message::Text(started.to_string())).await.unwrap();
        tokio::time::sleep(Duration::from_secs(5)).await;
    });

    let cfg = AsrConfig {
        api_key: "test-key".to_string(),
        endpoint: format!("ws://{addr}"),
        ..Default::default()
    };

    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    // factory=None：走默认工厂 WsConn::connect，真实完成 TCP + WS 握手。
    let shared = spawn(handler, 8, None);
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    let (conn, _task) = shared.snapshot();
    assert_eq!(conn, ConnState::Connected);

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
    server.abort();
}


#[tokio::test]
async fn local_ws_401_is_auth_failed_no_reconnect() {
    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();

    // 服务端：不做 WS 升级，直接回 401 并保持连接片刻。
    let server = tokio::spawn(async move {
        let (mut stream, _) = listener.accept().await.unwrap();
        let _ = stream
            .write_all(b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n")
            .await;
        let _ = stream.flush().await;
        tokio::time::sleep(Duration::from_secs(2)).await;
    });

    let cfg = AsrConfig {
        api_key: "bad-key".to_string(),
        endpoint: format!("ws://{addr}"),
        ..Default::default()
    };
    // 保持默认 auto_reconnect=true，验证鉴权失败不触发重连。

    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let shared = spawn(handler, 8, None);
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "ConnectionLost",
    )
    .await;

    let (conn, task) = shared.snapshot();
    assert_eq!(conn, ConnState::Failed);
    assert_eq!(task, TaskState::Failed);
    assert!(
        shared.last_error().contains("鉴权失败"),
        "last_error={}",
        shared.last_error()
    );

    // 鉴权失败不得自动重连：等待一个退避窗口后仍无 Reconnected 事件。
    tokio::time::sleep(Duration::from_millis(300)).await;
    assert!(
        !events
            .lock()
            .unwrap()
            .iter()
            .any(|e| matches!(e, AsrEvent::Reconnected)),
        "鉴权失败不应触发重连"
    );

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
    server.abort();
}


#[tokio::test]
async fn connect_timeout_marks_failed_not_connecting() {
    let cfg = AsrConfig {
        endpoint: "ws://127.0.0.1:1/ws".to_string(),
        connect_timeout_ms: 200,
        auto_reconnect: false,
        ..Default::default()
    };

    // 工厂永久 pending：握手在 connect_timeout_ms 内无法完成，触发超时断连路径。
    let factory: TransportFactory =
        Arc::new(|_cfg: &AsrConfig| Box::pin(std::future::pending()));

    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "ConnectionLost",
    )
    .await;

    let (conn, task) = shared.snapshot();
    assert_eq!(conn, ConnState::Failed, "超时后不得停留在 Connecting");
    assert_eq!(task, TaskState::Failed);

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

// ---- 第四轮评审回归：握手期取消抢占、配置类连接错误复位 ----


#[test]
fn config_rejects_invalid_endpoint() {
    // 非法 / 非 ws(s) 协议的端点在 configure 阶段即被拒绝（§10.1）。
    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["endpoint"] = json!("not a url");
    assert!(matches!(
        AsrConfig::from_json(&v.to_string(), true),
        Err(CoreError::InvalidConfig(_))
    ));

    let mut v2: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v2["endpoint"] = json!("ftp://example.com/ws");
    assert!(matches!(
        AsrConfig::from_json(&v2.to_string(), true),
        Err(CoreError::InvalidConfig(_))
    ));
}


#[tokio::test]
async fn cancel_during_handshake_aborts_connecting() {
    let cfg = AsrConfig {
        endpoint: "ws://127.0.0.1:1/ws".to_string(),
        connect_timeout_ms: 5000,
        auto_reconnect: false,
        ..Default::default()
    };
    // 工厂永久 pending：握手一直不完成，模拟服务端只 accept 不回响应。
    let factory: TransportFactory =
        Arc::new(|_cfg: &AsrConfig| Box::pin(std::future::pending()));

    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    // 等待进入握手期。
    poll_until(
        || shared.snapshot().0 == ConnState::Connecting,
        "进入 Connecting",
    )
    .await;

    // 握手期 cancel 应被主循环及时取到并抢占，而不是排队等到握手超时。
    let _ = shared.cmd_tx.try_send(Command::Cancel);
    poll_until(
        || shared.snapshot().0 == ConnState::Disconnected,
        "cancel 后回 Disconnected",
    )
    .await;

    let (conn, task) = shared.snapshot();
    assert_eq!(conn, ConnState::Disconnected, "握手未建立，cancel 后回 Disconnected");
    assert_eq!(task, TaskState::Idle);

    // 握手 future 已被取消：短窗口内不应再冒出超时断连或任务开始事件。
    tokio::time::sleep(Duration::from_millis(300)).await;
    let ev = events.lock().unwrap();
    assert!(
        !ev.iter()
            .any(|e| matches!(e, AsrEvent::ConnectionLost | AsrEvent::TaskStarted))
    );
    let (conn2, _) = shared.snapshot();
    assert_eq!(conn2, ConnState::Disconnected);

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn invalid_config_connect_error_resets_failed_no_reconnect() {    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    // 工厂立即返回本地配置错误：连接态必须复位 Failed，不得残留 Connecting，也不自动重连。
    let factory: TransportFactory = Arc::new(|_cfg: &AsrConfig| {
        Box::pin(async { Err(CoreError::InvalidConfig("端点地址非法".to_string())) })
    });
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    let _ = shared.cmd_tx.try_send(Command::StartTask);
    poll_until(
        || shared.snapshot().0 == ConnState::Failed,
        "连接态 Failed",
    )
    .await;

    let (conn, _task) = shared.snapshot();
    assert_eq!(conn, ConnState::Failed, "配置类连接错误不得残留 Connecting");
    assert!(shared.last_error().contains("非法"));

    // 本地配置错误不抛链路事件、不触发重连。
    tokio::time::sleep(Duration::from_millis(300)).await;
    let ev = events.lock().unwrap();
    assert!(
        !ev.iter()
            .any(|e| matches!(e, AsrEvent::Reconnected | AsrEvent::ConnectionLost))
    );

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

// ---- 第五轮评审回归：明文协议收紧、cancel 撤销在途退避重连 ----


#[test]
fn config_ws_non_loopback_rejected_loopback_ok() {
    // 明文 ws:// 仅回环例外；公网主机必须 wss://（§11.7.8）。
    let mut v: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v["endpoint"] = json!("ws://example.com/ws");
    assert!(matches!(
        AsrConfig::from_json(&v.to_string(), true),
        Err(CoreError::InvalidConfig(_))
    ));

    let mut v2: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v2["endpoint"] = json!("ws://127.0.0.1:8080/ws");
    assert!(AsrConfig::from_json(&v2.to_string(), true).is_ok());

    let mut v3: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v3["endpoint"] = json!("ws://localhost:8080/ws");
    assert!(AsrConfig::from_json(&v3.to_string(), true).is_ok());

    let mut v4: serde_json::Value = serde_json::from_str(&base_json()).unwrap();
    v4["endpoint"] = json!("wss://example.com/ws");
    assert!(AsrConfig::from_json(&v4.to_string(), true).is_ok());
}


#[tokio::test]
async fn cancel_clears_pending_reconnect() {
    // 首次握手失败排定退避重连；再次启动握手期 cancel 必须撤销已排定的重连，
    // 退避到点不得自动重建链路（§4.5.5）。
    let cfg = AsrConfig {
        endpoint: "ws://127.0.0.1:1/ws".to_string(),
        connect_timeout_ms: 5000,
        auto_reconnect: true,
        ..Default::default()
    };
    let calls = Arc::new(AtomicUsize::new(0));
    let calls_clone = calls.clone();
    let factory: TransportFactory = Arc::new(move |_cfg: &AsrConfig| {
        let calls = calls_clone.clone();
        Box::pin(async move {
            match calls.fetch_add(1, Ordering::SeqCst) {
                // 首次：模拟网络失败，on_lost 排定退避重连。
                0 => Err(CoreError::Network("模拟首次握手失败".to_string())),
                // 第二次：握手挂起，供握手期 cancel 抢占。
                1 => std::future::pending().await,
                // 第三次：仅当退避重连未被撤销时才会被调用。
                _ => Ok(Box::new(MockTransport {
                    outbound_text: Arc::new(Mutex::new(Vec::new())),
                    outbound_binary: Arc::new(Mutex::new(Vec::new())),
                    scripted: Arc::new(Mutex::new(VecDeque::new())),
                    task_id: Arc::new(Mutex::new(None)),
                    auto_start: false,
                }) as Box<dyn Transport>),
            }
        })
    });

    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    // 首次启动：失败并排定退避。
    let _ = shared.cmd_tx.try_send(Command::StartTask);
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "ConnectionLost",
    )
    .await;

    // 再次启动：进入握手期（第二次工厂挂起）。
    let _ = shared.cmd_tx.try_send(Command::StartTask);
    poll_until(
        || shared.snapshot().0 == ConnState::Connecting,
        "进入 Connecting",
    )
    .await;

    // 握手期 cancel，撤销在途握手与已排定的退避重连。
    let _ = shared.cmd_tx.try_send(Command::Cancel);
    poll_until(
        || shared.snapshot().0 == ConnState::Disconnected,
        "cancel 后回 Disconnected",
    )
    .await;

    // 覆盖一个完整退避窗口（默认 backoff 第 0 次 = 1s）。
    tokio::time::sleep(Duration::from_millis(1500)).await;

    let ev = events.lock().unwrap();
    assert!(
        !ev.iter().any(|e| matches!(e, AsrEvent::Reconnected)),
        "cancel 后不得触发自动重连"
    );
    assert_eq!(
        calls.load(Ordering::SeqCst),
        2,
        "不得走到第三次工厂（退避重连）"
    );
    let (conn, _) = shared.snapshot();
    assert_ne!(conn, ConnState::Connected, "重连不得自动建链");

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


/// 真实 `wss://` 云端冒烟（默认 `#[ignore]`，需显式 `-- --ignored` 并注入密钥）。
///
/// 门控：环境变量 `QWEN_ASR_KEY` 缺失时直接返回，不计失败；`QWEN_ASR_ENDPOINT` 可选覆盖端点。
/// 覆盖范围：真实握手建链、任务就绪、以及不喂音频直接 finish 后服务端 `task-failed`
/// 错误字段在协议解析层的读取。注意：本用例在 Rust 层使用 `TestHandler`，不经过
/// C ABI 字符串层（`AbiHandler::on_event` / `fill_event` / `CString`），事件字符串
/// NUL 结尾的 C 侧覆盖由 `examples/abi_smoke.c` 在 ASan 环境下承担。
#[tokio::test]
#[ignore = "需 QWEN_ASR_KEY 环境变量；cargo test -- --ignored 运行"]
async fn real_wss_smoke_gated_by_env() {
    let key = match std::env::var("QWEN_ASR_KEY") {
        Ok(k) if !k.trim().is_empty() => k,
        _ => return,
    };
    let endpoint = std::env::var("QWEN_ASR_ENDPOINT")
        .unwrap_or_else(|_| "wss://dashscope.aliyuncs.com/api-ws/v1/inference".to_string());

    let cfg = AsrConfig {
        api_key: key,
        endpoint,
        auto_reconnect: false,
        ..Default::default()
    };

    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let shared = spawn(handler, 8, None);
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();

    // 先等任务就绪（握手 + task-started）。
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    // 不喂任何音频直接 finish：确定性触发服务端 task-failed（NO_VALID_AUDIO_ERROR），
    // 覆盖真实链路上 task-failed 错误字段解析。
    shared.cmd_tx.try_send(Command::FinishTask { tail: Vec::new() }).unwrap();
    poll_until(
        || {
            let ev = events.lock().unwrap();
            ev.iter().any(|e| {
                matches!(e, AsrEvent::TaskFailed { .. }) || matches!(e, AsrEvent::ConnectionLost)
            })
        },
        "task-failed 或断链终态",
    )
    .await;

    // 若拿到 TaskFailed，校验错误码 / 消息可读且非空；未拿到则以断链终态通过（鉴权 / 网络场景）。
    let failed: Option<(String, String)> = events
        .lock()
        .unwrap()
        .iter()
        .find_map(|e| match e {
            AsrEvent::TaskFailed { code, message } => {
                Some((code.clone(), message.clone()))
            }
            _ => None,
        });
    if let Some((code, message)) = failed {
        assert!(!code.is_empty() || !message.is_empty(), "task-failed 错误字段不应为空");
        let _ = code;
        let _ = message;
    }

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

// ---- 保活失步判定与 close 原因留存回归 ----
