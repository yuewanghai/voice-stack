#include "ordered_delivery_queue.h"

#include <QDateTime>
#include <QRandomGenerator>
#include <QSet>
#include <QtTest>

#include <deque>
#include <functional>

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

DeliveryResult inserted()
{
    DeliveryResult result;
    result.outcome = DeliveryOutcome::Inserted;
    return result;
}
} // namespace

class OrderedDeliveryQueueTest : public QObject {
    Q_OBJECT

private slots:
    void secondFinalWaitsForFirst();
    void emptyGapDoesNotBlockNextSession();
    void unknownSessionIsRejected();
    void duplicateSubmitIsRejected();
    void dropTicketRemovesPendingOnly();
    void clearPendingKeepsInFlight();
    void resultCarriesSessionSeq();
    void targetCanBeRestoredBeforeSubmit();
    void randomizedProduceAndAckPreservesOrderAndNoHole();
};

void OrderedDeliveryQueueTest::secondFinalWaitsForFirst()
{
    std::deque<std::function<void(const DeliveryResult &)>> pending;
    QStringList delivered;
    OrderedDeliveryQueue queue(
        [&](const QString &text, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            delivered.append(text);
            pending.push_back(std::move(done));
            return true;
        },
        [](quint64, const DeliveryResult &) {}, [](const QString &) {});

    queue.beginSession(1, makeTicket(QStringLiteral("ticket-a")));
    queue.beginSession(2, makeTicket(QStringLiteral("ticket-b")));
    QCOMPARE(queue.submit(2, QStringLiteral("second")),
             OrderedDeliveryQueue::SubmitResult::Submitted);
    // 后开始的 session 不能越过前面的 submit 先交付。
    QCOMPARE(delivered.size(), 0);
    QCOMPARE(queue.nextSeq(), quint64(1));

    QCOMPARE(queue.submit(1, QStringLiteral("first")),
             OrderedDeliveryQueue::SubmitResult::Submitted);
    QCOMPARE(delivered, QStringList({QStringLiteral("first")}));
    QCOMPARE(queue.inFlightSeq(), quint64(1));

    pending.front()(inserted());
    QCOMPARE(delivered, QStringList({QStringLiteral("first"), QStringLiteral("second")}));
    QCOMPARE(queue.inFlightSeq(), quint64(2));

    pending.back()(inserted());
    QVERIFY(!queue.busy());
    QCOMPARE(queue.pendingCount(), 0);
}

void OrderedDeliveryQueueTest::emptyGapDoesNotBlockNextSession()
{
    std::deque<std::function<void(const DeliveryResult &)>> pending;
    QStringList delivered;
    OrderedDeliveryQueue queue(
        [&](const QString &text, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            delivered.append(text);
            pending.push_back(std::move(done));
            return true;
        },
        [](quint64, const DeliveryResult &) {}, [](const QString &) {});

    queue.beginSession(1, makeTicket(QStringLiteral("ticket-a")));
    queue.beginSession(2, makeTicket(QStringLiteral("ticket-b")));
    queue.submit(2, QStringLiteral("second"));
    QCOMPARE(delivered.size(), 0);

    // 第一段空 final 必须 resolve；否则队列永远等 seq=1。
    queue.resolve(1);
    QCOMPARE(delivered, QStringList({QStringLiteral("second")}));
    QCOMPARE(queue.inFlightSeq(), quint64(2));
}

void OrderedDeliveryQueueTest::unknownSessionIsRejected()
{
    OrderedDeliveryQueue queue(
        [](const QString &, const TargetTicket &,
           std::function<void(const DeliveryResult &)>) { return true; },
        [](quint64, const DeliveryResult &) {}, [](const QString &) {});

    QCOMPARE(queue.submit(9, QStringLiteral("text")),
             OrderedDeliveryQueue::SubmitResult::UnknownSession);
    QCOMPARE(queue.pendingCount(), 0);
}

void OrderedDeliveryQueueTest::duplicateSubmitIsRejected()
{
    std::function<void(const DeliveryResult &)> pending;
    int delivered = 0;
    OrderedDeliveryQueue queue(
        [&](const QString &, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            ++delivered;
            pending = std::move(done);
            return true;
        },
        [](quint64, const DeliveryResult &) {}, [](const QString &) {});

    queue.beginSession(1, makeTicket(QStringLiteral("ticket-a")));
    QCOMPARE(queue.submit(1, QStringLiteral("first")),
             OrderedDeliveryQueue::SubmitResult::Submitted);
    QCOMPARE(queue.submit(1, QStringLiteral("first-again")),
             OrderedDeliveryQueue::SubmitResult::Duplicate);
    QCOMPARE(delivered, 1);

    pending(inserted());
}

void OrderedDeliveryQueueTest::dropTicketRemovesPendingOnly()
{
    std::deque<std::function<void(const DeliveryResult &)>> pending;
    QStringList delivered;
    OrderedDeliveryQueue queue(
        [&](const QString &text, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            delivered.append(text);
            pending.push_back(std::move(done));
            return true;
        },
        [](quint64, const DeliveryResult &) {}, [](const QString &) {});

    queue.beginSession(1, makeTicket(QStringLiteral("ticket-a")));
    queue.beginSession(2, makeTicket(QStringLiteral("ticket-b")));
    queue.submit(1, QStringLiteral("first"));
    queue.submit(2, QStringLiteral("second"));
    QCOMPARE(queue.pendingCount(), 2);

    queue.dropTicket(QStringLiteral("ticket-b"));
    QCOMPARE(queue.pendingCount(), 1);
    QCOMPARE(queue.inFlightSeq(), quint64(1));

    pending.front()(inserted());
    QVERIFY(!queue.busy());
    QCOMPARE(delivered.size(), 1);
}

