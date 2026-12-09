#include "asr_capture_backend.h"

#include <QByteArray>
#include <QDateTime>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QVariant>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThread>
#include <QJsonParseError>
#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <QMetaObject>
#include <QString>
#include <QDebug>

namespace voice::ui {

namespace {

QJsonObject readJsonEnv(const char *name)
{
    const QByteArray raw = qgetenv(name);
    if (raw.isEmpty()) {
        return {};
    }
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return {};
    }
    return doc.object();
}

QByteArray compact(const QJsonObject &obj)
{
    return QJsonDocument(obj).toJson(QJsonDocument::Compact);
}

QByteArray startCommand(quint64 sessionId)
{
    QJsonObject task;
    task.insert(QStringLiteral("name"), QStringLiteral("ui-session"));

    QJsonObject cmd;
    cmd.insert(QStringLiteral("cmd"), QStringLiteral("start"));
    cmd.insert(QStringLiteral("task"), task);
    cmd.insert(QStringLiteral("session_id"), static_cast<double>(sessionId));
    cmd.insert(QStringLiteral("lease_ms"), 3000);
    return compact(cmd);
}

QByteArray simpleCommand(const char *name)
{
    QJsonObject cmd;
    cmd.insert(QStringLiteral("cmd"), QString::fromLatin1(name));
    return compact(cmd);
}

// 与设置页共用 ~/.config/voice-stack/settings.json；缺失时默认开启实时采集，
// 保持既有用户的首字体验，同时在设置页明确告知隐私边界。
bool readRealtimeCaptureSetting()
{
    const QString root = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
    const QString path = (root.isEmpty() ? QDir::homePath() + QStringLiteral("/.config") : root)
                         + QStringLiteral("/voice-stack/settings.json");
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return true;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject())
        return true;
    return doc.object().value(QStringLiteral("realtime_capture")).toBool(true);
}

bool probeEnabled()
{
    static const bool enabled = []() {
        const QByteArray raw = qgetenv("VOICE_STACK_PROBE");
        return raw.isEmpty() || (raw != "0" && raw.toLower() != "false");
    }();
    return enabled;
}

void probeEvent(const QJsonObject &event)
{
    if (!probeEnabled())
        return;
    qInfo().noquote() << (QStringLiteral("voice-probe: ")
                          + QString::fromUtf8(
                                QJsonDocument(event).toJson(QJsonDocument::Compact)));
}

QString commandName(const QByteArray &cmd)
{
    const QJsonDocument doc = QJsonDocument::fromJson(cmd);
    if (!doc.isObject())
        return QStringLiteral("?");
    return doc.object().value(QStringLiteral("cmd")).toString(QStringLiteral("?"));
}

} // namespace

AsrCaptureBackend::AsrCaptureBackend(QObject *parent)
    : VoiceBackend(parent)
{
    for (int slot = 0; slot < kSlotCount; ++slot) {
        m_ctx[slot] = HandleCtx{this, slot};
    }
    m_captureEndTimer.setParent(this);
    m_captureEndTimer.setInterval(10);
    m_captureEndTimer.setSingleShot(false);
    connect(&m_captureEndTimer, &QTimer::timeout, this, &AsrCaptureBackend::onCaptureEndPoll);
    m_idlePolicyTimer.setParent(this);
    m_idlePolicyTimer.setInterval(250);
    m_idlePolicyTimer.setSingleShot(false);
    connect(&m_idlePolicyTimer, &QTimer::timeout, this,
            &AsrCaptureBackend::applyIdleCapturePolicy);
}

AsrCaptureBackend::~AsrCaptureBackend()
{
    shutdown();
}

bool AsrCaptureBackend::initialize(QString *error)
{
    if (qwen_asr_abi_version() != QWEN_ASR_ABI_VERSION) {
        if (error) {
            *error = QStringLiteral("ASR ABI 不匹配：runtime=%1 expected=%2")
                         .arg(qwen_asr_abi_version())
                         .arg(QWEN_ASR_ABI_VERSION);
        }
        return false;
    }
    if (qwen_capture_abi_version() != QWEN_CAPTURE_ABI_VERSION) {
        if (error) {
            *error = QStringLiteral("capture ABI 不匹配：runtime=%1 expected=%2")
                         .arg(qwen_capture_abi_version())
                         .arg(QWEN_CAPTURE_ABI_VERSION);
        }
        return false;
    }

    // 产品只暴露唯一内置模型，Endpoint 固定为官方地址；不再读取
    // QWEN_ASR_CFG/QWEN_ASR_ENDPOINT，避免 UI 之外出现第二套配置面。
    QJsonObject asrConfig;
    asrConfig.insert(QStringLiteral("api_key"),
                     QString::fromUtf8(qgetenv("DASHSCOPE_API_KEY")));
    asrConfig.insert(QStringLiteral("endpoint"),
                     QStringLiteral("wss://dashscope.aliyuncs.com/api-ws/v1/inference"));
    // 显式 prewarm 需要会话层配置允许；只作用于备用句柄的握手，不影响主任务。
    asrConfig.insert(QStringLiteral("prewarm_connection"), true);
    QJsonObject captureConfig = readJsonEnv("QWEN_CAPTURE_CFG");
    if (!captureConfig.isEmpty() && captureConfig.contains("tail_ms")) {
        m_tailMs = captureConfig.value("tail_ms").toInt(256);
    }
    if (captureConfig.isEmpty()) {
        // 8 s 必须覆盖“旧 final + commit + 下一段 run-task”的最坏窗口；
        // 仅 1024 ms 会在预开麦等待时触发 capture 的 1014 自止损。
        captureConfig.insert(QStringLiteral("ring_ms"), 8192);
        captureConfig.insert(QStringLiteral("preroll_ms"), 256);
    }

    const QByteArray asrBytes = compact(asrConfig);
    const QByteArray captureBytes = compact(captureConfig);

    for (int slot = 0; slot < kSlotCount; ++slot) {
        int rc = qwen_asr_create(asrBytes.constData(), &AsrCaptureBackend::snapshotCallback,
                                 &AsrCaptureBackend::logCallback, &m_ctx[slot], &m_asr[slot]);
        if (rc != 0 || !m_asr[slot]) {
            if (error) {
                *error = QStringLiteral("qwen_asr_create[%1] failed rc=%2").arg(slot).arg(rc);
            }
            for (int i = 0; i < slot; ++i) {
                qwen_asr_destroy(m_asr[i]);
                m_asr[i] = nullptr;
            }
            return false;
        }
    }

    int rc = qwen_capture_create(captureBytes.constData(), &m_capture);
    if (rc != 0 || !m_capture) {
        if (error) {
            *error = QStringLiteral("qwen_capture_create failed rc=%1").arg(rc);
        }
        for (int i = 0; i < kSlotCount; ++i) {
            qwen_asr_destroy(m_asr[i]);
            m_asr[i] = nullptr;
        }
        return false;
    }

    rc = qwen_capture_bind(m_capture, m_asr[m_activeSlot]);
    if (rc != 0) {
        if (error) {
            *error = QStringLiteral("qwen_capture_bind failed rc=%1").arg(rc);
        }
        qwen_capture_destroy(m_capture);
        m_capture = nullptr;
        for (int i = 0; i < kSlotCount; ++i) {
            qwen_asr_destroy(m_asr[i]);
            m_asr[i] = nullptr;
        }
        return false;
    }

    m_realtimeCapture = readRealtimeCaptureSetting();
    installLockWatcher();

    // 其余槽位先握手，不 run-task；是否可切换由 stats 的 prewarm_ready 决定。
    // 锁屏启动时不做 ASR 预连接：虽然不碰麦克风，但也没有必要在锁屏态建立云端会话。
    if (!m_privacyLocked)
        prewarmIdleSlots();
    qInfo("voice-ui: realtime capture %s (idle keep 1000ms)",
          m_realtimeCapture ? "on" : "off");
    return true;
}

