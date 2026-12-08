#include "settings_controller.h"
#include "secret_store.h"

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
const QString kDefaultRecordingHotkey = QStringLiteral("F8");
const QString kDefaultSettingsHotkey = QStringLiteral("Control+Alt+V");

QString normalizeHotkey(const QString &input, QString *error)
{
    const QString value = input.trimmed();
    if (value.isEmpty()) {
        if (error)
            *error = QStringLiteral("快捷键不能为空");
        return {};
    }

    QStringList modifiers;
    QString key;
    for (const QString &rawPart : value.split(QLatin1Char('+'), Qt::SkipEmptyParts)) {
        const QString part = rawPart.trimmed();
        const QString lower = part.toLower();
        if (lower == QLatin1String("ctrl") || lower == QLatin1String("control")) {
            if (!modifiers.contains(QStringLiteral("Control")))
                modifiers.append(QStringLiteral("Control"));
        } else if (lower == QLatin1String("alt")) {
            if (!modifiers.contains(QStringLiteral("Alt")))
                modifiers.append(QStringLiteral("Alt"));
        } else if (lower == QLatin1String("shift")) {
            if (!modifiers.contains(QStringLiteral("Shift")))
                modifiers.append(QStringLiteral("Shift"));
        } else if (lower == QLatin1String("super")
                   || lower == QLatin1String("meta")
                   || lower == QLatin1String("win")) {
            if (!modifiers.contains(QStringLiteral("Super")))
                modifiers.append(QStringLiteral("Super"));
        } else if (key.isEmpty()) {
            key = part;
        } else {
            if (error)
                *error = QStringLiteral("快捷键只能包含一个非修饰键");
            return {};
        }
    }

    if (key.isEmpty()) {
        if (error)
            *error = QStringLiteral("快捷键缺少主按键");
        return {};
    }

    QString canonicalKey;
    const QString lowerKey = key.toLower();
    if (lowerKey == QLatin1String("escape") || lowerKey == QLatin1String("esc")) {
        if (error)
            *error = QStringLiteral("Esc 保留给取消录音，不能设为快捷键");
        return {};
    }
    static const QStringList namedKeys = {
        QStringLiteral("space"), QStringLiteral("comma"), QStringLiteral("period"),
        QStringLiteral("slash"), QStringLiteral("semicolon"), QStringLiteral("colon"),
        QStringLiteral("minus"), QStringLiteral("equal"), QStringLiteral("tab"),
        QStringLiteral("return"), QStringLiteral("backspace"),
    };
    if (key.size() == 1 && key.at(0).unicode() < 128
        && key.at(0).isLetterOrNumber()) {
        canonicalKey = key.toUpper();
    } else if (lowerKey.size() >= 2 && lowerKey.at(0) == QLatin1Char('f')
               && lowerKey.mid(1).toInt() >= 1
               && lowerKey.mid(1).toInt() <= 24
               && QString::number(lowerKey.mid(1).toInt()) == lowerKey.mid(1)) {
        canonicalKey = QStringLiteral("F") + lowerKey.mid(1);
    } else if (namedKeys.contains(lowerKey)) {
        canonicalKey = lowerKey;
    } else {
        if (error)
            *error = QStringLiteral("不支持的按键：") + key;
        return {};
    }

    const bool isFunctionKey = canonicalKey.startsWith(QLatin1Char('F'))
                               && canonicalKey.size() >= 2
                               && canonicalKey.mid(1).toInt() >= 1;
    const bool hasStrongModifier = modifiers.contains(QStringLiteral("Control"))
                                   || modifiers.contains(QStringLiteral("Alt"))
                                   || modifiers.contains(QStringLiteral("Super"));
    if (!hasStrongModifier && !isFunctionKey) {
        if (error)
            *error = QStringLiteral("字母/数字快捷键必须包含 Ctrl、Alt 或 Super，或改用 F1–F24");
        return {};
    }

    QStringList ordered;
    for (const QString &modifier : {QStringLiteral("Control"), QStringLiteral("Alt"),
                                    QStringLiteral("Shift"), QStringLiteral("Super")}) {
        if (modifiers.contains(modifier))
            ordered.append(modifier);
    }
    ordered.append(canonicalKey);
    return ordered.join(QLatin1Char('+'));
}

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

QString SettingsController::keyStorageLabel() const
{
    if (m_keyStorage == QLatin1String("keyring"))
        return QStringLiteral("系统密钥环（Secret Service）");
    return QStringLiteral("本地配置文件（0600）");
}

QString SettingsController::modelName() const
{
    return QStringLiteral("Qwen-Audio-3.1-ASR-Flash-Message");
}

