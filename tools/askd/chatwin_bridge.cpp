#include "chatwin_bridge.h"
#include "chatwin_acp.h"
#include "chatwin_registry.h"
#include "config.h"
#include "chatwin_preview.h"

#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QLineEdit>
#include <QClipboard>
#include <QFileDialog>
#include <QFileInfo>
#include <QDir>
#include <QGuiApplication>
#include <QApplication>
#include <QScreen>
#include <QRegularExpression>
#include <QStandardPaths>

static const QStringList kReadOnly = {
    "ls", "cat", "head", "tail", "pwd", "wc", "stat", "file", "du", "df", "tree",
    "rg", "grep", "find", "which", "whoami", "date", "uname", "git status",
    "git log", "git diff", "git show", "git branch",
};

// 只读判定必须排除管道、重定向、命令串联，否则 "ls; rm -rf /" 会被误放行。
static bool looksReadOnly(const QString &cmd) {
    const QString t = cmd.trimmed();
    if (t.contains('|') || t.contains('>') || t.contains('<') || t.contains("&&")
        || t.contains(";") || t.contains("$(") || t.contains('`'))
        return false;
    for (const QString &k : kReadOnly)
        if (t == k || t.startsWith(k + " ")) return true;
    return false;
}

static QString riskLevel(const QString &cmd, const QString &title = QString()) {
    // 有些工具（如内置删除）根本不带命令原文，只能靠工具标题判风险；
    // 标题里有删除/格式化/覆盖这类词，一律按 L3，不给“默认放行”的机会。
    static const QRegularExpression titleL3(
        QStringLiteral("删除|移除|格式化|覆盖|清空|重置|强制|force|delete|remove|wipe|truncate"));
    if (!title.isEmpty() && titleL3.match(title).hasMatch()) return QStringLiteral("L3");
    static const QRegularExpression l3(
        QStringLiteral("rm\\s+-[a-zA-Z]*[rf]|mkfs|dd\\s+if=|>\\s*/dev/(sd|nvme|hd)|chmod\\s+777"
                       "|git\\s+push\\s+--force|shutdown|reboot|trash"));
    if (l3.match(cmd).hasMatch()) return QStringLiteral("L3");
    static const QRegularExpression l2(
        QStringLiteral("rm |mv |cp |mkdir|touch|git\\s+(commit|push|reset|checkout)"
                       "|npm\\s+(install|publish)|pip\\s+install|apt|systemctl|kill "));
    if (l2.match(cmd).hasMatch()) return QStringLiteral("L2");
    return QStringLiteral("L1");
}

