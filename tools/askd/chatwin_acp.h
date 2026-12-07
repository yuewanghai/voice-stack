// chatwin_acp.h —— 内嵌 ACP 客户端（stdio JSON-RPC 行协议）
//
// 只做 P1 需要的事：initialize / session/new / session/prompt / session/cancel
// 以及把 session/update 与 session/request_permission 转成 Qt 信号。
#pragma once
#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QString>

class AcpClient : public QObject {
    Q_OBJECT
public:
    explicit AcpClient(QObject *parent = nullptr);

    void start(const QString &cwd, const QString &resumeSid = QString());
    void restartWith(const QString &sid, const QString &cwd = QString());   // 换到另一条服务端会话（cwd 用该会话记录的）
    void prompt(const QString &text);
    void cancelTurn();
    void answerPermission(qint64 id, bool allow, const QString &optionId);
    void setMode(const QString &modeId);
    void setConfig(const QString &configId, const QString &value);   // model / effort

    bool busy() const { return m_busy; }
    QString sessionId() const { return m_sid; }
    QString cwd() const { return m_cwd; }
    QString mode() const { return m_mode; }

signals:
    void ready(const QString &sid, const QString &cwd);
    void modeChanged(const QString &current, const QJsonArray &available);
    void configChanged(const QJsonArray &options);   // configOptions 原样透传（模型、强度、权限）
    void chunk(const QString &text);
    void thought(const QString &text);
    void toolCall(const QJsonObject &o);      // sessionUpdate=tool_call
    void toolUpdate(const QJsonObject &o);    // sessionUpdate=tool_call_update
    void permission(qint64 id, const QJsonObject &o);
    void turnDone(const QString &reason);     // end_turn / cancelled / error
    void note(const QString &text);           // 非致命提示（busy、错误码等）

private slots:
    void onRead();
    void onErr();
    void onProcFinished(int code, int status);

private:
    void send(const QJsonObject &o);
    void handle(const QJsonObject &m);
    void handleUpdate(const QJsonObject &u);

    QProcess m_proc;
    QByteArray m_buf;
    QHash<qint64, QString> m_pending;   // id -> method
    qint64 m_next = 1;
    QString m_sid;
    QString m_cwd;
    QString m_resume;      // 非空则用 session/load 接回，而不是 session/new
    QString m_mode;        // default / auto / plan / bypass_permissions
    QJsonArray m_modesAvail;
    QJsonArray m_cfg;       // session 的 configOptions：_permissions / model / effort
    bool m_busy = false;
    bool m_restarting = false;   // 主动重启进程时，退出事件不算异常
    qint64 m_promptId = -1;
};
