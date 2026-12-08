#include "settings_controller.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <sys/stat.h>

namespace {
const QString kDefaultEndpoint =
    QStringLiteral("wss://dashscope.aliyuncs.com/api-ws/v1/inference");

QString configRoot()
{
    const QString path = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    return path.isEmpty() ? QDir::homePath() + QStringLiteral("/.config") : path;
}

QString unquote(QString value)
{
    value = value.trimmed();
    if (value.size() >= 2) {
        const QChar first = value.front();
        const QChar last = value.back();
        if ((first == QLatin1Char('"') && last == QLatin1Char('"'))
            || (first == QLatin1Char('\'') && last == QLatin1Char('\''))) {
            value = value.mid(1, value.size() - 2);
        }
    }
    return value;
}

bool writePrivateFile(const QString &path, const QByteArray &data)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    if (file.write(data) != data.size()) {
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        return false;
    }
    QFile::setPermissions(path,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#ifdef Q_OS_UNIX
    // 某些文件系统/桌面环境会让 QFile::setPermissions 保留组权限；
    // 配置里含 API Key，最后用 chmod 明确收紧到 0600。
    ::chmod(path.toLocal8Bit().constData(), S_IRUSR | S_IWUSR);
#endif
    return true;
}
} // namespace

SettingsController::SettingsController(QObject *parent)
    : QObject(parent)
{
    m_statusProcess.setProcessChannelMode(QProcess::MergedChannels);
    connect(&m_statusProcess,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this,
            &SettingsController::finishStatusProcess);
    connect(&m_statusProcess, &QProcess::errorOccurred, this,
            [this](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart) {
                    setBusy(false);
                    setStatusText(QStringLiteral("无法启动 voice-stack-status"));
                }
            });

    m_statusText = QStringLiteral("点击“检查状态”读取 Fcitx5、addon、UI 与 socket 状态");
    refresh();
}

QString SettingsController::configPath() const
{
    return QDir(configRoot()).filePath(QStringLiteral("voice-stack/voice-ui.env"));
}

QString SettingsController::settingsPath() const
{
    return QDir(configRoot()).filePath(QStringLiteral("voice-stack/settings.json"));
}

void SettingsController::setTheme(const QString &theme)
{
    if (m_theme == theme)
        return;
    m_theme = theme;
    emit themeChanged();
}

void SettingsController::setEndpoint(const QString &endpoint)
{
    if (m_endpoint == endpoint)
        return;
    m_endpoint = endpoint;
    emit endpointChanged();
}

void SettingsController::refresh()
{
    readSettings();
    readEnv();
    updateMask();
    emit themeChanged();
    emit endpointChanged();
    setMessage(QStringLiteral("已读取本地配置"));
}

void SettingsController::readSettings()
{
    QFile file(settingsPath());
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject())
        return;
    const QString theme = doc.object().value(QStringLiteral("theme")).toString();
    if (theme == QLatin1String("classic")
        || theme == QLatin1String("ribbon")
        || theme == QLatin1String("aurora")) {
        m_theme = theme;
    }
}

void SettingsController::readEnv()
{
    m_key.clear();
    m_endpoint = kDefaultEndpoint;

    QFile file(configPath());
    if (!file.open(QIODevice::ReadOnly))
        return;

    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.startsWith(QLatin1String("DASHSCOPE_API_KEY="))) {
            m_key = unquote(line.mid(QStringLiteral("DASHSCOPE_API_KEY=").size()));
        } else if (line.startsWith(QLatin1String("QWEN_ASR_ENDPOINT="))) {
            const QString value =
                unquote(line.mid(QStringLiteral("QWEN_ASR_ENDPOINT=").size()));
            if (!value.isEmpty())
                m_endpoint = value;
        }
    }
}

