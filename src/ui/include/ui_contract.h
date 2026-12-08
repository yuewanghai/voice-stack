/**
 * ui_contract.h — 5.0 UI 与 Fcitx5/文本交付之间的最小公共契约。
 *
 * 这份头文件只放跨进程/跨模块需要共享的类型，不放 Qt 控件，也不放 ASR/capture ABI。
 * 目标：UI、Fcitx5 addon、测试壳对“目标”“交付结果”“会话状态”使用同一套词。
 */
#ifndef VOICE_UI_CONTRACT_H
#define VOICE_UI_CONTRACT_H

#include <QDateTime>
#include <QString>

namespace voice::ui {

/** UI 会话状态；与 ASR 五态不是同一套状态，UI 另有 Disabled 与本地错误。 */
enum class SessionState {
    Disabled,
    Idle,
    Arming,
    Recording,
    Finalizing,
    // 已向后端发 cancel、还没收到 idle：这期间不允许 begin，避免旧任务未收尾就撞 1003。
    Cancelling,
    Error,
};

QString stateName(SessionState state);

/** 文本交付结果；UI 只认这些结果，不直接读 sink 的内部错误。 */
enum class DeliveryOutcome {
    None,
    Inserted,
    CopiedFallback,
    TargetUnavailable,
    SensitiveBlocked,
    Unsupported,
    OutcomeUnknown,
};

QString outcomeName(DeliveryOutcome outcome);

/** 错误卡片的主动作。 */
enum class ErrorAction {
    None,
    Retry,
    OpenSettings,
    Dismiss,
    Copy,
    Check,
};

QString errorActionName(ErrorAction action);

/**
 * 会话开始时由 Fcitx5 addon 捕获的目标租约。
 *
 * ticketId 必须是一次性的；expiresAt 无效表示不设 TTL，由调用方按会话生命周期作废。
 * sensitive 为 true 时，任何 sink 都不得自动写入或自动复制。
 */
struct TargetTicket {
    QString ticketId;
    QString appId;
    qint64 pid = 0;
    QString windowId;
    quint64 focusEpoch = 0;
    bool sensitive = false;
    QDateTime createdAt;
    QDateTime expiresAt;

    bool isValid() const
    {
        if (ticketId.isEmpty()) {
            return false;
        }
        if (expiresAt.isValid() && expiresAt <= QDateTime::currentDateTimeUtc()) {
            return false;
        }
        return true;
    }

    void invalidate()
    {
        ticketId.clear();
        appId.clear();
        pid = 0;
        windowId.clear();
        focusEpoch = 0;
        sensitive = false;
        createdAt = {};
        expiresAt = {};
    }
};

/** 一次交付的结果；text 是本次交付的最终文本，便于 UI 保留/复制。 */
struct DeliveryResult {
    DeliveryOutcome outcome = DeliveryOutcome::None;
    QString detail;
    QString text;
    bool retryable = false;
    bool autoCopyAllowed = false;
};

/** 用户可见错误；code 只进详情/日志，不直接显示。 */
struct UiError {
    int code = 0;
    QString userText;
    QString detail;
    ErrorAction action = ErrorAction::None;
};

/** ASR/capture 错误码到用户文案的映射；未知码返回通用文案。 */
QString errorUserText(int code);
ErrorAction actionForErrorCode(int code);

/** UI 本地错误码，避开 ASR 1xxx / capture 2xxx。 */
constexpr int UI_ERR_TARGET_LOST = 3001;
constexpr int UI_ERR_TARGET_SENSITIVE = 3002;
constexpr int UI_ERR_TARGET_UNSUPPORTED = 3003;
constexpr int UI_ERR_DELIVERY_UNKNOWN = 3004;
constexpr int UI_ERR_FINALIZE_TIMEOUT = 3005;

QString localErrorUserText(DeliveryOutcome outcome);
ErrorAction actionForOutcome(DeliveryOutcome outcome);

} // namespace voice::ui

#endif // VOICE_UI_CONTRACT_H
