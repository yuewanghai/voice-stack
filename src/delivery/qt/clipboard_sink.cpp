#include "clipboard_sink.h"

#include <QClipboard>
#include <QGuiApplication>

namespace voice::delivery::qt {

namespace {
Result makeResult(Outcome outcome, const QString &detail, const QString &text)
{
    Result result;
    result.outcome = outcome;
    result.detail = detail;
    result.text = text;
    result.retryable = false;
    result.autoCopyAllowed = false;
    return result;
}
} // namespace

ClipboardSink::ClipboardSink(Writer writer)
    : m_writer(std::move(writer))
{
}

bool ClipboardSink::isAvailable() const
{
    if (m_writer) {
        return true;
    }
    return QGuiApplication::instance() != nullptr
           && QGuiApplication::clipboard() != nullptr;
}

void ClipboardSink::deliver(const QString &text,
                            const TargetLease &,
                            DeliveryCallback callback)
{
    if (!callback) {
        return;
    }
    if (write(text)) {
        callback(makeResult(Outcome::CopiedFallback,
                            QStringLiteral("已复制到剪贴板"), text));
        return;
    }
    callback(makeResult(Outcome::ClipboardUnavailable,
                        QStringLiteral("系统剪贴板不可用"), text));
}

bool ClipboardSink::write(const QString &text) const
{
    if (m_writer) {
        return m_writer(text);
    }
    QClipboard *clipboard = QGuiApplication::clipboard();
    if (!clipboard) {
        return false;
    }
    clipboard->setText(text);
    return true;
}

} // namespace voice::delivery::qt
