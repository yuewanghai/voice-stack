#include "asr_capture_backend.h"

#include <QByteArray>
#include <QDateTime>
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
    QJsonObject captureConfig = readJsonEnv("QWEN_CAPTURE_CFG");
    if (captureConfig.isEmpty()) {
        // 8 s 必须覆盖“旧 final + commit + 下一段 run-task”的最坏窗口；
        // 仅 1024 ms 会在预开麦等待时触发 capture 的 1014 自止损。
        captureConfig.insert(QStringLiteral("ring_ms"), 8192);
        captureConfig.insert(QStringLiteral("preroll_ms"), 256);
    }

    const QByteArray asrBytes = compact(asrConfig);
    const QByteArray captureBytes = compact(captureConfig);

    int rc = qwen_asr_create(asrBytes.constData(), &AsrCaptureBackend::snapshotCallback,
                             &AsrCaptureBackend::logCallback, this, &m_asr);
    if (rc != 0 || !m_asr) {
        if (error) {
            *error = QStringLiteral("qwen_asr_create failed rc=%1").arg(rc);
        }
        return false;
    }

    rc = qwen_capture_create(captureBytes.constData(), &m_capture);
    if (rc != 0 || !m_capture) {
        if (error) {
            *error = QStringLiteral("qwen_capture_create failed rc=%1").arg(rc);
        }
        qwen_asr_destroy(m_asr);
        m_asr = nullptr;
        return false;
    }

    rc = qwen_capture_bind(m_capture, m_asr);
    if (rc != 0) {
        if (error) {
            *error = QStringLiteral("qwen_capture_bind failed rc=%1").arg(rc);
        }
        qwen_capture_destroy(m_capture);
        m_capture = nullptr;
        qwen_asr_destroy(m_asr);
        m_asr = nullptr;
        return false;
    }

    return true;
}

void AsrCaptureBackend::shutdown()
{
    if (m_capture) {
        qwen_capture_end(m_capture);
        qwen_capture_destroy(m_capture);
        m_capture = nullptr;
    }
    if (m_asr) {
        const QByteArray cancel = simpleCommand("cancel");
        qwen_asr_dispatch(m_asr, cancel.constData(), static_cast<size_t>(cancel.size()));
        qwen_asr_destroy(m_asr);
        m_asr = nullptr;
    }
    m_active = false;
    m_prearmed = false;
}

int AsrCaptureBackend::beginSession()
{
    if (!m_asr || !m_capture) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    if (m_prearmed) {
        m_prearmed = false;
        const QByteArray start = startCommand();
        qInfo().noquote() << "voice-ui: evt asr_dispatch_start" << QDateTime::currentMSecsSinceEpoch();
        const int rc = qwen_asr_dispatch(m_asr, start.constData(), static_cast<size_t>(start.size()));
        qInfo().noquote() << "voice-ui: evt asr_dispatch_return" << QDateTime::currentMSecsSinceEpoch();
        qInfo("voice-ui: asr start dispatch rc=%d (prearmed)", rc);
        if (rc != 0) {
            qwen_capture_end(m_capture);
            return rc;
        }
        m_active = true;
        return 0;
    }

    qInfo().noquote() << "voice-ui: evt capture_begin_call" << QDateTime::currentMSecsSinceEpoch();
    int rc = qwen_capture_begin(m_capture, "ui-session");
    qInfo().noquote() << "voice-ui: evt capture_begin_return" << QDateTime::currentMSecsSinceEpoch();
    if (rc != 0) {
        qWarning("voice-ui: capture_begin failed rc=%d", rc);
        return rc;
    }

    const QByteArray start = startCommand();
    qInfo().noquote() << "voice-ui: evt asr_dispatch_start" << QDateTime::currentMSecsSinceEpoch();
    rc = qwen_asr_dispatch(m_asr, start.constData(), static_cast<size_t>(start.size()));
    qInfo().noquote() << "voice-ui: evt asr_dispatch_return" << QDateTime::currentMSecsSinceEpoch();
    qInfo("voice-ui: asr start dispatch rc=%d", rc);
    if (rc != 0) {
        qwen_capture_end(m_capture);
        return rc;
    }

    m_active = true;
    return 0;
}

int AsrCaptureBackend::prearmSession()
{
    if (!m_asr || !m_capture || m_active) {
        return 0;
    }
    if (m_prearmed) {
        return 0;
    }

    qInfo().noquote() << "voice-ui: evt capture_prearm_begin" << QDateTime::currentMSecsSinceEpoch();
    const int rc = qwen_capture_begin(m_capture, "ui-session-prearm");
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
    m_prearmed = false;
}

int AsrCaptureBackend::endAndStop()
{
    if (!m_asr || !m_capture || !m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    qwen_capture_end(m_capture);
    char cbuf[2048];
    size_t clen = sizeof(cbuf);
    if (qwen_capture_stats(m_capture, cbuf, &clen) == 0) {
        qInfo().noquote() << "voice-ui: capture-stats" << QByteArray(cbuf, static_cast<int>(clen));
    }
    const QByteArray stop = simpleCommand("stop");
    const int rc = qwen_asr_dispatch(m_asr, stop.constData(), static_cast<size_t>(stop.size()));
    qInfo("voice-ui: asr stop dispatch rc=%d", rc);
    m_active = false;
    return rc;
}

int AsrCaptureBackend::cancel()
{
    if (!m_asr || !m_capture) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    qwen_capture_end(m_capture);
    const QByteArray cancel = simpleCommand("cancel");
    const int rc = qwen_asr_dispatch(m_asr, cancel.constData(), static_cast<size_t>(cancel.size()));
    m_active = false;
    m_prearmed = false;
    return rc;
}

int AsrCaptureBackend::lease()
{
    if (!m_asr || !m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const QByteArray lease = simpleCommand("lease");
    const int rc = qwen_asr_dispatch(m_asr, lease.constData(), static_cast<size_t>(lease.size()));
    if (rc != 0) {
        qWarning("voice-ui: asr lease rc=%d", rc);
    }
    return rc;
}

QString AsrCaptureBackend::statsJson() const
{
    if (!m_asr) {
        return QStringLiteral("{}");
    }
    char buffer[4096];
    size_t len = sizeof(buffer);
    if (qwen_asr_stats(m_asr, buffer, &len) != 0) {
        return QStringLiteral("{}");
    }
    return QString::fromUtf8(buffer, static_cast<int>(len));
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
    auto *self = static_cast<AsrCaptureBackend *>(ud);
    if (!self || !snapshot) {
        return;
    }
    const QString json = QString::fromUtf8(snapshot, static_cast<int>(len));
    QMetaObject::invokeMethod(self, [self, json]() {
        emit self->snapshotJson(json);
    }, Qt::QueuedConnection);
}

} // namespace voice::ui
