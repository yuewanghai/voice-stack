#include "settings_controller.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

class SettingsControllerTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void savesThemeAndKeyWithoutExposingKey();
    void keepsKeyWhenFieldIsEmpty();
    void rejectsUnknownThemeAndBadHotkeys();
    void acceptsSingleModifierHotkey();
    void rejectsModifierOnlyConflict();
    void normalizesHotkeysAndWritesThem();
    void acceptsInsertAndBackspaceCancel();
    void realtimeCaptureDefaultsOnAndPersists();
    void sentenceSeparatorDefaultsToNewlineAndPersists();
    void exposesVersionAndGithub();
};

static void writeInitialFiles(const QString &root)
{
    const QString dir = root + QStringLiteral("/voice-stack");
    QDir().mkpath(dir);
    QFile env(dir + QStringLiteral("/voice-ui.env"));
    QVERIFY(env.open(QIODevice::WriteOnly | QIODevice::Truncate));
    env.write("DASHSCOPE_API_KEY=sk-old-1234567890\n"
              "QWEN_ASR_ENDPOINT=\"wss://old.example/ws\"\n");
    env.close();
    QFile::setPermissions(env.fileName(), QFileDevice::ReadOwner | QFileDevice::WriteOwner);

    QFile settings(dir + QStringLiteral("/settings.json"));
    QVERIFY(settings.open(QIODevice::WriteOnly | QIODevice::Truncate));
    settings.write("{\"theme\":\"aurora\"}\n");
    settings.close();
}

void SettingsControllerTest::initTestCase()
{
    // 单元测试环境没有可用的 Secret Service，显式走 0600 env 回退路径。
    qputenv("VOICE_STACK_DISABLE_KEYRING", "1");
}

void SettingsControllerTest::savesThemeAndKeyWithoutExposingKey()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QCOMPARE(controller.theme(), QStringLiteral("aurora"));
    QVERIFY(controller.hasKey());
    QCOMPARE(controller.keyStorageLabel(), QStringLiteral("本地配置文件（0600）"));
    QVERIFY(!controller.apiKeyMasked().contains(QStringLiteral("1234567890")));

    QCOMPARE(controller.recordingHotkey(), QStringLiteral("F8"));
    QCOMPARE(controller.settingsHotkey(), QStringLiteral("Control+Alt+V"));
    QVERIFY(controller.save(QStringLiteral("ribbon"),
                            QStringLiteral("sk-new-abcdefghij"),
                            QStringLiteral("F9"),
                            QStringLiteral("Control+Alt+S"),
                            QStringLiteral("Escape")));
    QCOMPARE(controller.theme(), QStringLiteral("ribbon"));
    QVERIFY(controller.apiKeyMasked().endsWith(QStringLiteral("ghij")));

    QFile settings(tmp.path() + QStringLiteral("/voice-stack/settings.json"));
    QVERIFY(settings.open(QIODevice::ReadOnly));
    const QJsonObject object = QJsonDocument::fromJson(settings.readAll()).object();
    QCOMPARE(object.value(QStringLiteral("theme")).toString(), QStringLiteral("ribbon"));
    QCOMPARE(object.value(QStringLiteral("recording_hotkey")).toString(), QStringLiteral("F9"));
    QCOMPARE(object.value(QStringLiteral("settings_hotkey")).toString(), QStringLiteral("Control+Alt+S"));

    QFile env(tmp.path() + QStringLiteral("/voice-stack/voice-ui.env"));
    QVERIFY(env.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(env.readAll());
    QVERIFY(text.contains(QStringLiteral("DASHSCOPE_API_KEY=sk-new-abcdefghij")));
    QVERIFY(!text.contains(QStringLiteral("QWEN_ASR_ENDPOINT=")));
    QVERIFY(!text.contains(QStringLiteral("old.example")));
    const QFileDevice::Permissions permissions = QFile::permissions(env.fileName());
    QVERIFY(permissions.testFlag(QFileDevice::ReadOwner));
    QVERIFY(permissions.testFlag(QFileDevice::WriteOwner));
    QVERIFY(!permissions.testFlag(QFileDevice::ReadGroup));
    QVERIFY(!permissions.testFlag(QFileDevice::WriteGroup));
    QVERIFY(!permissions.testFlag(QFileDevice::ReadOther));
    QVERIFY(!permissions.testFlag(QFileDevice::WriteOther));
}

