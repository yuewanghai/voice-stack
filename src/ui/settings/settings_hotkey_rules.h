#ifndef VOICE_SETTINGS_HOTKEY_RULES_H
#define VOICE_SETTINGS_HOTKEY_RULES_H

#include <QString>

namespace voice::settings {

inline const QString kDefaultRecordingHotkey = QStringLiteral("F8");
inline const QString kDefaultSettingsHotkey = QStringLiteral("Control+Alt+V");
inline const QString kDefaultCancelHotkey = QStringLiteral("Escape");

bool isModifierOnlyHotkey(const QString &value);
bool hotkeyUsesModifier(const QString &value, const QString &modifier);

/**
 * 把用户输入归一化成 C++/addon 都能稳定比较的形式。
 * 空字符串表示非法；error 可选，用于设置页回显。
 */
QString normalizeRecordingHotkey(const QString &input, QString *error = nullptr);
QString normalizeCancelHotkey(const QString &input, QString *error = nullptr);

} // namespace voice::settings

#endif // VOICE_SETTINGS_HOTKEY_RULES_H
