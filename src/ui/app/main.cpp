#include "mock_backend.h"
#include "broker/broker_text_delivery.h"
#include "broker/target_broker_server.h"
#include "mock_text_delivery.h"
#include "voice_session_controller.h"

#ifdef VOICE_UI_HAS_REAL_BACKEND
#include "asr_capture_backend.h"
#endif

#include <QCommandLineOption>
#include <QDebug>
#include <QCommandLineParser>
#include <QGuiApplication>
#include <QImage>
#include <QQmlContext>
#include <QQuickView>
#include <QScreen>
#include <QTimer>
#include <QUrl>

#include <memory>

using namespace voice::ui;

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("voice-stack-ui"));
    app.setApplicationDisplayName(QStringLiteral("Voice Stack UI"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("voice-stack 5.0 UI 骨架"));
    parser.addHelpOption();
    QCommandLineOption demoOption(QStringLiteral("demo"),
                                  QStringLiteral("启动后自动跑一次录音/收尾演示"));
    QCommandLineOption realOption(QStringLiteral("real"),
                                  QStringLiteral("使用真实 ASR/capture C ABI（需要 libqwen_* 与凭据）"));
    QCommandLineOption snapshotOption(QStringLiteral("snapshot"),
                                      QStringLiteral("渲染一帧到 PNG 后退出"),
                                      QStringLiteral("path"));
    QCommandLineOption brokerOption(QStringLiteral("broker"),
                                    QStringLiteral("启动 Fcitx5 target broker 服务端；等待 addon 连接"));
    parser.addOption(demoOption);
    parser.addOption(realOption);
    parser.addOption(snapshotOption);
    parser.addOption(brokerOption);
    parser.process(app);

    std::unique_ptr<VoiceBackend> backend;
    if (parser.isSet(realOption)) {
#ifdef VOICE_UI_HAS_REAL_BACKEND
        backend = std::make_unique<AsrCaptureBackend>();
#else
        qCritical("voice-ui 编译时未启用 real backend");
        return 3;
#endif
    } else {
        backend = std::make_unique<MockBackend>();
    }

    const bool useBroker = parser.isSet(brokerOption)
                           || qgetenv("VOICE_STACK_BROKER") == "1";
    std::unique_ptr<broker::TargetBrokerServer> brokerServer;
    std::unique_ptr<TextDelivery> delivery;
    if (useBroker) {
        brokerServer = std::make_unique<broker::TargetBrokerServer>();
        QString error;
        if (!brokerServer->start(&error)) {
            qCritical("voice-ui: cannot start target broker: %s", qPrintable(error));
            return 4;
        }
        delivery = std::make_unique<broker::BrokerTextDelivery>(brokerServer.get());
    } else {
        delivery = std::make_unique<MockTextDelivery>();
    }

    VoiceSessionController controller(backend.get(), delivery.get());
    if (!controller.initialize()) {
        return 1;
    }
    if (!useBroker) {
        controller.setMockTarget(QStringLiteral("mock-editor"), false, 60000);
    } else {
        QObject::connect(brokerServer.get(), &broker::TargetBrokerServer::pressReceived,
                         &controller, [&controller](const TargetTicket &ticket) {
                             controller.setTargetTicket(ticket);
                             controller.onHotkeyPressed();
                         });
        QObject::connect(brokerServer.get(), &broker::TargetBrokerServer::releaseReceived,
                         &controller, &VoiceSessionController::onHotkeyReleased);
        QObject::connect(brokerServer.get(), &broker::TargetBrokerServer::focusOutReceived,
                         &controller, &VoiceSessionController::onFocusOut);
        QObject::connect(brokerServer.get(), &broker::TargetBrokerServer::brokerDisconnected,
                         &controller, &VoiceSessionController::onFocusOut);
    }

    QQuickView view;
    view.setColor(Qt::transparent);
    view.setFlags(Qt::Tool
                  | Qt::FramelessWindowHint
                  | Qt::WindowStaysOnTopHint
                  | Qt::WindowDoesNotAcceptFocus);
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty(QStringLiteral("voiceController"), &controller);
    view.setSource(QUrl(QStringLiteral("qrc:/qml/Main.qml")));

    if (view.status() == QQuickView::Error) {
        return 2;
    }

    view.resize(760, 150);
    if (QScreen *screen = app.primaryScreen()) {
        const QRect available = screen->availableGeometry();
        view.setPosition(available.center().x() - view.width() / 2,
                         available.bottom() - view.height() + 1);
    }
    view.show();

    if (parser.isSet(demoOption)) {
        QTimer::singleShot(600, &controller, &VoiceSessionController::onHotkeyPressed);
        QTimer::singleShot(4200, &controller, &VoiceSessionController::onHotkeyReleased);
    }

    if (parser.isSet(snapshotOption)) {
        const QString path = parser.value(snapshotOption);
        QTimer::singleShot(1500, &view, [&view, &app, path]() {
            const QImage image = view.grabWindow();
            if (image.isNull()) {
                qWarning("voice-ui: snapshot is null");
            } else if (!image.save(path)) {
                qWarning("voice-ui: cannot save snapshot %s", qPrintable(path));
            } else {
                qInfo("voice-ui: snapshot saved %s (%dx%d)", qPrintable(path),
                      image.width(), image.height());
            }
            app.quit();
        });
    }

    return app.exec();
}
