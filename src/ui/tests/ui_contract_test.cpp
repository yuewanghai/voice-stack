#include "mock_backend.h"
#include "mock_text_delivery.h"
#include "session_snapshot.h"
#include "voice_session_controller.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>

#include <chrono>
#include <QTimer>
#include <QtTest>

using namespace voice::ui;

class OverlapBackend : public VoiceBackend {
public:
    QStringList calls;
    bool active = false;

    bool initialize(QString *error) override { if (error) error->clear(); return true; }
    void shutdown() override { m_oldTimer.stop(); m_finalTimer.stop(); active = false; }
    bool canStartOverlap() const override { return m_oldPending && !active; }
    bool isEnding() const override { return m_ending; }
    void setEndInstant(bool instant) { m_endInstant = instant; }
    int activeSlot() const override { return 0; }

    int beginSession() override
    {
        if (m_oldPending) {
            // 旧任务还没 final：新会话先起，旧 final 稍后单独回传。
            m_oldPending = false;
            m_oldTimer.stop();
            calls << QStringLiteral("overlap_begin");
            startTask(QStringLiteral("new"));
            QTimer::singleShot(150, this, [this]() {
                emit deferredFinal(0, QStringLiteral("旧会话文本"));
            });
            return 0;
        }
        calls << QStringLiteral("begin");
        startTask(QStringLiteral("old"));
        return 0;
    }
    int prearmSession() override { calls << QStringLiteral("prearm"); return 0; }
    void discardPrearm() override { calls << QStringLiteral("discard_prearm"); }
    int endAndStop() override
    {
        calls << QStringLiteral("stop");
        active = false;
        m_ending = !m_endInstant;
        if (!m_oldPending && m_task == QStringLiteral("old")) {
            m_oldPending = true;
            publish(QStringLiteral("finishing"), QString(), QString(), 0);
            m_oldTimer.start(300);
            return 0;
        }
        publish(QStringLiteral("finishing"), QString(), QString(), 0);
        m_finalTimer.start(120);
        return 0;
    }
    int endAndStopNow() override
    {
        calls << QStringLiteral("end_now");
        active = false;
        m_ending = true;
        if (m_task == QStringLiteral("old")) {
            m_oldPending = true;
        }
        publish(QStringLiteral("finishing"), QString(), QString(), 0);
        return 0;
    }
    int discardActive() override
    {
        calls << QStringLiteral("discard_active");
        active = false;
        m_ending = false;
        m_oldPending = false;
        m_oldTimer.stop();
        publish(QStringLiteral("idle"), QString(), QString(), 0);
        return 0;
    }
    int cancel() override { active = false; m_oldPending = false; return 0; }
    int lease() override { return 0; }
    QString statsJson() const override { return QStringLiteral("{}"); }

private:
    bool m_ending = false;
    bool m_endInstant = false;

    void startTask(const QString &name)
    {
        m_task = name;
        active = true;
        m_ending = false;
        publish(QStringLiteral("starting"), QString(), QString(), 0);
        QTimer::singleShot(60, this, [this]() {
            if (active) publish(QStringLiteral("streaming"), QStringLiteral("识别中"), QString(), 0);
        });
    }
    void publish(const QString &state, const QString &composing, const QString &finalText, int endedSeq)
    {
        QJsonObject root;
        root.insert(QStringLiteral("v"), 1);
        root.insert(QStringLiteral("seq"), ++m_seq);
        root.insert(QStringLiteral("task"), m_task);
        root.insert(QStringLiteral("state"), state);
        root.insert(QStringLiteral("state_seq"), ++m_seq);
        root.insert(QStringLiteral("committed_total"), finalText.isEmpty() ? 0 : 1);
        root.insert(QStringLiteral("ended_seq"), endedSeq);
        root.insert(QStringLiteral("last_error"), QJsonValue::Null);
        root.insert(QStringLiteral("level"), state == QStringLiteral("streaming") ? 5 : 0);
        if (composing.isEmpty()) {
            root.insert(QStringLiteral("composing"), QJsonValue::Null);
        } else {
            QJsonObject c;
            c.insert(QStringLiteral("sid"), 1);
            c.insert(QStringLiteral("text"), composing);
            root.insert(QStringLiteral("composing"), c);
        }
        QJsonArray tail;
        if (!finalText.isEmpty()) {
            QJsonObject s;
            s.insert(QStringLiteral("sid"), 1);
            s.insert(QStringLiteral("text"), finalText);
            tail.append(s);
        }
        root.insert(QStringLiteral("committed_tail"), tail);
        root.insert(QStringLiteral("truncated"), false);
        emit snapshotJson(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
    }

    QTimer m_oldTimer;
    QTimer m_finalTimer;
    bool m_oldPending = false;
    int m_seq = 0;
    QString m_task;

public:
    OverlapBackend()
    {
        m_oldTimer.setSingleShot(true);
        m_finalTimer.setSingleShot(true);
        QObject::connect(&m_oldTimer, &QTimer::timeout, this, [this]() {
            if (!m_oldPending) return;
            m_oldPending = false;
            publish(QStringLiteral("idle"), QString(), QStringLiteral("旧会话文本"), 1);
        });
        QObject::connect(&m_finalTimer, &QTimer::timeout, this, [this]() {
            publish(QStringLiteral("idle"), QString(), QStringLiteral("新会话文本"), 1);
        });
    }
};

class ProvisionalBackend : public VoiceBackend {
public:
    QStringList calls;
    int onset = -1;
    int levelValue = 0;
    QList<int> commitRcs;
    bool active = false;

