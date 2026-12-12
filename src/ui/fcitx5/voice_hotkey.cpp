#include "voice_hotkey.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

namespace voice::broker {

HotkeyConfig loadHotkeyConfig(const QString &configRoot)
{
    HotkeyConfig config;
    QFile file(QDir(configRoot).filePath(QStringLiteral("voice-stack/settings.json")));
    if (!file.open(QIODevice::ReadOnly)) {
        return config;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) {
        return config;
    }
    const QJsonObject object = doc.object();
    const QString recording = object.value(QStringLiteral("recording_hotkey")).toString();
    if (!recording.isEmpty())
        config.recording = recording;
    const QString settings = object.value(QStringLiteral("settings_hotkey")).toString();
    if (!settings.isEmpty())
        config.settings = settings;
    const QString cancel = object.value(QStringLiteral("cancel_hotkey")).toString();
    if (!cancel.isEmpty())
        config.cancel = cancel;
    return config;
}

ResolvedHotkeys resolveHotkeys(const HotkeyConfig &config)
{
    ResolvedHotkeys result;
    result.recording = parseRecordingHotkey(config.recording);
    if (!result.recording.isValid())
        result.recording = fcitx::Key(FcitxKey_F8);

    result.settings = parseRecordingHotkey(config.settings);
    // 设置键只用单个修饰键会在每次按 Ctrl/Alt 时弹窗，视为无效配置。
    if (!result.settings.isValid() || result.settings.isModifier())
        result.settings = parseRecordingHotkey(QStringLiteral("Control+Alt+V"));
    if (modifierOnlyConflict(config.recording, config.settings)) {
        result.settings = fcitx::Key();
        result.settingsDisabled = true;
    } else if (result.settings.normalize() == result.recording.normalize()) {
        result.settings = parseRecordingHotkey(QStringLiteral("Control+Alt+V"));
    }
    if (result.settings.normalize() == result.recording.normalize()) {
        // 配置文件被手工改成同一个键时，宁可关闭设置键，也不要让录音键被抢走。
        result.settings = fcitx::Key();
        result.settingsDisabled = true;
    }

    result.cancel = parseCancelHotkey(config.cancel);
    if (!result.cancel.isValid())
        result.cancel = fcitx::Key(FcitxKey_Escape);
    if (result.cancel.normalize() == result.recording.normalize()
        || result.cancel.normalize() == result.settings.normalize()) {
        result.cancel = fcitx::Key(FcitxKey_Escape);
        result.cancelFallback = true;
    }

    result.recording = result.recording.normalize();
    result.settings = result.settings.normalize();
    result.cancel = result.cancel.normalize();
    return result;
}

fcitx::Key parseRecordingHotkey(const QString &value)
{
    if (value == QLatin1String("Control"))
        return fcitx::Key(FcitxKey_Control_L);
    if (value == QLatin1String("Alt"))
        return fcitx::Key(FcitxKey_Alt_L);
    if (value == QLatin1String("Shift"))
        return fcitx::Key(FcitxKey_Shift_L);
    if (value == QLatin1String("Super"))
        return fcitx::Key(FcitxKey_Super_L);
    return fcitx::Key(value.toStdString());
}

fcitx::Key parseCancelHotkey(const QString &value)
{
    const QString trimmed = value.trimmed();
    const QString lower = trimmed.toLower();
    if (lower == QLatin1String("backspace") || lower == QLatin1String("back"))
        return fcitx::Key(FcitxKey_BackSpace);
    if (lower == QLatin1String("control+backspace")
        || lower == QLatin1String("ctrl+backspace")) {
        return fcitx::Key(FcitxKey_BackSpace, fcitx::KeyState::Ctrl);
    }
    if (lower == QLatin1String("escape") || lower == QLatin1String("esc"))
        return fcitx::Key(FcitxKey_Escape);
    return fcitx::Key(trimmed.toStdString());
}

bool keyMatches(const fcitx::Key &event, const fcitx::Key &configured)
{
    if (!configured.isValid())
        return false;
    if (configured.isModifier()) {
        const auto sym = configured.sym();
        if (sym == FcitxKey_Control_L || sym == FcitxKey_Control_R)
            return event.sym() == FcitxKey_Control_L || event.sym() == FcitxKey_Control_R;
        if (sym == FcitxKey_Alt_L || sym == FcitxKey_Alt_R)
            return event.sym() == FcitxKey_Alt_L || event.sym() == FcitxKey_Alt_R;
        if (sym == FcitxKey_Shift_L || sym == FcitxKey_Shift_R)
            return event.sym() == FcitxKey_Shift_L || event.sym() == FcitxKey_Shift_R;
        if (sym == FcitxKey_Super_L || sym == FcitxKey_Super_R
            || sym == FcitxKey_Meta_L || sym == FcitxKey_Meta_R)
            return event.sym() == FcitxKey_Super_L || event.sym() == FcitxKey_Super_R
                   || event.sym() == FcitxKey_Meta_L || event.sym() == FcitxKey_Meta_R;
    }
    return event.check(configured);
}

bool modifierOnlyConflict(const QString &a, const QString &b)
{
    auto modifierOnly = [](const QString &value) {
        return value == QLatin1String("Control") || value == QLatin1String("Alt")
               || value == QLatin1String("Shift") || value == QLatin1String("Super");
    };
    auto uses = [](const QString &value, const QString &modifier) {
        return value == modifier || value.startsWith(modifier + QLatin1Char('+'));
    };
    return (modifierOnly(a) && uses(b, a)) || (modifierOnly(b) && uses(a, b));
}

} // namespace voice::broker