ChatBridge::ChatBridge(AcpClient *acp, SessionRegistry *reg, QObject *parent)
    : QObject(parent), m_acp(acp), m_reg(reg) {
    m_modelLast = cfgGet(QStringLiteral("chatwin_model_last")).toString();
    loadModelMeta();   // 一次性：约 0.3 s，拿到每个模型的档位与默认标记
    connect(acp, &AcpClient::ready, this, [this](const QString &sid, const QString &cwd) {
        m_cwd = cwd;
        m_current = sid;
        m_needBind = false;
        // 服务端回来的 cwd 才是这条会话的真实工作区，顺手把旧记录纠正
        if (!sid.isEmpty()) m_reg->setCwd(sid, cwd);
        const RegEntry e = m_reg->findUuid(sid);
        push(QJsonObject{{"t", "ready"}, {"sid", sid}, {"cwd", cwd},
                         {"cli", e.cli}, {"title", e.title}, {"mode", m_acp->mode()}});
        // 快照必须在首句发出去之前拍；registry 里已绑过的会话不重复拍。
        if (e.cli.isEmpty()) m_snapshot = SessionRegistry::cliIds(50);
        emitSessions();
        pushDir();
    });
    connect(acp, &AcpClient::modeChanged, this, [this](const QString &cur, const QJsonArray &av) {
        push(QJsonObject{{"t", "mode"}, {"current", cur}, {"available", av}});
    });
    connect(acp, &AcpClient::configChanged, this, [this](const QJsonArray &opts) {
        m_lastCfg = opts;
        push(cfgEvent(opts));
    });
    connect(acp, &AcpClient::chunk, this, [this](const QString &s) {
        push(QJsonObject{{"t", "chunk"}, {"text", s}});
    });
    connect(acp, &AcpClient::thought, this, [this](const QString &s) {
        push(QJsonObject{{"t", "thought"}, {"text", s}});
    });
    connect(acp, &AcpClient::toolCall, this, [this](const QJsonObject &o) {
        const QJsonObject raw = o.value("rawInput").toObject();
        push(QJsonObject{{"t", "tool"},
                         {"id", o.value("toolCallId").toString()},
                         {"title", o.value("title").toString(QStringLiteral("工具"))},
                         {"kind", o.value("kind").toString()},
                         {"cmd", raw.value("command").toString(raw.value("path").toString())},
                         {"status", o.value("status").toString()}});
    });
    connect(acp, &AcpClient::toolUpdate, this, [this](const QJsonObject &o) {
        QString out;
        for (const QJsonValue &v : o.value("content").toArray()) {
            const QJsonObject c = v.toObject().value("content").toObject();
            if (c.value("type").toString() == "text") out += c.value("text").toString();
        }
        push(QJsonObject{{"t", "toolupd"},
                         {"id", o.value("toolCallId").toString()},
                         {"status", o.value("status").toString()},
                         {"out", out.left(2000)}});
    });
    connect(acp, &AcpClient::permission, this, [this](qint64 id, const QJsonObject &p) {
        const QJsonObject tc = p.value("toolCall").toObject();
        const QJsonObject raw = tc.value("rawInput").toObject();
        QString cmd = raw.value("command").toString(raw.value("path").toString());
        if (cmd.isEmpty() && !raw.isEmpty())
            cmd = QString::fromUtf8(QJsonDocument(raw).toJson(QJsonDocument::Compact)).left(400);
        const QString kind = tc.value("kind").toString();
        const QString tid = tc.value("toolCallId").toString();
        if (!cmd.isEmpty()) {
            if (!tid.isEmpty()) m_cmdById[tid] = cmd;
            push(QJsonObject{{"t", "cmd"}, {"id", tid}, {"cmd", cmd}});
        }

        // 只读自动放行：不打扰用户，但留一条系统提示，免得“为什么没弹窗”变成疑问。
        if (kind == "read" || looksReadOnly(cmd)) {
            m_acp->answerPermission(id, true, "allow_once");
            return;
        }
        if (m_autoAllow) {
            m_acp->answerPermission(id, true, "allow_once");
            return;
        }
        QString optId;
        for (const QJsonValue &v : p.value("options").toArray()) {
            const QJsonObject o = v.toObject();
            if (o.value("kind").toString() == "allow_once") { optId = o.value("optionId").toString(); break; }
        }
        push(QJsonObject{{"t", "perm"},
                         {"rid", QString::number(id)},
                         {"title", tc.value("title").toString(QStringLiteral("工具调用"))},
                         {"cmd", cmd},
                         {"level", riskLevel(cmd, tc.value("title").toString())},
                         {"kind", kind},
                         {"option", optId}});
    });
    connect(acp, &AcpClient::turnDone, this, [this](const QString &reason) {
        push(QJsonObject{{"t", "done"}, {"reason", reason}});
        if (m_needBind) doBind();
        if (m_cancelling && !m_pendingAfterCancel.isEmpty()) {
            const QString text = m_pendingAfterCancel;
            m_pendingAfterCancel.clear();
            m_cancelling = false;
            push(QJsonObject{{"t", "state"}, {"state", "running"}});
            m_acp->prompt(text);
            return;
        }
        m_cancelling = false;
        flushQueue();
        if (m_queue.isEmpty()) push(QJsonObject{{"t", "state"}, {"state", "idle"}});
    });
    connect(acp, &AcpClient::note, this, [this](const QString &s) {
        push(QJsonObject{{"t", "note"}, {"text", s}});
    });
}

QString ChatBridge::replay() const {
    return QString::fromUtf8(QJsonDocument(m_replay).toJson(QJsonDocument::Compact));
}

