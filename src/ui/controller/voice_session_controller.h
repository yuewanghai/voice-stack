#ifndef VOICE_UI_VOICE_SESSION_CONTROLLER_H
#define VOICE_UI_VOICE_SESSION_CONTROLLER_H

#include "text_delivery.h"
#include "ui_contract.h"
#include "voice_backend.h"

#include <QObject>
#include <QString>

#include <functional>

class QThread;

namespace voice::ui {

class SessionCore;
struct SessionUiState;
namespace broker { class TargetBrokerServer; }
class ThreadedTextDelivery;

/**
 * QML/GUI 线程侧代理。
 *
 * 真正的会话状态机在 SessionCore，可整体运行在控制线程。本类只做三件事：
 * 1. 把 QML invokable/按键事件投递到控制线程；
 * 2. 把 SessionCore 的 uiStateChanged 镜像成 QML 属性；
 * 3. 把交付事件转发给 QML。
 *
 * 它不持有会话状态，不跑定时器，不解析快照。这样 GUI 阻塞不会拖住
 * press→begin 的控制路径。
 */
class VoiceSessionController : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString partialText READ partialText NOTIFY partialChanged)
    Q_PROPERTY(QString finalText READ finalText NOTIFY finalTextChanged)
    Q_PROPERTY(qreal level READ level NOTIFY levelChanged)
    Q_PROPERTY(int elapsedMs READ elapsedMs NOTIFY elapsedChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY errorChanged)
    Q_PROPERTY(QString errorDetail READ errorDetail NOTIFY errorChanged)
    Q_PROPERTY(QString errorAction READ errorAction NOTIFY errorChanged)
    Q_PROPERTY(QString deliveryOutcome READ deliveryOutcome NOTIFY deliveryUpdated)
    Q_PROPERTY(QString deliveryDetail READ deliveryDetail NOTIFY deliveryUpdated)
    Q_PROPERTY(QString targetApp READ targetApp NOTIFY targetChanged)
    Q_PROPERTY(bool targetValid READ targetValid NOTIFY targetChanged)
    Q_PROPERTY(bool captureSuspended READ captureSuspended NOTIFY captureSuspendedChanged)

public:
    explicit VoiceSessionController(VoiceBackend *backend,
                                    TextDelivery *delivery,
                                    QObject *parent = nullptr);
    ~VoiceSessionController() override;

    /**
     * 启动独立控制线程，并把 SessionCore、VoiceBackend、交付适配器迁过去。
     * 必须在 initialize() 之前调用。默认不启动，测试可直接同步使用。
     */
    bool startControlThread();
    /** 在 startControlThread 前绑定 broker；press/release 将直接在控制线程进入 Core。 */
    void attachBrokerServer(broker::TargetBrokerServer *server);

    bool initialize();
    void shutdown();

    QString state() const { return stateName(m_state); }
    QString partialText() const { return m_partialText; }
    QString finalText() const { return m_finalText; }
    qreal level() const { return m_level; }
    int elapsedMs() const { return m_elapsedMs; }
    QString errorText() const { return m_error.userText; }
    QString errorDetail() const { return m_error.detail; }
    QString errorAction() const { return errorActionName(m_error.action); }
    QString deliveryOutcome() const { return m_deliveryOutcome; }
    QString deliveryDetail() const { return m_deliveryDetail; }
    QString targetApp() const { return m_target.appId; }
    bool targetValid() const { return m_target.isValid(); }
    bool captureSuspended() const { return m_captureSuspended; }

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
    void onCancelForTicket(const QString &ticketId);
    Q_INVOKABLE void onFocusOut();
    Q_INVOKABLE void onFocusOut(const QString &ticketId);
    Q_INVOKABLE void onBrokerDisconnected();
    Q_INVOKABLE void retryDelivery();
    Q_INVOKABLE void copyCurrentText();
    Q_INVOKABLE void dismissError();
    Q_INVOKABLE bool openSettings();
    Q_INVOKABLE void onHotkeyPressedForTest() { onHotkeyPressed(); }
    void setArmingTimeoutMs(int ms);
    void setPrearmEnabled(bool enabled);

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
    /** 一次性用户提示；不改变会话状态。 */
    void notice(const QString &text);
    void captureSuspendedChanged();

private:
    void applyCoreState(const SessionUiState &state);
    void applyVisualLevel(qreal level);
    void syncFromCore();
    bool isControlThreadRunning() const;
    void invokeOnCore(const std::function<void()> &fn);

    SessionCore *m_core = nullptr;
    ThreadedTextDelivery *m_deliveryAdapter = nullptr;
    QThread *m_thread = nullptr;
    VoiceBackend *m_backend = nullptr;
    TextDelivery *m_delivery = nullptr;
    broker::TargetBrokerServer *m_brokerServer = nullptr;

    SessionState m_state = SessionState::Disabled;
    QString m_partialText;
    QString m_finalText;
    qreal m_level = 0.0;
    int m_elapsedMs = 0;
    UiError m_error;
    QString m_deliveryOutcome = QStringLiteral("None");
    QString m_deliveryDetail;
    DeliveryResult m_lastDelivery;
    TargetTicket m_target;
    bool m_captureSuspended = false;
};

} // namespace voice::ui

#endif // VOICE_UI_VOICE_SESSION_CONTROLLER_H
