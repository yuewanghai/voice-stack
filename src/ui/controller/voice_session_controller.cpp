#include "voice_session_controller.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QPointer>
#include <QTimer>

#include <chrono>

namespace voice::ui {

namespace {

quint64 monotonicMs()
{
    return static_cast<quint64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// Finalizing 里“按下又松开”的最短有效按住时长。只用于挡掉 keyboard 去抖级别的
// 误触；物理时长由 addon 的 event_ms 提供，不能用 UI 处理事件的时刻计算。
constexpr int kPendingReleaseMinHoldMs = 20;
// release -> press 的续接门限；必须落在普通 tail 内，不能当成额外 sleep。
constexpr int kRapidResumeWindowMs = 60;
// rapid 新会话的最短有效按住时长；低于它的段没有可用信息，直接 cancel。
constexpr int kRapidMinHoldMs = 64;

// event_ms 来自 addon 的 CLOCK_MONOTONIC；UI 用 steady_clock，同为同一时钟。
// 只有明显不合理的值才回退，避免测试用的合成时间把 G 窗口整段跳过。
qint64 eventElapsedMs(quint64 eventMonoMs, qint64 fallback)
{
    if (eventMonoMs == 0) {
        return fallback;
    }
    const qint64 now = static_cast<qint64>(monotonicMs());
    const qint64 dt = now - static_cast<qint64>(eventMonoMs);
    if (dt < 0 || dt > 5000) {
        return fallback;
    }
    return dt;
}
} // namespace

VoiceSessionController::VoiceSessionController(VoiceBackend *backend,
                                               TextDelivery *delivery,
                                               QObject *parent)
    : QObject(parent)
    , m_backend(backend)
    , m_delivery(delivery)
{
    m_uiTimer.setInterval(100);
    m_leaseTimer.setInterval(1000);
    m_finalizeTimer.setSingleShot(true);
    m_finalizeTimer.setInterval(6000);
    m_resumeTimer.setSingleShot(true);
    m_resumeTimer.setInterval(kRapidResumeWindowMs);
    m_armingTimer.setSingleShot(true);
    m_armingTimer.setInterval(8000);
    // ASR cancel 会进 finishing：等 task-finished，或 1.5 s 宽限后 Reset 回 idle。
    // 2 s 覆盖 1.5 s + 一次 capture_end 尾部；比 300 ms 更不容易在旧任务未收尾时撞 1003。
    m_cancelTimer.setSingleShot(true);
    m_cancelTimer.setInterval(2000);

    connect(&m_uiTimer, &QTimer::timeout, this, &VoiceSessionController::onUiTick);
    connect(&m_leaseTimer, &QTimer::timeout, this, &VoiceSessionController::onLeaseTick);
    connect(&m_finalizeTimer, &QTimer::timeout, this, &VoiceSessionController::onFinalizeTimeout);
    connect(&m_resumeTimer, &QTimer::timeout, this, &VoiceSessionController::onResumeTimeout);
    connect(&m_armingTimer, &QTimer::timeout, this, &VoiceSessionController::onArmingTimeout);
    connect(&m_cancelTimer, &QTimer::timeout, this, &VoiceSessionController::onCancelTimeout);

    if (m_backend) {
        connect(m_backend, &VoiceBackend::snapshotObject,
                this, [this](const QJsonObject &root) { applySnapshot(root); });
        connect(m_backend, &VoiceBackend::snapshotJson,
                this, &VoiceSessionController::onSnapshotJson);
        connect(m_backend, &VoiceBackend::backendError,
                this, &VoiceSessionController::onBackendError);
        connect(m_backend, &VoiceBackend::deferredFinal,
                this, &VoiceSessionController::onDeferredFinal);
    }
}

VoiceSessionController::~VoiceSessionController()
{
    shutdown();
}

bool VoiceSessionController::initialize()
{
    if (!m_backend || !m_delivery) {
        setError(1010, QStringLiteral("UI 初始化失败"), QStringLiteral("backend/delivery 为空"),
                 ErrorAction::Dismiss);
        setState(SessionState::Disabled);
        return false;
    }

    QString error;
    if (!m_backend->initialize(&error)) {
        setError(1010, QStringLiteral("UI 初始化失败"), error, ErrorAction::Dismiss);
        setState(SessionState::Disabled);
        return false;
    }

    clearError();
    setState(SessionState::Idle);
    return true;
}

void VoiceSessionController::shutdown()
{
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_resumeTimer.stop();
    m_armingTimer.stop();
    m_cancelTimer.stop();
    resetTimingState();
    m_sessionActive = false;
    m_rapidPendingStart = false;
    m_restartPending = false;
    m_keyDown = false;
    clearDeferred();
    if (m_backend) {
        m_backend->shutdown();
    }
    setState(SessionState::Disabled);
}

void VoiceSessionController::setTargetTicket(const TargetTicket &ticket)
{
    m_target = ticket;
    emit targetChanged();
}

void VoiceSessionController::setMockTarget(const QString &appId, bool sensitive, int ttlMs)
{
    TargetTicket ticket;
    ticket.ticketId = QStringLiteral("mock-ticket-%1").arg(QDateTime::currentMSecsSinceEpoch());
    ticket.appId = appId;
    ticket.focusEpoch = 1;
    ticket.sensitive = sensitive;
    ticket.createdAt = QDateTime::currentDateTimeUtc();
    if (ttlMs > 0) {
        ticket.expiresAt = ticket.createdAt.addMSecs(ttlMs);
    }
    setTargetTicket(ticket);
}

void VoiceSessionController::onHotkeyPressed()
{
    onHotkeyPressedAt(0);
}

void VoiceSessionController::onHotkeyPressedAt(quint64 eventMonoMs)
{
    if (eventMonoMs == 0) {
        eventMonoMs = monotonicMs();
    }
    m_keyDown = true;
    m_currentPressMonoMs = static_cast<qint64>(eventMonoMs);
    qInfo().noquote() << "voice-ui: evt press" << QDateTime::currentMSecsSinceEpoch()
                      << "event_mono" << eventMonoMs;
    // release 后的 G 观察窗内：这次按下属于同一段，取消 pending end。
    if (m_tailGraceActive) {
        const qint64 dt = static_cast<qint64>(eventMonoMs) - m_releaseEventMonoMs;
        if (dt < m_resumeWindowMs) {
            m_resumeTimer.stop();
            m_tailGraceActive = false;
            m_uiTimer.start();
            m_leaseTimer.start();
            setState(SessionState::Recording);
            qInfo().noquote() << "voice-ui: evt tail_resume" << dt
                              << "event_mono" << eventMonoMs;
            return;
        }
        // UI 被阻塞导致 G 定时器还没跑：直接进入切分，不能再等。
        m_resumeTimer.stop();
        m_tailGraceActive = false;
        beginSplit(static_cast<qint64>(eventMonoMs));
        return;
    }
    // end 已发出但 tail 还没结束：旧段在 press 点有界收尾，新段 rapid 接管。
    if (m_state == SessionState::Finalizing && m_endStarted && !m_splitPending) {
        const qint64 dt = static_cast<qint64>(eventMonoMs) - m_releaseEventMonoMs;
        if (dt >= 0 && dt < m_backend->tailMs()) {
            beginSplit(static_cast<qint64>(eventMonoMs));
            return;
        }
    }
    // 正在等旧任务 cancel 收尾：记住这次按键，idle 后直接开新会话。
    if (m_state == SessionState::Cancelling) {
        if (!m_restartPending) {
            m_restartPressedMonoMs = static_cast<qint64>(eventMonoMs);
        }
        m_restartPending = true;
        m_restartReleased = false;
        return;
    }
    // 松键后旧任务还在 final/交付：第二次按下不能丢。先排队，等旧会话真正
    // 回到 Idle（包括 commit 完成）后再开下一段。若排队期间用户已松手，
    // onHotkeyReleased 会把 m_keyDown 置 false，settle 时不会凭空开麦。
    if (m_state == SessionState::Finalizing) {
        // 双句柄热备：旧任务还在 final，直接切到已预连接的备用句柄。
        // 旧 final 不再阻塞新会话，稍后由 deferredFinal 用旧 target 单独交付。
        if (m_backend && m_backend->canStartOverlap()
            && !m_deferredDeliveryInFlight) {
            qInfo().noquote() << "voice-ui: evt overlap_start"
                              << QDateTime::currentMSecsSinceEpoch();
            m_restartPending = false;
            m_restartReleased = false;
            startSession(true);
            return;
        }
        if (!m_restartPending) {
            m_restartPressedMonoMs = static_cast<qint64>(eventMonoMs);
        }
        m_restartPending = true;
        m_restartReleased = false;
        // 单句柄回退：先开采集，把用户在旧任务收尾期间说的话留在 ring 里；
        // 旧 final/commit 完成后再 dispatch(start)，不丢第二段开头。
        if (m_prearmEnabled && m_backend) {
            qInfo().noquote() << "voice-ui: evt prearm_call"
                              << QDateTime::currentMSecsSinceEpoch();
            const int rc = m_backend->prearmSession();
            if (rc != 0) {
                qWarning("voice-ui: prearm failed rc=%d", rc);
            }
        }
        return;
    }
    // 1014/1012/1007 这类“可重试、且没有待交付文本”的错误，允许用户直接
    // 再按一次 F8 重新开始，不必去点 HUD。已有 final 文本的交付失败不在此列，
    // 否则一次误按会丢掉刚识别出来的句子。
    if (m_state == SessionState::Error
        && m_error.action == ErrorAction::Retry
        && m_finalText.trimmed().isEmpty()) {
        m_restartPressedMonoMs = static_cast<qint64>(eventMonoMs);
        m_restartPending = true;
        m_restartReleased = false;
        dismissError();
        // Mock 的 cancel 是同步的，dismissError 里可能已经完成了重启；
        // 真实后端异步时由 idle/超时回调完成。
        return;
    }
    if (m_state != SessionState::Idle || m_sessionActive) {
        return;
    }
    startSession();
}

void VoiceSessionController::startSession(bool overlap)
{
    const bool overlapAllowed = overlap && m_backend && m_backend->canStartOverlap()
        && m_state == SessionState::Finalizing;
    if (m_state != SessionState::Idle && !overlapAllowed) {
        return;
    }
    if (m_sessionActive && !overlapAllowed) {
        return;
    }
    int deferredSlot = -1;
    if (overlapAllowed) {
        // 旧 final 可能比新会话先到；按旧槽位保存 target，不能只存一份。
        deferredSlot = m_backend ? m_backend->activeSlot() : -1;
        if (deferredSlot >= 0) {
            m_deferredTargets.insert(deferredSlot, m_sessionTarget);
        }
        m_finalizeTimer.stop();
        qInfo().noquote() << "voice-ui: evt deferred_arm"
                          << QDateTime::currentMSecsSinceEpoch();
    }
    m_restartPending = false;
    m_restartReleased = false;
    m_sessionActive = true;
    const bool rapidStart = overlapAllowed || m_rapidPendingStart;
    m_rapidPendingStart = false;
    m_rapidSession = rapidStart;
    m_sessionPressMonoMs = m_currentPressMonoMs != 0
        ? m_currentPressMonoMs : m_restartPressedMonoMs;
    m_tailGraceActive = false;
    m_endStarted = false;
    m_splitPending = false;
    m_shortDiscard = false;
    m_sessionTarget = m_target;
    clearSessionText();
    clearError();
    m_finished = false;
    setState(SessionState::Arming);
    qInfo().noquote() << "voice-ui: evt start_session" << QDateTime::currentMSecsSinceEpoch();

    const int rc = rapidStart ? m_backend->beginSessionRapid() : m_backend->beginSession();
    if (rc != 0) {
        // begin 失败时后端可能仍留着上一任务（例如 1003）；必须 cancel 收口，
        // 否则 UI 已报错、ASR 还占着麦克风，下一次按 F8 也恢复不了。
        failSession(rc, errorUserText(rc), QStringLiteral("begin rc=%1").arg(rc),
                    actionForErrorCode(rc));
        return;
    }

    m_elapsedMs = 0;
    emit elapsedChanged();
    m_uiTimer.start();
    m_leaseTimer.start();
    m_armingTimer.start();
}

void VoiceSessionController::onHotkeyReleased()
{
    onHotkeyReleasedAt(0);
}

void VoiceSessionController::onHotkeyReleasedAt(quint64 eventMonoMs)
{
    if (eventMonoMs == 0) {
        eventMonoMs = monotonicMs();
    }
    m_keyDown = false;
    qInfo().noquote() << "voice-ui: evt release" << QDateTime::currentMSecsSinceEpoch()
                      << "event_mono" << eventMonoMs;
    // 第二段在 Finalizing 里按下又松开：如果按住足够长，保留预开采集，
    // 等旧 final 后补一段 start→stop；短按则当作误触，放弃预开采集。
    if (m_state == SessionState::Finalizing) {
        if (m_splitPending) {
            const qint64 held = static_cast<qint64>(eventMonoMs) - m_splitPressedMonoMs;
            m_splitReleased = held >= kRapidMinHoldMs;
            m_restartReleased = m_splitReleased;
            if (!m_splitReleased) {
                m_restartPending = false;
                m_rapidPendingStart = false;
                if (m_backend) {
                    m_backend->discardPrearm();
                }
            }
            qInfo().noquote() << "voice-ui: evt split_release" << held;
            return;
        }
        if (m_restartPending) {
            // 必须用 addon 上报的物理事件时间，而不是 UI 处理事件的时刻；
            // UI 被 capture_end 阻塞时，排队事件的处理时间差会被压成 0。
            const qint64 held = static_cast<qint64>(eventMonoMs) - m_restartPressedMonoMs;
            if (held >= kPendingReleaseMinHoldMs) {
                m_restartReleased = true;
                qInfo().noquote() << "voice-ui: evt pending_released" << held
                                  << "event_mono" << eventMonoMs;
            } else {
                qInfo().noquote() << "voice-ui: evt pending_too_short" << held
                                  << "event_mono" << eventMonoMs;
                clearRestartPending();
            }
        } else if (m_backend) {
            m_backend->discardPrearm();
        }
        return;
    }
    // 以“会话是否活跃”为准，而不是只看 UI 状态：真实后端启动时可能先推一帧
    // idle 快照，把 Arming 暂时压回 Idle；短按若按状态判断会被丢掉，留下
    // 一个直到租约到期才收尾的会话。
    if (!m_sessionActive || m_state == SessionState::Error) {
        return;
    }

    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_armingTimer.stop();
    setState(SessionState::Finalizing);

    // rapid 新会话的短按：不进入 tail，直接丢弃，不交付文本。
    if (m_rapidSession && !m_shortDiscard) {
        const qint64 held = static_cast<qint64>(eventMonoMs) - m_sessionPressMonoMs;
        if (held >= 0 && held < kRapidMinHoldMs) {
            qInfo().noquote() << "voice-ui: evt rapid_discard" << held
                              << "event_mono" << eventMonoMs;
            discardRapidSession();
            return;
        }
    }

    const int tail = m_backend ? m_backend->tailMs() : 256;
    m_releaseEventMonoMs = static_cast<qint64>(eventMonoMs);
    m_resumeWindowMs = qMin(kRapidResumeWindowMs, qMax(0, tail));
    const qint64 elapsed = eventElapsedMs(eventMonoMs, 0);
    if (m_resumeWindowMs > 0 && elapsed < m_resumeWindowMs) {
        m_tailGraceActive = true;
        // 定时器只等“物理 release 之后还剩的 G”，不能把 broker/UI 的传输延迟
        // 再加到 256 ms tail 上。
        const int waitMs = static_cast<int>(m_resumeWindowMs - elapsed);
        m_resumeTimer.start(waitMs);
        qInfo().noquote() << "voice-ui: evt tail_grace" << waitMs
                          << "elapsed" << elapsed
                          << "event_mono" << eventMonoMs;
        return;
    }

    // release 消息到得太晚，G 窗口已经过去：直接按剩余 tail 收尾。
    m_endStarted = true;
    const int remaining = tail - static_cast<int>(qMin<qint64>(elapsed, tail));
    const int rc = m_backend->endAndStopWithTail(remaining);
    if (rc != 0) {
        m_sessionActive = false;
        setError(rc, errorUserText(rc), QStringLiteral("endAndStop rc=%1").arg(rc), actionForErrorCode(rc));
        return;
    }
    m_finalizeTimer.start();
}

void VoiceSessionController::onCancel()
{
    if (m_state == SessionState::Disabled || m_state == SessionState::Idle
        || m_state == SessionState::Cancelling) {
        return;
    }
    // commit 已经发出，取消无法撤回目标框里已经写入的文字；交给交付回调定性，
    // 不能在这里假装“已取消”。
    if (m_deliveryInFlight) {
        return;
    }

    m_deliveryInFlight = false;
    clearDeferred();
    clearSessionText();
    clearError();
    invalidateTarget();
    clearRestartPending();
    m_deliveryOutcome = QStringLiteral("None");
    m_deliveryDetail = QStringLiteral("已取消");
    emit deliveryUpdated();
    emit deliveryEvent(m_deliveryOutcome, m_deliveryDetail);
    beginCancelTransition();
}

void VoiceSessionController::onFocusOut()
{
    cancelForFocusLoss();
}

void VoiceSessionController::onFocusOut(const QString &ticketId)
{
    if (ticketId.isEmpty()) {
        cancelForFocusLoss();
        return;
    }
    // 旧 target 的 focus_out 可能在新会话开始后才到；只取消仍属于该 ticket 的会话。
    const bool sessionMatch = m_sessionActive && m_sessionTarget.ticketId == ticketId;
    const bool targetMatch = m_target.ticketId == ticketId;
    if (!sessionMatch && !targetMatch) {
        // 旧会话的 deferred target 只清对应项，不能误杀当前新会话。
        QMutableHashIterator<int, TargetTicket> it(m_deferredTargets);
        while (it.hasNext()) {
            it.next();
            if (it.value().ticketId == ticketId) {
                it.remove();
            }
        }
        for (int i = m_deferredQueue.size() - 1; i >= 0; --i) {
            if (m_deferredQueue[i].target.ticketId == ticketId) {
                m_deferredQueue.removeAt(i);
            }
        }
        return;
    }
    cancelForFocusLoss();
}

void VoiceSessionController::onBrokerDisconnected()
{
    cancelForFocusLoss();
}

void VoiceSessionController::cancelForFocusLoss()
{
    if (m_state != SessionState::Arming
        && m_state != SessionState::Recording
        && m_state != SessionState::Finalizing) {
        return;
    }
    if (m_deliveryInFlight) {
        return;
    }

    clearDeferred();
    clearSessionText();
    clearError();
    invalidateTarget();
    clearRestartPending();
    m_deliveryOutcome = QStringLiteral("TargetUnavailable");
    m_deliveryDetail = QStringLiteral("目标窗口已切换，本次已取消");
    emit deliveryUpdated();
    emit deliveryEvent(m_deliveryOutcome, m_deliveryDetail);
    beginCancelTransition();
}

void VoiceSessionController::retryDelivery()
{
    if (m_deliveryInFlight) {
        return;
    }
    const QString text = m_finalText.trimmed();
    if (text.isEmpty()) {
        // 1014/1012/1007 等启动期错误没有待交付文本；按钮的“重试”只把 UI
        // 复位到 Idle，下一次 F8 重新建会话。真正的交付重试仍走下面的 text 分支。
        if (m_state == SessionState::Error) {
            dismissError();
        }
        return;
    }
    if (m_sessionTarget.sensitive) {
        setError(UI_ERR_TARGET_SENSITIVE, localErrorUserText(DeliveryOutcome::SensitiveBlocked),
                 QStringLiteral("ticket marked sensitive"), ErrorAction::Dismiss);
        return;
    }

    m_deliveryInFlight = true;
    QPointer<VoiceSessionController> self(this);
    m_delivery->deliver(text, m_sessionTarget, [self](const DeliveryResult &result) {
        if (self) {
            self->handleDelivery(result);
        }
    });
}

void VoiceSessionController::copyCurrentText()
{
    const QString text = m_finalText.trimmed();
    if (text.isEmpty()) {
        return;
    }

    QPointer<VoiceSessionController> self(this);
    m_delivery->copy(text, [self](const DeliveryResult &result) {
        if (self) {
            self->handleDelivery(result);
        }
    });
}

void VoiceSessionController::dismissError()
{
    if (m_state != SessionState::Error) {
        return;
    }
    // 失败/超时后 ASR 可能还停在上一任务里，直接 begin 会拿 1003。
    // 先进入 Cancelling，由 idle 快照或 2 s 兜底确认旧任务收尾。
    clearError();
    invalidateTarget();
    m_deliveryInFlight = false;
    beginCancelTransition();
}

void VoiceSessionController::resetTimingState()
{
    m_tailGraceActive = false;
    m_endStarted = false;
    m_splitPending = false;
    m_splitReleased = false;
    m_resumeTimer.stop();
}

void VoiceSessionController::beginCancelTransition()
{
    if (m_state == SessionState::Cancelling) {
        return;
    }
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_resumeTimer.stop();
    m_armingTimer.stop();
    resetTimingState();
    m_rapidSession = false;
    m_rapidPendingStart = false;
    m_shortDiscard = false;
    m_sessionActive = false;
    setState(SessionState::Cancelling);
    m_cancelTimer.start();
    if (m_backend) {
        m_backend->cancel();
    }
}

void VoiceSessionController::finishCancel()
{
    if (m_state != SessionState::Cancelling) {
        return;
    }
    m_cancelTimer.stop();
    resetTimingState();
    m_rapidSession = false;
    m_rapidPendingStart = false;
    m_shortDiscard = false;
    setState(SessionState::Idle);
    settleAndMaybeRestart();
}

void VoiceSessionController::settleAndMaybeRestart()
{
    if (m_state != SessionState::Idle || m_sessionActive) {
        return;
    }
    if (m_restartPending && (m_keyDown || m_restartReleased)) {
        const bool released = !m_keyDown && m_restartReleased;
        m_restartPending = false;
        m_restartReleased = false;
        startSession();
        // 这段的按下已经结束：把预开采集 ring 里的音频当成一个完整短会话，
        // 立即 start→stop，而不是再等用户按住。
        if (released && m_sessionActive && m_state != SessionState::Error) {
            qInfo().noquote() << "voice-ui: evt pending_segment_stop"
                              << QDateTime::currentMSecsSinceEpoch();
            onHotkeyReleased();
        }
    } else {
        clearRestartPending();
    }
}

void VoiceSessionController::clearRestartPending()
{
    m_restartPending = false;
    m_restartReleased = false;
    if (m_backend) {
        m_backend->discardPrearm();
    }
}

void VoiceSessionController::onCancelTimeout()
{
    // 后端没回 idle 也不能永远卡在 Cancelling；2 s 后放行。
    finishCancel();
}

void VoiceSessionController::onSnapshotJson(const QString &json)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        onBackendError(1010, QStringLiteral("快照 JSON 解析失败: %1").arg(parseError.errorString()));
        return;
    }
    applySnapshot(doc.object());
}