void ChatBridge::push(const QJsonObject &o) {
    // 每条事件都补本地收到时刻：页面的每轮耗时、每步耗时全靠它。
    // 这是“用户视角的墙钟”，含模型思考、审批等待、工具执行，不是工具自身的执行时长。
    QJsonObject e = o;
    if (!e.contains(QStringLiteral("ts")))
        e.insert(QStringLiteral("ts"), double(QDateTime::currentMSecsSinceEpoch()));
    if (!m_logPath.isEmpty() && e.value(QStringLiteral("t")).toString() != QLatin1String("note")) {
        QFile f(m_logPath);
        if (f.open(QIODevice::Append)) {
            f.write(QJsonDocument(e).toJson(QJsonDocument::Compact) + "\n");
            f.close();
        }
    }
    emit ev(QString::fromUtf8(QJsonDocument(e).toJson(QJsonDocument::Compact)));
}

void ChatBridge::note(const QString &text) {
    push(QJsonObject{{"t", "note"}, {"text", text}});
}

// ACP 的 model.options 只有 name/value；档位列表和“默认”标记只存在于 CLI，
// 所以启动时问一次 model list，合并进 config 事件给页面标标签。
// 拿不到就什么都不标，不编造。
void ChatBridge::loadModelMeta() {
    QString exe = QStandardPaths::findExecutable(QStringLiteral("doubao"));
    if (exe.isEmpty()) exe = QStringLiteral("/usr/local/bin/doubao");
    if (!QFile::exists(exe)) return;
    QProcess p;
    p.start(exe, {QStringLiteral("model"), QStringLiteral("list"),
                  QStringLiteral("--output-format"), QStringLiteral("json")});
    if (!p.waitForStarted(2000) || !p.waitForFinished(5000)) {
        p.kill();
        p.waitForFinished(300);
        return;
    }
    const QByteArray out = p.readAllStandardOutput();
    for (const QByteArray &line : out.split('\n')) {
        const QByteArray t = line.trimmed();
        if (!t.startsWith("{\"type\":\"result\"")) continue;
        const QJsonArray models = QJsonDocument::fromJson(t).object()
                                    .value(QStringLiteral("result")).toObject()
                                    .value(QStringLiteral("models")).toArray();
        for (const QJsonValue &v : models) {
            const QJsonObject m = v.toObject();
            QJsonObject one{{"e", m.value(QStringLiteral("efforts")).toArray()}};
            if (m.value(QStringLiteral("is_default")).toBool()) one.insert("d", 1);
            m_modelMeta.insert(m.value(QStringLiteral("id")).toString(), one);
        }
        break;
    }
}

QJsonObject ChatBridge::cfgEvent(const QJsonArray &opts) const {
    QJsonObject o{{"t", "config"}, {"items", opts}};
    if (!m_modelMeta.isEmpty()) o.insert("meta", m_modelMeta);
    if (!m_modelLast.isEmpty()) o.insert("last", m_modelLast);
    return o;
}

// ---- 会话管理 ----

void ChatBridge::emitSessions() {
    QJsonArray out;
    for (const RegEntry &e : m_reg->entries()) {
        out.append(QJsonObject{{"uuid", e.uuid},
                               {"cli", e.cli},
                               {"title", e.title},
                               {"cwd", e.cwd},
                               {"mode", e.mode},
                               {"lastActive", e.lastActive},
                               {"current", e.uuid == m_current},
                               {"bound", !e.cli.isEmpty()},
                               {"dead", e.dead}});
    }
    push(QJsonObject{{"t", "sessions"}, {"items", out}});
}

void ChatBridge::refreshSessions() { emitSessions(); }

void ChatBridge::newSession() {
    if (m_acp->busy() || m_cancelling) {
        note(QStringLiteral("本轮还在执行，先打断再开新会话"));
        return;
    }
    // 沿用当前工作空间；换目录走 newSessionAt
    newSessionAt(m_cwd);
}

void ChatBridge::doBind() {
    m_needBind = false;
    if (m_current.isEmpty()) return;
    const QString cli = m_reg->bind(m_current, m_cwd, m_firstText, m_snapshot);
    if (cli.isEmpty()) {
        note(QStringLiteral("服务端会话未能绑定（可能还没落库，或同时新建了多条）；下次打开可在列表里手动接回"));
    } else {
        // 绑定结果在侧栏的 #cli 号里看得见，不必再往对话流里塞一条提示

    }
    emitSessions();
}

