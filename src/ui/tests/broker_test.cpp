#include "broker/broker_protocol.h"
#include "broker/broker_text_delivery.h"
#include "broker/target_broker_server.h"
#include "mock_backend.h"
#include "voice_session_controller.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QLocalSocket>
#include <QSignalSpy>
#include <QtTest>

#include <unistd.h>

using namespace voice::ui;
using namespace voice::ui::broker;

class BrokerTest : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void pressReleaseCommitFlow();
    void focusOutCancelsSession();
    void escapeCancelFlow();
    void staleCancelDoesNotKillNewSession();
    void disconnectCancelsSession();
    void sensitiveTicketDoesNotCommit();
    void commitTimeoutReportsOutcomeUnknown();
    void ticketJsonRoundTripKeepsPidAndWindow();
    void openSettingsMessageEmitsSignal();

private:
    bool send(const QJsonObject &message);
    bool readMessage(QJsonObject *message, int timeoutMs = 2500);
    void connectClient();
    TargetTicket makeTicket(bool sensitive = false);

    MockBackend *m_backend = nullptr;
    TargetBrokerServer *m_server = nullptr;
    BrokerTextDelivery *m_delivery = nullptr;
    VoiceSessionController *m_controller = nullptr;
    QLocalSocket *m_client = nullptr;
    QByteArray m_rx;
    int m_counter = 0;
};

void BrokerTest::init()
{
    ++m_counter;
    const QString path = QStringLiteral("/tmp/voice-broker-test-%1-%2.sock")
                             .arg(static_cast<qint64>(getpid()))
                             .arg(m_counter);
    qputenv("VOICE_STACK_UI_SOCKET", path.toLocal8Bit());

    m_backend = new MockBackend;
    m_server = new TargetBrokerServer;
    m_delivery = new BrokerTextDelivery(m_server);
    m_controller = new VoiceSessionController(m_backend, m_delivery);

    QVERIFY(m_server->start());
    QVERIFY(m_controller->initialize());
    connect(m_server, &TargetBrokerServer::pressReceived, m_controller,
            [this](const TargetTicket &ticket, quint64 eventMonoMs) {
                m_controller->setTargetTicket(ticket);
                m_controller->onHotkeyPressedAt(eventMonoMs);
            });
    connect(m_server, &TargetBrokerServer::releaseReceived, m_controller,
            &VoiceSessionController::onHotkeyReleasedAt);
    connect(m_server, &TargetBrokerServer::focusOutReceived, m_controller,
            [this](const QString &ticketId) { m_controller->onFocusOut(ticketId); });
    connect(m_server, &TargetBrokerServer::cancelReceived, m_controller,
            [this](const QString &ticketId) { m_controller->onCancelForTicket(ticketId); });
    connect(m_server, &TargetBrokerServer::brokerDisconnected, m_controller,
            &VoiceSessionController::onBrokerDisconnected);
    m_rx.clear();
}

void BrokerTest::cleanup()
{
    if (m_client) {
        m_client->disconnectFromServer();
        m_client->deleteLater();
        m_client = nullptr;
    }
    delete m_controller;
    delete m_delivery;
    delete m_server;
    delete m_backend;
    m_controller = nullptr;
    m_delivery = nullptr;
    m_server = nullptr;
    m_backend = nullptr;
    qunsetenv("VOICE_STACK_UI_SOCKET");
}

bool BrokerTest::send(const QJsonObject &message)
{
    if (!m_client || m_client->state() != QLocalSocket::ConnectedState) {
        return false;
    }
    const QByteArray line = encodeLine(message);
    return m_client->write(line) == line.size();
}

bool BrokerTest::readMessage(QJsonObject *message, int timeoutMs)
{
    if (!m_client || !message) {
        return false;
    }
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        m_rx += m_client->readAll();
        const int newline = m_rx.indexOf('\n');
        if (newline >= 0) {
            const QByteArray line = m_rx.left(newline);
            m_rx.remove(0, newline + 1);
            return decodeLine(line, message);
        }
        m_client->waitForReadyRead(50);
    }
    return false;
}

