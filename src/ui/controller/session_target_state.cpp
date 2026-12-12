#include "session_target_state.h"

namespace voice::ui {

void SessionTargetState::beginSession(bool overlap)
{
    m_previous = overlap ? m_session : TargetTicket{};
    m_session = m_current;
}

bool SessionTargetState::restorePreviousOnDiscard()
{
    if (!m_previous.isValid()) {
        return false;
    }
    m_session = m_previous;
    m_previous = TargetTicket{};
    return true;
}

bool SessionTargetState::matchesCancel(const QString &ticketId) const
{
    return !ticketId.isEmpty()
           && (ticketId == m_session.ticketId || ticketId == m_current.ticketId);
}

bool SessionTargetState::matchesFocus(const QString &ticketId, bool sessionActive) const
{
    if (ticketId.isEmpty()) {
        return true;
    }
    return (sessionActive && m_session.ticketId == ticketId)
           || m_current.ticketId == ticketId;
}

} // namespace voice::ui
