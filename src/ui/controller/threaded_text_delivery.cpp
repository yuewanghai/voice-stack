#include "threaded_text_delivery.h"

#include <QMetaObject>
#include <QPointer>

namespace voice::ui {

namespace {
DeliveryResult errorResult(DeliveryOutcome outcome, const QString &detail, const QString &text)
{
    DeliveryResult result;
    result.outcome = outcome;
    result.detail = detail;
    result.text = text;
    return result;
}
} // namespace

ThreadedTextDelivery::ThreadedTextDelivery(TextDelivery *target, QObject *parent)
    : TextDelivery(parent)
    , m_target(target)
{
}

void ThreadedTextDelivery::deliver(const QString &text,
                                   const TargetTicket &ticket,
                                   DeliveryCallback callback)
{
    if (!m_target) {
        if (callback) {
            callback(errorResult(DeliveryOutcome::Unsupported,
                                 QStringLiteral("目标交付器已销毁"), text));
        }
        return;
    }

    QPointer<TextDelivery> target = m_target;
    QPointer<ThreadedTextDelivery> self(this);
    QMetaObject::invokeMethod(target, [target, text, ticket, callback, self]() {
        if (!target) {
            if (self) {
                QMetaObject::invokeMethod(self, [callback, text]() {
                    if (callback) {
                        callback(errorResult(DeliveryOutcome::Unsupported,
                                             QStringLiteral("目标交付器已销毁"), text));
                    }
                }, Qt::QueuedConnection);
            }
            return;
        }
        target->deliver(text, ticket, [self, callback](const DeliveryResult &result) {
            if (!self) {
                return;
            }
            QMetaObject::invokeMethod(self, [callback, result]() {
                if (callback) {
                    callback(result);
                }
            }, Qt::QueuedConnection);
        });
    }, Qt::QueuedConnection);
}

void ThreadedTextDelivery::copy(const QString &text, DeliveryCallback callback)
{
    if (!m_target) {
        if (callback) {
            callback(errorResult(DeliveryOutcome::Unsupported,
                                 QStringLiteral("目标交付器已销毁"), text));
        }
        return;
    }

    QPointer<TextDelivery> target = m_target;
    QPointer<ThreadedTextDelivery> self(this);
    QMetaObject::invokeMethod(target, [target, text, callback, self]() {
        if (!target) {
            if (self) {
                QMetaObject::invokeMethod(self, [callback, text]() {
                    if (callback) {
                        callback(errorResult(DeliveryOutcome::Unsupported,
                                             QStringLiteral("目标交付器已销毁"), text));
                    }
                }, Qt::QueuedConnection);
            }
            return;
        }
        target->copy(text, [self, callback](const DeliveryResult &result) {
            if (!self) {
                return;
            }
            QMetaObject::invokeMethod(self, [callback, result]() {
                if (callback) {
                    callback(result);
                }
            }, Qt::QueuedConnection);
        });
    }, Qt::QueuedConnection);
}

QString ThreadedTextDelivery::name() const
{
    return m_target ? m_target->name() : QStringLiteral("ThreadedTextDelivery");
}

} // namespace voice::ui
