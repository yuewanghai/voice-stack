// askd —— ask-gateway 的纯 C++ 宿主（M2）
//
// 一个二进制三种角色，不再依赖 Python：
//   askd --daemon           常驻：QLocalServer + 拉起 askwin + 回传答案
//   askd --mcp              MCP server（stdio 逐行 JSON-RPC），供 CLI 调用
//   askd --ask req.json --out ans.json   一次性调试用
//   askd --health           查宿主状态
//
// 依赖：Qt6 Core / Network / Widgets(经 askwin) ；askwin 为同级可执行文件。
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDateTime>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>
#include <QThread>
#include <QPointer>
#include <QQueue>
#include <QSet>
#include <QTimer>
#include <QUrl>

#include <iostream>
#include <memory>
#include <unistd.h>

static QString g_sock;
static QString g_self;

static QString defaultSock() {
    return QStringLiteral("/run/user/%1/askd.sock").arg(getuid());
}

static QString askwinPath() {
    return QCoreApplication::applicationDirPath() + "/askwin";
}

static QString dumps(const QJsonObject &o) {
    return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

// ---------- 请求校验 ----------
static QJsonObject badRequest(const QString &why) {
    return {{"status", "error"}, {"code", "bad_request"}, {"error", why}};
}

static bool validateAsk(const QJsonObject &a, QString *why) {
    const QString headline = a.value("headline").toString();
    if (headline.trimmed().isEmpty()) { *why = "headline 必填"; return false; }
    if (headline.size() > 200) { *why = "headline 超过 200 字符"; return false; }
    if (a.value("detail").toString().size() > 4000) { *why = "detail 超过 4000 字符"; return false; }

    static const QSet<QString> modes{"choice", "confirm", "multi", "text", "mixed"};
    if (!a.value("mode").toString().isEmpty() && !modes.contains(a.value("mode").toString())) {
        *why = "未知 mode: " + a.value("mode").toString(); return false;
    }
    static const QSet<QString> levels{"L0", "L1", "L2", "L3"};
    if (!a.value("level").toString().isEmpty() && !levels.contains(a.value("level").toString())) {
        *why = "未知 level: " + a.value("level").toString(); return false;
    }
    const int to = a.value("timeout_s").toInt(90);
    if (to < 5 || to > 600) { *why = "timeout_s 需在 5–600 秒"; return false; }

    const QJsonArray blocks = a.value("blocks").toArray();
    if (blocks.size() > 12) { *why = "blocks 超过 12 个"; return false; }
    int options = 0, nodes = 0;
    for (const auto &b : blocks) {
        const QJsonObject blk = b.toObject();
        const QString t = blk.value("type").toString();
        options += blk.value("items").toArray().size();
        const QJsonObject ns = blk.value("nodes").toObject();
        nodes += ns.size();
        for (auto it = ns.begin(); it != ns.end(); ++it)
            options += it.value().toObject().value("options").toArray().size();
        if (t == "wizard" && nodes > 20) { *why = "wizard 节点超过 20 个"; return false; }
        if (t == "raw_html") { *why = "raw_html 未启用"; return false; }
    }
    if (options > 80) { *why = "选项合计超过 80 个"; return false; }
    if (QJsonDocument(a).toJson(QJsonDocument::Compact).size() > 64 * 1024) {
        *why = "请求体超过 64 KB"; return false;
    }
    return true;
}

// ---------- 审计留档（一行 JSON，永不落 detail 原文） ----------
static QString logPath() {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dir);
    return dir + "/answers.jsonl";
}

static void audit(const QJsonObject &ask, const QJsonObject &ans) {
    QJsonObject row{
        {"ts", double(QDateTime::currentSecsSinceEpoch())},
        {"id", ask.value("id").toString()},
        {"headline", ask.value("headline").toString().left(120)},
        {"level", ask.value("level").toString("L1")},
        {"status", ans.value("status").toString()},
        {"choice", ans.value("choice").toString()},
        {"picks", ans.value("picks").toArray()},
        {"path", ans.value("path").toArray()},
        {"leaf", ans.value("leaf").toString()},
        {"via", ans.value("via").toString()},
        {"custom_len", ans.value("custom").toString().size()},
        {"elapsed_ms", ans.value("elapsed_ms").toDouble()},
        {"queue_ms", ans.value("queue_ms").toDouble()},
    };
    QFile f(logPath());
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append)) return;
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    f.write(QJsonDocument(row).toJson(QJsonDocument::Compact) + "\n");
}