bool SettingsController::writeEnv(const QString &apiKey, const QString &endpoint)
{
    QStringList lines;
    QFile file(configPath());
    if (file.open(QIODevice::ReadOnly)) {
        while (!file.atEnd())
            lines.append(QString::fromUtf8(file.readLine()).trimmed());
    }

    QStringList output;
    bool keyWritten = false;
    bool endpointWritten = false;
    for (const QString &line : lines) {
        if (line.startsWith(QLatin1String("DASHSCOPE_API_KEY="))) {
            if (!keyWritten)
                output.append(QStringLiteral("DASHSCOPE_API_KEY=") + apiKey);
            keyWritten = true;
        } else if (line.startsWith(QLatin1String("QWEN_ASR_ENDPOINT="))) {
            if (!endpointWritten)
                output.append(QStringLiteral("QWEN_ASR_ENDPOINT=") + endpoint);
            endpointWritten = true;
        } else if (!line.isEmpty()) {
            output.append(line);
        }
    }
    if (!keyWritten)
        output.append(QStringLiteral("DASHSCOPE_API_KEY=") + apiKey);
    if (!endpointWritten)
        output.append(QStringLiteral("QWEN_ASR_ENDPOINT=") + endpoint);

    QDir().mkpath(QFileInfo(configPath()).absolutePath());
    return writePrivateFile(configPath(),
                            (output.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8());
}

bool SettingsController::writeSettings(const QString &theme)
{
    QJsonObject object;
    object.insert(QStringLiteral("theme"), theme);
    QDir().mkpath(QFileInfo(settingsPath()).absolutePath());
    return writePrivateFile(settingsPath(),
                            QJsonDocument(object).toJson(QJsonDocument::Indented));
}

bool SettingsController::save(const QString &theme,
                              const QString &apiKey,
                              const QString &endpoint)
{
    const QString normalizedTheme = theme.trimmed();
    if (normalizedTheme != QLatin1String("classic")
        && normalizedTheme != QLatin1String("ribbon")
        && normalizedTheme != QLatin1String("aurora")) {
        setMessage(QStringLiteral("保存失败：未知主题"));
        return false;
    }

    const QString normalizedEndpoint = endpoint.trimmed();
    if (normalizedEndpoint.isEmpty()
        || (!normalizedEndpoint.startsWith(QLatin1String("ws://"))
            && !normalizedEndpoint.startsWith(QLatin1String("wss://")))) {
        setMessage(QStringLiteral("保存失败：Endpoint 必须以 ws:// 或 wss:// 开头"));
        return false;
    }

    const QString key = apiKey.trimmed().isEmpty() ? m_key : apiKey.trimmed();
    if (key.isEmpty()) {
        setMessage(QStringLiteral("保存失败：请填写 API Key"));
        return false;
    }

    if (!writeSettings(normalizedTheme)) {
        setMessage(QStringLiteral("保存失败：无法写入 ") + settingsPath());
        return false;
    }
    if (!writeEnv(key, normalizedEndpoint)) {
        setMessage(QStringLiteral("保存失败：无法写入 ") + configPath());
        return false;
    }

    m_theme = normalizedTheme;
    m_endpoint = normalizedEndpoint;
    m_key = key;
    updateMask();
    emit themeChanged();
    emit endpointChanged();
    setMessage(QStringLiteral("已保存；点击“重启服务”后生效"));
    return true;
}

void SettingsController::updateMask()
{
    m_hasKey = !m_key.isEmpty();
    if (!m_hasKey) {
        m_apiKeyMasked.clear();
    } else if (m_key.size() <= 4) {
        m_apiKeyMasked = QStringLiteral("••••");
    } else {
        m_apiKeyMasked = QStringLiteral("••••") + m_key.right(4);
    }
    emit keyChanged();
}

QString SettingsController::statusBinary() const
{
    const QString override = qEnvironmentVariable("VOICE_STACK_STATUS_BIN");
    if (!override.isEmpty() && QFileInfo::exists(override))
        return override;

    const QString found = QStandardPaths::findExecutable(QStringLiteral("voice-stack-status"));
    if (!found.isEmpty())
        return found;

    const QString fallback = QStringLiteral("/usr/local/bin/voice-stack-status");
    return QFileInfo::exists(fallback) ? fallback : QString();
}

void SettingsController::checkStatus()
{
    if (m_busy)
        return;
    const QString binary = statusBinary();
    if (binary.isEmpty()) {
        setStatusText(QStringLiteral("未找到 voice-stack-status；请先安装 Voice Stack"));
        return;
    }

    setBusy(true);
    setStatusText(QStringLiteral("检查中…"));
    m_statusProcess.setProgram(binary);
    m_statusProcess.setArguments({});
    m_statusProcess.start();
    if (!m_statusProcess.waitForStarted(1000)) {
        setBusy(false);
        setStatusText(QStringLiteral("无法启动 voice-stack-status"));
    }
}

void SettingsController::finishStatusProcess(int exitCode, QProcess::ExitStatus status)
{
    QString output = QString::fromUtf8(m_statusProcess.readAllStandardOutput()).trimmed();
    if (output.isEmpty()) {
        output = status == QProcess::NormalExit
                     ? QStringLiteral("检查完成，退出码 %1").arg(exitCode)
                     : QStringLiteral("检查进程异常退出");
    }
    setBusy(false);
    setStatusText(output);
}

void SettingsController::restartService()
{
    const QString systemctl = QStandardPaths::findExecutable(QStringLiteral("systemctl"));
    if (systemctl.isEmpty()) {
        setMessage(QStringLiteral("未找到 systemctl，无法重启服务"));
        return;
    }

    const bool ok = QProcess::startDetached(systemctl,
                                            {QStringLiteral("--user"),
                                             QStringLiteral("restart"),
                                             QStringLiteral("voice-stack-ui.service")});
    if (!ok) {
        setMessage(QStringLiteral("重启请求失败"));
        return;
    }
    setMessage(QStringLiteral("已请求重启服务；稍后会自动检查状态"));
    QTimer::singleShot(1200, this, &SettingsController::checkStatus);
}

void SettingsController::setMessage(const QString &message)
{
    if (m_message == message)
        return;
    m_message = message;
    emit messageChanged();
}

void SettingsController::setStatusText(const QString &text)
{
    if (m_statusText == text)
        return;
    m_statusText = text;
    emit statusTextChanged();
}

void SettingsController::setBusy(bool busy)
{
    if (m_busy == busy)
        return;
    m_busy = busy;
    emit busyChanged();
}