void AsrCaptureBackend::shutdown()
{
    m_captureEndTimer.stop();
    m_idlePolicyTimer.stop();
    if (m_capture) {
        qwen_capture_end(m_capture);
        qwen_capture_destroy(m_capture);
        m_capture = nullptr;
    }
    m_captureEnding = false;
    m_endStopPending = false;
    m_endSlot = -1;
    const QByteArray cancel = simpleCommand("cancel");
    for (int i = 0; i < kSlotCount; ++i) {
        if (!m_asr[i]) {
            continue;
        }
        qwen_asr_dispatch(m_asr[i], cancel.constData(), static_cast<size_t>(cancel.size()));
        qwen_asr_destroy(m_asr[i]);
        m_asr[i] = nullptr;
    }
    m_active = false;
    m_prearmed = false;
    m_captureRecording = false;
    for (int i = 0; i < kSlotCount; ++i) {
        m_taskActive[i] = false;
        m_draining[i] = false;
        m_awaitingStart[i] = false;
    }
}

bool AsrCaptureBackend::canStartOverlap() const
{
    if (!m_asr[0] || !m_asr[1] || !m_asr[2] || !m_capture) {
        return false;
    }
    if (!m_taskActive[m_activeSlot]) {
        return false;
    }
    const int readySlot = findReadySlot();
    qDebug().noquote() << "voice-ui: overlap_gate"
                       << "active" << m_activeSlot
                       << "ready" << readySlot
                       << "taskA" << m_taskActive[m_activeSlot];
    return readySlot >= 0;
}

int AsrCaptureBackend::findReadySlot() const
{
    // 跳过当前槽、任务态槽和还在 draining 的槽；只接受真实 prewarm_ready 的槽。
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (slot == m_activeSlot || m_taskActive[slot] || m_draining[slot]) {
            continue;
        }
        if (slotPrewarmReady(slot)) {
            return slot;
        }
    }
    return -1;
}

bool AsrCaptureBackend::slotPrewarmReady(int slot) const
{
    if (slot < 0 || slot >= kSlotCount || !m_asr[slot]) {
        return false;
    }
    char buffer[4096];
    size_t len = sizeof(buffer);
    if (qwen_asr_stats(m_asr[slot], buffer, &len) != 0) {
        return false;
    }
    QJsonParseError parseError{};
    QByteArray raw(buffer, static_cast<int>(len));
    if (raw.endsWith('\0')) {
        raw.chop(1);
    }
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }
    const QJsonValue ready = doc.object().value(QStringLiteral("prewarm_ready"));
    return ready.toBool(false) || ready.toInt(0) != 0;
}

int AsrCaptureBackend::beginSession()
{
    return beginSessionImpl(false);
}

int AsrCaptureBackend::beginSessionRapid()
{
    return beginSessionImpl(true);
}

int AsrCaptureBackend::beginSessionImpl(bool rapid)
{
    if (!m_asr[0] || !m_asr[1] || !m_asr[2] || !m_capture) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    // 旧任务还在收尾、池里有真实 ready 槽：不结束采集，直接路由过去。
    const bool overlap = canStartOverlap();
    if (overlap) {
        const int oldSlot = m_activeSlot;
        const int nextSlot = findReadySlot();
        if (nextSlot < 0) {
            return QWEN_ASR_ERR_INVALID_STATE;
        }
        m_draining[oldSlot] = true;
        m_activeSlot = nextSlot;
        resetSlotText(nextSlot);

        int rc = 0;
        if (m_captureRecording) {
            rc = routeTo(nextSlot);
        } else {
            rc = beginCaptureOn(nextSlot, rapid);
        }
        if (rc != 0) {
            qWarning("voice-ui: capture switch to slot %d failed rc=%d", nextSlot, rc);
            m_activeSlot = oldSlot;
            m_draining[oldSlot] = false;
            m_active = false;
            return rc;
        }

        qInfo().noquote() << "voice-ui: evt overlap_switch" << QDateTime::currentMSecsSinceEpoch();
        if (m_endStopPending) {
            // 新会话已经接管同一条采集流；旧句柄的 tail 到此为止，优先保第二段开头。
            dispatchSlot(m_endSlot, simpleCommand("stop"));
            qInfo().noquote() << "voice-ui: evt end_stop_handoff" << m_endSlot
                              << QDateTime::currentMSecsSinceEpoch();
            m_endStopPending = false;
            m_endSlot = -1;
            m_captureEndTimer.stop();
        }
        const quint64 sessionId = m_nextSessionId++;
        m_slotSessionId[nextSlot] = sessionId;
        const QByteArray start = startCommand(sessionId);
        qInfo().noquote() << "voice-ui: evt asr_dispatch_start" << QDateTime::currentMSecsSinceEpoch();
        rc = dispatchSlot(nextSlot, start);
        qInfo().noquote() << "voice-ui: evt asr_dispatch_return" << QDateTime::currentMSecsSinceEpoch();
        qInfo("voice-ui: asr start dispatch rc=%d (overlap slot=%d)", rc, nextSlot);
        if (rc != 0) {
            if (m_captureRecording) {
                const int back = routeTo(oldSlot);
                if (back != 0) {
                    qwen_capture_end(m_capture);
                    m_captureRecording = false;
                }
            }
            m_activeSlot = oldSlot;
            m_draining[oldSlot] = false;
            m_active = false;
            return rc;
        }
        m_taskActive[nextSlot] = true;
        m_awaitingStart[nextSlot] = true;
        m_active = true;
        m_prearmed = false;
        return 0;
    }

    const int slot = m_activeSlot;
    int rc = 0;
    if (m_prearmed && m_captureRecording) {
        m_prearmed = false;
        rc = routeTo(slot);
        if (rc != 0) {
            return rc;
        }
    } else {
        rc = beginCaptureOn(slot, rapid);
        if (rc != 0) {
            qWarning("voice-ui: capture_begin failed rc=%d", rc);
            return rc;
        }
    }

    resetSlotText(slot);
    if (m_endStopPending) {
        dispatchSlot(m_endSlot, simpleCommand("stop"));
        qInfo().noquote() << "voice-ui: evt end_stop_handoff" << m_endSlot
                          << QDateTime::currentMSecsSinceEpoch();
        m_endStopPending = false;
        m_endSlot = -1;
        m_captureEndTimer.stop();
    }
    const quint64 sessionId = m_nextSessionId++;
    m_slotSessionId[slot] = sessionId;
    const QByteArray start = startCommand(sessionId);
    qInfo().noquote() << "voice-ui: evt asr_dispatch_start" << QDateTime::currentMSecsSinceEpoch();
    rc = dispatchSlot(slot, start);
    qInfo().noquote() << "voice-ui: evt asr_dispatch_return" << QDateTime::currentMSecsSinceEpoch();
    qInfo("voice-ui: asr start dispatch rc=%d (slot=%d)", rc, slot);
    if (rc != 0) {
        qwen_capture_end(m_capture);
        m_captureRecording = false;
        return rc;
    }

    m_taskActive[slot] = true;
    m_awaitingStart[slot] = true;
    m_active = true;
    return 0;
}

