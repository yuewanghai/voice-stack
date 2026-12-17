#include "session_core.h"

#include "ordered_delivery_queue.h"
#include "session_snapshot.h"
#include "probe.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>

namespace voice::ui {

using detail::monotonicMs;
using detail::probeEvent;

namespace {

// Finalizing 里“按下又松开”的最短有效按住时长。只用于挡掉 keyboard 去抖级别的
// 误触；物理时长由 addon 的 event_ms 提供，不能用 UI 处理事件的时刻计算。
constexpr int kPendingReleaseMinHoldMs = 20;
// rapid 新会话的最短有效按住时长；低于它的段没有可用信息，直接 cancel。
constexpr int kRapidMinHoldMs = 64;
// provisional commit 撞 1003 的最长重试窗口；覆盖旧任务 final 收尾的常见尾长。
constexpr int kProvisionalRetryWindowMs = 2000;

QString readSentenceSeparatorSetting()
{
    const QString root = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    const QString path = (root.isEmpty() ? QDir::homePath() + QStringLiteral("/.config") : root)
                         + QStringLiteral("/voice-stack/settings.json");
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QStringLiteral("newline");
    }
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        return QStringLiteral("newline");
    }
    const QString value = doc.object().value(QStringLiteral("sentence_separator")).toString();
    if (value == QLatin1String("space") || value == QLatin1String("period")) {
        return value;
    }
    return QStringLiteral("newline");
}

} // namespace

SessionCore::SessionCore(VoiceBackend *backend,
                                               TextDelivery *delivery,
                                               QObject *parent)
    : QObject(parent)
    , m_backend(backend)
    , m_delivery(delivery)
{
    m_uiTimer.setInterval(100);
    // 电平有自己的 60 Hz 时钟；文本/状态仍走 100 ms 的 uiState。
    m_levelTimer.setInterval(16);
    m_leaseTimer.setInterval(1000);
    m_finalizeTimer.setSingleShot(true);
    m_finalizeTimer.setInterval(6000);
    // 句柄池耗尽时的有界等待：超过 800 ms 还没有 ready slot，就放弃第二段，
    // 不能让用户一直停在“等待切分”状态。
    m_splitWaitTimer.setSingleShot(true);
    m_splitWaitTimer.setInterval(800);
    m_armingTimer.setSingleShot(true);
    m_armingTimer.setInterval(8000);
    // ASR cancel 会进 finishing：等 task-finished，或 1.5 s 宽限后 Reset 回 idle。
    // 2 s 覆盖 1.5 s + 一次 capture_end 尾部；比 300 ms 更不容易在旧任务未收尾时撞 1003。
    m_cancelTimer.setSingleShot(true);
    m_cancelTimer.setInterval(2000);
    // 5 ms 检测帧，轮询取 10 ms：控制线程只做一次原子读，开销可忽略。
    m_provisionalTimer.setInterval(10);

    m_sentenceSeparator = readSentenceSeparatorSetting();
    m_snapshotText.setSentenceSeparator(m_sentenceSeparator);

    // QTimer 是 QObject 子对象；SessionCore 整体 moveToThread 时定时器必须跟着走，
    // 否则定时器仍绑在 GUI 线程，QTimer::start 会从错误线程调用。
    for (QTimer *timer : {&m_uiTimer, &m_levelTimer, &m_leaseTimer, &m_finalizeTimer,
                          &m_splitWaitTimer, &m_armingTimer, &m_cancelTimer,
                          &m_provisionalTimer}) {
        timer->setParent(this);
    }

    connect(&m_uiTimer, &QTimer::timeout, this, &SessionCore::onUiTick);
    connect(&m_levelTimer, &QTimer::timeout, this, &SessionCore::onLevelTick);
    connect(&m_leaseTimer, &QTimer::timeout, this, &SessionCore::onLeaseTick);
    connect(&m_finalizeTimer, &QTimer::timeout, this, &SessionCore::onFinalizeTimeout);
    connect(&m_splitWaitTimer, &QTimer::timeout, this, [this] {
        if (m_pendingStart != PendingStart::SplitWaitSlot) {
            return;
        }
        qWarning("voice-ui: split_wait_timeout, discard second segment");
        clearRestartPending();
    });
    connect(&m_armingTimer, &QTimer::timeout, this, &SessionCore::onArmingTimeout);
    connect(&m_cancelTimer, &QTimer::timeout, this, &SessionCore::onCancelTimeout);
    connect(&m_provisionalTimer, &QTimer::timeout, this, &SessionCore::onProvisionalTick);

    m_ordered = std::make_unique<OrderedDeliveryQueue>(
        [this](const QString &text, const TargetTicket &target,
               std::function<void(const DeliveryResult &)> done) {
            if (!m_delivery) {
                return false;
            }
            m_delivery->deliver(text, target, std::move(done));
            return true;
        },
        [this](quint64 seq, const DeliveryResult &result) {
            handleDelivery(seq, result);
        },
        [this](const QString &detail) {
            emit deliveryEvent(QStringLiteral("SensitiveBlocked"), detail);
        });

    if (m_backend) {
        connect(m_backend, &VoiceBackend::snapshotObject,
                this, [this](const QJsonObject &root) {
                    const SnapshotFrame frame = decodeSnapshot(root);
                    if (frame.valid) {
                        applySnapshot(frame);
                    }
                });
        connect(m_backend, &VoiceBackend::snapshotJson,
                this, &SessionCore::onSnapshotJson);
        connect(m_backend, &VoiceBackend::backendError,
                this, &SessionCore::onBackendError);
        connect(m_backend, &VoiceBackend::deferredFinal,
                this, &SessionCore::onOrderedDeferredFinal);
    }
}

SessionCore::~SessionCore()
{
    shutdown();
}