    bool initialize(QString *error) override { if (error) error->clear(); return true; }
    void shutdown() override { active = false; }
    bool supportsProvisional() const override { return true; }
    int beginProvisional() override
    {
        calls << QStringLiteral("begin_provisional");
        return 0;
    }
    int commitProvisional() override
    {
        calls << QStringLiteral("commit_provisional");
        if (!commitRcs.isEmpty()) {
            const int rc = commitRcs.takeFirst();
            if (rc != 0) {
                return rc;
            }
        }
        active = true;
        return 0;
    }
    void discardProvisional() override
    {
        calls << QStringLiteral("discard_provisional");
        active = false;
    }
    int provisionalVoiceOnsetMs() const override { return onset; }
    int beginSession() override
    {
        calls << QStringLiteral("begin_session");
        active = true;
        return 0;
    }
    int endAndStop() override
    {
        calls << QStringLiteral("end_and_stop");
        active = false;
        return 0;
    }
    int discardActive() override
    {
        calls << QStringLiteral("discard_active");
        active = false;
        return 0;
    }
    int cancel() override { active = false; return 0; }
    int lease() override { return 0; }
    int level() const override { return levelValue; }
};

/**
 * 复现真实链路的顺序：provisional 能量起点先 commit，把状态推到 Recording，
 * ASR 的 TaskStarted（streaming）快照随后才到。打点不能依赖“仍在 Arming”。
 */
class StreamingAfterCommitBackend : public ProvisionalBackend {
public:
    int seq = 0;

    int commitProvisional() override
    {
        const int rc = ProvisionalBackend::commitProvisional();
        if (rc != 0) {
            return rc;
        }
        QTimer::singleShot(0, this, [this]() { publishStreaming(); });
        // 真实 ASR 会持续推 streaming 心跳；只有第一帧应该打点。
        QTimer::singleShot(20, this, [this]() { publishStreaming(); });
        return rc;
    }

private:
    void publishStreaming()
    {
        if (!active) {
            return;
        }
        QJsonObject root;
        root.insert(QStringLiteral("v"), 1);
        root.insert(QStringLiteral("seq"), ++seq);
        root.insert(QStringLiteral("session_id"), 1);
        root.insert(QStringLiteral("state"), QStringLiteral("streaming"));
        root.insert(QStringLiteral("state_seq"), ++seq);
        root.insert(QStringLiteral("committed_total"), 0);
        root.insert(QStringLiteral("ended_seq"), 0);
        root.insert(QStringLiteral("last_error"), QJsonValue::Null);
        root.insert(QStringLiteral("level"), 5);
        root.insert(QStringLiteral("composing"), QJsonValue::Null);
        root.insert(QStringLiteral("committed_tail"), QJsonArray());
        root.insert(QStringLiteral("truncated"), false);
        emit snapshotJson(QString::fromUtf8(
            QJsonDocument(root).toJson(QJsonDocument::Compact)));
    }
};

namespace {

QStringList g_capturedLogs;
bool g_capturingLogs = false;

void captureLogHandler(QtMsgType, const QMessageLogContext &, const QString &message)
{
    if (g_capturingLogs) {
        g_capturedLogs.append(message);
    }
}

/** 截获 probeEvent 的 qInfo 输出，避免为了测试给生产类加只读接口。 */
struct ProbeLogCapture {
    QtMessageHandler previous = nullptr;

    ProbeLogCapture()
    {
        g_capturedLogs.clear();
        g_capturingLogs = true;
        previous = qInstallMessageHandler(captureLogHandler);
    }

    ~ProbeLogCapture()
    {
        g_capturingLogs = false;
        qInstallMessageHandler(previous);
    }

    bool contains(const QString &needle) const
    {
        for (const QString &line : g_capturedLogs) {
            if (line.contains(needle)) {
                return true;
            }
        }
        return false;
    }
};

} // namespace

/**
 * 复现真实后端 route_back：旧任务已 release、新 provisional 没有能量，
 * 丢弃后采集回到旧槽，旧槽 idle 才带回旧正文。
 */
class RouteBackProvisionalBackend : public VoiceBackend {
public:
    QStringList calls;
    bool oldTask = false;
    bool oldEnding = false;
    bool provisional = false;
    bool firstProvisional = false;
    int slot = 0;
    int seq = 0;

    bool initialize(QString *error) override { if (error) error->clear(); return true; }
    void shutdown() override
    {
        oldTask = false;
        provisional = false;
    }
    bool supportsProvisional() const override { return true; }
    bool canStartOverlap() const override { return oldTask; }
    bool isEnding() const override { return oldEnding; }
    int activeSlot() const override { return slot; }

    int beginSession() override
    {
        calls << QStringLiteral("begin_session");
        oldTask = true;
        oldEnding = false;
        slot = 0;
        publish(QStringLiteral("starting"), QString(), QString());
        QTimer::singleShot(30, this, [this]() {
            if (oldTask) {
                publish(QStringLiteral("streaming"), QStringLiteral("旧段识别中"), QString());
            }
        });
        return 0;
    }

    int beginProvisional() override
    {
        calls << QStringLiteral("begin_provisional");
        provisional = true;
        firstProvisional = !oldTask;
        slot = oldTask ? 1 : 0;
        return 0;
    }

    int beginProvisionalAt(int) override
    {
        return beginProvisional();
    }

    int commitProvisional() override
    {
        calls << QStringLiteral("commit_provisional");
        if (!firstProvisional) {
            return 1003;
        }
        firstProvisional = false;
        provisional = false;
        oldTask = true;
        oldEnding = false;
        slot = 0;
        publish(QStringLiteral("starting"), QString(), QString());
        QTimer::singleShot(30, this, [this]() {
            if (oldTask) {
                publish(QStringLiteral("streaming"), QStringLiteral("旧段识别中"), QString());
            }
        });
        return 0;
    }

