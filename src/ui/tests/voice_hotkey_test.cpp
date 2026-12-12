#include "voice_hotkey.h"

#include <fcitx-utils/key.h>

#include <QtTest>

using namespace voice::broker;

class VoiceHotkeyTest : public QObject {
    Q_OBJECT

private slots:
    void parsesModifierAliases()
    {
        QCOMPARE(parseRecordingHotkey(QStringLiteral("Control")).sym(), FcitxKey_Control_L);
        QCOMPARE(parseRecordingHotkey(QStringLiteral("Alt")).sym(), FcitxKey_Alt_L);
        QCOMPARE(parseRecordingHotkey(QStringLiteral("Shift")).sym(), FcitxKey_Shift_L);
        QCOMPARE(parseRecordingHotkey(QStringLiteral("Super")).sym(), FcitxKey_Super_L);
    }

    void parsesFunctionKey()
    {
        const fcitx::Key key = parseRecordingHotkey(QStringLiteral("F8"));
        QVERIFY(key.isValid());
        QCOMPARE(key.sym(), FcitxKey_F8);
    }

    void parsesCancelAliases()
    {
        QCOMPARE(parseCancelHotkey(QStringLiteral("backspace")).sym(), FcitxKey_BackSpace);
        QCOMPARE(parseCancelHotkey(QStringLiteral("back")).sym(), FcitxKey_BackSpace);
        QCOMPARE(parseCancelHotkey(QStringLiteral("esc")).sym(), FcitxKey_Escape);
        QCOMPARE(parseCancelHotkey(QStringLiteral("escape")).sym(), FcitxKey_Escape);
    }

    void parsesCtrlBackspace()
    {
        const fcitx::Key key = parseCancelHotkey(QStringLiteral("ctrl+backspace"));
        QCOMPARE(key.sym(), FcitxKey_BackSpace);
        QVERIFY(key.states().testAny(fcitx::KeyState::Ctrl));
    }

    void modifierMatchesBothSides()
    {
        const fcitx::Key configured = parseRecordingHotkey(QStringLiteral("Control"));
        QVERIFY(keyMatches(fcitx::Key(FcitxKey_Control_L), configured));
        QVERIFY(keyMatches(fcitx::Key(FcitxKey_Control_R), configured));
        QVERIFY(!keyMatches(fcitx::Key(FcitxKey_Shift_L), configured));
    }

    void comboDoesNotMatchSingleModifier()
    {
        const fcitx::Key configured = parseRecordingHotkey(QStringLiteral("Control+Alt+V"));
        QVERIFY(keyMatches(
            fcitx::Key(FcitxKey_V,
                       fcitx::KeyStates{fcitx::KeyState::Ctrl, fcitx::KeyState::Alt}),
            configured));
        QVERIFY(!keyMatches(fcitx::Key(FcitxKey_Control_L), configured));
    }

    void invalidConfiguredKeyNeverMatches()
    {
        QVERIFY(!keyMatches(fcitx::Key(FcitxKey_F8), fcitx::Key()));
    }

    void detectsModifierOnlyConflict()
    {
        QVERIFY(modifierOnlyConflict(QStringLiteral("Control"),
                                    QStringLiteral("Control+Alt+V")));
        QVERIFY(modifierOnlyConflict(QStringLiteral("Alt+F8"),
                                    QStringLiteral("Alt")));
        QVERIFY(!modifierOnlyConflict(QStringLiteral("F8"),
                                     QStringLiteral("Control+Alt+V")));
        QVERIFY(!modifierOnlyConflict(QStringLiteral("Control"),
                                     QStringLiteral("Alt+F8")));
    }
};

QTEST_GUILESS_MAIN(VoiceHotkeyTest)

#include "voice_hotkey_test.moc"
