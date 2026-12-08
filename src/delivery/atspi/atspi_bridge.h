#ifndef VOICE_DELIVERY_ATSPI_BRIDGE_H
#define VOICE_DELIVERY_ATSPI_BRIDGE_H

#include "delivery_types.h"

#include <memory>

namespace voice::delivery::atspi {

/**
 * AT-SPI 注入桥。
 *
 * 真实实现通过动态加载 libatspi.so.0 工作，不把 atspi 头文件/链接依赖带进
 * 主程序；测试可以注入 FakeAtspiBridge。所有方法可能阻塞，AtspiSink 会把它
 * 放到线程池里执行。
 */
class AtspiBridge {
public:
    virtual ~AtspiBridge() = default;

    virtual bool isAvailable() const = 0;
    virtual Result insertText(const QString &text, const TargetLease &lease) = 0;
};

std::shared_ptr<AtspiBridge> makeLibAtspiBridge();

} // namespace voice::delivery::atspi

#endif // VOICE_DELIVERY_ATSPI_BRIDGE_H