    int provisionalVoiceOnsetMs() const override
    {
        return firstProvisional ? 0 : -1;
    }

    int endAndStopWithTail(int) override
    {
        calls << QStringLiteral("end_tail");
        oldEnding = true;
        publish(QStringLiteral("finishing"), QString(), QString());
        return 0;
    }

    int endAndStop() override
    {
        calls << QStringLiteral("end");
        oldEnding = true;
        publish(QStringLiteral("finishing"), QString(), QString());
        return 0;
    }

    int endAndStopNow() override
    {
        calls << QStringLiteral("end_now");
        oldEnding = true;
        publish(QStringLiteral("finishing"), QString(), QString());
        return 0;
    }

    void discardProvisional() override
    {
        calls << QStringLiteral("discard_provisional");
        provisional = false;
        // route_back：旧任务还占着 slot 0，恢复采集后等它自己 idle。
        slot = 0;
        oldEnding = true;
        QTimer::singleShot(40, this, [this]() {
            publish(QStringLiteral("idle"), QString(), QStringLiteral("旧会话文本"), 1);
            oldTask = false;
        });
    }

    int discardActive() override
    {
        calls << QStringLiteral("discard_active");
        provisional = false;
        return 0;
    }

    int cancel() override
    {
        oldTask = false;
        provisional = false;
        return 0;
    }

    int lease() override { return 0; }
    int level() const override { return 0; }
    QString statsJson() const override { return QStringLiteral("{}"); }

private:
    void publish(const QString &state,
                 const QString &composing,
                 const QString &finalText,
                 int endedSeq = 0)
    {
        QJsonObject root;
        root.insert(QStringLiteral("v"), 1);
        root.insert(QStringLiteral("seq"), ++seq);
        root.insert(QStringLiteral("session_id"), 1);
        root.insert(QStringLiteral("task"), QStringLiteral("route-back"));
        root.insert(QStringLiteral("state"), state);
        root.insert(QStringLiteral("state_seq"), ++seq);
        root.insert(QStringLiteral("committed_total"), finalText.isEmpty() ? 0 : 1);
        root.insert(QStringLiteral("ended_seq"), endedSeq);
        root.insert(QStringLiteral("last_error"), QJsonValue::Null);
        root.insert(QStringLiteral("level"), state == QStringLiteral("streaming") ? 4 : 0);
        if (composing.isEmpty()) {
            root.insert(QStringLiteral("composing"), QJsonValue::Null);
        } else {
            QJsonObject c;
            c.insert(QStringLiteral("sid"), 1);
            c.insert(QStringLiteral("text"), composing);
            root.insert(QStringLiteral("composing"), c);
        }
        QJsonArray tail;
        if (!finalText.isEmpty()) {
            QJsonObject sentence;
            sentence.insert(QStringLiteral("sid"), 1);
            sentence.insert(QStringLiteral("text"), finalText);
            tail.append(sentence);
        }
        root.insert(QStringLiteral("committed_tail"), tail);
        emit snapshotObject(root);
    }
};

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
    void objectSnapshotPathDeliversOnce();
    void cancelDoesNotDeliver();
    void focusOutCancelsAndDoesNotDeliver();
    void sensitiveTargetDoesNotStartCapture();
    void expiredSensitiveTargetStillDoesNotStartCapture();
    void outcomeUnknownDoesNotAutoRetry();
    void explicitRetryIsCounted();
    void failedDeliveryKeepsTextAvailableForCopy();
    void doubleRetryWaitsForResult();
    void dismissIgnoresStaleFailure();
    void pressDuringCancellingRestartsAfterIdle();
    void releaseDuringCancellingDoesNotStart();
    void pressDuringFinalizingRestartsAfterFinal();
    void releaseDuringFinalizingDoesNotStart();
    void releaseDuringFinalizingAfterHoldStartsPendingSegment();
    void releaseDuringFinalizingUsesEventTimeNotProcessingTime();
    void pressDuringFinalizingWaitsForDelivery();
    void pressDuringFinalizingKeepsOldTarget();
    void dualHandleOverlapsBeforeOldFinal();
    void immediateRepressStartsSecondSession();
    void immediateRepressSplitsAndOverlaps();
    void splitSkipsEndNowWhenOldCaptureAlreadyEnded();
    void rapidShortPressIsDiscarded();
    void routeBackDiscardKeepsOldFinalOwner();
    void backgroundTailFailureWhileRecordingKeepsSession();
    void normalShortPressIsNotDiscarded();
    void cancelDuringDeliveryIsIgnored();
    void cancelDuringRetryDeliveryIsIgnored();
    void focusOutStaleTicketDoesNotCancelNewSession();
    void cancelDuringFinalizingDoesNotRestart();
    void cancelIgnoresLateFinishingSnapshot();
    void delayedReleaseStillUsesFullTail();
    void splitFallbackKeepsRapidMode();
    void provisionalArmingShowsLevel();
    void provisionalNoVoiceSkipsRunTask();
    void provisionalVoiceCommitsFromOnset();
    void provisionalBusyAtCommitRetries();
    void provisionalBusyAtReleaseFinishesAfterCommit();
    void snapshotCarriesHostSessionId();
    void staleReleaseDoesNotEndNewProvisional();
    void repeatedFinishingDoesNotResetFinalizeTimeout();
    void firstStreamingRecordedAfterProvisionalCommit();
    void cancelEmitsTerminalOutcome();
    void rapidDiscardEmitsTerminalOutcome();
    void terminalEventIsSingleAndCarriesOutcome();
    void cancelDoesNotPoisonPairingWarn();
    void sessionTraceFileIsSingleLineAndSelfHealing();

private:
    static quint64 monoNow();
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

quint64 UiContractTest::monoNow()
{
    return static_cast<quint64>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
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
    const int captureEnd = calls.indexOf(QStringLiteral("capture_end_tail_256"));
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
    QVERIFY(calls.contains(QStringLiteral("capture_end_tail_256")));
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

void UiContractTest::objectSnapshotPathDeliversOnce()
{
    m_backend->setObjectSnapshots(true);
    startRecording();
    stopAndWaitFinal();

    QVERIFY(m_controller->finalText().contains(QStringLiteral("测试文本")));
    QCOMPARE(m_delivery->deliverCalls(), 1);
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

void UiContractTest::sensitiveTargetDoesNotStartCapture()
{
    m_controller->setMockTarget(QStringLiteral("password-field"), true, 60000);
    const QStringList before = m_backend->calls();
    QSignalSpy notice(m_controller, &VoiceSessionController::notice);
    m_controller->onHotkeyPressed();
    QTest::qWait(80);

    QVERIFY2(!m_backend->calls().contains(QStringLiteral("dispatch_start")),
             "敏感输入框不应启动 ASR");
    QVERIFY2(!m_backend->calls().contains(QStringLiteral("capture_begin")),
             "敏感输入框不应启动采集");
    QCOMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_backend->calls(), before);
    QCOMPARE(notice.count(), 1);
}

void UiContractTest::expiredSensitiveTargetStillDoesNotStartCapture()
{
    // 票据过期后 isValid() 为 false；如果不是单独判断 sensitive，
    // `isValid() && sensitive` 会短路，导致密码框仍被开麦。
    m_controller->setMockTarget(QStringLiteral("password-field"), true, 1);
    QTest::qWait(20);
    QVERIFY(!m_controller->targetValid());

    const QStringList before = m_backend->calls();
    QSignalSpy notice(m_controller, &VoiceSessionController::notice);
    m_controller->onHotkeyPressed();
    QTest::qWait(80);

    QVERIFY2(!m_backend->calls().contains(QStringLiteral("capture_begin")),
             "过期敏感票据也不应启动采集");
    QVERIFY2(!m_backend->calls().contains(QStringLiteral("dispatch_start")),
             "过期敏感票据也不应启动 ASR");
    QCOMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_backend->calls(), before);
    QCOMPARE(notice.count(), 1);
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

void UiContractTest::failedDeliveryKeepsTextAvailableForCopy()
{
    m_delivery->setForceOutcome(DeliveryOutcome::TargetUnavailable);
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));

