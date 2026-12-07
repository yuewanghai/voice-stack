//! 全局单例 Tokio Runtime（§5.1）。
//!
//! 进程内只初始化一个 multi-thread Runtime；每个会话在其上 spawn 独立任务，
//! 不在每次创建会话时新建 / 销毁 Runtime。`free` 只停止对应会话任务，不关闭全局 Runtime。

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex, OnceLock};
use std::time::Duration;
use tokio::runtime::{Builder, Runtime};

static RUNTIME: OnceLock<Runtime> = OnceLock::new();

fn runtime() -> &'static Runtime {
    RUNTIME.get_or_init(|| {
        Builder::new_multi_thread()
            .enable_all()
            .thread_name("qwen-asr-rt")
            .build()
            .expect("failed to build global Tokio runtime")
    })
}

/// 会话任务结束信号：由异步任务在退出前置位，C 线程用 std 原语阻塞等待，
/// 避免在非 Runtime 线程调用 `block_on` 或跨线程 drop `JoinHandle`。
#[derive(Clone)]
pub(crate) struct DoneSignal {
    inner: Arc<DoneInner>,
}

struct DoneInner {
    finished: AtomicBool,
    mutex: Mutex<bool>,
    cond: Condvar,
}

impl DoneSignal {
    pub(crate) fn new() -> (Self, DoneSignal) {
        let inner = Arc::new(DoneInner {
            finished: AtomicBool::new(false),
            mutex: Mutex::new(false),
            cond: Condvar::new(),
        });
        (Self { inner: inner.clone() }, Self { inner })
    }

    /// 任务退出时调用，置位并唤醒等待方。
    pub(crate) fn mark_done(&self) {
        self.inner.finished.store(true, Ordering::SeqCst);
        *self.inner.mutex.lock().unwrap() = true;
        self.inner.cond.notify_all();
    }

    /// 阻塞等待任务结束；超时返回 false，由调用方按兜底处理。
    pub(crate) fn wait_timeout(&self, dur: Duration) -> bool {
        if self.inner.finished.load(Ordering::SeqCst) {
            return true;
        }
        let guard = self.inner.mutex.lock().unwrap();
        let (_guard, result) = self
            .inner
            .cond
            .wait_timeout_while(guard, dur, |done| !*done)
            .unwrap();
        !result.timed_out()
    }
}

/// 在全局 Runtime 上派发会话任务；不返回 `JoinHandle`（其归属 Runtime，不跨 FFI 线程 drop）。
pub(crate) fn spawn_session(fut: impl std::future::Future<Output = ()> + Send + 'static) {
    runtime().spawn(fut);
}
