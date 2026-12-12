#ifndef VOICE_UI_PROVISIONAL_STATE_H
#define VOICE_UI_PROVISIONAL_STATE_H

#include <QtGlobal>

namespace voice::ui {

/**
 * provisional 会话的状态不变量。
 *
 * SessionCore 仍然负责“什么时候调用后端”，但“provisional 是否还在等能量、
 * 是否已经看到有效 onset、1003 重试从什么时候开始、松手是否在等提交”这些
 * 状态集中在这里。这样这些字段不会在多个回调里被零散地赋值，也便于单独
 * 覆盖“按一下、松手、重试、提交”的组合。
 */
class ProvisionalState {
public:
    void reset();
    void begin();

    bool active() const { return m_active; }
    bool hadVoice() const { return m_hadVoice; }
    int onsetMs() const { return m_onsetMs; }

    /** 第一个有效能量帧；不改变 active，active 由 begin() 建立。 */
    void markVoice(int onsetMs);

    /** 提交成功或放弃本轮：退出 provisional，并清掉重试起点。 */
    void commit();
    /** 仅退出 provisional，保留其他字段；调用方随后自行清理。 */
    void deactivate();

    /** 1003 重试：第一次调用记录起点，重复调用不推进。 */
    bool beginRetry(qint64 nowMonoMs);
    qint64 retryStartMonoMs() const { return m_retryStartMonoMs; }
    bool retryExpired(qint64 nowMonoMs, qint64 windowMs) const;
    void clearRetry();

    /** release 时 commit 仍忙：记住物理松手时刻，提交成功后补走收尾。 */
    void markReleasePending(qint64 monoMs);
    bool releasePending() const { return m_releasePending; }
    qint64 releaseMonoMs() const { return m_releaseMonoMs; }
    void clearReleasePending();

private:
    bool m_active = false;
    bool m_hadVoice = false;
    int m_onsetMs = -1;
    qint64 m_retryStartMonoMs = 0;
    bool m_releasePending = false;
    qint64 m_releaseMonoMs = 0;
};

} // namespace voice::ui

#endif // VOICE_UI_PROVISIONAL_STATE_H