    const QString failedText = m_controller->finalText().trimmed();
    QVERIFY(failedText.contains(QStringLiteral("测试文本")));

    m_controller->copyCurrentText();
    QTRY_COMPARE(m_delivery->copyCalls(), 1);
    QCOMPARE(m_delivery->lastText().trimmed(), failedText);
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

    // 已超过 addon 的自动重复确认窗，第二次按下落在 Finalizing。
    // 这次按键不能被丢弃；旧任务 final/交付完成后应自动开下一段。
    QTest::qWait(80);
    m_controller->onHotkeyPressed();
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 1);
    // 采集流常开、ring 继续写；第二段等 ready slot 后直接用 release 精确 pre 起会话，
    // 不再在 press 点 prearm 把读指针推到 press。
    QVERIFY(!m_backend->calls().contains(QStringLiteral("capture_arm")));

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 2);
    QCOMPARE(m_backend->calls().count(QStringLiteral("capture_begin")), 2);
    QCOMPARE(m_delivery->deliverCalls(), 1);
}

void UiContractTest::releaseDuringFinalizingDoesNotStart()
{
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // 过了 G 再按：进入切分窗口，旧段立即收尾；按下又马上松开，不应开新会话。
    QTest::qWait(80);
    m_controller->onHotkeyPressed();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 1);
    QVERIFY(!m_backend->calls().contains(QStringLiteral("capture_arm")));
    QVERIFY(m_backend->calls().contains(QStringLiteral("capture_end_now")));
}

void UiContractTest::releaseDuringFinalizingAfterHoldStartsPendingSegment()
{
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // 过了 G 再按：进入切分窗口。按住超过最短阈值才松开，这段不能丢。
    QTest::qWait(80);
    m_controller->onHotkeyPressed();
    QTest::qWait(120);
    m_controller->onHotkeyReleased();
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    QTRY_COMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 2);
    QTRY_COMPARE(m_delivery->deliverCalls(), 2);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
}


void UiContractTest::releaseDuringFinalizingUsesEventTimeNotProcessingTime()
{
    m_controller->onHotkeyPressedAt(500);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    m_controller->onHotkeyReleasedAt(1000);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // UI 主线程被 end 阻塞时，press/release 会几乎同时被处理；
    // 物理时长为 120 ms，必须按 addon 的 event_ms 计算，不能被压成 0。
    QTest::qWait(80);
    m_controller->onHotkeyPressedAt(1080);
    m_controller->onHotkeyReleasedAt(1200);
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    QTRY_COMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 2);
    QTRY_COMPARE(m_delivery->deliverCalls(), 2);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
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

