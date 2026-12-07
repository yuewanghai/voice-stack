#include "mock_text_delivery.h"

namespace voice::ui {

MockTextDelivery::MockTextDelivery(QObject *parent)
    : TextDelivery(parent)
{
}

void MockTextDelivery::deliver(const QString &text,
                               const TargetTicket &ticket,
                               DeliveryCallback callback)
{
    ++m_deliverCalls;
    m_lastText = text;
    m_lastAppId = ticket.appId;

    auto finish = [this, callback](const DeliveryResult &r) {
        if (m_defer) {
            m_pending.append([callback, r]() { callback(r); });
        } else {
            callback(r);
        }
    };

    DeliveryResult r;
    r.text = text;

    if (ticket.sensitive) {
        r.outcome = DeliveryOutcome::SensitiveBlocked;
        r.detail = QStringLiteral("敏感输入框");
        finish(r);
        return;
    }
    if (!ticket.isValid()) {
        r.outcome = DeliveryOutcome::TargetUnavailable;
        r.detail = QStringLiteral("ticket 缺失或已过期");
        r.retryable = true;
        r.autoCopyAllowed = true;
        finish(r);
        return;
    }
    if (m_forceOutcome != DeliveryOutcome::None) {
        r.outcome = m_forceOutcome;
        r.detail = QStringLiteral("测试强制结果");
        r.retryable = (m_forceOutcome == DeliveryOutcome::TargetUnavailable);
        r.autoCopyAllowed = (m_forceOutcome != DeliveryOutcome::SensitiveBlocked
                             && m_forceOutcome != DeliveryOutcome::OutcomeUnknown);
        finish(r);
        return;
    }

    r.outcome = DeliveryOutcome::Inserted;
    r.detail = QStringLiteral("已写入 %1").arg(ticket.appId);
    finish(r);
}

void MockTextDelivery::completeNext()
{
    if (m_pending.isEmpty()) {
        return;
    }
    auto callback = m_pending.takeFirst();
    callback();
}

void MockTextDelivery::copy(const QString &text, DeliveryCallback callback)
{
    ++m_copyCalls;
    m_lastText = text;
    DeliveryResult r;
    r.outcome = DeliveryOutcome::CopiedFallback;
    r.text = text;
    r.detail = QStringLiteral("已复制，请粘贴");
    callback(r);
}

} // namespace voice::ui