bool SessionCore::initialize()
{
    m_shutdown = false;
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

void SessionCore::shutdown()
{
    if (m_shutdown) {
        return;
    }
    m_shutdown = true;
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_splitWaitTimer.stop();
    m_armingTimer.stop();
    m_cancelTimer.stop();
    resolveOpenSessions();
    resetTimingState();
    m_sessionActive = false;
    m_pendingStart = PendingStart::None;
    m_pendingReleased = false;
    m_keyDown = false;
    clearDeferred();
    if (m_backend) {
        m_backend->shutdown();
    }
    setState(SessionState::Disabled);
}

void SessionCore::setTargetTicket(const TargetTicket &ticket)
{
    m_targets.setCurrent(ticket);
    publishUiState();
}

void SessionCore::setMockTarget(const QString &appId, bool sensitive, int ttlMs)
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

void SessionCore::onHotkeyPressed()
{
    onHotkeyPressedAt(0);
}

bool SessionCore::rejectUnusableTarget()
{
    // 只有带 ticket 的目标才是 broker 租约；全局热键/Mock 无票据场景继续
    // 允许录音，避免把“没有目标”误判成“票据失效”。
    const TargetTicket &target = m_targets.current();
    const bool leaseBound = !target.ticketId.isEmpty();
    if (leaseBound && target.sensitive) {
        m_keyDown = false;
        m_currentPressMonoMs = 0;
        qInfo().noquote() << "voice-ui: sensitive target blocked before capture";
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("capture_denied"));
        ev.insert(QStringLiteral("reason"), QStringLiteral("sensitive"));
        ev.insert(QStringLiteral("ticket"), target.ticketId);
        probeEvent(ev);
        emit notice(QStringLiteral("当前是密码/敏感输入框，语音输入已跳过"));
        return true;
    }
    if (leaseBound && !target.isValid()) {
        m_keyDown = false;
        m_currentPressMonoMs = 0;
        qInfo().noquote() << "voice-ui: expired target lease blocked before capture";
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("capture_denied"));
        ev.insert(QStringLiteral("reason"), QStringLiteral("lease_expired"));
        ev.insert(QStringLiteral("ticket"), target.ticketId);
        probeEvent(ev);
        emit notice(QStringLiteral("目标窗口授权已过期，请重新聚焦输入框后再试"));
        return true;
    }
    return false;
}

