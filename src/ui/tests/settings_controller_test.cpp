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
    void savesThemeAndKeyWithoutExposingKey();
    void keepsKeyWhenFieldIsEmpty();
    void rejectsInvalidEndpointAndTheme();
    void normalizesHotkeysAndWritesThem();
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

void SettingsControllerTest::savesThemeAndKeyWithoutExposingKey()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QCOMPARE(controller.theme(), QStringLiteral("aurora"));
    QCOMPARE(controller.endpoint(), QStringLiteral("wss://old.example/ws"));
    QVERIFY(controller.hasKey());
    QVERIFY(!controller.apiKeyMasked().contains(QStringLiteral("1234567890")));

    QCOMPARE(controller.recordingHotkey(), QStringLiteral("F8"));
    QCOMPARE(controller.settingsHotkey(), QStringLiteral("Control+Alt+V"));
    QVERIFY(controller.save(QStringLiteral("ribbon"),
                            QStringLiteral("sk-new-abcdefghij"),
                            QStringLiteral("wss://new.example/ws"),
                            QStringLiteral("F9"),
                            QStringLiteral("Control+Alt+S")));
    QCOMPARE(controller.theme(), QStringLiteral("ribbon"));
    QCOMPARE(controller.endpoint(), QStringLiteral("wss://new.example/ws"));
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
    QVERIFY(text.contains(QStringLiteral("QWEN_ASR_ENDPOINT=wss://new.example/ws")));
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
                            QStringLiteral("wss://new.example/ws"),
                            QStringLiteral("F8"),
                            QStringLiteral("Control+Alt+V")));

    QFile env(tmp.path() + QStringLiteral("/voice-stack/voice-ui.env"));
    QVERIFY(env.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(env.readAll());
    QVERIFY(text.contains(QStringLiteral("DASHSCOPE_API_KEY=sk-old-1234567890")));
}

void SettingsControllerTest::rejectsInvalidEndpointAndTheme()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    writeInitialFiles(tmp.path());

    SettingsController controller;
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("https://bad"),
                             QStringLiteral("F8"), QStringLiteral("Control+Alt+V")));
    QVERIFY(controller.message().contains(QStringLiteral("Endpoint")));
    QVERIFY(!controller.save(QStringLiteral("unknown"), QString(),
                             QStringLiteral("wss://ok"),
                             QStringLiteral("F8"), QStringLiteral("Control+Alt+V")));
    QVERIFY(controller.message().contains(QStringLiteral("主题")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("wss://ok"),
                             QStringLiteral("V"), QStringLiteral("Control+Alt+V")));
    QVERIFY(controller.message().contains(QStringLiteral("Ctrl")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("wss://ok"),
                             QStringLiteral("Shift+V"), QStringLiteral("Control+Alt+V")));
    QVERIFY(controller.message().contains(QStringLiteral("Ctrl")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("wss://ok"),
                             QStringLiteral("Escape"), QStringLiteral("Control+Alt+V")));
    QVERIFY(controller.message().contains(QStringLiteral("Esc")));
    QVERIFY(!controller.save(QStringLiteral("classic"), QString(),
                             QStringLiteral("wss://ok"),
                             QStringLiteral("F8"), QStringLiteral("F8")));
    QVERIFY(controller.message().contains(QStringLiteral("相同")));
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
                            QStringLiteral("wss://new.example/ws"),
                            QStringLiteral("Ctrl+Alt+Shift+V"),
                            QStringLiteral("f9")));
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

QTEST_GUILESS_MAIN(SettingsControllerTest)
#include "settings_controller_test.moc"