// ---------- 与 askwin 的交互 ----------
static QJsonObject runWindow(const QJsonObject &request, int timeout_s) {
    QTemporaryDir tmp;
    if (!tmp.isValid()) return {{"status", "error"}, {"error", "临时目录失败"}};
    const QString askPath = tmp.path() + "/ask.json";
    const QString ansPath = tmp.path() + "/answer.json";

    QFile f(askPath);
    f.open(QIODevice::WriteOnly);
    f.write(QJsonDocument(request).toJson(QJsonDocument::Indented));
    f.close();

    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    QStringList args{askPath, ansPath, "--timeout", QString::number(qMax(1, timeout_s - 2))};
    if (qgetenv("ASK_SELFTEST") == "1") args << "--selftest";
    const QString shot = qEnvironmentVariable("ASK_SHOT");
    if (!shot.isEmpty()) args << "--shot" << shot;
    if (!qEnvironmentVariable("ASK_SHOT_DELAY_MS").isEmpty())
        args << "--shot-delay" << qEnvironmentVariable("ASK_SHOT_DELAY_MS");
    p.start(askwinPath(), args);
    if (!p.waitForStarted(3000)) return {{"status", "error"}, {"error", "askwin 起不来"}};

    QElapsedTimer t; t.start();
    const bool ok = p.waitForFinished((timeout_s + 5) * 1000);
    if (!ok) { p.kill(); p.waitForFinished(2000); }

    QJsonObject out;
    if (QFile::exists(ansPath)) {
        QFile a(ansPath); a.open(QIODevice::ReadOnly);
        out = QJsonDocument::fromJson(a.readAll()).object();
        out["elapsed_ms"] = double(t.elapsed());
        out["status"] = "ok";
    } else {
        out = {{"status", "timeout"}, {"elapsed_ms", double(t.elapsed())}};
    }
    return out;
}

// ---------- 守护进程：单窗口串行队列 ----------
struct Job {
    QPointer<QLocalSocket> sock;
    QJsonObject ask;
    int timeout_s = 90;
    QTemporaryDir *tmp = nullptr;
    QProcess *proc = nullptr;
    QTimer *timer = nullptr;
    QElapsedTimer clock;       // 从入队算起
    QElapsedTimer windowClock; // 从窗口真正拉起算起
};

class Daemon : public QObject {
    Q_OBJECT
public:
    explicit Daemon(const QString &sock) : m_sock(sock) {}
    bool start() {
        QLocalServer::removeServer(m_sock);
        QDir().mkpath(QFileInfo(m_sock).absolutePath());
        if (!m_server.listen(m_sock)) return false;
        QFile::setPermissions(m_sock, QFile::ReadOwner | QFile::WriteOwner);
        connect(&m_server, &QLocalServer::newConnection, this, &Daemon::onConn);
        m_started.start();
        return true;
    }
private slots:
    void onConn() {
        auto *c = m_server.nextPendingConnection();
        if (!c->canReadLine() && !c->waitForReadyRead(2000)) { c->disconnectFromServer(); c->deleteLater(); return; }
        const QJsonObject req = QJsonDocument::fromJson(c->readLine()).object();
        const QString op = req.value("op").toString("ask");

        if (op == "ask") {
            const QJsonObject ask0 = req.value("request").toObject();
            QString why;
            if (!validateAsk(ask0, &why)) {
                if (why == "headline 必填")
                    why = "请求未被识别：socket 层需要 {op:ask, request:{...}} 封装，或直接用 askd --send  <文件>";
                reply(c, badRequest(why)); return;
            }
            Job *j = new Job;
            j->sock = c;
            j->ask = ask0;
            j->timeout_s = req.value("timeout_s").toInt(j->ask.value("timeout_s").toInt(90));
            j->clock.start();
            m_queue.enqueue(j);
            pump();
            return;
        }
        // 轻量 op 立即回
        QJsonObject resp;
        if (op == "health") {
            resp = {{"status", "ok"}, {"health", QJsonObject{
                {"pid", double(QCoreApplication::applicationPid())},
                {"uptime_s", double(m_started.elapsed() / 1000)},
                {"queue", m_queue.size()},
                {"busy", m_cur != nullptr},
                {"socket", m_sock},
                {"askwin", askwinPath()},
                {"askwin_exists", QFile::exists(askwinPath())}}}};
        } else if (op == "pending") {
            QJsonArray items;
            if (m_cur) items.append(QJsonObject{{"headline", m_cur->ask.value("headline")}, {"state", "running"}});
            for (Job *j : m_queue) items.append(QJsonObject{{"headline", j->ask.value("headline")}, {"state", "queued"}});
            resp = {{"status", "ok"}, {"pending", items}};
        } else {
            resp = {{"status", "error"}, {"error", "unknown op " + op}};
        }
        reply(c, resp);
    }

