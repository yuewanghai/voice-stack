#ifndef VOICE_UI_MOCK_BACKEND_H
#define VOICE_UI_MOCK_BACKEND_H

#include "voice_backend.h"

#include <QStringList>
#include <QTimer>

namespace voice::ui {

/**
 * 只产生与真实快照同形 JSON 的假后端。
 *
 * 用途：UI 状态机/错误回放/交互测试；不打开麦克风，不访问网络。
 * 行为刻意保守：begin 先 capture_begin 再 dispatch_start；end 先 capture_end 再 dispatch_stop。
 */
class MockBackend : public VoiceBackend {
    Q_OBJECT
public:
    explicit MockBackend(QObject *parent = nullptr);
    ~MockBackend() override = default;

    bool initialize(QString *error) override;
    void shutdown() override;
    int beginSession() override;
    int beginSessionRapid() override;
    int prearmSession() override;
    void discardPrearm() override;
    int endAndStop() override;
    int endAndStopWithTail(int tailMs) override;
    int endAndStopNow() override;
    int discardActive() override;
    int cancel() override;
    int tailMs() const override { return 256; }
    bool isEnding() const override { return m_ending; }
    int lease() override;

    QString statsJson() const override;
    QStringList calls() const { return m_calls; }
    bool active() const { return m_active; }
    // 模拟真实 ASR 在 start 被接受后先推一帧 idle 快照的行为。
    void setStartWithIdleSnapshot(bool enabled) { m_startWithIdleSnapshot = enabled; }
    // 模拟真实后端已解析快照、直接投递对象的新通道。
    void setObjectSnapshots(bool enabled) { m_objectSnapshots = enabled; }
    void setNeverStreaming(bool enabled) { m_neverStreaming = enabled; }
    // 模拟真实异步 cancel：先不推 idle，由测试调 completeCancel() 放行。
    void setDeferCancel(bool enabled) { m_deferCancel = enabled; }
    void setEnding(bool ending) { m_ending = ending; }
    void completeCancel();
    int cancelPending() const { return m_cancelPending; }
    // 回放一次 ASR failed 快照；用于验证 1014 等错误后的重试路径。
    void publishFailure(int code, const QString &detail = QString());
    // 回放一帧带 finalText 的 finishing；用于验证取消后迟到的收尾快照。
    void publishFinishing(const QString &finalText = QString());

private:
    void logCall(const QString &call);
    void publish(const QString &state,
                 const QString &composing,
                 const QString &finalText,
                 int endedSeq,
                 int committedTotal,
                 int errorCode = 0,
                 const QString &errorDetail = QString());
    void startStreaming();
    void tickPartial();
    void finishToIdle();

    QTimer m_streamTimer;
    QTimer m_partialTimer;
    QTimer m_finishTimer;
    QStringList m_calls;
    bool m_active = false;
    bool m_prearmed = false;
    int m_seq = 0;
    int m_stateSeq = 0;
    int m_partialTick = 0;
    int m_levelValue = 0;
    int m_taskSerial = 0;
    QString m_task;
    bool m_startWithIdleSnapshot = false;
    bool m_objectSnapshots = false;
    bool m_neverStreaming = false;
    bool m_deferCancel = false;
    bool m_ending = false;
    bool m_cancelPending = false;
};

} // namespace voice::ui

#endif // VOICE_UI_MOCK_BACKEND_H