void BrokerTest::connectClient()
{
    m_client = new QLocalSocket;
    m_client->connectToServer(m_server->socketPath());
    QTRY_COMPARE(m_client->state(), QLocalSocket::ConnectedState);

    QSignalSpy connected(m_server, &TargetBrokerServer::brokerConnected);
    QJsonObject hello;
    hello.insert(QStringLiteral("type"), QStringLiteral("hello"));
    hello.insert(QStringLiteral("protocol"), kProtocolVersion);
    hello.insert(QStringLiteral("pid"), static_cast<double>(getpid()));
    QVERIFY(send(hello));
    QTRY_COMPARE(connected.count(), 1);

    QJsonObject ack;
    QVERIFY(readMessage(&ack, 1000));
    QCOMPARE(ack.value(QStringLiteral("type")).toString(), QStringLiteral("hello_ack"));
}

TargetTicket BrokerTest::makeTicket(bool sensitive)
{
    TargetTicket ticket;
    ticket.ticketId = QStringLiteral("ticket-1");
    ticket.appId = QStringLiteral("test-editor");
    ticket.focusEpoch = 7;
    ticket.sensitive = sensitive;
    ticket.createdAt = QDateTime::currentDateTimeUtc();
    ticket.expiresAt = ticket.createdAt.addSecs(60);
    return ticket;
}

void BrokerTest::pressReleaseCommitFlow()
{
    connectClient();
    QSignalSpy press(m_server, &TargetBrokerServer::pressReceived);
    QJsonObject message;
    message.insert(QStringLiteral("type"), QStringLiteral("press"));
    message.insert(QStringLiteral("ticket"), ticketToJson(makeTicket()));
    QVERIFY(send(message));
    QTRY_COMPARE(press.count(), 1);
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    QJsonObject release;
    release.insert(QStringLiteral("type"), QStringLiteral("release"));
    QVERIFY(send(release));

    QJsonObject commit;
    QVERIFY(readMessage(&commit, 3000));
    QCOMPARE(commit.value(QStringLiteral("type")).toString(), QStringLiteral("commit"));
    const QString requestId = commit.value(QStringLiteral("request_id")).toString();
    QVERIFY(!requestId.isEmpty());
    QCOMPARE(commit.value(QStringLiteral("text")).toString(),
             QStringLiteral("你好，这是语音输入的测试文本。"));

    QJsonObject result;
    result.insert(QStringLiteral("type"), QStringLiteral("commit_result"));
    result.insert(QStringLiteral("request_id"), requestId);
    result.insert(QStringLiteral("outcome"), QStringLiteral("Inserted"));
    result.insert(QStringLiteral("detail"), QStringLiteral("test commit"));
    QVERIFY(send(result));

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_controller->lastDelivery().outcome, DeliveryOutcome::Inserted);
}

void BrokerTest::focusOutCancelsSession()
{
    connectClient();
    QJsonObject press;
    press.insert(QStringLiteral("type"), QStringLiteral("press"));
    press.insert(QStringLiteral("ticket"), ticketToJson(makeTicket()));
    QVERIFY(send(press));
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    QJsonObject focusOut;
    focusOut.insert(QStringLiteral("type"), QStringLiteral("focus_out"));
    focusOut.insert(QStringLiteral("ticket_id"), QStringLiteral("ticket-1"));
    QVERIFY(send(focusOut));

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("TargetUnavailable"));
}

void BrokerTest::escapeCancelFlow()
{
    connectClient();
    QJsonObject press;
    press.insert(QStringLiteral("type"), QStringLiteral("press"));
    press.insert(QStringLiteral("ticket"), ticketToJson(makeTicket()));
    QVERIFY(send(press));
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    QSignalSpy cancel(m_server, &TargetBrokerServer::cancelReceived);
    QJsonObject message;
    message.insert(QStringLiteral("type"), QStringLiteral("cancel"));
    message.insert(QStringLiteral("ticket_id"), QStringLiteral("ticket-1"));
    QVERIFY(send(message));
    QTRY_COMPARE(cancel.count(), 1);

    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QCOMPARE(m_controller->deliveryOutcome(), QStringLiteral("None"));
    QCOMPARE(m_controller->deliveryDetail(), QStringLiteral("已取消"));
}