void VoiceSessionController::onBackendError(int code, const QString &detail)
{
    if (code == 0) {
        return;
    }
    if (m_state == SessionState::Cancelling) {
        return;
    }
    failSession(code, errorUserText(code), detail, actionForErrorCode(code));
}

void VoiceSessionController::onUiTick()
{
    if (m_state != SessionState::Arming && m_state != SessionState::Recording) {
        m_uiTimer.stop();
        return;
    }

    m_elapsedMs += 100;
    emit elapsedChanged();

    if (m_elapsedMs >= 300000) {
        failSession(1013, errorUserText(1013), QStringLiteral("300 s 墙钟上限"),
                    ErrorAction::Dismiss);
    }
}

void VoiceSessionController::onLeaseTick()
{
    if (m_state != SessionState::Arming && m_state != SessionState::Recording) {
        m_leaseTimer.stop();
        return;
    }
    m_backend->lease();
}

void VoiceSessionController::onResumeTimeout()
{
    if (!m_tailGraceActive || m_state != SessionState::Finalizing || !m_sessionActive) {
        return;
    }
    m_tailGraceActive = false;
    m_endStarted = true;
    const int tail = m_backend ? m_backend->tailMs() : 256;
    // G 窗口的定时器本身有毫秒级抖动，不能把抖动算成 tail 已过时间；
    // 正常路径固定扣除整个 G。只有 release 消息迟到、G 已被跳过时，
    // onHotkeyReleasedAt 才按实际 elapsed 扣减。
    const int remaining = qMax(0, tail - m_resumeWindowMs);
    const int rc = m_backend->endAndStopWithTail(remaining);
    qInfo().noquote() << "voice-ui: evt tail_grace_expire" << remaining;
    if (rc != 0) {
        m_sessionActive = false;
        setError(rc, errorUserText(rc), QStringLiteral("endAndStopWithTail rc=%1").arg(rc),
                 actionForErrorCode(rc));
        return;
    }
    m_finalizeTimer.start();
}

