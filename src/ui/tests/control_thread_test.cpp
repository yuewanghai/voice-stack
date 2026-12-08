#include "broker/broker_protocol.h"
#include "broker/target_broker_server.h"
#include "mock_backend.h"
#include "mock_text_delivery.h"
#include "voice_session_controller.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QLocalSocket>
#include <QSignalSpy>
#include <QThread>
#include <QTimer>
#include <QtTest>

#include <atomic>
#include <chrono>
#include <unistd.h>

using namespace voice::ui;

namespace {
qint64 monoNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

class ProbeBackend : public MockBackend {
public:
    std::atomic<qint64> beginNs{-1};

    int beginSession() override
    {
        beginNs.store(monoNs());
        return MockBackend::beginSession();
    }
};

class ControlThreadTest : public QObject {
    Q_OBJECT

private slots:
    void proxyQueuesCoreBeforeGuiBlock();
    void guiBlockBeforeProxyDelaysBegin();
    void brokerPressBypassesGuiBlock();
};

void ControlThreadTest::proxyQueuesCoreBeforeGuiBlock()
{
    ProbeBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    controller.setMockTarget(QStringLiteral("mock-editor"), false, 60000);
    QVERIFY(controller.startControlThread());
    QVERIFY(controller.initialize());

    QElapsedTimer t;
    t.start();
    qint64 proxyAt = -1;
    QTimer::singleShot(0, &controller, [&]() {
        proxyAt = monoNs();
        controller.onHotkeyPressedAt(0);
        QThread::msleep(50);
    });
    QTest::qWait(90);

    QVERIFY(proxyAt > 0);
    QVERIFY(backend.beginNs.load() > 0);
    const qint64 beginDelay = backend.beginNs.load() - proxyAt;
    QVERIFY2(beginDelay < 20'000'000LL,
             qPrintable(QStringLiteral("begin delayed %1 ms").arg(beginDelay / 1e6)));
}

void ControlThreadTest::guiBlockBeforeProxyDelaysBegin()
{
    ProbeBackend backend;
    MockTextDelivery delivery;
    VoiceSessionController controller(&backend, &delivery);
    controller.setMockTarget(QStringLiteral("mock-editor"), false, 60000);
    QVERIFY(controller.startControlThread());
    QVERIFY(controller.initialize());

    qint64 eventAt = -1;
    qint64 proxyAt = -1;
    QTimer::singleShot(0, &controller, [&]() {
        eventAt = monoNs();
        QThread::msleep(50);
        proxyAt = monoNs();
        controller.onHotkeyPressedAt(0);
    });
    QTest::qWait(120);

    QVERIFY(eventAt > 0);
    QVERIFY(proxyAt > 0);
    QVERIFY(backend.beginNs.load() > 0);
    const qint64 totalDelay = backend.beginNs.load() - eventAt;
    // 事件先到 GUI，GUI 阻塞会先卡住代理入口；这正是当前 broker 仍在 GUI
    // 线程时的真实边界，不能把控制线程当成“任何阻塞都绕过”。
    QVERIFY2(totalDelay >= 40'000'000LL,
             qPrintable(QStringLiteral("expected GUI block to delay begin, got %1 ms")
                            .arg(totalDelay / 1e6)));
}


void ControlThreadTest::brokerPressBypassesGuiBlock()
{
    const QString socketPath = QStringLiteral("/tmp/voice-control-thread-broker-%1.sock")
                                   .arg(static_cast<qint64>(getpid()));
    qputenv("VOICE_STACK_UI_SOCKET", socketPath.toLocal8Bit());

    ProbeBackend backend;
    MockTextDelivery delivery;
    broker::TargetBrokerServer server;
    QVERIFY(server.start());

    VoiceSessionController controller(&backend, &delivery);
    controller.attachBrokerServer(&server);
    QVERIFY(controller.startControlThread());
    QVERIFY(controller.initialize());

    QLocalSocket client;
    client.connectToServer(server.socketPath());
    QTRY_COMPARE(client.state(), QLocalSocket::ConnectedState);

    QSignalSpy connected(&server, &broker::TargetBrokerServer::brokerConnected);
    QJsonObject hello;
    hello.insert(QStringLiteral("type"), QStringLiteral("hello"));
    hello.insert(QStringLiteral("protocol"), broker::kProtocolVersion);
    hello.insert(QStringLiteral("pid"), static_cast<double>(getpid()));
    const QByteArray helloLine = broker::encodeLine(hello);
    QCOMPARE(client.write(helloLine), static_cast<qint64>(helloLine.size()));
    client.flush();
    QTRY_COMPARE(connected.count(), 1);

    TargetTicket ticket;
    ticket.ticketId = QStringLiteral("control-thread-ticket");
    ticket.appId = QStringLiteral("test-editor");
    ticket.focusEpoch = 7;
    ticket.createdAt = QDateTime::currentDateTimeUtc();
    ticket.expiresAt = ticket.createdAt.addSecs(60);

    qint64 writeAt = -1;
    bool wrote = false;
    QTimer::singleShot(0, &controller, [&]() {
        writeAt = monoNs();
        QJsonObject press;
        press.insert(QStringLiteral("type"), QStringLiteral("press"));
        press.insert(QStringLiteral("ticket"), broker::ticketToJson(ticket));
        const QByteArray line = broker::encodeLine(press);
        wrote = client.write(line) == line.size();
        client.flush();
        // 模拟 GUI 长帧：broker 若仍在 GUI 线程，press 会等这 60 ms 才被处理。
        QThread::msleep(60);
    });
    QTest::qWait(180);

    QVERIFY(wrote);
    QVERIFY(writeAt > 0);
    QVERIFY(backend.beginNs.load() > 0);
    const qint64 delay = backend.beginNs.load() - writeAt;
    QVERIFY2(delay < 25'000'000LL,
             qPrintable(QStringLiteral("broker press delayed %1 ms with GUI blocked")
                            .arg(delay / 1e6)));

    client.disconnectFromServer();
    controller.shutdown();
    qunsetenv("VOICE_STACK_UI_SOCKET");
}

QTEST_MAIN(ControlThreadTest)
#include "control_thread_test.moc"
