#include "mock_backend.h"

#include <QByteArray>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

namespace voice::ui {

namespace {
const char *kFinalText = "你好，这是语音输入的测试文本。";
const char *kPartials[] = {
    "你好，",
    "你好，这是语音输入",
    "你好，这是语音输入的测试文本",
};

QString finalTextOverride()
{
    const QByteArray override = qgetenv("VOICE_MOCK_FINAL_TEXT");
    return override.isEmpty() ? QString::fromUtf8(kFinalText)
                              : QString::fromUtf8(override);
}
} // namespace

MockBackend::MockBackend(QObject *parent)
    : VoiceBackend(parent)
{
    m_streamTimer.setParent(this);
    m_partialTimer.setParent(this);
    m_finishTimer.setParent(this);
    m_streamTimer.setSingleShot(true);
    m_finishTimer.setSingleShot(true);
    m_partialTimer.setInterval(420);

    connect(&m_streamTimer, &QTimer::timeout, this, &MockBackend::startStreaming);
    connect(&m_partialTimer, &QTimer::timeout, this, &MockBackend::tickPartial);
    connect(&m_finishTimer, &QTimer::timeout, this, &MockBackend::finishToIdle);
}

bool MockBackend::initialize(QString *error)
{
    if (error) {
        error->clear();
    }
    return true;
}

void MockBackend::shutdown()
{
    m_streamTimer.stop();
    m_partialTimer.stop();
    m_finishTimer.stop();
    m_active = false;
    m_prearmed = false;
}

int MockBackend::beginSessionRapid()
{
    logCall(QStringLiteral("begin_session_rapid"));
    return beginSession();
}

int MockBackend::beginSession()
{
    if (m_active) {
        return 1003;
    }
    if (m_prearmed) {
        logCall(QStringLiteral("dispatch_start"));
        qInfo().noquote() << "voice-ui: evt asr_dispatch_start" << QDateTime::currentMSecsSinceEpoch();
        qInfo().noquote() << "voice-ui: evt asr_dispatch_return" << QDateTime::currentMSecsSinceEpoch();
        m_prearmed = false;
    } else {
        logCall(QStringLiteral("capture_begin"));
        qInfo().noquote() << "voice-ui: evt capture_begin_call" << QDateTime::currentMSecsSinceEpoch();
        qInfo().noquote() << "voice-ui: evt capture_begin_return" << QDateTime::currentMSecsSinceEpoch();
        logCall(QStringLiteral("dispatch_start"));
        qInfo().noquote() << "voice-ui: evt asr_dispatch_start" << QDateTime::currentMSecsSinceEpoch();
        qInfo().noquote() << "voice-ui: evt asr_dispatch_return" << QDateTime::currentMSecsSinceEpoch();
    }
    m_active = true;
    m_cancelPending = false;
    m_ending = false;
    ++m_taskSerial;
    m_task = QStringLiteral("mock-%1").arg(m_taskSerial);
    m_seq = 0;
    m_stateSeq = 0;
    m_partialTick = 0;

    publish(m_startWithIdleSnapshot ? QStringLiteral("idle") : QStringLiteral("starting"),
            QString(), QString(), 0, 0);
    if (!m_neverStreaming) {
        m_streamTimer.start(120);
    }
    return 0;
}

int MockBackend::prearmSession()
{
    if (m_active || m_prearmed) {
        return 0;
    }
    logCall(QStringLiteral("capture_arm"));
    qInfo().noquote() << "voice-ui: evt capture_prearm_begin" << QDateTime::currentMSecsSinceEpoch();
    qInfo().noquote() << "voice-ui: evt capture_prearm_return" << QDateTime::currentMSecsSinceEpoch();
    m_prearmed = true;
    return 0;
}

void MockBackend::discardPrearm()
{
    if (!m_prearmed || m_active) {
        return;
    }
    logCall(QStringLiteral("capture_end"));
    m_prearmed = false;
}

int MockBackend::endAndStop()
{
    return endAndStopWithTail(256);
}

int MockBackend::endAndStopWithTail(int tailMs)
{
    logCall(QStringLiteral("capture_end_tail_%1").arg(tailMs));
    logCall(QStringLiteral("dispatch_stop"));
    m_streamTimer.stop();
    m_partialTimer.stop();
    m_active = false;
    m_ending = true;

    publish(QStringLiteral("finishing"), QString(), QString(), 0, 0);
    m_finishTimer.start(140);
    return 0;
}

int MockBackend::endAndStopNow()
{
    logCall(QStringLiteral("capture_end_now"));
    logCall(QStringLiteral("dispatch_stop"));
    m_streamTimer.stop();
    m_partialTimer.stop();
    m_active = false;
    m_ending = true;
    publish(QStringLiteral("finishing"), QString(), QString(), 0, 0);
    m_finishTimer.start(140);
    return 0;
}

int MockBackend::discardActive()
{
    logCall(QStringLiteral("discard_active"));
    m_streamTimer.stop();
    m_partialTimer.stop();
    m_finishTimer.stop();
    m_active = false;
    m_prearmed = false;
    publish(QStringLiteral("idle"), QString(), QString(), 0, 0);
    return 0;
}

int MockBackend::cancel()
{
    logCall(QStringLiteral("capture_end"));
    logCall(QStringLiteral("dispatch_cancel"));
    m_streamTimer.stop();
    m_partialTimer.stop();
    m_finishTimer.stop();
    m_active = false;
    m_prearmed = false;
    if (m_deferCancel) {
        m_cancelPending = true;
        return 0;
    }
    publish(QStringLiteral("idle"), QString(), QString(), 0, 0);
    return 0;
}

void MockBackend::completeCancel()
{
    if (!m_cancelPending) {
        return;
    }
    m_cancelPending = false;
    publish(QStringLiteral("idle"), QString(), QString(), 0, 0);
}

int MockBackend::lease()
{
    logCall(QStringLiteral("dispatch_lease"));
    return 0;
}

QString MockBackend::statsJson() const
{
    return QStringLiteral("{\"sent_frames\":0,\"queue_depth\":0,\"mock\":true}");
}

void MockBackend::logCall(const QString &call)
{
    m_calls.append(call);
}

void MockBackend::publishFailure(int code, const QString &detail)
{
    m_streamTimer.stop();
    m_partialTimer.stop();
    m_finishTimer.stop();
    m_active = false;
    publish(QStringLiteral("failed"), QString(), QString(), 0, 0, code, detail);
}

void MockBackend::publishFinishing(const QString &finalText)
{
    m_streamTimer.stop();
    m_partialTimer.stop();
    m_finishTimer.stop();
    publish(QStringLiteral("finishing"), QString(), finalText, 0, 0);
}

void MockBackend::publish(const QString &state,
                          const QString &composing,
                          const QString &finalText,
                          int endedSeq,
                          int committedTotal,
                          int errorCode,
                          const QString &errorDetail)
{
    QJsonObject root;
    root.insert(QStringLiteral("v"), 1);
    root.insert(QStringLiteral("seq"), ++m_seq);
    root.insert(QStringLiteral("task"), m_task);
    root.insert(QStringLiteral("state"), state);
    root.insert(QStringLiteral("state_seq"), ++m_stateSeq);
    root.insert(QStringLiteral("committed_total"), committedTotal);
    root.insert(QStringLiteral("ended_seq"), endedSeq);
    if (errorCode > 0) {
        QJsonObject e;
        e.insert(QStringLiteral("code"), errorCode);
        e.insert(QStringLiteral("msg"), errorDetail);
        root.insert(QStringLiteral("last_error"), e);
    } else {
        root.insert(QStringLiteral("last_error"), QJsonValue::Null);
    }
    m_levelValue = state == QStringLiteral("streaming") ? (3 + (m_partialTick % 9)) : 0;
    root.insert(QStringLiteral("level"), m_levelValue);

    if (composing.isEmpty()) {
        root.insert(QStringLiteral("composing"), QJsonValue::Null);
    } else {
        QJsonObject c;
        c.insert(QStringLiteral("sid"), 1);
        c.insert(QStringLiteral("text"), composing);
        root.insert(QStringLiteral("composing"), c);
    }

    QJsonArray tail;
    if (!finalText.isEmpty()) {
        QJsonObject s;
        s.insert(QStringLiteral("sid"), 1);
        s.insert(QStringLiteral("text"), finalText);
        tail.append(s);
    }
    root.insert(QStringLiteral("committed_tail"), tail);
    root.insert(QStringLiteral("truncated"), false);

    if (m_objectSnapshots) {
        emit snapshotObject(root);
    } else {
        emit snapshotJson(QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
    }
}

void MockBackend::startStreaming()
{
    if (!m_active) {
        return;
    }
    publish(QStringLiteral("streaming"), QString::fromUtf8(kPartials[0]), QString(), 0, 0);
    m_partialTimer.start();
}

void MockBackend::tickPartial()
{
    if (!m_active) {
        m_partialTimer.stop();
        return;
    }
    const int count = static_cast<int>(sizeof(kPartials) / sizeof(kPartials[0]));
    if (m_partialTick < count - 1) {
        ++m_partialTick;
        publish(QStringLiteral("streaming"), QString::fromUtf8(kPartials[m_partialTick]), QString(), 0, 0);
    } else {
        m_partialTimer.stop();
    }
}

void MockBackend::finishToIdle()
{
    m_partialTimer.stop();
    m_ending = false;
    publish(QStringLiteral("idle"), QString(), finalTextOverride(), 1, 1);
}

} // namespace voice::ui