int AsrCaptureBackend::prearmSession()
{
    // 关闭实时采集或锁屏时不预开麦：预热属于“常开流”体验，不能在用户未按键时碰麦克风。
    if (!m_realtimeCapture || m_privacyLocked)
        return 0;
    if (!m_asr[0] || !m_capture || m_active) {
        return 0;
    }
    // provisional 正在等能量/提交时，prearm 不能重置本轮 marker；它由
    // beginProvisional 的租约独占。
    if (m_provisional) {
        return 0;
    }
    if (m_prearmed || m_captureRecording) {
        // 上一次 prearm 还没被认领，又来了新的物理按下（例如旧 final 未回、
        // 第二段待提交时按第三下）。这里必须把能量零点推进到本次按下点，
        // 否则新段会从上一段的语音起点开始，带进别人的音频。
        qwen_capture_mark_preroll_floor(m_capture);
        qwen_capture_reset_voice_marker(m_capture);
        m_prearmMarkerArmed = true;
        m_prearmed = true;
        return 0;
    }

    m_idlePolicyTimer.stop();
    qInfo().noquote() << "voice-ui: evt capture_prearm_begin" << QDateTime::currentMSecsSinceEpoch();
    const int rc = beginCaptureOn(m_activeSlot);
    qInfo().noquote() << "voice-ui: evt capture_prearm_return" << QDateTime::currentMSecsSinceEpoch();
    if (rc != 0) {
        qWarning("voice-ui: capture prearm failed rc=%d", rc);
        return rc;
    }
    qInfo("voice-ui: capture prearm ok");
    m_prearmed = true;
    // 按下点就是 provisional 的能量零点：旧 final 等待期间说的话也必须算进
    // 第二段。这里先 reset，beginProvisional 接管时不再重复 reset。
    qwen_capture_mark_preroll_floor(m_capture);
    qwen_capture_reset_voice_marker(m_capture);
    m_prearmMarkerArmed = true;
    // 旧 final 未完成，run-task 还不能发；暂停消费，保留 ring。
    qwen_capture_set_defer_consume(m_capture, 1);
    return 0;
}

int AsrCaptureBackend::beginProvisional()
{
    if (!m_asr[0] || !m_asr[1] || !m_asr[2] || !m_capture) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_active || m_provisional) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_privacyLocked) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    // 有旧任务正在收尾且池里有 ready 槽时，和普通 overlap 一样先切到新槽；
    // 区别只是这里不 dispatch(run-task)，等第一个能量帧再提交。
    const int previous = canStartOverlap() ? m_activeSlot : -1;
    int slot = m_activeSlot;
    if (previous >= 0) {
        const int nextSlot = findReadySlot();
        if (nextSlot < 0) {
            return QWEN_ASR_ERR_INVALID_STATE;
        }
        slot = nextSlot;
        m_draining[previous] = true;
        m_activeSlot = slot;
        resetSlotText(slot);
    }
    // provisional 在按下时就分配会话号；真正 run-task 可能晚到数百毫秒。
    // 期间到达的旧槽快照会因 session_id 不匹配被丢弃。
    m_slotSessionId[slot] = m_nextSessionId++;

    int rc = 0;
    const bool adoptPrearm = previous < 0 && m_prearmed && m_captureRecording;
    if (adoptPrearm) {
        // prearm 已经把采集开在同槽；这里只接管，不再 begin 一次。
        m_prearmed = false;
        rc = routeTo(slot);
    } else if (m_captureRecording) {
        rc = routeTo(slot);
    } else {
        rc = beginCaptureOn(slot, true);
    }
    if (rc != 0) {
        if (previous >= 0) {
            m_activeSlot = previous;
            m_draining[previous] = false;
        }
        m_active = false;
        m_provisional = false;
        return rc;
    }

    // 旧 tail 还在跑时，新采集已经接管同一条流；先把旧 stop 交掉，避免它继续
    // 吃新段音频。这个 handoff 和普通 overlap 完全同义。
    if (m_endStopPending) {
        dispatchSlot(m_endSlot, simpleCommand("stop"));
        qInfo().noquote() << "voice-ui: evt end_stop_handoff" << m_endSlot
                          << QDateTime::currentMSecsSinceEpoch();
        m_endStopPending = false;
        m_endSlot = -1;
        m_captureEndTimer.stop();
    }

    // 按键前的音频不算本轮：推进隐私 floor 并重置能量起点。此后 ring 里
    // 只把新写入的样本当候选，避免上一段尾音误触发。
    // 但 prearmSession 已在按下点 reset 过；接管时不能再 reset，否则会丢掉
    // 用户在等待旧 final 期间已经说出的第二段开头。
    if (!adoptPrearm || !m_prearmMarkerArmed) {
        qwen_capture_mark_preroll_floor(m_capture);
        qwen_capture_reset_voice_marker(m_capture);
    }
    m_prearmMarkerArmed = false;

    m_provisional = true;
    m_provisionalPreviousSlot = previous;
    m_active = false;
    m_prearmed = false;
    // 还没有 run-task；drain 暂停，不能把静默等待算成“无首帧”而关麦。
    qwen_capture_set_defer_consume(m_capture, 1);
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("provisional_begin")},
        {QStringLiteral("slot"), slot},
        {QStringLiteral("previous_slot"), previous},
        {QStringLiteral("recording"), m_captureRecording},
        {QStringLiteral("ending"), m_captureEnding},
    });
    return 0;
}

