#include "target_broker_server.h"

#include "broker_protocol.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMetaObject>
#include <QThread>

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace voice::ui::broker {

namespace {
// 单条 commit 正常是几十 KB 以内；上限只用于防止本地进程把 broker
// 内存拖爆。超过上限直接断开，按 fail-closed 处理。
constexpr int kMaxLineBytes = 512 * 1024;
constexpr int kMaxInboundBytes = 1024 * 1024;
constexpr int kMaxWriteQueueBytes = 1024 * 1024;
} // namespace

TargetBrokerServer::TargetBrokerServer(QObject *parent)
    : QObject(parent)
    , m_server(new QLocalServer(this))
{
    connect(m_server, &QLocalServer::newConnection,
            this, &TargetBrokerServer::onNewConnection);
}

TargetBrokerServer::~TargetBrokerServer()
{
    stop();
}

bool TargetBrokerServer::start(QString *error)
{
    stop();
    const QString path = socketPath();
    QLocalServer::removeServer(path);

    if (!m_server->listen(path)) {
        if (error) {
            *error = QStringLiteral("QLocalServer::listen(%1) failed: %2")
                         .arg(path, m_server->errorString());
        }
        return false;
    }
    // 只允许当前用户读写；SO_PEERCRED 在 addon 侧另有 uid 校验。
    chmod(path.toLocal8Bit().constData(), 0600);
    return true;
}

void TargetBrokerServer::stop()
{
    resetSocket();
    if (m_server) {
        m_server->close();
    }
    // 不要在这里 unlink socket：systemd 重启时，旧实例的析构可能晚于新实例
    // listen；旧实例 removeServer() 会删掉新实例的 socket 路径，留下
    // "LISTEN 但文件不存在" 的状态，addon 之后无法建立新连接。
    // 清理陈旧文件由下一次 start() 在 listen 前完成。
}

QString TargetBrokerServer::socketPath() const
{
    return broker::socketPath();
}

bool TargetBrokerServer::sendCommit(const QString &requestId,
                                    const QString &ticketId,
                                    quint64 focusEpoch,
                                    const QString &text)
{
    // delivery 仍在 GUI 线程，server 已迁到控制线程；跨线程写 socket 必须
    // 回到 server 自己的线程执行，否则 QLocalSocket 的 notifier/状态会竞态。
    if (thread() != QThread::currentThread()) {
        bool result = false;
        QMetaObject::invokeMethod(this, [this, &result, requestId, ticketId, focusEpoch, text]() {
            result = sendCommit(requestId, ticketId, focusEpoch, text);
        }, Qt::BlockingQueuedConnection);
        return result;
    }
    if (!m_connected.load() || !m_socket) {
        return false;
    }
    QJsonObject message;
    message.insert(QStringLiteral("type"), QStringLiteral("commit"));
    message.insert(QStringLiteral("request_id"), requestId);
    message.insert(QStringLiteral("ticket_id"), ticketId);
    message.insert(QStringLiteral("focus_epoch"), static_cast<double>(focusEpoch));
    message.insert(QStringLiteral("text"), text);
    return send(message);
}

bool TargetBrokerServer::send(const QJsonObject &message)
{
    if (!m_socket || m_socket->state() != QLocalSocket::ConnectedState) {
        return false;
    }
    const QByteArray line = encodeLine(message);
    if (line.size() > kMaxLineBytes
        || m_writeQueue.size() + line.size() > kMaxWriteQueueBytes) {
        return false;
    }
    m_writeQueue += line;
    return flushWrite();
}

bool TargetBrokerServer::flushWrite()
{
    if (!m_socket || m_socket->state() != QLocalSocket::ConnectedState) {
        m_writeQueue.clear();
        return false;
    }
    while (!m_writeQueue.isEmpty()) {
        const qint64 written = m_socket->write(m_writeQueue);
        if (written < 0) {
            m_writeQueue.clear();
            return false;
        }
        if (written == 0) {
            // 内核缓冲已满，等 bytesWritten 再续写。
            break;
        }
        m_writeQueue.remove(0, static_cast<int>(written));
        // 仍有剩余就继续尝试；下一次 write 返回 0 会走上面的 break。
    }
    m_socket->flush();
    return true;
}

void TargetBrokerServer::onBytesWritten(qint64)
{
    flushWrite();
}

void TargetBrokerServer::onNewConnection()
{
    while (m_server->hasPendingConnections()) {
        QLocalSocket *socket = m_server->nextPendingConnection();
        if (m_socket) {
            // 只允许一个 broker。但旧连接可能已经半死而 disconnected 还没派发；
            // 这时不能再无条件拒绝，否则后续 addon 永远接不进来。
            if (m_socket->state() == QLocalSocket::ConnectedState) {
                socket->disconnectFromServer();
                socket->deleteLater();
                continue;
            }
            resetSocket();
        }
        // 只接受同一 uid 的 addon，避免其他本地用户连接后伪造 commit。
        ucred credentials{};
        socklen_t length = sizeof(credentials);
        const int fd = socket->socketDescriptor();
        if (fd < 0
            || ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &length) != 0
            || credentials.uid != ::getuid()) {
            socket->disconnectFromServer();
            socket->deleteLater();
            continue;
        }
        m_socket = socket;
        m_buffer.clear();
        m_connected.store(false);
        connect(m_socket, &QLocalSocket::readyRead,
                this, &TargetBrokerServer::onReadyRead);
        connect(m_socket, &QLocalSocket::bytesWritten,
                this, &TargetBrokerServer::onBytesWritten);
        connect(m_socket, &QLocalSocket::disconnected,
                this, &TargetBrokerServer::onDisconnected);
        connect(m_socket, &QLocalSocket::errorOccurred,
                this, [this](QLocalSocket::LocalSocketError) { onDisconnected(); });
    }
}

