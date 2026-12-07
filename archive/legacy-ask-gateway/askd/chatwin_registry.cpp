#include "chatwin_registry.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>

static const char *kDoubao = "/usr/local/bin/doubao";

QJsonObject RegEntry::toJson() const {
    return QJsonObject{{"uuid", uuid}, {"cli", cli}, {"title", title}, {"cwd", cwd},
                       {"created", created}, {"lastActive", lastActive}, {"mode", mode},
                       {"dead", dead}};
}

RegEntry RegEntry::fromJson(const QJsonObject &o) {
    RegEntry e;
    e.uuid = o.value("uuid").toString();
    e.cli = o.value("cli").toString();
    e.title = o.value("title").toString();
    e.cwd = o.value("cwd").toString();
    e.created = o.value("created").toString();
    e.lastActive = o.value("lastActive").toString();
    e.mode = o.value("mode").toString();
    e.dead = o.value("dead").toBool();
    return e;
}

// 会话转录与登记簿同放在 ~/.local/share/chatwin/ 下。
QString SessionRegistry::histDir() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + "/chatwin/sessions";
}

QString SessionRegistry::regPath() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
        + "/chatwin/registry.json";
}

SessionRegistry::SessionRegistry(QObject *parent) : QObject(parent) { reload(); }

void SessionRegistry::reload() {
    m_entries.clear();
    QFile f(regPath());
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonArray a = QJsonDocument::fromJson(f.readAll()).object().value("sessions").toArray();
    f.close();
    for (const QJsonValue &v : a) {
        const RegEntry e = RegEntry::fromJson(v.toObject());
        if (!e.uuid.isEmpty()) m_entries.append(e);
    }
}

void SessionRegistry::save() {
    const QString p = regPath();
    QDir().mkpath(QFileInfo(p).absolutePath());
    QJsonArray a;
    for (const RegEntry &e : m_entries) a.append(e.toJson());
    QFile f(p);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
    QJsonObject root{{"v", 1},
                     {"updated", QDateTime::currentDateTime().toString(Qt::ISODate)},
                     {"sessions", a}};
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    f.close();
    QFile::setPermissions(p, QFile::ReadOwner | QFile::WriteOwner);
}

RegEntry SessionRegistry::findUuid(const QString &uuid) const {
    for (const RegEntry &e : m_entries)
        if (e.uuid == uuid) return e;
    return {};
}

RegEntry *SessionRegistry::findPtr(const QString &uuid) {
    for (RegEntry &e : m_entries)
        if (e.uuid == uuid) return &e;
    return nullptr;
}

// ---- CLI 侧 ----

QVector<CliSession> SessionRegistry::cliList(int limit) {
    QVector<CliSession> out;
    QProcess p;
    p.start(QString::fromLatin1(kDoubao), {"--list", "--limit", QString::number(limit)});
    if (!p.waitForFinished(20000)) {
        p.kill();
        return out;
    }
    const QString text = QString::fromUtf8(p.readAllStandardOutput());
    static const QRegularExpression re(QStringLiteral("^(\\d{6,})\\s{2}(.*)$"));
    for (const QString &ln : text.split('\n')) {
        const QRegularExpressionMatch m = re.match(ln);
        if (!m.hasMatch()) continue;
        out.append(CliSession{m.captured(1), m.captured(2).trimmed()});
    }
    return out;
}

QStringList SessionRegistry::cliIds(int limit) {
    QStringList ids;
    for (const CliSession &s : cliList(limit)) ids.append(s.id);
    ids.sort();
    return ids;
}

bool SessionRegistry::cliRename(const QString &cliId, const QString &title, QString *err) {
    if (cliId.isEmpty() || title.isEmpty()) return false;
    QProcess p;
    p.start(QString::fromLatin1(kDoubao), {"rename", cliId, title});
    if (!p.waitForFinished(20000)) {
        p.kill();
        if (err) *err = QStringLiteral("timeout");
        return false;
    }
    if (err) *err = QString::fromUtf8(p.readAllStandardError() + p.readAllStandardOutput()).trimmed();
    return p.exitCode() == 0;
}

bool SessionRegistry::cliDelete(const QString &cliId) {
    if (cliId.isEmpty()) return false;
    QProcess p;
    p.start(QString::fromLatin1(kDoubao), {"delete", cliId, "--yes"});
    if (!p.waitForFinished(30000)) {
        p.kill();
        return false;
    }
    return p.exitCode() == 0;
}

// ---- 绑定 ----

static QString norm(const QString &s) {
    QString t = s;
    t.remove(QRegularExpression(QStringLiteral("\\s+")));
    return t;
}

// 标题是首句的截断版本，用“短的那个是否等于长的那段前缀”来判同一句话。
static int titleScore(const QString &cliTitle, const QString &firstText) {
    const QString a = norm(cliTitle);
    const QString b = norm(firstText);
    if (a.isEmpty() || b.isEmpty()) return 0;
    if (a == b) return 100;
    if (b.startsWith(a)) return 90;     // CLI 截断了首句
    if (a.startsWith(b)) return 80;
    // 中文没有空格切词，退回按公共前缀长度打分
    int n = 0;
    while (n < a.size() && n < b.size() && a.at(n) == b.at(n)) ++n;
    if (n >= 6) return 40 + qMin(n, 30);
    return 0;
}

