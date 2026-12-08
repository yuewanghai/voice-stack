#include "atspi_sink.h"

#include <QtTest>

using namespace voice::delivery;
using namespace voice::delivery::atspi;

namespace {

class FakeAtspiBridge : public AtspiBridge {
public:
    bool isAvailable() const override { return available; }

    Result insertText(const QString &text, const TargetLease &lease) override
    {
        ++calls;
        lastLease = lease;
        return result;
    }

    bool available = true;
    Result result;
    int calls = 0;
    TargetLease lastLease;
};

TargetLease makeLease()
{
    TargetLease lease;
    lease.leaseId = QStringLiteral("lease-1");
    lease.pid = 1234;
    lease.capturedAt = QDateTime::currentDateTimeUtc();
    lease.expiresAt = lease.capturedAt.addSecs(60);
    return lease;
}

} // namespace

class AtspiSinkTest : public QObject {
    Q_OBJECT

private slots:
    void missingPidRefusesBlindWrite();
    void sensitiveTargetBlocked();
    void unavailableBridgeFails();
    void insertsThroughBridge();
};

void AtspiSinkTest::missingPidRefusesBlindWrite()
{
    auto bridge = std::make_shared<FakeAtspiBridge>();
    AtspiSink sink(bridge);
    TargetLease lease = makeLease();
    lease.pid = 0;

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), lease, [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(result.outcome, Outcome::TargetUnavailable);
    QCOMPARE(bridge->calls, 0);
}

void AtspiSinkTest::sensitiveTargetBlocked()
{
    auto bridge = std::make_shared<FakeAtspiBridge>();
    AtspiSink sink(bridge);
    TargetLease lease = makeLease();
    lease.sensitive = true;

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), lease, [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(result.outcome, Outcome::SensitiveBlocked);
    QCOMPARE(bridge->calls, 0);
}

void AtspiSinkTest::unavailableBridgeFails()
{
    auto bridge = std::make_shared<FakeAtspiBridge>();
    bridge->available = false;
    AtspiSink sink(bridge);

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), makeLease(), [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(result.outcome, Outcome::TargetUnavailable);
}

void AtspiSinkTest::insertsThroughBridge()
{
    auto bridge = std::make_shared<FakeAtspiBridge>();
    bridge->result.outcome = Outcome::Inserted;
    bridge->result.detail = QStringLiteral("fake insert");
    AtspiSink sink(bridge);

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), makeLease(), [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QTRY_COMPARE_WITH_TIMEOUT(callbacks, 1, 1000);
    QCOMPARE(result.outcome, Outcome::Inserted);
    QCOMPARE(bridge->calls, 1);
    QCOMPARE(bridge->lastLease.pid, qint64(1234));
}

QTEST_GUILESS_MAIN(AtspiSinkTest)
#include "atspi_sink_test.moc"
