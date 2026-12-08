#ifndef VOICE_DELIVERY_COMPOSITOR_SINK_H
#define VOICE_DELIVERY_COMPOSITOR_SINK_H

#include "compositor_backend.h"
#include "delivery_types.h"

#include <QPointer>

#include <memory>

class QObject;

namespace voice::delivery::compositor {

/**
 * CompositorSink：最后的“直接打字”路径。
 *
 * 只在显式开启、X11 + xdotool、目标 window id 明确、纯 ASCII 时尝试；
 * 不满足条件就返回 TargetUnavailable/Unsupported，让 router 继续走剪贴板。
 */
class CompositorSink : public DeliverySink {
public:
    explicit CompositorSink(std::shared_ptr<CompositorBackend> backend = {},
                            QObject *dispatcher = nullptr);

    SinkRole role() const override { return SinkRole::Compositor; }
    QString name() const override { return QStringLiteral("CompositorSink"); }
    bool isAvailable() const override;

    bool requiresLiveTarget() const override { return true; }
    bool requiresEditableTarget() const override { return true; }
    int timeoutMs() const override { return 1500; }
    Outcome timeoutOutcome() const override { return Outcome::OutcomeUnknown; }

    void deliver(const QString &text,
                 const TargetLease &lease,
                 DeliveryCallback callback) override;

private:
    std::shared_ptr<CompositorBackend> m_backend;
    QPointer<QObject> m_dispatcher;
};

} // namespace voice::delivery::compositor

#endif // VOICE_DELIVERY_COMPOSITOR_SINK_H
