#ifndef VOICE_UI_PROBE_H
#define VOICE_UI_PROBE_H

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QDebug>

namespace voice::ui::detail {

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
    qInfo().noquote() << (QStringLiteral("voice-probe: ")
                          + QString::fromUtf8(
                                QJsonDocument(event).toJson(QJsonDocument::Compact)));
}

} // namespace voice::ui::detail

#endif // VOICE_UI_PROBE_H
