#include "ordered_delivery_queue.h"

#include <QList>
#include <QPointer>

namespace voice::ui {

OrderedDeliveryQueue::OrderedDeliveryQueue(DeliverFn deliver,
                                           ResultFn onResult,
                                           BlockedFn onBlocked,
                                           QObject *parent)
    : QObject(parent)
    , m_deliver(std::move(deliver))
    , m_onResult(std::move(onResult))
    , m_onBlocked(std::move(onBlocked))
{
}

void OrderedDeliveryQueue::beginSession(quint64 seq, const TargetTicket &target)
{
    if (seq == 0) {
        return;
    }
    if (seq < m_nextSeq) {
        // 迟到的旧 session 不应重新进入提交序列；它的文本已经交付或已判定丢弃。
        return;
    }
    Session session;
    session.target = target;
    m_sessions.insert(seq, session);
    m_maxSeq = qMax(m_maxSeq, seq);
}

void OrderedDeliveryQueue::setTarget(quint64 seq, const TargetTicket &target)
{
    if (seq < m_nextSeq) {
        return;
    }
    auto it = m_sessions.find(seq);
    if (it == m_sessions.end() || it->hasText || it->resolved) {
        return;
    }
    it->target = target;
}

OrderedDeliveryQueue::SubmitResult OrderedDeliveryQueue::submit(quint64 seq,
                                                                 const QString &text)
{
    if (seq < m_nextSeq) {
        return SubmitResult::Duplicate;
    }
    auto it = m_sessions.find(seq);
    if (it == m_sessions.end()) {
        return SubmitResult::UnknownSession;
    }
    if (it->hasText) {
        return SubmitResult::Duplicate;
    }
    if (it->resolved) {
        return SubmitResult::Duplicate;
    }
    if (text.trimmed().isEmpty()) {
        resolve(seq);
        return SubmitResult::EmptyText;
    }
    it->text = text;
    it->hasText = true;
    pump();
    return SubmitResult::Submitted;
}

void OrderedDeliveryQueue::resolve(quint64 seq)
{
    if (seq == 0 || seq < m_nextSeq) {
        return;
    }
    auto it = m_sessions.find(seq);
    if (it == m_sessions.end()) {
        // 让没有 beginSession 的序号也能被明确判定，避免队头永久空洞。
        Session session;
        session.resolved = true;
        m_sessions.insert(seq, session);
        m_maxSeq = qMax(m_maxSeq, seq);
    } else {
        it->resolved = true;
        it->hasText = false;
        it->text.clear();
    }
    pump();
}

void OrderedDeliveryQueue::dropTicket(const QString &ticketId)
{
    if (ticketId.isEmpty()) {
        return;
    }
    QList<quint64> keys;
    for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) {
        if (it.key() != m_inFlightSeq && it->target.ticketId == ticketId) {
            keys.append(it.key());
        }
    }
    for (quint64 key : keys) {
        m_sessions.remove(key);
    }
    pump();
}

void OrderedDeliveryQueue::clearPending()
{
    QList<quint64> keys;
    for (auto it = m_sessions.cbegin(); it != m_sessions.cend(); ++it) {
        if (it.key() != m_inFlightSeq) {
            keys.append(it.key());
        }
    }
    for (quint64 key : keys) {
        m_sessions.remove(key);
    }
    if (!m_busy) {
        m_nextSeq = qMax(m_nextSeq, m_maxSeq + 1);
    }
    pump();
}

void OrderedDeliveryQueue::pump()
{
    if (m_busy || !m_deliver) {
        return;
    }
    while (!m_sessions.isEmpty()) {
        auto it = m_sessions.find(m_nextSeq);
        if (it == m_sessions.end()) {
            // beginSession 没有覆盖到的序号（例如启动前失败）不能卡住后面所有段。
            // 到达已登记的最大序号后仍无条目，队列就是空的，必须返回。
            if (m_nextSeq > m_maxSeq) {
                return;
            }
            ++m_nextSeq;
            continue;
        }
        if (it->resolved) {
            m_sessions.erase(it);
            ++m_nextSeq;
            continue;
        }
        if (!it->hasText) {
            return;
        }

        const quint64 seq = m_nextSeq;
        const QString text = it->text;
        const TargetTicket target = it->target;

        // 先置 busy 再发起交付：交付器可能同步回调，否则回调里的 pump()
        // 会把同一条 session 再发一遍。
        m_busy = true;
        m_inFlightSeq = seq;
        QPointer<OrderedDeliveryQueue> self(this);
        const bool started = m_deliver(text, target,
                                       [self, seq](const DeliveryResult &result) {
                                           if (!self) {
                                               return;
                                           }
                                           self->onDeliveryDone(seq, result);
                                       });
        if (!started) {
            m_busy = false;
            m_inFlightSeq = 0;
            return;
        }
        return;
    }
}

void OrderedDeliveryQueue::onDeliveryDone(quint64 seq, const DeliveryResult &result)
{
    if (!m_busy || seq != m_inFlightSeq) {
        return;
    }
    m_busy = false;
    m_inFlightSeq = 0;
    m_sessions.remove(seq);
    if (m_nextSeq == seq) {
        ++m_nextSeq;
    }
    if (m_onResult) {
        m_onResult(seq, result);
    }
    pump();
}

} // namespace voice::ui