void SessionCore::onHotkeyPressedAt(quint64 eventMonoMs)
{
    if (eventMonoMs == 0) {
        eventMonoMs = monotonicMs();
    }
    m_keyDown = true;
    m_currentPressMonoMs = static_cast<qint64>(eventMonoMs);
    ++m_probePressCount;
    ++m_probeUnpairedPress;
    {
        const qint64 now = static_cast<qint64>(monotonicMs());
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("press"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionSeq));
        ev.insert(QStringLiteral("press_n"), static_cast<double>(m_probePressCount));
        ev.insert(QStringLiteral("press_mono"), static_cast<double>(eventMonoMs));
        ev.insert(QStringLiteral("recv_delay_ms"),
                 eventMonoMs > 0 ? static_cast<double>(now - static_cast<qint64>(eventMonoMs)) : -1.0);
        ev.insert(QStringLiteral("gap_since_press_ms"),
                 m_probeLastPressMonoMs > 0 ? static_cast<double>(eventMonoMs - m_probeLastPressMonoMs) : -1.0);
        ev.insert(QStringLiteral("gap_since_release_ms"),
                 m_probeLastReleaseMonoMs > 0 ? static_cast<double>(eventMonoMs - m_probeLastReleaseMonoMs) : -1.0);
        ev.insert(QStringLiteral("state"), stateName(m_state));
        ev.insert(QStringLiteral("active"), m_sessionActive);
        ev.insert(QStringLiteral("ending"), m_backend ? m_backend->isEnding() : false);
        ev.insert(QStringLiteral("slot"), m_backend ? m_backend->activeSlot() : -1);
        probeEvent(ev);
    }
    m_probeLastPressMonoMs = static_cast<qint64>(eventMonoMs);
    qInfo().noquote() << "voice-ui: evt press" << QDateTime::currentMSecsSinceEpoch()
                      << "event_mono" << eventMonoMs;
    // 采集前门禁：敏感目标与票据有效期必须分开判断。过期票据不能让
    // `isValid() && sensitive` 短路，否则会在密码框里先开麦、把音频上传
    // 到云端，直到 commit 阶段才被拦下。
    if (rejectUnusableTarget()) {
        return;
    }
    // end 已发出但 tail 还没结束：旧段在 press 点有界收尾，新段 rapid 接管。
    if (m_state == SessionState::Finalizing && m_endStarted
        && m_pendingStart != PendingStart::SplitWaitSlot) {
        const qint64 dt = static_cast<qint64>(eventMonoMs) - m_releaseEventMonoMs;
        if (dt >= 0 && dt < m_backend->tailMs()) {
            beginSplit(static_cast<qint64>(eventMonoMs));
            return;
        }
    }
    // 正在等旧任务 cancel 收尾：记住这次按键，idle 后直接开新会话。
    if (m_state == SessionState::Cancelling) {
        m_pendingStart = PendingStart::AfterCancel;
        m_pendingReleased = false;
        return;
    }
    // 松键后旧任务还在 final/交付：第二次按下不能丢。先排队，等旧会话真正
    // 回到 Idle（包括 commit 完成）后再开下一段。若排队期间用户已松手，
    // onHotkeyReleased 会把 m_keyDown 置 false，settle 时不会凭空开麦。
    if (m_state == SessionState::Finalizing) {
        // 双句柄热备：旧任务还在 final，直接切到已预连接的备用句柄。
        // 旧 final 不再阻塞新会话，稍后由 deferredFinal 用旧 target 单独交付。
        if (m_backend && m_backend->canStartOverlap()) {
            qInfo().noquote() << "voice-ui: evt overlap_start"
                              << QDateTime::currentMSecsSinceEpoch();
            m_pendingStart = PendingStart::None;
            m_pendingReleased = false;
            startSession(true);
            return;
        }
        m_pendingStart = PendingStart::AfterFinal;
        m_pendingReleased = false;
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
        m_pendingStart = PendingStart::AfterError;
        m_pendingReleased = false;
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

void SessionCore::startSession(bool overlap)
{
    const bool overlapAllowed = overlap && m_backend && m_backend->canStartOverlap()
        && m_state == SessionState::Finalizing;
    if (m_state != SessionState::Idle && !overlapAllowed) {
        return;
    }
    if (m_sessionActive && !overlapAllowed) {
        return;
    }
    if (overlapAllowed) {
        // 旧 final 可能比新会话先到；把旧槽位映射到旧 session_seq。
        const int oldSlot = m_backend ? m_backend->activeSlot() : -1;
        // route_back 后 m_probeSessionId 是已经被丢弃的新段，真正拥有
        // activeSlot 的是 m_finalOwner；再按一次时不能把旧槽重新记到新段号。
        const quint64 oldSid = (m_finalOwner.active && m_finalOwner.slot == oldSlot
                                && m_finalOwner.sid > 0)
            ? m_finalOwner.sid : m_probeSessionId;
        if (oldSlot >= 0 && oldSid > 0) {
            m_slotSessionSeq.insert(oldSlot, oldSid);
            // 这一段旧 final 的唯一所有者是旧 sid。新会话只是临时接管采集，
            // 不能因为 m_probeSessionId 前移就把旧段记到新会话头上。
            const bool alreadySubmitted = m_finalOwner.active
                && m_finalOwner.sid == oldSid && m_finalOwner.submitted;
            m_finalOwner.sid = oldSid;
            m_finalOwner.slot = oldSlot;
            m_finalOwner.active = true;
            m_finalOwner.submitted = alreadySubmitted;
        } else {
            m_finalOwner = FinalOwner{};
        }
        m_finalizeTimer.stop();
        qInfo().noquote() << "voice-ui: evt deferred_arm"
                          << QDateTime::currentMSecsSinceEpoch()
                          << "old_slot" << oldSlot
                          << "old_sid" << oldSid
                          << "current_sid" << m_probeSessionId;
    } else {
        m_finalOwner = FinalOwner{};
    }
    const bool rapidStart = overlapAllowed || m_pendingStart == PendingStart::SplitWaitSlot;
    const int rapidPrerollMs = rapidStart ? m_splitPrerollMs : 0;
    m_splitPrerollMs = 0;
    m_pendingStart = PendingStart::None;
    m_pendingReleased = false;
    m_splitWaitTimer.stop();
    m_sessionActive = true;
    m_probeSessionId = ++m_probeSessionSeq;
    if (m_ordered) {
        m_ordered->beginSession(m_probeSessionId, m_targets.current());
    }
    m_rapidSession = rapidStart;
    m_sessionPressMonoMs = m_currentPressMonoMs != 0
        ? m_currentPressMonoMs : static_cast<qint64>(monotonicMs());
    m_traceFirstPartialMonoMs = 0;
    m_traceFirstStreamingMonoMs = 0;
    m_traceDeliverySentMonoMs = 0;
    m_tracePartialUpdates = 0;
    {
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("session_start"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
        ev.insert(QStringLiteral("overlap"), overlapAllowed);
        ev.insert(QStringLiteral("rapid"), rapidStart);
        ev.insert(QStringLiteral("press_mono"), static_cast<double>(m_sessionPressMonoMs));
        ev.insert(QStringLiteral("since_press_ms"),
                 m_sessionPressMonoMs > 0
                     ? static_cast<double>(static_cast<qint64>(monotonicMs()) - m_sessionPressMonoMs)
                     : -1.0);
        ev.insert(QStringLiteral("slot"), m_backend ? m_backend->activeSlot() : -1);
        probeEvent(ev);
    }
    m_endStarted = false;
    m_shortDiscard = false;
    m_targets.beginSession(overlapAllowed);
    clearSessionText();
    clearError();
    m_finished = false;
    m_terminalEmitted = false;
    setState(SessionState::Arming);
    qInfo().noquote() << "voice-ui: evt start_session" << QDateTime::currentMSecsSinceEpoch();

    m_provisionalState.reset();
    const bool provisional = m_backend && m_backend->supportsProvisional();
    int rc = 0;
    if (provisional) {
        // 只开采集、做 WS 预连接；第一个有效能量帧到达后才 dispatch(run-task)。
        rc = rapidStart ? m_backend->beginProvisionalAt(rapidPrerollMs)
                        : m_backend->beginProvisional();
        if (rc == 0) {
            m_provisionalState.begin();
            m_provisionalTimer.start();
        }
    } else {
        rc = rapidStart ? m_backend->beginSessionRapidAt(rapidPrerollMs)
                        : m_backend->beginSession();
    }
    {
        const qint64 now = static_cast<qint64>(monotonicMs());
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("session_begin_return"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
        ev.insert(QStringLiteral("rc"), rc);
        ev.insert(QStringLiteral("begin_ms"),
                 m_sessionPressMonoMs > 0
                     ? static_cast<double>(now - m_sessionPressMonoMs)
                     : -1.0);
        ev.insert(QStringLiteral("slot"), m_backend ? m_backend->activeSlot() : -1);
        probeEvent(ev);
    }
    if (rc != 0) {
        // begin 失败时后端可能仍留着上一任务（例如 1003）；必须 cancel 收口，
        // 否则 UI 已报错、ASR 还占着麦克风，下一次按 F8 也恢复不了。
        failSession(rc, errorUserText(rc), QStringLiteral("begin rc=%1").arg(rc),
                    actionForErrorCode(rc));
        return;
    }

    m_elapsedMs = 0;
    publishUiState();
    m_uiTimer.start();
    m_leaseTimer.start();
    if (!provisional) {
        m_armingTimer.start();
    }
}

void SessionCore::onHotkeyReleased()
{
    onHotkeyReleasedAt(0);
}

void SessionCore::onHotkeyReleasedAt(quint64 eventMonoMs)
{
    if (eventMonoMs == 0) {
        eventMonoMs = monotonicMs();
    }
    if (m_sessionActive && m_sessionPressMonoMs > 0
        && static_cast<qint64>(eventMonoMs) < m_sessionPressMonoMs) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("stale_release")},
            {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
            {QStringLiteral("release_mono"), static_cast<double>(eventMonoMs)},
            {QStringLiteral("press_mono"), static_cast<double>(m_sessionPressMonoMs)},
        });
        return;
    }
    m_keyDown = false;
    ++m_probeReleaseCount;
    if (m_probeUnpairedPress > 0) {
        --m_probeUnpairedPress;
    }
    {
        const qint64 now = static_cast<qint64>(monotonicMs());
        const qint64 hold = m_sessionActive
            ? static_cast<qint64>(eventMonoMs) - m_sessionPressMonoMs : -1;
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("release"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
        ev.insert(QStringLiteral("release_n"), static_cast<double>(m_probeReleaseCount));
        ev.insert(QStringLiteral("release_mono"), static_cast<double>(eventMonoMs));
        ev.insert(QStringLiteral("recv_delay_ms"),
                 eventMonoMs > 0 ? static_cast<double>(now - static_cast<qint64>(eventMonoMs)) : -1.0);
        ev.insert(QStringLiteral("hold_ms"), static_cast<double>(hold));
        ev.insert(QStringLiteral("since_press_ms"),
                 m_sessionPressMonoMs > 0
                     ? static_cast<double>(static_cast<qint64>(eventMonoMs) - m_sessionPressMonoMs)
                     : -1.0);
        ev.insert(QStringLiteral("gap_since_press_ms"),
                 m_probeLastPressMonoMs > 0 ? static_cast<double>(eventMonoMs - m_probeLastPressMonoMs) : -1.0);
        ev.insert(QStringLiteral("state"), stateName(m_state));
        ev.insert(QStringLiteral("active"), m_sessionActive);
        ev.insert(QStringLiteral("ending"), m_backend ? m_backend->isEnding() : false);
        ev.insert(QStringLiteral("slot"), m_backend ? m_backend->activeSlot() : -1);
        ev.insert(QStringLiteral("split_pending"),
                  m_pendingStart == PendingStart::SplitWaitSlot);
        probeEvent(ev);
    }
    m_probeLastReleaseMonoMs = static_cast<qint64>(eventMonoMs);
    qInfo().noquote() << "voice-ui: evt release" << QDateTime::currentMSecsSinceEpoch()
                      << "event_mono" << eventMonoMs;

    // provisional 收口：release 时再看一眼能量。有能量就提交（即使刚按下就松开，
    // 只要检测到有效帧就不因按住时长丢弃）；整个窗口没有能量则本地丢弃，
    // 不产生 run-task，也不产生 WebSocket 会话。
    if (m_sessionActive && m_provisionalState.active()) {
        if (!commitProvisionalIfNeeded()) {
            discardProvisionalSession();
            return;
        }
        if (m_state == SessionState::Error) {
            return;
        }
        if (m_provisionalState.active()) {
            // 1003 重试中：记住物理松手时间，tick 提交成功后补走收尾。
            m_provisionalState.markReleasePending(static_cast<qint64>(eventMonoMs));
            m_uiTimer.stop();
            m_leaseTimer.stop();
            m_armingTimer.stop();
            probeEvent(QJsonObject{
                {QStringLiteral("evt"), QStringLiteral("provisional_release_busy")},
                {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
                {QStringLiteral("release_mono"), static_cast<double>(eventMonoMs)},
            });
            return;
        }
    }

    // 第二段在 Finalizing 里按下又松开：如果按住足够长，保留预开采集，
    // 等旧 final 后补一段 start→stop；短按则当作误触，放弃预开采集。
    if (m_state == SessionState::Finalizing) {
        if (m_pendingStart == PendingStart::SplitWaitSlot) {
            const qint64 held = static_cast<qint64>(eventMonoMs) - m_currentPressMonoMs;
            const bool splitReleased = held >= kRapidMinHoldMs;
            m_pendingReleased = splitReleased;
            if (!splitReleased) {
                m_pendingStart = PendingStart::None;
                if (m_backend) {
                    m_backend->discardPrearm();
                }
            }
            qInfo().noquote() << "voice-ui: evt split_release" << held;
            return;
        }
        if (m_pendingStart != PendingStart::None) {
            // 必须用 addon 上报的物理事件时间，而不是 UI 处理事件的时刻；
            // UI 被 capture_end 阻塞时，排队事件的处理时间差会被压成 0。
            const qint64 held = static_cast<qint64>(eventMonoMs) - m_currentPressMonoMs;
            if (held >= kPendingReleaseMinHoldMs) {
                m_pendingReleased = true;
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
    if (m_rapidSession && !m_shortDiscard && !m_provisionalState.hadVoice()) {
        const qint64 held = static_cast<qint64>(eventMonoMs) - m_sessionPressMonoMs;
        if (held >= 0 && held < kRapidMinHoldMs) {
            qInfo().noquote() << "voice-ui: evt rapid_discard" << held
                              << "event_mono" << eventMonoMs;
            discardRapidSession();
            return;
        }
    }

    // 松键立即进入正常 tail，不再为“同一句续接”保留 G 观察窗。
    // 快速再按一律把旧段切在 release、新段从 release 精确回捞，由 beginSplit() 有界收尾。
    const int tail = m_backend ? m_backend->tailMs() : 256;
    m_releaseEventMonoMs = static_cast<qint64>(eventMonoMs);
    m_endStarted = true;
    const int rc = m_backend->endAndStopWithTail(tail);
    if (rc != 0) {
        m_sessionActive = false;
        setError(rc, errorUserText(rc), QStringLiteral("endAndStop rc=%1").arg(rc), actionForErrorCode(rc));
        return;
    }
    m_finalizeTimer.start();
}

void SessionCore::onCancel()
{
    if (m_state == SessionState::Disabled || m_state == SessionState::Idle
        || m_state == SessionState::Cancelling) {
        return;
    }
    // 只有“当前会话”的 commit 已经发出时才不能取消；旧会话的在途交付
    // 不能阻止新会话取消自己的采集。
    if (m_deliveryInFlight && m_deliverySeq == foregroundFinalSeq()) {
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
    publishUiState();
    emit deliveryEvent(m_deliveryOutcome, m_deliveryDetail);
    beginCancelTransition(QStringLiteral("cancelled"));
}

void SessionCore::onCancelForTicket(const QString &ticketId)
{
    if (ticketId.isEmpty()) {
        return;
    }
    if (!m_targets.matchesCancel(ticketId)) {
        return;
    }
    onCancel();
}

void SessionCore::onFocusOut()
{
    cancelForFocusLoss();
}

void SessionCore::onFocusOut(const QString &ticketId)
{
    if (ticketId.isEmpty()) {
        cancelForFocusLoss();
        return;
    }
    // 旧 target 的 focus_out 可能在新会话开始后才到；只取消仍属于该 ticket 的会话。
    if (!m_targets.matchesFocus(ticketId, m_sessionActive)) {
        // 旧会话的 deferred target 只清对应项，不能误杀当前新会话。
        if (m_ordered) {
            m_ordered->dropTicket(ticketId);
        }
        return;
    }
    cancelForFocusLoss();
}

void SessionCore::onBrokerDisconnected()
{
    cancelForFocusLoss();
}

void SessionCore::cancelForFocusLoss()
{
    if (m_state != SessionState::Arming
        && m_state != SessionState::Recording
        && m_state != SessionState::Finalizing) {
        return;
    }
    if (m_deliveryInFlight && m_deliverySeq == foregroundFinalSeq()) {
        return;
    }

    clearDeferred();
    clearSessionText();
    clearError();
    invalidateTarget();
    clearRestartPending();
    m_deliveryOutcome = QStringLiteral("TargetUnavailable");
    m_deliveryDetail = QStringLiteral("目标窗口已切换，本次已取消");
    publishUiState();
    emit deliveryEvent(m_deliveryOutcome, m_deliveryDetail);
    beginCancelTransition(QStringLiteral("focus_lost"));
}

void SessionCore::retryDelivery()
{
    if (m_deliveryInFlight && m_deliverySeq == foregroundFinalSeq()) {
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
    if (m_targets.sessionSensitive()) {
        setError(UI_ERR_TARGET_SENSITIVE, localErrorUserText(DeliveryOutcome::SensitiveBlocked),
                 QStringLiteral("ticket marked sensitive"), ErrorAction::Dismiss);
        return;
    }

    if (!m_ordered) {
        return;
    }
    // 重试是新的提交动作：占用新的序号，排在所有已开始会话之后，
    // 不能绕过队列直写，也不能复用已经被移除的旧 seq。
    const quint64 retrySeq = ++m_probeSessionSeq;
    m_probeSessionId = retrySeq;
    m_finalOwner = FinalOwner{};
    m_deliverySeq = retrySeq;
    m_deliveryInFlight = true;
    m_ordered->beginSession(retrySeq, m_targets.session());
    const auto submitted = m_ordered->submit(retrySeq, text);
    if (submitted != OrderedDeliveryQueue::SubmitResult::Submitted) {
        m_deliveryInFlight = false;
        m_deliverySeq = 0;
        setError(UI_ERR_DELIVERY_UNKNOWN, localErrorUserText(DeliveryOutcome::OutcomeUnknown),
                 QStringLiteral("retry submit failed"), ErrorAction::Dismiss);
    }
}

void SessionCore::copyCurrentText()
{
    const QString text = m_finalText.trimmed();
    if (text.isEmpty()) {
        return;
    }

    // 复制不进入提交序列，但仍复用同一条回调路径更新 UI 状态。
    const quint64 copySeq = foregroundFinalSeq();
    m_deliverySeq = copySeq;
    m_deliveryInFlight = true;
    QPointer<SessionCore> self(this);
    m_delivery->copy(text, [self, copySeq](const DeliveryResult &result) {
        if (self) {
            self->handleDelivery(copySeq, result);
        }
    });
}

void SessionCore::dismissError()
{
    if (m_state != SessionState::Error) {
        return;
    }
    // 失败/超时后 ASR 可能还停在上一任务里，直接 begin 会拿 1003。
    // 先进入 Cancelling，由 idle 快照或 2 s 兜底确认旧任务收尾。
    clearError();
    invalidateTarget();
    m_deliveryInFlight = false;
    beginCancelTransition(QStringLiteral("dismissed"));
}

void SessionCore::resetTimingState()
{
    m_endStarted = false;
    m_provisionalTimer.stop();
    m_provisionalState.deactivate();
    m_provisionalState.clearRetry();
    m_provisionalState.clearReleasePending();
}

void SessionCore::beginCancelTransition(const QString &outcome)
{
    if (m_state == SessionState::Cancelling) {
        return;
    }
    // 先把终局写出去：resetTimingState 会清掉 hold/first_partial 这些计时，
    // 清完再打点就只剩 -1 了。
    emitSessionTerminal(outcome);
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_armingTimer.stop();
    if (m_ordered && m_probeSessionId > 0) {
        m_ordered->resolve(m_probeSessionId);
    }
    resetTimingState();
    m_rapidSession = false;
    if (m_pendingStart == PendingStart::SplitWaitSlot) {
        m_pendingStart = PendingStart::AfterCancel;
    }
    m_shortDiscard = false;
    m_sessionActive = false;
    setState(SessionState::Cancelling);
    m_cancelTimer.start();
    if (m_backend) {
        m_backend->cancel();
    }
}

void SessionCore::finishCancel()
{
    if (m_state != SessionState::Cancelling) {
        return;
    }
    m_cancelTimer.stop();
    resetTimingState();
    m_rapidSession = false;
    if (m_pendingStart == PendingStart::SplitWaitSlot) {
        m_pendingStart = PendingStart::AfterCancel;
    }
    m_shortDiscard = false;
    setState(SessionState::Idle);
    settleAndMaybeRestart();
}

void SessionCore::settleAndMaybeRestart()
{
    if (m_state != SessionState::Idle || m_sessionActive) {
        return;
    }
    if (m_pendingStart != PendingStart::None && (m_keyDown || m_pendingReleased)) {
        const bool released = !m_keyDown && m_pendingReleased;
        // pending 必须原样交给 startSession：SplitWaitSlot 携带 rapid 意图。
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

void SessionCore::clearRestartPending()
{
    m_pendingStart = PendingStart::None;
    m_pendingReleased = false;
    m_splitWaitTimer.stop();
    if (m_backend) {
        m_backend->discardPrearm();
    }
}

void SessionCore::onCancelTimeout()
{
    // 后端没回 idle 也不能永远卡在 Cancelling；2 s 后放行。
    finishCancel();
}

void SessionCore::onSnapshotJson(const QString &json)
{
    QString parseError;
    const SnapshotFrame frame = decodeSnapshotJson(json, &parseError);
    if (!frame.valid) {
        onBackendError(1010, QStringLiteral("快照 JSON 解析失败: %1").arg(parseError));
        return;
    }
    applySnapshot(frame);
}

void SessionCore::onBackendError(int code, const QString &detail)
{
    if (code == 0) {
        return;
    }
    if (m_state == SessionState::Cancelling) {
        return;
    }
    failSession(code, errorUserText(code), detail, actionForErrorCode(code));
}

void SessionCore::onUiTick()
{
    if (m_state != SessionState::Arming && m_state != SessionState::Recording) {
        m_uiTimer.stop();
        return;
    }

    m_elapsedMs += 100;
    publishUiState();

    if (m_elapsedMs >= 300000) {
        if (!m_finalText.trimmed().isEmpty()) {
            // 长口述触到硬上限时，已完成文本仍然有效。先走正常收尾交付，
            // 再取消后端；finishSession 会把 sessionActive 置 false，随后
            // cancel 带回的 failed/idle 快照不会把状态重新拉回 Error。
            clearRestartPending();
            finishSession();
            if (m_backend) {
                m_backend->cancel();
            }
            emit notice(QStringLiteral("已达到 300 秒上限，已交付此前完成的文本"));
            QJsonObject ev;
            ev.insert(QStringLiteral("evt"), QStringLiteral("wall_clock_graceful"));
            ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
            ev.insert(QStringLiteral("final_chars"), m_finalText.trimmed().size());
            probeEvent(ev);
            return;
        }
        failSession(1013, errorUserText(1013), QStringLiteral("300 s 墙钟上限"),
                    ErrorAction::Dismiss);
    }
}

void SessionCore::onProvisionalTick()
{
    if (!m_sessionActive || !m_provisionalState.active() || !m_backend) {
        m_provisionalTimer.stop();
        return;
    }
    const int onset = m_backend->provisionalVoiceOnsetMs();
    if (onset < 0) {
        return;
    }
    m_provisionalState.markVoice(onset);
    const int rc = m_backend->commitProvisional();
    if (rc == 0) {
        m_provisionalState.commit();
        m_provisionalTimer.stop();
        m_armingTimer.start();
        setState(SessionState::Recording);
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("provisional_commit_ui")},
            {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
            {QStringLiteral("onset_ms"), onset},
            {QStringLiteral("hold_ms"),
             static_cast<double>(monotonicMs() - static_cast<quint64>(m_sessionPressMonoMs))},
        });
        // release 时 commit 正忙：提交成功后立刻补走松手收尾，不能停在 Recording。
        if (m_provisionalState.releasePending()) {
            const qint64 releaseMono = m_provisionalState.releaseMonoMs();
            m_provisionalState.clearReleasePending();
            onHotkeyReleasedAt(static_cast<quint64>(releaseMono));
        }
        return;
    }
    // 1003 是“当前不可提交”，可能刚好撞上旧任务收尾；后端在此返回前不做任何
    // 收尾，保持 provisional/ring/defer 原样。下一拍重试；超过窗口才升级 Error。
    if (rc == 1003) {
        const qint64 now = static_cast<qint64>(monotonicMs());
        m_provisionalState.beginRetry(now);
        if (m_provisionalState.retryExpired(now, kProvisionalRetryWindowMs)) {
            m_provisionalState.deactivate();
            m_provisionalTimer.stop();
            m_provisionalState.clearRetry();
            m_provisionalState.clearReleasePending();
            failSession(rc, errorUserText(rc),
                        QStringLiteral("commitProvisional rc=%1 after retry window").arg(rc),
                        actionForErrorCode(rc));
            return;
        }
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("provisional_commit_busy")},
            {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
            {QStringLiteral("rc"), rc},
            {QStringLiteral("onset_ms"), onset},
            {QStringLiteral("retry_ms"),
             static_cast<double>(now - m_provisionalState.retryStartMonoMs())},
        });
        return;
    }
    m_provisionalState.commit();
    m_provisionalTimer.stop();
    m_provisionalState.clearReleasePending();
    failSession(rc, errorUserText(rc),
                QStringLiteral("commitProvisional rc=%1").arg(rc),
                actionForErrorCode(rc));
}

bool SessionCore::commitProvisionalIfNeeded()
{
    if (!m_provisionalState.active() || !m_backend) {
        return m_provisionalState.hadVoice();
    }
    const int onset = m_backend->provisionalVoiceOnsetMs();
    if (onset >= 0) {
        m_provisionalState.markVoice(onset);
    }
    if (!m_provisionalState.hadVoice()) {
        return false;
    }
    const int rc = m_backend->commitProvisional();
    if (rc == 1003) {
        // 后端保持 provisional 不变；release 时不能直接判死，交给 tick 继续重试。
        m_provisionalState.beginRetry(static_cast<qint64>(monotonicMs()));
        m_provisionalTimer.start();
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("provisional_commit_busy")},
            {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
            {QStringLiteral("rc"), rc},
            {QStringLiteral("onset_ms"), m_provisionalState.onsetMs()},
            {QStringLiteral("at"), QStringLiteral("release")},
        });
        return true;
    }
    if (rc != 0) {
        m_provisionalState.commit();
        m_provisionalTimer.stop();
        failSession(rc, errorUserText(rc),
                    QStringLiteral("commitProvisional rc=%1").arg(rc),
                    actionForErrorCode(rc));
        return true;
    }
    m_provisionalState.commit();
    m_provisionalTimer.stop();
    m_armingTimer.start();
    setState(SessionState::Recording);
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("provisional_commit_ui")},
        {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
        {QStringLiteral("onset_ms"), m_provisionalState.onsetMs()},
        {QStringLiteral("at"), QStringLiteral("release")},
    });
    return true;
}

void SessionCore::discardProvisionalSession()
{
    if (!m_provisionalState.active()) {
        return;
    }
    m_provisionalState.deactivate();
    m_provisionalTimer.stop();
    m_provisionalState.clearRetry();
    m_provisionalState.clearReleasePending();
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_armingTimer.stop();
    if (m_backend) {
        m_backend->discardProvisional();
    }
    if (m_ordered && m_probeSessionId > 0) {
        m_ordered->resolve(m_probeSessionId);
    }
    // 无语音丢弃同样要有终局：否则日志里只有 provisional_discard_ui，
    // 看不出这次按键最后是怎么收场的。
    emitSessionTerminal(QStringLiteral("no_voice"));
    m_sessionActive = false;
    m_shortDiscard = true;
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("provisional_discard_ui")},
        {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
        {QStringLiteral("hold_ms"),
         static_cast<double>(monotonicMs() - static_cast<quint64>(m_sessionPressMonoMs))},
    });

    // 热备 provisional 没有能量时要恢复旧 target；旧 final 仍可能晚到。
    if (m_targets.restorePreviousOnDiscard()) {
        // 后端 route_back 后，采集已经回到旧槽；旧 final 的正文和队列位置
        // 都归旧 sid。这里只切换 owner，不回退 m_probeSessionId：新会话号
        // 已经 resolve，回退会让它重新参与后续 probe/seq 语义。
        const int tailSlot = m_backend ? m_backend->activeSlot() : -1;
        const quint64 tailSid = m_slotSessionSeq.value(tailSlot, 0);
        if (tailSid > 0) {
            const bool alreadySubmitted =
                m_finalOwner.active && m_finalOwner.sid == tailSid
                && m_finalOwner.submitted;
            m_finalOwner.sid = tailSid;
            m_finalOwner.slot = tailSlot;
            m_finalOwner.active = true;
            m_finalOwner.submitted = alreadySubmitted;
        } else if (m_finalOwner.active) {
            m_finalOwner.slot = tailSlot;
        }
        if (m_ordered && m_finalOwner.sid > 0) {
            m_ordered->setTarget(m_finalOwner.sid, m_targets.session());
        }
        setState(SessionState::Finalizing);
        // 旧任务的 final 还在路上；恢复 UI 轮询才能收口，不能停在 Arming。
        m_uiTimer.start();
        m_finalizeTimer.start();
        return;
    }
    setState(SessionState::Idle);
    settleAndMaybeRestart();
}

