#ifndef VOICE_UI_SESSION_CORE_H
#define VOICE_UI_SESSION_CORE_H

#include "session_snapshot.h"
#include "provisional_state.h"
#include "session_target_state.h"
#include "text_delivery.h"
#include "ui_contract.h"
#include "voice_backend.h"

#include <QHash>
#include <QMetaType>
#include <QObject>
#include <QTimer>
#include <QVector>
#include <memory>

namespace voice::ui {

class OrderedDeliveryQueue;

/**
 * 一个会话的完整 UI 状态快照。
 *
 * 这是控制线程 → GUI 线程唯一的状态出口。Controller 只做镜像，
 * 不直接读 SessionCore 的成员，避免跨线程读到半更新状态。
 */
struct SessionUiState {
    SessionState sessionState = SessionState::Disabled;
    QString state;
    QString partialText;
    QString finalText;
    int level = 0;
    int elapsedMs = 0;
    UiError error;
    QString errorAction;
    QString deliveryOutcome = QStringLiteral("None");
    QString deliveryDetail;
    DeliveryResult lastDelivery;
    TargetTicket target;
    QString targetApp;
    bool targetValid = false;
};

/**
 * 唯一持有 session 状态的对象。
 *
 * 它不碰 Qt 控件，不直接调 C ABI；ASR/capture 由 VoiceBackend 实现，
 * 文本交付由 TextDelivery 实现。它可以整体 moveToThread，内部定时器都是
 * 它的子对象，随对象一起迁移。
 */
class SessionCore : public QObject {
    Q_OBJECT

public:
    explicit SessionCore(VoiceBackend *backend,
                         TextDelivery *delivery,
                         QObject *parent = nullptr);
    ~SessionCore() override;

    bool initialize();
    void shutdown();
    void setDelivery(TextDelivery *delivery) { m_delivery = delivery; }

    SessionUiState uiState() const;

    SessionState sessionState() const { return m_state; }
    TargetTicket targetTicket() const { return m_targets.current(); }
    DeliveryResult lastDelivery() const { return m_lastDelivery; }

    void setTargetTicket(const TargetTicket &ticket);
    void setMockTarget(const QString &appId, bool sensitive, int ttlMs = 60000);

public slots:
    void onHotkeyPressed();
    void onHotkeyPressedAt(quint64 eventMonoMs);
    void onHotkeyReleased();
    void onHotkeyReleasedAt(quint64 eventMonoMs);
    void onCancel();
    void onFocusOut();
    void onFocusOut(const QString &ticketId);
    /** Esc 取消：只接受当前会话/当前 target 的 ticket，避免旧取消误杀新会话。 */
    void onCancelForTicket(const QString &ticketId);
    void onBrokerDisconnected();
    void retryDelivery();
    void copyCurrentText();
    void dismissError();
    void setArmingTimeoutMs(int ms);
    void setPrearmEnabled(bool enabled) { m_prearmEnabled = enabled; }

signals:
    void uiStateChanged(const SessionUiState &state);
    void deliveryEvent(const QString &outcome, const QString &detail);
    /** 非会话错误的一次性提示；不改变状态机，例如敏感输入框跳过录音。 */
    void notice(const QString &text);
    /** 独立电平通道：约 60 Hz，只带一个 qreal，不混入文本快照。 */
    void levelVisualChanged(qreal level);

private slots:
    void onSnapshotJson(const QString &json);
    void onBackendError(int code, const QString &detail);
    void onUiTick();
    void onLeaseTick();
    void onFinalizeTimeout();
    void onArmingTimeout();
    void onCancelTimeout();
    void onLevelTick();
    void onProvisionalTick();

private:
    void setState(SessionState state);
    void clearSessionText();
    bool rejectUnusableTarget();
    void clearError();
    void setError(int code, const QString &userText, const QString &detail, ErrorAction action);
    void failSession(int code, const QString &userText, const QString &detail, ErrorAction action);
    void beginCancelTransition(const QString &outcome = QStringLiteral("cancelled"));
    void cancelForFocusLoss();
    void resetTimingState();
    void finishCancel();
    void startSession(bool overlap = false);
    void beginSplit(qint64 eventMonoMs);
    void discardRapidSession();
    bool commitProvisionalIfNeeded();
    void discardProvisionalSession();
    void applySnapshot(const SnapshotFrame &frame);
    void finishSession();
    /// 每个会话必须有且只有一个终局事件；`outcome` 说明是怎么结束的。
    /// 取消 / 失败 / 丢弃这些路径以前不产 `session_end`，日志里会话会凭空消失。
    void emitSessionTerminal(const QString &outcome);
    QJsonObject buildSessionSummary() const;
    void deliverFinal(quint64 seq);
    void handleDelivery(quint64 seq, const DeliveryResult &result);
    void resolveOpenSessions();
    quint64 foregroundFinalSeq() const;
    void onOrderedDeferredFinal(int slot, const QString &text);
    void clearDeferred();
    void invalidateTarget();
    void publishUiState();

