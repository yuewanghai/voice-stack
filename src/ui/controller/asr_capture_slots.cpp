#include "asr_capture_backend.h"

#include "stats_json_reader.h"

#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

namespace voice::ui {

namespace {
QByteArray simpleCommand(const char *name)
{
    QJsonObject cmd;
    cmd.insert(QStringLiteral("cmd"), QString::fromLatin1(name));
    return QJsonDocument(cmd).toJson(QJsonDocument::Compact);
}
} // namespace

int AsrCaptureBackend::findReadySlot() const
{
    // 跳过当前槽、任务态槽和还在 draining 的槽；只接受真实 prewarm_ready 的槽。
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (slot == m_activeSlot || m_taskActive[slot] || m_draining[slot]) {
            continue;
        }
        if (slotPrewarmReady(slot)) {
            return slot;
        }
    }
    return -1;
}

bool AsrCaptureBackend::slotPrewarmReady(int slot) const
{
    if (slot < 0 || slot >= kSlotCount || !m_asr[slot]) {
        return false;
    }
    const QJsonObject stats = detail::readStatsJson([slot, this](char *buf, size_t *len) {
        return qwen_asr_stats(m_asr[slot], buf, len);
    });
    if (stats.isEmpty()) {
        return false;
    }
    const QJsonValue ready = stats.value(QStringLiteral("prewarm_ready"));
    return ready.toBool(false) || ready.toInt(0) != 0;
}

void AsrCaptureBackend::prewarmIdleSlots()
{
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (slot == m_activeSlot || m_taskActive[slot] || m_draining[slot]) {
            continue;
        }
        prewarmSlot(slot);
    }
}

void AsrCaptureBackend::prewarmSlot(int slot)
{
    if (slot < 0 || slot >= kSlotCount || !m_asr[slot]) {
        return;
    }
    const QByteArray prewarm = simpleCommand("prewarm");
    const int rc = dispatchSlot(slot, prewarm);
    if (rc != 0) {
        qWarning("voice-ui: asr prewarm slot=%d rc=%d", slot, rc);
    } else {
        qInfo("voice-ui: asr prewarm slot=%d ok", slot);
    }
}


} // namespace voice::ui
