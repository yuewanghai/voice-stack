#include "settings_controller.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QGuiApplication>
#include <QImage>
#include <QQmlContext>
#include <QQmlError>
#include <QQuickView>
#include <QTimer>
#include <QUrl>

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
    app.setApplicationDisplayName(QStringLiteral("Voice Stack 设置"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Voice Stack 图形化设置"));
    parser.addHelpOption();
    const QCommandLineOption snapshotOption(
        QStringLiteral("snapshot"),
        QStringLiteral("渲染设置窗口到 PNG 后退出"),
        QStringLiteral("path"));
    parser.addOption(snapshotOption);
    parser.process(app);

    SettingsController controller;

    QQuickView view;
    view.setColor(Qt::white);
    view.setTitle(QStringLiteral("Voice Stack 设置"));
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.rootContext()->setContextProperty(QStringLiteral("settingsController"), &controller);
    view.setSource(QUrl(QStringLiteral("qrc:/qml/Settings.qml")));
    if (view.status() == QQuickView::Error) {
        printErrors(view.errors());
        return 2;
    }

    view.resize(680, 720);
    view.show();

    if (parser.isSet(snapshotOption)) {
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