int AsrCaptureBackend::commitProvisional()
{
    if (!m_provisional || !m_capture || m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    // 从第一个有效能量帧起点送音频；不把已经确认的静音送给服务端。
    const int onset = qwen_capture_trim_to_voice(m_capture, 0);
    if (onset < 0) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("provisional_commit_reject")},
            {QStringLiteral("reason"), QStringLiteral("no_onset")},
            {QStringLiteral("slot"), m_activeSlot},
        });
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    const int slot = m_activeSlot;
    if (m_endStopPending) {
        dispatchSlot(m_endSlot, simpleCommand("stop"));
        qInfo().noquote() << "voice-ui: evt end_stop_handoff" << m_endSlot
                          << QDateTime::currentMSecsSinceEpoch();
        m_endStopPending = false;
        m_endSlot = -1;
        m_captureEndTimer.stop();
    }
    const quint64 sessionId = m_slotSessionId[slot] != 0
        ? m_slotSessionId[slot] : m_nextSessionId++;
    m_slotSessionId[slot] = sessionId;
    const QByteArray start = startCommand(sessionId);
    qInfo().noquote() << "voice-ui: evt asr_dispatch_start" << QDateTime::currentMSecsSinceEpoch();
    const int rc = dispatchSlot(slot, start);
    qInfo().noquote() << "voice-ui: evt asr_dispatch_return" << QDateTime::currentMSecsSinceEpoch();
    if (rc != 0) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("provisional_commit_error")},
            {QStringLiteral("slot"), slot},
            {QStringLiteral("rc"), rc},
            {QStringLiteral("onset_ms"), onset},
            {QStringLiteral("retryable"), rc == QWEN_ASR_ERR_INVALID_STATE},
        });
        // 1003 = 当前不可提交（旧任务刚在收尾）。这是**可重试拒绝**：
        // 不做 teardown，继续保持 provisional、defer=1；读位置只会重复裁到同一 onset。
        // 其他错误才真正收尾；否则 UI 还在轮询而后端已经不再 provisional。
        if (rc == QWEN_ASR_ERR_INVALID_STATE) {
            return rc;
        }
        // 任务没启动成功，采集也要停干净，避免 drain 继续往未启动的任务喂帧。
        qwen_capture_mark_preroll_floor(m_capture);
        qwen_capture_end_async_ex(m_capture, 0);
        m_captureRecording = false;
        m_captureEnding = true;
        m_captureEndTimer.start();
        m_provisional = false;
        m_provisionalPreviousSlot = -1;
        qwen_capture_set_defer_consume(m_capture, 0);
        return rc;
    }

    m_taskActive[slot] = true;
    m_awaitingStart[slot] = true;
    m_active = true;
    m_provisional = false;
    m_provisionalPreviousSlot = -1;
    // run-task 已发出；恢复 drain，从 trim_to_voice 定位的 onset 开始喂。
    qwen_capture_set_defer_consume(m_capture, 0);
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("provisional_commit")},
        {QStringLiteral("slot"), slot},
        {QStringLiteral("onset_ms"), onset},
    });
    return 0;
}

void AsrCaptureBackend::discardProvisional()
{
    if (!m_provisional) {
        return;
    }
    // 丢弃不是提交：先恢复消费，再 route/end，避免 defer 状态泄漏到下一段。
    qwen_capture_set_defer_consume(m_capture, 0);
    const int previous = m_provisionalPreviousSlot;
    m_provisional = false;
    m_provisionalPreviousSlot = -1;

    // 双句柄热备时，旧任务还在收尾；丢弃本轮新槽后应把采集路由回旧槽，
    // 否则旧任务剩下的音频会被错误地留在新槽。
    if (previous >= 0 && m_captureRecording) {
        if (routeTo(previous) == 0) {
            m_activeSlot = previous;
            m_draining[previous] = false;
            m_active = false;
            probeEvent(QJsonObject{
                {QStringLiteral("evt"), QStringLiteral("provisional_discard")},
                {QStringLiteral("slot"), previous},
                {QStringLiteral("reason"), QStringLiteral("route_back")},
            });
            return;
        }
    }

    if (m_captureRecording) {
        // 整个按压窗口没有有效能量：推进隐私 floor，停采集，但不 dispatch stop。
        qwen_capture_mark_preroll_floor(m_capture);
        qwen_capture_end_async_ex(m_capture, 0);
        m_captureRecording = false;
        m_captureEnding = true;
        m_captureEndTimer.start();
    }
    m_active = false;
    m_prearmed = false;
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("provisional_discard")},
        {QStringLiteral("slot"), m_activeSlot},
        {QStringLiteral("reason"), QStringLiteral("no_voice")},
        {QStringLiteral("ending"), m_captureEnding},
    });
}

int AsrCaptureBackend::provisionalVoiceOnsetMs() const
{
    if (!m_provisional || !m_capture) {
        return -1;
    }
    return qwen_capture_voice_onset_ms(m_capture);
}

void AsrCaptureBackend::discardPrearm()
{
    if (!m_prearmed || m_active || !m_capture) {
        return;
    }
    qwen_capture_set_defer_consume(m_capture, 0);
    qwen_capture_end_async(m_capture);
    m_captureRecording = false;
    m_captureEnding = true;
    m_prearmed = false;
    m_prearmMarkerArmed = false;
    m_captureEndTimer.start();
}

int AsrCaptureBackend::endAndStop()
{
    return endAndStopWithTail(-1);
}

