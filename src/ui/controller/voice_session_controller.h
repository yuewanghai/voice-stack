#ifndef VOICE_UI_VOICE_SESSION_CONTROLLER_H
#define VOICE_UI_VOICE_SESSION_CONTROLLER_H

#include "text_delivery.h"
#include "ui_contract.h"
#include "voice_backend.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <QVector>

namespace voice::ui {

/**
 * 唯一持有 session 状态的对象。
 *
 * 它不碰 Qt 控件，不直接调 C ABI；ASR/capture 由 VoiceBackend 实现，
 * 文本交付由 TextDelivery 实现。HUD/QML 只读属性、调 invokable。
 */
class VoiceSessionController : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString partialText READ partialText NOTIFY partialChanged)
    Q_PROPERTY(QString finalText READ finalText NOTIFY finalTextChanged)
    Q_PROPERTY(int level READ level NOTIFY levelChanged)
    Q_PROPERTY(int elapsedMs READ elapsedMs NOTIFY elapsedChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY errorChanged)
    Q_PROPERTY(QString errorDetail READ errorDetail NOTIFY errorChanged)
    Q_PROPERTY(QString errorAction READ errorAction NOTIFY errorChanged)
    Q_PROPERTY(QString deliveryOutcome READ deliveryOutcome NOTIFY deliveryUpdated)
    Q_PROPERTY(QString deliveryDetail READ deliveryDetail NOTIFY deliveryUpdated)
    Q_PROPERTY(QString targetApp READ targetApp NOTIFY targetChanged)
    Q_PROPERTY(bool targetValid READ targetValid NOTIFY targetChanged)

public:
    explicit VoiceSessionController(VoiceBackend *backend,
                                    TextDelivery *delivery,
                                    QObject *parent = nullptr);
    ~VoiceSessionController() override;

    bool initialize();
    void shutdown();

    QString state() const { return stateName(m_state); }
    QString partialText() const { return m_partialText; }
    QString finalText() const { return m_finalText; }
    int level() const { return m_level; }
    int elapsedMs() const { return m_elapsedMs; }
    QString errorText() const { return m_error.userText; }
    QString errorDetail() const { return m_error.detail; }
    QString errorAction() const { return errorActionName(m_error.action); }
    QString deliveryOutcome() const { return m_deliveryOutcome; }
    QString deliveryDetail() const { return m_deliveryDetail; }
    QString targetApp() const { return m_target.appId; }
    bool targetValid() const { return m_target.isValid(); }

    SessionState sessionState() const { return m_state; }
    TargetTicket targetTicket() const { return m_target; }
    DeliveryResult lastDelivery() const { return m_lastDelivery; }

    void setTargetTicket(const TargetTicket &ticket);
    Q_INVOKABLE void setMockTarget(const QString &appId, bool sensitive, int ttlMs = 60000);

public slots:
    Q_INVOKABLE void onHotkeyPressed();
    Q_INVOKABLE void onHotkeyPressedAt(quint64 eventMonoMs);
    Q_INVOKABLE void onHotkeyReleased();
    Q_INVOKABLE void onHotkeyReleasedAt(quint64 eventMonoMs);
    Q_INVOKABLE void onCancel();
    Q_INVOKABLE void onFocusOut();
    Q_INVOKABLE void onFocusOut(const QString &ticketId);
    Q_INVOKABLE void onBrokerDisconnected();
    Q_INVOKABLE void retryDelivery();
    Q_INVOKABLE void copyCurrentText();
    Q_INVOKABLE void dismissError();
    Q_INVOKABLE void onHotkeyPressedForTest() { onHotkeyPressed(); }
    // 测试用：缩短/恢复 Arming 看门狗，默认 8 s。
    void setArmingTimeoutMs(int ms);
    // 测试/对比用：关闭 Finalizing 预开采集，只保留按键排队。
    void setPrearmEnabled(bool enabled) { m_prearmEnabled = enabled; }

signals:
    void stateChanged();
    void partialChanged();
    void finalTextChanged();
    void levelChanged();
    void elapsedChanged();
    void errorChanged();
    void deliveryUpdated();
    void targetChanged();
    void deliveryEvent(const QString &outcome, const QString &detail);

private slots:
    void onSnapshotJson(const QString &json);
    void onBackendError(int code, const QString &detail);
    void onUiTick();
    void onLeaseTick();
    void onFinalizeTimeout();
    void onResumeTimeout();
    void onArmingTimeout();
    void onCancelTimeout();

