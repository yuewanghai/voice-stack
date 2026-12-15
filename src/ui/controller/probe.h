#ifndef VOICE_UI_PROBE_H
#define VOICE_UI_PROBE_H

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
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

/// 会话终局环形缓冲：只保留最近 32 条，写在 `$XDG_RUNTIME_DIR/voice-stack/sessions.jsonl`。
///
/// 日志负责回答“过去发生过什么”，这个文件负责回答“最近几次到底怎么样”。
/// 查询走拉取（`voice-stack-status --sessions`）：不需要为了勘察把逐事件日志
/// 长期落盘，也不新增 IPC。每次会话结束只写一行，读侧重写 32 行，成本可忽略。
/**
 * 会话流水的落盘目录。默认跟 RuntimeLocation 走；测试用环境变量覆盖，
 * 避免契约测试复用用户真实的 /run/user/<uid> 记录。
 */
inline QString sessionTraceDir()
{
    const QString override = qEnvironmentVariable("VOICE_STACK_SESSION_TRACE_DIR");
    if (!override.isEmpty()) {
        return override;
    }
    return QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation)
        + QStringLiteral("/voice-stack");
}

inline void appendSessionTrace(const QJsonObject &event)
{
    constexpr int kKeep = 32;
    const QString dir = sessionTraceDir();
    if (!QDir().mkpath(dir)) {
        return;
    }
    const QString path = dir + QStringLiteral("/sessions.jsonl");

    QStringList keep;
    QFile in(path);
    if (in.open(QIODevice::ReadOnly | QIODevice::Text)) {
        const QList<QByteArray> lines = in.readAll().split('\n');
        for (const QByteArray &line : lines) {
            if (line.trimmed().isEmpty()) {
                continue;
            }
            QJsonParseError err{};
            const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
            if (err.error != QJsonParseError::NoError || !doc.isObject()) {
                continue;
            }
            keep.append(QString::fromUtf8(line));
        }
        in.close();
    }
    while (keep.size() >= kKeep) {
        keep.removeFirst();
    }
    keep.append(QString::fromUtf8(
        QJsonDocument(event).toJson(QJsonDocument::Compact)));

    // 用 QSaveFile 写临时文件再 rename：进程被杀在中途也不会留下半行 JSON，
    // 否则读取方要么解析失败，要么把残行当成一条会话。
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return;
    }
    for (const QString &line : keep) {
        out.write(line.toUtf8());
        out.write("\n", 1);
    }
    // 落盘失败只丢这一次记录，不向上抛：观测不能影响会话本身。
    out.commit();
}

} // namespace voice::ui::detail

#endif // VOICE_UI_PROBE_H
