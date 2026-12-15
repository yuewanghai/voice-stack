#include "session_core.h"

#include "probe.h"
#include "ui_contract.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonObject>
#include <QtMath>

namespace voice::ui {

using detail::monotonicMs;
using detail::probeEvent;

void SessionCore::applySnapshot(const SnapshotFrame &frame)
{
    if (!m_snapshotText.acceptSequence(frame.seq)) {
        return;
    }

    const QString asrState = frame.state;
    // Cancelling 是终端过渡态：旧任务的 finishing/streaming 不能把它拉回
    // Finalizing/Recording，更不能把已清掉的文本重新拼回来。
    if (m_state == SessionState::Cancelling) {
        if (asrState == QStringLiteral("idle") || asrState == QStringLiteral("failed")) {
            finishCancel();
        }
        return;
    }

    if (frame.hasLevel && frame.level != m_level) {
        m_level = frame.level;
        publishUiState();
    }

    const SnapshotTextAccumulator::TextChange textChange = m_snapshotText.applyText(frame);
    if (textChange.partialChanged) {
        ++m_tracePartialUpdates;
        if (m_traceFirstPartialMonoMs == 0 && !textChange.partialText.isEmpty()) {
            const qint64 now = static_cast<qint64>(monotonicMs());
            m_traceFirstPartialMonoMs = now;
            qInfo().noquote() << "voice-ui: evt first_partial" << QDateTime::currentMSecsSinceEpoch();
            QJsonObject ev;
            ev.insert(QStringLiteral("evt"), QStringLiteral("first_partial"));
            ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
            ev.insert(QStringLiteral("since_press_ms"),
                     m_sessionPressMonoMs > 0
                         ? static_cast<double>(now - m_sessionPressMonoMs)
                         : -1.0);
            ev.insert(QStringLiteral("partial_chars"), textChange.partialText.size());
            ev.insert(QStringLiteral("state"), stateName(m_state));
            probeEvent(ev);
        }
        m_partialText = textChange.partialText;
        publishUiState();
    }
    if (textChange.finalChanged) {
        m_finalText = textChange.finalText;
        publishUiState();
    }

    const int errorCode = frame.errorCode;
    const QString errorMessage = frame.errorMessage;

    if (asrState == QStringLiteral("starting")) {
        return;
    }
    if (asrState == QStringLiteral("streaming")) {
        m_armingTimer.stop();
        // provisional 路径会在能量起点先把状态推到 Recording，等 ASR 的
        // TaskStarted 快照到达时通常已经不在 Arming 了。若把打点绑在
        // Arming 上，真实链路里 first_streaming 永远是 -1。
        // 这里改成“本会话只记一次”，与当前处于哪个中间态无关。
        if (m_traceFirstStreamingMonoMs == 0 && m_sessionActive) {
            const qint64 now = static_cast<qint64>(monotonicMs());
            m_traceFirstStreamingMonoMs = now;
            qInfo().noquote() << "voice-ui: evt first_streaming"
                              << QDateTime::currentMSecsSinceEpoch();
            QJsonObject ev;
            ev.insert(QStringLiteral("evt"), QStringLiteral("first_streaming"));
            ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
            ev.insert(QStringLiteral("since_press_ms"),
                     m_sessionPressMonoMs > 0
                         ? static_cast<double>(now - m_sessionPressMonoMs)
                         : -1.0);
            probeEvent(ev);
        }
        if (m_state == SessionState::Arming || m_state == SessionState::Recording) {
            setState(SessionState::Recording);
        }
        return;
    }
    if (asrState == QStringLiteral("finishing")) {
        m_leaseTimer.stop();
        m_armingTimer.stop();
        // 只在首次进入 Finalizing 时启动收尾超时。ASR 在收尾期间会持续发
        // `finishing` 心跳；若每帧都 start()，6 s 计时器会被无限重置，
        // 服务端卡住时 UI 永远退不出 Finalizing。
        const bool enteringFinalizing =
            m_state != SessionState::Finalizing && m_state != SessionState::Error;
        if (m_state != SessionState::Error) {
            setState(SessionState::Finalizing);
        }
        if (enteringFinalizing) {
            m_finalizeTimer.start();
        }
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
        if (m_state == SessionState::Finalizing
            || (m_snapshotText.endedSeq() > 0 && !m_sessionActive)) {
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

SessionUiState SessionCore::uiState() const
{
    SessionUiState state;
    state.sessionState = m_state;
    state.state = stateName(m_state);
    state.partialText = m_partialText;
    state.finalText = m_finalText;
    state.level = qRound(m_visualLevel);
    state.elapsedMs = m_elapsedMs;
    state.error = m_error;
    state.errorAction = errorActionName(m_error.action);
    state.deliveryOutcome = m_deliveryOutcome;
    state.deliveryDetail = m_deliveryDetail;
    state.lastDelivery = m_lastDelivery;
    const TargetTicket &target = m_targets.current();
    state.target = target;
    state.targetApp = target.appId;
    state.targetValid = target.isValid();
    return state;
}

void SessionCore::onLevelTick()
{
    if (m_state != SessionState::Arming && m_state != SessionState::Recording) {
        return;
    }
    const qreal target = m_backend ? static_cast<qreal>(m_backend->level()) : 0.0;
    // 快攻击、慢释放：说话时柱子跟得上，停顿不会被瞬间抽空。
    const qreal alpha = target > m_visualLevel ? 0.50 : 0.18;
    m_visualLevel += (target - m_visualLevel) * alpha;
    if (qAbs(target - m_visualLevel) < 0.02) {
        m_visualLevel = target;
    }
    if (qAbs(m_visualLevel - m_lastEmittedLevel) > 0.02) {
        m_lastEmittedLevel = m_visualLevel;
        emit levelVisualChanged(m_visualLevel);
    }
}

void SessionCore::publishUiState()
{
    emit uiStateChanged(uiState());
}

} // namespace voice::ui