    VoiceBackend *m_backend = nullptr;
    TextDelivery *m_delivery = nullptr;

    SessionState m_state = SessionState::Disabled;
    QString m_partialText;
    QString m_finalText;
    int m_level = 0;
    qreal m_visualLevel = 0.0;
    qreal m_lastEmittedLevel = -1.0;
    int m_elapsedMs = 0;

    QString m_deliveryOutcome = QStringLiteral("None");
    QString m_deliveryDetail;
    DeliveryResult m_lastDelivery;

    UiError m_error;
    SessionTargetState m_targets;

    QTimer m_uiTimer;
    QTimer m_levelTimer;
    QTimer m_leaseTimer;
    QTimer m_finalizeTimer;
    QTimer m_splitWaitTimer;
    QTimer m_armingTimer;
    QTimer m_cancelTimer;
    // provisional 能量门：按下后等第一个有效能量帧，检测到才 dispatch(run-task)。
    QTimer m_provisionalTimer;

    void settleAndMaybeRestart();
    void clearRestartPending();

    enum class PendingStart {
        None,
        AfterCancel,
        AfterFinal,
        SplitWaitSlot,
        AfterError,
    };

    SnapshotTextAccumulator m_snapshotText;
    QString m_sentenceSeparator = QStringLiteral("newline");
    bool m_finished = false;
    /// 本会话是否已经发过终局事件（session_end）。与 m_finished 分开：
    /// 丢弃/取消路径先收口终局，后到的 tail 交付只补一条 session_tail。
    bool m_terminalEmitted = false;
    bool m_sessionActive = false;
    PendingStart m_pendingStart = PendingStart::None;
    bool m_pendingReleased = false;
    bool m_keyDown = false;
    bool m_prearmEnabled = true;
    bool m_deliveryInFlight = false;
    bool m_endStarted = false;
    bool m_rapidSession = false;
    bool m_shortDiscard = false;
    // 快速重按第二段的精确 pre-roll（press-release）；0 表示从 press 开始。
    int m_splitPrerollMs = 0;
    qint64 m_releaseEventMonoMs = 0;
    qint64 m_sessionPressMonoMs = 0;
    qint64 m_currentPressMonoMs = 0;
    quint64 m_deliverySeq = 0;
    QHash<int, quint64> m_slotSessionSeq;

    // route_back 后真正拥有 final 的旧会话。sid 不随“当前探针会话号”回退：
    // 新会话号已经 resolve，旧段的文本和队列槽位仍属于旧 sid。只允许提交一次。
    struct FinalOwner {
        quint64 sid = 0;
        int slot = -1;
        bool active = false;
        bool submitted = false;
    };
    FinalOwner m_finalOwner;

    // provisional 的 active/onset/1003 重试/松手待提交状态集中在独立对象里。
    ProvisionalState m_provisionalState;

    // 结构化探针：只记录状态迁移与计数，不记录音频/文本正文。
    quint64 m_probeSessionSeq = 0;
    quint64 m_probeSessionId = 0;
    quint64 m_probePressCount = 0;
    quint64 m_probeReleaseCount = 0;
    // 尚未被松键配对的按下数（0/1），以及取消/失焦等“addon 按设计不发 release”
    // 路径的隐式配对累计。pairing_warn 只看前者，不用两个累计总数相减。
    quint64 m_probeUnpairedPress = 0;
    quint64 m_probeImplicitReleases = 0;
    quint64 m_probeDiscardCount = 0;
    quint64 m_probeDeferredDropCount = 0;
    quint64 m_probeError1003Count = 0;
    qint64 m_probeLastPressMonoMs = 0;
    qint64 m_probeLastReleaseMonoMs = 0;
    // 单会话的分段计时。全部基于 monotonic，只用于 trace，不参与状态机。
    qint64 m_traceFirstPartialMonoMs = 0;
    qint64 m_traceFirstStreamingMonoMs = 0;
    qint64 m_traceDeliverySentMonoMs = 0;
    int m_tracePartialUpdates = 0;

    std::unique_ptr<OrderedDeliveryQueue> m_ordered;
    bool m_shutdown = false;
};

} // namespace voice::ui

Q_DECLARE_METATYPE(voice::ui::SessionUiState)

#endif // VOICE_UI_SESSION_CORE_H
