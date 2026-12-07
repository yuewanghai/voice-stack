#include "asr_capture_backend.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QMetaObject>
#include <QString>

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
        captureConfig.insert(QStringLiteral("ring_ms"), 1024);
        captureConfig.insert(QStringLiteral("preroll_ms"), 256);
        captureConfig.insert(QStringLiteral("frame_ms"), 64);
    }

    const QByteArray asrBytes = compact(asrConfig);
    const QByteArray captureBytes = compact(captureConfig);

    int rc = qwen_asr_create(asrBytes.constData(), &AsrCaptureBackend::snapshotCallback,
                             nullptr, this, &m_asr);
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
}

int AsrCaptureBackend::beginSession()
{
    if (!m_asr || !m_capture) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    if (m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    int rc = qwen_capture_begin(m_capture, "ui-session");
    if (rc != 0) {
        return rc;
    }

    const QByteArray start = startCommand();
    rc = qwen_asr_dispatch(m_asr, start.constData(), static_cast<size_t>(start.size()));
    if (rc != 0) {
        qwen_capture_end(m_capture);
        return rc;
    }

    m_active = true;
    return 0;
}

int AsrCaptureBackend::endAndStop()
{
    if (!m_asr || !m_capture || !m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }

    qwen_capture_end(m_capture);
    const QByteArray stop = simpleCommand("stop");
    const int rc = qwen_asr_dispatch(m_asr, stop.constData(), static_cast<size_t>(stop.size()));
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
    return rc;
}

int AsrCaptureBackend::lease()
{
    if (!m_asr || !m_active) {
        return QWEN_ASR_ERR_INVALID_STATE;
    }
    const QByteArray lease = simpleCommand("lease");
    return qwen_asr_dispatch(m_asr, lease.constData(), static_cast<size_t>(lease.size()));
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
