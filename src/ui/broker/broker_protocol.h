#ifndef VOICE_UI_BROKER_PROTOCOL_H
#define VOICE_UI_BROKER_PROTOCOL_H

#include "ui_contract.h"

#include <QByteArray>
#include <QJsonObject>
#include <QString>

namespace voice::ui::broker {

constexpr int kProtocolVersion = 1;

/** 默认 socket 路径；VOICE_STACK_UI_SOCKET 可覆盖，便于测试。 */
QString socketPath();

/** 一行一个 compact JSON。 */
QByteArray encodeLine(const QJsonObject &message);
bool decodeLine(const QByteArray &line, QJsonObject *message, QString *error = nullptr);

QJsonObject ticketToJson(const TargetTicket &ticket);
bool ticketFromJson(const QJsonObject &object, TargetTicket *ticket, QString *error = nullptr);

QString outcomeToName(DeliveryOutcome outcome);
DeliveryOutcome outcomeFromName(const QString &name);

} // namespace voice::ui::broker

#endif // VOICE_UI_BROKER_PROTOCOL_H