void VoiceSessionController::beginSplit(qint64 eventMonoMs)
{
    if (m_splitPending || !m_sessionActive || m_state != SessionState::Finalizing) {
        return;
    }
    m_splitPending = true;
    m_splitReleased = false;
    m_splitPressedMonoMs = eventMonoMs;
    // 单句柄回退时，旧 final 之后要靠这个 pending 开第二段。
    m_restartPending = true;
    m_restartPressedMonoMs = eventMonoMs;
    m_restartReleased = false;
    m_finalizeTimer.stop();
    qInfo().noquote() << "voice-ui: evt split_start" << eventMonoMs;
    // 自适应 tail 可能在 tail_ms 之前就结束。此时旧段已经没有可叫醒的收尾线程，
    // 不再补一次 end_now，直接按“已结束”走新段；否则会多一条无意义的收尾路径。
    // `isEnding()==false` 既可能是“收尾已完成”，也可能是“旧段还没开始收尾”；
    // 只有后者才必须补 end_now。
    if (m_backend->isEnding() || !m_endStarted) {
        const int rc = m_backend->endAndStopNow();
        if (rc != 0) {
            m_splitPending = false;
            m_sessionActive = false;
            setError(rc, errorUserText(rc), QStringLiteral("endAndStopNow rc=%1").arg(rc),
                     actionForErrorCode(rc));
            return;
        }
    } else {
        qInfo().noquote() << "voice-ui: evt split_old_already_ended" << eventMonoMs;
    }
    // 旧段已在 press_w 收尾；旧 final 走 deferredFinal。新段 rapid 立刻接管。
    if (m_backend->canStartOverlap()) {
        m_splitPending = false;
        startSession(true);
    } else {
        m_restartPending = true;
        m_restartPressedMonoMs = eventMonoMs;
        m_restartReleased = false;
        m_rapidPendingStart = true;
        if (m_prearmEnabled && m_backend) {
            m_backend->prearmSession();
        }
        qWarning("voice-ui: split waiting for ready slot");
    }
}

