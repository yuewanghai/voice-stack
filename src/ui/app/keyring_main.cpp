#include "secret_store.h"

#include <QCoreApplication>
#include <QTextStream>

namespace {

int printKey()
{
    QString error;
    const QString key = SecretStore::lookupApiKey(&error);
    if (!error.isEmpty()) {
        QTextStream(stderr) << error << "\n";
        return 2;
    }
    if (key.isEmpty()) {
        return 1;
    }
    QTextStream(stdout) << key;
    return 0;
}

int readKeyFromStdin(QString *out)
{
    QTextStream in(stdin);
    QString key = in.readAll().trimmed();
    if (key.isEmpty()) {
        QTextStream(stderr) << "API Key 不能为空\n";
        return 2;
    }
    *out = key;
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("voice-stack-keyring"));
    QCoreApplication::setOrganizationName(QStringLiteral("VoiceStack"));

    QStringList args = QCoreApplication::arguments();
    const QString command = args.size() > 1 ? args.at(1) : QString();

    if (command == QStringLiteral("get")) {
        return printKey();
    }
    if (command == QStringLiteral("has")) {
        return printKey() == 0 ? 0 : 1;
    }
    if (command == QStringLiteral("set")) {
        QString key;
        if (readKeyFromStdin(&key) != 0) {
            return 2;
        }
        QString error;
        if (!SecretStore::storeApiKey(key, &error)) {
            QTextStream(stderr) << error << "\n";
            return 2;
        }
        return 0;
    }
    if (command == QStringLiteral("clear")) {
        QString error;
        if (!SecretStore::clearApiKey(&error)) {
            QTextStream(stderr) << error << "\n";
            return 2;
        }
        return 0;
    }
    if (command == QStringLiteral("status")) {
        QTextStream(stdout) << (SecretStore::isAvailable() ? "available" : "unavailable") << "\n";
        return SecretStore::isAvailable() ? 0 : 1;
    }

    QTextStream(stderr)
        << "用法: voice-stack-keyring <get|has|set|clear|status>\n"
        << "  set 从标准输入读取 API Key\n";
    return 2;
}
