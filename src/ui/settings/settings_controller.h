#pragma once

#include <QObject>
#include <QProcess>
#include <QString>

// 图形化设置后端：只做“读写用户配置 + 调系统服务”，不持有会话状态，
// 也不把 API Key 暴露给 QML（QML 只拿到掩码）。
class SettingsController : public QObject
{
    Q_OBJECT

    Q_PROPERTY(QString theme READ theme WRITE setTheme NOTIFY themeChanged)
    Q_PROPERTY(QString apiKeyMasked READ apiKeyMasked NOTIFY keyChanged)
    Q_PROPERTY(bool hasKey READ hasKey NOTIFY keyChanged)
    Q_PROPERTY(QString recordingHotkey READ recordingHotkey NOTIFY hotkeysChanged)
    Q_PROPERTY(QString settingsHotkey READ settingsHotkey NOTIFY hotkeysChanged)
    Q_PROPERTY(QString cancelHotkey READ cancelHotkey NOTIFY hotkeysChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusTextChanged)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool autostartEnabled READ autostartEnabled NOTIFY systemTogglesChanged)
    Q_PROPERTY(bool watchdogEnabled READ watchdogEnabled NOTIFY systemTogglesChanged)
    Q_PROPERTY(bool realtimeCapture READ realtimeCapture NOTIFY realtimeCaptureChanged)
    Q_PROPERTY(QString sentenceSeparator READ sentenceSeparator NOTIFY sentenceSeparatorChanged)
    Q_PROPERTY(QString keyStorageLabel READ keyStorageLabel NOTIFY keyChanged)
    Q_PROPERTY(QString modelName READ modelName CONSTANT)
    Q_PROPERTY(QString modelUrl READ modelUrl CONSTANT)
    Q_PROPERTY(QString appVersion READ appVersion CONSTANT)
    Q_PROPERTY(QString productVersion READ productVersion CONSTANT)
    Q_PROPERTY(QString githubUrl READ githubUrl CONSTANT)
    Q_PROPERTY(QString configPath READ configPath CONSTANT)
    Q_PROPERTY(QString settingsPath READ settingsPath CONSTANT)
    Q_PROPERTY(QString windowTitle READ windowTitle WRITE setWindowTitle NOTIFY windowTitleChanged)

public:
    explicit SettingsController(QObject *parent = nullptr);

    QString theme() const { return m_theme; }
    void setTheme(const QString &theme);

    QString apiKeyMasked() const { return m_apiKeyMasked; }
    bool hasKey() const { return m_hasKey; }
    QString keyStorageLabel() const;
    QString modelName() const;
    QString modelUrl() const;
    QString appVersion() const;
    QString productVersion() const;
    QString githubUrl() const;

    QString recordingHotkey() const { return m_recordingHotkey; }
    QString settingsHotkey() const { return m_settingsHotkey; }
    QString cancelHotkey() const { return m_cancelHotkey; }

    QString statusText() const { return m_statusText; }
    QString message() const { return m_message; }
    bool busy() const { return m_busy; }
    bool autostartEnabled() const { return m_autostartEnabled; }
    bool watchdogEnabled() const { return m_watchdogEnabled; }
    bool realtimeCapture() const { return m_realtimeCapture; }
    QString sentenceSeparator() const { return m_sentenceSeparator; }

    QString configPath() const;
    QString settingsPath() const;
    QString windowTitle() const { return m_windowTitle; }
    void setWindowTitle(const QString &title);

    Q_INVOKABLE void refresh();
    Q_INVOKABLE bool save(const QString &theme,
                          const QString &apiKey,
                          const QString &recordingHotkey,
                          const QString &settingsHotkey,
                          const QString &cancelHotkey);
    Q_INVOKABLE void checkStatus();
    Q_INVOKABLE void restartService();
    Q_INVOKABLE void setAutostartEnabled(bool enabled);
    Q_INVOKABLE void setWatchdogEnabled(bool enabled);
    Q_INVOKABLE void setRealtimeCapture(bool enabled);
    Q_INVOKABLE void setSentenceSeparator(const QString &separator);
    Q_INVOKABLE void rememberSettingsPage(int page);
    int lastSettingsPage() const;

signals:
    void themeChanged();
    void keyChanged();
    void hotkeysChanged();
    void statusTextChanged();
    void messageChanged();
    void busyChanged();
    void systemTogglesChanged();
    void realtimeCaptureChanged();
    void sentenceSeparatorChanged();
    void windowTitleChanged();

private:
    void setMessage(const QString &message);
    void setStatusText(const QString &text);
    void setBusy(bool busy);
    void readSettings();
    bool writeSettings(const QString &theme,
                       const QString &recordingHotkey,
                       const QString &settingsHotkey,
                       const QString &cancelHotkey);
    void readEnv();
    bool writeEnv(const QString &apiKey);
    void updateMask();
    QString statusBinary() const;
    void finishStatusProcess(int exitCode, QProcess::ExitStatus status);
    void refreshSystemToggles();
    bool runUserSystemctl(const QStringList &args, QString *output = nullptr) const;
    QString autostartOverridePath() const;
    QString watchdogDropInPath() const;

    QString m_theme = QStringLiteral("classic");
    QString m_key;
    QString m_keyStorage = QStringLiteral("env");
    QString m_apiKeyMasked;
    bool m_hasKey = false;
    QString m_recordingHotkey = QStringLiteral("F8");
    QString m_settingsHotkey = QStringLiteral("Control+Alt+V");
    QString m_cancelHotkey = QStringLiteral("Escape");
    QString m_statusText;
    QString m_message;
    bool m_busy = false;
    bool m_autostartEnabled = true;
    bool m_watchdogEnabled = true;
    bool m_realtimeCapture = true;
    QString m_sentenceSeparator = QStringLiteral("newline");
    QString m_windowTitle;

    QProcess m_statusProcess;
};
