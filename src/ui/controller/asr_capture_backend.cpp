#include "asr_capture_backend.h"

#include "stats_json_reader.h"
#include "probe.h"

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

using detail::probeEvent;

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
    , m_snapshots(std::make_unique<AsrSnapshotRouter>())
{
    m_captureEndTimer.setParent(this);
    m_captureEndTimer.setInterval(10);
    m_captureEndTimer.setSingleShot(false);
    connect(&m_captureEndTimer, &QTimer::timeout, this, &AsrCaptureBackend::onCaptureEndPoll);
    m_idlePolicyTimer.setParent(this);
    m_idlePolicyTimer.setInterval(250);
    m_idlePolicyTimer.setSingleShot(false);
    connect(&m_idlePolicyTimer, &QTimer::timeout, this,
            &AsrCaptureBackend::applyIdleCapturePolicy);
    m_statSampleTimer.setParent(this);
    m_statSampleTimer.setInterval(500);
    m_statSampleTimer.setSingleShot(false);
    connect(&m_statSampleTimer, &QTimer::timeout, this,
            &AsrCaptureBackend::sampleCaptureStats);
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

    if (!m_pool.create(asrBytes,
                       [this](int slot, const char *data, size_t len) {
                           onSnapshot(slot, data, len);
                       },
                       [this](int level, const char *msg, size_t len) {
                           onLog(level, msg, len);
                       },
                       error)) {
        return false;
    }

    int rc = qwen_capture_create(captureBytes.constData(), &m_capture);
    if (rc != 0 || !m_capture) {
        if (error) {
            *error = QStringLiteral("qwen_capture_create failed rc=%1").arg(rc);
        }
        m_pool.destroy({});
        return false;
    }

    rc = qwen_capture_bind(m_capture, m_pool.handle(m_pool.activeSlot));
    if (rc != 0) {
        if (error) {
            *error = QStringLiteral("qwen_capture_bind failed rc=%1").arg(rc);
        }
        qwen_capture_destroy(m_capture);
        m_capture = nullptr;
        m_pool.destroy({});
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
    m_pool.destroy(simpleCommand("cancel"));
    m_active = false;
    m_prearmed = false;
    m_captureRecording = false;
}

bool AsrCaptureBackend::canStartOverlap() const
{
    if (!m_pool.allReady() || !m_capture) {
        return false;
    }
    if (!m_pool.taskActive[m_pool.activeSlot]) {
        return false;
    }
    const int readySlot = m_pool.findReadySlot();
    qDebug().noquote() << "voice-ui: overlap_gate"
                       << "active" << m_pool.activeSlot
                       << "ready" << readySlot
                       << "taskA" << m_pool.taskActive[m_pool.activeSlot];
    return readySlot >= 0;
}

int AsrCaptureBackend::beginSession()
{
    return beginSessionImpl(false);
}

int AsrCaptureBackend::beginSessionRapid()
{
    return beginSessionImpl(true, 0);
}

int AsrCaptureBackend::beginSessionRapidAt(int prerollMs)
{
    return beginSessionImpl(true, prerollMs);
}

int AsrCaptureBackend::lastEndPrerollMs() const
{
    return m_capture ? qwen_capture_last_end_preroll_ms(m_capture) : 0;
}

int AsrCaptureBackend::beginSessionImpl(bool rapid, int prerollMs)
{
    if (!m_pool.allReady() || !m_capture) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    // 旧任务还在收尾、池里有真实 ready 槽：不结束采集，直接路由过去。
    const bool overlap = canStartOverlap();
    if (overlap) {
        const int oldSlot = m_pool.activeSlot;
        const int nextSlot = m_pool.findReadySlot();
        if (nextSlot < 0) {
            return QWEN_ASR_ERR_INVALID_STATE;
        }
        m_pool.draining[oldSlot] = true;
        m_pool.activeSlot = nextSlot;
        m_snapshots->resetSlot(nextSlot);

        int rc = 0;
        if (m_captureRecording) {
            rc = routeTo(nextSlot);
        } else {
            rc = beginCaptureOn(nextSlot, rapid, prerollMs);
        }
        if (rc != 0) {
            qWarning("voice-ui: capture switch to slot %d failed rc=%d", nextSlot, rc);
            m_pool.activeSlot = oldSlot;
            m_pool.draining[oldSlot] = false;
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
        const quint64 sessionId = m_pool.nextSessionId++;
        m_pool.slotSessionId[nextSlot] = sessionId;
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
            m_pool.activeSlot = oldSlot;
            m_pool.draining[oldSlot] = false;
            m_active = false;
            return rc;
        }
        m_pool.taskActive[nextSlot] = true;
        m_pool.awaitingStart[nextSlot] = true;
        m_active = true;
        m_prearmed = false;
        return 0;
    }

    const int slot = m_pool.activeSlot;
    int rc = 0;
    if (m_prearmed && m_captureRecording) {
        m_prearmed = false;
        rc = routeTo(slot);
        if (rc != 0) {
            return rc;
        }
    } else {
        rc = beginCaptureOn(slot, rapid, prerollMs);
        if (rc != 0) {
            qWarning("voice-ui: capture_begin failed rc=%d", rc);
            return rc;
        }
    }

    m_snapshots->resetSlot(slot);
    if (m_endStopPending) {
        dispatchSlot(m_endSlot, simpleCommand("stop"));
        qInfo().noquote() << "voice-ui: evt end_stop_handoff" << m_endSlot
                          << QDateTime::currentMSecsSinceEpoch();
        m_endStopPending = false;
        m_endSlot = -1;
        m_captureEndTimer.stop();
    }
    const quint64 sessionId = m_pool.nextSessionId++;
    m_pool.slotSessionId[slot] = sessionId;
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

    m_pool.taskActive[slot] = true;
    m_pool.awaitingStart[slot] = true;
    m_active = true;
    return 0;
}

int AsrCaptureBackend::prearmSession()
{
    // 关闭实时采集或锁屏时不预开麦：预热属于“常开流”体验，不能在用户未按键时碰麦克风。
    if (!m_realtimeCapture || m_privacyLocked)
        return 0;
    if (!m_pool.handle(0) || !m_capture || m_active) {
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
    const int rc = beginCaptureOn(m_pool.activeSlot);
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
    return beginProvisionalImpl(0);
}

int AsrCaptureBackend::beginProvisionalAt(int prerollMs)
{
    return beginProvisionalImpl(prerollMs);
}

int AsrCaptureBackend::beginProvisionalImpl(int prerollMs)
{
    auto reject = [&](const char *reason, int rc) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("provisional_begin_reject")},
            {QStringLiteral("reason"), QString::fromLatin1(reason)},
            {QStringLiteral("rc"), rc},
            {QStringLiteral("active"), m_active},
            {QStringLiteral("provisional"), m_provisional},
            {QStringLiteral("prearmed"), m_prearmed},
            {QStringLiteral("recording"), m_captureRecording},
            {QStringLiteral("privacy"), m_privacyLocked},
        });
        return rc;
    };
    if (!m_pool.allReady() || !m_capture) {
        return reject("not_initialized", QWEN_ASR_ERR_INVALID_STATE);
    }
    if (m_active || m_provisional) {
        return reject("already_active", QWEN_ASR_ERR_INVALID_STATE);
    }
    if (m_privacyLocked) {
        return reject("privacy_locked", QWEN_ASR_ERR_INVALID_STATE);
    }

    // 有旧任务正在收尾且池里有 ready 槽时，和普通 overlap 一样先切到新槽；
    // 区别只是这里不 dispatch(run-task)，等第一个能量帧再提交。
    const int previous = canStartOverlap() ? m_pool.activeSlot : -1;
    int slot = m_pool.activeSlot;
    if (previous >= 0) {
        const int nextSlot = m_pool.findReadySlot();
        if (nextSlot < 0) {
            return QWEN_ASR_ERR_INVALID_STATE;
        }
        slot = nextSlot;
        m_pool.draining[previous] = true;
        m_pool.activeSlot = slot;
    }
    // 每次新会话都必须清掉该槽位上一轮的文本。只清 overlap 的新槽不够：
    // 普通 provisional 会复用同一个槽，旧 committed_tail 会一直累积到
    // m_text[slot]，下一次 deferredFinal 就会把上一句甚至前几句重新交付。
    m_snapshots->resetSlot(slot);
    // provisional 在按下时就分配会话号；真正 run-task 可能晚到数百毫秒。
    // 期间到达的旧槽快照会因 session_id 不匹配被丢弃。
    m_pool.slotSessionId[slot] = m_pool.nextSessionId++;

    int rc = 0;
    const bool adoptPrearm = previous < 0 && m_prearmed && m_captureRecording;
    if (adoptPrearm) {
        // prearm 已经把采集开在同槽；这里只接管，不再 begin 一次。
        m_prearmed = false;
        rc = routeTo(slot);
    } else if (m_captureRecording) {
        rc = routeTo(slot);
        if (rc == 0 && prerollMs > 0) {
            rc = qwen_capture_seek_preroll(m_capture, prerollMs);
        }
    } else {
        rc = beginCaptureOn(slot, true, prerollMs);
    }
    if (rc != 0) {
        if (previous >= 0) {
            m_pool.activeSlot = previous;
            m_pool.draining[previous] = false;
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
    if (prerollMs > 0) {
        // 快速重按第二段：press 之前已经出现的首字仍属于本轮，不能推进 floor。
        qwen_capture_reset_voice_marker_at(m_capture, prerollMs);
    } else if (!adoptPrearm || !m_prearmMarkerArmed) {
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
            {QStringLiteral("slot"), m_pool.activeSlot},
        });
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    const int slot = m_pool.activeSlot;
    if (m_endStopPending) {
        dispatchSlot(m_endSlot, simpleCommand("stop"));
        qInfo().noquote() << "voice-ui: evt end_stop_handoff" << m_endSlot
                          << QDateTime::currentMSecsSinceEpoch();
        m_endStopPending = false;
        m_endSlot = -1;
        m_captureEndTimer.stop();
    }
    const quint64 sessionId = m_pool.slotSessionId[slot] != 0
        ? m_pool.slotSessionId[slot] : m_pool.nextSessionId++;
    m_pool.slotSessionId[slot] = sessionId;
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

    m_pool.taskActive[slot] = true;
    m_pool.awaitingStart[slot] = true;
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
    // 否则旧任务剩下的音频会被错误地留在新槽。route_back 后旧任务仍未交付
    // final，必须继续标 draining，让 SnapshotRouter 在旧槽 idle 时只发
    // deferredFinal，而不是把同一段正文再走一遍 UI 快照收尾路径。
    if (previous >= 0 && m_captureRecording) {
        if (routeTo(previous) == 0) {
            m_pool.activeSlot = previous;
            m_pool.draining[previous] = true;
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
        {QStringLiteral("slot"), m_pool.activeSlot},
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
    if (!m_capture || !m_active || m_pool.activeSlot < 0 || !m_pool.handle(m_pool.activeSlot)) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("end_tail_reject")},
            {QStringLiteral("reason"), QStringLiteral("not_active")},
            {QStringLiteral("active_slot"), m_pool.activeSlot},
            {QStringLiteral("active"), m_active},
            {QStringLiteral("ending"), m_captureEnding},
            {QStringLiteral("tail_ms"), tailMs},
        });
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    const int slot = m_pool.activeSlot;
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
    const QJsonObject captureStats = detail::readStatsJson([this](char *buf, size_t *len) {
        return qwen_capture_stats(m_capture, buf, len);
    });
    if (!captureStats.isEmpty()) {
        qInfo().noquote() << "voice-ui: capture-stats"
                          << QString::fromUtf8(
                                 QJsonDocument(captureStats).toJson(QJsonDocument::Compact));
        // 同一份数据再出一条 probe：capture-stats 是给人看的 qInfo，
        // probe 才能按 evt 过滤、按 sid 归并。
        QJsonObject ev = captureStats;
        ev.insert(QStringLiteral("evt"), QStringLiteral("capture_stats"));
        ev.insert(QStringLiteral("sid"),
                  static_cast<double>(slot >= 0 && slot < kSlotCount
                                          ? m_pool.slotSessionId[slot] : 0));
        ev.insert(QStringLiteral("slot"), slot);
        ev.insert(QStringLiteral("ring_fill_max_ms"), m_ringFillMaxMs);
        probeEvent(ev);
    }
    // ASR 侧：首帧上行相对任务启动的延迟，用来把首字延迟拆成本端/服务端两段。
    if (m_pool.handle(slot)) {
        const QJsonObject asrStats = detail::readStatsJson([this, slot](char *buf, size_t *len) {
            return qwen_asr_stats(m_pool.handle(slot), buf, len);
        });
        if (!asrStats.isEmpty()) {
            QJsonObject ev;
            ev.insert(QStringLiteral("evt"), QStringLiteral("asr_stats"));
            ev.insert(QStringLiteral("sid"),
                      static_cast<double>(slot >= 0 && slot < kSlotCount
                                              ? m_pool.slotSessionId[slot] : 0));
            ev.insert(QStringLiteral("slot"), slot);
            ev.insert(QStringLiteral("first_uplink_ms"),
                      asrStats.value(QStringLiteral("first_uplink_ms")).toDouble(-1));
            ev.insert(QStringLiteral("sent_frames"),
                      asrStats.value(QStringLiteral("sent_frames")).toDouble(0));
            ev.insert(QStringLiteral("queue_dropped"),
                      asrStats.value(QStringLiteral("queue_dropped")).toDouble(0));
            ev.insert(QStringLiteral("dropped_frames"),
                      asrStats.value(QStringLiteral("dropped_frames")).toDouble(0));
            ev.insert(QStringLiteral("rtt_ms"),
                      asrStats.value(QStringLiteral("rtt_ms")).toDouble(0));
            ev.insert(QStringLiteral("lag_ms"),
                      asrStats.value(QStringLiteral("lag_ms")).toDouble(0));
            probeEvent(ev);
        }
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
    if (!m_capture || m_pool.activeSlot < 0 || !m_pool.handle(m_pool.activeSlot)) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("end_now_reject")},
            {QStringLiteral("reason"), QStringLiteral("missing_capture_or_slot")},
            {QStringLiteral("active_slot"), m_pool.activeSlot},
            {QStringLiteral("active"), m_active},
            {QStringLiteral("ending"), m_captureEnding},
        });
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const int slot = m_pool.activeSlot;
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
    if (!m_capture || m_pool.activeSlot < 0 || !m_pool.handle(m_pool.activeSlot)) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const int slot = m_pool.activeSlot;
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
    m_pool.taskActive[slot] = false;
    m_pool.awaitingStart[slot] = false;
    m_active = false;
    m_endStopPending = false;
    m_endSlot = -1;
    m_captureEnding = qwen_capture_is_ending(m_capture) != 0;
    if (m_captureEnding) {
        m_captureEndTimer.start();
    }
    m_snapshots->resetSlot(slot);
    prewarmSlot(slot);
    return rc;
}

