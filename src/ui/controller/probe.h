#ifndef VOICE_UI_PROBE_H
#define VOICE_UI_PROBE_H

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QDebug>

#include <chrono>

namespace voice::ui::detail {

// 所有会话 trace 共用一个单调时钟。addon 的 event_ms 也是 CLOCK_MONOTONIC，
// 这样跨进程时延才能直接相减，不受墙钟跳变影响。
inline quint64 monotonicMs()
{
    return static_cast<quint64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

inline bool probeEnabled()
{
    static const bool enabled = []() {
        const QByteArray raw = qgetenv("VOICE_STACK_PROBE");
        return raw.isEmpty() || (raw != "0" && raw.toLower() != "false");
    }();
    return enabled;
}

// 固定前缀 + 单行 JSON，便于 journalctl/grep 做机器可读排查。
inline void probeEvent(const QJsonObject &event)
{
    if (!probeEnabled()) {
        return;
    }
    QJsonObject stamped = event;
    if (!stamped.contains(QStringLiteral("mono_ms"))) {
        stamped.insert(QStringLiteral("mono_ms"), static_cast<double>(monotonicMs()));
    }
    qInfo().noquote() << (QStringLiteral("voice-probe: ")
                          + QString::fromUtf8(
                                QJsonDocument(stamped).toJson(QJsonDocument::Compact)));
}

} // namespace voice::ui::detail

#endif // VOICE_UI_PROBE_H
