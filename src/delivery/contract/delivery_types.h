/**
 * delivery_types.h — 文本交付的跨模块公共契约。
 *
 * 这个头文件只依赖 QtCore，不放 QML、胶囊、Fcitx5、AT-SPI、ASR 或 capture 类型。
 * UI、addon、平台后端、测试壳对“目标”“结果”“降级原因”使用同一套词。
 */
#ifndef VOICE_DELIVERY_TYPES_H
#define VOICE_DELIVERY_TYPES_H

#include <QDateTime>
#include <QString>

#include <functional>

namespace voice::delivery {

/** sink 在交付链里的职责；顺序由 core 统一排序，不依赖注册先后。 */
enum class SinkRole {
    Protocol,
    Atspi,
    Compositor,
    Clipboard,
};

inline QString sinkRoleName(SinkRole role)
{
    switch (role) {
    case SinkRole::Protocol:
        return QStringLiteral("Protocol");
    case SinkRole::Atspi:
        return QStringLiteral("Atspi");
    case SinkRole::Compositor:
        return QStringLiteral("Compositor");
    case SinkRole::Clipboard:
        return QStringLiteral("Clipboard");
    }
    return QStringLiteral("Unknown");
}

inline int sinkRolePriority(SinkRole role)
{
    switch (role) {
    case SinkRole::Protocol:
        return 0;
    case SinkRole::Atspi:
        return 1;
    case SinkRole::Compositor:
        return 2;
    case SinkRole::Clipboard:
        return 3;
    }
    return 99;
}

/** 一次交付的最终结果；只描述“发生了什么”，不包含 UI 文案。 */
enum class Outcome {
    None,
    Inserted,
    CopiedFallback,
    TargetUnavailable,
    SensitiveBlocked,
    Unsupported,
    OutcomeUnknown,
    ClipboardUnavailable,
};

inline QString outcomeName(Outcome outcome)
{
    switch (outcome) {
    case Outcome::None:
        return QStringLiteral("None");
    case Outcome::Inserted:
        return QStringLiteral("Inserted");
    case Outcome::CopiedFallback:
        return QStringLiteral("CopiedFallback");
    case Outcome::TargetUnavailable:
        return QStringLiteral("TargetUnavailable");
    case Outcome::SensitiveBlocked:
        return QStringLiteral("SensitiveBlocked");
    case Outcome::Unsupported:
        return QStringLiteral("Unsupported");
    case Outcome::OutcomeUnknown:
        return QStringLiteral("OutcomeUnknown");
    case Outcome::ClipboardUnavailable:
        return QStringLiteral("ClipboardUnavailable");
    }
    return QStringLiteral("Unknown");
}

struct Result {
    Outcome outcome = Outcome::None;
    QString detail;
    QString text;
    bool retryable = false;
    bool autoCopyAllowed = false;
};

/**
 * 按下瞬间捕获的目标租约。
 *
 * 松键后不再追新焦点；焦点切走只 markStale，不取消 ASR。final 时由 router
 * 根据 state 决定是否还能走协议插入，还是直接降级到剪贴板。
 */
struct TargetLease {
    enum class State {
        Valid,
        Stale,
        Expired,
        Invalid,
    };

    QString leaseId;
    QString appId;
    QString windowId;
    qint64 pid = 0;
    QString accessibleId;
    quint64 focusEpoch = 0;
    bool sensitive = false;
    bool editable = true;
    QString pasteProfile;

    QDateTime capturedAt;
    QDateTime expiresAt;
    bool stale = false;

    bool hasId() const { return !leaseId.isEmpty(); }

    State stateAt(const QDateTime &now = QDateTime::currentDateTimeUtc()) const
    {
        if (!hasId()) {
            return State::Invalid;
        }
        if (expiresAt.isValid() && expiresAt <= now) {
            return State::Expired;
        }
        if (stale) {
            return State::Stale;
        }
        return State::Valid;
    }

    bool isUsable(const QDateTime &now = QDateTime::currentDateTimeUtc()) const
    {
        return stateAt(now) == State::Valid;
    }

    void markStale() { stale = true; }

    void invalidate()
    {
        leaseId.clear();
        appId.clear();
        windowId.clear();
        pid = 0;
        accessibleId.clear();
        focusEpoch = 0;
        sensitive = false;
        editable = true;
        pasteProfile.clear();
        capturedAt = {};
        expiresAt = {};
        stale = false;
    }
};

/** 一次 sink 尝试的回调；必须且只能调用一次。 */
using DeliveryCallback = std::function<void(const Result &)>;

/**
 * 交付后端接口。
 *
 * 实现可以在内部异步，但必须在 timeoutMs() 内回调一次；超时由 core 兜底。
 * 所有方法都应在 router 所属线程调用，不要求线程安全。
 */
class DeliverySink {
public:
    virtual ~DeliverySink() = default;

    virtual SinkRole role() const = 0;
    virtual QString name() const = 0;
    virtual bool isAvailable() const = 0;

    /** 目标失效/过期后是否还能写；剪贴板为 false。 */
    virtual bool requiresLiveTarget() const { return true; }

    /** 只读框是否还能写；剪贴板为 false。 */
    virtual bool requiresEditableTarget() const { return true; }

    /** 0 表示 core 不额外计时，由 sink 自己保证回调。 */
    virtual int timeoutMs() const { return 800; }

    /** sink 超时后 core 应 treat 成什么结果；协议类必须是 OutcomeUnknown。 */
    virtual Outcome timeoutOutcome() const { return Outcome::OutcomeUnknown; }

    virtual void deliver(const QString &text,
                         const TargetLease &lease,
                         DeliveryCallback callback) = 0;
};

/** 路由策略；默认值对应“确定失败才降级，模糊失败只复制不重写”。 */
struct RouterPolicy {
    bool autoCopyOnTargetUnavailable = true;
    bool autoCopyOnUnsupported = true;
    bool stopOnOutcomeUnknown = true;
    bool allowClipboardForSensitive = false;
};

/**
 * 当前会话目标租约的持有者。
 *
 * 只做状态保存与 stale 标记，不查焦点、不碰 Fcitx5。这样 SessionCore 可以在
 * 收到 focus_out 时只标 stale，而不是直接取消 ASR。
 */
class TargetLeaseStore {
public:
    void set(const TargetLease &lease) { m_lease = lease; }
    TargetLease current() const { return m_lease; }

    bool markFocusOut(const QString &leaseId)
    {
        if (m_lease.leaseId != leaseId || m_lease.leaseId.isEmpty()) {
            return false;
        }
        m_lease.markStale();
        return true;
    }

    void clear() { m_lease.invalidate(); }
    bool isEmpty() const { return m_lease.leaseId.isEmpty(); }

private:
    TargetLease m_lease;
};

} // namespace voice::delivery

#endif // VOICE_DELIVERY_TYPES_H
