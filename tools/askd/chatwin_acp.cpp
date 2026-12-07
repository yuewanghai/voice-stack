#include "chatwin_acp.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>

AcpClient::AcpClient(QObject *parent) : QObject(parent) {
    QObject::connect(&m_proc, &QProcess::readyReadStandardOutput, this, &AcpClient::onRead);
    QObject::connect(&m_proc, &QProcess::readyReadStandardError, this, &AcpClient::onErr);
    QObject::connect(&m_proc, &QProcess::finished, this, &AcpClient::onProcFinished);
}

void AcpClient::start(const QString &cwd, const QString &resumeSid) {
    m_restarting = false;
    m_cwd = cwd;
    m_resume = resumeSid;
    m_proc.setWorkingDirectory(cwd);
    m_proc.start("/usr/local/bin/doubao", {"acp", "serve", "-C", cwd});
    if (!m_proc.waitForStarted(5000)) {
        emit note(QStringLiteral("无法启动 doubao acp serve"));
        return;
    }
    QJsonObject init{
        {"protocolVersion", 1},
        {"clientCapabilities", QJsonObject{}},
        {"clientInfo", QJsonObject{{"name", "chatwin"}, {"version", "0.1"}}},
    };
    const qint64 id = m_next++;
    m_pending[id] = "initialize";
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "initialize"}, {"params", init}});
}

void AcpClient::restartWith(const QString &sid, const QString &cwd) {
    // cwd 必须跟着会话走：ACP 在 session/new 时就把它绑死了，接回时传错目录，
    // 服务端会按新目录解析上下文，等于把会话塞进别人的工作区。
    if (!cwd.isEmpty()) m_cwd = cwd;
    if (m_proc.state() != QProcess::NotRunning) {
        m_restarting = true;   // 先立旗：这次退出是我们主动杀的，不算会话中断
        m_proc.kill();
        m_proc.waitForFinished(3000);
    }
    m_buf.clear();
    m_pending.clear();
    m_sid.clear();
    m_busy = false;
    m_promptId = -1;
    m_resume = sid;
    start(m_cwd, sid);
}

void AcpClient::send(const QJsonObject &o) {
    if (m_proc.state() != QProcess::Running) return;
    m_proc.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n");
}

void AcpClient::onRead() {
    m_buf += m_proc.readAllStandardOutput();
    while (true) {
        const int idx = m_buf.indexOf('\n');
        if (idx < 0) break;
        QByteArray line = m_buf.left(idx).trimmed();
        m_buf.remove(0, idx + 1);
        if (line.isEmpty()) continue;
        QJsonParseError err{};
        const QJsonDocument d = QJsonDocument::fromJson(line, &err);
        if (err.error != QJsonParseError::NoError) continue;
        handle(d.object());
    }
}

void AcpClient::onErr() {
    const QByteArray e = m_proc.readAllStandardError();
    if (!e.isEmpty()) qInfo().noquote() << "[acp stderr]" << e.trimmed().left(400);
}

void AcpClient::onProcFinished(int code, int) {
    m_busy = false;
    if (m_restarting) return;   // 主动换会话时的退出，不打扰用户
    emit note(QStringLiteral("ACP 进程退出（code %1），会话中断").arg(code));
    emit turnDone(QStringLiteral("error"));
}