void ChatBridge::openSession(const QString &uuid) {
    if (uuid.isEmpty() || uuid == m_current) return;
    if (m_acp->busy() || m_cancelling) {
        note(QStringLiteral("本轮还在执行，接回其它会话会丢上下文；先打断再切"));
        return;
    }
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) { note(QStringLiteral("会话不在登记簿里")); return; }
    // 会话的 cwd 在创建时就绑死了，接回必须用它的，不能用窗口当前的。
    QString dir = e.cwd;
    if (dir.isEmpty()) dir = defaultCwd();
    if (!QDir(dir).exists()) {
        // 目录被删了：不硬接，交给页面问一句，免得服务端按一个不存在的目录解析
        push(QJsonObject{{"t", "dirmissing"}, {"uuid", uuid}, {"cwd", dir},
                         {"title", e.title}, {"fallback", defaultCwd()}});
        return;
    }
    openSessionAt(uuid, dir);
}

void ChatBridge::openSessionAt(const QString &uuid, const QString &cwd) {
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) return;
    if (!QDir(cwd).exists()) { note(QStringLiteral("目录不存在：%1").arg(cwd)); return; }
    m_queue.clear();
    m_pendingAfterCancel.clear();
    pushQueue();
    m_cwd = cwd;
    // 接回的是已经有内容的会话：工作空间从此只读，不能再当空会话那样下拉切换
    m_hasMsgs = true;
    push(QJsonObject{{"t", "switch"}, {"uuid", uuid}, {"title", e.title}});
    pushDir();   // 接回的是老会话：工作空间立刻转只读，别等 ready 才收下拉
    // 服务端 session/load 要走一次进程重启 + 服务端回放，实测 1-2 秒；先用本地
    // 转录把画面填上，等真正的历史到了再整体替换，点击就不会是“空白等两秒”。
    QFile hf(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
             + "/../chatwin/sessions/" + uuid + ".jsonl");
    if (hf.open(QIODevice::ReadOnly)) {
        QJsonArray items;
        for (const QByteArray &ln : hf.readAll().split('\n')) {
            if (ln.trimmed().isEmpty()) continue;
            const QJsonObject o = QJsonDocument::fromJson(ln).object();
            if (o.isEmpty() || o.value("t").toString() == "ready") continue;
            items.append(o);
            if (items.size() > 400) items.removeFirst();
        }
        hf.close();
        if (!items.isEmpty()) push(QJsonObject{{"t", "preload"}, {"items", items}});
    }
    m_reg->touch(uuid, e.mode);
    m_current = uuid;
    rememberDir(cwd);
    if (e.cli.isEmpty()) {
        // 没有服务端记录（纯本地演示/离线留档）：session/load 必然 not_found，
        // 上面已经用转录把画面填好了，这里就不用再起一个进程去撞一次错误。
        push(QJsonObject{{"t", "ready"}, {"sid", uuid}, {"cwd", cwd},
                         {"mode", e.mode.isEmpty() ? QStringLiteral("default") : e.mode}});
        return;
    }
    m_acp->restartWith(uuid, cwd);
}

void ChatBridge::newSessionAt(const QString &cwd) {
    if (cwd.isEmpty()) return;
    if (m_acp->busy() || m_cancelling) {
        note(QStringLiteral("本轮还在执行；先打断，再换工作空间"));
        return;
    }
    if (!QDir(cwd).exists()) { note(QStringLiteral("目录不存在：%1").arg(cwd)); return; }
    m_queue.clear();
    m_pendingAfterCancel.clear();
    pushQueue();
    m_current.clear();
    m_needBind = false;
    m_firstText.clear();
    m_hasMsgs = false;
    m_cwd = cwd;
    rememberDir(cwd);
    push(QJsonObject{{"t", "switch"}, {"uuid", ""}, {"title", QStringLiteral("新会话")}});
    m_acp->restartWith(QString(), cwd);
}

void ChatBridge::setDefaultCwd(const QString &cwd) {
    if (cwd.isEmpty() || !QDir(cwd).exists()) return;
    cfgSet(QStringLiteral("chatwin_cwd"), cwd);
    note(QStringLiteral("默认工作空间已设为 %1").arg(cwd));
    pushDir();
}

