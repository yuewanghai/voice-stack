#ifndef VOICE_UI_STATS_JSON_READER_H
#define VOICE_UI_STATS_JSON_READER_H

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

#include <cstddef>

namespace voice::ui::detail {

/**
 * 统一 C ABI stats 的“探长度 → 精确分配 → 二次读取”流程。
 *
 * 两套 C ABI 的容量语义已经统一为：need 含结尾 NUL，cap >= need 可写，
 * 容量不足时只回填 need、不写缓冲区。这个 helper 仍保留二次读取，
 * 目的是让未来新增字段时不会把固定栈缓冲重新带回来。
 */
template <typename Probe>
QJsonObject readStatsJson(Probe probe)
{
    size_t need = 0;
    if (probe(nullptr, &need) != 0 || need == 0) {
        return {};
    }
    QByteArray raw(static_cast<int>(need), '\0');
    size_t len = static_cast<size_t>(raw.size());
    if (probe(raw.data(), &len) != 0 || len > static_cast<size_t>(raw.size())) {
        return {};
    }
    if (len > 0 && raw[static_cast<int>(len - 1)] == '\0') {
        --len;
    }
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray(raw.constData(), static_cast<int>(len)), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return {};
    }
    return doc.object();
}

} // namespace voice::ui::detail

#endif // VOICE_UI_STATS_JSON_READER_H
