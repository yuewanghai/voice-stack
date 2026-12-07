#include "ui_contract.h"

namespace voice::ui {

QString stateName(SessionState state)
{
    switch (state) {
    case SessionState::Disabled:
        return QStringLiteral("Disabled");
    case SessionState::Idle:
        return QStringLiteral("Idle");
    case SessionState::Arming:
        return QStringLiteral("Arming");
    case SessionState::Recording:
        return QStringLiteral("Recording");
    case SessionState::Finalizing:
        return QStringLiteral("Finalizing");
    case SessionState::Cancelling:
        return QStringLiteral("Cancelling");
    case SessionState::Error:
        return QStringLiteral("Error");
    }
    return QStringLiteral("Disabled");
}

QString outcomeName(DeliveryOutcome outcome)
{
    switch (outcome) {
    case DeliveryOutcome::None:
        return QStringLiteral("None");
    case DeliveryOutcome::Inserted:
        return QStringLiteral("Inserted");
    case DeliveryOutcome::CopiedFallback:
        return QStringLiteral("CopiedFallback");
    case DeliveryOutcome::TargetUnavailable:
        return QStringLiteral("TargetUnavailable");
    case DeliveryOutcome::SensitiveBlocked:
        return QStringLiteral("SensitiveBlocked");
    case DeliveryOutcome::Unsupported:
        return QStringLiteral("Unsupported");
    case DeliveryOutcome::OutcomeUnknown:
        return QStringLiteral("OutcomeUnknown");
    }
    return QStringLiteral("None");
}

QString errorActionName(ErrorAction action)
{
    switch (action) {
    case ErrorAction::Retry:
        return QStringLiteral("Retry");
    case ErrorAction::OpenSettings:
        return QStringLiteral("OpenSettings");
    case ErrorAction::Dismiss:
        return QStringLiteral("Dismiss");
    case ErrorAction::Copy:
        return QStringLiteral("Copy");
    case ErrorAction::Check:
        return QStringLiteral("Check");
    case ErrorAction::None:
        return QStringLiteral("None");
    }
    return QStringLiteral("None");
}

QString errorUserText(int code)
{
    switch (code) {
    case 1006:
        return QStringLiteral("密钥失效，请检查 DASHSCOPE_API_KEY");
    case 1007:
        return QStringLiteral("网络中断，请重试");
    case 1008:
        return QStringLiteral("识别失败，请再说一次");
    case 1009:
        return QStringLiteral("没等到最终结果");
    case 1012:
        return QStringLiteral("连接确认超时");
    case 1013:
        return QStringLiteral("单次录音过长，请分段");
    case 1014:
        return QStringLiteral("麦克风连接中断");
    case 2001:
        return QStringLiteral("未找到麦克风，请检查系统输入设备");
    case 2002:
        return QStringLiteral("没有麦克风权限，请在系统设置中授权");
    default:
        return QStringLiteral("语音输入暂时不可用");
    }
}

ErrorAction actionForErrorCode(int code)
{
    switch (code) {
    case 1006:
    case 2001:
    case 2002:
        return ErrorAction::OpenSettings;
    case 1007:
    case 1008:
    case 1009:
    case 1012:
    case 1014:
    case 1003:
        return ErrorAction::Retry;
    case 1013:
        return ErrorAction::Dismiss;
    default:
        return ErrorAction::Dismiss;
    }
}

QString localErrorUserText(DeliveryOutcome outcome)
{
    switch (outcome) {
    case DeliveryOutcome::TargetUnavailable:
        return QStringLiteral("目标窗口已切换，文本没有插入");
    case DeliveryOutcome::SensitiveBlocked:
        return QStringLiteral("当前是密码/敏感输入框，已拒绝写入");
    case DeliveryOutcome::Unsupported:
        return QStringLiteral("当前应用不支持直接输入");
    case DeliveryOutcome::OutcomeUnknown:
        return QStringLiteral("无法确认是否插入，请检查");
    default:
        return QStringLiteral("文本没有插入");
    }
}

ErrorAction actionForOutcome(DeliveryOutcome outcome)
{
    switch (outcome) {
    case DeliveryOutcome::TargetUnavailable:
    case DeliveryOutcome::Unsupported:
        return ErrorAction::Copy;
    case DeliveryOutcome::SensitiveBlocked:
        return ErrorAction::Dismiss;
    case DeliveryOutcome::OutcomeUnknown:
        return ErrorAction::Check;
    default:
        return ErrorAction::Dismiss;
    }
}

} // namespace voice::ui
