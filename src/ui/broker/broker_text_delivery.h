#ifndef VOICE_UI_BROKER_TEXT_DELIVERY_H
#define VOICE_UI_BROKER_TEXT_DELIVERY_H

#include "text_delivery.h"

#include <QHash>
#include <QString>

namespace voice::ui::broker {

class TargetBrokerServer;

/**
 * ProtocolSink：把最终文本交给 Fcitx5 addon，由 addon 调 InputContext::commitString。
 *
 * 只走 broker；broker 未连接或 ticket 失效时显式失败，不自动改投剪贴板或 AT-SPI。
 */
class BrokerTextDelivery : public TextDelivery {
    Q_OBJECT
public:
    explicit BrokerTextDelivery(TargetBrokerServer *server, QObject *parent = nullptr);

    void deliver(const QString &text,
                 const TargetTicket &ticket,
                 DeliveryCallback callback) override;
    void copy(const QString &text, DeliveryCallback callback) override;
    QString name() const override { return QStringLiteral("BrokerTextDelivery"); }

private:
    struct Pending {
        DeliveryCallback callback;
        QString text;
    };

    void finish(const QString &requestId, DeliveryOutcome outcome, const QString &detail);

    TargetBrokerServer *m_server = nullptr;
    QHash<QString, Pending> m_pending;
};

} // namespace voice::ui::broker

#endif // VOICE_UI_BROKER_TEXT_DELIVERY_H