void SettingsControllerTest::keepsKeyWhenFieldIsEmpty()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QVERIFY(controller.save(QStringLiteral("classic"),
                            QString(),
                            QStringLiteral("F8"),
                            QStringLiteral("Control+Alt+V"),
                            QStringLiteral("Escape")));

    QFile env(tmp.path() + QStringLiteral("/voice-stack/voice-ui.env"));
    QVERIFY(env.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(env.readAll());
    QVERIFY(text.contains(QStringLiteral("DASHSCOPE_API_KEY=sk-old-1234567890")));
}

void SettingsControllerTest::rejectsUnknownThemeAndBadHotkeys()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QVERIFY(!controller.save(QStringLiteral("unknown"), QString(),
                             QStringLiteral("F8"), QStringLiteral("Control+Alt+V"),
                             QStringLiteral("Escape")));
    QVERIFY(controller.message().contains(QStringLiteral("主题")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("V"), QStringLiteral("Control+Alt+V"),
                             QStringLiteral("Escape")));
    QVERIFY(controller.message().contains(QStringLiteral("Ctrl")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("Shift+V"), QStringLiteral("Control+Alt+V"),
                             QStringLiteral("Escape")));
    QVERIFY(controller.message().contains(QStringLiteral("Ctrl")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("Escape"), QStringLiteral("Control+Alt+V"),
                             QStringLiteral("Escape")));
    QVERIFY(controller.message().contains(QStringLiteral("Esc")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("F8"), QStringLiteral("F8"),
                             QStringLiteral("Escape")));
    QVERIFY(controller.message().contains(QStringLiteral("相同")));
}

void SettingsControllerTest::acceptsSingleModifierHotkey()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QVERIFY(controller.save(QStringLiteral("classic"), QString(),
                            QStringLiteral("Ctrl"),
                            QStringLiteral("F9"),
                            QStringLiteral("Escape")));
    QCOMPARE(controller.recordingHotkey(), QStringLiteral("Control"));
    QCOMPARE(controller.settingsHotkey(), QStringLiteral("F9"));
}

void SettingsControllerTest::rejectsModifierOnlyConflict()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("Control"),
                             QStringLiteral("Control+Alt+V"),
                             QStringLiteral("Escape")));
    QVERIFY(controller.message().contains(QStringLiteral("共用")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("F8"),
                             QStringLiteral("Control"),
                             QStringLiteral("Escape")));
    QVERIFY(controller.message().contains(QStringLiteral("设置快捷键")));
}

void SettingsControllerTest::normalizesHotkeysAndWritesThem()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QVERIFY(controller.save(QStringLiteral("classic"),
                            QString(),
                            QStringLiteral("Ctrl+Alt+Shift+V"),
                            QStringLiteral("f9"),
                            QStringLiteral("Escape")));
    QCOMPARE(controller.recordingHotkey(), QStringLiteral("Control+Alt+Shift+V"));
    QCOMPARE(controller.settingsHotkey(), QStringLiteral("F9"));

    QFile settings(tmp.path() + QStringLiteral("/voice-stack/settings.json"));
    QVERIFY(settings.open(QIODevice::ReadOnly));
    const QJsonObject object = QJsonDocument::fromJson(settings.readAll()).object();
    QCOMPARE(object.value(QStringLiteral("recording_hotkey")).toString(),
             QStringLiteral("Control+Alt+Shift+V"));
    QCOMPARE(object.value(QStringLiteral("settings_hotkey")).toString(),
             QStringLiteral("F9"));
}

