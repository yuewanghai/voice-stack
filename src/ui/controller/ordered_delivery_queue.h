#ifndef VOICE_UI_ORDERED_DELIVERY_QUEUE_H
#define VOICE_UI_ORDERED_DELIVERY_QUEUE_H

#include "text_delivery.h"
#include "ui_contract.h"

#include <QHash>
#include <QObject>
#include <QString>

#include <functional>

namespace voice::ui {

/**
 * 会话 final 的单写者队列。
 *
 * Fcitx5 的一个 InputContext 只有一条提交序列。ASR 允许多个 session 并发收尾，
 * 但 commitString 不能并发，也不能让后开始的 session 先提交。这个队列只做三件事：
 *
 *   1. 每个 host session_seq 在开始时登记 target；
 *   2. final 就绪时按 seq 入队，只有队头能交付；
 *   3. 空文本/取消/丢弃必须 resolve 该 seq，不能留下永久空洞。
 *
 * 它不拥有 UI 状态，也不判断失败后该进 Error 还是 Idle；这些仍由 SessionCore
 * 根据回调的 seq 决定。队列只保证“提交顺序 == 开始顺序”。
 */
class OrderedDeliveryQueue : public QObject {
public:
    using DeliverFn = std::function<bool(const QString &text,
                                         const TargetTicket &target,
                                         std::function<void(const DeliveryResult &)> done)>;
    using ResultFn = std::function<void(quint64 seq, const DeliveryResult &result)>;
    using BlockedFn = std::function<void(const QString &detail)>;

    enum class SubmitResult {
        Submitted,
        UnknownSession,
        Duplicate,
        EmptyText,
    };

    OrderedDeliveryQueue(DeliverFn deliver, ResultFn onResult, BlockedFn onBlocked,
                         QObject *parent = nullptr);

    /** 每个 host session 开始时调用一次；target 固定为该次 press 的目标。 */
    void beginSession(quint64 seq, const TargetTicket &target);
    /** 热备 provisional 丢弃后恢复旧 target；已交付的 session 不能再改。 */
    void setTarget(quint64 seq, const TargetTicket &target);
    SubmitResult submit(quint64 seq, const QString &text);
    /** 该 session 没有可交付文本（空 final、取消、rapid 丢弃、启动失败）。 */
    void resolve(quint64 seq);

    void dropTicket(const QString &ticketId);
    /** 清掉除在途项以外的所有 session；在途 commit 仍会回调，不能假装撤回。 */
    void clearPending();

    bool busy() const { return m_busy; }
    int pendingCount() const { return m_sessions.size(); }
    quint64 nextSeq() const { return m_nextSeq; }
    quint64 inFlightSeq() const { return m_inFlightSeq; }
    int droppedCount() const { return m_dropped; }

private:
    struct Session {
        TargetTicket target;
        QString text;
        bool hasText = false;
        bool resolved = false;
    };

    void pump();
    void onDeliveryDone(quint64 seq, const DeliveryResult &result);

    DeliverFn m_deliver;
    ResultFn m_onResult;
    BlockedFn m_onBlocked;

    QHash<quint64, Session> m_sessions;
    quint64 m_nextSeq = 1;
    quint64 m_maxSeq = 0;
    quint64 m_inFlightSeq = 0;
    bool m_busy = false;
    int m_dropped = 0;
};

} // namespace voice::ui

#endif // VOICE_UI_ORDERED_DELIVERY_QUEUE_H
