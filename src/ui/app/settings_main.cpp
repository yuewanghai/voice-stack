#include "settings_controller.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QGuiApplication>
#include <QImage>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QQmlContext>
#include <QQmlError>
#include <QQuickView>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QDir>

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>

namespace {
void printErrors(const QList<QQmlError> &errors)
{
    for (const QQmlError &error : errors)
        std::fprintf(stderr, "qml: %s\n", qPrintable(error.toString()));
}
} // namespace

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("voice-stack-settings"));
    app.setApplicationDisplayName(QStringLiteral("声流"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Voice Stack 图形化设置"));
    parser.addHelpOption();
    const QCommandLineOption snapshotOption(
        QStringLiteral("snapshot"),
        QStringLiteral("渲染设置窗口到 PNG 后退出"),
        QStringLiteral("path"));
    parser.addOption(snapshotOption);
    const QCommandLineOption snapshotHeightOption(
        QStringLiteral("snapshot-height"),
        QStringLiteral("快照高度，用于一次渲染完整长页面"),
        QStringLiteral("px"));
    parser.addOption(snapshotHeightOption);
    const QCommandLineOption settingsPageOption(
        QStringLiteral("settings-page"),
        QStringLiteral("快照时显示的设置页索引，从 0 开始"),
        QStringLiteral("index"),
        QStringLiteral("0"));
    parser.addOption(settingsPageOption);
    parser.process(app);

    const bool snapshotMode = parser.isSet(snapshotOption);
    int snapshotHeight = 1120;
    if (parser.isSet(snapshotHeightOption)) {
        bool ok = false;
        const int parsed = parser.value(snapshotHeightOption).toInt(&ok);
        if (ok && parsed >= 600 && parsed <= 4000)
            snapshotHeight = parsed;
    }
    // 未显式指定页签时交给 QML 恢复上次页签；快照默认第一页。
    int initialSettingsPage = snapshotMode ? 0 : -1;
    if (parser.isSet(settingsPageOption)) {
        bool ok = false;
        const int parsed = parser.value(settingsPageOption).toInt(&ok);
        if (ok && parsed >= 0 && parsed <= 8)
            initialSettingsPage = parsed;
    }
    QString runtimeDir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtimeDir.isEmpty())
        runtimeDir = QDir::tempPath();
    const QString lockPath = runtimeDir
                             + QStringLiteral("/voice-stack-settings-%1.lock")
                                   .arg(static_cast<qint64>(getuid()));
    const QString socketPath = runtimeDir
                               + QStringLiteral("/voice-stack-settings-%1.sock")
                                     .arg(static_cast<qint64>(getuid()));

    QLockFile settingsLock(lockPath);
    settingsLock.setStaleLockTime(30000);
    QLocalServer activationServer;

    if (!snapshotMode) {
        if (!settingsLock.tryLock(0)) {
            // 已有设置窗口：连接它的激活 socket，把窗口带到前台后退出。
            QLocalSocket socket;
            for (int attempt = 0; attempt < 10; ++attempt) {
                socket.connectToServer(socketPath);
                if (socket.waitForConnected(150))
                    break;
                socket.abort();
                QThread::msleep(100);
            }
            if (socket.state() == QLocalSocket::ConnectedState) {
                socket.write("activate\n");
                socket.waitForBytesWritten(500);
                socket.disconnectFromServer();
                return 0;
            }
            std::fprintf(stderr, "settings: another instance holds the lock but cannot be activated\n");
            return 1;
        }
        QLocalServer::removeServer(socketPath);
        if (activationServer.listen(socketPath)) {
            chmod(socketPath.toLocal8Bit().constData(), 0600);
        } else {
            std::fprintf(stderr, "settings: cannot listen activation socket: %s\n",
                         qPrintable(activationServer.errorString()));
        }
    }

    SettingsController controller;
    if (initialSettingsPage < 0)
        initialSettingsPage = controller.lastSettingsPage();

    QQuickView view;
    view.setColor(Qt::white);
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.setMinimumSize(QSize(720, 720));
    QObject::connect(&controller, &SettingsController::windowTitleChanged, &view,
                     [&view, &controller]() { view.setTitle(controller.windowTitle()); });
    view.rootContext()->setContextProperty(QStringLiteral("settingsController"), &controller);
    view.rootContext()->setContextProperty(QStringLiteral("initialSettingsPage"), initialSettingsPage);
    view.setSource(QUrl(QStringLiteral("qrc:/qml/Settings.qml")));
    if (view.status() == QQuickView::Error) {
        printErrors(view.errors());
        return 2;
    }

    view.resize(840, snapshotMode ? snapshotHeight : 720);
    if (!snapshotMode && activationServer.isListening()) {
        QObject::connect(&activationServer, &QLocalServer::newConnection, &app,
                         [&activationServer, &view]() {
                             while (activationServer.hasPendingConnections()) {
                                 QLocalSocket *socket = activationServer.nextPendingConnection();
                                 socket->disconnectFromServer();
                                 socket->deleteLater();
                             }
                             view.showNormal();
                             view.raise();
                             view.requestActivate();
                         });
        QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&]() {
            activationServer.close();
            QLocalServer::removeServer(socketPath);
        });
    }
    // QQuickView 关闭后 QGuiApplication 在部分桌面环境下不会自动退出，
    // 会留下一个没有窗口、也不再响应用户的常驻进程。显式在关闭时退出。
    QObject::connect(&view, &QQuickWindow::closing, &app,
                     [&app](QQuickCloseEvent *) { app.quit(); });
    view.show();

    if (snapshotMode) {
        const QString path = parser.value(snapshotOption);
        QTimer::singleShot(700, &app, [&view, &app, path]() {
            const QImage image = view.grabWindow();
            if (image.isNull() || !image.save(path)) {
                std::fprintf(stderr, "snapshot failed: %s\n", qPrintable(path));
                app.exit(3);
                return;
            }
            std::printf("snapshot: %s %dx%d\n", qPrintable(path),
                        image.width(), image.height());
            app.quit();
        });
    }

    return app.exec();
}
