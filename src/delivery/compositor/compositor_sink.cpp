#include "compositor_sink.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QRunnable>
#include <QThreadPool>

#include <functional>

namespace voice::delivery::compositor {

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

class BackendTask : public QRunnable {
public:
    explicit BackendTask(std::function<void()> fn)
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

CompositorSink::CompositorSink(std::shared_ptr<CompositorBackend> backend, QObject *dispatcher)
    : m_backend(std::move(backend))
    , m_dispatcher(dispatcher ? dispatcher : QCoreApplication::instance())
{
    if (!m_backend) {
        m_backend = makeCommandCompositorBackend();
    }
}

bool CompositorSink::isAvailable() const
{
    return m_backend && m_backend->isAvailable();
}

void CompositorSink::deliver(const QString &text,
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
    if (lease.windowId.isEmpty()) {
        callback(makeResult(Outcome::TargetUnavailable,
                            QStringLiteral("缺少目标 window id"), text));
        return;
    }
    if (!m_backend || !m_backend->isAvailable()) {
        callback(makeResult(Outcome::TargetUnavailable,
                            QStringLiteral("合成器注入不可用"), text));
        return;
    }

    QPointer<QObject> dispatcher = m_dispatcher;
    if (!dispatcher) {
        callback(makeResult(Outcome::Unsupported,
                            QStringLiteral("合成器回调线程不可用"), text));
        return;
    }

    auto backend = m_backend;
    auto result = std::make_shared<Result>(
        makeResult(Outcome::OutcomeUnknown, QStringLiteral("合成器任务未返回"), text));

    QThreadPool::globalInstance()->start(new BackendTask(
        [backend, text, lease, result, dispatcher, callback]() {
            *result = backend->insertText(text, lease);
            if (!dispatcher) {
                return;
            }
            QMetaObject::invokeMethod(
                dispatcher.data(),
                [callback, result]() { callback(*result); },
                Qt::QueuedConnection);
        }));
}

} // namespace voice::delivery::compositor
