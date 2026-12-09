//! 单元 / 并发 / 集成测试（§11.4）。
//!
//! 3.0.6 拆分：本文件只留 `crate::` 导入与共享设施（Mock 传输层、探针、录制器）；
//! 用例按主题分到 `pure` / `e2e` / `transport` / `keepalive` / `task` 五个子模块，
//! 子模块统一 `use super::*;`，因此共享设施不需要额外提升可见性。
//!
//! 纯函数覆盖：队列背压、状态回填、配置校验、上下文裁剪、协议解析、错误码映射；
//! 集成覆盖：内存 Mock 传输层跑通 `start → feed → finish` 全链路，验证音频确实上行、
//! 事件按序到达、终态回到 Idle。



//! 纯函数覆盖：队列背压、状态回填、配置校验、上下文裁剪、协议解析、错误码映射；
//! 集成覆盖：内存 Mock 传输层跑通 `start → feed → finish` 全链路，验证音频确实上行、
//! 事件按序到达、终态回到 Idle。

#![allow(unused_imports)]  // 共享导入供子模块 `use super::*;` 取用，本文件内不直接用

use crate::channel::{AudioQueue, Command, EnqueueOutcome};
use crate::config::{normalize_context, AsrConfig, BackpressurePolicy};
use crate::error::{CoreError, C_AUTH_FAILED, C_INVALID_STATE, C_QUEUE_FULL, C_TIMEOUT};
use crate::event::AsrEvent;
use crate::protocol::parse_server_message;
use crate::session::{spawn, EventHandler, LogLevel, SessionShared};
use crate::state::{backfill_task, ConnState, TaskState};
use crate::transport::{BoxTransportFuture, Incoming, Transport, TransportFactory};
use async_trait::async_trait;
use futures_util::{SinkExt, StreamExt};
use serde_json::json;
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::io::AsyncWriteExt;
use tokio::net::TcpListener;
use tokio::time::Instant;
use tokio_tungstenite::accept_async;
use tokio_tungstenite::tungstenite::Message;




fn base_json() -> String {
    r#"{"api_key":"test-key","endpoint":"wss://example.com/ws","vad_model":"near_meeting_16k","max_sentence_silence":800,"language_hints":["zh"],"queue_capacity":64}"#.to_string()
}

const MIN_JSON: &str = r#"{"api_key":"k","endpoint":"wss://example.com/ws"}"#;

struct TestHandler {
    events: Arc<Mutex<Vec<AsrEvent>>>,
    probe: Mutex<Option<Arc<SessionShared>>>,
}

impl EventHandler for TestHandler {
    fn on_event(&self, evt: &AsrEvent) {
        // 回调内读取快照：验证回调持锁期间查询状态不死锁（§5.4）。
        if let Some(p) = self.probe.lock().unwrap().as_ref() {
            let _ = p.snapshot();
        }
        self.events.lock().unwrap().push(evt.clone());
    }
    fn on_log(&self, _level: LogLevel, _msg: &str) {}
    fn as_any(&self) -> &dyn std::any::Any {
        self
    }
}

/// 内存 Mock：记录上行文本 / 二进制帧，按脚本回发服务端事件。
struct MockTransport {
    outbound_text: Arc<Mutex<Vec<String>>>,
    outbound_binary: Arc<Mutex<Vec<Vec<u8>>>>,
    scripted: Arc<Mutex<VecDeque<String>>>,
    task_id: Arc<Mutex<Option<String>>>,
    auto_start: bool,
}

#[async_trait]
impl Transport for MockTransport {
    async fn send_text(&mut self, text: String) -> Result<(), CoreError> {
        let v: serde_json::Value = serde_json::from_str(&text).unwrap_or(serde_json::Value::Null);
        let action = v.get("header").and_then(|h| h.get("action")).and_then(|a| a.as_str());
        let id = v
            .get("header")
            .and_then(|h| h.get("task_id"))
            .and_then(|t| t.as_str())
            .map(|s| s.to_string());
        match action {
            Some("run-task") => {
                let t = id.unwrap_or_default();
                *self.task_id.lock().unwrap() = Some(t.clone());
                if self.auto_start {
                    let body = json!({"header": {"event": "task-started", "task_id": t}});
                    self.scripted.lock().unwrap().push_back(body.to_string());
                }
            }
            Some("finish-task") => {
                let t = id.unwrap_or_default();
                let sentence = json!({
                    "sentence_id": 1, "text": "你好世界",
                    "sentence_begin": true, "sentence_end": true
                });
                let output = json!({"sentence": sentence});
                let result = json!({
                    "header": {"event": "result-generated", "task_id": t},
                    "payload": {"output": output}
                });
                let finished = json!({
                    "header": {"event": "task-finished", "task_id": t},
                    "payload": {"usage": {"duration": 1.0}}
                });
                let mut q = self.scripted.lock().unwrap();
                q.push_back(result.to_string());
                q.push_back(finished.to_string());
            }
            _ => {}
        }
        self.outbound_text.lock().unwrap().push(text);
        Ok(())
    }