void UiContractTest::dualHandleOverlapsBeforeOldFinal()
{
    OverlapBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("old-editor"), false, 60000);

    controller.onHotkeyPressed();
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    controller.onHotkeyReleased();
    QTRY_COMPARE(controller.state(), QStringLiteral("Finalizing"));

    // 新窗口在旧 final 之前按下：不再有 G 观察窗，双句柄应立即切槽。
    controller.setMockTarget(QStringLiteral("new-editor"), false, 60000);
    controller.onHotkeyPressed();
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(backend.calls.contains(QStringLiteral("overlap_begin")));

    // 旧 final 稍后到达，用旧 target 单独交付；不能打断正在录音的新会话。
    QTRY_COMPARE(delivery.deliverCalls(), 1);
    QCOMPARE(delivery.lastAppId(), QStringLiteral("old-editor"));
    QCOMPARE(controller.state(), QStringLiteral("Recording"));

    controller.onHotkeyReleased();
    QTRY_COMPARE(delivery.deliverCalls(), 2);
    QCOMPARE(delivery.lastAppId(), QStringLiteral("new-editor"));
    QTRY_COMPARE(controller.state(), QStringLiteral("Idle"));
}

void UiContractTest::immediateRepressStartsSecondSession()
{
    m_controller->onHotkeyPressedAt(500);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    m_controller->onHotkeyReleasedAt(1000);
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // 松键后立刻再按：不再续接同一句，旧段在 press 点收尾，新段直接开。
    m_controller->onHotkeyPressedAt(1050);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 2);
    QVERIFY(m_backend->calls().contains(QStringLiteral("capture_end_tail_256")));

    m_controller->onHotkeyReleasedAt(1300);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_delivery->deliverCalls(), 2);
}

void UiContractTest::immediateRepressSplitsAndOverlaps()
{
    OverlapBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("old-editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    controller.onHotkeyReleasedAt(1000);
    QCOMPARE(controller.state(), QStringLiteral("Finalizing"));

    // 松键 60 ms 后再按，仍在 tail 窗口内：旧段立即在 press 点收尾，新段接管。
    controller.onHotkeyPressedAt(1060);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(backend.calls.contains(QStringLiteral("end_now")));
    QVERIFY(backend.calls.contains(QStringLiteral("overlap_begin")));
}

void UiContractTest::splitSkipsEndNowWhenOldCaptureAlreadyEnded()
{
    OverlapBackend backend;
    backend.setEndInstant(true);  // 模拟自适应 tail 在 tail_ms 之前结束
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("old-editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    controller.onHotkeyReleasedAt(1000);
    QCOMPARE(controller.state(), QStringLiteral("Finalizing"));
    // m_endInstant 让旧段在 release 时立即结束；再按不补 end_now，但仍开新 rapid 会话。
    controller.onHotkeyPressedAt(1080);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(!backend.calls.contains(QStringLiteral("end_now")));
    QVERIFY(backend.calls.contains(QStringLiteral("overlap_begin")));
}

void UiContractTest::rapidShortPressIsDiscarded()
{
    OverlapBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("old-editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    controller.onHotkeyReleasedAt(1000);
    controller.onHotkeyPressedAt(1080);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(backend.calls.contains(QStringLiteral("overlap_begin")));

    // rapid 新会话只按了 20ms：直接丢弃，不交付新段文本。
    controller.onHotkeyReleasedAt(1100);
    QTRY_COMPARE(controller.state(), QStringLiteral("Idle"));
    QVERIFY(backend.calls.contains(QStringLiteral("discard_active")));
}

void UiContractTest::routeBackDiscardKeepsOldFinalOwner()
{
    RouteBackProvisionalBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("old-editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Arming"));
    controller.onHotkeyReleasedAt(1000);
    QCOMPARE(controller.state(), QStringLiteral("Finalizing"));

    // 旧 final 未到，快速再按：新 provisional 取得新 host sid，旧槽映射到旧 sid。
    controller.onHotkeyPressedAt(1080);
    QTRY_COMPARE(controller.state(), QStringLiteral("Arming"));
    QVERIFY(backend.calls.contains(QStringLiteral("begin_provisional")));

    // 20ms 松手，没有能量：新 provisional 被丢弃，采集 route_back 到旧槽。
    // 旧槽随后 idle，正文属于旧 sid，不能记到已被 resolve 的新 sid 上。
    controller.onHotkeyReleasedAt(1100);
    QVERIFY(backend.calls.contains(QStringLiteral("discard_provisional")));

    QTRY_COMPARE_WITH_TIMEOUT(delivery.deliverCalls(), 1, 2000);
    QCOMPARE(delivery.lastText(), QStringLiteral("旧会话文本"));
    QCOMPARE(delivery.lastAppId(), QStringLiteral("old-editor"));
    QTRY_COMPARE(controller.state(), QStringLiteral("Idle"));
    QVERIFY(controller.errorText().isEmpty());
}

void UiContractTest::backgroundTailFailureWhileRecordingKeepsSession()
{
    OverlapBackend backend;
    MockTextDelivery delivery;
    delivery.setDefer(true);
    delivery.setForceOutcome(DeliveryOutcome::TargetUnavailable);
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("old-editor"), false, 60000);

    QSignalSpy deliveryEvents(&controller, &VoiceSessionController::deliveryEvent);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    controller.onHotkeyReleasedAt(1000);
    QTRY_COMPARE(controller.state(), QStringLiteral("Finalizing"));

    controller.setMockTarget(QStringLiteral("new-editor"), false, 60000);
    controller.onHotkeyPressedAt(1060);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(backend.calls.contains(QStringLiteral("overlap_begin")));

    // 旧 tail 在新会话录音期间才完成交付，并且结果是目标丢失：它只能作为
    // 后台延迟失败通知，不能把正在录音的新会话打成 Error/Idle。
    QTRY_COMPARE(delivery.deliverCalls(), 1);
    QCOMPARE(delivery.lastAppId(), QStringLiteral("old-editor"));
    QCOMPARE(controller.state(), QStringLiteral("Recording"));

    delivery.completeNext();
    QTRY_COMPARE(deliveryEvents.count(), 1);
    QCOMPARE(deliveryEvents.takeFirst().at(0).toString(),
             QStringLiteral("DeferredFailed"));
    QCOMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(controller.errorText().isEmpty());

    // 旧 seq 已由队列终态出队；恢复成功结果后，新会话仍可正常顺序交付。
    delivery.setDefer(false);
    delivery.clearForceOutcome();
    controller.onHotkeyReleased();
    QTRY_COMPARE(delivery.deliverCalls(), 2);
    QCOMPARE(delivery.lastAppId(), QStringLiteral("new-editor"));
    QTRY_COMPARE(controller.state(), QStringLiteral("Idle"));
}

void UiContractTest::normalShortPressIsNotDiscarded()
{
    // 普通模式有非零 pre，短按仍可能包含有效开头，不能套用 rapid 的丢弃规则。
    m_controller->onHotkeyPressed();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QVERIFY(!m_backend->calls().contains(QStringLiteral("discard_active")));
    QCOMPARE(m_delivery->deliverCalls(), 1);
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


void UiContractTest::cancelDuringRetryDeliveryIsIgnored()
{
    m_delivery->setDefer(true);
    m_delivery->setForceOutcome(DeliveryOutcome::OutcomeUnknown);
    startRecording();
    m_controller->onHotkeyReleased();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));
    QTRY_COMPARE(m_delivery->deliverCalls(), 1);

    m_delivery->completeNext();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("OutcomeUnknown"));

    m_controller->retryDelivery();
    QCOMPARE(m_delivery->deliverCalls(), 2);
    QCOMPARE(m_delivery->pendingCalls(), 1);

    const int cancelCallsBefore = m_backend->calls().count(QStringLiteral("dispatch_cancel"));
    m_controller->onCancel();

    // retry 的 commit 已在途，取消不能清文本、cancel 后端或假装回到 Cancelling。
    QCOMPARE(m_controller->state(), QStringLiteral("Error"));
    QCOMPARE(m_delivery->deliverCalls(), 2);
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_cancel")),
             cancelCallsBefore);

    m_delivery->completeNext();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Error"));
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("OutcomeUnknown"));
    QCOMPARE(m_delivery->deliverCalls(), 2);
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


