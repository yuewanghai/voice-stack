// chatwin_bridge.h —— 页面与 C++ 之间的 QWebChannel 桥
//
// 页面只调一组方法；所有回推都走一个 ev(json) 信号，页面按 t 字段分派。
// 会话管理（列表 / 接回 / 删除 / 模式）在这一层汇合：ACP 管运行时，CLI 管服务端记录。
#pragma once
#include <functional>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QStringList>

class AcpClient;
class SessionRegistry;

class ChatBridge : public QObject {
    Q_OBJECT
public:
    explicit ChatBridge(AcpClient *acp, SessionRegistry *reg, QObject *parent = nullptr);

    // 对话
    Q_INVOKABLE void userSend(const QString &text);
    Q_INVOKABLE void userInterrupt(const QString &text);
    Q_INVOKABLE void stop();
    Q_INVOKABLE void interrupt();               // 打断本轮，队列保留
    Q_INVOKABLE void sendNow(const QString &text);   // 立即打断并发出这条
    Q_INVOKABLE void dropQueued(int index);     // 撤掉队列里的一条
    Q_INVOKABLE void permAnswer(const QString &rid, const QString &decision);

    // 会话管理
    Q_INVOKABLE void refreshSessions();
    Q_INVOKABLE void newSession();
    Q_INVOKABLE void openSession(const QString &uuid);
    Q_INVOKABLE void deleteSession(const QString &uuid);
    Q_INVOKABLE void renameSessionTo(const QString &uuid, const QString &title); // 改名：页面给输入框，这里落盘 + 同步服务端
    Q_INVOKABLE void copyText(const QString &text);        // 代码块“复制”走系统剪贴板
    // 产物预览：候选路径由页面从回答里提取，这里负责“是不是真有这个文件、在不在本会话目录里”
    Q_INVOKABLE QString probeFiles(const QString &jsonPaths);
    Q_INVOKABLE void openPreview(const QString &path);
    void setPreviewOpener(std::function<bool(const QString &)> f) { m_openPreview = std::move(f); }
    // 右侧预览面板：开合由页面按钮驱动，状态回推给页面点亮按钮
    void setPanelHooks(std::function<void()> toggle, std::function<bool()> isOpen) {
        m_panelToggle = std::move(toggle); m_panelIsOpen = std::move(isOpen); }
    Q_INVOKABLE bool panelToggle();
    Q_INVOKABLE bool panelSideOpen();
    Q_INVOKABLE void setMode(const QString &mode);
    Q_INVOKABLE void setConfig(const QString &configId, const QString &value);
    // 界面自己的偏好（侧栏折叠、上次缩放等）：只认 chatwin_ 前缀，别让页面改到别的键
    Q_INVOKABLE QString uiPref(const QString &key);
    Q_INVOKABLE void setUiPref(const QString &key, const QString &value);

    // 工作空间（cwd）
    Q_INVOKABLE void newSessionAt(const QString &cwd);          // 以这个目录开新会话
    Q_INVOKABLE void openSessionAt(const QString &uuid, const QString &cwd); // 用指定目录接回
    Q_INVOKABLE void setDefaultCwd(const QString &cwd);         // 只改默认，不动当前会话
    Q_INVOKABLE QString pickDir(const QString &start);          // 系统目录选择框

    void push(const QJsonObject &ev);
    void setAutoAllow(bool on) { m_autoAllow = on; }
    void setLogPath(const QString &p) { m_logPath = p; }
    void setReplay(const QJsonArray &a) { m_replay = a; }
    Q_INVOKABLE QString replay() const;
    void setCwd(const QString &cwd) { m_cwd = cwd; }
    void setHistDir(const QString &d) { m_histDir = d; }

signals:
    void ev(const QString &json);
    void userSent();

private:
    void flushQueue();
    void pushQueue();
    QJsonArray queueItems() const;
    void note(const QString &text);
    void emitSessions();
    void doBind();
    void pushDir();
    void rememberDir(const QString &path);
    QString defaultCwd() const;
    void loadModelMeta();
    QJsonObject cfgEvent(const QJsonArray &opts) const;

    AcpClient *m_acp;
    SessionRegistry *m_reg;
    QStringList m_queue;
    QString m_pendingAfterCancel;   // 打断后要补发的那条
    bool m_cancelling = false;
    bool m_autoAllow = false;
    QString m_logPath;
    QJsonArray m_replay;
    QHash<QString, QString> m_cmdById;
    QString m_cwd;
    QString m_histDir;
    std::function<bool(const QString &)> m_openPreview;
    std::function<void()> m_panelToggle;
    std::function<bool()> m_panelIsOpen;
    bool m_hasMsgs = false;   // 本会话是否已经发过话：决定工作空间是可选还是只读

    // 模型下拉的“真数据”补充：ACP 只给 name/value，档位与默认标记要从 CLI 取一次。
    QJsonObject m_modelMeta;        // { "<id>": {"e":[...], "d":1} }
    QJsonArray m_lastCfg;           // 最近一次 configOptions，meta 到位后补发
    QString m_modelLast;            // 本机最后一次主动选择的模型（跨会话记忆）

    // 绑定状态：首句发出去后拍快照差，只在第一轮结束时做一次
    QStringList m_snapshot;        // ready 时的 CLI 会话 id 集合
    QString m_current;             // 当前 ACP uuid
    QString m_firstText;
    bool m_needBind = false;
};