    void onProcDone(int, QProcess::ExitStatus) {
        Job *j = m_cur;
        if (!j) return;
        QJsonObject out;
        const QString ansPath = j->tmp->path() + "/answer.json";
        if (QFile::exists(ansPath)) {
            QFile a(ansPath); a.open(QIODevice::ReadOnly);
            out = QJsonDocument::fromJson(a.readAll()).object();
            out["status"] = "ok";
        } else {
            out = {{"status", "timeout"}};
        }
        out["elapsed_ms"] = double(j->windowClock.elapsed());
        out["queue_ms"] = double(j->clock.elapsed() - j->windowClock.elapsed());
        finish(j, out);
    }

    void onTimeout() {
        Job *j = m_cur;
        if (!j) return;
        if (j->proc) { j->proc->kill(); }
        finish(j, {{"status", "timeout"}, {"elapsed_ms", double(j->clock.elapsed())}});
    }
private:
    void reply(QLocalSocket *c, const QJsonObject &resp) {
        if (!c) return;
        c->write((dumps(resp) + "\n").toUtf8());
        c->flush();
        QTimer::singleShot(0, c, &QLocalSocket::disconnectFromServer);
        QTimer::singleShot(1500, c, &QLocalSocket::deleteLater);
    }

    void finish(Job *j, const QJsonObject &resp) {
        audit(j->ask, resp);
        if (j->timer) { j->timer->stop(); j->timer->deleteLater(); }
        if (j->proc) { j->proc->deleteLater(); }
        reply(j->sock.data(), resp);
        if (j->tmp) { delete j->tmp; j->tmp = nullptr; }
        m_cur = nullptr;
        delete j;
        pump();
    }

    void pump() {
        if (m_cur || m_queue.isEmpty()) return;
        Job *j = m_queue.dequeue();
        m_cur = j;
        j->tmp = new QTemporaryDir;
        const QString askPath = j->tmp->path() + "/ask.json";
        QFile f(askPath);
        f.open(QIODevice::WriteOnly);
        f.write(QJsonDocument(j->ask).toJson(QJsonDocument::Indented));
        f.close();

        QStringList args{askPath, j->tmp->path() + "/answer.json", "--timeout", QString::number(qMax(1, j->timeout_s - 2))};
        if (qgetenv("ASK_SELFTEST") == "1") args << "--selftest";
        const QString shot = qEnvironmentVariable("ASK_SHOT");
        if (!shot.isEmpty()) args << "--shot" << shot;
        if (!qEnvironmentVariable("ASK_SHOT_DELAY_MS").isEmpty())
            args << "--shot-delay" << qEnvironmentVariable("ASK_SHOT_DELAY_MS");

        j->proc = new QProcess(this);
        j->proc->setProcessChannelMode(QProcess::MergedChannels);
        connect(j->proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
                this, &Daemon::onProcDone);
        connect(j->proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) onProcDone(0, QProcess::CrashExit);
        });
        j->windowClock.start();
        j->proc->start(askwinPath(), args);

        j->timer = new QTimer(this);
        j->timer->setSingleShot(true);
        connect(j->timer, &QTimer::timeout, this, &Daemon::onTimeout);
        j->timer->start((j->timeout_s + 3) * 1000);
    }

    QString m_sock;
    QLocalServer m_server;
    QElapsedTimer m_started;
    QQueue<Job *> m_queue;
    Job *m_cur = nullptr;
};

// ---------- MCP（stdio） ----------
static QJsonObject callDaemon(const QJsonObject &payload, int wait_s) {
    auto send = [&](QJsonObject &resp) -> bool {
        QLocalSocket s;
        s.connectToServer(g_sock);
        if (!s.waitForConnected(1500)) return false;
        s.write((dumps(payload) + "\n").toUtf8());
        s.flush();
        if (!s.waitForReadyRead(wait_s * 1000)) return false;
        resp = QJsonDocument::fromJson(s.readAll()).object();
        return true;
    };
    QJsonObject r;
    if (send(r)) return r;
    // 宿主没起：拉起来再试一次
    QProcess::startDetached(g_self, {"--daemon"});
    for (int i = 0; i < 30; ++i) {
        QThread::msleep(100);
        if (send(r)) return r;
    }
    return {{"status", "error"}, {"error", "askd 起不来"}};
}