private:
    void setState(SessionState state);
    void clearSessionText();
    void clearError();
    void setError(int code, const QString &userText, const QString &detail, ErrorAction action);
    // 统一失败收口：停表、取消后端、清 sessionActive，再进入 Error。
    void failSession(int code, const QString &userText, const QString &detail, ErrorAction action);
    // 进入 Cancelling，等后端 idle 或 2 s 兜底后再允许下一次 begin。
    void beginCancelTransition();
    void cancelForFocusLoss();
    void resetTimingState();
    void finishCancel();
    void startSession(bool overlap = false);
    void beginSplit(qint64 eventMonoMs);
    void discardRapidSession();
    void applySnapshot(const QJsonObject &root);
    void finishSession();
    void deliverFinal();
    void handleDelivery(const DeliveryResult &result);
    void onDeferredFinal(int slot, const QString &text);
    void pumpDeferred();
    void clearDeferred();
    void invalidateTarget();

    VoiceBackend *m_backend = nullptr;
    TextDelivery *m_delivery = nullptr;

    SessionState m_state = SessionState::Disabled;
    QString m_partialText;
    QString m_finalText;
    int m_level = 0;
    int m_elapsedMs = 0;

    QString m_deliveryOutcome = QStringLiteral("None");
    QString m_deliveryDetail;
    DeliveryResult m_lastDelivery;

    UiError m_error;
    TargetTicket m_target;
    // 本会话开始时绑定的目标。Finalizing 期间下一次按下可能更新 m_target，
    // 旧 final 必须仍交付到旧目标，不能串到新窗口。
    TargetTicket m_sessionTarget;

    QTimer m_uiTimer;
    QTimer m_leaseTimer;
    QTimer m_finalizeTimer;
    // release 后的 G 观察窗；不是额外 tail，只是取消 pending end 的门限。
    QTimer m_resumeTimer;
    // start 已接受但迟迟没有 streaming 时，避免 Arming 挂到 300 s 墙钟上限。
    QTimer m_armingTimer;
    // Cancelling 的兜底：后端没回 idle 时也要放行下一次 begin。
    QTimer m_cancelTimer;

    // Finalizing/Cancelling 收到下一段按下后，等旧会话收尾或交付完成再开新会话。
    void settleAndMaybeRestart();
    void clearRestartPending();

    qint64 m_lastSeq = -1;
    QHash<int, QString> m_committedById;
    int m_endedSeq = 0;
    bool m_finished = false;
    // UI 已经请求后端启动、尚未 end/cancel。用于区分“首帧 idle 快照”和“会话真的结束”。
    bool m_sessionActive = false;
    // Cancelling 期间用户又按了 F8：等 idle 后直接开新会话，而不是把这次按键丢掉。
    bool m_restartPending = false;
    // Finalizing 里按下又松开：如果按住超过阈值，旧 final 后仍要启动这一段，
    // 用预开采集 ring 里的音频补一次 start→stop，不能把用户说的话丢掉。
    bool m_restartReleased = false;
    qint64 m_restartPressedMonoMs = 0;
    // 物理热键当前是否按住；Cancelling 里如果已经松开，就不能在 idle 后凭空开会话。
    bool m_keyDown = false;
    // Finalizing 期间是否预开采集（默认开）。关闭只用于 A/B 对比。
    bool m_prearmEnabled = true;
    // 一次交付请求已经发出、还没拿到结果；防止双击“重试”重复 commit。
    bool m_deliveryInFlight = false;

    // release 后 tail 内是否还允许取消收尾；只在 G 内为 true。
    bool m_tailGraceActive = false;
    // 普通 end 已经发出，tail 正在跑。
    bool m_endStarted = false;
    // 切分路径：旧段在 press_w 收尾，新段 rapid 接管。
    bool m_splitPending = false;
    bool m_splitReleased = false;
    qint64 m_splitPressedMonoMs = 0;
    // 当前会话是否是 rapid 新会话；短按丢弃只对它生效。
    bool m_rapidSession = false;
    // 切分回退：等旧 final 后仍要以 rapid(pre=0/tail=0) 开新段。
    bool m_rapidPendingStart = false;
    bool m_shortDiscard = false;
    qint64 m_releaseEventMonoMs = 0;
    qint64 m_sessionPressMonoMs = 0;
    qint64 m_currentPressMonoMs = 0;
    int m_resumeWindowMs = 0;

    // 旧会话切走后，它的 final 会在新会话进行中才到达；按槽位映射回旧 target。
    struct DeferredItem {
        TargetTicket target;
        QString text;
    };
    QHash<int, TargetTicket> m_deferredTargets;
    QVector<DeferredItem> m_deferredQueue;
    bool m_deferredDeliveryInFlight = false;
};

} // namespace voice::ui

#endif // VOICE_UI_VOICE_SESSION_CONTROLLER_H