void UiContractTest::focusOutStaleTicketDoesNotCancelNewSession()
{
    startRecording();
    const QString oldTicket = m_controller->targetTicket().ticketId;
    QVERIFY(!oldTicket.isEmpty());
    stopAndWaitFinal();

    m_controller->setMockTarget(QStringLiteral("new-editor"), false, 60000);
    const QString newTicket = m_controller->targetTicket().ticketId;
    QVERIFY(newTicket != oldTicket);
    startRecording();

    // 旧 target 的 focus_out 晚到：不能取消当前新会话。
    m_controller->onFocusOut(oldTicket);
    QCOMPARE(m_controller->state(), QStringLiteral("Recording"));
    QVERIFY(m_backend->active());
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_cancel")), 0);

    stopAndWaitFinal();
    QCOMPARE(m_delivery->deliverCalls(), 2);
}

void UiContractTest::cancelDuringFinalizingDoesNotRestart()
{
    const quint64 releaseAt = monoNow();
    m_controller->onHotkeyPressedAt(releaseAt - 120);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    m_controller->onHotkeyReleasedAt(releaseAt);
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    m_backend->setDeferCancel(true);
    m_controller->onFocusOut();
    QCOMPARE(m_controller->state(), QStringLiteral("Cancelling"));

    // 收尾中 focus_out 进入 Cancelling：这次按下必须排队等 cancel 完成，
    // 不能把 UI 直接拉回 Recording 去续一个已经 cancel 的后端。
    m_controller->onHotkeyPressedAt(releaseAt + 30);
    QCOMPARE(m_controller->state(), QStringLiteral("Cancelling"));
    m_controller->onHotkeyReleasedAt(releaseAt + 31);

    m_backend->completeCancel();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 1);
}

void UiContractTest::cancelIgnoresLateFinishingSnapshot()
{
    m_backend->setDeferCancel(true);
    startRecording();
    m_controller->onCancel();
    QCOMPARE(m_controller->state(), QStringLiteral("Cancelling"));

    // 真实 ASR 可能在 cancel 后再推一帧 finishing；它不能把已取消的文本
    // 重新写回 finalText，也不能把状态拉回 Finalizing。
    m_backend->publishFinishing(QStringLiteral("不应交付"));
    QCOMPARE(m_controller->state(), QStringLiteral("Cancelling"));
    QCOMPARE(m_controller->finalText(), QString());

    m_backend->completeCancel();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_delivery->deliverCalls(), 0);
}

void UiContractTest::delayedReleaseStillUsesFullTail()
{
    const quint64 releaseAt = monoNow() - 80;
    m_controller->onHotkeyPressedAt(releaseAt - 400);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    // 没有 G 之后，release 消息晚到只影响状态切换，tail 仍按完整 256 ms 收尾。
    m_controller->onHotkeyReleasedAt(releaseAt);
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));
    QVERIFY(m_backend->calls().contains(QStringLiteral("capture_end_tail_256")));

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_delivery->deliverCalls(), 1);
}

void UiContractTest::splitFallbackKeepsRapidMode()
{
    const quint64 releaseAt = monoNow();
    m_controller->onHotkeyPressedAt(releaseAt - 100);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    m_controller->onHotkeyReleasedAt(releaseAt);
    QCOMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // 单句柄后端不能 overlap：先 end_now，等旧 final 后再开 pre=0/tail=0 的 rapid 段。
    QTest::qWait(80);
    m_controller->onHotkeyPressedAt(releaseAt + 80);
    // 按住 120 ms 才松手；新段真正 start 时这次 press 已结束，settle 会立刻补 stop。
    m_controller->onHotkeyReleasedAt(releaseAt + 200);

    QTRY_COMPARE(m_backend->calls().count(QStringLiteral("dispatch_start")), 2);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QVERIFY(m_backend->calls().contains(QStringLiteral("begin_session_rapid")));
}

