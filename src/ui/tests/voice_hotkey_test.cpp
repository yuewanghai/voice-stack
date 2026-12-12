#include "voice_hotkey.h"

#include <fcitx-utils/key.h>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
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

    void loadMissingConfigUsesDefaults()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const HotkeyConfig config = loadHotkeyConfig(dir.path());
        QCOMPARE(config.recording, QStringLiteral("F8"));
        QCOMPARE(config.settings, QStringLiteral("Control+Alt+V"));
        QCOMPARE(config.cancel, QStringLiteral("Escape"));
    }

    void loadPartialConfigOverridesOnlyPresentKeys()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        writeSettings(dir.path(),
                      QStringLiteral(R"({"recording_hotkey":"F9"})"));

        const HotkeyConfig config = loadHotkeyConfig(dir.path());
        QCOMPARE(config.recording, QStringLiteral("F9"));
        QCOMPARE(config.settings, QStringLiteral("Control+Alt+V"));
        QCOMPARE(config.cancel, QStringLiteral("Escape"));
    }

    void loadBrokenConfigFallsBackToDefaults()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QDir(dir.path()).mkpath(QStringLiteral("voice-stack"));
        QFile file(QDir(dir.path()).filePath(QStringLiteral("voice-stack/settings.json")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("{not json");
        file.close();

        const HotkeyConfig config = loadHotkeyConfig(dir.path());
        QCOMPARE(config.recording, QStringLiteral("F8"));
        QCOMPARE(config.settings, QStringLiteral("Control+Alt+V"));
        QCOMPARE(config.cancel, QStringLiteral("Escape"));
    }

    void defaultsResolveToStableKeys()
    {
        const ResolvedHotkeys keys = resolveHotkeys(HotkeyConfig{});
        QCOMPARE(keys.recording.sym(), FcitxKey_F8);
        QCOMPARE(keys.cancel.sym(), FcitxKey_Escape);
        QVERIFY(keys.settings.isValid());
        QVERIFY(!keys.settingsDisabled);
        QVERIFY(!keys.cancelFallback);
    }

    void invalidRecordingFallsBackToF8()
    {
        HotkeyConfig config;
        config.recording = QStringLiteral("NotAKey");
        const ResolvedHotkeys keys = resolveHotkeys(config);
        QCOMPARE(keys.recording.sym(), FcitxKey_F8);
    }

    void modifierOnlySettingsFallsBackToCombo()
    {
        HotkeyConfig config;
        config.settings = QStringLiteral("Control");
        const ResolvedHotkeys keys = resolveHotkeys(config);
        QVERIFY(keys.settings.isValid());
        QVERIFY(!keys.settings.isModifier());
        QVERIFY(!keys.settingsDisabled);
    }

    void modifierConflictDisablesSettings()
    {
        HotkeyConfig config;
        config.recording = QStringLiteral("Control");
        config.settings = QStringLiteral("Control+Alt+V");
        const ResolvedHotkeys keys = resolveHotkeys(config);
        QVERIFY(keys.settingsDisabled);
        QVERIFY(!keys.settings.isValid());
    }

    void sameRecordingAndSettingsFallsBackToDefaultCombo()
    {
        HotkeyConfig config;
        config.recording = QStringLiteral("F8");
        config.settings = QStringLiteral("F8");
        const ResolvedHotkeys keys = resolveHotkeys(config);
        QVERIFY(keys.settings.isValid());
        QVERIFY(!keys.settingsDisabled);
        QVERIFY(keys.settings.normalize() != keys.recording.normalize());
    }

    void defaultComboRecordingDisablesSettings()
    {
        HotkeyConfig config;
        config.recording = QStringLiteral("Control+Alt+V");
        config.settings = QStringLiteral("Control+Alt+V");
        const ResolvedHotkeys keys = resolveHotkeys(config);
        QVERIFY(keys.settingsDisabled);
        QVERIFY(!keys.settings.isValid());
    }

    void cancelCollisionFallsBackToEscape()
    {
        HotkeyConfig config;
        config.recording = QStringLiteral("F8");
        config.cancel = QStringLiteral("F8");
        const ResolvedHotkeys keys = resolveHotkeys(config);
        QCOMPARE(keys.cancel.sym(), FcitxKey_Escape);
        QVERIFY(keys.cancelFallback);
    }

private:
    static void writeSettings(const QString &root, const QString &json)
    {
        QDir(root).mkpath(QStringLiteral("voice-stack"));
        QFile file(QDir(root).filePath(QStringLiteral("voice-stack/settings.json")));
        if (!file.open(QIODevice::WriteOnly)) {
            QFAIL("cannot write settings.json");
        }
        file.write(json.toUtf8());
        file.close();
    }
};

QTEST_GUILESS_MAIN(VoiceHotkeyTest)

#include "voice_hotkey_test.moc"
