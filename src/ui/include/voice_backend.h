#ifndef VOICE_UI_VOICE_BACKEND_H
#define VOICE_UI_VOICE_BACKEND_H

#include <QJsonObject>
#include <QObject>
#include <QString>

namespace voice::ui {

/**
 * Controller 看到的音频/ASR 后端。
 *
 * 真实实现负责 qwen_capture + qwen_asr；MockBackend 只产生与真实快照同形的 JSON。
 * 所有方法都在 UI 线程调用；快照通过 snapshotObject/snapshotJson 信号异步投递。
 * 真实后端已在快照回调里解析过一次，因此直接投递 QJsonObject，避免 UI 线程重复解析。
 */
class VoiceBackend : public QObject {
    Q_OBJECT
public:
    explicit VoiceBackend(QObject *parent = nullptr) : QObject(parent) {}
    ~VoiceBackend() override = default;

    virtual bool initialize(QString *error) = 0;
    virtual void shutdown() = 0;

    /** capture_begin 成功后再 dispatch(start)；失败时实现方负责回滚 capture。 */
    virtual int beginSession() = 0;
    /**
     * 快速重按专用：新会话 pre-roll/tail 都取 0，按 release/press 截断。
     * 默认退回普通 begin，不支持 per-session trim 的后端仍可工作。
     */
    virtual int beginSessionRapid() { return beginSession(); }
    /**
     * 快速重按第二段：显式指定 pre-roll 毫秒数，切点由 release/press 事件决定。
     * 默认退回 beginSessionRapid()，不支持精确 pre-roll 的后端仍可工作。
     */
    /**
     * 上一次收尾真正 flush 的终点到当前写位置的毫秒数。
     * 旧段已经在 tail 窗口内提前结束时，新段要用这个边界，不能退回 release。
     */
    virtual int lastEndPrerollMs() const { return 0; }

    virtual int beginSessionRapidAt(int prerollMs) {
        Q_UNUSED(prerollMs);
        return beginSessionRapid();
    }
    /**
     * 预开采集但不启动 ASR 任务：用于 Finalizing 期间第二次按下。
     * 音频先留在 capture ring，等旧会话收尾后再 dispatch(start)。
     * 默认空实现，Mock/真实后端可覆盖。
     */
    virtual int prearmSession() { return 0; }
    /** 放弃预开采集（按下后又松开、旧会话失败等）。默认空实现。 */
    virtual void discardPrearm() {}

    /**
     * 按下后的 provisional 阶段：只准备采集/WS，不 dispatch(run-task)。
     * 默认退回 beginSession()，让旧后端保持“按下即开始”的语义。
     */
    virtual bool supportsProvisional() const { return false; }
    virtual int beginProvisional() { return beginSession(); }
    /**
     * 快速重按第二段的 provisional：按 release/press 的精确 pre-roll 开采集，
     * 等第一个有效语音帧再提交。默认退回 beginProvisional()。
     */
    virtual int beginProvisionalAt(int prerollMs) {
        Q_UNUSED(prerollMs);
        return beginProvisional();
    }
    /**
     * 首个有效能量帧出现后提交：后端应先把读指针裁到能量起点，再 dispatch(start)。
     * 默认无操作；旧后端在 beginProvisional 时已经启动任务，不需要补提交。
     */
    virtual int commitProvisional() { return 0; }
    /**
     * 丢弃 provisional（整个按压窗口没有有效能量）。默认按 discardActive() 处理。
     * 实现方不得在这里 dispatch(stop) 一个从未启动的任务。
     */
    virtual void discardProvisional() { discardActive(); }
    /** 本轮 provisional 首个能量帧距起点的毫秒数；未命中返回 -1。默认 -1。 */
    virtual int provisionalVoiceOnsetMs() const { return -1; }
    /** 必须先 capture_end，再 dispatch(stop)。 */
    virtual int endAndStop() = 0;
    /**
     * 按指定 tail 收尾。Controller 在 release 后先等 G，再用 tail-G 收尾，
     * 保证“release -> 正常结束”总时长仍是 tail。
     * 默认退回 endAndStop()，不支持 per-session tail 的后端仍可工作。
     */
    virtual int endAndStopWithTail(int tailMs) { Q_UNUSED(tailMs); return endAndStop(); }
    /**
     * 切分窗口：下一次 press 已发生，旧段必须在 press 点收尾，不能再等满 tail。
     * 默认退回 endAndStop()。
     */
    virtual int endAndStopNow() { return endAndStop(); }
    /** 丢弃当前 rapid 会话，不交付文本。默认 cancel。 */
    virtual int discardActive() { return cancel(); }
    /** 普通 tail 长度（ms），Controller 用它计算 tail-G。 */
    virtual int tailMs() const { return 256; }
    /**
     * 采集收尾线程是否还在跑。自适应 tail 可能早于 tailMs 结束，
     * Controller 不能只按配置上限判断“旧段是否还能接管”。
     */
    virtual bool isEnding() const { return false; }
    virtual int cancel() = 0;
    virtual int lease() = 0;

    virtual QString statsJson() const { return QStringLiteral("{}"); }

    /**
     * 最近一次音频输入的 0–10 电平。生产者只保留最新值，消费者按自己的
     * 刷新节奏读取；不经过快照/文本链路。默认 0。
     */
    virtual int level() const { return 0; }

    /**
     * 双句柄热备：旧会话收尾未完成时，是否允许直接启动下一段。
     * 默认 false，保持单句柄的排队语义；真实双 ASR 后端返回 true。
     */
    virtual bool canStartOverlap() const { return false; }
    /** 当前接收 PCM 的槽位；Controller 用它把旧 final 映射回旧 target。 */
    virtual int activeSlot() const { return -1; }

signals:
    /** 真实后端路径：快照已在后端解析，Controller 不再重复解析。 */
    void snapshotObject(const QJsonObject &root);
    /** Mock/兼容路径：仍以 JSON 投递。 */
    void snapshotJson(const QString &json);
    void backendError(int code, const QString &detail);
    /** 旧句柄的 final 在新会话开始后才到达；Controller 用旧 target 单独交付。 */
    void deferredFinal(int slot, const QString &text);
    /** 真实采集流被隐私策略挂起/恢复；托盘据此区分“待机”和“已暂停”。 */
    void captureSuspendedChanged(bool suspended);
};

} // namespace voice::ui

#endif // VOICE_UI_VOICE_BACKEND_H