void VoiceSessionController::discardRapidSession()
{
    if (!m_sessionActive || m_shortDiscard) {
        return;
    }
    m_shortDiscard = true;
    m_sessionActive = false;
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_resumeTimer.stop();
    m_armingTimer.stop();
    m_tailGraceActive = false;
    m_endStarted = false;
    setState(SessionState::Cancelling);
    m_cancelTimer.start();
    if (m_backend) {
        m_backend->discardActive();
    }
}

void VoiceSessionController::onFinalizeTimeout()
{
    if (m_state == SessionState::Finalizing) {
        failSession(UI_ERR_FINALIZE_TIMEOUT, QStringLiteral("没等到最终结果"),
                    QStringLiteral("finishing timeout > 6.0 s"), ErrorAction::Dismiss);
    }
}

void VoiceSessionController::setArmingTimeoutMs(int ms)
{
    m_armingTimer.setInterval(ms > 0 ? ms : 8000);
}

void VoiceSessionController::onArmingTimeout()
{
    if (!m_sessionActive || m_state != SessionState::Arming) {
        return;
    }
    failSession(1012, errorUserText(1012),
                QStringLiteral("%1 ms 内没有进入 streaming").arg(m_armingTimer.interval()),
                actionForErrorCode(1012));
}

void VoiceSessionController::setState(SessionState state)
{
    if (m_state == state) {
        return;
    }
    m_state = state;
    qInfo().noquote() << "voice-ui: state" << stateName(state)
                      << QDateTime::currentMSecsSinceEpoch();
    emit stateChanged();
}

