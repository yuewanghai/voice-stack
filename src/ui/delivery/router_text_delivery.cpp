#include "router_text_delivery.h"

namespace voice::ui {

namespace {

DeliveryOutcome toUiOutcome(voice::delivery::Outcome outcome)
{
    switch (outcome) {
    case voice::delivery::Outcome::None:
        return DeliveryOutcome::None;
    case voice::delivery::Outcome::Inserted:
        return DeliveryOutcome::Inserted;
    case voice::delivery::Outcome::CopiedFallback:
        return DeliveryOutcome::CopiedFallback;
    case voice::delivery::Outcome::TargetUnavailable:
        return DeliveryOutcome::TargetUnavailable;
    case voice::delivery::Outcome::SensitiveBlocked:
        return DeliveryOutcome::SensitiveBlocked;
    case voice::delivery::Outcome::Unsupported:
        return DeliveryOutcome::Unsupported;
    case voice::delivery::Outcome::OutcomeUnknown:
        return DeliveryOutcome::OutcomeUnknown;
    case voice::delivery::Outcome::ClipboardUnavailable:
        return DeliveryOutcome::Unsupported;
    }
    return DeliveryOutcome::Unsupported;
}

} // namespace

RouterTextDelivery::RouterTextDelivery(QObject *parent)
    : TextDelivery(parent)
    , m_router(std::make_unique<voice::delivery::DeliveryRouter>())
{
}

RouterTextDelivery::~RouterTextDelivery() = default;

void RouterTextDelivery::addSink(std::shared_ptr<voice::delivery::DeliverySink> sink)
{
    if (m_router) {
        m_router->addSink(std::move(sink));
    }
}

void RouterTextDelivery::deliver(const QString &text,
                                 const TargetTicket &ticket,
                                 DeliveryCallback callback)
{
    if (!m_router) {
        if (callback) {
            DeliveryResult result;
            result.outcome = DeliveryOutcome::Unsupported;
            result.detail = QStringLiteral("交付路由未初始化");
            result.text = text;
            callback(result);
        }
        return;
    }
    m_router->deliver(text, toLease(ticket),
                      [callback](const voice::delivery::Result &result) {
                          if (callback) {
                              callback(toUiResult(result));
                          }
                      });
}

void RouterTextDelivery::copy(const QString &text, DeliveryCallback callback)
{
    if (!m_router) {
        if (callback) {
            DeliveryResult result;
            result.outcome = DeliveryOutcome::Unsupported;
            result.detail = QStringLiteral("交付路由未初始化");
            result.text = text;
            callback(result);
        }
        return;
    }
    m_router->copy(text, [callback](const voice::delivery::Result &result) {
        if (callback) {
            callback(toUiResult(result));
        }
    });
}

voice::delivery::TargetLease RouterTextDelivery::toLease(const TargetTicket &ticket)
{
    voice::delivery::TargetLease lease;
    lease.leaseId = ticket.ticketId;
    lease.appId = ticket.appId;
    lease.pid = ticket.pid;
    lease.windowId = ticket.windowId;
    lease.focusEpoch = ticket.focusEpoch;
    lease.sensitive = ticket.sensitive;
    lease.capturedAt = ticket.createdAt;
    lease.expiresAt = ticket.expiresAt;
    lease.editable = true;
    return lease;
}

DeliveryResult RouterTextDelivery::toUiResult(const voice::delivery::Result &result)
{
    DeliveryResult out;
    out.outcome = toUiOutcome(result.outcome);
    out.detail = result.detail;
    out.text = result.text;
    out.retryable = result.retryable;
    out.autoCopyAllowed = result.autoCopyAllowed;
    return out;
}

} // namespace voice::ui
