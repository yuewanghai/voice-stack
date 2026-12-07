#ifndef VOICE_UI_ASR_CAPTURE_BACKEND_H
#define VOICE_UI_ASR_CAPTURE_BACKEND_H

#include "voice_backend.h"

#include "qwen_asr.h"
#include "qwen_capture.h"

#include <QJsonObject>
#include <QSet>
#include <QString>

namespace voice::ui {

/**
 * 真实 ASR/capture 适配器（双句柄热备）。
 *
 * 只做 C ABI 到 VoiceBackend 的转换：不解析最终文本、不做状态机、不做交付。
 * 两个 ASR 句柄同进程、同采集流；同一时刻只有一个句柄接收 PCM，另一个只保持
 * WS 预连接。旧句柄收尾期间切到备用句柄，旧 final 通过 deferredFinal 异步回传，
 * 由 Controller 用旧 target 单独交付。
 */
class AsrCaptureBackend : public VoiceBackend {
    Q_OBJECT
public:
    explicit AsrCaptureBackend(QObject *parent = nullptr);
    ~AsrCaptureBackend() override;

    bool initialize(QString *error) override;
    void shutdown() override;
    int beginSession() override;
    int prearmSession() override;
    void discardPrearm() override;
    int endAndStop() override;
    int cancel() override;
    int lease() override;
    QString statsJson() const override;

    bool canStartOverlap() const override;

private:
    struct HandleCtx {
        AsrCaptureBackend *self;
        int slot;
    };

    static void snapshotCallback(void *ud, const char *snapshot, size_t len);
    static void logCallback(void *ud, int level, const char *msg, size_t len);

    void onHandleSnapshot(int slot, const QString &json);
    void noteSnapshotText(int slot, const QJsonObject &root);
    void resetSlotText(int slot);
    int dispatchSlot(int slot, const QByteArray &cmd);
    int routeTo(int slot);
    int beginCaptureOn(int slot);
    void prewarmSlot(int slot);
    bool slotPrewarmReady(int slot) const;

    qwen_asr *m_asr[2] = {nullptr, nullptr};
    HandleCtx m_ctx[2];
    qwen_capture *m_capture = nullptr;

    // m_activeSlot 是当前会话句柄；m_spareSlot 是预连接好的备用句柄。
    int m_activeSlot = 0;
    int m_spareSlot = 1;
    int m_drainingSlot = -1;
    bool m_taskActive[2] = {false, false};
    bool m_active = false;
    bool m_captureRecording = false;
    // capture_begin 已执行、dispatch(start) 还没发：Finalizing 期间预开麦。
    bool m_prearmed = false;
    // 备用句柄的真实预连接就绪由 ASR stats 的 prewarm_ready 提供；这里只保留
    // 一个看门狗兜底，防止旧库/异常路径把 overlap 永久关死。
    qint64 m_spareReadyFallback = 0;
    bool m_awaitingStart[2] = {false, false};

    // 每个句柄的已提交文本，用于旧句柄切走后拼出完整 final。
    QString m_text[2];
    QString m_lastComposing[2];
    QSet<int> m_sids[2];
};

} // namespace voice::ui

#endif // VOICE_UI_ASR_CAPTURE_BACKEND_H