void SettingsControllerTest::acceptsInsertAndBackspaceCancel()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QCOMPARE(controller.cancelHotkey(), QStringLiteral("Escape"));
    QVERIFY(controller.save(QStringLiteral("classic"), QString(),
                            QStringLiteral("Insert"),
                            QStringLiteral("Control+Alt+V"),
                            QStringLiteral("Backspace")));
    QCOMPARE(controller.recordingHotkey(), QStringLiteral("Insert"));
    QCOMPARE(controller.cancelHotkey(), QStringLiteral("Backspace"));

    QFile settings(tmp.path() + QStringLiteral("/voice-stack/settings.json"));
    QVERIFY(settings.open(QIODevice::ReadOnly));
    const QJsonObject object = QJsonDocument::fromJson(settings.readAll()).object();
    QCOMPARE(object.value(QStringLiteral("recording_hotkey")).toString(),
             QStringLiteral("Insert"));
    QCOMPARE(object.value(QStringLiteral("cancel_hotkey")).toString(),
             QStringLiteral("Backspace"));

    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("Insert"),
                             QStringLiteral("Control+Alt+V"),
                             QStringLiteral("Insert")));
    QVERIFY(controller.message().contains(QStringLiteral("取消键")));
}

void SettingsControllerTest::realtimeCaptureDefaultsOnAndPersists()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QVERIFY(controller.realtimeCapture());
    controller.setRealtimeCapture(false);
    QVERIFY(!controller.realtimeCapture());

    QFile settings(tmp.path() + QStringLiteral("/voice-stack/settings.json"));
    QVERIFY(settings.open(QIODevice::ReadOnly));
    const QJsonObject object = QJsonDocument::fromJson(settings.readAll()).object();
    QCOMPARE(object.value(QStringLiteral("realtime_capture")).toBool(true), false);

    // 保存表单不能把采集策略字段冲掉。
    QVERIFY(controller.save(QStringLiteral("classic"), QString(),
                            QStringLiteral("F8"), QStringLiteral("Control+Alt+V"),
                            QStringLiteral("Escape")));
    QFile after(tmp.path() + QStringLiteral("/voice-stack/settings.json"));
    QVERIFY(after.open(QIODevice::ReadOnly));
    const QJsonObject saved = QJsonDocument::fromJson(after.readAll()).object();
    QCOMPARE(saved.value(QStringLiteral("realtime_capture")).toBool(true), false);
}

void SettingsControllerTest::sentenceSeparatorDefaultsToNewlineAndPersists()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QCOMPARE(controller.sentenceSeparator(), QStringLiteral("newline"));
    controller.setSentenceSeparator(QStringLiteral("space"));
    QCOMPARE(controller.sentenceSeparator(), QStringLiteral("space"));

    QFile settings(tmp.path() + QStringLiteral("/voice-stack/settings.json"));
    QVERIFY(settings.open(QIODevice::ReadOnly));
    QJsonObject object = QJsonDocument::fromJson(settings.readAll()).object();
    QCOMPARE(object.value(QStringLiteral("sentence_separator")).toString(), QStringLiteral("space"));

    QVERIFY(controller.save(QStringLiteral("classic"), QString(),
                            QStringLiteral("F8"), QStringLiteral("Control+Alt+V"),
                            QStringLiteral("Escape")));
    QFile after(tmp.path() + QStringLiteral("/voice-stack/settings.json"));
    QVERIFY(after.open(QIODevice::ReadOnly));
    object = QJsonDocument::fromJson(after.readAll()).object();
    QCOMPARE(object.value(QStringLiteral("sentence_separator")).toString(), QStringLiteral("space"));
}

void SettingsControllerTest::exposesVersionAndGithub()
{
    SettingsController controller;
    QVERIFY(!controller.appVersion().isEmpty());
    QVERIFY(controller.appVersion() != QStringLiteral("dev"));
    QVERIFY(!controller.productVersion().isEmpty());
    QCOMPARE(controller.githubUrl(), QStringLiteral("https://github.com/yuewanghai/voice-stack"));
}

QTEST_GUILESS_MAIN(SettingsControllerTest)
#include "settings_controller_test.moc"