    async fn send_binary(&mut self, data: Vec<u8>) -> Result<(), CoreError> {
        self.outbound_binary.lock().unwrap().push(data);
        Ok(())
    }

    async fn next(&mut self) -> Result<Incoming, CoreError> {
        let next = self.scripted.lock().unwrap().pop_front();
        match next {
            Some(text) => Ok(Incoming::Text(text)),
            None => std::future::pending().await,
        }
    }

    async fn send_ping(&mut self) -> Result<(), CoreError> {
        Ok(())
    }

    async fn close(&mut self) {}
}

fn mock_factory(
    outbound_text: Arc<Mutex<Vec<String>>>,
    outbound_binary: Arc<Mutex<Vec<Vec<u8>>>>,
    scripted: Arc<Mutex<VecDeque<String>>>,
    auto_start: bool,
) -> TransportFactory {
    Arc::new(move |_cfg: &AsrConfig| {
        let mock = MockTransport {
            outbound_text: outbound_text.clone(),
            outbound_binary: outbound_binary.clone(),
            scripted: scripted.clone(),
            task_id: Arc::new(Mutex::new(None)),
            auto_start,
        };
        Box::pin(async move { Ok(Box::new(mock) as Box<dyn Transport>) })
    })
}

async fn poll_until<F: Fn() -> bool>(cond: F, label: &str) {
    // 20 s：整套用例默认并行跑，满载时 1 s 退避 + run-task 往返会在 10 s 边界附近抖动
    // （bundle 构建期间出现过 `续跑重发 run-task` 偶发超时，单跑与空载整包均通过）。
    let start = Instant::now();
    while !cond() {
        if start.elapsed() > Duration::from_secs(20) {
            panic!("等待 {label} 超时");
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
}

fn test_handler(events: Arc<Mutex<Vec<AsrEvent>>>) -> Arc<TestHandler> {
    Arc::new(TestHandler {
        events,
        probe: Mutex::new(None),
    })
}

/// 探针 Mock：可一次性注入 close 帧、记录 Ping 次数；`auto_start` 下捕获 `run-task`
/// 的真实 `task_id` 后回推 `task-started`；其余入站永久挂起。
struct ProbeMock {
    ping_count: Arc<AtomicUsize>,
    close: Arc<Mutex<Option<(u16, String)>>>,
    task_id: Arc<Mutex<Option<String>>>,
    auto_start: bool,
    started_sent: AtomicBool,
    /// 模拟“上行发送即失败”（对端已 RST、服务端 close）：用于验证 write 错误路径
    /// 不依赖 Ping/Pong 窗口，立即走 on_lost（§20.3）。
    fail_binary: bool,
}

#[async_trait]
impl Transport for ProbeMock {
    async fn send_text(&mut self, text: String) -> Result<(), CoreError> {
        let v: serde_json::Value = serde_json::from_str(&text).unwrap_or(serde_json::Value::Null);
        if let Some(id) = v
            .get("header")
            .and_then(|h| h.get("task_id"))
            .and_then(|t| t.as_str())
        {
            *self.task_id.lock().unwrap() = Some(id.to_string());
        }
        Ok(())
    }
    async fn send_binary(&mut self, _data: Vec<u8>) -> Result<(), CoreError> {
        if self.fail_binary {
            return Err(CoreError::Network(
                "Broken pipe (os error 32)：模拟上行发送即失败".to_string(),
            ));
        }
        Ok(())
    }
    async fn next(&mut self) -> Result<Incoming, CoreError> {
        if let Some(close) = self.close.lock().unwrap().take() {
            return Ok(Incoming::Closed(Some(close)));
        }
        if self.auto_start
            && !self.started_sent.load(Ordering::Relaxed)
            && self.task_id.lock().unwrap().is_some()
        {
            self.started_sent.store(true, Ordering::Relaxed);
            let id = self.task_id.lock().unwrap().clone().unwrap();
            let body = json!({"header": {"event": "task-started", "task_id": id}});
            return Ok(Incoming::Text(body.to_string()));
        }
        std::future::pending().await
    }
    async fn send_ping(&mut self) -> Result<(), CoreError> {
        self.ping_count.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }
    async fn close(&mut self) {}
}

fn probe_factory(
    ping_count: Arc<AtomicUsize>,
    close: Arc<Mutex<Option<(u16, String)>>>,
    auto_start: bool,
) -> TransportFactory {
    probe_factory_ex(ping_count, close, auto_start, false)
}

fn probe_factory_ex(
    ping_count: Arc<AtomicUsize>,
    close: Arc<Mutex<Option<(u16, String)>>>,
    auto_start: bool,
    fail_binary: bool,
) -> TransportFactory {
    Arc::new(move |_cfg: &AsrConfig| {
        let mock = ProbeMock {
            ping_count: ping_count.clone(),
            close: close.clone(),
            task_id: Arc::new(Mutex::new(None)),
            auto_start,
            started_sent: AtomicBool::new(false),
            fail_binary,
        };
        Box::pin(async move { Ok(Box::new(mock) as Box<dyn Transport>) })
    })
}

/// 一个只接受 TCP、不完成 WS 升级的对端：制造可观测的“握手中”窗口。
fn stalled_ws_peer() -> String {
    use std::io::Read;
    use std::net::TcpListener;
    use std::time::Duration;
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let addr = listener.local_addr().unwrap();
    std::thread::spawn(move || {
        if let Ok((mut s, _)) = listener.accept() {
            let mut buf = [0u8; 1024];
            let _ = s.read(&mut buf);
            std::thread::sleep(Duration::from_secs(3));
        }
    });
    format!("ws://{addr}")
}

#[cfg(not(feature = "abi-v4"))]
fn abi_configure(s: *mut crate::abi::QwenAsrSession, endpoint: &str) -> i32 {
    let cfg = format!(
        "{{\"api_key\":\"test-key\",\"endpoint\":\"{endpoint}\",\"task_started_timeout_ms\":2500}}"
    );
    let c = std::ffi::CString::new(cfg).unwrap();
    crate::abi::qwen_asr_session_configure(s, c.as_ptr() as *const std::ffi::c_char)
}

/// 会回 Pong 的传输层：Ping 计数 + 一条 Pong 应答入站队列，用于验证"有流量也照样发 Ping"。
struct PingEchoMock {
    ping_count: Arc<AtomicUsize>,
    pong_backlog: u32,
    task_id: Option<String>,
    started_sent: bool,
}

#[async_trait]
impl Transport for PingEchoMock {
    async fn send_text(&mut self, text: String) -> Result<(), CoreError> {
        let v: serde_json::Value = serde_json::from_str(&text).unwrap_or(serde_json::Value::Null);
        if let Some(id) = v
            .get("header")
            .and_then(|h| h.get("task_id"))
            .and_then(|t| t.as_str())
        {
            self.task_id = Some(id.to_string());
        }
        Ok(())
    }
    async fn send_binary(&mut self, _data: Vec<u8>) -> Result<(), CoreError> {
        Ok(())
    }
    async fn next(&mut self) -> Result<Incoming, CoreError> {
        if self.pong_backlog > 0 {
            self.pong_backlog -= 1;
            return Ok(Incoming::Pong);
        }
        if !self.started_sent {
            if let Some(id) = self.task_id.clone() {
                self.started_sent = true;
                let body = json!({"header": {"event": "task-started", "task_id": id}});
                return Ok(Incoming::Text(body.to_string()));
            }
        }
        std::future::pending().await
    }
    async fn send_ping(&mut self) -> Result<(), CoreError> {
        self.ping_count.fetch_add(1, Ordering::SeqCst);
        self.pong_backlog += 1;
        Ok(())
    }
    async fn close(&mut self) {}
}

fn ping_echo_factory(ping_count: Arc<AtomicUsize>) -> TransportFactory {
    Arc::new(move |_cfg: &AsrConfig| {
        let mock = PingEchoMock {
            ping_count: ping_count.clone(),
            pong_backlog: 0,
            task_id: None,
            started_sent: false,
        };
        Box::pin(async move { Ok(Box::new(mock) as Box<dyn Transport>) })
    })
}

/// 可记录的探针：按连接序号可选地让 `send_binary` 失败，并记录上行文本与音频帧。
#[derive(Default)]
struct RecState {
    texts: Vec<String>,
    frames: Vec<Vec<u8>>,
    /// 每帧上行时刻，用于校验排空节拍。
    frame_times: Vec<std::time::Instant>,
    run_task_ids: Vec<String>,
    conn_count: usize,
    /// 1 基连接序号：命中的连接上所有 `send_binary` 直接失败。
    fail_conns: Vec<usize>,
    /// 每个二进制帧发出前的固定延迟，用于验证事件与 flush 的先后。
    binary_delay_ms: u64,
}

struct RecMock {
    state: Arc<Mutex<RecState>>,
    idx: usize,
    /// 收到 `run-task` 后延迟多久回 `task-started`（毫秒），用于制造启动缓冲积压。
    start_delay_ms: u64,
    started_deadline: Mutex<Option<Instant>>,
    my_task_id: Arc<Mutex<Option<String>>>,
    started_sent: AtomicBool,
    auto_start: bool,
}

#[async_trait]
impl Transport for RecMock {
    async fn send_text(&mut self, text: String) -> Result<(), CoreError> {
        let v: serde_json::Value = serde_json::from_str(&text).unwrap_or(serde_json::Value::Null);
        let event = v
            .get("header")
            .and_then(|h| h.get("action"))
            .and_then(|e| e.as_str())
            .unwrap_or("")
            .to_string();
        if let Some(id) = v
            .get("header")
            .and_then(|h| h.get("task_id"))
            .and_then(|t| t.as_str())
        {
            if event == "run-task" {
                *self.my_task_id.lock().unwrap() = Some(id.to_string());
                self.state.lock().unwrap().run_task_ids.push(id.to_string());
            }
        }
        self.state.lock().unwrap().texts.push(event);
        Ok(())
    }
    async fn send_binary(&mut self, data: Vec<u8>) -> Result<(), CoreError> {
        if self.state.lock().unwrap().fail_conns.contains(&self.idx) {
            return Err(CoreError::Network("模拟上行尝试即失败".to_string()));
        }
        let delay = self.state.lock().unwrap().binary_delay_ms;
        if delay > 0 {
            tokio::time::sleep(Duration::from_millis(delay)).await;
        }
        let mut st = self.state.lock().unwrap();
        st.frames.push(data);
        st.frame_times.push(std::time::Instant::now());
        Ok(())
    }
    async fn next(&mut self) -> Result<Incoming, CoreError> {
        if self.auto_start
            && !self.started_sent.load(Ordering::Relaxed)
            && self.my_task_id.lock().unwrap().is_some()
        {
            let id = self.my_task_id.lock().unwrap().clone().unwrap();
            if self.start_delay_ms > 0 {
                // 截止时刻存在 mock 内部：即使 select! 取消本 future，延迟也不会被重置。
                let deadline = *self
                    .started_deadline
                    .lock()
                    .unwrap()
                    .get_or_insert_with(|| Instant::now() + Duration::from_millis(self.start_delay_ms));
                while Instant::now() < deadline {
                    tokio::time::sleep(Duration::from_millis(5)).await;
                }
            }
            self.started_sent.store(true, Ordering::Relaxed);
            let body = json!({"header": {"event": "task-started", "task_id": id}});
            return Ok(Incoming::Text(body.to_string()));
        }
        std::future::pending().await
    }
    async fn send_ping(&mut self) -> Result<(), CoreError> {
        Ok(())
    }
    async fn close(&mut self) {}
}

fn rec_factory(state: Arc<Mutex<RecState>>, auto_start: bool) -> TransportFactory {
    rec_factory_delay(state, auto_start, 0)
}

fn rec_factory_delay(
    state: Arc<Mutex<RecState>>,
    auto_start: bool,
    start_delay_ms: u64,
) -> TransportFactory {
    Arc::new(move |_cfg: &AsrConfig| {
        let idx = {
            let mut st = state.lock().unwrap();
            st.conn_count += 1;
            st.conn_count
        };
        let mock = RecMock {
            state: state.clone(),
            idx,
            start_delay_ms,
            started_deadline: Mutex::new(None),
            my_task_id: Arc::new(Mutex::new(None)),
            started_sent: AtomicBool::new(false),
            auto_start,
        };
        Box::pin(async move { Ok(Box::new(mock) as Box<dyn Transport>) })
    })
}

mod e2e;
mod keepalive;
mod pure;
mod task;
mod transport;
