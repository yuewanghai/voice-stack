#include "deferred_delivery_queue.h"

#include <QHash>
#include <QPointer>

namespace voice::ui {

DeferredDeliveryQueue::DeferredDeliveryQueue(DeliverFn deliver,
                                             ResultFn onResult,
                                             BlockedFn onBlocked,
                                             QObject *parent)
    : QObject(parent)
    , m_deliver(std::move(deliver))
    , m_onResult(std::move(onResult))
    , m_onBlocked(std::move(onBlocked))
{
}

void DeferredDeliveryQueue::rememberTarget(int slot, const TargetTicket &target)
{
    if (slot < 0) {
        return;
    }
    m_targets.insert(slot, target);
}

DeferredDeliveryQueue::SubmitResult DeferredDeliveryQueue::submit(int slot,
                                                                  const QString &text)
{
    if (!m_targets.contains(slot)) {
        return SubmitResult::MissingTarget;
    }
    const TargetTicket target = m_targets.take(slot);
    if (text.trimmed().isEmpty()) {
        return SubmitResult::EmptyText;
    }
    // 旧会话文本再多也不应无限堆积。超过上限时丢最旧的一笔，保证最近
    // 的 final 能优先交付；丢弃计数由 SessionCore 写进探针/统计。
    while (m_queue.size() >= kMaxPending) {
        m_queue.removeFirst();
        ++m_dropped;
    }
    m_queue.append(Item{target, text});
    pump();
    return SubmitResult::Submitted;
}

bool DeferredDeliveryQueue::pump()
{
    if (m_busy || !m_deliver) {
        return false;
    }
    while (!m_queue.isEmpty()) {
        const Item item = m_queue.first();
        if (!item.target.isValid() || item.target.sensitive) {
            m_queue.removeFirst();
            if (m_onBlocked) {
                m_onBlocked(QStringLiteral("旧会话文本未交付：目标不可用"));
            }
            continue;
        }

        m_queue.removeFirst();
        // 必须先置 busy 再发起交付：交付器可能同步回调，否则回调里的 pump()
        // 会把同一队列项再发一遍。
        m_busy = true;
        QPointer<DeferredDeliveryQueue> self(this);
        const bool started = m_deliver(item.text, item.target,
                                       [self](const DeliveryResult &result) {
                                           if (!self) {
                                               return;
                                           }
                                           self->m_busy = false;
                                           if (self->m_onResult) {
                                               self->m_onResult(result);
                                           }
                                           self->pump();
                                       });
        if (!started) {
            m_busy = false;
            m_queue.prepend(item);
            return false;
        }
        return true;
    }
    return true;
}

void DeferredDeliveryQueue::dropTicket(const QString &ticketId)
{
    QMutableHashIterator<int, TargetTicket> it(m_targets);
    while (it.hasNext()) {
        it.next();
        if (it.value().ticketId == ticketId) {
            it.remove();
        }
    }
    for (int i = m_queue.size() - 1; i >= 0; --i) {
        if (m_queue[i].target.ticketId == ticketId) {
            m_queue.removeAt(i);
        }
    }
}

void DeferredDeliveryQueue::clearPending()
{
    m_targets.clear();
    m_queue.clear();
}

} // namespace voice::ui
