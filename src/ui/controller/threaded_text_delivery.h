#ifndef VOICE_UI_THREADED_TEXT_DELIVERY_H
#define VOICE_UI_THREADED_TEXT_DELIVERY_H

#include "text_delivery.h"

#include <QPointer>

namespace voice::ui {

/**
 * 控制线程 → GUI 线程的交付适配器。
 *
 * SessionCore 在控制线程调用 deliver/copy；真正的 BrokerTextDelivery 仍留在
 * GUI 线程（它依赖 QClipboard / QLocalSocket / QTimer）。本适配器只做两次
 * 队列跳转：调用进 GUI，结果回控制线程。回调保证在适配器所在线程执行。
 */
class ThreadedTextDelivery : public TextDelivery {
    Q_OBJECT
public:
    explicit ThreadedTextDelivery(TextDelivery *target, QObject *parent = nullptr);
    ~ThreadedTextDelivery() override = default;

    void deliver(const QString &text,
                 const TargetTicket &ticket,
                 DeliveryCallback callback) override;
    void copy(const QString &text, DeliveryCallback callback) override;
    QString name() const override;

private:
    QPointer<TextDelivery> m_target;
};

} // namespace voice::ui

#endif // VOICE_UI_THREADED_TEXT_DELIVERY_H