void UiContractTest::provisionalArmingShowsLevel()
{
    ProvisionalBackend backend;
    backend.levelValue = 6;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Arming"));
    // Arming 已启动采集：电平必须在第一次 streaming 之前就跟随麦克风。
    QTRY_VERIFY(controller.level() > 0.3);
    controller.onHotkeyReleasedAt(600);
    QTRY_COMPARE(controller.state(), QStringLiteral("Idle"));
}

void UiContractTest::provisionalNoVoiceSkipsRunTask()
{
    ProvisionalBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTest::qWait(40);
    QCOMPARE(controller.state(), QStringLiteral("Arming"));
    controller.onHotkeyReleasedAt(650);
    QTRY_COMPARE(controller.state(), QStringLiteral("Idle"));

    QVERIFY(backend.calls.contains(QStringLiteral("begin_provisional")));
    QVERIFY(backend.calls.contains(QStringLiteral("discard_provisional")));
    QVERIFY(!backend.calls.contains(QStringLiteral("begin_session")));
    QVERIFY(!backend.calls.contains(QStringLiteral("commit_provisional")));
}

void UiContractTest::provisionalBusyAtCommitRetries()
{
    ProvisionalBackend backend;
    backend.onset = 12;
    backend.commitRcs << 1003;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_VERIFY(backend.calls.count(QStringLiteral("commit_provisional")) >= 1);
    QTest::qWait(30);
    QVERIFY2(controller.state() != QStringLiteral("Error"),
             "1003 是 retryable，不能升级为 Error");
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(backend.calls.count(QStringLiteral("commit_provisional")) >= 2);
    QVERIFY(!backend.calls.contains(QStringLiteral("discard_provisional")));

    controller.onHotkeyReleasedAt(900);
    QTRY_VERIFY(backend.calls.contains(QStringLiteral("end_and_stop")));
}

void UiContractTest::provisionalBusyAtReleaseFinishesAfterCommit()
{
    ProvisionalBackend backend;
    backend.onset = 12;
    backend.commitRcs << 1003 << 1003 << 0;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    controller.onHotkeyReleasedAt(650);
    QCOMPARE(controller.state(), QStringLiteral("Arming"));
    QTRY_VERIFY(backend.calls.count(QStringLiteral("commit_provisional")) >= 3);
    QTRY_VERIFY(backend.calls.contains(QStringLiteral("end_and_stop")));
    QCOMPARE(controller.state(), QStringLiteral("Finalizing"));
    QVERIFY(!backend.calls.contains(QStringLiteral("discard_provisional")));
}

void UiContractTest::snapshotCarriesHostSessionId()
{
    QJsonObject root;
    root.insert(QStringLiteral("v"), 1);
    root.insert(QStringLiteral("seq"), 7);
    root.insert(QStringLiteral("session_id"), 99);
    root.insert(QStringLiteral("state"), QStringLiteral("idle"));
    const SnapshotFrame frame = decodeSnapshot(root);
    QVERIFY(frame.valid);
    QCOMPARE(frame.sessionId, static_cast<quint64>(99));
}

void UiContractTest::staleReleaseDoesNotEndNewProvisional()
{
    ProvisionalBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Arming"));
    // 旧段的 release 因 UI 阻塞晚到，物理时间早于本次 press：不能结束新段。
    controller.onHotkeyReleasedAt(400);
    QTest::qWait(30);
    QCOMPARE(controller.state(), QStringLiteral("Arming"));
    QVERIFY(!backend.calls.contains(QStringLiteral("discard_provisional")));

    controller.onHotkeyReleasedAt(700);
    QTRY_COMPARE(controller.state(), QStringLiteral("Idle"));
    QVERIFY(backend.calls.contains(QStringLiteral("discard_provisional")));
}

void UiContractTest::provisionalVoiceCommitsFromOnset()
{
    ProvisionalBackend backend;
    backend.onset = 12;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(backend.calls.contains(QStringLiteral("commit_provisional")));
    QVERIFY(!backend.calls.contains(QStringLiteral("begin_session")));

    controller.onHotkeyReleasedAt(900);
    QTRY_COMPARE(backend.calls.contains(QStringLiteral("end_and_stop")), true);
    QCOMPARE(controller.state(), QStringLiteral("Finalizing"));
}


void UiContractTest::repeatedFinishingDoesNotResetFinalizeTimeout()
{
    startRecording();
    m_backend->publishFinishing();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Finalizing"));

    // 真实 ASR 收尾期间按 500 ms 心跳持续推 `finishing`；这里用更密的
    // 100 ms 心跳，确认计时器不会被每一帧重置。等待略长于 6 s。
    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < 6300) {
        m_backend->publishFinishing();
        QTest::qWait(100);
    }

    QCOMPARE(m_controller->state(), QStringLiteral("Error"));
    QVERIFY(m_controller->errorText().contains(QStringLiteral("没等到最终结果")));
}


