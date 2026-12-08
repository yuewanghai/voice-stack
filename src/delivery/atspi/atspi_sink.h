#ifndef VOICE_DELIVERY_ATSPI_SINK_H
#define VOICE_DELIVERY_ATSPI_SINK_H

#include "atspi_bridge.h"
#include "delivery_types.h"

#include <QPointer>

#include <memory>

class QObject;

namespace voice::delivery::atspi {

/**
 * AtspiSink：在目标进程内找当前 focused + editable 的 accessible，插到光标处。
 *
 * 这是“非 Fcitx5 应用”的第二条路，不是默认路径：
 * - 必须有 pid；只凭全局焦点找不到目标时不写，避免串应用；
 * - 超时按 OutcomeUnknown 处理，不再降级重写，避免重复插入；
 * - 真正调用在线程池里执行，回调排队回 dispatcher 线程。
 */
class AtspiSink : public DeliverySink {
public:
    explicit AtspiSink(std::shared_ptr<AtspiBridge> bridge = {},
                       QObject *dispatcher = nullptr);

    SinkRole role() const override { return SinkRole::Atspi; }
    QString name() const override { return QStringLiteral("AtspiSink"); }
    bool isAvailable() const override;

    bool requiresLiveTarget() const override { return true; }
    bool requiresEditableTarget() const override { return true; }
    int timeoutMs() const override { return 1200; }
    Outcome timeoutOutcome() const override { return Outcome::OutcomeUnknown; }

    void deliver(const QString &text,
                 const TargetLease &lease,
                 DeliveryCallback callback) override;

private:
    std::shared_ptr<AtspiBridge> m_bridge;
    QPointer<QObject> m_dispatcher;
};

} // namespace voice::delivery::atspi

#endif // VOICE_DELIVERY_ATSPI_SINK_H
