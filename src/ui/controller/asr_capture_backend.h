#ifndef VOICE_UI_ASR_CAPTURE_BACKEND_H
#define VOICE_UI_ASR_CAPTURE_BACKEND_H

#include "voice_backend.h"

#include "qwen_asr.h"
#include "qwen_capture.h"

namespace voice::ui {

/**
 * 真实 ASR/capture 适配器。
 *
 * 只做 C ABI 到 VoiceBackend 的转换：不解析文本、不做状态机、不做交付。
 * 配置从 QWEN_ASR_CFG / QWEN_CAPTURE_CFG 读 JSON；缺省时 ASR 使用 DASHSCOPE_API_KEY。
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

private:
    static void snapshotCallback(void *ud, const char *snapshot, size_t len);
    static void logCallback(void *ud, int level, const char *msg, size_t len);

    qwen_asr *m_asr = nullptr;
    qwen_capture *m_capture = nullptr;
    bool m_active = false;
    // capture_begin 已执行、dispatch(start) 还没发：Finalizing 期间预开麦。
    bool m_prearmed = false;
};

} // namespace voice::ui

#endif // VOICE_UI_ASR_CAPTURE_BACKEND_H