void VoiceSessionController::clearSessionText()
{
    m_partialText.clear();
    m_finalText.clear();
    m_level = 0;
    m_elapsedMs = 0;
    m_lastSeq = -1;
    m_endedSeq = 0;
    m_committedById.clear();
    m_finished = false;
    emit partialChanged();
    emit finalTextChanged();
    emit levelChanged();
    emit elapsedChanged();
}

void VoiceSessionController::clearError()
{
    if (m_error.code == 0 && m_error.userText.isEmpty() && m_error.detail.isEmpty()) {
        return;
    }
    m_error = UiError{};
    emit errorChanged();
}

void VoiceSessionController::setError(int code,
                                      const QString &userText,
                                      const QString &detail,
                                      ErrorAction action)
{
    m_error.code = code;
    m_error.userText = userText;
    m_error.detail = detail;
    m_error.action = action;
    qWarning().noquote() << "voice-ui: error" << code << detail;
    emit errorChanged();
    setState(SessionState::Error);
}

void VoiceSessionController::failSession(int code,
                                         const QString &userText,
                                         const QString &detail,
                                         ErrorAction action)
{
    if (m_state == SessionState::Error || m_state == SessionState::Cancelling) {
        return;
    }
    // 所有“会话中途失败”走这里：先停本端计时、清 sessionActive、进入 Error，
    // 再取消后端。先置 Error 是为了让 cancel() 同步回推的失败快照直接返回，
    // 不会递归；也不会留下“UI 已报错、ASR 还在跑”的半开状态。
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_resumeTimer.stop();
    m_armingTimer.stop();
    resetTimingState();
    m_rapidSession = false;
    m_rapidPendingStart = false;
    m_shortDiscard = false;
    m_sessionActive = false;
    clearRestartPending();
    clearDeferred();
    // 先置 Error，避免 cancel() 同步回推的失败快照再次进入本函数。
    setError(code, userText, detail, action);
    if (m_backend) {
        m_backend->cancel();
    }
}