QString ChatBridge::defaultCwd() const {
    const QString d = cfgGet(QStringLiteral("chatwin_cwd")).toString();
    if (!d.isEmpty() && QDir(d).exists()) return d;
    return m_cwd;
}

QString ChatBridge::pickDir(const QString &start) {
    // 同步模态框：QWebChannel 的调用回到 Qt 主线程，这里可以安全地开原生选择器
    const QString d = QFileDialog::getExistingDirectory(
        nullptr, QStringLiteral("选择工作空间"),
        start.isEmpty() ? defaultCwd() : start,
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    return d;
}

void ChatBridge::rememberDir(const QString &path) {
    if (path.isEmpty()) return;
    QJsonArray a = cfgGet(QStringLiteral("chatwin_cwd_history")).toArray();
    QJsonArray out;
    out.append(QJsonObject{{"path", path}, {"ts", QDateTime::currentDateTime().toString(Qt::ISODate)}});
    for (const QJsonValue &v : a) {
        const QString p = v.toObject().value(QStringLiteral("path")).toString();
        if (p == path) continue;
        out.append(v);
        if (out.size() >= 8) break;
    }
    cfgSet(QStringLiteral("chatwin_cwd_history"), out);
}

void ChatBridge::pushDir() {
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    QJsonArray recent = cfgGet(QStringLiteral("chatwin_cwd_history")).toArray();
    QJsonArray places;
    const auto addPlace = [&places](const QString &p, const QString &n) {
        if (!p.isEmpty() && QDir(p).exists())
            places.append(QJsonObject{{"path", p}, {"name", n},
                                      {"base", QDir(p).dirName().isEmpty() ? p : QDir(p).dirName()}});
    };
    addPlace(home, QStringLiteral("主目录"));
    addPlace(home + "/Desktop", QStringLiteral("桌面"));
    addPlace(home + "/Documents", QStringLiteral("文档"));
    addPlace(home + "/Downloads", QStringLiteral("下载"));
    addPlace(m_cwd, QStringLiteral("当前"));
    push(QJsonObject{{"t", "dir"},
                     {"cwd", m_cwd},
                     {"base", QDir(m_cwd).dirName().isEmpty() ? m_cwd : QDir(m_cwd).dirName()},
                     {"default", defaultCwd()},
                     {"cfg", cfgGet(QStringLiteral("chatwin_cwd")).toString()},
                     {"recent", recent},
                     {"places", places},
                     {"editable", !m_hasMsgs && m_queue.isEmpty()}});
}

void ChatBridge::deleteSession(const QString &uuid) {
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) { note(QStringLiteral("会话不在登记簿里")); return; }
    if (uuid == m_current) { note(QStringLiteral("当前会话不能删除；先接回别的会话再删")); return; }
    if (e.dead) {
        m_reg->forget(uuid, false);
        note(QStringLiteral("已从本地删除（云端本来就没有这条）"));
    } else if (e.cli.isEmpty()) {
        m_reg->forget(uuid, false);
        note(QStringLiteral("已移出登记簿（未绑定服务端记录，无需远端删除）"));
    } else if (m_reg->forget(uuid, true)) {
        note(QStringLiteral("已删除服务端会话 %1").arg(e.cli));
    } else {
        note(QStringLiteral("删除失败：%1").arg(e.cli));
        return;
    }
    emitSessions();
}

void ChatBridge::renameSessionTo(const QString &uuid, const QString &title) {
    const RegEntry e = m_reg->findUuid(uuid);
    if (e.uuid.isEmpty()) { note(QStringLiteral("会话不在登记簿里")); return; }
    const QString t = title.trimmed();
    if (t.isEmpty() || t == e.title) return;
    m_reg->setTitle(uuid, t);
    if (!e.cli.isEmpty()) {
        QString err;
        if (!SessionRegistry::cliRename(e.cli, t, &err)) {
            // not_found 不是错误，是事实：云端这条会话已经不在了。
            // 标成 dead 并让页面问一句“本地也删掉吗”，别把用户拉进技术细节里。
            if (err.contains(QStringLiteral("not_found"))
                || err.contains(QStringLiteral("不存在"))) {
                m_reg->setDead(uuid, true);
                push(QJsonObject{{"t", "dead"}, {"uuid", uuid}, {"title", t}});
                emitSessions();
                return;
            }
            note(QStringLiteral("改名没能同步到云端：%1").arg(err.section('\n', 0, 0)));
        }
    }
    emitSessions();
}

