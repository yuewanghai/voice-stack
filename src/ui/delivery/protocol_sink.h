#ifndef VOICE_UI_PROTOCOL_SINK_H
#define VOICE_UI_PROTOCOL_SINK_H

#include "delivery_types.h"
#include "text_delivery.h"

#include <QPointer>

namespace voice::ui {

/**
 * 把现有 TextDelivery（当前是 BrokerTextDelivery）包成 ProtocolSink。
 *
 * 仍然只负责协议提交；broker 未连接、ticket 失效、commit 超时都由现有
 * BrokerTextDelivery 返回对应 outcome，再由 core 决定是否降级。
 */
class ProtocolSink : public voice::delivery::DeliverySink {
public:
    explicit ProtocolSink(TextDelivery *delivery);

    voice::delivery::SinkRole role() const override
    {
        return voice::delivery::SinkRole::Protocol;
    }
    QString name() const override { return QStringLiteral("ProtocolSink"); }
    bool isAvailable() const override;

    bool requiresLiveTarget() const override { return true; }
    bool requiresEditableTarget() const override { return true; }
    int timeoutMs() const override { return 900; }
    voice::delivery::Outcome timeoutOutcome() const override
    {
        return voice::delivery::Outcome::OutcomeUnknown;
    }

    void deliver(const QString &text,
                 const voice::delivery::TargetLease &lease,
                 voice::delivery::DeliveryCallback callback) override;

private:
    QPointer<TextDelivery> m_delivery;
};

} // namespace voice::ui

#endif // VOICE_UI_PROTOCOL_SINK_H