static QJsonObject toolSchemas() {
    QJsonArray tools;
    auto add = [&](const QString &name, const QString &desc, QJsonObject schema) {
        tools.append(QJsonObject{{"name", name}, {"description", desc}, {"inputSchema", schema}});
    };
    add("ask", "向用户弹结构化提问并等待作答；超时返回 status=timeout。", QJsonObject{
        {"type", "object"},
        {"properties", QJsonObject{
            {"headline", QJsonObject{{"type", "string"}}},
            {"detail", QJsonObject{{"type", "string"}}},
            {"mode", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"choice","confirm","multi","text","mixed"}}}},
            {"blocks", QJsonObject{{"type", "array"}, {"items", QJsonObject{{"type", "object"}}}}},
            {"level", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"L0","L1","L2","L3"}}}},
            {"timeout_s", QJsonObject{{"type", "integer"}}},
            {"default", QJsonObject{{"type", "string"}}},
            {"allow_unsure", QJsonObject{{"type", "boolean"}}}}},
        {"required", QJsonArray{"headline"}}});
    add("notify", "只喊人不提问。", QJsonObject{
        {"type", "object"},
        {"properties", QJsonObject{{"text", QJsonObject{{"type", "string"}}}}},
        {"required", QJsonArray{"text"}}});
    add("pending", "列出待答问题。", QJsonObject{{"type", "object"}, {"properties", QJsonObject{}}});
    add("health", "宿主健康状态。", QJsonObject{{"type", "object"}, {"properties", QJsonObject{}}});
    return QJsonObject{{"tools", tools}};
}