QString SettingsController::modelUrl() const
{
    return QStringLiteral("https://bailian.console.aliyun.com/");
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

void SettingsController::refresh()
{
    readSettings();
    readEnv();
    updateMask();
    emit themeChanged();
    emit hotkeysChanged();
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
    const QJsonObject object = doc.object();
    const QString theme = object.value(QStringLiteral("theme")).toString();
    if (theme == QLatin1String("classic")
        || theme == QLatin1String("ribbon")
        || theme == QLatin1String("aurora")) {
        m_theme = theme;
    }

    QString error;
    const QString recording = normalizeHotkey(
        object.value(QStringLiteral("recording_hotkey")).toString(), &error);
    if (!recording.isEmpty())
        m_recordingHotkey = recording;
    const QString settings = normalizeHotkey(
        object.value(QStringLiteral("settings_hotkey")).toString(), &error);
    if (!settings.isEmpty())
        m_settingsHotkey = settings;
}

void SettingsController::readEnv()
{
    m_key.clear();
    m_endpoint = kDefaultEndpoint;

    QString envKey;
    QFile file(configPath());
    if (file.open(QIODevice::ReadOnly)) {
        while (!file.atEnd()) {
            const QString line = QString::fromUtf8(file.readLine()).trimmed();
            if (line.startsWith(QLatin1String("DASHSCOPE_API_KEY="))) {
                envKey = unquote(line.mid(QStringLiteral("DASHSCOPE_API_KEY=").size()));
            } else if (line.startsWith(QLatin1String("QWEN_ASR_ENDPOINT="))) {
                const QString value =
                    unquote(line.mid(QStringLiteral("QWEN_ASR_ENDPOINT=").size()));
                if (!value.isEmpty())
                    m_endpoint = value;
            }
        }
    }

    QString keyringError;
    const QString keyringKey = SecretStore::lookupApiKey(&keyringError);
    if (!keyringKey.isEmpty()) {
        m_key = keyringKey;
        m_keyStorage = QStringLiteral("keyring");
    } else if (!envKey.isEmpty()) {
        m_key = envKey;
        m_keyStorage = QStringLiteral("env");
    } else {
        m_keyStorage = SecretStore::isAvailable() ? QStringLiteral("keyring")
                                                  : QStringLiteral("env");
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

bool SettingsController::writeSettings(const QString &theme,
                                       const QString &recordingHotkey,
                                       const QString &settingsHotkey)
{
    QJsonObject object;
    object.insert(QStringLiteral("theme"), theme);
    object.insert(QStringLiteral("recording_hotkey"), recordingHotkey);
    object.insert(QStringLiteral("settings_hotkey"), settingsHotkey);
    QDir().mkpath(QFileInfo(settingsPath()).absolutePath());
    return writePrivateFile(settingsPath(),
                            QJsonDocument(object).toJson(QJsonDocument::Indented));
}

bool SettingsController::save(const QString &theme,
                              const QString &apiKey,
                              const QString &recordingHotkey,
                              const QString &settingsHotkey)
{
    const QString normalizedTheme = theme.trimmed();
    if (normalizedTheme != QLatin1String("classic")
        && normalizedTheme != QLatin1String("ribbon")
        && normalizedTheme != QLatin1String("aurora")) {
        setMessage(QStringLiteral("保存失败：未知主题"));
        return false;
    }

    QString hotkeyError;
    const QString normalizedRecording =
        normalizeHotkey(recordingHotkey, &hotkeyError);
    if (normalizedRecording.isEmpty()) {
        setMessage(QStringLiteral("保存失败：录音快捷键 ") + hotkeyError);
        return false;
    }
    const QString normalizedSettings =
        normalizeHotkey(settingsHotkey, &hotkeyError);
    if (normalizedSettings.isEmpty()) {
        setMessage(QStringLiteral("保存失败：设置快捷键 ") + hotkeyError);
        return false;
    }
    if (normalizedRecording == normalizedSettings) {
        setMessage(QStringLiteral("保存失败：录音快捷键和设置快捷键不能相同"));
        return false;
    }

    const QString key = apiKey.trimmed().isEmpty() ? m_key : apiKey.trimmed();
    if (key.isEmpty()) {
        setMessage(QStringLiteral("保存失败：请填写 API Key"));
        return false;
    }

    if (!writeSettings(normalizedTheme, normalizedRecording, normalizedSettings)) {
        setMessage(QStringLiteral("保存失败：无法写入 ") + settingsPath());
        return false;
    }

    // 优先写入系统密钥环；不可用时回退到 0600 的本地 env 文件。
    QString storage = QStringLiteral("env");
    QString envKey = key;
    QString keyringError;
    if (SecretStore::storeApiKey(key, &keyringError)) {
        storage = QStringLiteral("keyring");
        envKey.clear();
    }

    if (!writeEnv(envKey, m_endpoint)) {
        setMessage(QStringLiteral("保存失败：无法写入 ") + configPath());
        return false;
    }

    m_theme = normalizedTheme;
    m_key = key;
    m_keyStorage = storage;
    m_recordingHotkey = normalizedRecording;
    m_settingsHotkey = normalizedSettings;
    updateMask();
    emit themeChanged();
    emit hotkeysChanged();
    if (storage == QLatin1String("keyring")) {
        setMessage(QStringLiteral("已保存到系统密钥环；点击“重启服务”后生效"));
    } else {
        setMessage(QStringLiteral("已保存到本地配置文件（0600）；点击“重启服务”后生效"));
    }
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