void UiContractTest::firstStreamingRecordedAfterProvisionalCommit()
{
    StreamingAfterCommitBackend backend;
    backend.onset = 12;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    ProbeLogCapture capture;

    controller.onHotkeyPressedAt(500);
    // provisional 提交后状态已经是 Recording，此时 streaming 快照才到。
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QTRY_VERIFY_WITH_TIMEOUT(
        capture.contains(QStringLiteral("\"evt\":\"first_streaming\"")), 2000);

    // 等第二帧 streaming 心跳到达后，确认仍然只打了一次点。
    QTest::qWait(120);
    int hits = 0;
    for (const QString &line : g_capturedLogs) {
        if (line.contains(QStringLiteral("\"evt\":\"first_streaming\""))) {
            ++hits;
        }
    }
    QCOMPARE(hits, 1);
    QCOMPARE(controller.state(), QStringLiteral("Recording"));
}


void UiContractTest::cancelEmitsTerminalOutcome()
{
    StreamingAfterCommitBackend backend;
    backend.onset = 12;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    ProbeLogCapture capture;
    controller.onHotkeyPressedAt(400);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));

    controller.onCancel();
    QTRY_COMPARE(controller.state(), QStringLiteral("Cancelling"));

    // 取消路径以前完全不产 session_end，日志里这次按键就消失了。
    QVERIFY(capture.contains(QStringLiteral("\"evt\":\"session_end\"")));
    QVERIFY(capture.contains(QStringLiteral("\"outcome\":\"cancelled\"")));
}

void UiContractTest::rapidDiscardEmitsTerminalOutcome()
{
    OverlapBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("old-editor"), false, 60000);

    controller.onHotkeyPressedAt(500);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    controller.onHotkeyReleasedAt(1000);
    controller.onHotkeyPressedAt(1080);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    QVERIFY(backend.calls.contains(QStringLiteral("overlap_begin")));

    ProbeLogCapture capture;
    // rapid 新段只按了 20ms：走丢弃分支，这条路径以前同样不产 session_end。
    controller.onHotkeyReleasedAt(1100);
    QTRY_COMPARE(controller.state(), QStringLiteral("Idle"));
    QVERIFY(backend.calls.contains(QStringLiteral("discard_active")));
    QVERIFY(capture.contains(QStringLiteral("\"outcome\":\"rapid\"")));
}

void UiContractTest::terminalEventIsSingleAndCarriesOutcome()
{
    StreamingAfterCommitBackend backend;
    backend.onset = 12;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    ProbeLogCapture capture;
    controller.onHotkeyPressedAt(300);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    controller.onCancel();
    QTRY_COMPARE(controller.state(), QStringLiteral("Cancelling"));
    controller.onCancel();  // 重复取消不能产生第二个终局
    QTest::qWait(200);

    int terminals = 0;
    for (const QString &line : g_capturedLogs) {
        if (line.contains(QStringLiteral("\"evt\":\"session_end\""))) {
            ++terminals;
        }
    }
    QCOMPARE(terminals, 1);
    QVERIFY(capture.contains(QStringLiteral("\"outcome\":\"cancelled\"")));
}


void UiContractTest::cancelDoesNotPoisonPairingWarn()
{
    // 取消路径 addon 按设计不发 release（先清 m_pressed）。之后一场正常完成的
    // 会话不能因为累计 press/release 差 1 就报 pairing_warn。
    ProbeLogCapture capture;

    m_controller->onHotkeyPressedAt(400);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    m_controller->onCancel();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));

    // 取消会作废当前目标票据，下一次按下前 broker 会重新下发 focus_in。
    m_controller->setMockTarget(QStringLiteral("mock-editor"), false, 60000);
    m_controller->onHotkeyPressedAt(2000);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));
    m_controller->onHotkeyReleasedAt(2600);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));

    bool sawCompleted = false;
    for (const QString &line : g_capturedLogs) {
        if (line.contains(QStringLiteral("\"outcome\":\"completed\""))) {
            sawCompleted = true;
        }
        QVERIFY2(!line.contains(QStringLiteral("\"evt\":\"pairing_warn\"")),
                 qPrintable(line));
    }
    QVERIFY(sawCompleted);
}

void UiContractTest::sessionTraceFileIsSingleLineAndSelfHealing()
{
    QTemporaryDir traceDir;
    QVERIFY(traceDir.isValid());
    qputenv("VOICE_STACK_SESSION_TRACE_DIR", traceDir.path().toUtf8());
    const QString path = traceDir.path() + QStringLiteral("/sessions.jsonl");

    // 预置一条半行残迹（模拟进程被杀），写入方应当把它清掉而不是继续累积。
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("{\"evt\":\"session_en");
    }

    StreamingAfterCommitBackend backend;
    backend.onset = 12;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    QVERIFY(controller.initialize());
    controller.setMockTarget(QStringLiteral("editor"), false, 60000);

    controller.onHotkeyPressedAt(600);
    QTRY_COMPARE(controller.state(), QStringLiteral("Recording"));
    controller.onCancel();
    QTRY_COMPARE(controller.state(), QStringLiteral("Cancelling"));
    QTest::qWait(100);

    QFile out(path);
    QVERIFY(out.open(QIODevice::ReadOnly | QIODevice::Text));
    const QStringList lines =
        QString::fromUtf8(out.readAll()).split('\n', Qt::SkipEmptyParts);
    out.close();
    qunsetenv("VOICE_STACK_SESSION_TRACE_DIR");

    // 一次取消只留一条终局；pairing_warn 只进 journal，不进这个文件。
    QCOMPARE(lines.size(), 1);
    QVERIFY(lines.first().contains(QStringLiteral("\"evt\":\"session_end\"")));
    QVERIFY(lines.first().contains(QStringLiteral("\"outcome\":\"cancelled\"")));
    QVERIFY(!lines.first().contains(QStringLiteral("session_en\"")));
}

QTEST_GUILESS_MAIN(UiContractTest)
#include "ui_contract_test.moc"
