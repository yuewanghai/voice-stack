#include "delivery_router.h"

#include <QSignalSpy>
#include <QTimer>
#include <QtTest>

#include <atomic>
#include <memory>

using namespace voice::delivery;

namespace {

class FakeSink : public DeliverySink {
public:
    enum class Mode {
        Sync,
        Async,
        Double,
        Silent,
        Throw,
    };

    FakeSink(SinkRole role, QString name, Mode mode = Mode::Sync)
        : m_role(role)
        , m_name(std::move(name))
        , m_mode(mode)
    {
    }

    SinkRole role() const override { return m_role; }
    QString name() const override { return m_name; }
    bool isAvailable() const override { return available; }
    bool requiresLiveTarget() const override { return liveTarget; }
    bool requiresEditableTarget() const override { return editableTarget; }
    int timeoutMs() const override { return timeout; }
    Outcome timeoutOutcome() const override { return timeoutResult; }

    void deliver(const QString &text,
                 const TargetLease &lease,
                 DeliveryCallback callback) override
    {
        ++callCount;
        lastText = text;
        lastLease = lease;
        Result result;
        result.outcome = outcome;
        result.detail = detail;
        result.text = text;

        switch (m_mode) {
        case Mode::Sync:
            callback(result);
            break;
        case Mode::Async:
            QTimer::singleShot(0, [callback, result]() { callback(result); });
            break;
        case Mode::Double:
            callback(result);
            callback(result);
            break;
        case Mode::Silent:
            break;
        case Mode::Throw:
            throw std::runtime_error("fake sink failure");
        }
    }

    SinkRole m_role;
    QString m_name;
    Mode m_mode;
    bool available = true;
    bool liveTarget = true;
    bool editableTarget = true;
    int timeout = 800;
    Outcome timeoutResult = Outcome::OutcomeUnknown;
    Outcome outcome = Outcome::Inserted;
    QString detail = QStringLiteral("fake");
    int callCount = 0;
    QString lastText;
    TargetLease lastLease;
};

TargetLease makeLease()
{
    TargetLease lease;
    lease.leaseId = QStringLiteral("lease-1");
    lease.appId = QStringLiteral("editor");
    lease.windowId = QStringLiteral("window-1");
    lease.pid = 1234;
    lease.focusEpoch = 7;
    lease.capturedAt = QDateTime::currentDateTimeUtc();
    lease.expiresAt = lease.capturedAt.addSecs(60);
    return lease;
}

struct Harness {
    DeliveryRouter router;
    std::shared_ptr<FakeSink> protocol;
    std::shared_ptr<FakeSink> clipboard;
    Result result;
    int callbacks = 0;

    Harness(FakeSink::Mode protocolMode = FakeSink::Mode::Sync,
            FakeSink::Mode clipboardMode = FakeSink::Mode::Sync)
    {
        protocol = std::make_shared<FakeSink>(SinkRole::Protocol, QStringLiteral("protocol"), protocolMode);
        clipboard = std::make_shared<FakeSink>(SinkRole::Clipboard, QStringLiteral("clipboard"), clipboardMode);
        clipboard->liveTarget = false;
        clipboard->editableTarget = false;
        clipboard->timeout = 50;
        clipboard->timeoutResult = Outcome::ClipboardUnavailable;
        clipboard->outcome = Outcome::CopiedFallback;
        router.addSink(protocol);
        router.addSink(clipboard);
    }

    DeliveryCallback callback()
    {
        return [this](const Result &r) {
            result = r;
            ++callbacks;
        };
    }

    void deliver(const TargetLease &lease)
    {
        router.deliver(QStringLiteral("hello"), lease, callback());
    }
};

} // namespace

class DeliveryCoreTest : public QObject {
    Q_OBJECT

private slots:
    void protocolInsertedStopsBeforeClipboard();
    void targetUnavailableFallsBackToClipboard();
    void expiredTargetUsesClipboard();
    void staleTargetUsesClipboard();
    void readonlyTargetUsesClipboard();
    void unavailableSinkIsSkipped();
    void sensitiveBlocksAllSinks();
    void outcomeUnknownStopsWithoutClipboard();
    void duplicateCallbackCountedOnce();
    void lateCallbackAfterTimeoutIgnored();
    void clipboardTimeoutMapsToUnsupported();
    void manualCopyAllowedForSensitiveTarget();
    void noSinksReturnsUnsupported();
    void sinkThrowBecomesOutcomeUnknown();
    void sinkOrderIsStableByRole();
};

void DeliveryCoreTest::protocolInsertedStopsBeforeClipboard()
{
    Harness h;
    h.deliver(makeLease());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::Inserted);
    QCOMPARE(h.protocol->callCount, 1);
    QCOMPARE(h.clipboard->callCount, 0);
    QVERIFY(h.result.autoCopyAllowed);
}

void DeliveryCoreTest::targetUnavailableFallsBackToClipboard()
{
    Harness h;
    h.protocol->outcome = Outcome::TargetUnavailable;
    h.protocol->detail = QStringLiteral("no input context");
    h.deliver(makeLease());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::CopiedFallback);
    QCOMPARE(h.protocol->callCount, 1);
    QCOMPARE(h.clipboard->callCount, 1);
    QVERIFY(h.result.detail.isEmpty() || h.result.detail == QStringLiteral("fake"));
}

