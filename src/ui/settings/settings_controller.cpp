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
const QString kDefaultRecordingHotkey = QStringLiteral("F8");
const QString kDefaultSettingsHotkey = QStringLiteral("Control+Alt+V");
const QString kDefaultCancelHotkey = QStringLiteral("Escape");

bool isModifierOnlyHotkey(const QString &value)
{
    return value == QLatin1String("Control") || value == QLatin1String("Alt")
           || value == QLatin1String("Shift") || value == QLatin1String("Super");
}

bool hotkeyUsesModifier(const QString &value, const QString &modifier)
{
    return value == modifier || value.startsWith(modifier + QLatin1Char('+'));
}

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
        // 允许单个修饰键作为快捷键；多个修饰键（如 Control+Alt）不合法，
        // 因为它们没有明确的“主按键”，容易和其它快捷键产生歧义。
        if (modifiers.size() == 1) {
            return modifiers.first();
        }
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
        QStringLiteral("insert"),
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
        canonicalKey = lowerKey == QLatin1String("insert") ? QStringLiteral("Insert")
                                                           : lowerKey;
    } else {
        if (error)
            *error = QStringLiteral("不支持的按键：") + key;
        return {};
    }

    const bool isFunctionKey = canonicalKey.startsWith(QLatin1Char('F'))
                               && canonicalKey.size() >= 2
                               && canonicalKey.mid(1).toInt() >= 1;
    const bool isInsert = canonicalKey == QLatin1String("Insert");
    const bool hasStrongModifier = modifiers.contains(QStringLiteral("Control"))
                                   || modifiers.contains(QStringLiteral("Alt"))
                                   || modifiers.contains(QStringLiteral("Super"));
    if (!hasStrongModifier && !isFunctionKey && !isInsert) {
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

QString normalizeCancelHotkey(const QString &input, QString *error)
{
    const QString value = input.trimmed();
    if (value.isEmpty()) {
        if (error)
            *error = QStringLiteral("取消键不能为空");
        return {};
    }
    const QString lower = value.toLower();
    if (lower == QLatin1String("escape") || lower == QLatin1String("esc"))
        return QStringLiteral("Escape");
    if (lower == QLatin1String("backspace") || lower == QLatin1String("back"))
        return QStringLiteral("Backspace");
    if (lower == QLatin1String("control+backspace")
        || lower == QLatin1String("ctrl+backspace")) {
        return QStringLiteral("Control+Backspace");
    }
    if (error)
        *error = QStringLiteral("取消键只支持 Esc、Backspace、Ctrl+Backspace");
    return {};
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
    refreshSystemToggles();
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
    const QString cancel = normalizeCancelHotkey(
        object.value(QStringLiteral("cancel_hotkey")).toString(), &error);
    m_cancelHotkey = cancel.isEmpty() ? kDefaultCancelHotkey : cancel;

    // 默认实时采集：只把音频留在本地 ring，按键后才上传/识别。
    m_realtimeCapture = object.value(QStringLiteral("realtime_capture")).toBool(true);
    emit realtimeCaptureChanged();

    const QString separator = object.value(QStringLiteral("sentence_separator")).toString();
    m_sentenceSeparator = (separator == QLatin1String("space")
                           || separator == QLatin1String("period"))
        ? separator : QStringLiteral("newline");
    emit sentenceSeparatorChanged();
}

void SettingsController::readEnv()
{
    m_key.clear();

    QString envKey;
    QFile file(configPath());
    if (file.open(QIODevice::ReadOnly)) {
        while (!file.atEnd()) {
            const QString line = QString::fromUtf8(file.readLine()).trimmed();
            if (line.startsWith(QLatin1String("DASHSCOPE_API_KEY="))) {
                envKey = unquote(line.mid(QStringLiteral("DASHSCOPE_API_KEY=").size()));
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

bool SettingsController::writeEnv(const QString &apiKey)
{
    QStringList lines;
    QFile file(configPath());
    if (file.open(QIODevice::ReadOnly)) {
        while (!file.atEnd())
            lines.append(QString::fromUtf8(file.readLine()).trimmed());
    }

    QStringList output;
    bool keyWritten = false;
    for (const QString &line : lines) {
        if (line.startsWith(QLatin1String("DASHSCOPE_API_KEY="))) {
            if (!keyWritten)
                output.append(QStringLiteral("DASHSCOPE_API_KEY=") + apiKey);
            keyWritten = true;
        } else if (line.startsWith(QLatin1String("QWEN_ASR_ENDPOINT="))) {
            // 产品不再暴露 Endpoint；旧文件里的这一行在下次保存时清掉。
        } else if (!line.isEmpty()) {
            output.append(line);
        }
    }
    if (!keyWritten)
        output.append(QStringLiteral("DASHSCOPE_API_KEY=") + apiKey);

    QDir().mkpath(QFileInfo(configPath()).absolutePath());
    return writePrivateFile(configPath(),
                            (output.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8());
}

bool SettingsController::writeSettings(const QString &theme,
                                       const QString &recordingHotkey,
                                       const QString &settingsHotkey,
                                       const QString &cancelHotkey)
{
    // 从现有对象出发，保留 realtime_capture 等不在本页表单里的字段。
    QJsonObject object;
    QFile existing(settingsPath());
    if (existing.open(QIODevice::ReadOnly)) {
        const QJsonDocument doc = QJsonDocument::fromJson(existing.readAll());
        if (doc.isObject())
            object = doc.object();
    }
    object.insert(QStringLiteral("theme"), theme);
    object.insert(QStringLiteral("recording_hotkey"), recordingHotkey);
    object.insert(QStringLiteral("settings_hotkey"), settingsHotkey);
    object.insert(QStringLiteral("cancel_hotkey"), cancelHotkey);
    QDir().mkpath(QFileInfo(settingsPath()).absolutePath());
    return writePrivateFile(settingsPath(),
                            QJsonDocument(object).toJson(QJsonDocument::Indented));
}

bool SettingsController::save(const QString &theme,
                              const QString &apiKey,
                              const QString &recordingHotkey,
                              const QString &settingsHotkey,
                              const QString &cancelHotkey)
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
    const QString normalizedCancel =
        normalizeCancelHotkey(cancelHotkey, &hotkeyError);
    if (normalizedCancel.isEmpty()) {
        setMessage(QStringLiteral("保存失败：取消键 ") + hotkeyError);
        return false;
    }
    if (normalizedRecording == normalizedSettings) {
        setMessage(QStringLiteral("保存失败：录音快捷键和设置快捷键不能相同"));
        return false;
    }
    if (normalizedCancel == normalizedRecording
        || normalizedCancel == normalizedSettings) {
        setMessage(QStringLiteral("保存失败：取消键不能与录音或设置快捷键相同"));
        return false;
    }
    // 单个修饰键只用于录音。设置键若也只用 Ctrl/Alt，会在每次按修饰键时弹窗。
    if (isModifierOnlyHotkey(normalizedSettings)) {
        setMessage(QStringLiteral("保存失败：设置快捷键不能只用单个修饰键"));
        return false;
    }
    if ((isModifierOnlyHotkey(normalizedRecording)
         && hotkeyUsesModifier(normalizedSettings, normalizedRecording))
        || (isModifierOnlyHotkey(normalizedSettings)
            && hotkeyUsesModifier(normalizedRecording, normalizedSettings))) {
        setMessage(QStringLiteral("保存失败：单个修饰键不能与另一个快捷键共用同一个修饰键"));
        return false;
    }

    const QString key = apiKey.trimmed().isEmpty() ? m_key : apiKey.trimmed();
    if (key.isEmpty()) {
        setMessage(QStringLiteral("保存失败：请填写 API Key"));
        return false;
    }

    if (!writeSettings(normalizedTheme, normalizedRecording, normalizedSettings,
                       normalizedCancel)) {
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

    if (!writeEnv(envKey)) {
        setMessage(QStringLiteral("保存失败：无法写入 ") + configPath());
        return false;
    }

    m_theme = normalizedTheme;
    m_key = key;
    m_keyStorage = storage;
    m_recordingHotkey = normalizedRecording;
    m_settingsHotkey = normalizedSettings;
    m_cancelHotkey = normalizedCancel;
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

bool SettingsController::runUserSystemctl(const QStringList &args, QString *output) const
{
    const QString systemctl = QStandardPaths::findExecutable(QStringLiteral("systemctl"));
    if (systemctl.isEmpty())
        return false;
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(systemctl, QStringList{QStringLiteral("--user")} + args);
    if (!process.waitForStarted(1000))
        return false;
    process.waitForFinished(3000);
    if (output)
        *output = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

QString SettingsController::autostartOverridePath() const
{
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
           + QStringLiteral("/autostart/voice-stack-ui.desktop");
}

QString SettingsController::watchdogDropInPath() const
{
    return QStandardPaths::writableLocation(QStandardPaths::ConfigLocation)
           + QStringLiteral("/systemd/user/voice-stack-ui.service.d/restart.conf");
}

void SettingsController::refreshSystemToggles()
{
    const QString systemAutostart =
        QStringLiteral("/etc/xdg/autostart/voice-stack-ui.desktop");
    const QString override = autostartOverridePath();

    bool hiddenOverride = false;
    QFile overrideFile(override);
    if (overrideFile.open(QIODevice::ReadOnly)) {
        const QString content = QString::fromUtf8(overrideFile.readAll());
        hiddenOverride = content.contains(QStringLiteral("X-Voice-Stack-Override=true"))
                         && content.contains(QStringLiteral("Hidden=true"));
    }

    if (QFileInfo::exists(systemAutostart)) {
        m_autostartEnabled = !hiddenOverride;
    } else if (QFileInfo::exists(override)) {
        m_autostartEnabled = !hiddenOverride;
    } else {
        QString output;
        runUserSystemctl({QStringLiteral("is-enabled"), QStringLiteral("voice-stack-ui.service")},
                         &output);
        m_autostartEnabled = output.contains(QStringLiteral("enabled"));
    }

    m_watchdogEnabled = true;
    QFile dropIn(watchdogDropInPath());
    if (dropIn.open(QIODevice::ReadOnly)) {
        const QString content = QString::fromUtf8(dropIn.readAll());
        if (content.contains(QStringLiteral("Restart=no")))
            m_watchdogEnabled = false;
    }
    emit systemTogglesChanged();
}

void SettingsController::setRealtimeCapture(bool enabled)
{
    if (m_realtimeCapture == enabled)
        return;

    QJsonObject object;
    QFile existing(settingsPath());
    if (existing.open(QIODevice::ReadOnly)) {
        const QJsonDocument doc = QJsonDocument::fromJson(existing.readAll());
        if (doc.isObject())
            object = doc.object();
    }
    object.insert(QStringLiteral("realtime_capture"), enabled);
    if (object.value(QStringLiteral("theme")).toString().isEmpty())
        object.insert(QStringLiteral("theme"), m_theme);
    if (object.value(QStringLiteral("recording_hotkey")).toString().isEmpty())
        object.insert(QStringLiteral("recording_hotkey"), m_recordingHotkey);
    if (object.value(QStringLiteral("settings_hotkey")).toString().isEmpty())
        object.insert(QStringLiteral("settings_hotkey"), m_settingsHotkey);
    if (object.value(QStringLiteral("cancel_hotkey")).toString().isEmpty())
        object.insert(QStringLiteral("cancel_hotkey"), m_cancelHotkey);
    QDir().mkpath(QFileInfo(settingsPath()).absolutePath());
    if (!writePrivateFile(settingsPath(),
                          QJsonDocument(object).toJson(QJsonDocument::Indented))) {
        setMessage(QStringLiteral("保存失败：无法写入 ") + settingsPath());
        return;
    }

    m_realtimeCapture = enabled;
    emit realtimeCaptureChanged();
    if (enabled) {
        setMessage(QStringLiteral("已开启实时采集：空闲只保留最近 1 秒，按键后才上传；重启服务后生效"));
    } else {
        setMessage(QStringLiteral("已关闭实时采集：空闲会真正停止麦克风；重启服务后生效"));
    }
}

void SettingsController::setSentenceSeparator(const QString &separator)
{
    QString normalized = separator.trimmed();
    if (normalized != QLatin1String("space") && normalized != QLatin1String("period")) {
        normalized = QStringLiteral("newline");
    }
    if (m_sentenceSeparator == normalized)
        return;

    QJsonObject object;
    QFile existing(settingsPath());
    if (existing.open(QIODevice::ReadOnly)) {
        const QJsonDocument doc = QJsonDocument::fromJson(existing.readAll());
        if (doc.isObject())
            object = doc.object();
    }
    object.insert(QStringLiteral("sentence_separator"), normalized);
    if (object.value(QStringLiteral("theme")).toString().isEmpty())
        object.insert(QStringLiteral("theme"), m_theme);
    if (object.value(QStringLiteral("recording_hotkey")).toString().isEmpty())
        object.insert(QStringLiteral("recording_hotkey"), m_recordingHotkey);
    if (object.value(QStringLiteral("settings_hotkey")).toString().isEmpty())
        object.insert(QStringLiteral("settings_hotkey"), m_settingsHotkey);
    if (object.value(QStringLiteral("cancel_hotkey")).toString().isEmpty())
        object.insert(QStringLiteral("cancel_hotkey"), m_cancelHotkey);
    QDir().mkpath(QFileInfo(settingsPath()).absolutePath());
    if (!writePrivateFile(settingsPath(),
                          QJsonDocument(object).toJson(QJsonDocument::Indented))) {
        setMessage(QStringLiteral("保存失败：无法写入 ") + settingsPath());
        return;
    }

    m_sentenceSeparator = normalized;
    emit sentenceSeparatorChanged();
    setMessage(QStringLiteral("已更新句间拼接方式；重启服务后生效"));
}

void SettingsController::setAutostartEnabled(bool enabled)
{
    const QString override = autostartOverridePath();
    QDir().mkpath(QFileInfo(override).absolutePath());

    if (enabled) {
        QFile existing(override);
        if (existing.open(QIODevice::ReadOnly)
            && QString::fromUtf8(existing.readAll()).contains(
                   QStringLiteral("X-Voice-Stack-Override=true"))) {
            existing.close();
            QFile::remove(override);
        }

        // 系统级安装已经提供 /etc/xdg/autostart；只有缺它时才补 per-user 入口。
        if (!QFileInfo::exists(QStringLiteral("/etc/xdg/autostart/voice-stack-ui.desktop"))
            && !QFileInfo::exists(override)) {
            const QString autostartBin =
                QStandardPaths::findExecutable(QStringLiteral("voice-stack-autostart"));
            const QString exec = autostartBin.isEmpty()
                                     ? QStringLiteral("/usr/local/bin/voice-ui --real --broker")
                                     : autostartBin;
            const QString desktop =
                QStringLiteral("[Desktop Entry]\nType=Application\nName=Voice Stack\n"
                               "Comment=Linux 原生语音输入\nExec=") + exec
                + QStringLiteral("\nTerminal=false\nNoDisplay=true\n"
                                 "X-GNOME-Autostart-enabled=true\n");
            writePrivateFile(override, desktop.toUtf8());
        }
        runUserSystemctl({QStringLiteral("enable"), QStringLiteral("voice-stack-ui.service")});
        setMessage(QStringLiteral("已开启开机自启；下次登录生效"));
    } else {
        const QString desktop =
            QStringLiteral("[Desktop Entry]\nType=Application\nName=Voice Stack\n"
                           "Hidden=true\nX-Voice-Stack-Override=true\n"
                           "X-GNOME-Autostart-enabled=false\n");
        writePrivateFile(override, desktop.toUtf8());
        runUserSystemctl({QStringLiteral("disable"), QStringLiteral("voice-stack-ui.service")});
        setMessage(QStringLiteral("已关闭开机自启；当前服务不受影响"));
    }
    refreshSystemToggles();
}

void SettingsController::setWatchdogEnabled(bool enabled)
{
    const QString path = watchdogDropInPath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    const QString content = enabled
        ? QStringLiteral("[Service]\nRestart=on-failure\nRestartSec=2\n")
        : QStringLiteral("[Service]\nRestart=no\nRestartSec=2\n");
    if (!writePrivateFile(path, content.toUtf8())) {
        setMessage(QStringLiteral("保存失败：无法写入守护配置"));
        return;
    }
    runUserSystemctl({QStringLiteral("daemon-reload")});
    setMessage(enabled ? QStringLiteral("已开启异常退出自动拉起；下次服务启动生效")
                       : QStringLiteral("已关闭异常退出自动拉起；下次服务启动生效"));
    refreshSystemToggles();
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
