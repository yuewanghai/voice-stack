#ifndef VOICE_UI_DEFERRED_DELIVERY_QUEUE_H
#define VOICE_UI_DEFERRED_DELIVERY_QUEUE_H

#include "text_delivery.h"
#include "ui_contract.h"

#include <QHash>
#include <QObject>
#include <QVector>
#include <functional>

namespace voice::ui {

/**
 * 旧会话 deferred final 的交付队列。
 *
 * 它只拥有“待交付文本 + 对应旧 target + 是否有一笔在途”这三类状态，
 * 不拥有 session 状态，也不决定交付失败后 UI 该进 Error 还是 Idle。
 * SessionCore 保留状态写权限；本类只负责顺序和背压。
 */
class DeferredDeliveryQueue : public QObject {
public:
    using DeliverFn = std::function<bool(const QString &text,
                                         const TargetTicket &target,
                                         std::function<void(const DeliveryResult &)> done)>;
    using ResultFn = std::function<void(const DeliveryResult &result)>;
    using BlockedFn = std::function<void(const QString &detail)>;

    enum class SubmitResult {
        Submitted,
        MissingTarget,
        EmptyText,
    };

    DeferredDeliveryQueue(DeliverFn deliver, ResultFn onResult, BlockedFn onBlocked,
                          QObject *parent = nullptr);

    void rememberTarget(int slot, const TargetTicket &target);
    SubmitResult submit(int slot, const QString &text);
    /** 尝试推进队列；返回 false 表示当前没有可用 delivery，条目已保留。 */
    bool pump();

    void dropTicket(const QString &ticketId);
    /** 清待交付项，但不清在途标志：旧 commit 仍会回调。 */
    void clearPending();

    bool busy() const { return m_busy; }
    int pendingCount() const { return m_queue.size(); }
    int droppedCount() const { return m_dropped; }

    static constexpr int kMaxPending = 64;

private:
    struct Item {
        TargetTicket target;
        QString text;
    };

    DeliverFn m_deliver;
    ResultFn m_onResult;
    BlockedFn m_onBlocked;

    QHash<int, TargetTicket> m_targets;
    QVector<Item> m_queue;
    bool m_busy = false;
    int m_dropped = 0;
};

} // namespace voice::ui

#endif // VOICE_UI_DEFERRED_DELIVERY_QUEUE_H
