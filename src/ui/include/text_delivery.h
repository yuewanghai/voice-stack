#ifndef VOICE_UI_TEXT_DELIVERY_H
#define VOICE_UI_TEXT_DELIVERY_H

#include "ui_contract.h"

#include <QObject>
#include <QString>

#include <functional>

namespace voice::ui {

/**
 * 文本交付边界。
 *
 * 真实实现是 DeliveryRouter：ProtocolSink → AtspiSink → CompositorSink → ClipboardSink。
 * 5.0 UI 骨架先提供 MockTextDelivery，用于验证 UI 的结果分型和动作，不实现真实上屏。
 */
class TextDelivery : public QObject {
    Q_OBJECT
public:
    explicit TextDelivery(QObject *parent = nullptr) : QObject(parent) {}
    ~TextDelivery() override = default;

    using DeliveryCallback = std::function<void(const DeliveryResult &)>;

    /**
     * 异步交付。实现必须在有限时间内调用 callback 恰好一次：
     * 成功、失败、超时都要有结果；Controller 依赖它离开 Finalizing/Error。
     */
    virtual void deliver(const QString &text,
                         const TargetTicket &ticket,
                         DeliveryCallback callback) = 0;
    virtual void copy(const QString &text, DeliveryCallback callback) = 0;
    virtual QString name() const = 0;
};

} // namespace voice::ui

#endif // VOICE_UI_TEXT_DELIVERY_H
