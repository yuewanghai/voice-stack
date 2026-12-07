//! 传输层抽象（§11.4 Mock 先行）。
//!
//! 会话任务只依赖 `Transport` trait，不直接绑定 `tokio-tungstenite`；
//! 真实 WSS 实现见 `connection.rs`，测试用 Mock 实现注入伪造帧序列。

use crate::config::AsrConfig;
use crate::error::CoreError;
use async_trait::async_trait;
use std::pin::Pin;
use std::sync::Arc;

/// 建立传输层的异步工厂；生产实现为 WSS 握手，测试注入 Mock。
pub(crate) type BoxTransportFuture =
    Pin<Box<dyn std::future::Future<Output = Result<Box<dyn Transport>, CoreError>> + Send>>;
pub(crate) type TransportFactory =
    Arc<dyn Fn(&AsrConfig) -> BoxTransportFuture + Send + Sync>;

/// 收到的归一化入站消息。
#[derive(Debug)]
pub(crate) enum Incoming {
    Text(String),
    /// 下行二进制帧本期忽略，字段保留供后续媒体帧解析。
    #[allow(dead_code)]
    Binary(Vec<u8>),
    /// 对端主动关闭；`Some((code, reason))` 为服务端 close 帧携带的关闭码与原因，
    /// `None` 表示对端未携带 close 帧直接断流（§4.5.4、§10.1）。
    Closed(Option<(u16, String)>),
    /// 本端发出 Ping 后收到的应答 Pong；用于保活失步判定（§4.5.4）。
    Pong,
}

/// 可注入的传输层接口。生产实现为 WSS 链路，测试实现为内存 Mock。
#[async_trait]
pub(crate) trait Transport: Send + Sync {
    /// 发送文本指令帧（run / continue / finish-task）。
    async fn send_text(&mut self, text: String) -> Result<(), CoreError>;

    /// 发送二进制音频帧。
    async fn send_binary(&mut self, data: Vec<u8>) -> Result<(), CoreError>;

    /// 等待下一帧；Ping/Pong 由底层处理，Close 归一化为 `Closed`。
    async fn next(&mut self) -> Result<Incoming, CoreError>;

    /// 发送传输层 Ping（保活，§4.5.4）。
    async fn send_ping(&mut self) -> Result<(), CoreError>;

    /// 主动关闭链路。
    async fn close(&mut self);
}
