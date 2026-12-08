#include "mock_backend.h"
#include "broker/broker_text_delivery.h"
#include "broker/target_broker_server.h"
#include "clipboard_sink.h"
#include "delivery/protocol_sink.h"
#include "delivery/router_text_delivery.h"
#include "mock_text_delivery.h"
#include "secret_store.h"
#include "voice_session_controller.h"
#include "tray_icon.h"

#ifdef VOICE_UI_HAS_REAL_BACKEND
#include "asr_capture_backend.h"
#endif
#ifdef VOICE_UI_HAVE_ATSPI
#include "atspi_sink.h"
#endif
#ifdef VOICE_UI_HAVE_COMPOSITOR
#include "compositor_sink.h"
#endif

#include <QApplication>
#include <QCommandLineOption>
#include <QDebug>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QCommandLineParser>
#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QLockFile>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickView>
#include <QRegion>
#include <QScreen>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#include <QtMath>
#include <unistd.h>

#include <memory>

using namespace voice::ui;

namespace {
QString settingsTheme()
{
    const QString root = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    QFile file((root.isEmpty() ? QDir::homePath() + QStringLiteral("/.config") : root)
               + QStringLiteral("/voice-stack/settings.json"));
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    return doc.isObject()
               ? doc.object().value(QStringLiteral("theme")).toString()
               : QString();
}
} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("voice-stack-ui"));
    app.setApplicationDisplayName(QStringLiteral("Voice Stack UI"));

    // 单实例锁：第二个进程直接退出，避免它 removeServer() 把已有 UI 的
    // broker socket 抢走。激活已有窗口留到托盘/服务化时再做。
    QString runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtimeDir.isEmpty()) {
        runtimeDir = QDir::tempPath();
    }
    QLockFile instanceLock(runtimeDir
                           + QStringLiteral("/voice-stack-ui-%1.lock")
                                 .arg(static_cast<qint64>(getuid())));
    if (!instanceLock.tryLock(0)) {
        qInfo("voice-ui: already running; second instance exits");
        return 0;
    }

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
    QCommandLineOption noPrearmOption(QStringLiteral("no-prearm"),
                                      QStringLiteral("对比用：关闭 Finalizing 期间预开采集"));
    QCommandLineOption capsuleThemeOption(
        QStringLiteral("capsule-theme"),
        QStringLiteral("胶囊主题：classic（默认）/ ribbon / aurora"),
        QStringLiteral("name"), QStringLiteral("classic"));
    parser.addOption(demoOption);
    parser.addOption(realOption);
    parser.addOption(snapshotOption);
    parser.addOption(brokerOption);
    parser.addOption(noPrearmOption);
    parser.addOption(capsuleThemeOption);
    parser.process(app);

    std::unique_ptr<VoiceBackend> backend;
    if (parser.isSet(realOption)) {
#ifdef VOICE_UI_HAS_REAL_BACKEND
        // 服务由 systemd 启动时可能只有 env 文件；直接运行时补一次密钥环读取。
        if (qgetenv("DASHSCOPE_API_KEY").isEmpty()) {
            QString keyringError;
            const QString key = SecretStore::lookupApiKey(&keyringError);
            if (!key.isEmpty()) {
                qputenv("DASHSCOPE_API_KEY", key.toUtf8());
            }
        }
        if (qgetenv("DASHSCOPE_API_KEY").isEmpty()) {
            qCritical("voice-ui: 未配置 API Key，请运行 voice-stack-config 或打开设置");
            return 78;
        }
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
    std::unique_ptr<broker::BrokerTextDelivery> brokerDelivery;
    std::unique_ptr<TextDelivery> delivery;
    if (useBroker) {
        brokerServer = std::make_unique<broker::TargetBrokerServer>();
        QString error;
        if (!brokerServer->start(&error)) {
            qCritical("voice-ui: cannot start target broker: %s", qPrintable(error));
            return 4;
        }
        brokerDelivery = std::make_unique<broker::BrokerTextDelivery>(brokerServer.get());

        auto routerDelivery = std::make_unique<RouterTextDelivery>();
        routerDelivery->addSink(std::make_shared<ProtocolSink>(brokerDelivery.get()));
#ifdef VOICE_UI_HAVE_ATSPI
        if (qgetenv("VOICE_DELIVERY_ENABLE_ATSPI") == "1") {
            routerDelivery->addSink(std::make_shared<voice::delivery::atspi::AtspiSink>());
        }
#endif
#ifdef VOICE_UI_HAVE_COMPOSITOR
        if (qgetenv("VOICE_DELIVERY_ENABLE_COMPOSITOR") == "1") {
            routerDelivery->addSink(
                std::make_shared<voice::delivery::compositor::CompositorSink>());
        }
#endif
        routerDelivery->addSink(std::make_shared<voice::delivery::qt::ClipboardSink>());
        delivery = std::move(routerDelivery);
    } else {
        delivery = std::make_unique<MockTextDelivery>();
    }

    VoiceSessionController controller(backend.get(), delivery.get());
    if (brokerServer) {
        controller.attachBrokerServer(brokerServer.get());
    }
    if (!controller.startControlThread()) {
        qCritical("voice-ui: cannot start control thread");
        return 5;
    }
    if (parser.isSet(noPrearmOption)) {
        controller.setPrearmEnabled(false);
    }
    if (!controller.initialize()) {
        return 1;
    }
    if (!useBroker) {
        controller.setMockTarget(QStringLiteral("mock-editor"), false, 60000);
    }

    QQuickView view;
    view.setColor(Qt::transparent);
    view.setFlags(Qt::Tool
                  | Qt::FramelessWindowHint
                  | Qt::WindowStaysOnTopHint
                  | Qt::WindowDoesNotAcceptFocus);
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty(QStringLiteral("voiceController"), &controller);
    QString capsuleTheme;
    if (parser.isSet(capsuleThemeOption)) {
        capsuleTheme = parser.value(capsuleThemeOption);
    } else {
        capsuleTheme = qEnvironmentVariable("VOICE_UI_CAPSULE_THEME");
        if (capsuleTheme.isEmpty())
            capsuleTheme = settingsTheme();
        if (capsuleTheme.isEmpty())
            capsuleTheme = QStringLiteral("classic");
    }
    if (capsuleTheme != QStringLiteral("classic")
        && capsuleTheme != QStringLiteral("ribbon")
        && capsuleTheme != QStringLiteral("aurora")) {
        qWarning("voice-ui: unknown capsule theme '%s'; fallback to classic",
                 qPrintable(capsuleTheme));
        capsuleTheme = QStringLiteral("classic");
    }
    view.rootContext()->setContextProperty(QStringLiteral("capsuleTheme"), capsuleTheme);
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

    // 透明窗口默认仍然接收整块 760×150 的鼠标事件；按 QML 里实际可见的
    // 胶囊和 toast 设置输入/绘制 mask，其余区域让点击穿透到下面的应用。
    QQuickItem *rootItem = view.rootObject();
    QQuickItem *capsuleItem = rootItem
        ? rootItem->findChild<QQuickItem *>(QStringLiteral("capsule"))
        : nullptr;
    QQuickItem *toastItem = rootItem
        ? rootItem->findChild<QQuickItem *>(QStringLiteral("toast"))
        : nullptr;
    auto updateInputMask = [&view, rootItem, capsuleItem, toastItem]() {
        if (!rootItem) {
            return;
        }
        QRegion region;
        auto addItem = [&region, rootItem](QQuickItem *item) {
            if (!item || !item->isVisible()) {
                return;
            }
            const QPointF origin = item->mapToItem(rootItem, QPointF(0, 0));
            region += QRect(qCeil(origin.x()), qCeil(origin.y()),
                            qCeil(item->width()), qCeil(item->height()));
        };
        addItem(capsuleItem);
        addItem(toastItem);
        // 空 mask 在部分平台会变成不可见；留 1×1 像素保证窗口存在但不拦截点击。
        if (region.isEmpty()) {
            region = QRegion(0, 0, 1, 1);
        }
        view.setMask(region);
    };
    QObject::connect(&controller, &VoiceSessionController::stateChanged,
                     &view, updateInputMask);
    for (QQuickItem *item : {capsuleItem, toastItem}) {
        if (!item) {
            continue;
        }
        QObject::connect(item, &QQuickItem::widthChanged, &view, updateInputMask);
        QObject::connect(item, &QQuickItem::heightChanged, &view, updateInputMask);
        QObject::connect(item, &QQuickItem::visibleChanged, &view, updateInputMask);
    }
    QTimer::singleShot(0, &view, updateInputMask);

    if (parser.isSet(demoOption)) {
        QTimer::singleShot(600, &controller, &VoiceSessionController::onHotkeyPressed);
        QTimer::singleShot(4200, &controller, &VoiceSessionController::onHotkeyReleased);
    }

    if (!parser.isSet(snapshotOption)) {
        new TrayIcon(&controller, &app);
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
