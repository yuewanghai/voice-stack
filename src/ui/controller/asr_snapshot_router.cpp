#include "asr_snapshot_router.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonValue>
#include <QMutexLocker>

namespace voice::ui {

void AsrSnapshotRouter::resetSlot(int slot)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    m_text[slot].clear();
    m_lastComposing[slot].clear();
    m_sids[slot].clear();
    QMutexLocker lock(&m_mutex);
    m_pending[slot] = {};
    m_pendingSet[slot] = false;
}

AsrSnapshotRouter::EnqueueAction AsrSnapshotRouter::enqueue(int slot,
                                                            const QJsonObject &root,
                                                            bool important)
{
    if (slot < 0 || slot >= kSlotCount) {
        return EnqueueAction::MergedIntoPending;
    }
    if (important) {
        // 带 committed_tail 或状态迁移的快照不能合并，否则会丢正文/丢 final。
        return EnqueueAction::DeliverImmediately;
    }
    QMutexLocker lock(&m_mutex);
    m_pending[slot] = root;
    if (m_pendingSet[slot]) {
        return EnqueueAction::MergedIntoPending;
    }
    m_pendingSet[slot] = true;
    return EnqueueAction::ScheduleDrain;
}

bool AsrSnapshotRouter::takePending(int slot, QJsonObject *root)
{
    if (slot < 0 || slot >= kSlotCount || !root) {
        return false;
    }
    QMutexLocker lock(&m_mutex);
    if (!m_pendingSet[slot]) {
        return false;
    }
    *root = m_pending[slot];
    m_pending[slot] = {};
    m_pendingSet[slot] = false;
    return true;
}

QString AsrSnapshotRouter::text(int slot) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return {};
    }
    return m_text[slot];
}

void AsrSnapshotRouter::noteText(int slot, const QJsonObject &root)
{
    const QJsonArray tail = root.value(QStringLiteral("committed_tail")).toArray();
    for (const QJsonValue &value : tail) {
        const QJsonObject sentence = value.toObject();
        const int sid = sentence.value(QStringLiteral("sid")).toInt(0);
        const QString text = sentence.value(QStringLiteral("text")).toString();
        if (sid <= 0 || text.isEmpty() || m_sids[slot].contains(sid)) {
            continue;
        }
        m_sids[slot].insert(sid);
        if (!m_text[slot].isEmpty() && !m_text[slot].endsWith(QLatin1Char('\n'))) {
            m_text[slot] += QLatin1Char('\n');
        }
        m_text[slot] += text;
    }
    const QJsonObject composing = root.value(QStringLiteral("composing")).toObject();
    const QString composingText = composing.value(QStringLiteral("text")).toString();
    if (!composingText.isEmpty()) {
        m_lastComposing[slot] = composingText;
    }
}

bool AsrSnapshotRouter::shouldLogStale(int slot, qint64 now)
{
    if (now - m_lastStaleLogMs[slot] < 5000) {
        return false;
    }
    m_lastStaleLogMs[slot] = now;
    return true;
}

AsrSnapshotRouter::RouteResult AsrSnapshotRouter::route(int slot,
                                                         const QJsonObject &root,
                                                         const RouteContext &ctx)
{
    RouteResult result;
    if (slot < 0 || slot >= kSlotCount) {
        return result;
    }

    const quint64 sessionId = static_cast<quint64>(
        root.value(QStringLiteral("session_id")).toDouble(0));
    const QString state = root.value(QStringLiteral("state")).toString();
    const QJsonArray committedTail = root.value(QStringLiteral("committed_tail")).toArray();
    const QJsonObject composing = root.value(QStringLiteral("composing")).toObject();
    const QString composingText = composing.value(QStringLiteral("text")).toString();
    const bool hasPayload = !committedTail.isEmpty() || !composingText.isEmpty();

    // session_id=0 是空闲槽的合法快照（尚未派发任务，或任务收尾后回到 idle）。
    // 只有“槽位已分配新任务、快照又带着另一个非零 session”时才是旧任务残留；
    // 把 0 也当残留会让空闲 snapshot 被永久丢弃，并每秒刷日志。
    if (sessionId != 0 && ctx.expectedSessionId != 0
        && sessionId != ctx.expectedSessionId) {
        result.staleDrop = true;
        // ASR 每个槽会周期性吐 idle 快照，里面带的是上一次 run-task 的旧
        // session_id。它是心跳，不是残留；静默丢弃，不能每 500ms 刷一条日志。
        if (!(state == QStringLiteral("idle") && !hasPayload)) {
            // 真正的旧任务 streaming/finishing/committed_tail 才告警；同槽限频。
            result.staleLog = shouldLogStale(slot, QDateTime::currentMSecsSinceEpoch());
        }
        return result;
    }

    // 代际过滤：新任务 dispatch 之后，先到的旧 idle 不能把新会话结束掉。
    // 只有看到本次任务的 starting/streaming/finishing/failed 才解除等待。
    if (ctx.activeSlot && ctx.awaitingStart) {
        if (state == QStringLiteral("idle")) {
            result.droppedStaleIdle = true;
            return result;
        }
        if (state == QStringLiteral("starting") || state == QStringLiteral("streaming")
            || state == QStringLiteral("finishing") || state == QStringLiteral("failed")) {
            result.clearAwaitingStart = true;
        }
    }

    noteText(slot, root);
    result.accepted = true;
    result.emitSnapshot = ctx.activeSlot;
    result.clearTaskActive = state == QStringLiteral("idle")
        || state == QStringLiteral("failed");

    if (ctx.draining && (state == QStringLiteral("idle")
                         || state == QStringLiteral("failed"))) {
        // 空文本也要回一帧，让 Controller 清掉该槽的 deferred target；否则旧 target
        // 会一直挂着，下一次热切换还会误以为是同一条旧会话。
        result.deferredFinal = true;
        result.deferredText = state == QStringLiteral("idle") ? m_text[slot].trimmed()
                                                              : QString();
        result.clearDraining = true;
        result.clearAwaitingStart = true;
        result.prewarm = true;
        // route_back 后旧槽重新成为 activeSlot，但它的 final 只能走 deferredFinal。
        // 若这里再 emitSnapshot，Controller 会用当前新会话号走 finishSession，
        // 同一段正文出现两个所有者。收尾帧必须从快照通道摘掉。
        result.emitSnapshot = false;
    }
    return result;
}

} // namespace voice::ui