void SessionCore::onLeaseTick()
{
    if (m_state != SessionState::Arming && m_state != SessionState::Recording) {
        m_leaseTimer.stop();
        return;
    }
    m_backend->lease();
}

void SessionCore::beginSplit(qint64 eventMonoMs)
{
    if (m_pendingStart == PendingStart::SplitWaitSlot
        || !m_sessionActive || m_state != SessionState::Finalizing) {
        return;
    }
    m_pendingStart = PendingStart::SplitWaitSlot;
    m_pendingReleased = false;
    m_finalizeTimer.stop();
    m_splitPrerollMs = 0;
    qInfo().noquote() << "voice-ui: evt split_start" << eventMonoMs;
    // 自适应 tail 可能在 tail_ms 之前就结束。此时旧段已经没有可叫醒的收尾线程，
    // 不再补一次 end_now，直接按“已结束”走新段；否则会多一条无意义的收尾路径。
    // `isEnding()==false` 既可能是“收尾已完成”，也可能是“旧段还没开始收尾”；
    // 只有后者才必须补 end_now。
    const bool wasEnding = m_backend->isEnding();
    if (wasEnding || !m_endStarted) {
        const int rc = m_backend->endAndStopNow();
        if (rc != 0) {
            m_pendingStart = PendingStart::None;
            m_sessionActive = false;
            setError(rc, errorUserText(rc), QStringLiteral("endAndStopNow rc=%1").arg(rc),
                     actionForErrorCode(rc));
            return;
        }
        if (wasEnding && m_releaseEventMonoMs > 0
            && eventMonoMs > m_releaseEventMonoMs) {
            const qint64 gap = eventMonoMs - m_releaseEventMonoMs;
            m_splitPrerollMs = static_cast<int>(
                std::min<qint64>(gap, m_backend->tailMs()));
            qInfo().noquote() << "voice-ui: evt split_cut_release" << gap
                              << "pre_ms" << m_splitPrerollMs;
        }
    } else {
        // 旧段已经在 tail 窗口内提前结束：新段必须从旧段实际 flush 的终点
        // 接着走，不能从 release 重捞已经进了旧 ASR 的音频。
        if (m_endStarted) {
            m_splitPrerollMs = std::min(m_backend->lastEndPrerollMs(),
                                        m_backend->tailMs());
            qInfo().noquote() << "voice-ui: evt split_old_already_ended" << eventMonoMs
                              << "pre_ms" << m_splitPrerollMs;
        } else {
            qInfo().noquote() << "voice-ui: evt split_old_already_ended" << eventMonoMs;
        }
    }
    // 旧段已在 release 锚点收尾；旧 final 走 deferredFinal。新段 rapid 立刻接管。
    if (m_backend->canStartOverlap()) {
        startSession(true);
    } else {
        m_pendingStart = PendingStart::SplitWaitSlot;
        m_pendingReleased = false;
        // 采集流常开、ring 继续写；这里不再 prearm 一次把读指针推到 press，
        // 否则会绕开 release 锚点。等 ready slot 后用精确 pre 直接 begin。
        m_splitWaitTimer.start();
        qWarning("voice-ui: split waiting for ready slot");
    }
}

