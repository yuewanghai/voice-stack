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
    void overflowDropsOldest();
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

void DeferredDeliveryQueueTest::overflowDropsOldest()
{
    std::function<void(const DeliveryResult &)> pending;
    QStringList delivered;
    DeferredDeliveryQueue queue(
        [&](const QString &text, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            delivered.append(text);
            pending = std::move(done);
            return true;
        },
        [](const DeliveryResult &) {}, [](const QString &) {});

    // 第一笔在途，后面的条目全部堆在队列里；超过 64 后丢最旧。
    const int total = DeferredDeliveryQueue::kMaxPending + 10;
    for (int i = 0; i < total; ++i) {
        queue.rememberTarget(i, makeTicket(QStringLiteral("ticket-%1").arg(i)));
        QCOMPARE(queue.submit(i, QStringLiteral("text-%1").arg(i)),
                 DeferredDeliveryQueue::SubmitResult::Submitted);
    }

    QCOMPARE(delivered.size(), 1);
    QCOMPARE(delivered.front(), QStringLiteral("text-0"));
    QCOMPARE(queue.pendingCount(), DeferredDeliveryQueue::kMaxPending);
    QCOMPARE(queue.droppedCount(), 9);

    DeliveryResult result;
    result.outcome = DeliveryOutcome::Inserted;
    pending(result);
    // 回调后队列会立刻推进下一笔，因此仍 busy，但在途项已经换成第二笔。
    QCOMPARE(delivered.size(), 2);
    QCOMPARE(delivered.back(), QStringLiteral("text-10"));
    QCOMPARE(queue.pendingCount(), DeferredDeliveryQueue::kMaxPending - 1);
}

QTEST_MAIN(DeferredDeliveryQueueTest)
#include "deferred_delivery_queue_test.moc"
