#include "voice_session_controller.h"

#include "session_core.h"
#include "broker/target_broker_server.h"
#include "threaded_text_delivery.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFileInfo>
#include <QMetaObject>
#include <QProcess>
#include <QSemaphore>
#include <QSharedPointer>
#include <QStandardPaths>
#include <QThread>

namespace voice::ui {

namespace {
// 跨线程执行并带超时。用 QueuedConnection + 信号量，而不是
// BlockingQueuedConnection：后者在控制线程卡住时会永久阻塞 GUI，
// 让退出流程没有机会打日志或强制收口。
bool runOnObjectAndWait(QObject *obj, std::function<void()> fn, int timeoutMs)
{
    if (!obj) {
        return true;
    }
    auto done = QSharedPointer<QSemaphore>::create();
    QMetaObject::invokeMethod(obj, [fn = std::move(fn), done]() {
        fn();
        done->release();
    }, Qt::QueuedConnection);
    return done->tryAcquire(1, timeoutMs);
}
} // namespace

VoiceSessionController::VoiceSessionController(VoiceBackend *backend,
                                               TextDelivery *delivery,
                                               QObject *parent)
    : QObject(parent)
    , m_backend(backend)
    , m_delivery(delivery)
{
    qRegisterMetaType<SessionUiState>("SessionUiState");
    m_core = new SessionCore(backend, delivery);
    connect(m_core, &SessionCore::uiStateChanged,
            this, &VoiceSessionController::applyCoreState);
    connect(m_core, &SessionCore::levelVisualChanged,
            this, &VoiceSessionController::applyVisualLevel);
    connect(m_core, &SessionCore::deliveryEvent,
            this, &VoiceSessionController::deliveryEvent);
    connect(m_core, &SessionCore::notice,
            this, &VoiceSessionController::notice);
    if (m_backend) {
        connect(m_backend, &VoiceBackend::captureSuspendedChanged,
                this, [this](bool suspended) {
                    if (m_captureSuspended == suspended)
                        return;
                    m_captureSuspended = suspended;
                    emit captureSuspendedChanged();
                });
    }
}

VoiceSessionController::~VoiceSessionController()
{
    shutdown();
}

bool VoiceSessionController::startControlThread()
{
    if (m_thread) {
        return true;
    }
    if (!m_core || !m_backend) {
        return false;
    }
    // moveToThread 要求对象没有 parent；有 parent 的对象只能先 detach。
    if (m_core->parent() || m_backend->parent()) {
        qWarning("voice-ui: control thread needs parentless core/backend");
        return false;
    }

    m_deliveryAdapter = new ThreadedTextDelivery(m_delivery);
    m_core->setDelivery(m_deliveryAdapter);

    m_thread = new QThread(this);
    m_thread->setObjectName(QStringLiteral("voice-session-control"));

    m_core->moveToThread(m_thread);
    m_backend->moveToThread(m_thread);
    m_deliveryAdapter->moveToThread(m_thread);
    if (m_brokerServer) {
        m_brokerServer->moveToThread(m_thread);
    }
    m_thread->start();
    return true;
}

bool VoiceSessionController::isControlThreadRunning() const
{
    return m_thread && m_thread->isRunning();
}

void VoiceSessionController::invokeOnCore(const std::function<void()> &fn)
{
    if (!m_core) {
        return;
    }
    if (isControlThreadRunning()) {
        QMetaObject::invokeMethod(m_core, [fn]() { fn(); }, Qt::QueuedConnection);
        return;
    }
    fn();
}

bool VoiceSessionController::initialize()
{
    if (!m_core) {
        return false;
    }

    bool ok = false;
    if (isControlThreadRunning()) {
        QMetaObject::invokeMethod(m_core, [this, &ok]() {
            ok = m_core->initialize();
        }, Qt::BlockingQueuedConnection);
        syncFromCore();
    } else {
        ok = m_core->initialize();
    }
    return ok;
}

void VoiceSessionController::attachBrokerServer(broker::TargetBrokerServer *server)
{
    m_brokerServer = server;
    if (!server || !m_core) {
        return;
    }
    // 连接在 attach 时建立；两边稍后一起 move 到控制线程，Qt 会自动变成直连。
    connect(server, &broker::TargetBrokerServer::pressReceived,
            m_core, [core = m_core](const TargetTicket &ticket, quint64 eventMonoMs) {
                if (!core) {
                    return;
                }
                core->setTargetTicket(ticket);
                core->onHotkeyPressedAt(eventMonoMs);
            });
    connect(server, &broker::TargetBrokerServer::releaseReceived,
            m_core, &SessionCore::onHotkeyReleasedAt);
    connect(server, &broker::TargetBrokerServer::focusOutReceived,
            m_core, [core = m_core](const QString &ticketId) {
                if (core) {
                    core->onFocusOut(ticketId);
                }
            });
    connect(server, &broker::TargetBrokerServer::cancelReceived,
            m_core, [core = m_core](const QString &ticketId) {
                if (core) {
                    core->onCancelForTicket(ticketId);
                }
            });
    connect(server, &broker::TargetBrokerServer::brokerDisconnected,
            m_core, &SessionCore::onBrokerDisconnected);
    connect(server, &broker::TargetBrokerServer::openSettingsReceived,
            this, [this]() {
                if (!openSettings())
                    qWarning("voice-ui: open settings hotkey could not launch settings");
            }, Qt::QueuedConnection);
}

void VoiceSessionController::shutdown()
{
    if (!m_core) {
        return;
    }

    if (isControlThreadRunning()) {
        // 先在控制线程里 delete core；析构函数会停定时器、关后端。
        const bool coreDeleted = runOnObjectAndWait(m_core, [core = m_core]() {
            delete core;
        }, 2500);
        m_core = nullptr;
        if (!coreDeleted) {
            qCritical("voice-ui: shutdown 等待控制线程删除 core 超时");
        }

        // 后端迁回 GUI 线程，保证 main 里的 unique_ptr 在 GUI 线程析构。
        if (m_backend) {
            QThread *guiThread = QThread::currentThread();
            if (!runOnObjectAndWait(m_backend, [backend = m_backend, guiThread]() {
                    backend->moveToThread(guiThread);
                }, 1500)) {
                qCritical("voice-ui: shutdown 迁移 backend 回 GUI 线程超时");
            }
        }

        if (m_brokerServer) {
            // broker 的 socket/notifier 也必须在 GUI 线程析构。
            QThread *guiThread = QThread::currentThread();
            if (!runOnObjectAndWait(m_brokerServer, [server = m_brokerServer, guiThread]() {
                    server->moveToThread(guiThread);
                }, 1500)) {
                qCritical("voice-ui: shutdown 迁移 broker 回 GUI 线程超时");
            }
            m_brokerServer = nullptr;
        }

        if (m_deliveryAdapter) {
            if (!runOnObjectAndWait(m_deliveryAdapter, [adapter = m_deliveryAdapter]() {
                    delete adapter;
                }, 1500)) {
                qCritical("voice-ui: shutdown 等待 delivery adapter 销毁超时");
            }
            m_deliveryAdapter = nullptr;
        }

        m_thread->quit();
        if (!m_thread->wait(3000)) {
            // 退出阶段不能无限等。终止线程是最后手段；此时不再访问它拥有的对象，
            // 让进程退出时由内核回收，避免 GUI 永远卡死。
            qCritical("voice-ui: shutdown 等待控制线程退出超时，强制终止");
            m_thread->terminate();
            m_thread->wait(1000);
        }
        delete m_thread;
        m_thread = nullptr;
        return;
    }

    m_core->shutdown();
    delete m_core;
    m_core = nullptr;
    delete m_deliveryAdapter;
    m_deliveryAdapter = nullptr;
}

void VoiceSessionController::applyVisualLevel(qreal level)
{
    if (qFuzzyCompare(m_level + 1.0, level + 1.0)) {
        return;
    }
    m_level = level;
    emit levelChanged();
}

void VoiceSessionController::applyCoreState(const SessionUiState &state)
{
    const bool stateDiff = m_state != state.sessionState;
    const bool partialDiff = m_partialText != state.partialText;
    const bool finalDiff = m_finalText != state.finalText;
    const bool elapsedDiff = m_elapsedMs != state.elapsedMs;
    const bool errorDiff = m_error.code != state.error.code
        || m_error.userText != state.error.userText
        || m_error.detail != state.error.detail
        || m_error.action != state.error.action;
    const bool deliveryDiff = m_deliveryOutcome != state.deliveryOutcome
        || m_deliveryDetail != state.deliveryDetail
        || m_lastDelivery.outcome != state.lastDelivery.outcome
        || m_lastDelivery.detail != state.lastDelivery.detail
        || m_lastDelivery.text != state.lastDelivery.text
        || m_lastDelivery.retryable != state.lastDelivery.retryable
        || m_lastDelivery.autoCopyAllowed != state.lastDelivery.autoCopyAllowed;
    const bool targetDiff = m_target.ticketId != state.target.ticketId
        || m_target.appId != state.target.appId
        || m_target.focusEpoch != state.target.focusEpoch
        || m_target.sensitive != state.target.sensitive
        || m_target.isValid() != state.target.isValid();

    m_state = state.sessionState;
    m_partialText = state.partialText;
    m_finalText = state.finalText;
    m_elapsedMs = state.elapsedMs;
    m_error = state.error;
    m_deliveryOutcome = state.deliveryOutcome;
    m_deliveryDetail = state.deliveryDetail;
    m_lastDelivery = state.lastDelivery;
    m_target = state.target;

    if (stateDiff) {
        emit stateChanged();
    }
    if (partialDiff) {
        emit partialChanged();
    }
    if (finalDiff) {
        emit finalTextChanged();
    }
    if (elapsedDiff) {
        emit elapsedChanged();
    }
    if (errorDiff) {
        emit errorChanged();
    }
    if (deliveryDiff) {
        emit deliveryUpdated();
    }
    if (targetDiff) {
        emit targetChanged();
    }
}

void VoiceSessionController::syncFromCore()
{
    if (!m_core) {
        return;
    }
    SessionUiState state;
    if (isControlThreadRunning()) {
        QMetaObject::invokeMethod(m_core, [this, &state]() {
            state = m_core->uiState();
        }, Qt::BlockingQueuedConnection);
    } else {
        state = m_core->uiState();
    }
    applyCoreState(state);
}

void VoiceSessionController::setTargetTicket(const TargetTicket &ticket)
{
    invokeOnCore([core = m_core, ticket]() {
        if (core) {
            core->setTargetTicket(ticket);
        }
    });
}

void VoiceSessionController::setMockTarget(const QString &appId, bool sensitive, int ttlMs)
{
    invokeOnCore([core = m_core, appId, sensitive, ttlMs]() {
        if (core) {
            core->setMockTarget(appId, sensitive, ttlMs);
        }
    });
}

void VoiceSessionController::onHotkeyPressed()
{
    invokeOnCore([core = m_core]() {
        if (core) {
            core->onHotkeyPressed();
        }
    });
}

void VoiceSessionController::onHotkeyPressedAt(quint64 eventMonoMs)
{
    invokeOnCore([core = m_core, eventMonoMs]() {
        if (core) {
            core->onHotkeyPressedAt(eventMonoMs);
        }
    });
}

void VoiceSessionController::onHotkeyReleased()
{
    invokeOnCore([core = m_core]() {
        if (core) {
            core->onHotkeyReleased();
        }
    });
}

void VoiceSessionController::onHotkeyReleasedAt(quint64 eventMonoMs)
{
    invokeOnCore([core = m_core, eventMonoMs]() {
        if (core) {
            core->onHotkeyReleasedAt(eventMonoMs);
        }
    });
}

void VoiceSessionController::onCancelForTicket(const QString &ticketId)
{
    invokeOnCore([core = m_core, ticketId]() {
        if (core) {
            core->onCancelForTicket(ticketId);
        }
    });
}

void VoiceSessionController::onCancel()
{
    invokeOnCore([core = m_core]() {
        if (core) {
            core->onCancel();
        }
    });
}

void VoiceSessionController::onFocusOut()
{
    invokeOnCore([core = m_core]() {
        if (core) {
            core->onFocusOut();
        }
    });
}

void VoiceSessionController::onFocusOut(const QString &ticketId)
{
    invokeOnCore([core = m_core, ticketId]() {
        if (core) {
            core->onFocusOut(ticketId);
        }
    });
}

void VoiceSessionController::onBrokerDisconnected()
{
    invokeOnCore([core = m_core]() {
        if (core) {
            core->onBrokerDisconnected();
        }
    });
}

void VoiceSessionController::retryDelivery()
{
    invokeOnCore([core = m_core]() {
        if (core) {
            core->retryDelivery();
        }
    });
}

void VoiceSessionController::copyCurrentText()
{
    invokeOnCore([core = m_core]() {
        if (core) {
            core->copyCurrentText();
        }
    });
}

void VoiceSessionController::dismissError()
{
    invokeOnCore([core = m_core]() {
        if (core) {
            core->dismissError();
        }
    });
}

bool VoiceSessionController::openSettings()
{
    QString binary = qEnvironmentVariable("VOICE_STACK_SETTINGS_BIN");
    if (binary.isEmpty() || !QFileInfo::exists(binary))
        binary = QStandardPaths::findExecutable(QStringLiteral("voice-stack-settings"));
    if (binary.isEmpty()) {
        const QString besideApp = QCoreApplication::applicationDirPath()
                                  + QStringLiteral("/voice-stack-settings");
        if (QFileInfo::exists(besideApp))
            binary = besideApp;
    }
    if (binary.isEmpty()) {
        const QString installed = QStringLiteral("/usr/local/bin/voice-stack-settings");
        if (QFileInfo::exists(installed))
            binary = installed;
    }
    if (binary.isEmpty()) {
        qWarning("voice-ui: voice-stack-settings not found");
        return false;
    }
    return QProcess::startDetached(binary, {});
}

void VoiceSessionController::setArmingTimeoutMs(int ms)
{
    invokeOnCore([core = m_core, ms]() {
        if (core) {
            core->setArmingTimeoutMs(ms);
        }
    });
}

void VoiceSessionController::setPrearmEnabled(bool enabled)
{
    invokeOnCore([core = m_core, enabled]() {
        if (core) {
            core->setPrearmEnabled(enabled);
        }
    });
}

} // namespace voice::ui
