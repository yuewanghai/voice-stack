#ifndef VOICE_UI_ASR_SLOT_POOL_H
#define VOICE_UI_ASR_SLOT_POOL_H

#include "qwen_asr.h"

#include <QByteArray>
#include <QString>

#include <cstddef>
#include <functional>

namespace voice::ui {

/**
 * 三个 ASR 句柄的单一所有者。
 *
 * 这里只放“槽位本身”的状态：C 句柄、当前槽、任务/收尾/待启动标志、
 * 宿主会话号。它不碰采集、不碰 SessionCore，也不决定什么时候切槽；
 * 这些策略仍由 AsrCaptureBackend 编排。
 *
 * 把槽位状态集中后，backend 的 provisional/overlap 代码不再直接散落读写
 * 七个数组，槽位复用和 session_id 绑定的不变量只在一个地方维护。
 */
class AsrSlotPool {
public:
    static constexpr int kSlotCount = 3;

    using SnapshotSink = std::function<void(int slot, const char *data, size_t len)>;
    using LogSink = std::function<void(int level, const char *msg, size_t len)>;

    AsrSlotPool() = default;
    ~AsrSlotPool();

    /**
     * 创建全部句柄；任一步失败会销毁已创建的部分，不留半初始化池。
     * cancelCmd 由 destroy() 在销毁前派发，确保云端任务先收口。
     */
    bool create(const QByteArray &asrConfig, SnapshotSink snapshotSink,
                LogSink logSink, QString *error);
    void destroy(const QByteArray &cancelCmd);

    bool allReady() const;
    qwen_asr *handle(int slot) const;

    bool findReadySlot() const;
    bool prewarmReady(int slot) const;
    int dispatchRaw(int slot, const QByteArray &cmd);

    void resetAllFlags();
    void resetSlotFlags(int slot);

    qwen_asr *asr[kSlotCount] = {nullptr, nullptr, nullptr};
    int activeSlot = 0;
    bool taskActive[kSlotCount] = {false, false, false};
    bool draining[kSlotCount] = {false, false, false};
    bool awaitingStart[kSlotCount] = {false, false, false};

    // 宿主会话号：每次 dispatch(start) 前分配，start 成功后绑定到槽位。
    // 快照里的 session_id 与槽位当前值不一致时整帧丢弃，避免旧任务收尾帧
    // 在槽位复用后污染新会话。
    quint64 nextSessionId = 1;
    quint64 slotSessionId[kSlotCount] = {0, 0, 0};

private:
    struct HandleCtx {
        AsrSlotPool *pool;
        int slot;
    };

    static void snapshotTrampoline(void *ud, const char *snapshot, size_t len);
    static void logTrampoline(void *ud, int level, const char *msg, size_t len);

    HandleCtx m_ctx[kSlotCount];
    SnapshotSink m_snapshotSink;
    LogSink m_logSink;
};

} // namespace voice::ui

#endif // VOICE_UI_ASR_SLOT_POOL_H
