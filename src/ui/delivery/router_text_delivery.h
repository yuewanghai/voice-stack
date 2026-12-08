#ifndef VOICE_UI_ROUTER_TEXT_DELIVERY_H
#define VOICE_UI_ROUTER_TEXT_DELIVERY_H

#include "delivery_router.h"
#include "text_delivery.h"

#include <memory>

namespace voice::ui {

/**
 * UI 侧适配：把 voice::delivery::DeliveryRouter 接回 TextDelivery 接口。
 *
 * Router 本身不依赖 UI；本类只做 TargetTicket ↔ TargetLease、Result ↔
 * DeliveryResult 的转换，并持有 GUI 线程上的 router。
 */
class RouterTextDelivery : public TextDelivery {
    Q_OBJECT
public:
    explicit RouterTextDelivery(QObject *parent = nullptr);
    ~RouterTextDelivery() override;

    void addSink(std::shared_ptr<voice::delivery::DeliverySink> sink);
    voice::delivery::DeliveryRouter *router() const { return m_router.get(); }

    void deliver(const QString &text,
                 const TargetTicket &ticket,
                 DeliveryCallback callback) override;
    void copy(const QString &text, DeliveryCallback callback) override;
    QString name() const override { return QStringLiteral("RouterTextDelivery"); }

private:
    static voice::delivery::TargetLease toLease(const TargetTicket &ticket);
    static DeliveryResult toUiResult(const voice::delivery::Result &result);

    std::unique_ptr<voice::delivery::DeliveryRouter> m_router;
};

} // namespace voice::ui

#endif // VOICE_UI_ROUTER_TEXT_DELIVERY_H
