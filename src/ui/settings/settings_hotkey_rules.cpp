#include "settings_hotkey_rules.h"

#include <QStringList>

namespace voice::settings {

bool isModifierOnlyHotkey(const QString &value)
{
    return value == QLatin1String("Control") || value == QLatin1String("Alt")
           || value == QLatin1String("Shift") || value == QLatin1String("Super");
}

bool hotkeyUsesModifier(const QString &value, const QString &modifier)
{
    return value == modifier || value.startsWith(modifier + QLatin1Char('+'));
}

QString normalizeRecordingHotkey(const QString &input, QString *error)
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

} // namespace voice::settings
