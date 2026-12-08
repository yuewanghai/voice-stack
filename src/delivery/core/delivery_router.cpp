#include "delivery_router.h"

#include <QDateTime>
#include <QDebug>
#include <QPointer>

#include <algorithm>

namespace voice::delivery {

namespace {
Result makeResult(Outcome outcome, const QString &detail, const QString &text)
{
    Result result;
    result.outcome = outcome;
    result.detail = detail;
    result.text = text;
    result.retryable = outcome == Outcome::TargetUnavailable;
    result.autoCopyAllowed = outcome != Outcome::SensitiveBlocked
                             && outcome != Outcome::OutcomeUnknown
                             && outcome != Outcome::ClipboardUnavailable;
    return result;
}
} // namespace

DeliveryRouter::DeliveryRouter(QObject *parent)
    : QObject(parent)
{
}

DeliveryRouter::~DeliveryRouter()
{
    // 不在析构里回调：callback 可能反向引用 router 或已销毁的 UI。调用方在
    // 关闭时保证不再依赖未完成回调；正常路径仍由 finish() 保证恰好一次。
    for (auto &state : m_requests) {
        if (state->timer) {
            state->timer->stop();
        }
    }
    m_requests.clear();
}

void DeliveryRouter::addSink(std::shared_ptr<DeliverySink> sink)
{
    if (!sink) {
        return;
    }
    m_sinks.push_back(std::move(sink));
    std::stable_sort(m_sinks.begin(), m_sinks.end(),
                     [](const std::shared_ptr<DeliverySink> &a,
                        const std::shared_ptr<DeliverySink> &b) {
                         return sinkRolePriority(a->role()) < sinkRolePriority(b->role());
                     });
}

void DeliveryRouter::clearSinks()
{
    m_sinks.clear();
}

void DeliveryRouter::deliver(const QString &text,
                             const TargetLease &lease,
                             DeliveryCallback callback)
{
    auto state = std::make_shared<RequestState>();
    state->id = m_nextRequestId++;
    state->text = text;
    state->lease = lease;
    state->callback = std::move(callback);
    m_requests.insert(state->id, state);

    if (text.isEmpty()) {
        finish(state, makeResult(Outcome::None, QStringLiteral("空文本"), text));
        return;
    }

    // 敏感目标不自动写入、不自动复制；只有用户显式 copy() 才允许走剪贴板。
    if (lease.sensitive) {
        finish(state,
               makeResult(Outcome::SensitiveBlocked, QStringLiteral("敏感输入框"), text));
        return;
    }

    startAttempt(state, 0);
}

void DeliveryRouter::copy(const QString &text, DeliveryCallback callback)
{
    auto state = std::make_shared<RequestState>();
    state->id = m_nextRequestId++;
    state->text = text;
    state->callback = std::move(callback);
    state->lease.leaseId = QStringLiteral("manual-copy");
    state->lease.capturedAt = QDateTime::currentDateTimeUtc();
    state->lease.expiresAt = state->lease.capturedAt.addSecs(60);
    state->lease.editable = true;
    m_requests.insert(state->id, state);

    if (text.isEmpty()) {
        finish(state, makeResult(Outcome::None, QStringLiteral("空文本"), text));
        return;
    }

    int clipboardIndex = -1;
    for (int i = 0; i < static_cast<int>(m_sinks.size()); ++i) {
        if (m_sinks[i] && m_sinks[i]->role() == SinkRole::Clipboard) {
            clipboardIndex = i;
            break;
        }
    }
    if (clipboardIndex < 0) {
        finish(state,
               makeResult(Outcome::Unsupported, QStringLiteral("没有注册剪贴板后端"), text));
        return;
    }
    startAttempt(state, clipboardIndex);
}

void DeliveryRouter::startAttempt(const std::shared_ptr<RequestState> &state, int startIndex)
{
    if (!state || state->done) {
        return;
    }

    int index = startIndex;
    while (index < static_cast<int>(m_sinks.size())) {
        state->currentIndex = index;
        auto sink = m_sinks[index];
        if (!sink || !sink->isAvailable()) {
            state->lastFailure = makeResult(Outcome::Unsupported,
                                            QStringLiteral("%1 不可用").arg(
                                                sink ? sink->name() : QStringLiteral("sink")),
                                            state->text);
            ++index;
            continue;
        }

        const TargetLease::State leaseState = state->lease.stateAt();
        if (sink->requiresLiveTarget() && leaseState != TargetLease::State::Valid) {
            state->lastFailure = makeResult(Outcome::TargetUnavailable,
                                            QStringLiteral("%1 需要有效目标，当前为 %2")
                                                .arg(sink->name(),
                                                     leaseState == TargetLease::State::Stale
                                                         ? QStringLiteral("stale")
                                                         : (leaseState == TargetLease::State::Expired
                                                                ? QStringLiteral("expired")
                                                                : QStringLiteral("invalid"))),
                                            state->text);
            ++index;
            continue;
        }

        if (sink->requiresEditableTarget() && !state->lease.editable) {
            state->lastFailure = makeResult(Outcome::TargetUnavailable,
                                            QStringLiteral("%1 需要可编辑目标").arg(sink->name()),
                                            state->text);
            ++index;
            continue;
        }

        m_lastSinkName = sink->name();
        const int attemptIndex = index;

        if (sink->timeoutMs() > 0) {
            auto timer = new QTimer(this);
            timer->setSingleShot(true);
            state->timer = timer;
            QObject::connect(timer, &QTimer::timeout, this,
                             [this, state, attemptIndex, sink]() {
                                 Result timedOut = makeResult(
                                     sink->timeoutOutcome(),
                                     QStringLiteral("%1 超时").arg(sink->name()),
                                     state->text);
                                 handleAttemptResult(state, attemptIndex, timedOut);
                             });
            timer->start(sink->timeoutMs());
        }

        QPointer<DeliveryRouter> self(this);
        try {
            sink->deliver(state->text, state->lease,
                          [self, state, attemptIndex](const Result &result) {
                              if (self) {
                                  self->handleAttemptResult(state, attemptIndex, result);
                              }
                          });
        } catch (...) {
            handleAttemptResult(
                state, attemptIndex,
                makeResult(Outcome::OutcomeUnknown,
                           QStringLiteral("%1 抛异常").arg(sink->name()), state->text));
        }
        return;
    }

    if (state->lastFailure.outcome == Outcome::None) {
        finish(state,
               makeResult(Outcome::Unsupported, QStringLiteral("没有可用交付后端"), state->text));
    } else {
        finish(state, state->lastFailure);
    }
}

void DeliveryRouter::handleAttemptResult(const std::shared_ptr<RequestState> &state,
                                         int index,
                                         const Result &result)
{
    if (!state || state->done || index != state->currentIndex) {
        return;
    }

    if (state->timer) {
        state->timer->stop();
        state->timer->deleteLater();
        state->timer = nullptr;
    }

    Result normalized = result;
    if (normalized.text.isEmpty()) {
        normalized.text = state->text;
    }
    qInfo().noquote() << "voice-delivery: attempt" << m_lastSinkName
                      << static_cast<int>(normalized.outcome) << normalized.detail;

    switch (normalized.outcome) {
    case Outcome::Inserted:
    case Outcome::CopiedFallback:
        finish(state, normalized);
        return;
    case Outcome::SensitiveBlocked:
        finish(state, normalized);
        return;
    case Outcome::OutcomeUnknown:
        if (m_policy.stopOnOutcomeUnknown) {
            finish(state, normalized);
            return;
        }
        state->lastFailure = normalized;
        startAttempt(state, index + 1);
        return;
    case Outcome::TargetUnavailable:
        state->lastFailure = normalized;
        if (!m_policy.autoCopyOnTargetUnavailable) {
            finish(state, normalized);
            return;
        }
        startAttempt(state, index + 1);
        return;
    case Outcome::Unsupported:
        state->lastFailure = normalized;
        if (!m_policy.autoCopyOnUnsupported) {
            finish(state, normalized);
            return;
        }
        startAttempt(state, index + 1);
        return;
    case Outcome::ClipboardUnavailable: {
        QString detail = normalized.detail;
        if (!state->lastFailure.detail.isEmpty()) {
            detail = state->lastFailure.detail + QStringLiteral("; ") + detail;
        }
        finish(state,
               makeResult(Outcome::Unsupported,
                          detail.isEmpty() ? QStringLiteral("剪贴板不可用") : detail,
                          state->text));
        return;
    }
    case Outcome::None:
        state->lastFailure = normalized;
        startAttempt(state, index + 1);
        return;
    }
}

void DeliveryRouter::finish(const std::shared_ptr<RequestState> &state, const Result &result)
{
    if (!state || state->done) {
        return;
    }
    state->done = true;
    if (state->timer) {
        state->timer->stop();
        state->timer->deleteLater();
        state->timer = nullptr;
    }

    Result finalResult = result;
    if (finalResult.text.isEmpty()) {
        finalResult.text = state->text;
    }
    finalResult.retryable = finalResult.outcome == Outcome::TargetUnavailable;
    finalResult.autoCopyAllowed = finalResult.outcome != Outcome::SensitiveBlocked
                                   && finalResult.outcome != Outcome::OutcomeUnknown
                                   && finalResult.outcome != Outcome::ClipboardUnavailable;

    m_requests.remove(state->id);
    auto callback = state->callback;
    state->callback = nullptr;
    if (callback) {
        callback(finalResult);
    }
}

bool DeliveryRouter::shouldContinue(Outcome outcome) const
{
    switch (outcome) {
    case Outcome::TargetUnavailable:
        return m_policy.autoCopyOnTargetUnavailable;
    case Outcome::Unsupported:
        return m_policy.autoCopyOnUnsupported;
    default:
        return false;
    }
}

std::shared_ptr<DeliverySink> DeliveryRouter::sinkForRole(SinkRole role) const
{
    for (const auto &sink : m_sinks) {
        if (sink && sink->role() == role) {
            return sink;
        }
    }
    return nullptr;
}

} // namespace voice::delivery
