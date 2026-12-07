#include "broker_text_delivery.h"

#include "target_broker_server.h"

#include <QClipboard>
#include <QGuiApplication>
#include <QTimer>
#include <QUuid>

namespace voice::ui::broker {

namespace {
constexpr int kCommitTimeoutMs = 800;

DeliveryResult makeResult(DeliveryOutcome outcome, const QString &detail, const QString &text)
{
    DeliveryResult result;
    result.outcome = outcome;
    result.detail = detail;
    result.text = text;
    result.retryable = outcome == DeliveryOutcome::TargetUnavailable;
    result.autoCopyAllowed = outcome != DeliveryOutcome::SensitiveBlocked
                             && outcome != DeliveryOutcome::OutcomeUnknown;
    return result;
}
} // namespace

BrokerTextDelivery::BrokerTextDelivery(TargetBrokerServer *server, QObject *parent)
    : TextDelivery(parent)
    , m_server(server)
{
    if (m_server) {
        connect(m_server, &TargetBrokerServer::commitResult,
                this, [this](const QString &requestId, DeliveryOutcome outcome, const QString &detail) {
                    finish(requestId, outcome, detail);
                });
    }
}

void BrokerTextDelivery::deliver(const QString &text,
                                 const TargetTicket &ticket,
                                 DeliveryCallback callback)
{
    if (ticket.sensitive) {
        callback(makeResult(DeliveryOutcome::SensitiveBlocked, QStringLiteral("敏感输入框"), text));
        return;
    }
    if (!ticket.isValid()) {
        callback(makeResult(DeliveryOutcome::TargetUnavailable,
                            QStringLiteral("ticket 缺失或已过期"), text));
        return;
    }
    if (!m_server || !m_server->isConnected()) {
        callback(makeResult(DeliveryOutcome::TargetUnavailable,
                            QStringLiteral("Fcitx5 target broker 未连接"), text));
        return;
    }

    const QString requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_pending.insert(requestId, Pending{callback, text});
    if (!m_server->sendCommit(requestId, ticket.ticketId, ticket.focusEpoch, text)) {
        finish(requestId, DeliveryOutcome::TargetUnavailable,
               QStringLiteral("commit 请求写入失败"));
        return;
    }

    QTimer::singleShot(kCommitTimeoutMs, this, [this, requestId]() {
        finish(requestId, DeliveryOutcome::OutcomeUnknown,
               QStringLiteral("broker 未在 800 ms 内返回 commit 结果"));
    });
}

void BrokerTextDelivery::copy(const QString &text, DeliveryCallback callback)
{
    if (QClipboard *clipboard = QGuiApplication::clipboard()) {
        clipboard->setText(text);
        DeliveryResult result = makeResult(DeliveryOutcome::CopiedFallback,
                                           QStringLiteral("已复制，请粘贴"), text);
        result.autoCopyAllowed = false;
        callback(result);
        return;
    }
    callback(makeResult(DeliveryOutcome::Unsupported,
                        QStringLiteral("系统剪贴板不可用"), text));
}

void BrokerTextDelivery::finish(const QString &requestId,
                                DeliveryOutcome outcome,
                                const QString &detail)
{
    auto it = m_pending.find(requestId);
    if (it == m_pending.end()) {
        return;
    }
    Pending pending = it.value();
    m_pending.erase(it);

    DeliveryResult result = makeResult(outcome, detail, pending.text);
    pending.callback(result);
}

} // namespace voice::ui::broker
