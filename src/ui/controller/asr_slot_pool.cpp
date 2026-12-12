#include "asr_slot_pool.h"

#include "stats_json_reader.h"

#include <QJsonObject>
#include <QJsonValue>

#include <utility>

namespace voice::ui {

AsrSlotPool::~AsrSlotPool()
{
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (asr[slot]) {
            qwen_asr_destroy(asr[slot]);
            asr[slot] = nullptr;
        }
    }
}

bool AsrSlotPool::create(const QByteArray &asrConfig, SnapshotSink snapshotSink,
                         LogSink logSink, QString *error)
{
    m_snapshotSink = std::move(snapshotSink);
    m_logSink = std::move(logSink);
    for (int slot = 0; slot < kSlotCount; ++slot) {
        m_ctx[slot] = HandleCtx{this, slot};
        const int rc = qwen_asr_create(asrConfig.constData(),
                                       &AsrSlotPool::snapshotTrampoline,
                                       &AsrSlotPool::logTrampoline,
                                       &m_ctx[slot], &asr[slot]);
        if (rc != 0 || !asr[slot]) {
            if (error) {
                *error = QStringLiteral("qwen_asr_create[%1] failed rc=%2")
                             .arg(slot)
                             .arg(rc);
            }
            for (int i = 0; i < slot; ++i) {
                qwen_asr_destroy(asr[i]);
                asr[i] = nullptr;
            }
            return false;
        }
    }
    return true;
}

void AsrSlotPool::destroy(const QByteArray &cancelCmd)
{
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (!asr[slot]) {
            continue;
        }
        if (!cancelCmd.isEmpty()) {
            qwen_asr_dispatch(asr[slot], cancelCmd.constData(),
                              static_cast<size_t>(cancelCmd.size()));
        }
        qwen_asr_destroy(asr[slot]);
        asr[slot] = nullptr;
    }
    resetAllFlags();
    m_snapshotSink = {};
    m_logSink = {};
}

bool AsrSlotPool::allReady() const
{
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (!asr[slot]) {
            return false;
        }
    }
    return true;
}

qwen_asr *AsrSlotPool::handle(int slot) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return nullptr;
    }
    return asr[slot];
}

bool AsrSlotPool::findReadySlot() const
{
    // 跳过当前槽、任务态槽和还在 draining 的槽；只接受真实 prewarm_ready 的槽。
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (slot == activeSlot || taskActive[slot] || draining[slot]) {
            continue;
        }
        if (prewarmReady(slot)) {
            return slot;
        }
    }
    return -1;
}

bool AsrSlotPool::prewarmReady(int slot) const
{
    if (slot < 0 || slot >= kSlotCount || !asr[slot]) {
        return false;
    }
    const QJsonObject stats = detail::readStatsJson([slot, this](char *buf, size_t *len) {
        return qwen_asr_stats(asr[slot], buf, len);
    });
    if (stats.isEmpty()) {
        return false;
    }
    const QJsonValue ready = stats.value(QStringLiteral("prewarm_ready"));
    return ready.toBool(false) || ready.toInt(0) != 0;
}

int AsrSlotPool::dispatchRaw(int slot, const QByteArray &cmd)
{
    if (slot < 0 || slot >= kSlotCount || !asr[slot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    return qwen_asr_dispatch(asr[slot], cmd.constData(),
                             static_cast<size_t>(cmd.size()));
}

void AsrSlotPool::resetAllFlags()
{
    activeSlot = 0;
    for (int slot = 0; slot < kSlotCount; ++slot) {
        taskActive[slot] = false;
        draining[slot] = false;
        awaitingStart[slot] = false;
        slotSessionId[slot] = 0;
    }
}

void AsrSlotPool::resetSlotFlags(int slot)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    taskActive[slot] = false;
    draining[slot] = false;
    awaitingStart[slot] = false;
    slotSessionId[slot] = 0;
}

void AsrSlotPool::snapshotTrampoline(void *ud, const char *snapshot, size_t len)
{
    auto *ctx = static_cast<HandleCtx *>(ud);
    if (!ctx || !ctx->pool || !ctx->pool->m_snapshotSink) {
        return;
    }
    ctx->pool->m_snapshotSink(ctx->slot, snapshot, len);
}

void AsrSlotPool::logTrampoline(void *ud, int level, const char *msg, size_t len)
{
    auto *ctx = static_cast<HandleCtx *>(ud);
    if (!ctx || !ctx->pool || !ctx->pool->m_logSink) {
        return;
    }
    ctx->pool->m_logSink(level, msg, len);
}

} // namespace voice::ui
