#ifndef VOICE_DELIVERY_COMPOSITOR_BACKEND_H
#define VOICE_DELIVERY_COMPOSITOR_BACKEND_H

#include "delivery_types.h"

#include <memory>

namespace voice::delivery::compositor {

/**
 * 合成器/XTEST 类注入桥。
 *
 * 这里把“直接往目标窗口打字”的能力隔离在可替换后端里；默认实现只在
 * X11 + xdotool 且显式开启时可用，不做默认注入。
 */
class CompositorBackend {
public:
    virtual ~CompositorBackend() = default;

    virtual bool isAvailable() const = 0;
    virtual Result insertText(const QString &text, const TargetLease &lease) = 0;
};

std::shared_ptr<CompositorBackend> makeCommandCompositorBackend();

} // namespace voice::delivery::compositor

#endif // VOICE_DELIVERY_COMPOSITOR_BACKEND_H