void VoiceSessionController::applySnapshot(const QJsonObject &root)
{
    const int seq = root.value(QStringLiteral("seq")).toInt(-1);
    if (seq >= 0) {
        if (seq <= m_lastSeq) {
            return;
        }
        m_lastSeq = seq;
    }

    const QString asrState = root.value(QStringLiteral("state")).toString();
    // Cancelling 是终端过渡态：旧任务的 finishing/streaming 不能把它拉回
    // Finalizing/Recording，更不能把已清掉的文本重新拼回来。
    if (m_state == SessionState::Cancelling) {
        if (asrState == QStringLiteral("idle") || asrState == QStringLiteral("failed")) {
            finishCancel();
        }
        return;
    }

    const int level = root.value(QStringLiteral("level")).toInt(0);
    if (level != m_level) {
        m_level = level;
        emit levelChanged();
    }

    const QJsonObject composing = root.value(QStringLiteral("composing")).toObject();
    if (!composing.isEmpty()) {
        const QString text = composing.value(QStringLiteral("text")).toString();
        if (!text.isEmpty() && text != m_partialText) {
            if (m_partialText.isEmpty()) {
                qInfo().noquote() << "voice-ui: evt first_partial" << QDateTime::currentMSecsSinceEpoch();
            }
            m_partialText = text;
            emit partialChanged();
        }
    }

    const QJsonArray tail = root.value(QStringLiteral("committed_tail")).toArray();
    for (const QJsonValue &value : tail) {
        const QJsonObject sentence = value.toObject();
        const int sid = sentence.value(QStringLiteral("sid")).toInt(0);
        const QString text = sentence.value(QStringLiteral("text")).toString();
        if (sid <= 0 || text.isEmpty() || m_committedById.contains(sid)) {
            continue;
        }
        m_committedById.insert(sid, text);
        if (!m_finalText.isEmpty() && !m_finalText.endsWith(QLatin1Char('\n'))) {
            m_finalText += QLatin1Char('\n');
        }
        m_finalText += text;
        emit finalTextChanged();
    }

    const int endedSeq = root.value(QStringLiteral("ended_seq")).toInt(0);
    if (endedSeq > 0) {
        m_endedSeq = endedSeq;
    }

    const QJsonObject lastError = root.value(QStringLiteral("last_error")).toObject();
    const int errorCode = lastError.value(QStringLiteral("code")).toInt(0);
    const QString errorMessage = lastError.value(QStringLiteral("msg")).toString();

    if (asrState == QStringLiteral("starting")) {
        return;
    }
    if (asrState == QStringLiteral("streaming")) {
        m_armingTimer.stop();
        if (m_state == SessionState::Arming) {
            qInfo().noquote() << "voice-ui: evt first_streaming"
                              << QDateTime::currentMSecsSinceEpoch();
        }
        if (m_state == SessionState::Arming || m_state == SessionState::Recording) {
            setState(SessionState::Recording);
        }
        return;
    }
    if (asrState == QStringLiteral("finishing")) {
        m_leaseTimer.stop();
        m_armingTimer.stop();
        if (m_state != SessionState::Error) {
            setState(SessionState::Finalizing);
        }
        m_finalizeTimer.start();
        return;
    }
    if (asrState == QStringLiteral("failed")) {
        // 正在取消时收到的 failed 属于旧任务，不应再弹错误；以 idle/超时为准回 Idle。
        if (m_state == SessionState::Cancelling) {
            finishCancel();
            return;
        }
        // dismissError 会 cancel 旧任务；如果旧任务的 failed 快照在复位后才到，
        // 此时 Idle 且没有活跃会话，不能把已经复位掉的错误再弹回来。
        if (!m_sessionActive && m_state == SessionState::Idle) {
            return;
        }
        failSession(errorCode > 0 ? errorCode : 1008,
                    errorUserText(errorCode > 0 ? errorCode : 1008),
                    errorMessage,
                    actionForErrorCode(errorCode > 0 ? errorCode : 1008));
        return;
    }
    if (asrState == QStringLiteral("idle")) {
        if (m_state == SessionState::Cancelling) {
            finishCancel();
            return;
        }
        if (m_state == SessionState::Finalizing || m_endedSeq > 0) {
            finishSession();
        } else if (m_state == SessionState::Arming && !m_sessionActive) {
            setState(SessionState::Idle);
        }
        if (errorCode > 0 && m_finalText.trimmed().isEmpty()
            && m_state != SessionState::Error) {
            setError(errorCode, errorUserText(errorCode), errorMessage, actionForErrorCode(errorCode));
        }
    }
}