void AcpClient::handle(const QJsonObject &m) {
    // 服务端 -> 客户端的通知
    const QString method = m.value("method").toString();
    if (method == "session/update") {
        handleUpdate(m.value("params").toObject().value("update").toObject());
        return;
    }
    if (method == "session/request_permission") {
        emit permission(m.value("id").toInteger(-1), m.value("params").toObject());
        return;
    }

    // 响应
    const qint64 id = m.value("id").toInteger(-1);
    const QString sent = m_pending.take(id);
    if (sent.isEmpty()) return;

    if (m.contains("error")) {
        const QJsonObject e = m.value("error").toObject();
        emit note(QStringLiteral("%1 失败：%2（%3）")
                      .arg(sent, e.value("message").toString())
                      .arg(e.value("code").toInt()));
        if (sent == "session/prompt") {
            m_busy = false;
            m_promptId = -1;
            emit turnDone(QStringLiteral("error"));
        }
        return;
    }
    const QJsonObject r = m.value("result").toObject();

    if (sent == "initialize") {
        if (!m_resume.isEmpty()) {
            const qint64 nid = m_next++;
            m_pending[nid] = "session/load";
            send(QJsonObject{{"jsonrpc", "2.0"}, {"id", nid}, {"method", "session/load"},
                             {"params", QJsonObject{{"sessionId", m_resume},
                                                    {"cwd", m_cwd},
                                                    {"mcpServers", QJsonArray{}}}}});
            return;
        }
        const qint64 nid = m_next++;
        m_pending[nid] = "session/new";
        send(QJsonObject{{"jsonrpc", "2.0"}, {"id", nid}, {"method", "session/new"},
                         {"params", QJsonObject{{"cwd", m_cwd}, {"mcpServers", QJsonArray{}}}}});
    } else if (sent == "session/load") {
        m_sid = r.value("sessionId").toString(m_resume);
        const QJsonObject modes = r.value("modes").toObject();
        m_mode = modes.value("currentModeId").toString();
        m_modesAvail = modes.value("availableModes").toArray();
        m_cfg = r.value("configOptions").toArray();
        emit ready(m_sid, m_cwd);
        emit modeChanged(m_mode, m_modesAvail);
        emit configChanged(m_cfg);
    } else if (sent == "session/new") {
        m_sid = r.value("sessionId").toString();
        const QJsonObject modes = r.value("modes").toObject();
        m_mode = modes.value("currentModeId").toString();
        m_modesAvail = modes.value("availableModes").toArray();
        m_cfg = r.value("configOptions").toArray();
        emit ready(m_sid, m_cwd);
        emit modeChanged(m_mode, m_modesAvail);
        emit configChanged(m_cfg);
    } else if (sent == "session/set_config_option") {
        // 服务端每次都回全量 configOptions（换模型会改变 effort 的可用档位），直接覆盖
        m_cfg = r.value("configOptions").toArray();
        emit configChanged(m_cfg);
    } else if (sent == "session/set_mode") {
        emit modeChanged(m_mode, m_modesAvail);
    } else if (sent == "session/prompt") {
        m_busy = false;
        m_promptId = -1;
        emit turnDone(r.value("stopReason").toString(QStringLiteral("end_turn")));
    }
}

void AcpClient::handleUpdate(const QJsonObject &u) {
    const QString kind = u.value("sessionUpdate").toString();
    if (kind == "agent_message_chunk" || kind == "agent_thought_chunk") {
        const QJsonObject c = u.value("content").toObject();
        if (c.value("type").toString() == "text") {
            const QString t = c.value("text").toString();
            if (kind == "agent_message_chunk") emit chunk(t);
            else emit thought(t);
        }
        return;
    }
    if (kind == "tool_call") { emit toolCall(u); return; }
    if (kind == "tool_call_update") { emit toolUpdate(u); return; }
}

void AcpClient::prompt(const QString &text) {
    if (m_sid.isEmpty()) { emit note(QStringLiteral("会话还没就绪")); return; }
    if (m_busy) { emit note(QStringLiteral("上一轮仍在执行")); return; }
    m_busy = true;
    const qint64 id = m_next++;
    m_pending[id] = "session/prompt";
    m_promptId = id;
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "session/prompt"},
                     {"params", QJsonObject{{"sessionId", m_sid},
                                            {"prompt", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}}}});
}

void AcpClient::cancelTurn() {
    if (m_sid.isEmpty() || !m_busy) return;
    send(QJsonObject{{"jsonrpc", "2.0"}, {"method", "session/cancel"},
                     {"params", QJsonObject{{"sessionId", m_sid}}}});
}

void AcpClient::setMode(const QString &modeId) {
    if (m_sid.isEmpty() || modeId.isEmpty()) return;
    m_mode = modeId;
    const qint64 id = m_next++;
    m_pending[id] = "session/set_mode";
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "session/set_mode"},
                     {"params", QJsonObject{{"sessionId", m_sid}, {"modeId", modeId}}}});
}

void AcpClient::setConfig(const QString &configId, const QString &value) {
    if (m_sid.isEmpty() || configId.isEmpty() || value.isEmpty()) return;
    const qint64 id = m_next++;
    m_pending[id] = "session/set_config_option";
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"method", "session/set_config_option"},
                     {"params", QJsonObject{{"sessionId", m_sid},
                                            {"configId", configId},
                                            {"value", value}}}});
}

void AcpClient::answerPermission(qint64 id, bool allow, const QString &optionId) {
    QJsonObject outcome;
    if (allow)
        outcome = QJsonObject{{"outcome", "selected"},
                              {"optionId", optionId.isEmpty() ? QStringLiteral("allow_once") : optionId}};
    else
        outcome = QJsonObject{{"outcome", "cancelled"}};
    send(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"result", QJsonObject{{"outcome", outcome}}}});
}
