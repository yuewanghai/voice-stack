//! WSS 连接封装：rustls 握手、Bearer 鉴权、帧收发（§3.1、§4.5.4）。
//!
//! 实现 `Transport` trait；会话任务不直接引用本类型，便于测试注入 Mock。

use crate::error::CoreError;
use crate::transport::{Incoming, Transport};
use async_trait::async_trait;
use futures_util::{SinkExt, StreamExt};
use tokio::net::TcpStream;
use tokio_tungstenite::tungstenite::client::IntoClientRequest;
use tokio_tungstenite::tungstenite::http::{HeaderValue, Uri};
use tokio_tungstenite::tungstenite::Error as WsError;
use tokio_tungstenite::tungstenite::Message;
use tokio_tungstenite::{connect_async, MaybeTlsStream, WebSocketStream};

type WsStream = WebSocketStream<MaybeTlsStream<TcpStream>>;

pub(crate) struct WsConn {
    sink: futures_util::stream::SplitSink<WsStream, Message>,
    stream: futures_util::stream::SplitStream<WsStream>,
}

impl WsConn {
    /// 发起握手并完成 Bearer 鉴权。401 / 403 归一化为鉴权失败（§3.1、§10.1）。
    ///
    /// 必须由 `Uri::into_client_request()` 生成请求：tungstenite 仅在该实现里自动补全
    /// `Host / Connection / Upgrade / Sec-WebSocket-Version / Sec-WebSocket-Key`；直接构造
    /// `http::Request` 会缺这些头，握手帧在发出前即被 `generate_request` 拒绝。
    pub(crate) async fn connect(endpoint: &str, api_key: &str) -> Result<Self, CoreError> {
        let uri: Uri = endpoint
            .parse()
            .map_err(|e| CoreError::InvalidConfig(format!("端点地址非法: {e}")))?;
        let mut request = uri
            .into_client_request()
            .map_err(|e| CoreError::Network(format!("构造握手请求失败: {e}")))?;
        let auth = HeaderValue::from_str(&format!("Bearer {api_key}"))
            .map_err(|e| CoreError::InvalidConfig(format!("鉴权头非法: {e}")))?;
        request.headers_mut().insert("Authorization", auth);

        // 非 101 响应由 tungstenite 以 `Err(WsError::Http(response))` 返回，不会进入 `Ok` 分支。
        let (ws, _response) = match connect_async(request).await {
            Ok(ok) => ok,
            Err(WsError::Http(resp)) => {
                let status = resp.status().as_u16();
                if status == 401 || status == 403 {
                    return Err(CoreError::AuthFailed(format!("鉴权失败: HTTP {status}")));
                }
                return Err(CoreError::Network(format!("WSS 握手失败: HTTP {status}")));
            }
            Err(e) => return Err(CoreError::Network(format!("WSS 握手失败: {e}"))),
        };

        // 音频是 20–192 ms 的小二进制帧。Nagle 会把小包压到 ACK 后才发，
        // 在真实链路上可能白添几十毫秒；这里握手后立刻关掉。
        // 只影响本端 TCP，不改变 WebSocket 协议或服务端行为。
        match ws.get_ref() {
            MaybeTlsStream::Plain(tcp) => {
                if let Err(e) = tcp.set_nodelay(true) {
                    eprintln!("voice-asr: TCP_NODELAY 设置失败（plain）: {e}");
                }
            }
            MaybeTlsStream::Rustls(tls) => {
                if let Err(e) = tls.get_ref().0.set_nodelay(true) {
                    eprintln!("voice-asr: TCP_NODELAY 设置失败（tls）: {e}");
                }
            }
            _ => {}
        }

        let (sink, stream) = ws.split();
        Ok(Self { sink, stream })
    }
}

#[async_trait]
impl Transport for WsConn {
    async fn send_text(&mut self, text: String) -> Result<(), CoreError> {
        self.sink
            .send(Message::Text(text))
            .await
            .map_err(|e| CoreError::Network(format!("发送文本帧失败: {e}")))
    }

    async fn send_binary(&mut self, data: Vec<u8>) -> Result<(), CoreError> {
        self.sink
            .send(Message::Binary(data))
            .await
            .map_err(|e| CoreError::Network(format!("发送二进制帧失败: {e}")))
    }

    async fn next(&mut self) -> Result<Incoming, CoreError> {
        loop {
            match self
                .stream
                .next()
                .await
                .ok_or(CoreError::ChannelClosed)?
            {
                Ok(Message::Text(t)) => return Ok(Incoming::Text(t.to_string())),
                Ok(Message::Binary(b)) => return Ok(Incoming::Binary(b.to_vec())),
                Ok(Message::Close(frame)) => {
                    let reason = frame.map(|f| (u16::from(f.code), f.reason.into_owned()));
                    return Ok(Incoming::Closed(reason));
                }
                // 本端 Ping 的应答 Pong 上抛会话层做失步判定；服务端主动 Ping 无需应答。
                Ok(Message::Pong(_)) => return Ok(Incoming::Pong),
                Ok(Message::Ping(_)) => continue,
                Ok(Message::Frame(_)) => continue,
                Err(e) => return Err(CoreError::Network(format!("接收帧失败: {e}"))),
            }
        }
    }

    async fn send_ping(&mut self) -> Result<(), CoreError> {
        self.sink
            .send(Message::Ping(Vec::new()))
            .await
            .map_err(|e| CoreError::Network(format!("发送 Ping 失败: {e}")))
    }

    async fn close(&mut self) {
        let _ = self.sink.send(Message::Close(None)).await;
    }
}
