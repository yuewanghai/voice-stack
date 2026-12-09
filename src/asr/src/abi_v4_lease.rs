use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};

/// 租约两阶段的共享时钟。看门狗线程与 ABI 调用路径都只动这里的原子量，
/// 不通过 `Inner` 互相等待。
pub(super) struct LeaseWatch {
    pub(super) stop: AtomicBool,
    pub(super) active: AtomicBool,
    pub(super) hard: AtomicBool,
    pub(super) suspect: AtomicBool,
    pub(super) closed: AtomicBool,
    pub(super) last_ms: AtomicU64,
    pub(super) soft_ms: AtomicU64,
    pub(super) hard_ms: AtomicU64,
    pub(super) close_at_ms: AtomicU64,
    pub(super) late_count: AtomicU64,
    pub(super) hard_count: AtomicU64,
}

/// 软到期后的观察窗：真崩溃最多多传这么长，UI 短暂卡顿则有机会恢复。
pub(super) const LEASE_HARD_GRACE_MS: u64 = 1_500;
/// 硬到期后的收尾宽限，复用正常 `task-finished` 窗口。
pub(super) const LEASE_CLOSE_GRACE_MS: u64 = 1_500;

pub(super) fn epoch_ms() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

impl LeaseWatch {
    pub(super) fn new(soft_ms: u64) -> Self {
        Self {
            stop: AtomicBool::new(false),
            active: AtomicBool::new(false),
            hard: AtomicBool::new(false),
            suspect: AtomicBool::new(false),
            closed: AtomicBool::new(false),
            last_ms: AtomicU64::new(epoch_ms()),
            soft_ms: AtomicU64::new(soft_ms),
            hard_ms: AtomicU64::new(soft_ms + LEASE_HARD_GRACE_MS),
            close_at_ms: AtomicU64::new(0),
            late_count: AtomicU64::new(0),
            hard_count: AtomicU64::new(0),
        }
    }

    pub(super) fn on_start(&self) {
        self.last_ms.store(epoch_ms(), Ordering::Relaxed);
        self.active.store(true, Ordering::Release);
        self.hard.store(false, Ordering::Release);
        self.suspect.store(false, Ordering::Release);
        self.closed.store(false, Ordering::Release);
        self.close_at_ms.store(0, Ordering::Relaxed);
    }

    pub(super) fn on_lease(&self) {
        self.last_ms.store(epoch_ms(), Ordering::Relaxed);
        if self.suspect.load(Ordering::Acquire) && !self.hard.load(Ordering::Acquire) {
            self.suspect.store(false, Ordering::Release);
            self.late_count.fetch_add(1, Ordering::Relaxed);
        }
    }

    pub(super) fn on_stop(&self) {
        self.active.store(false, Ordering::Release);
        self.suspect.store(false, Ordering::Release);
    }

    /// 任务已经由正常路径收尾（服务端 task-finished / failed）：看门狗不要再补 Reset。
    pub(super) fn on_task_end(&self) {
        self.active.store(false, Ordering::Release);
        self.suspect.store(false, Ordering::Release);
        self.closed.store(true, Ordering::Release);
    }

    pub(super) fn set_soft(&self, soft_ms: u64) {
        self.soft_ms.store(soft_ms, Ordering::Relaxed);
        self.hard_ms.store(soft_ms + LEASE_HARD_GRACE_MS, Ordering::Relaxed);
    }
}

