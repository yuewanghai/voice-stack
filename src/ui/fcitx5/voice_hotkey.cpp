#include "voice_hotkey.h"

namespace voice::broker {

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
