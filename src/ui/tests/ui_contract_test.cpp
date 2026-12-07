#include "mock_backend.h"
#include "mock_text_delivery.h"
#include "voice_session_controller.h"

#include <QSignalSpy>
#include <QtTest>

using namespace voice::ui;

class UiContractTest : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void beginAndStopOrder();
    void shortPressStopsWithoutWaitingLease();
    void armingTimeoutCancelsHungStart();
    void hotkeyRetryAfterCaptureLost();
    void normalSessionDeliversOnce();
    void cancelDoesNotDeliver();
    void focusOutCancelsAndDoesNotDeliver();
    void sensitiveTicketBlocksWithoutCopy();
    void outcomeUnknownDoesNotAutoRetry();
    void explicitRetryIsCounted();
    void doubleRetryWaitsForResult();
    void dismissIgnoresStaleFailure();
    void pressDuringCancellingRestartsAfterIdle();
    void releaseDuringCancellingDoesNotStart();
    void pressDuringFinalizingRestartsAfterFinal();
    void releaseDuringFinalizingDoesNotStart();
    void pressDuringFinalizingWaitsForDelivery();
    void pressDuringFinalizingKeepsOldTarget();
    void cancelDuringDeliveryIsIgnored();

private:
    void startRecording();
    void stopAndWaitFinal();

    MockBackend *m_backend = nullptr;
    MockTextDelivery *m_delivery = nullptr;
    VoiceSessionController *m_controller = nullptr;
};

void UiContractTest::init()
{
    m_backend = new MockBackend;
    m_delivery = new MockTextDelivery;
    m_controller = new VoiceSessionController(m_backend, m_delivery);
    QVERIFY(m_controller->initialize());
    m_controller->setMockTarget(QStringLiteral("mock-editor"), false, 60000);
}

void UiContractTest::cleanup()
{
    delete m_controller;
    delete m_delivery;
    delete m_backend;
    m_controller = nullptr;
    m_delivery = nullptr;
    m_backend = nullptr;
}

void UiContractTest::startRecording()
{
    m_controller->onHotkeyPressed();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
}

void UiContractTest::stopAndWaitFinal()
{
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
}

void UiContractTest::beginAndStopOrder()
{
    startRecording();
    stopAndWaitFinal();

    const QStringList calls = m_backend->calls();
    const int captureBegin = calls.indexOf(QStringLiteral("capture_begin"));
    const int dispatchStart = calls.indexOf(QStringLiteral("dispatch_start"));
    const int captureEnd = calls.indexOf(QStringLiteral("capture_end"));
    const int dispatchStop = calls.indexOf(QStringLiteral("dispatch_stop"));

    QVERIFY(captureBegin >= 0);
    QVERIFY(dispatchStart > captureBegin);
    QVERIFY(captureEnd >= 0);
    QVERIFY(dispatchStop > captureEnd);
}

void UiContractTest::shortPressStopsWithoutWaitingLease()
{
    // 真实后端 start 后可能先推 idle；短按在 streaming 之前松键，不能因此丢掉 stop。
    m_backend->setStartWithIdleSnapshot(true);
    m_controller->onHotkeyPressed();
    m_controller->onHotkeyReleased();

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    const QStringList calls = m_backend->calls();
    QVERIFY(calls.contains(QStringLiteral("capture_end")));
    QVERIFY(calls.contains(QStringLiteral("dispatch_stop")));
}

void UiContractTest::armingTimeoutCancelsHungStart()
{
    m_controller->setArmingTimeoutMs(80);
    m_backend->setStartWithIdleSnapshot(true);
    m_backend->setNeverStreaming(true);
    m_controller->onHotkeyPressed();

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));
    QCOMPARE(m_controller->errorText(), QStringLiteral("连接确认超时"));
    const QStringList calls = m_backend->calls();
    QVERIFY(calls.contains(QStringLiteral("dispatch_cancel")));
    QVERIFY(!m_backend->active());
}

