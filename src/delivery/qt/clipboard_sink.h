#ifndef VOICE_DELIVERY_CLIPBOARD_SINK_H
#define VOICE_DELIVERY_CLIPBOARD_SINK_H

#include "delivery_types.h"

#include <functional>

namespace voice::delivery::qt {

/**
 * ClipboardSink：最后一层保险。
 *
 * 不要求活目标、不要求可编辑；敏感目标只能由用户显式 copy() 走到这里。
 * 默认写 QGuiApplication 剪贴板；测试可注入 writer，避免依赖真实桌面。
 */
class ClipboardSink : public DeliverySink {
public:
    using Writer = std::function<bool(const QString &)>;

    explicit ClipboardSink(Writer writer = {});

    SinkRole role() const override { return SinkRole::Clipboard; }
    QString name() const override { return QStringLiteral("ClipboardSink"); }
    bool isAvailable() const override;

    bool requiresLiveTarget() const override { return false; }
    bool requiresEditableTarget() const override { return false; }
    int timeoutMs() const override { return 50; }
    Outcome timeoutOutcome() const override { return Outcome::ClipboardUnavailable; }

    void deliver(const QString &text,
                 const TargetLease &lease,
                 DeliveryCallback callback) override;

private:
    bool write(const QString &text) const;

    Writer m_writer;
};

} // namespace voice::delivery::qt

#endif // VOICE_DELIVERY_CLIPBOARD_SINK_H
