#ifndef VOICE_DELIVERY_ROUTER_H
#define VOICE_DELIVERY_ROUTER_H

#include "delivery_types.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include <memory>
#include <vector>

namespace voice::delivery {

/**
 * 分层交付路由。
 *
 * 只负责“按策略调用 sink、处理降级、保证回调一次”，不知道 SessionCore、
 * QML、Fcitx5 addon、ASR 或 capture。所有 sink 必须在 router 所属线程调用。
 */
class DeliveryRouter : public QObject {
public:
    explicit DeliveryRouter(QObject *parent = nullptr);
    ~DeliveryRouter() override;

    /** 按 role 优先级排序；同 role 保持注册顺序。 */
    void addSink(std::shared_ptr<DeliverySink> sink);
    void clearSinks();
    int sinkCount() const { return static_cast<int>(m_sinks.size()); }

    void setPolicy(const RouterPolicy &policy) { m_policy = policy; }
    RouterPolicy policy() const { return m_policy; }

    /**
     * 自动交付。sensitive 直接阻断；目标 stale/expired 时跳过需要活目标的 sink，
     * 最终由剪贴板兜底。callback 只会被调用一次。
     */
    void deliver(const QString &text,
                 const TargetLease &lease,
                 DeliveryCallback callback);

    /** 用户显式复制；允许敏感目标，只走 Clipboard role。 */
    void copy(const QString &text, DeliveryCallback callback);

    QString lastSinkName() const { return m_lastSinkName; }

private:
    struct RequestState {
        quint64 id = 0;
        QString text;
        TargetLease lease;
        DeliveryCallback callback;
        int currentIndex = -1;
        bool done = false;
        QTimer *timer = nullptr;
        Result lastFailure;
    };

    void startAttempt(const std::shared_ptr<RequestState> &state, int startIndex);
    void handleAttemptResult(const std::shared_ptr<RequestState> &state,
                             int index,
                             const Result &result);
    void finish(const std::shared_ptr<RequestState> &state, const Result &result);
    bool shouldContinue(Outcome outcome) const;
    std::shared_ptr<DeliverySink> sinkForRole(SinkRole role) const;

    std::vector<std::shared_ptr<DeliverySink>> m_sinks;
    RouterPolicy m_policy;
    QHash<quint64, std::shared_ptr<RequestState>> m_requests;
    quint64 m_nextRequestId = 1;
    QString m_lastSinkName;
};

} // namespace voice::delivery

#endif // VOICE_DELIVERY_ROUTER_H
