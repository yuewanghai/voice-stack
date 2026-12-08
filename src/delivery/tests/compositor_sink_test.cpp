#include "compositor_sink.h"

#include <QtTest>

using namespace voice::delivery;
using namespace voice::delivery::compositor;

namespace {

class FakeCompositorBackend : public CompositorBackend {
public:
    bool isAvailable() const override { return available; }

    Result insertText(const QString &text, const TargetLease &lease) override
    {
        ++calls;
        lastLease = lease;
        lastText = text;
        return result;
    }

    bool available = true;
    Result result;
    int calls = 0;
    QString lastText;
    TargetLease lastLease;
};

TargetLease makeLease()
{
    TargetLease lease;
    lease.leaseId = QStringLiteral("lease-1");
    lease.windowId = QStringLiteral("12345");
    lease.pid = 1234;
    lease.capturedAt = QDateTime::currentDateTimeUtc();
    lease.expiresAt = lease.capturedAt.addSecs(60);
    return lease;
}

} // namespace

class CompositorSinkTest : public QObject {
    Q_OBJECT

private slots:
    void missingWindowRefusesBlindTyping();
    void sensitiveTargetBlocked();
    void unavailableBackendFails();
    void insertsThroughBackend();
    void featureGateDefaultsOff();
    void nonAsciiRejectedBeforeTyping();
};

void CompositorSinkTest::missingWindowRefusesBlindTyping()
{
    auto backend = std::make_shared<FakeCompositorBackend>();
    CompositorSink sink(backend);
    TargetLease lease = makeLease();
    lease.windowId.clear();

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), lease, [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(result.outcome, Outcome::TargetUnavailable);
    QCOMPARE(backend->calls, 0);
}

void CompositorSinkTest::sensitiveTargetBlocked()
{
    auto backend = std::make_shared<FakeCompositorBackend>();
    CompositorSink sink(backend);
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
    QCOMPARE(backend->calls, 0);
}

void CompositorSinkTest::unavailableBackendFails()
{
    auto backend = std::make_shared<FakeCompositorBackend>();
    backend->available = false;
    CompositorSink sink(backend);

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), makeLease(), [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(result.outcome, Outcome::TargetUnavailable);
}

void CompositorSinkTest::insertsThroughBackend()
{
    auto backend = std::make_shared<FakeCompositorBackend>();
    backend->result.outcome = Outcome::Inserted;
    CompositorSink sink(backend);

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), makeLease(), [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QTRY_COMPARE_WITH_TIMEOUT(callbacks, 1, 1000);
    QCOMPARE(result.outcome, Outcome::Inserted);
    QCOMPARE(backend->calls, 1);
    QCOMPARE(backend->lastText, QStringLiteral("hello"));
}

void CompositorSinkTest::featureGateDefaultsOff()
{
    qputenv("VOICE_DELIVERY_ENABLE_COMPOSITOR", "0");
    auto backend = makeCommandCompositorBackend();
    QVERIFY(!backend->isAvailable());
    qunsetenv("VOICE_DELIVERY_ENABLE_COMPOSITOR");
}

void CompositorSinkTest::nonAsciiRejectedBeforeTyping()
{
    qputenv("VOICE_DELIVERY_ENABLE_COMPOSITOR", "1");
    qputenv("XDG_SESSION_TYPE", "x11");
    qputenv("DISPLAY", ":0");
    auto backend = makeCommandCompositorBackend();
    if (!backend->isAvailable()) {
        qunsetenv("VOICE_DELIVERY_ENABLE_COMPOSITOR");
        QSKIP("xdotool 不在当前环境，跳过真实命令探测");
    }

    TargetLease lease = makeLease();
    const Result result = backend->insertText(QStringLiteral("你好"), lease);
    QCOMPARE(result.outcome, Outcome::Unsupported);
    QVERIFY(result.detail.contains(QStringLiteral("ASCII")));

    qunsetenv("VOICE_DELIVERY_ENABLE_COMPOSITOR");
}

QTEST_GUILESS_MAIN(CompositorSinkTest)
#include "compositor_sink_test.moc"
