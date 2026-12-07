#include "asr_capture_backend.h"

#include <QByteArray>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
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

QByteArray startCommand()
{
    QJsonObject task;
    task.insert(QStringLiteral("name"), QStringLiteral("ui-session"));

    QJsonObject cmd;
    cmd.insert(QStringLiteral("cmd"), QStringLiteral("start"));
    cmd.insert(QStringLiteral("task"), task);
    cmd.insert(QStringLiteral("lease_ms"), 3000);
    return compact(cmd);
}

QByteArray simpleCommand(const char *name)
{
    QJsonObject cmd;
    cmd.insert(QStringLiteral("cmd"), QString::fromLatin1(name));
    return compact(cmd);
}

} // namespace

AsrCaptureBackend::AsrCaptureBackend(QObject *parent)
    : VoiceBackend(parent)
{
    m_ctx[0] = HandleCtx{this, 0};
    m_ctx[1] = HandleCtx{this, 1};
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

    QJsonObject asrConfig = readJsonEnv("QWEN_ASR_CFG");
    if (asrConfig.isEmpty()) {
        asrConfig.insert(QStringLiteral("api_key"),
                         QString::fromUtf8(qgetenv("DASHSCOPE_API_KEY")));
        asrConfig.insert(QStringLiteral("endpoint"),
                         QString::fromUtf8(qgetenv("QWEN_ASR_ENDPOINT")));
    }
    // 显式 prewarm 需要会话层配置允许；只作用于备用句柄的握手，不影响主任务。
    asrConfig.insert(QStringLiteral("prewarm_connection"), true);
    QJsonObject captureConfig = readJsonEnv("QWEN_CAPTURE_CFG");
    if (captureConfig.isEmpty()) {
        // 8 s 必须覆盖“旧 final + commit + 下一段 run-task”的最坏窗口；
        // 仅 1024 ms 会在预开麦等待时触发 capture 的 1014 自止损。
        captureConfig.insert(QStringLiteral("ring_ms"), 8192);
        captureConfig.insert(QStringLiteral("preroll_ms"), 256);
    }

    const QByteArray asrBytes = compact(asrConfig);
    const QByteArray captureBytes = compact(captureConfig);

    for (int slot = 0; slot < 2; ++slot) {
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
        for (int i = 0; i < 2; ++i) {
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
        for (int i = 0; i < 2; ++i) {
            qwen_asr_destroy(m_asr[i]);
            m_asr[i] = nullptr;
        }
        return false;
    }

    // 备用句柄先握手，不 run-task；是否可切换由 stats 的 prewarm_ready 决定。
    prewarmSlot(m_spareSlot);
    m_spareReadyFallback = QDateTime::currentMSecsSinceEpoch() + 1500;
    return true;
}

void AsrCaptureBackend::shutdown()
{
    if (m_capture) {
        qwen_capture_end(m_capture);
        qwen_capture_destroy(m_capture);
        m_capture = nullptr;
    }
    const QByteArray cancel = simpleCommand("cancel");
    for (int i = 0; i < 2; ++i) {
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
    m_taskActive[0] = m_taskActive[1] = false;
    m_drainingSlot = -1;
}

bool AsrCaptureBackend::canStartOverlap() const
{
    if (!m_asr[0] || !m_asr[1] || !m_capture) {
        return false;
    }
    const bool ready = (m_spareSlot >= 0) && slotPrewarmReady(m_spareSlot);
    qDebug().noquote() << "voice-ui: overlap_gate"
                       << "drain" << m_drainingSlot
                       << "spare" << m_spareSlot
                       << "active" << m_activeSlot
                       << "taskA" << m_taskActive[m_activeSlot]
                       << "taskS" << (m_spareSlot >= 0 ? m_taskActive[m_spareSlot] : -1)
                       << "ready" << ready;
    if (m_drainingSlot >= 0 || m_spareSlot < 0) {
        return false;
    }
    if (m_spareSlot == m_activeSlot || m_taskActive[m_spareSlot]) {
        return false;
    }
    if (!m_taskActive[m_activeSlot]) {
        return false;
    }
    if (slotPrewarmReady(m_spareSlot)) {
        return true;
    }
    // 旧库没有 prewarm_ready 字段时不能永久堵死热切换；只在字段缺失时用兜底。
    char buffer[4096];
    size_t len = sizeof(buffer);
    if (qwen_asr_stats(m_asr[m_spareSlot], buffer, &len) != 0) {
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
    if (doc.object().contains(QStringLiteral("prewarm_ready"))) {
        return false;
    }
    return QDateTime::currentMSecsSinceEpoch() >= m_spareReadyFallback;
}

bool AsrCaptureBackend::slotPrewarmReady(int slot) const
{
    if (slot < 0 || slot > 1 || !m_asr[slot]) {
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
    if (!m_asr[0] || !m_asr[1] || !m_capture) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    // 旧任务还在收尾、备用句柄已预连接：不结束采集，直接路由到备用句柄。
    const bool overlap = canStartOverlap();
    if (overlap) {
        const int oldSlot = m_activeSlot;
        const int nextSlot = m_spareSlot;
        m_drainingSlot = oldSlot;
        m_activeSlot = nextSlot;
        m_spareSlot = -1;
        resetSlotText(nextSlot);

        int rc = 0;
        if (m_captureRecording) {
            rc = routeTo(nextSlot);
            if (rc != 0) {
                qWarning("voice-ui: capture route to slot %d failed rc=%d", nextSlot, rc);
                m_activeSlot = oldSlot;
                m_drainingSlot = -1;
                m_spareSlot = nextSlot;
                m_active = false;
                return rc;
            }
        } else {
            rc = beginCaptureOn(nextSlot);
            if (rc != 0) {
                qWarning("voice-ui: capture begin on slot %d failed rc=%d", nextSlot, rc);
                m_activeSlot = oldSlot;
                m_drainingSlot = -1;
                m_spareSlot = nextSlot;
                m_active = false;
                return rc;
            }
        }

        qInfo().noquote() << "voice-ui: evt overlap_switch" << QDateTime::currentMSecsSinceEpoch();
        const QByteArray start = startCommand();
        qInfo().noquote() << "voice-ui: evt asr_dispatch_start" << QDateTime::currentMSecsSinceEpoch();
        rc = dispatchSlot(nextSlot, start);
        qInfo().noquote() << "voice-ui: evt asr_dispatch_return" << QDateTime::currentMSecsSinceEpoch();
        qInfo("voice-ui: asr start dispatch rc=%d (overlap slot=%d)", rc, nextSlot);
        if (rc != 0) {
            qwen_capture_end(m_capture);
            m_captureRecording = false;
            m_activeSlot = oldSlot;
            m_drainingSlot = -1;
            m_spareSlot = nextSlot;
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
        rc = beginCaptureOn(slot);
        if (rc != 0) {
            qWarning("voice-ui: capture_begin failed rc=%d", rc);
            return rc;
        }
    }

    resetSlotText(slot);
    const QByteArray start = startCommand();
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
    if (!m_asr[0] || !m_capture || m_active) {
        return 0;
    }
    if (m_prearmed || m_captureRecording) {
        m_prearmed = true;
        return 0;
    }

    qInfo().noquote() << "voice-ui: evt capture_prearm_begin" << QDateTime::currentMSecsSinceEpoch();
    const int rc = beginCaptureOn(m_activeSlot);
    qInfo().noquote() << "voice-ui: evt capture_prearm_return" << QDateTime::currentMSecsSinceEpoch();
    if (rc != 0) {
        qWarning("voice-ui: capture prearm failed rc=%d", rc);
        return rc;
    }
    qInfo("voice-ui: capture prearm ok");
    m_prearmed = true;
    return 0;
}

void AsrCaptureBackend::discardPrearm()
{
    if (!m_prearmed || m_active || !m_capture) {
        return;
    }
    qwen_capture_end(m_capture);
    m_captureRecording = false;
    m_prearmed = false;
}

int AsrCaptureBackend::endAndStop()
{
    if (!m_capture || !m_active || m_activeSlot < 0 || !m_asr[m_activeSlot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    qwen_capture_end(m_capture);
    m_captureRecording = false;
    char cbuf[2048];
    size_t clen = sizeof(cbuf);
    if (qwen_capture_stats(m_capture, cbuf, &clen) == 0) {
        qInfo().noquote() << "voice-ui: capture-stats" << QByteArray(cbuf, static_cast<int>(clen));
    }
    const QByteArray stop = simpleCommand("stop");
    const int rc = dispatchSlot(m_activeSlot, stop);
    qInfo("voice-ui: asr stop dispatch rc=%d (slot=%d)", rc, m_activeSlot);
    m_active = false;
    m_prearmed = false;
    return rc;
}

int AsrCaptureBackend::cancel()
{
    if (!m_capture || !m_asr[0]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    qwen_capture_end(m_capture);
    m_captureRecording = false;
    const QByteArray cancel = simpleCommand("cancel");
    for (int slot = 0; slot < 2; ++slot) {
        if (m_asr[slot]) {
            dispatchSlot(slot, cancel);
            m_taskActive[slot] = false;
        }
    }
    m_active = false;
    m_prearmed = false;
    m_drainingSlot = -1;
    m_awaitingStart[0] = m_awaitingStart[1] = false;
    if (m_spareSlot < 0) {
        m_spareSlot = 1 - m_activeSlot;
        prewarmSlot(m_spareSlot);
        m_spareReadyFallback = QDateTime::currentMSecsSinceEpoch() + 1500;
    }
    return 0;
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
    if (slot < 0 || slot > 1 || !m_asr[slot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    return qwen_asr_dispatch(m_asr[slot], cmd.constData(), static_cast<size_t>(cmd.size()));
}

int AsrCaptureBackend::routeTo(int slot)
{
    if (slot < 0 || slot > 1 || !m_capture || !m_asr[slot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    return qwen_capture_route(m_capture, m_asr[slot]);
}

int AsrCaptureBackend::beginCaptureOn(int slot)
{
    if (slot < 0 || slot > 1 || !m_capture || !m_asr[slot]) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_captureRecording) {
        return routeTo(slot);
    }
    int rc = qwen_capture_bind(m_capture, m_asr[slot]);
    if (rc != 0) {
        return rc;
    }
    qInfo().noquote() << "voice-ui: evt capture_begin_call" << QDateTime::currentMSecsSinceEpoch();
    rc = qwen_capture_begin(m_capture, "ui-session");
    qInfo().noquote() << "voice-ui: evt capture_begin_return" << QDateTime::currentMSecsSinceEpoch();
    if (rc == 0) {
        m_captureRecording = true;
    }
    return rc;
}

void AsrCaptureBackend::prewarmSlot(int slot)
{
    if (slot < 0 || slot > 1 || !m_asr[slot]) {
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
    if (slot < 0 || slot > 1) {
        return;
    }
    m_text[slot].clear();
    m_lastComposing[slot].clear();
    m_sids[slot].clear();
}

void AsrCaptureBackend::noteSnapshotText(int slot, const QJsonObject &root)
{
    if (slot < 0 || slot > 1) {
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

void AsrCaptureBackend::onHandleSnapshot(int slot, const QString &json)
{
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return;
    }
    const QJsonObject root = doc.object();
    const QString state = root.value(QStringLiteral("state")).toString();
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
        emit snapshotJson(json);
    }

    if (state == QStringLiteral("idle") || state == QStringLiteral("failed")) {
        m_taskActive[slot] = false;
    }

    if (slot == m_drainingSlot && (state == QStringLiteral("idle")
                                   || state == QStringLiteral("failed"))) {
        // 空文本也要回一帧，让 Controller 清掉 deferredPending；否则旧 target
        // 会一直挂着，下一次热切换还会误以为是同一条旧会话。
        const QString text = state == QStringLiteral("idle") ? m_text[slot].trimmed() : QString();
        emit deferredFinal(text);
        m_drainingSlot = -1;
        m_spareSlot = slot;
        m_awaitingStart[slot] = false;
        prewarmSlot(slot);
        m_spareReadyFallback = QDateTime::currentMSecsSinceEpoch() + 1500;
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
    const QString json = QString::fromUtf8(snapshot, static_cast<int>(len));
    QMetaObject::invokeMethod(self, [self, slot, json]() {
        self->onHandleSnapshot(slot, json);
    }, Qt::QueuedConnection);
}

} // namespace voice::ui
