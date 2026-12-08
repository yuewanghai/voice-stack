#include "atspi_sink.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QRunnable>
#include <QThreadPool>

#include <functional>

namespace voice::delivery::atspi {

namespace {

Result makeResult(Outcome outcome, const QString &detail, const QString &text)
{
    Result result;
    result.outcome = outcome;
    result.detail = detail;
    result.text = text;
    result.retryable = outcome == Outcome::TargetUnavailable;
    result.autoCopyAllowed = outcome != Outcome::SensitiveBlocked
                             && outcome != Outcome::OutcomeUnknown;
    return result;
}

class BridgeTask : public QRunnable {
public:
    explicit BridgeTask(std::function<void()> fn)
        : m_fn(std::move(fn))
    {
    }

    void run() override
    {
        if (m_fn) {
            m_fn();
        }
    }

private:
    std::function<void()> m_fn;
};

} // namespace

AtspiSink::AtspiSink(std::shared_ptr<AtspiBridge> bridge, QObject *dispatcher)
    : m_bridge(std::move(bridge))
    , m_dispatcher(dispatcher ? dispatcher : QCoreApplication::instance())
{
    if (!m_bridge) {
        m_bridge = makeLibAtspiBridge();
    }
}

bool AtspiSink::isAvailable() const
{
    return m_bridge && m_bridge->isAvailable();
}

void AtspiSink::deliver(const QString &text,
                        const TargetLease &lease,
                        DeliveryCallback callback)
{
    if (!callback) {
        return;
    }
    if (lease.sensitive) {
        callback(makeResult(Outcome::SensitiveBlocked,
                            QStringLiteral("敏感输入框"), text));
        return;
    }
    if (lease.pid <= 0) {
        callback(makeResult(Outcome::TargetUnavailable,
                            QStringLiteral("缺少目标 pid，拒绝盲写"), text));
        return;
    }
    if (!m_bridge || !m_bridge->isAvailable()) {
        callback(makeResult(Outcome::TargetUnavailable,
                            QStringLiteral("AT-SPI 不可用"), text));
        return;
    }

    QPointer<QObject> dispatcher = m_dispatcher;
    if (!dispatcher) {
        callback(makeResult(Outcome::Unsupported,
                            QStringLiteral("AT-SPI 回调线程不可用"), text));
        return;
    }

    auto bridge = m_bridge;
    auto result = std::make_shared<Result>(
        makeResult(Outcome::OutcomeUnknown,
                   QStringLiteral("AT-SPI 任务未返回"), text));

    QThreadPool::globalInstance()->start(new BridgeTask(
        [bridge, text, lease, result, dispatcher, callback]() {
            *result = bridge->insertText(text, lease);
            if (!dispatcher) {
                return;
            }
            QMetaObject::invokeMethod(
                dispatcher.data(),
                [callback, result]() { callback(*result); },
                Qt::QueuedConnection);
        }));
}

} // namespace voice::delivery::atspi
