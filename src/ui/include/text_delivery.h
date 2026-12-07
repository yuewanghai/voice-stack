#ifndef VOICE_UI_TEXT_DELIVERY_H
#define VOICE_UI_TEXT_DELIVERY_H

#include "ui_contract.h"

#include <QObject>
#include <QString>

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

    virtual DeliveryResult deliver(const QString &text, const TargetTicket &ticket) = 0;
    virtual DeliveryResult copy(const QString &text) = 0;
    virtual QString name() const = 0;
};

} // namespace voice::ui

#endif // VOICE_UI_TEXT_DELIVERY_H
