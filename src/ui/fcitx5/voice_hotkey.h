#ifndef VOICE_BROKER_HOTKEY_H
#define VOICE_BROKER_HOTKEY_H

#include <fcitx-utils/key.h>

#include <QString>

namespace voice::broker {

/** settings.json 中的三个热键原始值；缺省值与设置 UI 保持一致。 */
struct HotkeyConfig {
    QString recording = QStringLiteral("F8");
    QString settings = QStringLiteral("Control+Alt+V");
    QString cancel = QStringLiteral("Escape");
};

/** 从配置根目录读取 settings.json；缺失/损坏时返回默认值。 */
HotkeyConfig loadHotkeyConfig(const QString &configRoot);

/** 解析、去重、回退后的最终按键。 */
struct ResolvedHotkeys {
    fcitx::Key recording;
    fcitx::Key settings;
    fcitx::Key cancel;
    bool settingsDisabled = false;
    bool cancelFallback = false;
};

ResolvedHotkeys resolveHotkeys(const HotkeyConfig &config);

/** 录音/设置热键：单修饰键映射到左侧键，其余交给 fcitx Key 解析。 */
fcitx::Key parseRecordingHotkey(const QString &value);

/** 取消热键：兼容配置里常见的 Backspace/Escape 别名。 */
fcitx::Key parseCancelHotkey(const QString &value);

/** 单修饰键要左右等价；组合键仍走 fcitx 的 check()。 */
bool keyMatches(const fcitx::Key &event, const fcitx::Key &configured);

/** 单修饰键录音与以该修饰键开头的组合键不能同时生效。 */
bool modifierOnlyConflict(const QString &a, const QString &b);

} // namespace voice::broker

#endif // VOICE_BROKER_HOTKEY_H