static QJsonObject toolCall(const QJsonObject &params) {
    const QString name = params.value("name").toString();
    const QJsonObject a = params.value("arguments").toObject();
    QJsonObject out;
    if (name == "ask") {
        QString why;
        if (!validateAsk(a, &why)) return {{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", dumps(badRequest(why))}}}},
                                           {"isError", true}};
        out = callDaemon({{"op", "ask"}, {"timeout_s", a.value("timeout_s").toInt(90)}, {"request", a}},
                         a.value("timeout_s").toInt(90) + 5);
    } else if (name == "health") {
        out = callDaemon({{"op", "health"}}, 5);
    } else if (name == "pending") {
        out = callDaemon({{"op", "pending"}}, 5);
    } else if (name == "notify") {
        const QString wav = QCoreApplication::applicationDirPath() + "/../notify/voices/need_you.wav";
        QProcess::startDetached("pw-play", {wav});
        out = {{"status", "ok"}};
    } else {
        out = {{"status", "error"}, {"error", "unknown tool " + name}};
    }
    return QJsonObject{{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", dumps(out)}}}},
                       {"isError", out.value("status").toString() == "error"}};
}

static int runMcp() {
    QTextStream in(stdin), out(stdout);
    for (QString line; in.readLineInto(&line);) {
        if (line.trimmed().isEmpty()) continue;
        const QJsonObject msg = QJsonDocument::fromJson(line.toUtf8()).object();
        const QString method = msg.value("method").toString();
        const QJsonValue id = msg.value("id");
        if (method.startsWith("notifications/")) continue;

        QJsonObject resp{{"jsonrpc", "2.0"}, {"id", id}};
        if (method == "initialize") {
            resp["result"] = QJsonObject{
                {"protocolVersion", "2024-11-05"},
                {"capabilities", QJsonObject{{"tools", QJsonObject{}}}},
                {"serverInfo", QJsonObject{{"name", "ask-gateway"}, {"version", "0.4"}}}};
        } else if (method == "tools/list") {
            resp["result"] = toolSchemas();
        } else if (method == "tools/call") {
            resp["result"] = toolCall(msg.value("params").toObject());
        } else if (method == "ping") {
            resp["result"] = QJsonObject{};
        } else {
            resp["error"] = QJsonObject{{"code", -32601}, {"message", "method not found: " + method}};
        }
        out << dumps(resp) << '\n';
        out.flush();
    }
    return 0;
}

#include "askd.moc"


// 读请求体：文件直接读；"-" 只读到第一个完整 JSON 对象就返回，
// 不再等 stdin EOF —— 避免上游把管道开着（如 cat req; sleep N | ...）时把自己挂死。
static QByteArray readReqBody(const QString &arg, bool *ok) {
    *ok = true;
    if (arg != "-") { QFile f(arg); if (!f.open(QIODevice::ReadOnly)) { *ok = false; return {}; } return f.readAll(); }
    QByteArray raw;
    while (raw.size() < 65536) {
        fd_set rf; FD_ZERO(&rf); FD_SET(0, &rf);
        struct timeval tv{3, 0};
        const int n = select(1, &rf, nullptr, nullptr, &tv);
        if (n <= 0) break;                       // 3 秒没有新行就收手
        std::string line;
        if (!std::getline(std::cin, line)) break;
        raw += QByteArray(line.c_str()) + "\n";
        QJsonParseError err{};
        if (QJsonDocument::fromJson(raw, &err).isObject()) break;
    }
    if (raw.isEmpty()) *ok = false;
    return raw;
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName("ask-gateway");
    g_self = QCoreApplication::applicationFilePath();
    QStringList args = app.arguments();
    g_sock = qEnvironmentVariable("ASKD_SOCK", defaultSock());

    if (args.contains("--health")) {
        const QJsonObject r = callDaemon({{"op", "health"}}, 5);
        std::cout << dumps(r).toUtf8().constData() << std::endl;
        return r.value("status").toString() == "ok" ? 0 : 1;
    }
    if (args.contains("--mcp")) return runMcp();

    if (args.contains("--send")) {
        const QString req = args.value(args.indexOf("--send") + 1);
        bool ok = false;
        const QByteArray raw = readReqBody(req, &ok);
        if (!ok) { std::cerr << "读不到请求体" << std::endl; return 2; }
        QJsonObject reqObj = QJsonDocument::fromJson(raw).object();
        // 裸请求（没有封装层）也接受：统一包成 {op:ask, request:{...}}
        if (!reqObj.contains("request") && reqObj.value("op").toString() != "health"
            && reqObj.value("op").toString() != "pending") {
            QJsonObject inner = reqObj;
            inner.remove("op");
            reqObj = QJsonObject{{"op", "ask"}, {"request", inner}};
            if (inner.contains("timeout_s")) reqObj["timeout_s"] = inner.value("timeout_s");
        }
        const int wait_s = reqObj.value("timeout_s").toInt(reqObj.value("request").toObject().value("timeout_s").toInt(90)) + 10;

        QLocalSocket s;
        s.connectToServer(g_sock);
        if (!s.waitForConnected(2000)) {
            std::cerr << "askd 未运行：" << g_sock.toStdString() << std::endl;
            return 4;
        }
        s.write((dumps(reqObj) + "\n").toUtf8());
        s.flush();
        QElapsedTimer t; t.start();
        while (t.elapsed() < wait_s * 1000) {
            if (s.canReadLine()) {
                const QJsonObject r = QJsonDocument::fromJson(s.readLine()).object();
                std::cout << dumps(r).toUtf8().constData() << std::endl;
                const QString st = r.value("status").toString();
                return st == "ok" ? 0 : (st == "timeout" ? 3 : 2);
            }
            if (!s.waitForReadyRead(500) && s.state() == QLocalSocket::UnconnectedState) break;
        }
        std::cerr << "等待超时" << std::endl;
        return 3;
    }

    if (args.contains("--ask")) {
        const QString req = args.value(args.indexOf("--ask") + 1);
        bool ok = false;
        const QByteArray raw = readReqBody(req, &ok);
        if (!ok) { std::cout << dumps(badRequest("读不到请求体")).toUtf8().constData() << std::endl; return 2; }
        const QJsonObject askObj = QJsonDocument::fromJson(raw).object();
        QString why;
        if (!validateAsk(askObj, &why)) { std::cout << dumps(badRequest(why)).toUtf8().constData() << std::endl; return 2; }
        QJsonObject r = runWindow(askObj, 90);
        audit(askObj, r);
        std::cout << dumps(r).toUtf8().constData() << std::endl;
        return r.value("status").toString() == "ok" ? 0 : 3;
    }

    if (args.contains("--log")) {
        const int n = args.value(args.indexOf("--log") + 1).toInt();
        QFile f(logPath());
        if (!f.open(QIODevice::ReadOnly)) { std::cout << "（暂无留档）" << std::endl; return 0; }
        const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
        const int from = qMax(0, lines.size() - (n > 0 ? n : 20));
        for (int i = from; i < lines.size(); ++i) std::cout << lines[i].toUtf8().constData() << '\n';
        return 0;
    }

    if (args.contains("--daemon")) {
        QLockFile lock(g_sock + ".lock");
        if (!lock.tryLock(0)) {
            std::cerr << "[askd] already running (lock held)" << std::endl;
            return 0;
        }
        Daemon d(g_sock);
        if (!d.start()) {
            std::cerr << "listen failed: " << g_sock.toStdString() << std::endl;
            return 2;
        }
        std::cerr << "[askd] listening " << g_sock.toStdString() << std::endl;
        return app.exec();
    }

    std::cerr << "用法：askd --daemon | --mcp | --ask <req.json> | --send <req.json|-> | --health | --log [n]" << std::endl;
    return 2;
}
