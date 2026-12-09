use super::*;


#[tokio::test]
async fn pong_timeout_emits_connection_lost() {
    // 短 ping 间隔、不回 Pong：超过应答窗口后判定链路失步（§4.5.4）。
    // 直接构造结构体绕过 3000 ms 下限校验，只为把窗口压到毫秒级便于测试。
    let cfg = AsrConfig {
        ping_interval_ms: 50,
        pong_timeout_ms: 100,
        auto_reconnect: false,
        task_started_timeout_ms: 1500,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let ping_count = Arc::new(AtomicUsize::new(0));
    let close = Arc::new(Mutex::new(None));
    let factory = probe_factory(ping_count.clone(), close, true);
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "失步 ConnectionLost",
    )
    .await;
    assert!(ping_count.load(Ordering::SeqCst) >= 1);
    assert!(shared.last_error().contains("Pong"), "last_error={}", shared.last_error());

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn pong_timeout_is_independent_of_ping_interval() {
    // 旧实现取 2×interval：50 ms 间隔会在 100 ms 判死。现在窗口独立取 3000 ms，
    // 按键后 1.2 s 必须仍无 ConnectionLost，2 s 内才判失步（§4.5.4）。
    let cfg = AsrConfig {
        ping_interval_ms: 50,
        pong_timeout_ms: 3_000,
        auto_reconnect: false,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let ping_count = Arc::new(AtomicUsize::new(0));
    let close = Arc::new(Mutex::new(None));
    let factory = probe_factory(ping_count.clone(), close, true);
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    tokio::time::sleep(Duration::from_millis(1_200)).await;
    assert!(
        !events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "窗口应为 3000 ms，1.2 s 时不应判失步"
    );
    assert!(ping_count.load(Ordering::SeqCst) >= 1, "应已发出 Ping");

    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "失步 ConnectionLost",
    )
    .await;

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn ping_disabled_ignores_pong_timeout() {
    // ping_interval_ms=0：完全不启用保活判定，pong_timeout_ms 再小也不判死（§20.3）。
    let cfg = AsrConfig {
        ping_interval_ms: 0,
        pong_timeout_ms: 100,
        auto_reconnect: false,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let ping_count = Arc::new(AtomicUsize::new(0));
    let close = Arc::new(Mutex::new(None));
    let factory = probe_factory(ping_count.clone(), close, true);
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    tokio::time::sleep(Duration::from_millis(1_500)).await;
    assert_eq!(ping_count.load(Ordering::SeqCst), 0, "Ping 禁用时不应发出 Ping");
    assert!(
        !events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "Ping 禁用时不应因 Pong 缺失判死"
    );

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn send_error_triggers_connection_lost_without_pong() {
    // 上行发送即失败（对端 RST / 服务端 close）必须立即断链，
    // 不得等 15 s Pong 窗口——窗口拉满 15 s、Ping 间隔 30 s 作为反证（§20.3）。
    let cfg = AsrConfig {
        ping_interval_ms: 30_000,
        pong_timeout_ms: 15_000,
        auto_reconnect: false,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let ping_count = Arc::new(AtomicUsize::new(0));
    let close = Arc::new(Mutex::new(None));
    let factory = probe_factory_ex(ping_count.clone(), close, true, true);
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    let t0 = Instant::now();
    shared.cmd_tx.try_send(Command::FeedPcm(vec![0u8; 320])).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "发送失败 ConnectionLost",
    )
    .await;
    let elapsed = t0.elapsed();
    assert!(
        elapsed < Duration::from_millis(1_000),
        "发送失败应在 1 s 内断链，实际 {:?}（未走 send 错误路径）",
        elapsed
    );
    assert!(
        !shared.last_error().contains("Pong"),
        "发送失败不应被误记为 Pong 失步：{}",
        shared.last_error()
    );

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn pong_timeout_reconnects_once() {
    // Pong 失步后按 auto_reconnect 重建链路，且只重连一次（不并发重复建链）（§20.3）。
    let cfg = AsrConfig {
        ping_interval_ms: 50,
        pong_timeout_ms: 100,
        auto_reconnect: true,
        reconnect_max_attempts: 3,
        task_started_timeout_ms: 5_000,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let ping_count = Arc::new(AtomicUsize::new(0));
    let close = Arc::new(Mutex::new(None));
    let connects = Arc::new(AtomicUsize::new(0));
    let factory: TransportFactory = {
        let connects = connects.clone();
        let base = probe_factory(ping_count, close, false);
        Arc::new(move |cfg: &AsrConfig| -> BoxTransportFuture {
            let fut = base(cfg);
            let connects = connects.clone();
            Box::pin(async move {
                connects.fetch_add(1, Ordering::SeqCst);
                fut.await
            })
        })
    };
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();

    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "Pong 失步 ConnectionLost",
    )
    .await;
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::Reconnected)),
        "退避后 Reconnected",
    )
    .await;

    // 退避 1 s 后重建，稳定期内不得出现第二次建链。
    tokio::time::sleep(Duration::from_millis(800)).await;
    assert_eq!(
        connects.load(Ordering::SeqCst),
        2,
        "应只有首连 + 1 次重连，实际 {} 次（存在并发重复建链）",
        connects.load(Ordering::SeqCst)
    );

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


#[tokio::test]
async fn close_frame_reason_recorded_in_last_error() {
    // 对端 close 帧的 code / reason 留存到 last_error 与日志；对外事件仍为 ConnectionLost（§6.1）。
    let cfg = AsrConfig {
        auto_reconnect: false,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = test_handler(events.clone());
    let ping_count = Arc::new(AtomicUsize::new(0));
    let close = Arc::new(Mutex::new(Some((1000u16, "Bye".to_string()))));
    let factory = probe_factory(ping_count, close, false);
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "ConnectionLost",
    )
    .await;
    let err = shared.last_error();
    assert!(err.contains("1000"), "last_error={err}");
    assert!(err.contains("Bye"), "last_error={err}");

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

// ---- 统计出口（2.0.0 `qwen_asr_session_get_stats`） ----


#[cfg(not(feature = "abi-v4"))]
#[test]
fn stats_abi_prefix_contract_and_error_codes() {
    use crate::abi::{qwen_asr_session_get_stats, QwenAsrStatsC, STATS_SIZE};

    let s = crate::abi::qwen_asr_session_new();
    assert!(!s.is_null());

    // 全尺寸调用：新会话各计数为 0，usage 时长为 -1，struct_size 回填库尺寸。
    let mut full = QwenAsrStatsC::zeroed(STATS_SIZE as u32);
    assert_eq!(
        qwen_asr_session_get_stats(s as *const _, &mut full as *mut _),
        0
    );
    assert_eq!(full.struct_size as usize, STATS_SIZE);
    assert_eq!(full.frames_submitted, 0);
    assert_eq!(full.frames_buffered, 0);
    assert_eq!(full.frames_sent, 0);
    assert_eq!(full.queue_dropped, 0);
    assert_eq!(full.queue_rejected, 0);
    assert_eq!(full.channel_full, 0);
    assert_eq!(full.queue_depth, 0);
    assert_eq!(full.last_task_audio_ms, -1);

    // 最小前缀 8 字节：只写前缀（栈上 8 字节缓冲不被越界写），并回填库尺寸。
    let mut prefix = [0u8; 8];
    prefix[0..4].copy_from_slice(&8u32.to_le_bytes());
    assert_eq!(
        qwen_asr_session_get_stats(s as *const _, prefix.as_mut_ptr() as *mut QwenAsrStatsC),
        0
    );
    assert_eq!(u32::from_le_bytes(prefix[0..4].try_into().unwrap()) as usize, STATS_SIZE);

    // 参数与长度契约：空 out → 1001；struct_size 不足 8 → 1002；空句柄 → 1001。
    assert_eq!(
        qwen_asr_session_get_stats(s as *const _, std::ptr::null_mut()),
        1001
    );
    let mut tiny = QwenAsrStatsC::zeroed(4);
    assert_eq!(
        qwen_asr_session_get_stats(s as *const _, &mut tiny as *mut _),
        1002
    );
    assert_eq!(
        qwen_asr_session_get_stats(std::ptr::null(), &mut full as *mut _),
        1001
    );

    crate::abi::qwen_asr_session_free(s);
}


/// 回归：握手期喂入的音频必须被接受（不得返回 1003）。
/// 2.0.4 形态下此处返回 1003，2×/3× 压频实测丢 0.5–0.77 s，表现为开头缺字。
#[cfg(not(feature = "abi-v4"))]
#[test]
fn feed_ex_accepts_audio_during_handshake() {
    use crate::abi::{qwen_asr_session_feed_pcm_ex, qwen_asr_session_free,
        qwen_asr_session_new, qwen_asr_session_start_task};

    let s = qwen_asr_session_new();
    assert!(!s.is_null());
    let ep = stalled_ws_peer();
    assert_eq!(abi_configure(s, &ep), 0);
    assert_eq!(qwen_asr_session_start_task(s), 0);

    // 48 kHz / 双声道 / 200 ms：9600 帧 × 2 声道 × 2 字节。
    let pcm = vec![0u8; 9600 * 2 * 2];
    let rc = unsafe {
        qwen_asr_session_feed_pcm_ex(s, pcm.as_ptr(), pcm.len(), 48_000, 2)
    };
    assert_eq!(rc, 0, "握手期喂帧被拒（rc={rc}）");
    qwen_asr_session_free(s);
}


/// 聚合契约：48 kHz 双声道 1 s → 16 kHz 单声道 16000 样本 → 7 帧 2048 样本。
#[cfg(not(feature = "abi-v4"))]
#[test]
fn feed_ex_aggregates_48k_stereo_into_128ms_frames() {
    use crate::abi::{qwen_asr_session_feed_pcm_ex, qwen_asr_session_free,
        qwen_asr_session_get_stats, qwen_asr_session_new, qwen_asr_session_start_task,
        QwenAsrStatsC, STATS_SIZE};

    let s = qwen_asr_session_new();
    let ep = stalled_ws_peer();
    assert_eq!(abi_configure(s, &ep), 0);
    assert_eq!(qwen_asr_session_start_task(s), 0);

    let pcm = vec![0u8; 48_000 * 2 * 2];   // 1 s，双声道
    // 分 10 次喂入，模拟 100 ms 采集回调。
    for chunk in pcm.chunks(48_000 * 2 / 10) {
        assert_eq!(
            unsafe { qwen_asr_session_feed_pcm_ex(s, chunk.as_ptr(), chunk.len(), 48_000, 2) },
            0
        );
    }

    let mut st = QwenAsrStatsC::zeroed(STATS_SIZE as u32);
    assert_eq!(qwen_asr_session_get_stats(s as *const _, &mut st as *mut _), 0);
    eprintln!("submitted={} buffered={} depth={}", st.frames_submitted, st.frames_buffered, st.queue_depth);
    // 3.0.4 定稿：统一 128 ms；未收尾时只交付满块，16000/2048 = 7。
    assert_eq!(
        st.frames_submitted, 7,
        "期望 7 帧（7×2048，余 1664 待 flush），实际 {} 帧",
        st.frames_submitted
    );
    qwen_asr_session_free(s);
}


#[cfg(not(feature = "abi-v4"))]
#[test]
fn stats_zero_on_gate_rejected_feed() {
    // Idle 态喂帧被入口门禁拒绝（1003），既不投递也不计入 submitted/buffered。
    use crate::abi::{qwen_asr_session_feed_pcm_frame, qwen_asr_session_get_stats, QwenAsrStatsC,
        STATS_SIZE};
    let s = crate::abi::qwen_asr_session_new();
    assert!(!s.is_null());
    // 3.0.6：整帧长度 128 ms × 32 = 4096 字节；长度合法时才轮到状态门禁（1003）。
    let frame = vec![0u8; 4_096];
    assert_eq!(
        qwen_asr_session_feed_pcm_frame(s, frame.as_ptr(), frame.len()),
        1003
    );
    let mut st = QwenAsrStatsC::zeroed(STATS_SIZE as u32);
    assert_eq!(qwen_asr_session_get_stats(s as *const _, &mut st as *mut _), 0);
    assert_eq!(st.frames_submitted, 0);
    assert_eq!(st.frames_buffered, 0);
    assert_eq!(st.channel_full, 0);
    crate::abi::qwen_asr_session_free(s);
}


/// 全链路统计：3 帧入队并全部上行；任务结束写入服务端 usage 时长（mock 固定 1.0 s）。
#[tokio::test]
async fn stats_track_buffered_sent_and_usage_duration() {
    let cfg = AsrConfig::from_json(&base_json(), true).unwrap();
    let events = Arc::new(Mutex::new(Vec::new()));
    let handler = Arc::new(TestHandler { events: events.clone(), probe: Mutex::new(None) });
    let outbound_text = Arc::new(Mutex::new(Vec::new()));
    let outbound_binary = Arc::new(Mutex::new(Vec::new()));
    let scripted = Arc::new(Mutex::new(VecDeque::new()));
    let factory = mock_factory(outbound_text, outbound_binary.clone(), scripted, true);
    let shared = spawn(handler, 8, Some(factory));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    for _ in 0..3 {
        shared.cmd_tx.try_send(Command::FeedPcm(vec![0u8; 320])).unwrap();
    }
    poll_until(|| outbound_binary.lock().unwrap().len() >= 3, "3 帧上行").await;

    shared.cmd_tx.try_send(Command::FinishTask { tail: Vec::new() }).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskFinished { .. })),
        "TaskFinished",
    )
    .await;

    let st = shared.stats_snapshot();
    assert_eq!(st.frames_buffered, 3, "入队帧数");
    assert_eq!(st.frames_sent, 3, "上行帧数");
    assert_eq!(st.queue_dropped, 0, "无丢弃");
    assert_eq!(st.queue_rejected, 0, "无拒绝");
    assert_eq!(st.queue_depth, 0, "任务结束后队列清空");
    assert_eq!(st.last_task_audio_ms, 1000, "usage.duration=1.0s → 1000 ms");

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

// ---- 保活 Ping 在活跃流量下的行为（§4.5.4） ----


/// 每 8 ms 一帧、持续 200 ms 的连续输入（模拟说话时的上行泵与命令流量），
/// Ping 仍必须按 30 ms 间隔发出：计时器用绝对时刻，不被其它 select 分支重置。
#[tokio::test]
async fn keepalive_ping_fires_under_continuous_traffic() {
    let cfg = AsrConfig {
        ping_interval_ms: 30,
        auto_reconnect: false,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let ping_count = Arc::new(AtomicUsize::new(0));
    let shared = spawn(test_handler(events.clone()), 8, Some(ping_echo_factory(ping_count.clone())));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    for _ in 0..25 {
        tokio::time::sleep(Duration::from_millis(8)).await;
        shared.cmd_tx.try_send(Command::FeedPcm(vec![0u8; 320])).unwrap();
    }

    let pings = ping_count.load(Ordering::SeqCst);
    assert!(pings >= 3, "连续流量下 Ping 应照常发出，实际 {pings} 次");
    assert!(
        !events
            .lock()
            .unwrap()
            .iter()
            .any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "有 Pong 应答期间不应判定失步"
    );

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}


/// `ping_interval_ms = 0` 禁用保活：同样的连续流量下 0 次 Ping，且不产生失步判定。
#[tokio::test]
async fn keepalive_disabled_emits_no_ping() {
    let cfg = AsrConfig {
        ping_interval_ms: 0,
        auto_reconnect: false,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let ping_count = Arc::new(AtomicUsize::new(0));
    let shared = spawn(test_handler(events.clone()), 8, Some(ping_echo_factory(ping_count.clone())));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    for _ in 0..25 {
        tokio::time::sleep(Duration::from_millis(8)).await;
        shared.cmd_tx.try_send(Command::FeedPcm(vec![0u8; 320])).unwrap();
    }

    assert_eq!(ping_count.load(Ordering::SeqCst), 0, "禁用时不应发出 Ping");
    assert!(
        !events
            .lock()
            .unwrap()
            .iter()
            .any(|e| matches!(e, AsrEvent::ConnectionLost)),
        "禁用保活不应触发失步判定"
    );

    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}

// ---- 3.0.3：ABI 结构与配置键 ----

/// 4.1：Pong 到达时把 Ping→Pong 时差落到共享统计，`stats.rtt_ms` 不再恒 0。
#[tokio::test]
async fn pong_echo_populates_rtt_ms() {
    let cfg = AsrConfig {
        ping_interval_ms: 100,
        pong_timeout_ms: 100,
        auto_reconnect: false,
        ..Default::default()
    };
    let events = Arc::new(Mutex::new(Vec::new()));
    let ping_count = Arc::new(AtomicUsize::new(0));
    let shared = spawn(test_handler(events.clone()), 8, Some(ping_echo_factory(ping_count.clone())));
    shared.store_config(cfg);

    shared.cmd_tx.try_send(Command::StartTask).unwrap();
    poll_until(
        || events.lock().unwrap().iter().any(|e| matches!(e, AsrEvent::TaskStarted)),
        "TaskStarted",
    )
    .await;

    poll_until(|| ping_count.load(Ordering::SeqCst) >= 1, "Ping").await;
    tokio::time::sleep(Duration::from_millis(300)).await;

    let rtt = shared.stats_snapshot().rtt_ms;
    assert!(rtt > 0, "Pong 已回，rtt_ms 应有样本，实际 {rtt}");
    assert!(rtt < 1_000, "本机 mock 的 RTT 不应到秒级，实际 {rtt} ms");
    let _ = shared.cmd_tx.try_send(Command::Shutdown);
}
