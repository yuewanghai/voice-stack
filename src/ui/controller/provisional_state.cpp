#include "provisional_state.h"

namespace voice::ui {

void ProvisionalState::reset()
{
    m_active = false;
    m_hadVoice = false;
    m_onsetMs = -1;
    m_retryStartMonoMs = 0;
    m_releasePending = false;
    m_releaseMonoMs = 0;
}

void ProvisionalState::begin()
{
    reset();
    m_active = true;
}

void ProvisionalState::markVoice(int onsetMs)
{
    m_hadVoice = true;
    m_onsetMs = onsetMs;
}

void ProvisionalState::commit()
{
    m_active = false;
    m_retryStartMonoMs = 0;
}

void ProvisionalState::deactivate()
{
    m_active = false;
}

bool ProvisionalState::beginRetry(qint64 nowMonoMs)
{
    if (m_retryStartMonoMs != 0) {
        return false;
    }
    m_retryStartMonoMs = nowMonoMs;
    return true;
}

bool ProvisionalState::retryExpired(qint64 nowMonoMs, qint64 windowMs) const
{
    return m_retryStartMonoMs != 0 && nowMonoMs - m_retryStartMonoMs >= windowMs;
}

void ProvisionalState::clearRetry()
{
    m_retryStartMonoMs = 0;
}

void ProvisionalState::markReleasePending(qint64 monoMs)
{
    m_releasePending = true;
    m_releaseMonoMs = monoMs;
}

void ProvisionalState::clearReleasePending()
{
    m_releasePending = false;
    m_releaseMonoMs = 0;
}

} // namespace voice::ui