void OrderedDeliveryQueueTest::clearPendingKeepsInFlight()
{
    std::function<void(const DeliveryResult &)> pending;
    OrderedDeliveryQueue queue(
        [&](const QString &, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            pending = std::move(done);
            return true;
        },
        [](quint64, const DeliveryResult &) {}, [](const QString &) {});

    queue.beginSession(1, makeTicket(QStringLiteral("ticket-a")));
    queue.beginSession(2, makeTicket(QStringLiteral("ticket-b")));
    queue.submit(1, QStringLiteral("first"));
    queue.submit(2, QStringLiteral("second"));
    QVERIFY(queue.busy());
    QCOMPARE(queue.pendingCount(), 2);

    queue.clearPending();
    QCOMPARE(queue.pendingCount(), 1);
    QVERIFY(queue.busy());

    pending(inserted());
    QVERIFY(!queue.busy());
}

void OrderedDeliveryQueueTest::resultCarriesSessionSeq()
{
    QList<quint64> reported;
    std::function<void(const DeliveryResult &)> pending;
    OrderedDeliveryQueue queue(
        [&](const QString &, const TargetTicket &,
            std::function<void(const DeliveryResult &)> done) {
            pending = std::move(done);
            return true;
        },
        [&](quint64 seq, const DeliveryResult &) { reported.append(seq); },
        [](const QString &) {});

    queue.beginSession(4, makeTicket(QStringLiteral("ticket-b")));
    QCOMPARE(queue.submit(4, QStringLiteral("four")),
             OrderedDeliveryQueue::SubmitResult::Submitted);
    pending(inserted());
    QCOMPARE(reported, QList<quint64>({4}));
}

void OrderedDeliveryQueueTest::targetCanBeRestoredBeforeSubmit()
{
    QString targetId;
    std::function<void(const DeliveryResult &)> pending;
    OrderedDeliveryQueue queue(
        [&](const QString &, const TargetTicket &target,
            std::function<void(const DeliveryResult &)> done) {
            targetId = target.ticketId;
            pending = std::move(done);
            return true;
        },
        [](quint64, const DeliveryResult &) {}, [](const QString &) {});

    queue.beginSession(1, makeTicket(QStringLiteral("ticket-new")));
    queue.setTarget(1, makeTicket(QStringLiteral("ticket-old")));
    queue.submit(1, QStringLiteral("text"));
    QCOMPARE(targetId, QStringLiteral("ticket-old"));
    pending(inserted());
}

void OrderedDeliveryQueueTest::randomizedProduceAndAckPreservesOrderAndNoHole()
{
    constexpr int kSessionCount = 24;

    for (quint32 seed = 0; seed < 120; ++seed) {
        QRandomGenerator rng(seed);
        std::deque<std::function<void(const DeliveryResult &)>> pending;
        QStringList started;
        QSet<quint64> produced;
        QSet<quint64> completed;
        bool emptySession[kSessionCount + 1] = {};

        OrderedDeliveryQueue queue(
            [&](const QString &text, const TargetTicket &,
                std::function<void(const DeliveryResult &)> done) {
                started.append(text);
                pending.push_back(std::move(done));
                return true;
            },
            [&](quint64 seq, const DeliveryResult &) { completed.insert(seq); },
            [](const QString &) {});

        for (int i = 1; i <= kSessionCount; ++i) {
            const auto seq = static_cast<quint64>(i);
            queue.beginSession(seq, makeTicket(QStringLiteral("ticket-%1").arg(i)));
            emptySession[i] = rng.bounded(3) == 0;
        }

        int steps = 0;
        while (completed.size() < kSessionCount && steps++ < 5000) {
            QList<quint64> candidates;
            for (quint64 seq = 1; seq <= kSessionCount; ++seq) {
                if (!produced.contains(seq)) {
                    candidates.append(seq);
                }
            }

            const bool shouldProduce = !candidates.isEmpty()
                && (pending.empty() || rng.bounded(3) != 0);
            if (shouldProduce) {
                const quint64 seq = candidates.at(rng.bounded(candidates.size()));
                produced.insert(seq);
                if (emptySession[static_cast<int>(seq)]) {
                    queue.resolve(seq);
                    completed.insert(seq);
                } else {
                    QCOMPARE(queue.submit(seq, QString::number(seq)),
                             OrderedDeliveryQueue::SubmitResult::Submitted);
                }
            }

            if (!pending.empty()
                && (candidates.isEmpty() || produced.size() == kSessionCount
                    || rng.bounded(2) == 0)) {
                auto done = std::move(pending.front());
                pending.pop_front();
                done(inserted());
            }
        }

        QVERIFY2(completed.size() == kSessionCount,
                 qPrintable(QStringLiteral("seed=%1 completed=%2 pending=%3 next=%4")
                                .arg(seed).arg(completed.size())
                                .arg(queue.pendingCount()).arg(queue.nextSeq())));
        QVERIFY(!queue.busy());
        QCOMPARE(queue.pendingCount(), 0);

        quint64 previous = 0;
        for (const QString &text : started) {
            const quint64 seq = text.toULongLong();
            QVERIFY2(seq > previous,
                     qPrintable(QStringLiteral("seed=%1 delivery order %2 after %3")
                                    .arg(seed).arg(seq).arg(previous)));
            previous = seq;
        }
    }
}

QTEST_MAIN(OrderedDeliveryQueueTest)
#include "ordered_delivery_queue_test.moc"
