#include "broker_protocol.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QtGlobal>

#include <unistd.h>

namespace voice::ui::broker {

QString socketPath()
{
    const QByteArray overridePath = qgetenv("VOICE_STACK_UI_SOCKET");
    if (!overridePath.isEmpty()) {
        return QString::fromLocal8Bit(overridePath);
    }
    const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
    const QString base = runtime.isEmpty() ? QStringLiteral("/tmp")
                                           : QString::fromLocal8Bit(runtime);
    return base + QStringLiteral("/voice-stack-ui-%1.sock").arg(static_cast<qint64>(getuid()));
}

QByteArray encodeLine(const QJsonObject &message)
{
    QByteArray bytes = QJsonDocument(message).toJson(QJsonDocument::Compact);
    bytes.append('\n');
    return bytes;
}

bool decodeLine(const QByteArray &line, QJsonObject *message, QString *error)
{
    if (!message) {
        return false;
    }
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error) {
            *error = QStringLiteral("JSON 解析失败: %1").arg(parseError.errorString());
        }
        return false;
    }
    *message = doc.object();
    return true;
}

QJsonObject ticketToJson(const TargetTicket &ticket)
{
    QJsonObject object;
    object.insert(QStringLiteral("ticket_id"), ticket.ticketId);
    object.insert(QStringLiteral("app_id"), ticket.appId);
    object.insert(QStringLiteral("pid"), static_cast<double>(ticket.pid));
    object.insert(QStringLiteral("window_id"), ticket.windowId);
    object.insert(QStringLiteral("focus_epoch"), static_cast<double>(ticket.focusEpoch));
    object.insert(QStringLiteral("sensitive"), ticket.sensitive);
    object.insert(QStringLiteral("created_at"), ticket.createdAt.toUTC().toString(Qt::ISODateWithMs));
    object.insert(QStringLiteral("expires_at"), ticket.expiresAt.toUTC().toString(Qt::ISODateWithMs));
    return object;
}

bool ticketFromJson(const QJsonObject &object, TargetTicket *ticket, QString *error)
{
    if (!ticket) {
        return false;
    }
    TargetTicket parsed;
    parsed.ticketId = object.value(QStringLiteral("ticket_id")).toString();
    parsed.appId = object.value(QStringLiteral("app_id")).toString();
    parsed.pid = static_cast<qint64>(object.value(QStringLiteral("pid")).toDouble(0));
    parsed.windowId = object.value(QStringLiteral("window_id")).toString();
    parsed.focusEpoch = static_cast<quint64>(object.value(QStringLiteral("focus_epoch")).toDouble());
    parsed.sensitive = object.value(QStringLiteral("sensitive")).toBool(false);
    parsed.createdAt = QDateTime::fromString(
        object.value(QStringLiteral("created_at")).toString(), Qt::ISODateWithMs);
    parsed.expiresAt = QDateTime::fromString(
        object.value(QStringLiteral("expires_at")).toString(), Qt::ISODateWithMs);

    if (parsed.ticketId.isEmpty()) {
        if (error) {
            *error = QStringLiteral("ticket_id 为空");
        }
        return false;
    }
    *ticket = parsed;
    return true;
}

QString outcomeToName(DeliveryOutcome outcome)
{
    switch (outcome) {
    case DeliveryOutcome::Inserted:
        return QStringLiteral("Inserted");
    case DeliveryOutcome::CopiedFallback:
        return QStringLiteral("CopiedFallback");
    case DeliveryOutcome::TargetUnavailable:
        return QStringLiteral("TargetUnavailable");
    case DeliveryOutcome::SensitiveBlocked:
        return QStringLiteral("SensitiveBlocked");
    case DeliveryOutcome::Unsupported:
        return QStringLiteral("Unsupported");
    case DeliveryOutcome::OutcomeUnknown:
        return QStringLiteral("OutcomeUnknown");
    case DeliveryOutcome::None:
        return QStringLiteral("None");
    }
    return QStringLiteral("None");
}

DeliveryOutcome outcomeFromName(const QString &name)
{
    if (name == QStringLiteral("Inserted")) {
        return DeliveryOutcome::Inserted;
    }
    if (name == QStringLiteral("CopiedFallback")) {
        return DeliveryOutcome::CopiedFallback;
    }
    if (name == QStringLiteral("TargetUnavailable")) {
        return DeliveryOutcome::TargetUnavailable;
    }
    if (name == QStringLiteral("SensitiveBlocked")) {
        return DeliveryOutcome::SensitiveBlocked;
    }
    if (name == QStringLiteral("Unsupported")) {
        return DeliveryOutcome::Unsupported;
    }
    if (name == QStringLiteral("OutcomeUnknown")) {
        return DeliveryOutcome::OutcomeUnknown;
    }
    return DeliveryOutcome::None;
}

} // namespace voice::ui::broker