bool ChatBridge::panelToggle() {
    if (m_panelToggle) m_panelToggle();
    return m_panelIsOpen ? m_panelIsOpen() : false;
}

bool ChatBridge::panelSideOpen() {
    return m_panelIsOpen ? m_panelIsOpen() : false;
}

void ChatBridge::copyText(const QString &text) {
    if (QClipboard *cb = QGuiApplication::clipboard()) cb->setText(text);
}

// 产物卡的准入：文件必须真实存在、必须是普通文件、必须落在本会话工作目录里，
// 类型还必须是我们真能预览的那几种。回答里的 http 外链、示例路径、/etc 之类一律不认。
QString ChatBridge::probeFiles(const QString &jsonPaths) {
    QJsonArray out;
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    const QJsonArray arr = QJsonDocument::fromJson(jsonPaths.toUtf8()).array();
    const QString cwdCan = QFileInfo(m_cwd).canonicalFilePath();
    for (const QJsonValue &v : arr) {
        if (out.size() >= 6) break;
        QString p = v.toString().trimmed();
        if (p.startsWith("~/")) p = home + p.mid(1);
        if (!p.startsWith('/')) continue;
        while (!p.isEmpty() && QString::fromUtf8("，。；：、,.;:!?)」』\"'`*").contains(p.back()))
            p.chop(1);
        const QFileInfo fi(p);
        if (!fi.exists() || !fi.isFile()) continue;
        const QString can = fi.canonicalFilePath();
        if (can.isEmpty()) continue;
        if (!cwdCan.isEmpty() && can != cwdCan && !can.startsWith(cwdCan + "/")) continue;
        const QString kind = pv::kindOf(can);
        if (kind == "unknown") continue;
        out.append(QJsonObject{{"path", can}, {"name", fi.fileName()},
                               {"size", double(fi.size())}, {"kind", kind}});
    }
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

void ChatBridge::openPreview(const QString &path) {
    if (m_openPreview) m_openPreview(path);
}

QString ChatBridge::uiPref(const QString &key) {
    if (!key.startsWith(QStringLiteral("chatwin_"))) return QString();
    const QJsonValue v = cfgGet(key);
    if (v.isString()) return v.toString();
    if (v.isBool()) return v.toBool() ? QStringLiteral("1") : QString();
    if (v.isDouble()) return QString::number(v.toInt());
    return QString();
}

void ChatBridge::setUiPref(const QString &key, const QString &value) {
    // 白名单前缀：页面能写的只有 chatwin_* 这一片，模型、主题这些配置仍走 setConfig
    if (!key.startsWith(QStringLiteral("chatwin_"))) return;
    cfgSet(key, value);
}

void ChatBridge::setConfig(const QString &configId, const QString &value) {
    // 记“上次主动选的模型”，用于新会话回落到 Auto 时给一条回去的线索。
    if (configId == "model" && !value.isEmpty()) {
        m_modelLast = value;
        cfgSet(QStringLiteral("chatwin_model_last"), value);
    }
    m_acp->setConfig(configId, value);
}

void ChatBridge::setMode(const QString &mode) {
    if (mode.isEmpty()) return;
    m_acp->setMode(mode);
    if (!m_current.isEmpty()) m_reg->touch(m_current, mode);
    note(QStringLiteral("权限模式切换为 %1").arg(mode));
}

// ---- 对话 ----

void ChatBridge::userSend(const QString &text) {
    const QString t = text.trimmed();
    if (t.isEmpty()) return;
    if (m_acp->busy() || m_cancelling) {
        if (m_queue.size() >= 5) { note(QStringLiteral("队列已满（5 条），等本轮结束再发")); return; }
        m_queue.append(t);
        pushQueue();
        return;
    }
    if (!m_needBind) {
        m_firstText = t;
        m_needBind = true;
    }
    m_hasMsgs = true;
    emit userSent();
    pushDir();
    push(QJsonObject{{"t", "user"}, {"text", t}, {"mark", false}});
    push(QJsonObject{{"t", "state"}, {"state", "running"}});
    m_acp->prompt(t);
}

void ChatBridge::userInterrupt(const QString &text) {
    const QString t = text.trimmed();
    if (t.isEmpty()) return;
    if (!m_acp->busy()) { userSend(t); return; }
    if (!m_needBind) {
        m_firstText = t;
        m_needBind = true;
    }
    m_pendingAfterCancel = t;
    emit userSent();
    push(QJsonObject{{"t", "user"}, {"text", t}, {"mark", true}});
    m_cancelling = true;
    push(QJsonObject{{"t", "interrupting"}, {"text", t}});
    m_acp->cancelTurn();
}

void ChatBridge::stop() {
    m_queue.clear();
    m_pendingAfterCancel.clear();
    m_cancelling = false;
    pushQueue();
    if (m_acp->busy()) {
        m_cancelling = true;
        m_acp->cancelTurn();
    }
}

void ChatBridge::permAnswer(const QString &rid, const QString &decision) {
    const qint64 id = rid.toLongLong();
    if (decision == "reject") {
        m_acp->answerPermission(id, false, QString());
        push(QJsonObject{{"t", "permdone"}, {"rid", rid}, {"decision", "reject"}});
    } else {
        m_acp->answerPermission(id, true, QStringLiteral("allow_once"));
        push(QJsonObject{{"t", "permdone"}, {"rid", rid}, {"decision", decision}});
    }
    push(QJsonObject{{"t", "state"}, {"state", m_acp->busy() ? "running" : "idle"}});
}

QJsonArray ChatBridge::queueItems() const {
    QJsonArray a;
    for (const QString &t : m_queue) a.append(t);
    return a;
}

void ChatBridge::pushQueue() {
    // 页面要按条渲染“排队灯”，所以不光给数量，把文本也带上。
    push(QJsonObject{{"t", "queue"}, {"n", m_queue.size()}, {"items", queueItems()}});
}

void ChatBridge::interrupt() {
    // 单按钮语义：运行中且输入框为空时按的就是“打断”。
    // 只取消当前轮，队列不动——取消完 flushQueue 会接着发。
    if (!m_acp->busy()) return;
    m_cancelling = true;
    m_acp->cancelTurn();
}

void ChatBridge::sendNow(const QString &text) {
    const QString t = text.trimmed();
    if (t.isEmpty()) return;
    if (!m_needBind) {
        m_firstText = t;
        m_needBind = true;
    }
    m_hasMsgs = true;
    if (!m_acp->busy() && !m_cancelling) {
        emit userSent();
        pushDir();
        push(QJsonObject{{"t", "user"}, {"text", t}, {"mark", true}});
        push(QJsonObject{{"t", "state"}, {"state", "running"}});
        m_acp->prompt(t);
        return;
    }
    // 正在跑：先取消，等 cancelled 再补发（对外表现为“打断并发送”）
    m_pendingAfterCancel = t;
    emit userSent();
    push(QJsonObject{{"t", "user"}, {"text", t}, {"mark", true}});
    push(QJsonObject{{"t", "interrupting"}, {"text", t}});
    if (!m_acp->busy()) {
        // 刚好在这一刻结束：直接发
        const QString s = m_pendingAfterCancel;
        m_pendingAfterCancel.clear();
        push(QJsonObject{{"t", "state"}, {"state", "running"}});
        m_acp->prompt(s);
        return;
    }
    m_cancelling = true;
    m_acp->cancelTurn();
}

void ChatBridge::dropQueued(int index) {
    if (index < 0 || index >= m_queue.size()) return;
    m_queue.removeAt(index);
    pushQueue();
}

void ChatBridge::flushQueue() {
    if (m_queue.isEmpty()) return;
    const QString next = m_queue.takeFirst();
    pushQueue();
    // 队列里的消息发出去时，页面也要像手输一样出现一个用户气泡
    push(QJsonObject{{"t", "user"}, {"text", next}, {"mark", false}});
    push(QJsonObject{{"t", "state"}, {"state", "running"}});
    m_acp->prompt(next);
}