int AsrCaptureBackend::cancel()
{
    if (!m_capture || !m_pool.handle(0)) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    qwen_capture_end_async(m_capture);
    m_captureRecording = false;
    m_captureEnding = true;
    m_endStopPending = false;
    m_endSlot = -1;
    const QByteArray cancel = simpleCommand("cancel");
    for (int slot = 0; slot < kSlotCount; ++slot) {
        if (m_pool.handle(slot)) {
            dispatchSlot(slot, cancel);
            m_pool.taskActive[slot] = false;
        }
    }
    m_active = false;
    m_provisional = false;
    m_provisionalPreviousSlot = -1;
    m_prearmMarkerArmed = false;
    m_prearmed = false;
    // 取消必须解除 provisional/prearm 留下的消费暂停，否则下一次 begin 会
    // 看到 defer_consume=1，首帧被扣住，表现为“按了没反应”。
    qwen_capture_set_defer_consume(m_capture, 0);
    m_captureEndTimer.start();
    for (int slot = 0; slot < kSlotCount; ++slot) {
        m_pool.taskActive[slot] = false;
        m_pool.draining[slot] = false;
        m_pool.awaitingStart[slot] = false;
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
    if (!m_pool.handle(m_pool.activeSlot) || !m_pool.taskActive[m_pool.activeSlot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const QByteArray lease = simpleCommand("lease");
    const int rc = dispatchSlot(m_pool.activeSlot, lease);
    if (rc != 0) {
        qWarning("voice-ui: asr lease rc=%d", rc);
    }
    return rc;
}

int AsrCaptureBackend::level() const
{
    const qwen_asr *h = m_pool.handle(m_pool.activeSlot);
    return h ? qwen_asr_level(const_cast<qwen_asr *>(h)) : 0;
}

QString AsrCaptureBackend::statsJson() const
{
    if (!m_pool.handle(m_pool.activeSlot)) {
        return QStringLiteral("{}");
    }
    const QJsonObject stats = detail::readStatsJson([this](char *buf, size_t *len) {
        return qwen_asr_stats(m_pool.handle(m_pool.activeSlot), buf, len);
    });
    if (stats.isEmpty()) {
        return QStringLiteral("{}");
    }
    return QString::fromUtf8(QJsonDocument(stats).toJson(QJsonDocument::Compact));
}

void AsrCaptureBackend::sampleCaptureStats()
{
    if (!m_captureRecording || !m_capture) {
        m_statSampleTimer.stop();
        return;
    }
    const QJsonObject stats = detail::readStatsJson([this](char *buf, size_t *len) {
        return qwen_capture_stats(m_capture, buf, len);
    });
    if (stats.isEmpty()) {
        return;
    }
    const int fill = stats.value(QStringLiteral("ring_fill_ms")).toInt(0);
    if (fill > m_ringFillMaxMs) {
        m_ringFillMaxMs = fill;
    }
}

int AsrCaptureBackend::dispatchSlot(int slot, const QByteArray &cmd)
{
    if (slot < 0 || slot >= kSlotCount || !m_pool.handle(slot)) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const int rc = m_pool.dispatchRaw(slot, cmd);
    {
        QJsonObject ev;
        ev.insert(QStringLiteral("evt"), QStringLiteral("task_dispatch"));
        ev.insert(QStringLiteral("slot"), slot);
        ev.insert(QStringLiteral("cmd"), commandName(cmd));
        ev.insert(QStringLiteral("rc"), rc);
        ev.insert(QStringLiteral("active_slot"), m_pool.activeSlot);
        ev.insert(QStringLiteral("active"), m_active);
        ev.insert(QStringLiteral("recording"), m_captureRecording);
        ev.insert(QStringLiteral("ending"), m_captureEnding);
        ev.insert(QStringLiteral("end_pending"), m_endStopPending);
        ev.insert(QStringLiteral("task_active"), m_pool.taskActive[slot]);
        ev.insert(QStringLiteral("prearmed"), m_prearmed);
        probeEvent(ev);
    }
    return rc;
}

int AsrCaptureBackend::routeTo(int slot)
{
    if (slot < 0 || slot >= kSlotCount || !m_capture || !m_pool.handle(slot)) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    return qwen_capture_route(m_capture, m_pool.handle(slot));
}

int AsrCaptureBackend::beginCaptureOn(int slot, bool rapid, int prerollMs)
{
    if (slot < 0 || slot >= kSlotCount || !m_capture || !m_pool.handle(slot)) {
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
    int rc = qwen_capture_bind(m_capture, m_pool.handle(slot));
    if (rc != 0) {
        return rc;
    }
    qInfo().noquote() << "voice-ui: evt capture_begin_call" << QDateTime::currentMSecsSinceEpoch();
    rc = rapid
        ? qwen_capture_begin_exact(m_capture, "ui-session",
                                   std::max(0, prerollMs), 0)
        : qwen_capture_begin_ex(m_capture, "ui-session", -1, -1);
    qInfo().noquote() << "voice-ui: evt capture_begin_return" << QDateTime::currentMSecsSinceEpoch();
    if (rc == 0) {
        if (m_captureEnding) {
            qInfo().noquote() << "voice-ui: evt capture_adopt"
                              << QDateTime::currentMSecsSinceEpoch();
        }
        m_captureEnding = false;
        m_captureRecording = true;
        // 仅录音期间采样；非录音态自己停掉，不需要在每个收尾分支各写一遍。
        m_ringFillMaxMs = 0;
        m_statSampleTimer.start();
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

void AsrCaptureBackend::enqueueSnapshot(int slot, const QJsonObject &root, bool important)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    const auto action = m_snapshots->enqueue(slot, root, important);
    if (action == AsrSnapshotRouter::EnqueueAction::DeliverImmediately) {
        // 带 committed_tail 或状态迁移的快照不能合并，否则会丢正文/丢 final。
        QMetaObject::invokeMethod(this, [self = this, slot, root]() {
            self->deliverSnapshot(slot, root);
        }, Qt::QueuedConnection);
        return;
    }
    if (action != AsrSnapshotRouter::EnqueueAction::ScheduleDrain) {
        return;
    }
    QMetaObject::invokeMethod(this, [self = this, slot]() {
        self->drainSnapshot(slot);
    }, Qt::QueuedConnection);
}

void AsrCaptureBackend::drainSnapshot(int slot)
{
    QJsonObject root;
    if (!m_snapshots->takePending(slot, &root)) {
        return;
    }
    deliverSnapshot(slot, root);
}

void AsrCaptureBackend::deliverSnapshot(int slot, const QJsonObject &root)
{
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    const AsrSnapshotRouter::RouteContext ctx{
        m_pool.slotSessionId[slot],
        slot == m_pool.activeSlot,
        m_pool.awaitingStart[slot],
        m_pool.draining[slot],
    };
    const AsrSnapshotRouter::RouteResult result = m_snapshots->route(slot, root, ctx);

    if (result.staleLog) {
        const quint64 sessionId = static_cast<quint64>(
            root.value(QStringLiteral("session_id")).toDouble(0));
        const QString state = root.value(QStringLiteral("state")).toString();
        const QJsonArray committedTail = root.value(QStringLiteral("committed_tail")).toArray();
        const QString composingText =
            root.value(QStringLiteral("composing")).toObject()
                .value(QStringLiteral("text")).toString();
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("snapshot_drop")},
            {QStringLiteral("reason"), QStringLiteral("stale_session")},
            {QStringLiteral("slot"), slot},
            {QStringLiteral("got"), static_cast<double>(sessionId)},
            {QStringLiteral("want"), static_cast<double>(m_pool.slotSessionId[slot])},
            {QStringLiteral("state"), state},
            {QStringLiteral("has_payload"),
             !committedTail.isEmpty() || !composingText.isEmpty()},
        });
    }
    if (result.droppedStaleIdle) {
        // 待启动窗口里先到的旧 idle：过滤正确，但过去只在 qInfo 里留一行，
        // 机器查不到。这里和 stale_session 用同一个 evt，靠 reason 区分。
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("snapshot_drop")},
            {QStringLiteral("reason"), QStringLiteral("stale_idle")},
            {QStringLiteral("slot"), slot},
            {QStringLiteral("got"), static_cast<double>(
                 root.value(QStringLiteral("session_id")).toDouble(0))},
            {QStringLiteral("want"), static_cast<double>(m_pool.slotSessionId[slot])},
        });
        qInfo().noquote() << "voice-ui: drop stale idle slot" << slot
                          << QDateTime::currentMSecsSinceEpoch();
        return;
    }
    if (!result.accepted) {
        probeEvent(QJsonObject{
            {QStringLiteral("evt"), QStringLiteral("snapshot_drop")},
            {QStringLiteral("reason"), QStringLiteral("unrouted")},
            {QStringLiteral("slot"), slot},
            {QStringLiteral("got"), static_cast<double>(
                 root.value(QStringLiteral("session_id")).toDouble(0))},
            {QStringLiteral("state"),
             root.value(QStringLiteral("state")).toString()},
        });
        return;
    }

    if (result.clearAwaitingStart) {
        m_pool.awaitingStart[slot] = false;
    }
    if (result.emitSnapshot) {
        // 快照已在 ASR 回调线程解析；这里只做槽位文本/状态和 UI 投递。
        emit snapshotObject(root);
    }
    if (result.clearTaskActive) {
        m_pool.taskActive[slot] = false;
    }
    if (result.deferredFinal) {
        // 空文本也要回一帧，让 Controller 清掉该槽的 deferred target；否则旧 target
        // 会一直挂着，下一次热切换还会误以为是同一条旧会话。
        emit deferredFinal(slot, result.deferredText);
    }
    if (result.clearDraining) {
        m_pool.draining[slot] = false;
    }
    if (result.prewarm) {
        prewarmSlot(slot);
    }
}

void AsrCaptureBackend::onLog(int level, const char *msg, size_t len)
{
    // 只上报警告/错误，避免把识别内容或调试细节写进宿主日志。
    if (level < QWEN_ASR_LOG_WARN) {
        return;
    }
    const QByteArray text(msg, static_cast<int>(len));
    qWarning().noquote() << "asr-log[" << level << "] " << text;
}

void AsrCaptureBackend::onSnapshot(int slot, const char *snapshot, size_t len)
{
    if (!snapshot) {
        return;
    }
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
    enqueueSnapshot(slot, root, important);
}

} // namespace voice::ui
