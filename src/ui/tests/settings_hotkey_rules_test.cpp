#include "settings_hotkey_rules.h"

#include <QtTest>

using namespace voice::settings;

class SettingsHotkeyRulesTest : public QObject {
    Q_OBJECT

private slots:
    void normalizesFunctionKeyCase()
    {
        QString error;
        QCOMPARE(normalizeRecordingHotkey(QStringLiteral("f8"), &error), QStringLiteral("F8"));
        QVERIFY(error.isEmpty());
    }

    void normalizesModifierOrder()
    {
        QString error;
        QCOMPARE(normalizeRecordingHotkey(QStringLiteral("alt+ctrl+v"), &error),
                 QStringLiteral("Control+Alt+V"));
        QVERIFY(error.isEmpty());
    }

    void keepsShiftWithFunctionKey()
    {
        QCOMPARE(normalizeRecordingHotkey(QStringLiteral("shift+f8")), QStringLiteral("Shift+F8"));
    }

    void allowsSingleModifier()
    {
        QCOMPARE(normalizeRecordingHotkey(QStringLiteral("Control")), QStringLiteral("Control"));
    }

    void rejectsMultipleModifiersOnly()
    {
        QString error;
        QVERIFY(normalizeRecordingHotkey(QStringLiteral("Control+Alt"), &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void rejectsLetterWithoutStrongModifier()
    {
        QString error;
        QVERIFY(normalizeRecordingHotkey(QStringLiteral("Shift+V"), &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void allowsShiftWithStrongModifier()
    {
        QCOMPARE(normalizeRecordingHotkey(QStringLiteral("ctrl+shift+v")),
                 QStringLiteral("Control+Shift+V"));
    }

    void rejectsEscapeForRecording()
    {
        QString error;
        QVERIFY(normalizeRecordingHotkey(QStringLiteral("Escape"), &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void rejectsUnknownKey()
    {
        QString error;
        QVERIFY(normalizeRecordingHotkey(QStringLiteral("HyperKey"), &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void normalizesCancelAliases()
    {
        QCOMPARE(normalizeCancelHotkey(QStringLiteral("esc")), QStringLiteral("Escape"));
        QCOMPARE(normalizeCancelHotkey(QStringLiteral("back")), QStringLiteral("Backspace"));
        QCOMPARE(normalizeCancelHotkey(QStringLiteral("ctrl+backspace")),
                 QStringLiteral("Control+Backspace"));
    }

    void rejectsUnsupportedCancelKey()
    {
        QString error;
        QVERIFY(normalizeCancelHotkey(QStringLiteral("F8"), &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void detectsModifierOnlyAndUsage()
    {
        QVERIFY(isModifierOnlyHotkey(QStringLiteral("Control")));
        QVERIFY(!isModifierOnlyHotkey(QStringLiteral("Control+Alt+V")));
        QVERIFY(hotkeyUsesModifier(QStringLiteral("Control+Alt+V"), QStringLiteral("Control")));
        QVERIFY(!hotkeyUsesModifier(QStringLiteral("Alt+V"), QStringLiteral("Control")));
    }
};

QTEST_GUILESS_MAIN(SettingsHotkeyRulesTest)

#include "settings_hotkey_rules_test.moc"