int AsrCaptureBackend::endAndStopWithTail(int tailMs)
{
    if (!m_capture || !m_active || m_activeSlot < 0 || !m_asr[m_activeSlot]) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("end_tail_reject")},
            {QStringLiteral("reason"), QStringLiteral("not_active")},
            {QStringLiteral("active_slot"), m_activeSlot},
            {QStringLiteral("active"), m_active},
            {QStringLiteral("ending"), m_captureEnding},
            {QStringLiteral("tail_ms"), tailMs},
        });
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    const int slot = m_activeSlot;
    const int rc = tailMs < 0 ? qwen_capture_end_async(m_capture)
                              : qwen_capture_end_async_ex(m_capture, tailMs);
    if (rc != 0) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("end_tail_error")},
            {QStringLiteral("slot"), slot},
            {QStringLiteral("rc"), rc},
            {QStringLiteral("tail_ms"), tailMs},
        });
        return rc;
    }
    m_captureRecording = false;
    m_captureEnding = true;
    m_endStopPending = true;
    m_endSlot = slot;
    m_active = false;
    m_prearmed = false;
    m_captureEndTimer.start();
    char cbuf[2048];
    size_t clen = sizeof(cbuf);
    if (qwen_capture_stats(m_capture, cbuf, &clen) == 0) {
        qInfo().noquote() << "voice-ui: capture-stats" << QByteArray(cbuf, static_cast<int>(clen));
    }
    qInfo("voice-ui: capture end async queued (slot=%d)", slot);
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("end_tail")},
        {QStringLiteral("slot"), slot},
        {QStringLiteral("tail_ms"), tailMs},
        {QStringLiteral("ending"), m_captureEnding},
        {QStringLiteral("end_pending"), m_endStopPending},
    });
    return 0;
}

int AsrCaptureBackend::endAndStopNow()
{
    if (!m_capture || m_activeSlot < 0 || !m_asr[m_activeSlot]) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("end_now_reject")},
            {QStringLiteral("reason"), QStringLiteral("missing_capture_or_slot")},
            {QStringLiteral("active_slot"), m_activeSlot},
            {QStringLiteral("active"), m_active},
            {QStringLiteral("ending"), m_captureEnding},
        });
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const int slot = m_activeSlot;
    // release 已经发出 end_async、m_active 已置 false 时，capture 仍可能在
    // tail/ending 中。此时快速重按需要 end_now 把它叫醒，不能因为 m_active
    // 为 false 就返回 1003；否则每次快速重按都会把 UI 打进 Error，并丢掉
    // 旧的 deferred final。
    if (!m_active && !m_captureEnding) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("end_now_reject")},
            {QStringLiteral("reason"), QStringLiteral("not_active_not_ending")},
            {QStringLiteral("active_slot"), slot},
            {QStringLiteral("active"), m_active},
            {QStringLiteral("ending"), m_captureEnding},
            {QStringLiteral("end_pending"), m_endStopPending},
        });
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    // tail 还没开始时，先发一个 0 tail 的 end 启动 flush；
    // tail 已经在跑时，用 end_now 把它叫醒。两者都必须等 flush 完成再开新段。
    int rc = m_captureEnding ? qwen_capture_end_now(m_capture)
                             : qwen_capture_end_async_ex(m_capture, 0);
    if (rc != 0) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("end_now_error")},
            {QStringLiteral("slot"), slot},
            {QStringLiteral("rc"), rc},
            {QStringLiteral("active"), m_active},
            {QStringLiteral("ending"), m_captureEnding},
        });
        return rc;
    }
    m_captureEnding = true;
    for (int i = 0; i < 100 && qwen_capture_is_ending(m_capture) != 0; ++i) {
        QThread::msleep(1);
    }
    m_captureRecording = false;
    m_captureEnding = qwen_capture_is_ending(m_capture) != 0;
    m_endStopPending = true;
    m_endSlot = slot;
    m_active = false;
    m_prearmed = false;
    if (!m_captureEnding) {
        dispatchSlot(slot, simpleCommand("stop"));
        m_endStopPending = false;
        m_endSlot = -1;
    } else {
        m_captureEndTimer.start();
    }
    probeEvent(QJsonObject{
        {QStringLiteral("evt"), QStringLiteral("end_now")},
        {QStringLiteral("slot"), slot},
        {QStringLiteral("still_ending"), m_captureEnding},
        {QStringLiteral("end_pending"), m_endStopPending},
    });
    return 0;
}

int AsrCaptureBackend::discardActive()
{
    if (!m_capture || m_activeSlot < 0 || !m_asr[m_activeSlot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const int slot = m_activeSlot;
    // 丢弃也要先把采集停干净：否则取消 ASR 后，drain 还会继续向已取消任务喂帧。
    int rc = m_captureEnding ? qwen_capture_end_now(m_capture)
                             : qwen_capture_end_async_ex(m_capture, 0);
    if (rc != 0) {
        return rc;
    }
    m_captureEnding = true;
    for (int i = 0; i < 100 && qwen_capture_is_ending(m_capture) != 0; ++i) {
        QThread::msleep(1);
    }
    m_captureRecording = false;
    rc = dispatchSlot(slot, simpleCommand("cancel"));
    m_taskActive[slot] = false;
    m_awaitingStart[slot] = false;
    m_active = false;
    m_endStopPending = false;
    m_endSlot = -1;
    m_captureEnding = qwen_capture_is_ending(m_capture) != 0;
    if (m_captureEnding) {
        m_captureEndTimer.start();
    }
    resetSlotText(slot);
    prewarmSlot(slot);
    return rc;
}

int AsrCaptureBackend::cancel()
{
    if (!m_capture || !m_asr[0]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    qwen_capture_end_async(m_capture);
    m_captureRecording = false;
    m_captureEnding = true;
    m_endStopPending = false;
    m_endSlot = -1;
    const QByteArray cancel = simpleCommand("cancel");
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (m_asr[slot]) {
            dispatchSlot(slot, cancel);
            m_taskActive[slot] = false;
        }
    }
    m_active = false;
    m_prearmed = false;
    m_captureEndTimer.start();
    for (int slot = 0; slot < kSlotCount; ++slot) {
        m_taskActive[slot] = false;
        m_draining[slot] = false;
        m_awaitingStart[slot] = false;
    }
    prewarmIdleSlots();
    return 0;
}

void AsrCaptureBackend::onCaptureEndPoll()
{
    if (!m_capture) {
        m_captureEndTimer.stop();
        return;
    }
    if (m_captureEnding && qwen_capture_is_ending(m_capture) != 0) {
        return;
    }
    m_captureEnding = false;
    m_captureEndTimer.stop();
    if (m_endStopPending && m_endSlot >= 0) {
        const int rc = dispatchSlot(m_endSlot, simpleCommand("stop"));
        qInfo("voice-ui: asr stop dispatch rc=%d (slot=%d, after tail)", rc, m_endSlot);
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("tail_stop")},
            {QStringLiteral("slot"), m_endSlot},
            {QStringLiteral("rc"), rc},
            {QStringLiteral("reason"), QStringLiteral("tail_poll")},
        });
        m_endStopPending = false;
        m_endSlot = -1;
    }
    applyIdleCapturePolicy();
}