void VoiceSessionController::finishSession()
{
    if (m_finished) {
        return;
    }
    m_finished = true;
    m_sessionActive = false;
    m_rapidSession = false;
    // 单句柄切分的第二段要等旧 final 完成才 start；这里必须把 rapid 意图
    // 带到 pending start，否则本以为 pre=0/tail=0 的新段会退回普通模式。
    const bool keepRapidPending = m_restartPending && m_rapidPendingStart;
    m_rapidPendingStart = keepRapidPending;
    m_shortDiscard = false;
    resetTimingState();
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_armingTimer.stop();

    if (m_finalText.trimmed().isEmpty()) {
        m_deliveryOutcome = QStringLiteral("None");
        m_deliveryDetail = QStringLiteral("没有识别到文本");
        emit deliveryUpdated();
        setState(SessionState::Idle);
        emit deliveryEvent(m_deliveryOutcome, m_deliveryDetail);
        if (!m_restartPending) {
            invalidateTarget();
        }
        settleAndMaybeRestart();
        return;
    }

    deliverFinal();
}

void VoiceSessionController::deliverFinal()
{
    if (m_deliveryInFlight) {
        return;
    }
    m_deliveryInFlight = true;
    const QString text = m_finalText.trimmed();
    QPointer<VoiceSessionController> self(this);
    m_delivery->deliver(text, m_sessionTarget, [self](const DeliveryResult &result) {
        if (self) {
            self->handleDelivery(result);
        }
    });
}

