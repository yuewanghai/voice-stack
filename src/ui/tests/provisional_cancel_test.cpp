#include "asr_capture_backend.h"

#include <QtTest>

using namespace voice::ui;

class ProvisionalCancelIntegrationTest : public QObject {
    Q_OBJECT

private slots:
    void cancelDuringProvisionalAllowsNextPress()
    {
        if (!qEnvironmentVariableIsSet("VOICE_STACK_REAL_PROVISIONAL")) {
            QSKIP("设置 VOICE_STACK_REAL_PROVISIONAL=1 才跑真实麦克风/采集链路");
        }
        // 测试不建立真实任务，只验证采集/prearm 状态机；Key 只用于让 create 通过。
        qputenv("DASHSCOPE_API_KEY", "test-key");

        AsrCaptureBackend backend;
        QString error;
        QVERIFY2(backend.initialize(&error), qPrintable(error));

        QCOMPARE(backend.prearmSession(), 0);
        QCOMPARE(backend.beginProvisional(), 0);

        // provisional 阶段按 Esc：必须把 m_provisional / defer / prearm 全部复位。
        QCOMPARE(backend.cancel(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isEnding(), 3000);

        // 再按一次必须能重新进入 provisional，不能因为旧 defer/prearm 返回 1003。
        QCOMPARE(backend.beginProvisional(), 0);
        QCOMPARE(backend.provisionalVoiceOnsetMs() >= -1, true);
        backend.discardProvisional();
        backend.shutdown();
    }
};

QTEST_MAIN(ProvisionalCancelIntegrationTest)
#include "provisional_cancel_test.moc"
