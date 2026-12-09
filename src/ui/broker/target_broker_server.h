#ifndef VOICE_UI_TARGET_BROKER_SERVER_H
#define VOICE_UI_TARGET_BROKER_SERVER_H

#include "ui_contract.h"

#include <QByteArray>
#include <QJsonObject>
#include <atomic>
#include <QObject>
#include <QString>

class QLocalServer;
class QLocalSocket;

namespace voice::ui::broker {

/**
 * UI 进程内的 target broker 服务端。
 *
 * Fcitx5 addon 作为客户端连接；addon 负责 InputContext/ticket/commit，
 * 本类只做协议编解码与信号转发，不直接调 Fcitx API。
 */
class TargetBrokerServer : public QObject {
    Q_OBJECT
public:
    explicit TargetBrokerServer(QObject *parent = nullptr);
    ~TargetBrokerServer() override;

    bool start(QString *error = nullptr);
    void stop();

    QString socketPath() const;
    bool isConnected() const { return m_connected.load(); }

    /** 向 addon 发 commit 请求；返回 false 表示当前不可用。 */
    bool sendCommit(const QString &requestId,
                    const QString &ticketId,
                    quint64 focusEpoch,
                    const QString &text);

signals:
    void brokerConnected();
    void brokerDisconnected();
    // eventMonoMs 是 addon 侧按键事件发生时的 CLOCK_MONOTONIC 毫秒值。
    // 两者为 0 表示旧客户端未提供，Controller 回退到本地处理时刻。
    void pressReceived(const TargetTicket &ticket, quint64 eventMonoMs);
    void releaseReceived(quint64 eventMonoMs);
    void focusOutReceived(const QString &ticketId);
    // Esc 取消：addon 只在录音会话活跃时发送；ticket_id 用于丢弃过期取消。
    void cancelReceived(const QString &ticketId);
    // 设置快捷键：addon 已吃掉按键，UI 只负责打开单实例设置窗口。
    void openSettingsReceived();
    void commitResult(const QString &requestId, DeliveryOutcome outcome, const QString &detail);

private slots:
    void onNewConnection();
    void onReadyRead();
    void onBytesWritten(qint64 bytes);
    void onDisconnected();

private:
    bool send(const QJsonObject &message);
    bool flushWrite();
    void handleMessage(const QJsonObject &message);
    void resetSocket();

    QLocalServer *m_server = nullptr;
    QLocalSocket *m_socket = nullptr;
    // 部分写时保留未写出的尾部，避免下一次 write 把半行和新行拼坏。
    QByteArray m_writeQueue;
    QByteArray m_buffer;
    std::atomic<bool> m_connected{false};
};

} // namespace voice::ui::broker

#endif // VOICE_UI_TARGET_BROKER_SERVER_H
