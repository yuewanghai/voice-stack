// chatwin_registry.h —— ACP 会话与服务端会话的登记簿
//
// 两套 ID 不相通：ACP 给 uuid（进程内句柄，重启后靠 session/load 接回），
// CLI 给数字串（服务端会话的真实标识，--list/--export/delete/rename 都吃这个）。
// 这里负责把两者绑在一起，并落盘到 ~/.local/share/chatwin/registry.json。
#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

struct CliSession {
    QString id;      // 数字串
    QString title;   // 服务端记录的首句标题
};

struct RegEntry {
    QString uuid;
    QString cli;
    QString title;
    QString cwd;
    QString created;    // ISO
    QString lastActive; // ISO
    QString mode;
    bool dead = false;   // 服务端已经没有这条会话了（本地还留着记录）

    QJsonObject toJson() const;
    static RegEntry fromJson(const QJsonObject &o);
    bool isEmpty() const { return uuid.isEmpty(); }
};

class SessionRegistry : public QObject {
    Q_OBJECT
public:
    explicit SessionRegistry(QObject *parent = nullptr);

    // 路径与读写
    static QString regPath();
    static QString histDir();
    void reload();
    QVector<RegEntry> entries() const { return m_entries; }
    RegEntry findUuid(const QString &uuid) const;

    // CLI 侧（同步调用，单次约 0.4~0.6 s，只在会话边界用）
    static QVector<CliSession> cliList(int limit = 50);
    static QStringList cliIds(int limit = 50);
    static bool cliRename(const QString &cliId, const QString &title, QString *err = nullptr);
    static bool cliDelete(const QString &cliId);

    // 绑定：首句落库后做快照差分，新冒出的那个数字 ID 就是这条 uuid 的另一半。
    // before 是会话开始前拍下的 id 集合；返回空串表示没绑上（会写 note 说明原因）。
    QString bind(const QString &uuid, const QString &cwd, const QString &firstText,
                 const QStringList &before);

    void touch(const QString &uuid, const QString &mode = QString());
    bool setTitle(const QString &uuid, const QString &title);
    bool setCwd(const QString &uuid, const QString &cwd);   // 服务端回读到的真实目录，用来修正旧记录
    bool forget(const QString &uuid, bool deleteOnServer);
    bool setDead(const QString &uuid, bool dead);

    // 服务端存在性同步：把 --list 里没有的本地记录标成 dead，重新出现的清掉标记。
    // 只认“在不在”，不动标题——标题是用户可能刚改过的，服务端那份是旧的。
    int syncDeadFromServer(const QStringList &serverIds);

signals:
    void changed();

private:
    void save();
    RegEntry *findPtr(const QString &uuid);

    QVector<RegEntry> m_entries;
};