void AsrCaptureBackend::applyIdleCapturePolicy()
{
    if (!m_capture || m_active || m_captureRecording || m_captureEnding || m_prearmed)
        return;

    // 已挂起时没有流可裁；保持挂起直到下一次 begin 冷启动。
    if (m_captureSuspended) {
        m_idlePolicyTimer.stop();
        return;
    }

    if (m_realtimeCapture && !m_privacyLocked) {
        // 空闲只保留最近 1 秒；更早的环境音不再能进入下一次 pre-roll。
        const int rc = qwen_capture_trim_idle(m_capture, 1000);
        if (rc != 0)
            qWarning("voice-ui: capture idle trim rc=%d", rc);
        if (!m_idlePolicyTimer.isActive())
            m_idlePolicyTimer.start();
        return;
    }
    m_idlePolicyTimer.stop();
    if (m_captureSuspended)
        return;
    const int rc = qwen_capture_suspend(m_capture);
    if (rc != 0) {
        qWarning("voice-ui: capture suspend rc=%d", rc);
        return;
    }
    m_captureSuspended = true;
    emit captureSuspendedChanged(true);
    qInfo("voice-ui: capture suspended (%s)",
          m_privacyLocked ? "screen locked" : "realtime capture off");
}

void AsrCaptureBackend::installLockWatcher()
{
    const QString service = QStringLiteral("org.freedesktop.login1");
    // /session/auto 只能用于属性读取；PropertiesChanged 只会在真实会话对象
    // （如 /org/freedesktop/login1/session/_31）上发出。先解析真实路径，否则
    // 锁屏/解锁信号永远收不到。
    QString sessionPath = QStringLiteral("/org/freedesktop/login1/session/auto");
    {
        QDBusMessage lookup = QDBusMessage::createMethodCall(
            service, QStringLiteral("/org/freedesktop/login1"),
            QStringLiteral("org.freedesktop.login1.Manager"),
            QStringLiteral("GetSession"));
        lookup << QStringLiteral("auto");
        const QDBusMessage reply = QDBusConnection::systemBus().call(lookup, QDBus::Block, 200);
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            const QVariant v = reply.arguments().first();
            const QDBusObjectPath path = v.canConvert<QDBusObjectPath>()
                                             ? v.value<QDBusObjectPath>()
                                             : QDBusObjectPath(v.toString());
            if (!path.path().isEmpty())
                sessionPath = path.path();
        }
    }
    const QString iface = QStringLiteral("org.freedesktop.login1.Session");

    QDBusConnection system = QDBusConnection::systemBus();
    if (system.isConnected()) {
        const bool connected = system.connect(
            service, sessionPath, QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("PropertiesChanged"), this,
            SLOT(onSessionPropertiesChanged(QString,QVariantMap,QStringList)));
        if (!connected)
            qWarning("voice-ui: cannot subscribe login1 LockedHint");

        // 初始值：启动时已经锁屏就不要先开麦。
        QDBusMessage msg = QDBusMessage::createMethodCall(
            service, sessionPath, QStringLiteral("org.freedesktop.DBus.Properties"),
            QStringLiteral("Get"));
        msg << iface << QStringLiteral("LockedHint");
        const QDBusMessage reply = system.call(msg, QDBus::Block, 200);
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            const QVariant v = reply.arguments().first();
            const bool looked = v.canConvert<QDBusVariant>()
                                    ? v.value<QDBusVariant>().variant().toBool()
                                    : v.toBool();
            if (looked)
                setPrivacyLocked(true);
        }
    } else {
        qWarning("voice-ui: system bus unavailable; screen lock policy disabled");
    }

    // 兼容 KDE/GNOME 等仍提供 org.freedesktop.ScreenSaver.ActiveChanged 的桌面。
    QDBusConnection session = QDBusConnection::sessionBus();
    if (session.isConnected()) {
        session.connect(QStringLiteral("org.freedesktop.ScreenSaver"),
                        QStringLiteral("/org/freedesktop/ScreenSaver"),
                        QStringLiteral("org.freedesktop.ScreenSaver"),
                        QStringLiteral("ActiveChanged"), this,
                        SLOT(onScreenSaverActiveChanged(bool)));
    }
}

void AsrCaptureBackend::onSessionPropertiesChanged(const QString &interface,
                                                    const QVariantMap &changed,
                                                    const QStringList &invalidated)
{
    Q_UNUSED(invalidated);
    if (interface != QLatin1String("org.freedesktop.login1.Session"))
        return;
    if (!changed.contains(QStringLiteral("LockedHint")))
        return;
    setPrivacyLocked(changed.value(QStringLiteral("LockedHint")).toBool());
}

void AsrCaptureBackend::onScreenSaverActiveChanged(bool active)
{
    setPrivacyLocked(active);
}

void AsrCaptureBackend::setPrivacyLocked(bool locked)
{
    if (m_privacyLocked == locked)
        return;
    m_privacyLocked = locked;
    if (!m_capture)
        return;

    if (locked) {
        // 先钉住隐私边界，再停消费；尾音/录音中不强行清 ring，等松键后统一挂起。
        qwen_capture_mark_preroll_floor(m_capture);
        qwen_capture_set_active(m_capture, 0);
        if (m_prearmed && !m_active)
            discardPrearm();
        applyIdleCapturePolicy();
        qInfo("voice-ui: privacy lock engaged");
        return;
    }

    // 解锁不立即开麦：保持 suspended，下一次按键 begin 时冷启动。
    // 这里绝不能把 active 置回 1，否则“采集已挂起”与消费标志会分叉，
    // 托盘和真实流状态又不一致。冷启动统一由 beginCaptureOn() 负责。
    if (m_realtimeCapture && !m_captureSuspended)
        applyIdleCapturePolicy();
    // 解锁只恢复 ASR 预连接，不恢复采集；第一次按键仍走冷启动。
    prewarmIdleSlots();
    qInfo("voice-ui: privacy lock released; capture stays suspended until next press");
}

