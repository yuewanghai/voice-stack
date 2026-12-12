#ifndef VOICE_UI_ASR_SNAPSHOT_ROUTER_H
#define VOICE_UI_ASR_SNAPSHOT_ROUTER_H

#include <QJsonObject>
#include <QMutex>
#include <QSet>
#include <QString>

#include <cstdint>

namespace voice::ui {

/**
 * ASR 快照的槽位内状态：文本累积、最新值合并、代际过滤决策。
 *
 * 这类逻辑过去埋在 AsrCaptureBackend 里，和采集生命周期、槽位池、隐私锁
 * 混在同一个 1300+ 行文件里。快照排序/旧帧丢弃恰恰是快速重按最容易出错
 * 的地方，所以单独抽出来，允许不连接真实 ASR 就做单元测试。
 *
 * 本类只拥有“快照数据与判定结果”，不拥有 backend 的 taskActive/draining
 * 等槽位标志。调用方把当前上下文传进来，拿回需要应用的迁移结果，避免
 * 两个对象互相回调。
 */
class AsrSnapshotRouter {
public:
    static constexpr int kSlotCount = 3;

    enum class EnqueueAction {
        DeliverImmediately,
        ScheduleDrain,
        MergedIntoPending,
    };

    struct RouteContext {
        quint64 expectedSessionId = 0;
        bool activeSlot = false;
        bool awaitingStart = false;
        bool draining = false;
    };

    struct RouteResult {
        bool accepted = false;
        bool staleDrop = false;
        bool staleLog = false;
        bool droppedStaleIdle = false;
        bool emitSnapshot = false;
        bool clearAwaitingStart = false;
        bool clearTaskActive = false;
        bool deferredFinal = false;
        bool clearDraining = false;
        bool prewarm = false;
        QString deferredText;
    };

    AsrSnapshotRouter() = default;

    /** 清掉该槽上一轮文本和待投递快照。 */
    void resetSlot(int slot);

    /**
     * ASR 回调线程调用。
     *
     * important 快照（带 committed_tail 或状态迁移）不能合并，直接交给调用方
     * 投递；普通 streaming 快照只保留最新一帧，避免 UI 线程被逐帧唤醒。
     */
    EnqueueAction enqueue(int slot, const QJsonObject &root, bool important);

    /** 控制线程取走待投递的最新快照；没有则返回 false。 */
    bool takePending(int slot, QJsonObject *root);

    /** 该槽已累积的已提交文本，用于切槽后的 deferred final。 */
    QString text(int slot) const;

    /**
     * 控制线程调用：完成代际过滤、待启动过滤、文本累积和收尾判定。
     *
     * 返回的 flags 由调用方应用到自己的槽位状态；本类不改 backend 标志。
     */
    RouteResult route(int slot, const QJsonObject &root, const RouteContext &ctx);

private:
    void noteText(int slot, const QJsonObject &root);
    bool shouldLogStale(int slot, qint64 now);

    mutable QMutex m_mutex;
    QJsonObject m_pending[kSlotCount];
    bool m_pendingSet[kSlotCount] = {false, false, false};

    QString m_text[kSlotCount];
    QString m_lastComposing[kSlotCount];
    QSet<int> m_sids[kSlotCount];

    qint64 m_lastStaleLogMs[kSlotCount] = {0, 0, 0};
};

} // namespace voice::ui

#endif // VOICE_UI_ASR_SNAPSHOT_ROUTER_H
