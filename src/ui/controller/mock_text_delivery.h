#ifndef VOICE_UI_MOCK_TEXT_DELIVERY_H
#define VOICE_UI_MOCK_TEXT_DELIVERY_H

#include "text_delivery.h"

#include <functional>

#include <QVector>

namespace voice::ui {

/**
 * 只验证结果分型，不真正写目标窗口。
 *
 * forceOutcome 用于回放 TargetUnavailable / SensitiveBlocked / Unsupported / OutcomeUnknown；
 * deliverCalls 用于断言“OutcomeUnknown 不自动重试”。
 */
class MockTextDelivery : public TextDelivery {
    Q_OBJECT
public:
    explicit MockTextDelivery(QObject *parent = nullptr);

    void deliver(const QString &text,
                 const TargetTicket &ticket,
                 DeliveryCallback callback) override;
    void copy(const QString &text, DeliveryCallback callback) override;
    QString name() const override { return QStringLiteral("MockTextDelivery"); }

    void setForceOutcome(DeliveryOutcome outcome) { m_forceOutcome = outcome; }
    void clearForceOutcome() { m_forceOutcome = DeliveryOutcome::None; }
    // 延迟回调，用于验证“结果未返回前不允许重复交付”。
    void setDefer(bool defer) { m_defer = defer; }
    void completeNext();
    int deliverCalls() const { return m_deliverCalls; }
    int copyCalls() const { return m_copyCalls; }
    int pendingCalls() const { return m_pending.size(); }
    QString lastText() const { return m_lastText; }
    QString lastAppId() const { return m_lastAppId; }

private:
    DeliveryOutcome m_forceOutcome = DeliveryOutcome::None;
    bool m_defer = false;
    int m_deliverCalls = 0;
    int m_copyCalls = 0;
    QString m_lastText;
    QString m_lastAppId;
    QVector<std::function<void()>> m_pending;
};

} // namespace voice::ui

#endif // VOICE_UI_MOCK_TEXT_DELIVERY_H