int AsrCaptureBackend::lease()
{
    if (!m_asr[m_activeSlot] || !m_taskActive[m_activeSlot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const QByteArray lease = simpleCommand("lease");
    const int rc = dispatchSlot(m_activeSlot, lease);
    if (rc != 0) {
        qWarning("voice-ui: asr lease rc=%d", rc);
    }
    return rc;
}

int AsrCaptureBackend::level() const
{
    const qwen_asr *h = m_asr[m_activeSlot];
    return h ? qwen_asr_level(const_cast<qwen_asr *>(h)) : 0;
}

QString AsrCaptureBackend::statsJson() const
{
    if (!m_asr[m_activeSlot]) {
        return QStringLiteral("{}");
    }
    char buffer[4096];
    size_t len = sizeof(buffer);
    if (qwen_asr_stats(m_asr[m_activeSlot], buffer, &len) != 0) {
        return QStringLiteral("{}");
    }
    int n = static_cast<int>(len);
    if (n > 0 && buffer[n - 1] == '\0') {
        --n;
    }
    return QString::fromUtf8(buffer, n);
}

int AsrCaptureBackend::dispatchSlot(int slot, const QByteArray &cmd)
{
    if (slot < 0 || slot >= kSlotCount || !m_asr[slot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const int rc = qwen_asr_dispatch(m_asr[slot], cmd.constData(), static_cast<size_t>(cmd.size()));
    {
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("task_dispatch"));
        ev.insert(QStringLiteral("slot"), slot);
        ev.insert(QStringLiteral("cmd"), commandName(cmd));
        ev.insert(QStringLiteral("rc"), rc);
        ev.insert(QStringLiteral("active_slot"), m_activeSlot);
        ev.insert(QStringLiteral("active"), m_active);
        ev.insert(QStringLiteral("recording"), m_captureRecording);
        ev.insert(QStringLiteral("ending"), m_captureEnding);
        ev.insert(QStringLiteral("end_pending"), m_endStopPending);
        ev.insert(QStringLiteral("task_active"), m_taskActive[slot]);
        ev.insert(QStringLiteral("prearmed"), m_prearmed);
        probeEvent(ev);
    }
    return rc;
}

int AsrCaptureBackend::routeTo(int slot)
{
    if (slot < 0 || slot >= kSlotCount || !m_capture || !m_asr[slot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    return qwen_capture_route(m_capture, m_asr[slot]);
}

int AsrCaptureBackend::beginCaptureOn(int slot, bool rapid)
{
    if (slot < 0 || slot >= kSlotCount || !m_capture || !m_asr[slot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_captureRecording) {
        return routeTo(slot);
    }
    m_idlePolicyTimer.stop();
    if (m_privacyLocked)
        return QWEN_ASR_ERR_INVALID_STATE;
    if (m_captureSuspended) {
        const int rr = qwen_capture_resume(m_capture);
        if (rr != 0) {
            qWarning("voice-ui: capture resume failed rc=%d", rr);
            return rr;
        }
        m_captureSuspended = false;
        emit captureSuspendedChanged(false);
    }
    int rc = qwen_capture_bind(m_capture, m_asr[slot]);
    if (rc != 0) {
        return rc;
    }
    qInfo().noquote() << "voice-ui: evt capture_begin_call" << QDateTime::currentMSecsSinceEpoch();
    rc = qwen_capture_begin_ex(m_capture, "ui-session", rapid ? 0 : -1, rapid ? 0 : -1);
    qInfo().noquote() << "voice-ui: evt capture_begin_return" << QDateTime::currentMSecsSinceEpoch();
    if (rc == 0) {
        if (m_captureEnding) {
            qInfo().noquote() << "voice-ui: evt capture_adopt"
                              << QDateTime::currentMSecsSinceEpoch();
        }
        m_captureEnding = false;
        m_captureRecording = true;
        // 默认恢复消费；provisional 路径会在返回前立刻置 defer=1。
        qwen_capture_set_defer_consume(m_capture, 0);
        if (m_endStopPending && m_endSlot >= 0) {
            // 新会话已接管采集流；旧句柄的 tail 不再继续，优先保第二段开头。
            dispatchSlot(m_endSlot, simpleCommand("stop"));
            qInfo().noquote() << "voice-ui: evt end_stop_handoff" << m_endSlot
                              << QDateTime::currentMSecsSinceEpoch();
            m_endStopPending = false;
            m_endSlot = -1;
            m_captureEndTimer.stop();
        }
    }
    return rc;
}

void AsrCaptureBackend::prewarmIdleSlots()
{
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (slot == m_activeSlot || m_taskActive[slot] || m_draining[slot]) {
            continue;
        }
        prewarmSlot(slot);
    }
}

void AsrCaptureBackend::prewarmSlot(int slot)
{
    if (slot < 0 || slot >= kSlotCount || !m_asr[slot]) {
        return;
    }
    const QByteArray prewarm = simpleCommand("prewarm");
    const int rc = dispatchSlot(slot, prewarm);
    if (rc != 0) {
        qWarning("voice-ui: asr prewarm slot=%d rc=%d", slot, rc);
    } else {
        qInfo("voice-ui: asr prewarm slot=%d ok", slot);
    }
}

void AsrCaptureBackend::resetSlotText(int slot)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    m_text[slot].clear();
    m_lastComposing[slot].clear();
    m_sids[slot].clear();
    QMutexLocker lock(&m_snapshotMutex);
    m_pendingSnapshot[slot] = {};
    m_snapshotPending[slot] = false;
}

void AsrCaptureBackend::noteSnapshotText(int slot, const QJsonObject &root)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    const QJsonArray tail = root.value(QStringLiteral("committed_tail")).toArray();
    for (const QJsonValue &value : tail) {
        const QJsonObject sentence = value.toObject();
        const int sid = sentence.value(QStringLiteral("sid")).toInt(0);
        const QString text = sentence.value(QStringLiteral("text")).toString();
        if (sid <= 0 || text.isEmpty() || m_sids[slot].contains(sid)) {
            continue;
        }
        m_sids[slot].insert(sid);
        if (!m_text[slot].isEmpty() && !m_text[slot].endsWith(QLatin1Char('\n'))) {
            m_text[slot] += QLatin1Char('\n');
        }
        m_text[slot] += text;
    }
    const QJsonObject composing = root.value(QStringLiteral("composing")).toObject();
    const QString composingText = composing.value(QStringLiteral("text")).toString();
    if (!composingText.isEmpty()) {
        m_lastComposing[slot] = composingText;
    }
}

void AsrCaptureBackend::enqueueSnapshot(int slot, const QJsonObject &root, bool important)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    if (important) {
        // 带 committed_tail 或状态迁移的快照不能合并，否则会丢正文/丢 final。
        QMetaObject::invokeMethod(this, [self = this, slot, root]() {
            self->deliverSnapshot(slot, root);
        }, Qt::QueuedConnection);
        return;
    }
    bool schedule = false;
    {
        QMutexLocker lock(&m_snapshotMutex);
        m_pendingSnapshot[slot] = root;
        if (!m_snapshotPending[slot]) {
            m_snapshotPending[slot] = true;
            schedule = true;
        }
    }
    if (!schedule) {
        return;
    }
    QMetaObject::invokeMethod(this, [self = this, slot]() {
        self->drainSnapshot(slot);
    }, Qt::QueuedConnection);
}

void AsrCaptureBackend::drainSnapshot(int slot)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    QJsonObject root;
    {
        QMutexLocker lock(&m_snapshotMutex);
        if (!m_snapshotPending[slot]) {
            return;
        }
        root = m_pendingSnapshot[slot];
        m_pendingSnapshot[slot] = {};
        m_snapshotPending[slot] = false;
    }
    deliverSnapshot(slot, root);
}

void AsrCaptureBackend::deliverSnapshot(int slot, const QJsonObject &root)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    const quint64 sessionId = static_cast<quint64>(
        root.value(QStringLiteral("session_id")).toDouble(0));
    const QString state = root.value(QStringLiteral("state")).toString();
    const QJsonArray committedTail = root.value(QStringLiteral("committed_tail")).toArray();
    const QJsonObject composing = root.value(QStringLiteral("composing")).toObject();
    const QString composingText = composing.value(QStringLiteral("text")).toString();
    const bool hasPayload = !committedTail.isEmpty() || !composingText.isEmpty();
    // session_id=0 是空闲槽的合法快照（尚未派发任务，或任务收尾后回到 idle）。
    // 只有“槽位已分配新任务、快照又带着另一个非零 session”时才是旧任务残留；
    // 把 0 也当残留会让空闲 snapshot 被永久丢弃，并每秒刷日志。
    if (sessionId != 0 && m_slotSessionId[slot] != 0
        && sessionId != m_slotSessionId[slot]) {
        // ASR 每个槽会周期性吐 idle 快照，里面带的是上一次 run-task 的旧
        // session_id。它是心跳，不是残留；静默丢弃，不能每 500ms 刷一条日志。
        if (state == QStringLiteral("idle") && !hasPayload) {
            return;
        }
        // 真正的旧任务 streaming/finishing/committed_tail 才告警；同槽限频，
        // 避免异常时又形成新的日志洪水。
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - m_lastStaleSnapshotLogMs[slot] >= 5000) {
            m_lastStaleSnapshotLogMs[slot] = now;
            probeEvent(QJsonObject{
                {QStringLiteral("evt"), QStringLiteral("snapshot_drop_stale_session")},
                {QStringLiteral("slot"), slot},
                {QStringLiteral("got"), static_cast<double>(sessionId)},
                {QStringLiteral("want"), static_cast<double>(m_slotSessionId[slot])},
                {QStringLiteral("state"), state},
                {QStringLiteral("has_payload"), hasPayload},
            });
        }
        return;
    }
    const int endedSeq = root.value(QStringLiteral("ended_seq")).toInt(0);

    // 代际过滤：新任务 dispatch 之后，先到的旧 idle 不能把新会话结束掉。
    // 只有看到本次任务的 starting/streaming/finishing/failed 才解除等待。
    if (slot == m_activeSlot && m_awaitingStart[slot]) {
        if (state == QStringLiteral("idle")) {
            qInfo().noquote() << "voice-ui: drop stale idle slot" << slot
                              << QDateTime::currentMSecsSinceEpoch();
            return;
        }
        if (state == QStringLiteral("starting") || state == QStringLiteral("streaming")
            || state == QStringLiteral("finishing") || state == QStringLiteral("failed")) {
            m_awaitingStart[slot] = false;
        }
    }

    noteSnapshotText(slot, root);

    if (slot == m_activeSlot) {
        // 快照已在 ASR 回调线程解析；这里只做槽位文本/状态和 UI 投递。
        emit snapshotObject(root);
    }

    if (state == QStringLiteral("idle") || state == QStringLiteral("failed")) {
        m_taskActive[slot] = false;
    }

    if (m_draining[slot] && (state == QStringLiteral("idle")
                             || state == QStringLiteral("failed"))) {
        // 空文本也要回一帧，让 Controller 清掉该槽的 deferred target；否则旧 target
        // 会一直挂着，下一次热切换还会误以为是同一条旧会话。
        const QString text = state == QStringLiteral("idle") ? m_text[slot].trimmed() : QString();
        emit deferredFinal(slot, text);
        m_draining[slot] = false;
        m_awaitingStart[slot] = false;
        prewarmSlot(slot);
    }
}

void AsrCaptureBackend::logCallback(void *, int level, const char *msg, size_t len)
{
    // 只上报警告/错误，避免把识别内容或调试细节写进宿主日志。
    if (level < QWEN_ASR_LOG_WARN) {
        return;
    }
    const QByteArray text(msg, static_cast<int>(len));
    qWarning().noquote() << "asr-log[" << level << "] " << text;
}

void AsrCaptureBackend::snapshotCallback(void *ud, const char *snapshot, size_t len)
{
    auto *ctx = static_cast<HandleCtx *>(ud);
    if (!ctx || !ctx->self || !snapshot) {
        return;
    }
    auto *self = ctx->self;
    const int slot = ctx->slot;
    const QByteArray raw(snapshot, static_cast<int>(len));
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning().noquote() << "voice-ui: snapshot parse failed slot" << slot
                             << parseError.errorString();
        return;
    }
    const QJsonObject root = doc.object();
    const QJsonArray committed = root.value(QStringLiteral("committed_tail")).toArray();
    const QString state = root.value(QStringLiteral("state")).toString();
    const bool important = !committed.isEmpty()
        || state != QStringLiteral("streaming");
    self->enqueueSnapshot(slot, root, important);
}

} // namespace voice::ui