void UiContractTest::hotkeyRetryAfterCaptureLost()
{
    m_controller->onHotkeyPressed();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    m_backend->publishFailure(1014, QStringLiteral("capture lost"));
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));
    QCOMPARE(m_controller->errorText(), QStringLiteral("麦克风连接中断"));
    QCOMPARE(m_controller->errorAction(), QStringLiteral("Retry"));

    // 没有待交付文本时，再按 F8 应复位错误并开新会话。
    m_controller->onHotkeyPressed();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    QVERIFY(m_backend->active());
    const QStringList calls = m_backend->calls();
    QVERIFY(calls.count(QStringLiteral("dispatch_start")) >= 2);
}

void UiContractTest::normalSessionDeliversOnce()
{
    startRecording();
    stopAndWaitFinal();

    QVERIFY(m_controller->finalText().contains(QStringLiteral("测试文本")));
    QCOMPARE(m_delivery->deliverCalls(), 1);
    QCOMPARE(m_controller->lastDelivery().outcome, DeliveryOutcome::Inserted);
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("Inserted"));
}

void UiContractTest::cancelDoesNotDeliver()
{
    startRecording();
    m_controller->onCancel();

    QCOMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_delivery->deliverCalls(), 0);
    QCOMPARE(m_controller->finalText(), QString());
}

void UiContractTest::focusOutCancelsAndDoesNotDeliver()
{
    startRecording();
    m_controller->onFocusOut();

    QCOMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_delivery->deliverCalls(), 0);
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("TargetUnavailable"));
    QVERIFY(!m_controller->targetValid());

    const QStringList calls = m_backend->calls();
    QVERIFY(calls.contains(QStringLiteral("capture_end")));
    QVERIFY(calls.contains(QStringLiteral("dispatch_cancel")));
}

void UiContractTest::sensitiveTicketBlocksWithoutCopy()
{
    m_controller->setMockTarget(QStringLiteral("password-field"), true, 60000);
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));

    QCOMPARE(m_controller->state(), QStringLiteral("Error"));
    QCOMPARE(m_controller->lastDelivery().outcome, DeliveryOutcome::SensitiveBlocked);
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("SensitiveBlocked"));
    QCOMPARE(m_controller->errorAction(), QStringLiteral("Dismiss"));
    QCOMPARE(m_delivery->deliverCalls(), 1);
    QCOMPARE(m_delivery->copyCalls(), 0);
}

void UiContractTest::outcomeUnknownDoesNotAutoRetry()
{
    m_delivery->setForceOutcome(DeliveryOutcome::OutcomeUnknown);
    startRecording();
    m_controller->onHotkeyReleased();

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));
    QCOMPARE(m_controller->lastDelivery().outcome, DeliveryOutcome::OutcomeUnknown);
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("OutcomeUnknown"));
    QCOMPARE(m_controller->errorAction(), QStringLiteral("Check"));
    QCOMPARE(m_delivery->deliverCalls(), 1);

    QTest::qWait(600);
    QCOMPARE(m_delivery->deliverCalls(), 1);
    QCOMPARE(m_delivery->copyCalls(), 0);
}

void UiContractTest::explicitRetryIsCounted()
{
    m_delivery->setForceOutcome(DeliveryOutcome::OutcomeUnknown);
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));
    QCOMPARE(m_delivery->deliverCalls(), 1);

    m_controller->retryDelivery();
    QCOMPARE(m_delivery->deliverCalls(), 2);
}

void UiContractTest::dismissIgnoresStaleFailure()
{
    m_controller->onHotkeyPressed();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    m_backend->publishFailure(1014, QStringLiteral("capture lost"));
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));
    m_controller->dismissError();
    QCOMPARE(m_controller->state(), QStringLiteral("Idle"));

    // dismiss 已经 cancel 旧任务；旧任务的 failed 快照晚到不能把错误弹回来。
    m_backend->publishFailure(1014, QStringLiteral("stale capture lost"));
    QTest::qWait(80);
    QCOMPARE(m_controller->state(), QStringLiteral("Idle"));
}


