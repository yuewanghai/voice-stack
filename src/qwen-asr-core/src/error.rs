//! 内部强类型错误与 C 错误码映射（§7.3、§10.1）。

/// C 错误码常量，与 `include/qwen_asr.h` 保持一致。
pub(crate) const C_OK: i32 = 0;
pub(crate) const C_INVALID_HANDLE: i32 = 1001;
pub(crate) const C_INVALID_CONFIG: i32 = 1002;
pub(crate) const C_INVALID_STATE: i32 = 1003;
pub(crate) const C_QUEUE_FULL: i32 = 1004;
pub(crate) const C_CHANNEL_CLOSED: i32 = 1005;
pub(crate) const C_AUTH_FAILED: i32 = 1006;
pub(crate) const C_NETWORK: i32 = 1007;
pub(crate) const C_TASK_FAILED: i32 = 1008;
pub(crate) const C_TIMEOUT: i32 = 1009;
pub(crate) const C_INTERNAL: i32 = 1010;
/// 核心库内部错误类型；映射到 C ABI 错误码，不穿透 FFI 边界。
#[derive(Debug, thiserror::Error)]
#[allow(dead_code)]
pub(crate) enum CoreError {
    #[error("invalid handle")]
    InvalidHandle,

    #[error("invalid config: {0}")]
    InvalidConfig(String),

    #[error("invalid state: {0}")]
    InvalidState(String),

    /// 单帧数据超限等“输入本身不合法”的错误：确定性、不可恢复，不重连（§21.8）。
    #[error("invalid parameter: {0}")]
    InvalidParameter(String),

    #[error("queue full")]
    QueueFull,

    #[error("channel closed")]
    ChannelClosed,

    #[error("auth failed: {0}")]
    AuthFailed(String),

    #[error("network: {0}")]
    Network(String),

    #[error("task failed: {code} {message}")]
    TaskFailed { code: String, message: String },

    /// 协议级致命错误（§21.8）：对端以 1008/1009/1011/4xxx 关闭，或同一 close 指纹
    /// 连续出现两次。重连、续跑都不会改变结果，必须直接落到任务失败终态。
    #[error("fatal: {code} {message}")]
    Fatal { code: String, message: String },

    #[error("timeout: {0}")]
    Timeout(String),

    #[error("internal: {0}")]
    Internal(String),
}

impl CoreError {
    /// 映射到对外 C 错误码。
    pub(crate) fn c_code(&self) -> i32 {
        match self {
            CoreError::InvalidHandle => C_INVALID_HANDLE,
            CoreError::InvalidConfig(_) => C_INVALID_CONFIG,
            CoreError::InvalidState(_) => C_INVALID_STATE,
            // 输入参数非法归入配置类错误码，不新增 ABI 码位（§21.8）。
            CoreError::InvalidParameter(_) => C_INVALID_CONFIG,
            CoreError::QueueFull => C_QUEUE_FULL,
            CoreError::ChannelClosed => C_CHANNEL_CLOSED,
            CoreError::AuthFailed(_) => C_AUTH_FAILED,
            CoreError::Network(_) => C_NETWORK,
            CoreError::TaskFailed { .. } => C_TASK_FAILED,
            // 协议级致命错误对外仍是“任务失败”，不新增码位（§21.8）。
            CoreError::Fatal { .. } => C_TASK_FAILED,
            CoreError::Timeout(_) => C_TIMEOUT,
            CoreError::Internal(_) => C_INTERNAL,
        }
    }

    /// 供 `last_error` 输出的可读文案；不包含 api_key 等敏感信息。
    pub(crate) fn message(&self) -> String {
        self.to_string()
    }
}

impl From<CoreError> for i32 {
    fn from(e: CoreError) -> Self {
        e.c_code()
    }
}
