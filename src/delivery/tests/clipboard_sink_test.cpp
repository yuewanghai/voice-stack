#include "clipboard_sink.h"

#include <QtTest>

using namespace voice::delivery;
using namespace voice::delivery::qt;

class ClipboardSinkTest : public QObject {
    Q_OBJECT

private slots:
    void writesThroughInjectedWriter();
    void reportsClipboardUnavailable();
    void ignoresLeaseState();
};

void ClipboardSinkTest::writesThroughInjectedWriter()
{
    QString written;
    ClipboardSink sink([&written](const QString &text) {
        written = text;
        return true;
    });

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), TargetLease{}, [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(written, QStringLiteral("hello"));
    QCOMPARE(result.outcome, Outcome::CopiedFallback);
}

void ClipboardSinkTest::reportsClipboardUnavailable()
{
    ClipboardSink sink([](const QString &) { return false; });

    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), TargetLease{}, [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(result.outcome, Outcome::ClipboardUnavailable);
}

void ClipboardSinkTest::ignoresLeaseState()
{
    TargetLease lease;
    lease.leaseId = QStringLiteral("stale");
    lease.markStale();
    lease.editable = false;

    ClipboardSink sink([](const QString &) { return true; });
    Result result;
    int callbacks = 0;
    sink.deliver(QStringLiteral("hello"), lease, [&](const Result &r) {
        result = r;
        ++callbacks;
    });

    QCOMPARE(callbacks, 1);
    QCOMPARE(result.outcome, Outcome::CopiedFallback);
}

QTEST_GUILESS_MAIN(ClipboardSinkTest)
#include "clipboard_sink_test.moc"
