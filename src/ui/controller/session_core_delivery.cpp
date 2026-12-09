#include "session_core.h"

#include "deferred_delivery_queue.h"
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
    if (m_deliveryInFlight) {
        return;
    }
    m_deliveryInFlight = true;
    const QString text = m_finalText.trimmed();
    m_traceDeliverySentMonoMs = static_cast<qint64>(monotonicMs());
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("delivery_sent")},
        {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
        {QStringLiteral("since_press_ms"),
         m_sessionPressMonoMs > 0
             ? static_cast<double>(m_traceDeliverySentMonoMs - m_sessionPressMonoMs)
             : -1.0},
        {QStringLiteral("since_release_ms"),
         m_probeLastReleaseMonoMs > 0
             ? static_cast<double>(m_traceDeliverySentMonoMs - m_probeLastReleaseMonoMs)
             : -1.0},
        {QStringLiteral("text_chars"), text.size()},
        {QStringLiteral("state"), stateName(m_state)},
    });
    QPointer<SessionCore> self(this);
    m_delivery->deliver(text, m_sessionTarget, [self](const DeliveryResult &result) {
        if (self) {
            self->handleDelivery(result);
        }
    });
}

void SessionCore::handleDelivery(const DeliveryResult &result)
{
    m_deliveryInFlight = false;
    m_lastDelivery = result;
    m_deliveryOutcome = outcomeName(result.outcome);
    m_deliveryDetail = result.detail;
    {
        const qint64 now = static_cast<qint64>(monotonicMs());
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("delivery_ack")},
            {QStringLiteral("sid"), static_cast<double>(m_probeSessionId)},
            {QStringLiteral("outcome"), m_deliveryOutcome},
            {QStringLiteral("latency_ms"),
             m_traceDeliverySentMonoMs > 0
                 ? static_cast<double>(now - m_traceDeliverySentMonoMs)
                 : -1.0},
            {QStringLiteral("since_press_ms"),
             m_sessionPressMonoMs > 0
                 ? static_cast<double>(now - m_sessionPressMonoMs)
                 : -1.0},
            {QStringLiteral("since_release_ms"),
             m_probeLastReleaseMonoMs > 0
                 ? static_cast<double>(now - m_probeLastReleaseMonoMs)
                 : -1.0},
        });
    }
    qInfo().noquote() << "voice-ui: delivery" << m_deliveryOutcome << m_deliveryDetail;
    publishUiState();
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


void SessionCore::onDeferredFinal(int slot, const QString &text)
{
    if (!m_deferred) {
        return;
    }
    const int droppedBefore = m_deferred->droppedCount();
    switch (m_deferred->submit(slot, text)) {
    case DeferredDeliveryQueue::SubmitResult::Submitted:
        qInfo().noquote() << "voice-ui: evt deferred_deliver"
                          << QDateTime::currentMSecsSinceEpoch();
        break;
    case DeferredDeliveryQueue::SubmitResult::MissingTarget:
        ++m_probeDeferredDropCount;
        {
            QJsonObject ev;
            ev.insert(QStringLiteral("evt"), QStringLiteral("deferred_drop"));
            ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
            ev.insert(QStringLiteral("slot"), slot);
            ev.insert(QStringLiteral("text_chars"), text.trimmed().size());
            ev.insert(QStringLiteral("target_valid"), m_sessionTarget.isValid());
            ev.insert(QStringLiteral("state"), stateName(m_state));
            ev.insert(QStringLiteral("deferred_drop_total"),
                     static_cast<double>(m_probeDeferredDropCount));
            probeEvent(ev);
        }
        qWarning("voice-ui: unexpected deferred final dropped slot=%d", slot);
        break;
    case DeferredDeliveryQueue::SubmitResult::EmptyText:
        break;
    }

    const int droppedAfter = m_deferred->droppedCount();
    if (droppedAfter > droppedBefore) {
        const int delta = droppedAfter - droppedBefore;
        m_probeDeferredDropCount += delta;
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("deferred_overflow"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(m_probeSessionId));
        ev.insert(QStringLiteral("dropped_delta"), delta);
        ev.insert(QStringLiteral("pending"), m_deferred->pendingCount());
        ev.insert(QStringLiteral("deferred_drop_total"),
                  static_cast<double>(m_probeDeferredDropCount));
        probeEvent(ev);
        qWarning("voice-ui: deferred queue overflow dropped %d oldest item(s)", delta);
    }
}

void SessionCore::clearDeferred()
{
    if (m_deferred) {
        // 不清 busy：已在途的旧 commit 仍会回调；提前清掉会让下一次热切换
        // 在旧 commit 未落地时又发一笔，造成串序。
        m_deferred->clearPending();
    }
}

void SessionCore::invalidateTarget()
{
    m_target.invalidate();
    publishUiState();
}


} // namespace voice::ui
