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

void SessionCore::deliverFinal(quint64 seq)
{
    if (!m_ordered || seq == 0) {
        return;
    }
    if (m_deliverySeq == seq) {
        return;
    }
    if (m_finalOwner.active && m_finalOwner.sid == seq) {
        if (m_finalOwner.submitted) {
            return;
        }
        m_finalOwner.submitted = true;
    }
    const QString text = m_finalText.trimmed();
    m_deliveryInFlight = true;
    m_deliverySeq = seq;
    m_traceDeliverySentMonoMs = static_cast<qint64>(monotonicMs());
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("delivery_queued")},
        {QStringLiteral("sid"), static_cast<double>(seq)},
        {QStringLiteral("current_sid"), static_cast<double>(m_probeSessionId)},
        {QStringLiteral("tail_owner"), m_finalOwner.active && m_finalOwner.sid == seq},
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
        if (submitted == OrderedDeliveryQueue::SubmitResult::Duplicate) {
            // 同一 final 从快照和 deferred 两条路各到一次时，第一次已经占住
            // 队头；第二次是幂等重复，不是交付失败，更不能升级成 Error 3004。
            qWarning("voice-ui: duplicate final ignored sid=%llu slot=%d",
                     static_cast<unsigned long long>(seq), m_finalOwner.slot);
            return;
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
    const bool tailAck = m_finalOwner.active && m_finalOwner.sid == seq;
    // 旧段在 route_back 后交付时，当前探针会话号已经换成被丢弃的新段；
    // 只有此时没有新会话在采集，这条旧 final 才是前台。否则新会话正在录音，
    // 旧 tail 的 ack 不能把它拉回 Idle。
    const bool foreground = seq == m_deliverySeq
        && (seq == m_probeSessionId || !m_sessionActive);
    if (seq == m_deliverySeq) {
        m_deliveryInFlight = false;
        m_deliverySeq = 0;
    }
    if (tailAck) {
        if (m_finalOwner.slot >= 0
            && m_slotSessionSeq.value(m_finalOwner.slot) == m_finalOwner.sid) {
            m_slotSessionSeq.remove(m_finalOwner.slot);
        }
        m_finalOwner = FinalOwner{};
    }

    const qint64 now = static_cast<qint64>(monotonicMs());
    {
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("delivery_ack"));
        ev.insert(QStringLiteral("sid"), static_cast<double>(seq));
        ev.insert(QStringLiteral("foreground"), foreground);
        ev.insert(QStringLiteral("tail_owner"), tailAck);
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
    quint64 seq = m_slotSessionSeq.take(slot);
    if (seq == 0) {
        // 快照路径可能已经把同一段提交掉了；只要 owner 匹配且已提交，
        // 这就是迟到的重复回调，不是未知槽位。
        if (m_finalOwner.active && m_finalOwner.slot == slot
            && m_finalOwner.submitted) {
            return;
        }
        if (m_finalOwner.active && m_finalOwner.slot == slot) {
            seq = m_finalOwner.sid;
        } else {
            ++m_probeDeferredDropCount;
            qWarning("voice-ui: deferred final for unknown slot=%d", slot);
            return;
        }
    }

    const bool ownerMatch = m_finalOwner.active && m_finalOwner.sid == seq;
    if (ownerMatch && m_finalOwner.submitted) {
        return;
    }
    // 只有“当前没有新会话、且刚丢弃了 provisional”的旧段，才由 deferred
    // final 收口 UI。新会话正在录音时，旧段只能后台提交，不能打断当前状态。
    const bool ownerForeground = ownerMatch && !m_sessionActive && m_shortDiscard;

    const QString normalized = applySentenceSeparator(text, m_sentenceSeparator);
    if (ownerForeground) {
        // deferredFinal 是旧槽的权威正文。覆盖 UI 累加器，避免把 route_back
        // 过程中的半帧文本当成最终结果；空文本也走 finishSession 的空收口。
        m_finalText = normalized;
        m_partialText.clear();
        finishSession();
        return;
    }

    if (text.trimmed().isEmpty()) {
        if (ownerMatch) {
            m_finalOwner.submitted = true;
        }
        m_ordered->resolve(seq);
        qInfo().noquote() << "voice-ui: evt deferred_resolve" << seq
                          << "slot" << slot;
        return;
    }

    if (ownerMatch) {
        m_finalOwner.submitted = true;
    }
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
    // 离开当前 owner 生命周期后，旧槽映射没有继续存在的意义；不清会在下一次
    // 同槽复用时把 deferredFinal 误认成上一轮。
    m_slotSessionSeq.clear();
    m_finalOwner = FinalOwner{};
}

void SessionCore::invalidateTarget()
{
    m_targets.invalidateCurrent();
    publishUiState();
}

} // namespace voice::ui
