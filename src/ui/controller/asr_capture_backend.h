#ifndef VOICE_UI_ASR_CAPTURE_BACKEND_H
#define VOICE_UI_ASR_CAPTURE_BACKEND_H

#include "voice_backend.h"

#include "qwen_asr.h"
#include "qwen_capture.h"

#include <QJsonObject>
#include <QVariantMap>
#include <QStringList>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QMutex>

namespace voice::ui {

/**
 * 真实 ASR/capture 适配器（双句柄热备）。
 *
 * 只做 C ABI 到 VoiceBackend 的转换：不解析最终文本、不做状态机、不做交付。
 * 三个 ASR 句柄同进程、同采集流；同一时刻只有一个句柄接收 PCM，另外两个只保持
 * WS 预连接。旧句柄收尾期间切到任意 ready 槽，旧 final 通过 deferredFinal(slot)
 * 异步回传，由 Controller 用该槽对应的旧 target 单独交付。
 */
class AsrCaptureBackend : public VoiceBackend {
    Q_OBJECT
public:
    explicit AsrCaptureBackend(QObject *parent = nullptr);
    ~AsrCaptureBackend() override;

    bool initialize(QString *error) override;
    void shutdown() override;
    int beginSession() override;
    int beginSessionRapid() override;
    int beginSessionRapidAt(int prerollMs) override;
    int lastEndPrerollMs() const override;
    int prearmSession() override;
    void discardPrearm() override;
    bool supportsProvisional() const override { return true; }
    int beginProvisional() override;
    int beginProvisionalAt(int prerollMs) override;
    int commitProvisional() override;
    void discardProvisional() override;
    int provisionalVoiceOnsetMs() const override;
    int endAndStop() override;
    int endAndStopWithTail(int tailMs) override;
    int endAndStopNow() override;
    int discardActive() override;
    int cancel() override;
    int tailMs() const override { return m_tailMs; }
    bool isEnding() const override { return m_captureEnding; }
    int lease() override;
    QString statsJson() const override;
    int level() const override;

    bool canStartOverlap() const override;
    int activeSlot() const override { return m_activeSlot; }

private slots:
    // systemd-logind 的 LockedHint 变化；锁屏强制停采，解锁只解除挂起不立即开麦。
    void onSessionPropertiesChanged(const QString &interface,
                                    const QVariantMap &changed,
                                    const QStringList &invalidated);
    void onScreenSaverActiveChanged(bool active);

private:
    struct HandleCtx {
        AsrCaptureBackend *self;
        int slot;
    };

    static void snapshotCallback(void *ud, const char *snapshot, size_t len);
    static void logCallback(void *ud, int level, const char *msg, size_t len);

    void enqueueSnapshot(int slot, const QJsonObject &root, bool important);
    void drainSnapshot(int slot);
    void deliverSnapshot(int slot, const QJsonObject &root);
    void onCaptureEndPoll();
    void applyIdleCapturePolicy();
    void installLockWatcher();
    void setPrivacyLocked(bool locked);
    void noteSnapshotText(int slot, const QJsonObject &root);
    void resetSlotText(int slot);
    int dispatchSlot(int slot, const QByteArray &cmd);
    int routeTo(int slot);
    int beginCaptureOn(int slot, bool rapid = false, int prerollMs = 0);
    int beginSessionImpl(bool rapid, int prerollMs = 0);
    int beginProvisionalImpl(int prerollMs);
    void prewarmSlot(int slot);
    bool slotPrewarmReady(int slot) const;

    static constexpr int kSlotCount = 3;

    qwen_asr *m_asr[kSlotCount] = {nullptr, nullptr, nullptr};
    HandleCtx m_ctx[kSlotCount];
    qwen_capture *m_capture = nullptr;

    // m_activeSlot 是当前会话句柄；其余任务态槽位要么 ready，要么正在 draining。
    int m_activeSlot = 0;
    int m_tailMs = 256;
    bool m_taskActive[kSlotCount] = {false, false, false};
    bool m_draining[kSlotCount] = {false, false, false};
    bool m_active = false;
    bool m_captureRecording = false;
    // qwen_capture_end_async 已排队，tail 还没结束；此时 capture 仍在录音态。
    bool m_captureEnding = false;
    bool m_endStopPending = false;
    int m_endSlot = -1;
    QTimer m_captureEndTimer;
    // 空闲期每 250ms 把 ring 裁到最近 1 秒；常开流仍保留热态。
    QTimer m_idlePolicyTimer;
    // capture_begin 已执行、dispatch(start) 还没发：Finalizing 期间预开麦。
    bool m_prearmed = false;
    // 本轮已开采集但尚未 dispatch(run-task)。与 m_prearmed 的区别：
    // provisional 是“按下后等第一个能量帧”，有明确的提交/丢弃生命周期。
    bool m_provisional = false;
    // prearmSession 已经在按下点重置过本轮能量标记；provisional 接管时不能
    // 再 reset 一次，否则会丢掉“旧 final 等待期间”已经说出的第二段开头。
    bool m_prearmMarkerArmed = false;
    // provisional 若通过双句柄热备切到了新槽，这里记住旧槽；丢弃时要路由回去，
    // 不能让仍在收尾的旧任务失去 PCM。
    int m_provisionalPreviousSlot = -1;
    // 设置页的“实时采集”；关闭后每次会话结束都真正挂起 PipeWire 流。
    bool m_realtimeCapture = true;
    bool m_captureSuspended = false;
    bool m_privacyLocked = false;
    // 槽位是否可切由 ASR stats 的 prewarm_ready 提供，不再用固定时间猜状态。
    bool m_awaitingStart[kSlotCount] = {false, false, false};

    // 每个句柄的已提交文本，用于旧句柄切走后拼出完整 final。
    QString m_text[kSlotCount];
    QString m_lastComposing[kSlotCount];
    QSet<int> m_sids[kSlotCount];

    // ASR 回调线程只负责解析快照；活跃槽的 composing 快照合并为“最新值”，
    // 带 committed_tail / 状态迁移的快照逐条投递，避免丢 final。
    mutable QMutex m_snapshotMutex;
    QJsonObject m_pendingSnapshot[kSlotCount];
    bool m_snapshotPending[kSlotCount] = {false, false, false};

    int findReadySlot() const;
    void prewarmIdleSlots();

    // 宿主会话号：每次 dispatch(start) 前分配，start 成功后绑定到槽位。
    // 快照里的 session_id 与槽位当前值不一致时整帧丢弃，避免旧任务收尾帧
    // 在槽位复用后污染新会话。
    quint64 m_nextSessionId = 1;
    quint64 m_slotSessionId[kSlotCount] = {0, 0, 0};
    // 旧槽 idle 快照是 ASR 的周期性心跳，不是残留；静默吸收。只有带正文
    // 或非 idle 的 session 不匹配才告警，并限制到每槽 5s 一条，避免日志洪水。
    qint64 m_lastStaleSnapshotLogMs[kSlotCount] = {0, 0, 0};
};

} // namespace voice::ui

#endif // VOICE_UI_ASR_CAPTURE_BACKEND_H
