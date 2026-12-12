#include "session_core.h"

#include "ordered_delivery_queue.h"
#include "probe.h"

#include <QDateTime>
#include <QDebug>
#include <QJsonObject>
#include <QPointer>

namespace voice::ui {

using detail::monotonicMs;
using detail::probeEvent;

void SessionCore::deliverFinal()
{
    if (!m_ordered) {
        return;
    }
    const quint64 seq = m_probeSessionId;
    if (m_deliverySeq == seq) {
        return;
    }
    const QString text = m_finalText.trimmed();
    m_deliveryInFlight = true;
    m_deliverySeq = seq;
    m_traceDeliverySentMonoMs = static_cast<qint64>(monotonicMs());
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("delivery_queued")},
        {QStringLiteral("sid"), static_cast<double>(seq)},
        {QStringLiteral("since_press_ms"),
         m_sessionPressMonoMs > 0
             ? static_cast<double>(m_traceDeliverySentMonoMs - m_sessionPressMonoMs)
             : -1.0},
        {QStringLiteral("since_release_ms"),
         m_probeLastReleaseMonoMs > 0
             ? static_cast<double>(m_traceDeliverySentMonoMs - m_probeLastReleaseMonoMs)
             : -1.0},
        {QStringLiteral("text_chars"), text.size()},
        {QStringLiteral("next_seq"), static_cast<double>(m_ordered->nextSeq())},
        {QStringLiteral("pending"), m_ordered->pendingCount()},
        {QStringLiteral("state"), stateName(m_state)},
    });

    const auto submitted = m_ordered->submit(seq, text);
    if (submitted != OrderedDeliveryQueue::SubmitResult::Submitted) {
        if (m_deliverySeq == seq) {
            m_deliveryInFlight = false;
            m_deliverySeq = 0;
        }
        qWarning("voice-ui: ordered submit failed sid=%llu result=%d",
                 static_cast<unsigned long long>(seq), static_cast<int>(submitted));
        // 序号没有登记是内部契约破坏，不能静默丢文本，也不能绕过队列直写。
        setError(UI_ERR_DELIVERY_UNKNOWN,
                 localErrorUserText(DeliveryOutcome::OutcomeUnknown),
                 QStringLiteral("ordered delivery submit failed"),
                 ErrorAction::Dismiss);
    }
}

void SessionCore::handleDelivery(quint64 seq, const DeliveryResult &result)
{
    const bool foreground = seq == m_deliverySeq && seq == m_probeSessionId;
    if (seq == m_deliverySeq) {
        m_deliveryInFlight = false;
        m_deliverySeq = 0;
    }

    const qint64 now = static_cast<qint64>(monotonicMs());
    {
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("delivery_ack"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(seq));
        ev.insert(QStringLiteral("foreground"), foreground);
        ev.insert(QStringLiteral("outcome"), outcomeName(result.outcome));
        ev.insert(QStringLiteral("latency_ms"),
                 m_traceDeliverySentMonoMs > 0 && foreground
                     ? static_cast<double>(now - m_traceDeliverySentMonoMs)
                     : -1.0);
        ev.insert(QStringLiteral("since_press_ms"),
                 foreground && m_sessionPressMonoMs > 0
                     ? static_cast<double>(now - m_sessionPressMonoMs)
                     : -1.0);
        ev.insert(QStringLiteral("since_release_ms"),
                 foreground && m_probeLastReleaseMonoMs > 0
                     ? static_cast<double>(now - m_probeLastReleaseMonoMs)
                     : -1.0);
        probeEvent(ev);
    }

    if (!foreground) {
        // 旧 session 的文本已经按序提交；新会话可能正在录音，不能改写 UI 状态。
        qInfo().noquote() << "voice-ui: evt background_delivery"
                          << seq << outcomeName(result.outcome) << result.detail;
        if (result.outcome != DeliveryOutcome::Inserted
            && result.outcome != DeliveryOutcome::CopiedFallback
            && result.outcome != DeliveryOutcome::None) {
            emit deliveryEvent(QStringLiteral("DeferredFailed"), result.detail);
        }
        return;
    }

    m_lastDelivery = result;
    m_deliveryOutcome = outcomeName(result.outcome);
    m_deliveryDetail = result.detail;
    qInfo().noquote() << "voice-ui: delivery" << m_deliveryOutcome << m_deliveryDetail;
    publishUiState();
    emit deliveryEvent(m_deliveryOutcome, m_deliveryDetail);

    switch (result.outcome) {
    case DeliveryOutcome::Inserted:
    case DeliveryOutcome::CopiedFallback:
        clearError();
        setState(SessionState::Idle);
        if (m_pendingStart == PendingStart::None) {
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
        if (m_pendingStart == PendingStart::None) {
            invalidateTarget();
        }
        settleAndMaybeRestart();
        break;
    }
}

void SessionCore::onOrderedDeferredFinal(int slot, const QString &text)
{
    if (!m_ordered) {
        return;
    }
    const quint64 seq = m_slotSessionSeq.take(slot);
    if (seq == 0) {
        ++m_probeDeferredDropCount;
        qWarning("voice-ui: deferred final for unknown slot=%d", slot);
        return;
    }

    if (text.trimmed().isEmpty()) {
        m_ordered->resolve(seq);
        qInfo().noquote() << "voice-ui: evt deferred_resolve" << seq
                          << "slot" << slot;
        return;
    }

    const QString normalized = applySentenceSeparator(text, m_sentenceSeparator);
    const auto submitted = m_ordered->submit(seq, normalized);
    switch (submitted) {
    case OrderedDeliveryQueue::SubmitResult::Submitted:
        qInfo().noquote() << "voice-ui: evt ordered_deferred"
                          << QDateTime::currentMSecsSinceEpoch()
                          << "sid" << seq << "slot" << slot;
        break;
    case OrderedDeliveryQueue::SubmitResult::UnknownSession:
        ++m_probeDeferredDropCount;
        qWarning("voice-ui: deferred final for unknown sid=%llu slot=%d",
                 static_cast<unsigned long long>(seq), slot);
        break;
    case OrderedDeliveryQueue::SubmitResult::Duplicate:
        qWarning("voice-ui: duplicate deferred final sid=%llu slot=%d",
                 static_cast<unsigned long long>(seq), slot);
        break;
    case OrderedDeliveryQueue::SubmitResult::EmptyText:
        break;
    }

}

void SessionCore::clearDeferred()
{
    if (m_ordered) {
        // 不清在途项：已发出的 commit 不能假装撤回，回调仍会收口。
        m_ordered->clearPending();
    }
}

void SessionCore::invalidateTarget()
{
    m_targets.invalidateCurrent();
    publishUiState();
}

} // namespace voice::ui
