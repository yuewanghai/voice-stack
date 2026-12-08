#include "protocol_sink.h"

namespace voice::ui {

namespace {

voice::delivery::Outcome toDeliveryOutcome(DeliveryOutcome outcome)
{
    switch (outcome) {
    case DeliveryOutcome::None:
        return voice::delivery::Outcome::None;
    case DeliveryOutcome::Inserted:
        return voice::delivery::Outcome::Inserted;
    case DeliveryOutcome::CopiedFallback:
        return voice::delivery::Outcome::CopiedFallback;
    case DeliveryOutcome::TargetUnavailable:
        return voice::delivery::Outcome::TargetUnavailable;
    case DeliveryOutcome::SensitiveBlocked:
        return voice::delivery::Outcome::SensitiveBlocked;
    case DeliveryOutcome::Unsupported:
        return voice::delivery::Outcome::Unsupported;
    case DeliveryOutcome::OutcomeUnknown:
        return voice::delivery::Outcome::OutcomeUnknown;
    }
    return voice::delivery::Outcome::Unsupported;
}

voice::delivery::Result toDeliveryResult(const DeliveryResult &result)
{
    voice::delivery::Result out;
    out.outcome = toDeliveryOutcome(result.outcome);
    out.detail = result.detail;
    out.text = result.text;
    out.retryable = result.retryable;
    out.autoCopyAllowed = result.autoCopyAllowed;
    return out;
}

TargetTicket toTicket(const voice::delivery::TargetLease &lease)
{
    TargetTicket ticket;
    ticket.ticketId = lease.leaseId;
    ticket.appId = lease.appId;
    ticket.pid = lease.pid;
    ticket.windowId = lease.windowId;
    ticket.focusEpoch = lease.focusEpoch;
    ticket.sensitive = lease.sensitive;
    ticket.createdAt = lease.capturedAt;
    ticket.expiresAt = lease.expiresAt;
    return ticket;
}

} // namespace

ProtocolSink::ProtocolSink(TextDelivery *delivery)
    : m_delivery(delivery)
{
}

bool ProtocolSink::isAvailable() const
{
    return !m_delivery.isNull();
}

void ProtocolSink::deliver(const QString &text,
                           const voice::delivery::TargetLease &lease,
                           voice::delivery::DeliveryCallback callback)
{
    if (!callback) {
        return;
    }
    if (m_delivery.isNull()) {
        voice::delivery::Result result;
        result.outcome = voice::delivery::Outcome::TargetUnavailable;
        result.detail = QStringLiteral("协议后端已销毁");
        result.text = text;
        callback(result);
        return;
    }

    m_delivery->deliver(text, toTicket(lease),
                        [callback](const DeliveryResult &result) {
                            callback(toDeliveryResult(result));
                        });
}

} // namespace voice::ui