void VoiceSessionController::handleDelivery(const DeliveryResult &result)
{
    m_deliveryInFlight = false;
    m_lastDelivery = result;
    m_deliveryOutcome = outcomeName(result.outcome);
    m_deliveryDetail = result.detail;
    emit deliveryUpdated();
    emit deliveryEvent(m_deliveryOutcome, m_deliveryDetail);

    switch (result.outcome) {
    case DeliveryOutcome::Inserted:
    case DeliveryOutcome::CopiedFallback:
        clearError();
        setState(SessionState::Idle);
        if (!m_restartPending) {
            invalidateTarget();
        }
        settleAndMaybeRestart();
        break;
    case DeliveryOutcome::TargetUnavailable:
        clearRestartPending();
        setError(UI_ERR_TARGET_LOST, localErrorUserText(result.outcome), result.detail,
                 actionForOutcome(result.outcome));
        break;
    case DeliveryOutcome::SensitiveBlocked:
        clearRestartPending();
        setError(UI_ERR_TARGET_SENSITIVE, localErrorUserText(result.outcome), result.detail,
                 actionForOutcome(result.outcome));
        break;
    case DeliveryOutcome::Unsupported:
        clearRestartPending();
        setError(UI_ERR_TARGET_UNSUPPORTED, localErrorUserText(result.outcome), result.detail,
                 actionForOutcome(result.outcome));
        break;
    case DeliveryOutcome::OutcomeUnknown:
        clearRestartPending();
        setError(UI_ERR_DELIVERY_UNKNOWN, localErrorUserText(result.outcome), result.detail,
                 actionForOutcome(result.outcome));
        break;
    case DeliveryOutcome::None:
        setState(SessionState::Idle);
        if (!m_restartPending) {
            invalidateTarget();
        }
        settleAndMaybeRestart();
        break;
    }
}

void VoiceSessionController::onDeferredFinal(int slot, const QString &text)
{
    if (!m_deferredTargets.contains(slot)) {
        qWarning("voice-ui: unexpected deferred final dropped slot=%d", slot);
        return;
    }
    const TargetTicket target = m_deferredTargets.take(slot);
    if (!m_delivery || text.trimmed().isEmpty()) {
        return;
    }
    m_deferredQueue.append(DeferredItem{target, text});
    pumpDeferred();
}

void VoiceSessionController::pumpDeferred()
{
    if (m_deferredDeliveryInFlight || !m_delivery) {
        return;
    }
    while (!m_deferredQueue.isEmpty()) {
        const DeferredItem item = m_deferredQueue.takeFirst();
        const TargetTicket target = item.target;
        if (!target.isValid() || target.sensitive) {
            qWarning("voice-ui: deferred final blocked: target invalid or sensitive");
            emit deliveryEvent(QStringLiteral("SensitiveBlocked"),
                               QStringLiteral("旧会话文本未交付：目标不可用"));
            continue;
        }

        m_deferredDeliveryInFlight = true;
        qInfo().noquote() << "voice-ui: evt deferred_deliver"
                          << QDateTime::currentMSecsSinceEpoch();
        QPointer<VoiceSessionController> self(this);
        m_delivery->deliver(item.text, target, [self](const DeliveryResult &result) {
            if (!self) {
                return;
            }
            self->m_deferredDeliveryInFlight = false;
            qInfo().noquote() << "voice-ui: evt deferred_delivery_done"
                              << outcomeName(result.outcome) << result.detail;
            if (result.outcome != DeliveryOutcome::Inserted
                && result.outcome != DeliveryOutcome::CopiedFallback
                && result.outcome != DeliveryOutcome::None) {
                // 新会话可能正在录音，不能把旧会话的交付失败升级成全局 Error。
                emit self->deliveryEvent(QStringLiteral("DeferredFailed"), result.detail);
            }
            self->pumpDeferred();
        });
        return;
    }
}

void VoiceSessionController::clearDeferred()
{
    m_deferredTargets.clear();
    m_deferredQueue.clear();
    // 不在这里清 m_deferredDeliveryInFlight：已在途的旧 commit 仍会回调；
    // 提前清掉会让下一次热切换在旧 commit 未落地时又发一笔，造成串序。
}

void VoiceSessionController::invalidateTarget()
{
    m_target.invalidate();
    emit targetChanged();
}

} // namespace voice::ui