void DeliveryCoreTest::expiredTargetUsesClipboard()
{
    Harness h;
    TargetLease lease = makeLease();
    lease.expiresAt = QDateTime::currentDateTimeUtc().addSecs(-1);
    h.deliver(lease);
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::CopiedFallback);
    QCOMPARE(h.protocol->callCount, 0);
    QCOMPARE(h.clipboard->callCount, 1);
}

void DeliveryCoreTest::staleTargetUsesClipboard()
{
    Harness h;
    TargetLease lease = makeLease();
    lease.markStale();
    h.deliver(lease);
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::CopiedFallback);
    QCOMPARE(h.protocol->callCount, 0);
    QCOMPARE(h.clipboard->callCount, 1);
}

void DeliveryCoreTest::readonlyTargetUsesClipboard()
{
    Harness h;
    TargetLease lease = makeLease();
    lease.editable = false;
    h.deliver(lease);
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::CopiedFallback);
    QCOMPARE(h.protocol->callCount, 0);
    QCOMPARE(h.clipboard->callCount, 1);
}

void DeliveryCoreTest::unavailableSinkIsSkipped()
{
    Harness h;
    h.protocol->available = false;
    h.deliver(makeLease());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::CopiedFallback);
    QCOMPARE(h.protocol->callCount, 0);
    QCOMPARE(h.clipboard->callCount, 1);
}

void DeliveryCoreTest::sensitiveBlocksAllSinks()
{
    Harness h;
    TargetLease lease = makeLease();
    lease.sensitive = true;
    h.deliver(lease);
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::SensitiveBlocked);
    QCOMPARE(h.protocol->callCount, 0);
    QCOMPARE(h.clipboard->callCount, 0);
    QVERIFY(!h.result.autoCopyAllowed);
}

void DeliveryCoreTest::outcomeUnknownStopsWithoutClipboard()
{
    Harness h;
    h.protocol->outcome = Outcome::OutcomeUnknown;
    h.deliver(makeLease());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::OutcomeUnknown);
    QCOMPARE(h.protocol->callCount, 1);
    QCOMPARE(h.clipboard->callCount, 0);
    QVERIFY(!h.result.autoCopyAllowed);
}

void DeliveryCoreTest::duplicateCallbackCountedOnce()
{
    Harness h(FakeSink::Mode::Double);
    h.deliver(makeLease());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::Inserted);
    QCOMPARE(h.protocol->callCount, 1);
}

void DeliveryCoreTest::lateCallbackAfterTimeoutIgnored()
{
    Harness h(FakeSink::Mode::Silent);
    h.protocol->timeout = 60;
    h.deliver(makeLease());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::OutcomeUnknown);
    QTest::qWait(200);
    QCOMPARE(h.callbacks, 1);
}

void DeliveryCoreTest::clipboardTimeoutMapsToUnsupported()
{
    Harness h;
    h.protocol->outcome = Outcome::TargetUnavailable;
    h.clipboard->m_mode = FakeSink::Mode::Silent;
    h.clipboard->timeout = 30;
    h.deliver(makeLease());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::Unsupported);
    QCOMPARE(h.clipboard->callCount, 1);
    QVERIFY(h.result.detail.contains(QStringLiteral("clipboard")));
}

void DeliveryCoreTest::manualCopyAllowedForSensitiveTarget()
{
    Harness h;
    h.clipboard->outcome = Outcome::CopiedFallback;
    h.router.copy(QStringLiteral("secret"), h.callback());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::CopiedFallback);
    QCOMPARE(h.clipboard->callCount, 1);
    QCOMPARE(h.protocol->callCount, 0);
}

void DeliveryCoreTest::noSinksReturnsUnsupported()
{
    DeliveryRouter router;
    Result result;
    int callbacks = 0;
    router.deliver(QStringLiteral("hello"), makeLease(),
                   [&](const Result &r) {
                       result = r;
                       ++callbacks;
                   });
    QTRY_COMPARE_WITH_TIMEOUT(callbacks, 1, 1000);
    QCOMPARE(result.outcome, Outcome::Unsupported);
}

void DeliveryCoreTest::sinkThrowBecomesOutcomeUnknown()
{
    Harness h(FakeSink::Mode::Throw);
    h.deliver(makeLease());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, Outcome::OutcomeUnknown);
    QCOMPARE(h.clipboard->callCount, 0);
}

void DeliveryCoreTest::sinkOrderIsStableByRole()
{
    DeliveryRouter router;
    auto clipboard = std::make_shared<FakeSink>(SinkRole::Clipboard, QStringLiteral("clipboard"));
    auto protocol = std::make_shared<FakeSink>(SinkRole::Protocol, QStringLiteral("protocol"));
    auto atspi = std::make_shared<FakeSink>(SinkRole::Atspi, QStringLiteral("atspi"));
    clipboard->liveTarget = false;
    clipboard->editableTarget = false;
    clipboard->outcome = Outcome::CopiedFallback;
    router.addSink(clipboard);
    router.addSink(protocol);
    router.addSink(atspi);

    Result result;
    int callbacks = 0;
    router.deliver(QStringLiteral("hello"), makeLease(),
                   [&](const Result &r) {
                       result = r;
                       ++callbacks;
                   });
    QTRY_COMPARE_WITH_TIMEOUT(callbacks, 1, 1000);
    QCOMPARE(result.outcome, Outcome::Inserted);
    QCOMPARE(protocol->callCount, 1);
    QCOMPARE(atspi->callCount, 0);
    QCOMPARE(clipboard->callCount, 0);
}

QTEST_GUILESS_MAIN(DeliveryCoreTest)
#include "delivery_core_test.moc"