void BrokerTest::staleCancelDoesNotKillNewSession()
{
    connectClient();
    QJsonObject press;
    press.insert(QStringLiteral("type"), QStringLiteral("press"));
    press.insert(QStringLiteral("ticket"), ticketToJson(makeTicket()));
    QVERIFY(send(press));
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    // 旧会话的取消不能误杀当前会话。
    QJsonObject stale;
    stale.insert(QStringLiteral("type"), QStringLiteral("cancel"));
    stale.insert(QStringLiteral("ticket_id"), QStringLiteral("ticket-old"));
    QVERIFY(send(stale));
    QTest::qWait(250);
    QCOMPARE(m_controller->state(), QStringLiteral("Recording"));

    QJsonObject current;
    current.insert(QStringLiteral("type"), QStringLiteral("cancel"));
    current.insert(QStringLiteral("ticket_id"), QStringLiteral("ticket-1"));
    QVERIFY(send(current));
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
}

void BrokerTest::disconnectCancelsSession()
{
    connectClient();
    QJsonObject press;
    press.insert(QStringLiteral("type"), QStringLiteral("press"));
    press.insert(QStringLiteral("ticket"), ticketToJson(makeTicket()));
    QVERIFY(send(press));
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    m_client->disconnectFromServer();
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
}

void BrokerTest::openSettingsMessageEmitsSignal()
{
    connectClient();
    QSignalSpy settings(m_server, &TargetBrokerServer::openSettingsReceived);
    QJsonObject message;
    message.insert(QStringLiteral("type"), QStringLiteral("open_settings"));
    QVERIFY(send(message));
    QTRY_COMPARE(settings.count(), 1);
}

void BrokerTest::ticketJsonRoundTripKeepsPidAndWindow()
{
    TargetTicket ticket = makeTicket();
    ticket.pid = 4242;
    ticket.windowId = QStringLiteral("0x7f001");
    const QJsonObject json = ticketToJson(ticket);

    TargetTicket parsed;
    QString error;
    QVERIFY(ticketFromJson(json, &parsed, &error));
    QCOMPARE(parsed.pid, qint64(4242));
    QCOMPARE(parsed.windowId, QStringLiteral("0x7f001"));
    QCOMPARE(parsed.ticketId, ticket.ticketId);
    QCOMPARE(parsed.appId, ticket.appId);

    QJsonObject old = json;
    old.remove(QStringLiteral("pid"));
    old.remove(QStringLiteral("window_id"));
    QVERIFY(ticketFromJson(old, &parsed, &error));
    QCOMPARE(parsed.pid, qint64(0));
    QVERIFY(parsed.windowId.isEmpty());
}

void BrokerTest::commitTimeoutReportsOutcomeUnknown()
{
    connectClient();
    QJsonObject press;
    press.insert(QStringLiteral("type"), QStringLiteral("press"));
    press.insert(QStringLiteral("ticket"), ticketToJson(makeTicket()));
    QVERIFY(send(press));
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Recording"));

    QJsonObject release;
    release.insert(QStringLiteral("type"), QStringLiteral("release"));
    QVERIFY(send(release));

    QJsonObject commit;
    QVERIFY(readMessage(&commit, 3000));
    QCOMPARE(commit.value(QStringLiteral("type")).toString(), QStringLiteral("commit"));

    // 不回复 commit_result；BrokerTextDelivery 应在 800 ms 后显式失败。
    QTRY_COMPARE_WITH_TIMEOUT(m_controller->state(), QStringLiteral("Error"), 2000);
    QCOMPARE(m_controller->lastDelivery().outcome, DeliveryOutcome::OutcomeUnknown);
}

void BrokerTest::sensitiveTicketDoesNotCommit()
{
    connectClient();
    QJsonObject press;
    press.insert(QStringLiteral("type"), QStringLiteral("press"));
    press.insert(QStringLiteral("ticket"), ticketToJson(makeTicket(true)));
    QVERIFY(send(press));
    // 敏感目标在 press 入口就被阻断，不应进入采集或 ASR。
    QTRY_COMPARE(m_controller->state(), QStringLiteral("Idle"));
    QVERIFY(!m_controller->lastDelivery().text.contains(QStringLiteral("sensitive")));

    QJsonObject release;
    release.insert(QStringLiteral("type"), QStringLiteral("release"));
    QVERIFY(send(release));

    // 不启动会话，也不应向 addon 发 commit。
    QJsonObject unexpected;
    QVERIFY(!readMessage(&unexpected, 500));
    QCOMPARE(m_controller->state(), QStringLiteral("Idle"));
}

QTEST_GUILESS_MAIN(BrokerTest)
#include "broker_test.moc"
