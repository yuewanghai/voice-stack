#include "compositor_backend.h"

#include <QProcess>
#include <QStandardPaths>
#include <QStringList>

namespace voice::delivery::compositor {

namespace {

Result makeResult(Outcome outcome, const QString &detail, const QString &text)
{
    Result result;
    result.outcome = outcome;
    result.detail = detail;
    result.text = text;
    result.retryable = outcome == Outcome::TargetUnavailable;
    result.autoCopyAllowed = outcome != Outcome::SensitiveBlocked
                             && outcome != Outcome::OutcomeUnknown;
    return result;
}

bool isAscii(const QString &text)
{
    for (QChar ch : text) {
        if (ch.unicode() > 0x7f) {
            return false;
        }
    }
    return true;
}

class CommandCompositorBackend : public CompositorBackend {
public:
    bool isAvailable() const override
    {
        if (qgetenv("VOICE_DELIVERY_ENABLE_COMPOSITOR") != "1") {
            return false;
        }
        if (qgetenv("XDG_SESSION_TYPE") == "wayland") {
            return false;
        }
        if (qgetenv("DISPLAY").isEmpty()) {
            return false;
        }
        if (m_tool.isEmpty()) {
            m_tool = QStandardPaths::findExecutable(QStringLiteral("xdotool"));
        }
        return !m_tool.isEmpty();
    }

    Result insertText(const QString &text, const TargetLease &lease) override
    {
        if (!isAvailable()) {
            return makeResult(Outcome::TargetUnavailable,
                              QStringLiteral("合成器注入未启用或 xdotool 不可用"), text);
        }
        if (lease.sensitive) {
            return makeResult(Outcome::SensitiveBlocked,
                              QStringLiteral("敏感输入框"), text);
        }
        if (!isAscii(text)) {
            return makeResult(Outcome::Unsupported,
                              QStringLiteral("非 ASCII 文本不自动打字"), text);
        }
        if (lease.windowId.isEmpty()) {
            return makeResult(Outcome::TargetUnavailable,
                              QStringLiteral("缺少目标 window id"), text);
        }

        bool ok = false;
        const quint64 windowId = lease.windowId.toULongLong(&ok, 0);
        if (!ok || windowId == 0) {
            return makeResult(Outcome::TargetUnavailable,
                              QStringLiteral("window id 不是数字"), text);
        }

        const QStringList args{
            QStringLiteral("type"),
            QStringLiteral("--window"),
            QString::number(windowId),
            QStringLiteral("--clearmodifiers"),
            QStringLiteral("--delay"),
            QStringLiteral("0"),
            text,
        };

        QProcess process;
        process.start(m_tool, args);
        if (!process.waitForStarted(300)) {
            return makeResult(Outcome::Unsupported,
                              QStringLiteral("xdotool 启动失败"), text);
        }
        if (!process.waitForFinished(1000)) {
            process.kill();
            process.waitForFinished(100);
            return makeResult(Outcome::OutcomeUnknown,
                              QStringLiteral("xdotool 超时"), text);
        }
        if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
            const QString error = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
            return makeResult(Outcome::Unsupported,
                              error.isEmpty() ? QStringLiteral("xdotool 返回非零") : error,
                              text);
        }

        return makeResult(Outcome::Inserted,
                          QStringLiteral("xdotool type 完成"), text);
    }

private:
    mutable QString m_tool;
};

} // namespace

std::shared_ptr<CompositorBackend> makeCommandCompositorBackend()
{
    return std::make_shared<CommandCompositorBackend>();
}

} // namespace voice::delivery::compositor