void SessionCore::discardRapidSession()
{
    if (!m_sessionActive || m_shortDiscard) {
        return;
    }
    ++m_probeDiscardCount;
    {
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("rapid_discard"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
        ev.insert(QStringLiteral("hold_ms"),
                 static_cast<double>(monotonicMs() - static_cast<quint64>(m_sessionPressMonoMs)));
        ev.insert(QStringLiteral("slot"), m_backend ? m_backend->activeSlot() : -1);
        probeEvent(ev);
    }
    // 先收终局：此时 m_sessionActive 仍为真，sid 归当前会话而不是旧 tail。
    emitSessionTerminal(QStringLiteral("rapid"));
    m_shortDiscard = true;
    m_sessionActive = false;
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_armingTimer.stop();
    if (m_ordered && m_probeSessionId > 0) {
        m_ordered->resolve(m_probeSessionId);
    }
    m_endStarted = false;
    setState(SessionState::Cancelling);
    m_cancelTimer.start();
    if (m_backend) {
        m_backend->discardActive();
    }
}

void SessionCore::onFinalizeTimeout()
{
    if (m_state == SessionState::Finalizing) {
        failSession(UI_ERR_FINALIZE_TIMEOUT, QStringLiteral("没等到最终结果"),
                    QStringLiteral("finishing timeout > 6.0 s"), ErrorAction::Dismiss);
    }
}

void SessionCore::setArmingTimeoutMs(int ms)
{
    m_armingTimer.setInterval(ms > 0 ? ms : 8000);
}

void SessionCore::onArmingTimeout()
{
    if (!m_sessionActive || m_state != SessionState::Arming) {
        return;
    }
    failSession(1012, errorUserText(1012),
                QStringLiteral("%1 ms 内没有进入 streaming").arg(m_armingTimer.interval()),
                actionForErrorCode(1012));
}

void SessionCore::setState(SessionState state)
{
    if (m_state == state) {
        return;
    }
    m_state = state;
    qInfo().noquote() << "voice-ui: state" << stateName(state)
                      << QDateTime::currentMSecsSinceEpoch();
    // Arming 阶段采集已经启动，电平条应立刻跟随真实麦克风，
    // 不能等第一次 streaming 状态才亮；否则前 50–150 ms 是死界面。
    if (state == SessionState::Arming || state == SessionState::Recording) {
        m_levelTimer.start();
    } else {
        m_levelTimer.stop();
        if (m_visualLevel != 0.0) {
            m_visualLevel = 0.0;
            m_lastEmittedLevel = 0.0;
            emit levelVisualChanged(0.0);
        }
    }
    publishUiState();
}

void SessionCore::clearSessionText()
{
    m_partialText.clear();
    m_finalText.clear();
    m_level = 0;
    m_visualLevel = 0.0;
    m_lastEmittedLevel = 0.0;
    emit levelVisualChanged(0.0);
    m_elapsedMs = 0;
    m_snapshotText.reset();
    m_finished = false;
    publishUiState();
}

void SessionCore::clearError()
{
    if (m_error.code == 0 && m_error.userText.isEmpty() && m_error.detail.isEmpty()) {
        return;
    }
    m_error = UiError{};
    publishUiState();
}

void SessionCore::setError(int code,
                                      const QString &userText,
                                      const QString &detail,
                                      ErrorAction action)
{
    m_error.code = code;
    m_error.userText = userText;
    m_error.detail = detail;
    m_error.action = action;
    if (code == 1003)
        ++m_probeError1003Count;
    {
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("error"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
        ev.insert(QStringLiteral("code"), code);
        ev.insert(QStringLiteral("detail"), detail);
        ev.insert(QStringLiteral("state"), stateName(m_state));
        ev.insert(QStringLiteral("active"), m_sessionActive);
        ev.insert(QStringLiteral("end_started"), m_endStarted);
        ev.insert(QStringLiteral("split_pending"),
                  m_pendingStart == PendingStart::SplitWaitSlot);
        ev.insert(QStringLiteral("slot"), m_backend ? m_backend->activeSlot() : -1);
        probeEvent(ev);
    }
    qWarning().noquote() << "voice-ui: error" << code << detail;
    publishUiState();
    setState(SessionState::Error);
}

void SessionCore::resolveOpenSessions()
{
    if (!m_ordered) {
        return;
    }
    if (m_probeSessionId > 0) {
        m_ordered->resolve(m_probeSessionId);
    }
    // 当前会话号可能已经被 provisional 丢弃 resolve；旧 final 的队头仍归
    // m_finalOwner。两者不是同一个 seq，失败/取消时必须一起收口。
    if (m_finalOwner.active && m_finalOwner.sid > 0
        && m_finalOwner.sid != m_probeSessionId) {
        m_ordered->resolve(m_finalOwner.sid);
    }
}

quint64 SessionCore::foregroundFinalSeq() const
{
    if (m_finalOwner.active && m_finalOwner.sid > 0 && !m_sessionActive) {
        return m_finalOwner.sid;
    }
    return m_probeSessionId;
}

void SessionCore::failSession(int code,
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
    m_armingTimer.stop();
    resolveOpenSessions();
    // 会话中途失败也必须留终局证据，否则日志里这次按键就凭空消失了。
    emitSessionTerminal(QStringLiteral("failed"));
    resetTimingState();
    m_rapidSession = false;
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

QJsonObject SessionCore::buildSessionSummary() const
{
    const bool tailDelivery = m_shortDiscard && m_finalOwner.active
        && m_finalOwner.sid > 0 && !m_sessionActive;
    const quint64 ownerSid = tailDelivery ? m_finalOwner.sid : m_probeSessionId;
    const int ownerSlot = tailDelivery && m_finalOwner.slot >= 0
        ? m_finalOwner.slot
        : (m_backend ? m_backend->activeSlot() : -1);
    const qint64 hold = m_sessionPressMonoMs > 0
        ? static_cast<qint64>(monotonicMs()) - m_sessionPressMonoMs : -1;
    QJsonObject ev;
    ev.insert(QStringLiteral("sid"), static_cast<double>(ownerSid));
    ev.insert(QStringLiteral("owner_sid"), static_cast<double>(ownerSid));
    ev.insert(QStringLiteral("current_sid"), static_cast<double>(m_probeSessionId));
    ev.insert(QStringLiteral("tail_owner"), tailDelivery);
    ev.insert(QStringLiteral("hold_ms"), static_cast<double>(hold));
    ev.insert(QStringLiteral("final_chars"), m_finalText.trimmed().size());
    ev.insert(QStringLiteral("partial_chars"), m_partialText.size());
    ev.insert(QStringLiteral("partial_updates"), m_tracePartialUpdates);
    ev.insert(QStringLiteral("first_partial_ms"),
             m_traceFirstPartialMonoMs > 0 && m_sessionPressMonoMs > 0
                 ? static_cast<double>(m_traceFirstPartialMonoMs - m_sessionPressMonoMs)
                 : -1.0);
    ev.insert(QStringLiteral("first_streaming_ms"),
             m_traceFirstStreamingMonoMs > 0 && m_sessionPressMonoMs > 0
                 ? static_cast<double>(m_traceFirstStreamingMonoMs - m_sessionPressMonoMs)
                 : -1.0);
    ev.insert(QStringLiteral("since_press_ms"),
             m_sessionPressMonoMs > 0
                 ? static_cast<double>(static_cast<qint64>(monotonicMs()) - m_sessionPressMonoMs)
                 : -1.0);
    ev.insert(QStringLiteral("since_release_ms"),
             m_probeLastReleaseMonoMs > 0
                 ? static_cast<double>(static_cast<qint64>(monotonicMs()) - m_probeLastReleaseMonoMs)
                 : -1.0);
    ev.insert(QStringLiteral("rapid"), m_rapidSession);
    ev.insert(QStringLiteral("slot"), ownerSlot);
    ev.insert(QStringLiteral("press_total"), static_cast<double>(m_probePressCount));
    ev.insert(QStringLiteral("release_total"), static_cast<double>(m_probeReleaseCount));
    ev.insert(QStringLiteral("discard_total"), static_cast<double>(m_probeDiscardCount));
    ev.insert(QStringLiteral("err1003_total"), static_cast<double>(m_probeError1003Count));
    ev.insert(QStringLiteral("deferred_drop_total"), static_cast<double>(m_probeDeferredDropCount));
    return ev;
}

void SessionCore::emitSessionTerminal(const QString &outcome)
{
    if (m_terminalEmitted) {
        return;
    }
    m_terminalEmitted = true;
    QJsonObject ev = buildSessionSummary();
    ev.insert(QStringLiteral("evt"), QStringLiteral("session_end"));
    ev.insert(QStringLiteral("outcome"), outcome);
    probeEvent(ev);
    detail::appendSessionTrace(ev);

    // 取消/失焦/放弃/失败这类终局：addon 会先清 m_pressed，随后松键按设计不再
    // 上报 release。这次的按下属于正常收口，补记为隐式配对，不能让累计差值
    // 把之后每一场 completed 会话都打成 pairing_warn。
    if (outcome != QLatin1String("completed") && m_probeUnpairedPress > 0) {
        m_probeImplicitReleases += m_probeUnpairedPress;
        m_probeUnpairedPress = 0;
    }

    // 不变量自检：normal 完成的会话必须由松键收尾；这里仍有未配对的按下，
    // 才说明 press/release 在链路某处真的丢了。只看未配对计数，不看累计总数。
    if (m_probeUnpairedPress > 0) {
        QJsonObject warn;
        warn.insert(QStringLiteral("evt"), QStringLiteral("pairing_warn"));
        warn.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
        warn.insert(QStringLiteral("outcome"), outcome);
        warn.insert(QStringLiteral("press_total"), static_cast<double>(m_probePressCount));
        warn.insert(QStringLiteral("release_total"), static_cast<double>(m_probeReleaseCount));
        warn.insert(QStringLiteral("implicit_total"), static_cast<double>(m_probeImplicitReleases));
        warn.insert(QStringLiteral("unpaired"), static_cast<double>(m_probeUnpairedPress));
        // pairing_warn 只进 journal：环形文件只留一条会话一条终局，
        // 否则按行读取的工具会被同一会话的多条记录误导。
        probeEvent(warn);
    }
}

void SessionCore::finishSession()
{
    if (m_finished) {
        return;
    }
    const bool tailDelivery = m_shortDiscard && m_finalOwner.active
        && m_finalOwner.sid > 0 && !m_sessionActive;
    const quint64 ownerSid = tailDelivery ? m_finalOwner.sid : m_probeSessionId;
    m_finished = true;
    if (m_terminalEmitted) {
        // 终局已经在丢弃/取消路径给出，这里只补旧段 tail 的实际交付结果，
        // 让“会话怎么结束的”和“旧段最后出了多少字”都能被查到。
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("session_tail"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(ownerSid));
        ev.insert(QStringLiteral("current_sid"), static_cast<double>(m_probeSessionId));
        ev.insert(QStringLiteral("final_chars"), m_finalText.trimmed().size());
        ev.insert(QStringLiteral("partial_chars"), m_partialText.size());
        ev.insert(QStringLiteral("tail_owner"), tailDelivery);
        probeEvent(ev);
    } else {
        emitSessionTerminal(m_state == SessionState::Error
                                ? QStringLiteral("failed")
                                : QStringLiteral("completed"));
    }
    m_sessionActive = false;
    m_rapidSession = false;
    // SplitWaitSlot 本身已经携带 rapid 意图，不需要再复制一份。
    m_shortDiscard = false;
    resetTimingState();
    m_uiTimer.stop();
    m_leaseTimer.stop();
    m_finalizeTimer.stop();
    m_armingTimer.stop();

    if (m_finalText.trimmed().isEmpty()) {
        if (m_ordered && ownerSid > 0) {
            m_ordered->resolve(ownerSid);
        }
        if (m_finalOwner.active && m_finalOwner.sid == ownerSid) {
            if (m_finalOwner.slot >= 0) {
                m_slotSessionSeq.remove(m_finalOwner.slot);
            }
            m_finalOwner.submitted = true;
            m_finalOwner = FinalOwner{};
        }
        m_deliveryOutcome = QStringLiteral("None");
        m_deliveryDetail = QStringLiteral("没有识别到文本");
        publishUiState();
        setState(SessionState::Idle);
        emit deliveryEvent(m_deliveryOutcome, m_deliveryDetail);
        if (m_pendingStart == PendingStart::None) {
            invalidateTarget();
        }
        settleAndMaybeRestart();
        return;
    }

    deliverFinal(ownerSid);
}

} // namespace voice::ui
