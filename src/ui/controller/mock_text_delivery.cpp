#include "mock_text_delivery.h"

namespace voice::ui {

MockTextDelivery::MockTextDelivery(QObject *parent)
    : TextDelivery(parent)
{
}

DeliveryResult MockTextDelivery::deliver(const QString &text, const TargetTicket &ticket)
{
    ++m_deliverCalls;
    m_lastText = text;
    m_lastAppId = ticket.appId;

    DeliveryResult r;
    r.text = text;

    if (ticket.sensitive) {
        r.outcome = DeliveryOutcome::SensitiveBlocked;
        r.detail = QStringLiteral("敏感输入框");
        return r;
    }
    if (!ticket.isValid()) {
        r.outcome = DeliveryOutcome::TargetUnavailable;
        r.detail = QStringLiteral("ticket 缺失或已过期");
        r.retryable = true;
        r.autoCopyAllowed = true;
        return r;
    }
    if (m_forceOutcome != DeliveryOutcome::None) {
        r.outcome = m_forceOutcome;
        r.detail = QStringLiteral("测试强制结果");
        r.retryable = (m_forceOutcome == DeliveryOutcome::TargetUnavailable);
        r.autoCopyAllowed = (m_forceOutcome != DeliveryOutcome::SensitiveBlocked
                             && m_forceOutcome != DeliveryOutcome::OutcomeUnknown);
        return r;
    }

    r.outcome = DeliveryOutcome::Inserted;
    r.detail = QStringLiteral("已写入 %1").arg(ticket.appId);
    return r;
}

DeliveryResult MockTextDelivery::copy(const QString &text)
{
    ++m_copyCalls;
    m_lastText = text;
    DeliveryResult r;
    r.outcome = DeliveryOutcome::CopiedFallback;
    r.text = text;
    r.detail = QStringLiteral("已复制，请粘贴");
    return r;
}

} // namespace voice::ui
