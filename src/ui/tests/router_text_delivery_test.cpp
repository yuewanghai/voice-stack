#include "clipboard_sink.h"
#include "delivery/protocol_sink.h"
#include "delivery/router_text_delivery.h"
#include "text_delivery.h"

#include <QtTest>

using namespace voice::ui;
using namespace voice::delivery;

namespace {

class FakeProtocolDelivery : public TextDelivery {
public:
    explicit FakeProtocolDelivery(QObject *parent = nullptr)
        : TextDelivery(parent)
    {
    }

    void deliver(const QString &text,
                 const TargetTicket &ticket,
                 DeliveryCallback callback) override
    {
        ++callCount;
        lastTicket = ticket;
        DeliveryResult result;
        result.outcome = outcome;
        result.detail = detail;
        result.text = text;
        result.autoCopyAllowed = outcome != DeliveryOutcome::SensitiveBlocked
                                 && outcome != DeliveryOutcome::OutcomeUnknown;
        callback(result);
    }

    void copy(const QString &text, DeliveryCallback callback) override
    {
        DeliveryResult result;
        result.outcome = DeliveryOutcome::CopiedFallback;
        result.text = text;
        callback(result);
    }

    QString name() const override { return QStringLiteral("FakeProtocolDelivery"); }

    DeliveryOutcome outcome = DeliveryOutcome::Inserted;
    QString detail = QStringLiteral("fake");
    int callCount = 0;
    TargetTicket lastTicket;
};

TargetTicket makeTicket(bool sensitive = false)
{
    TargetTicket ticket;
    ticket.ticketId = QStringLiteral("ticket-1");
    ticket.appId = QStringLiteral("editor");
    ticket.focusEpoch = 7;
    ticket.sensitive = sensitive;
    ticket.createdAt = QDateTime::currentDateTimeUtc();
    ticket.expiresAt = ticket.createdAt.addSecs(60);
    return ticket;
}

struct Harness {
    FakeProtocolDelivery protocol;
    QString clipboardText;
    int clipboardWrites = 0;
    RouterTextDelivery router;
    DeliveryResult result;
    int callbacks = 0;

    Harness()
    {
        auto clipboard = std::make_shared<voice::delivery::qt::ClipboardSink>(
            [this](const QString &text) {
                clipboardText = text;
                ++clipboardWrites;
                return true;
            });
        router.addSink(std::make_shared<ProtocolSink>(&protocol));
        router.addSink(clipboard);
    }

    void deliver(const TargetTicket &ticket)
    {
        router.deliver(QStringLiteral("hello"), ticket,
                       [this](const DeliveryResult &r) {
                           result = r;
                           ++callbacks;
                       });
    }

    void copy(const QString &text)
    {
        router.copy(text, [this](const DeliveryResult &r) {
            result = r;
            ++callbacks;
        });
    }
};

} // namespace

class RouterTextDeliveryTest : public QObject {
    Q_OBJECT

private slots:
    void protocolInsertedDoesNotCopy();
    void targetUnavailableCopies();
    void invalidTicketCopies();
    void outcomeUnknownDoesNotCopy();
    void sensitiveBlocksEverything();
    void manualCopyBypassesProtocol();
};

void RouterTextDeliveryTest::protocolInsertedDoesNotCopy()
{
    Harness h;
    h.deliver(makeTicket());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, DeliveryOutcome::Inserted);
    QCOMPARE(h.protocol.callCount, 1);
    QCOMPARE(h.clipboardWrites, 0);
}

void RouterTextDeliveryTest::targetUnavailableCopies()
{
    Harness h;
    h.protocol.outcome = DeliveryOutcome::TargetUnavailable;
    h.deliver(makeTicket());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, DeliveryOutcome::CopiedFallback);
    QCOMPARE(h.clipboardWrites, 1);
    QCOMPARE(h.clipboardText, QStringLiteral("hello"));
}

void RouterTextDeliveryTest::invalidTicketCopies()
{
    Harness h;
    TargetTicket ticket = makeTicket();
    ticket.ticketId.clear();
    h.deliver(ticket);
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, DeliveryOutcome::CopiedFallback);
    QCOMPARE(h.protocol.callCount, 0);
    QCOMPARE(h.clipboardWrites, 1);
}

void RouterTextDeliveryTest::outcomeUnknownDoesNotCopy()
{
    Harness h;
    h.protocol.outcome = DeliveryOutcome::OutcomeUnknown;
    h.deliver(makeTicket());
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, DeliveryOutcome::OutcomeUnknown);
    QCOMPARE(h.clipboardWrites, 0);
    QVERIFY(!h.result.autoCopyAllowed);
}

void RouterTextDeliveryTest::sensitiveBlocksEverything()
{
    Harness h;
    h.deliver(makeTicket(true));
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, DeliveryOutcome::SensitiveBlocked);
    QCOMPARE(h.protocol.callCount, 0);
    QCOMPARE(h.clipboardWrites, 0);
}

void RouterTextDeliveryTest::manualCopyBypassesProtocol()
{
    Harness h;
    h.copy(QStringLiteral("manual"));
    QTRY_COMPARE_WITH_TIMEOUT(h.callbacks, 1, 1000);
    QCOMPARE(h.result.outcome, DeliveryOutcome::CopiedFallback);
    QCOMPARE(h.protocol.callCount, 0);
    QCOMPARE(h.clipboardWrites, 1);
    QCOMPARE(h.clipboardText, QStringLiteral("manual"));
}

QTEST_GUILESS_MAIN(RouterTextDeliveryTest)
#include "router_text_delivery_test.moc"
