#include "asr_capture_backend.h"

#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>

namespace voice::ui {

namespace {
QByteArray simpleCommand(const char *name)
{
    QJsonObject cmd;
    cmd.insert(QStringLiteral("cmd"), QString::fromLatin1(name));
    return QJsonDocument(cmd).toJson(QJsonDocument::Compact);
}
} // namespace

void AsrCaptureBackend::prewarmIdleSlots()
{
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (slot == m_pool.activeSlot || m_pool.taskActive[slot] || m_pool.draining[slot]) {
            continue;
        }
        prewarmSlot(slot);
    }
}

void AsrCaptureBackend::prewarmSlot(int slot)
{
    if (!m_pool.handle(slot)) {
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
