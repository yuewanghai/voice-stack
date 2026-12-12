#ifndef VOICE_UI_SESSION_TARGET_STATE_H
#define VOICE_UI_SESSION_TARGET_STATE_H

#include "ui_contract.h"

namespace voice::ui {

/**
 * SessionCore 的三个 target 生命周期：
 * - current：broker 最近一次按住/聚焦上报的目标；
 * - session：当前会话开始时冻结的目标，交付必须用它；
 * - previous：快速重按 overlap 时旧会话的目标，新 provisional 被丢弃后恢复。
 *
 * 把这三份状态放在一个对象里，避免“取消/焦点丢失/overlap 丢弃”各自改不同的
 * 成员，最后分不清某个 final 应该写到哪个窗口。
 */
class SessionTargetState {
public:
    void setCurrent(const TargetTicket &ticket) { m_current = ticket; }
    const TargetTicket &current() const { return m_current; }

    const TargetTicket &session() const { return m_session; }
    bool sessionSensitive() const { return m_session.sensitive; }

    /** 新会话开始：冻结 current；overlap 时保留旧 session 作为 previous。 */
    void beginSession(bool overlap);

    /** provisional 被丢弃：如果有 previous，恢复成当前会话目标。 */
    bool restorePreviousOnDiscard();

    /** 取消/焦点丢失：只让 current 失效，session 留给延迟 final 用。 */
    void invalidateCurrent() { m_current.invalidate(); }

    void clearPrevious() { m_previous = TargetTicket{}; }

    bool matchesCancel(const QString &ticketId) const;
    bool matchesFocus(const QString &ticketId, bool sessionActive) const;

private:
    TargetTicket m_current;
    TargetTicket m_session;
    TargetTicket m_previous;
};

} // namespace voice::ui

#endif // VOICE_UI_SESSION_TARGET_STATE_H
