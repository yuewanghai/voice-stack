//! 双维度状态机与合法组合回填口径（§4.1、§4.3）。

/// 连接状态。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum ConnState {
    Disconnected,
    Connecting,
    Connected,
    Failed,
}

/// 任务状态（仅在 Connected 下反映真实进度）。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum TaskState {
    Idle,
    Starting,
    Streaming,
    Finishing,
    Failed,
}

impl ConnState {
    /// 映射到 C 枚举 `QwenAsrConnState`。
    pub(crate) fn to_c(self) -> i32 {
        match self {
            ConnState::Disconnected => 0,
            ConnState::Connecting => 1,
            ConnState::Connected => 2,
            ConnState::Failed => 3,
        }
    }
}

impl TaskState {
    /// 映射到 C 枚举 `QwenAsrTaskState`。
    pub(crate) fn to_c(self) -> i32 {
        match self {
            TaskState::Idle => 0,
            TaskState::Starting => 1,
            TaskState::Streaming => 2,
            TaskState::Finishing => 3,
            TaskState::Failed => 4,
        }
    }
}

/// 双枚举组合回填（§4.1）：非 Connected 时任务态按连接态归一回填，
/// 避免宿主拿到逻辑上不成立的组合（如 Disconnected + Streaming）。
///
/// - Connected：返回真实任务态；
/// - Connecting / Disconnected：回填 Idle；
/// - Failed：回填 Failed（链路失效时任务一并失效，见 §4.5.1）。
pub(crate) fn backfill_task(conn: ConnState, task: TaskState) -> TaskState {
    match conn {
        ConnState::Connected => task,
        ConnState::Connecting | ConnState::Disconnected => TaskState::Idle,
        ConnState::Failed => TaskState::Failed,
    }
}