void TargetBrokerServer::onReadyRead()
{
    if (!m_socket) {
        return;
    }
    m_buffer += m_socket->readAll();
    if (m_buffer.size() > kMaxInboundBytes) {
        qWarning().noquote() << "voice-broker: inbound buffer exceeded limit, closing";
        resetSocket();
        return;
    }
    while (true) {
        const int newline = m_buffer.indexOf('\n');
        if (newline < 0) {
            break;
        }
        const QByteArray line = m_buffer.left(newline);
        m_buffer.remove(0, newline + 1);
        if (line.trimmed().isEmpty()) {
            continue;
        }
        QJsonObject message;
        QString error;
        if (!decodeLine(line, &message, &error)) {
            QJsonObject reply;
            reply.insert(QStringLiteral("type"), QStringLiteral("error"));
            reply.insert(QStringLiteral("detail"), error);
            send(reply);
            continue;
        }
        handleMessage(message);
    }
}

void TargetBrokerServer::handleMessage(const QJsonObject &message)
{
    const QString type = message.value(QStringLiteral("type")).toString();

    if (type == QStringLiteral("hello")) {
        const int protocol = message.value(QStringLiteral("protocol")).toInt(0);
        if (protocol != kProtocolVersion) {
            QJsonObject reply;
            reply.insert(QStringLiteral("type"), QStringLiteral("hello_error"));
            reply.insert(QStringLiteral("detail"), QStringLiteral("协议版本不匹配"));
            send(reply);
            resetSocket();
            return;
        }
        QJsonObject reply;
        reply.insert(QStringLiteral("type"), QStringLiteral("hello_ack"));
        reply.insert(QStringLiteral("protocol"), kProtocolVersion);
        send(reply);
        m_connected.store(true);
        emit brokerConnected();
        return;
    }

    if (!m_connected.load()) {
        QJsonObject reply;
        reply.insert(QStringLiteral("type"), QStringLiteral("error"));
        reply.insert(QStringLiteral("detail"), QStringLiteral("未发送 hello"));
        send(reply);
        return;
    }

    if (type == QStringLiteral("press")) {
        TargetTicket ticket;
        QString error;
        if (!ticketFromJson(message.value(QStringLiteral("ticket")).toObject(), &ticket, &error)) {
            QJsonObject reply;
            reply.insert(QStringLiteral("type"), QStringLiteral("error"));
            reply.insert(QStringLiteral("detail"), error);
            send(reply);
            return;
        }
        const quint64 eventMonoMs =
            static_cast<quint64>(message.value(QStringLiteral("event_ms")).toDouble(0));
        emit pressReceived(ticket, eventMonoMs);
        return;
    }
    if (type == QStringLiteral("release")) {
        const quint64 eventMonoMs =
            static_cast<quint64>(message.value(QStringLiteral("event_ms")).toDouble(0));
        emit releaseReceived(eventMonoMs);
        return;
    }
    if (type == QStringLiteral("focus_out")) {
        emit focusOutReceived(message.value(QStringLiteral("ticket_id")).toString());
        return;
    }
    if (type == QStringLiteral("cancel")) {
        emit cancelReceived(message.value(QStringLiteral("ticket_id")).toString());
        return;
    }
    if (type == QStringLiteral("open_settings")) {
        emit openSettingsReceived();
        return;
    }
    if (type == QStringLiteral("commit_result")) {
        const QString requestId = message.value(QStringLiteral("request_id")).toString();
        const QString outcomeName = message.value(QStringLiteral("outcome")).toString();
        const QString detail = message.value(QStringLiteral("detail")).toString();
        emit commitResult(requestId, outcomeFromName(outcomeName), detail);
        return;
    }

    QJsonObject reply;
    reply.insert(QStringLiteral("type"), QStringLiteral("error"));
    reply.insert(QStringLiteral("detail"), QStringLiteral("未知消息: %1").arg(type));
    send(reply);
}

void TargetBrokerServer::onDisconnected()
{
    const bool wasConnected = m_connected.load();
    resetSocket();
    if (wasConnected) {
        emit brokerDisconnected();
    }
}

void TargetBrokerServer::resetSocket()
{
    if (m_socket) {
        disconnect(m_socket, nullptr, this, nullptr);
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    m_buffer.clear();
    m_writeQueue.clear();
    m_connected.store(false);
}

} // namespace voice::ui::broker