void UiContractTest::pressDuringCancellingRestartsAfterIdle()
{
    m_backend->setDeferCancel(true);
    startRecording();
    m_controller->onCancel();
    QCOMPARE(m_controller->state(), QStringLiteral("Cancelling"));

    // Cancelling 期间再按 F8 不能直接 begin，先记住，等旧任务 idle。
    m_controller->onHotkeyPressed();
    QCOMPARE(m_controller->state(), QStringLiteral("Cancelling"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 1);

    m_backend->completeCancel();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 2);
}

void UiContractTest::releaseDuringCancellingDoesNotStart()
{
    m_backend->setDeferCancel(true);
    startRecording();
    m_controller->onCancel();
    QCOMPARE(m_controller->state(), QStringLiteral("Cancelling"));

    // 按键在 Cancelling 里已经松开：idle 后不能凭空开一个没人按住的会话。
    m_controller->onHotkeyPressed();
    m_controller->onHotkeyReleased();
    m_backend->completeCancel();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 1);
}

void UiContractTest::pressDuringFinalizingRestartsAfterFinal()
{
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // 松开后已超过 60 ms 去抖窗口，第二次按下落在 Finalizing。
    // 这次按键不能被丢弃；旧任务 final/交付完成后应自动开下一段。
    m_controller->onHotkeyPressed();
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 1);
    // 预开采集必须在旧任务 final 之前发生，第二段开头才不会丢。
    QVERIFY(m_backend->calls().contains(QStringLiteral("capture_arm")));

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 2);
    QCOMPARE(m_backend->calls().count(QStringLiteral("capture_begin")), 1);
    QCOMPARE(m_delivery->deliverCalls(), 1);
}

void UiContractTest::releaseDuringFinalizingDoesNotStart()
{
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // 排队期间已经松开：旧 final 到达后不能凭空开一个没人按住的会话。
    m_controller->onHotkeyPressed();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 1);
    QVERIFY(m_backend->calls().contains(QStringLiteral("capture_arm")));
    QVERIFY(m_backend->calls().contains(QStringLiteral("capture_end")));
}

void UiContractTest::pressDuringFinalizingWaitsForDelivery()
{
    m_delivery->setDefer(true);
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_delivery->deliverCalls(), 1);
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // final 已到，但 commit 还没返回；第二次按下要排队到交付完成。
    m_controller->onHotkeyPressed();
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 1);
    QVERIFY(m_backend->calls().contains(QStringLiteral("capture_arm")));

    m_delivery->completeNext();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 2);
    QCOMPARE(m_backend->calls().count(QStringLiteral("capture_begin")), 1);
}

void UiContractTest::pressDuringFinalizingKeepsOldTarget()
{
    m_delivery->setDefer(true);
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_delivery->deliverCalls(), 1);
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // 旧 final 还没 commit，第二次按下带着新窗口的 ticket。旧 final 必须仍投递
    // 到旧窗口，不能因为 m_target 被更新而串到新窗口。
    m_controller->setMockTarget(QStringLiteral("new-editor"), false, 60000);
    m_controller->onHotkeyPressed();
    m_delivery->completeNext();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    QCOMPARE(m_delivery->lastAppId(), QStringLiteral("mock-editor"));

    // 新会话结束时才使用新 ticket。
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_delivery->deliverCalls(), 2);
    QCOMPARE(m_delivery->lastAppId(), QStringLiteral("new-editor"));
    m_delivery->completeNext();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
}

void UiContractTest::cancelDuringDeliveryIsIgnored()
{
    m_delivery->setDefer(true);
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));
    QTRY_COMPARE(m_delivery->deliverCalls(), 1);

    // commit 已经发出，取消不能假装撤回目标框里的文字。
    m_controller->onCancel();
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    m_delivery->completeNext();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("Inserted"));
}


void UiContractTest::doubleRetryWaitsForResult()
{
    m_delivery->setDefer(true);
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));
    QTRY_COMPARE(m_delivery->deliverCalls(), 1);
    QCOMPARE(m_delivery->pendingCalls(), 1);

    // 结果未返回前双击重试不能发第二次交付。
    m_controller->retryDelivery();
    QCOMPARE(m_delivery->deliverCalls(), 1);

    m_delivery->completeNext();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("Inserted"));
}

QTEST_GUILESS_MAIN(UiContractTest)
#include "ui_contract_test.moc"
