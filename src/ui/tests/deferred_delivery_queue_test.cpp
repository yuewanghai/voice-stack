#include "deferred_delivery_queue.h"

#include <QDateTime>
#include <QtTest>

#include <functional>
#include <vector>

using namespace voice::ui;

namespace {
TargetTicket makeTicket(const QString &id)
{
    TargetTicket ticket;
    ticket.ticketId = id;
    ticket.appId = QStringLiteral("test-editor");
    ticket.focusEpoch = 7;
    ticket.createdAt = QDateTime::currentDateTimeUtc();
    ticket.expiresAt = ticket.createdAt.addSecs(60);
    return ticket;
}
} // namespace

class DeferredDeliveryQueueTest : public QObject {
    Q_OBJECT

private slots:
    void synchronousDeliveryDoesNotDuplicate();
    void missingTargetIsRejected();
    void dropTicketRemovesOnlyThatTicket();
    void clearPendingKeepsInFlight();
};

void DeferredDeliveryQueueTest::synchronousDeliveryDoesNotDuplicate()
{
    QStringList delivered;
    int resultCount = 0;
    DeferredDeliveryQueue queue(
        [&](const QString &text, const TargetTicket &, std::function<void(const DeliveryResult &)> done) {
            delivered.append(text);
            DeliveryResult result;
            result.outcome = DeliveryOutcome::Inserted;
            done(result);
            return true;
        },
        [&](const DeliveryResult &) { ++resultCount; },
        [](const QString &) {});

    queue.rememberTarget(0, makeTicket(QStringLiteral("ticket-a")));
    queue.rememberTarget(1, makeTicket(QStringLiteral("ticket-b")));
    QCOMPARE(queue.submit(0, QStringLiteral("first")),
             DeferredDeliveryQueue::SubmitResult::Submitted);
    QCOMPARE(queue.submit(1, QStringLiteral("second")),
             DeferredDeliveryQueue::SubmitResult::Submitted);

    QCOMPARE(delivered, QStringList({QStringLiteral("first"), QStringLiteral("second")}));
    QCOMPARE(resultCount, 2);
    QVERIFY(!queue.busy());
    QCOMPARE(queue.pendingCount(), 0);
}

void DeferredDeliveryQueueTest::missingTargetIsRejected()
{
    DeferredDeliveryQueue queue(
        [](const QString &, const TargetTicket &,
           std::function<void(const DeliveryResult &)>) { return true; },
        [](const DeliveryResult &) {}, [](const QString &) {});

    QCOMPARE(queue.submit(9, QStringLiteral("text")),
             DeferredDeliveryQueue::SubmitResult::MissingTarget);
    QCOMPARE(queue.pendingCount(), 0);
}

void DeferredDeliveryQueueTest::dropTicketRemovesOnlyThatTicket()
{
    std::vector<std::function<void(const DeliveryResult &)>> pending;
    QStringList delivered;
    DeferredDeliveryQueue queue(
        [&](const QString &text, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            delivered.append(text);
            pending.push_back(done);
            return true;
        },
        [](const DeliveryResult &) {}, [](const QString &) {});

    queue.rememberTarget(0, makeTicket(QStringLiteral("ticket-a")));
    queue.rememberTarget(1, makeTicket(QStringLiteral("ticket-b")));
    queue.submit(0, QStringLiteral("first"));
    queue.submit(1, QStringLiteral("second"));
    QCOMPARE(delivered, QStringList({QStringLiteral("first")}));
    QCOMPARE(queue.pendingCount(), 1);

    queue.dropTicket(QStringLiteral("ticket-b"));
    QCOMPARE(queue.pendingCount(), 0);

    DeliveryResult result;
    result.outcome = DeliveryOutcome::Inserted;
    pending.front()(result);
    QVERIFY(!queue.busy());
    QCOMPARE(delivered.size(), 1);
}

void DeferredDeliveryQueueTest::clearPendingKeepsInFlight()
{
    std::function<void(const DeliveryResult &)> pending;
    DeferredDeliveryQueue queue(
        [&](const QString &, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            pending = std::move(done);
            return true;
        },
        [](const DeliveryResult &) {}, [](const QString &) {});

    queue.rememberTarget(0, makeTicket(QStringLiteral("ticket-a")));
    queue.rememberTarget(1, makeTicket(QStringLiteral("ticket-b")));
    queue.submit(0, QStringLiteral("first"));
    queue.submit(1, QStringLiteral("second"));
    QVERIFY(queue.busy());
    QCOMPARE(queue.pendingCount(), 1);

    queue.clearPending();
    QCOMPARE(queue.pendingCount(), 0);
    QVERIFY(queue.busy());

    DeliveryResult result;
    result.outcome = DeliveryOutcome::Inserted;
    pending(result);
    QVERIFY(!queue.busy());
}

QTEST_MAIN(DeferredDeliveryQueueTest)
#include "deferred_delivery_queue_test.moc"