QString SessionRegistry::bind(const QString &uuid, const QString &cwd, const QString &firstText,
                              const QStringList &before) {
    if (uuid.isEmpty()) return {};

    // 已有绑定就直接复用（同一会话第二句不该再绑一次）
    if (const RegEntry *e = findPtr(uuid); e && !e->cli.isEmpty()) return e->cli;

    QVector<CliSession> list;
    QVector<CliSession> fresh;
    // 首句刚发出去时服务端可能还没落库，轮询两次再定。
    for (int attempt = 0; attempt < 3; ++attempt) {
        list = cliList(50);
        fresh.clear();
        for (const CliSession &s : list)
            if (!before.contains(s.id)) fresh.append(s);
        if (!fresh.isEmpty()) break;
        QProcess::execute("/bin/sleep", {"1.2"});
    }
    if (fresh.isEmpty()) return {};   // 没新东西：调用方据此写 note

    CliSession pick;
    if (fresh.size() == 1) {
        pick = fresh.first();
    } else {
        int best = -1;
        for (const CliSession &s : fresh) {
            const int sc = titleScore(s.title, firstText);
            if (sc > best) { best = sc; pick = s; }
        }
        if (best <= 0) return {};     // 多个候选且都对不上首句：宁可不绑，不错绑
    }

    const QString now = QDateTime::currentDateTime().toString(Qt::ISODate);
    RegEntry *slot = findPtr(uuid);
    if (slot) {
        slot->cli = pick.id;
        slot->title = pick.title.isEmpty() ? firstText.left(24) : pick.title;
        slot->cwd = cwd;
        slot->lastActive = now;
    } else {
        RegEntry ne;
        ne.uuid = uuid;
        ne.cli = pick.id;
        ne.title = pick.title.isEmpty() ? firstText.left(24) : pick.title;
        ne.cwd = cwd;
        ne.created = now;
        ne.lastActive = now;
        m_entries.prepend(ne);
    }
    save();
    emit changed();
    return pick.id;
}

void SessionRegistry::touch(const QString &uuid, const QString &mode) {
    if (RegEntry *e = findPtr(uuid)) {
        e->lastActive = QDateTime::currentDateTime().toString(Qt::ISODate);
        if (!mode.isEmpty()) e->mode = mode;
        save();
        emit changed();
        return;
    }
    RegEntry e;
    e.uuid = uuid;
    e.created = e.lastActive = QDateTime::currentDateTime().toString(Qt::ISODate);
    e.mode = mode;
    m_entries.prepend(e);
    save();
    emit changed();
}

bool SessionRegistry::setCwd(const QString &uuid, const QString &cwd) {
    RegEntry *e = findPtr(uuid);
    if (!e || cwd.isEmpty() || e->cwd == cwd) return false;
    e->cwd = cwd;
    save();
    return true;
}

bool SessionRegistry::setTitle(const QString &uuid, const QString &title) {
    // 只落本地。服务端同步由 ChatBridge::renameSessionTo 负责：
    // 那边要区分 not_found（云端已删，是事实）和真正的失败（网络/权限），
    // 混在这里会让“改不了服务端就别改本地”把用户刚起的名字丢掉。
    RegEntry *e = findPtr(uuid);
    if (!e) return false;
    e->title = title;
    save();
    emit changed();
    return true;
}

bool SessionRegistry::setDead(const QString &uuid, bool dead) {
    RegEntry *e = findPtr(uuid);
    if (!e || e->dead == dead) return false;
    e->dead = dead;
    save();
    emit changed();
    return true;
}

int SessionRegistry::syncDeadFromServer(const QStringList &serverIds) {
    if (serverIds.isEmpty()) return 0;   // 列表拿不到就别乱标，宁可保持现状
    int n = 0;
    for (RegEntry &e : m_entries) {
        if (e.cli.isEmpty()) continue;
        const bool alive = serverIds.contains(e.cli);
        if (alive == !e.dead) continue;
        e.dead = !alive;
        ++n;
    }
    if (n) { save(); emit changed(); }
    return n;
}

bool SessionRegistry::forget(const QString &uuid, bool deleteOnServer) {
    RegEntry *e = findPtr(uuid);
    if (!e) return false;
    if (deleteOnServer && !e->cli.isEmpty()) {
        if (!cliDelete(e->cli)) return false;
    }
    const QString cli = e->cli;
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].uuid == uuid) { m_entries.removeAt(i); break; }
    }
    // 本地转录一并清掉，避免 --resume 回放出已删除的会话
    if (!cli.isEmpty()) QFile::remove(histDir() + "/" + cli + ".jsonl");
    QFile::remove(histDir() + "/" + uuid + ".jsonl");
    save();
    emit changed();
    return true;
}
