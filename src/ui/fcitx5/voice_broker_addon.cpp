#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/event.h>
#include <fcitx/inputcontext.h>
#include <fcitx/instance.h>
#include <fcitx-utils/capabilityflags.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/eventloopinterface.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/log.h>
#include <fcitx-utils/trackableobject.h>

#include "broker/broker_protocol.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QUuid>

#ifdef Q_FOREACH
#undef Q_FOREACH
#endif
#ifdef emit
#undef emit
#endif

#include <cerrno>
#include <cstring>
#include <memory>
#include <string>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifdef VOICE_HAVE_X11
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#endif

namespace {

using fcitx::AddonInstance;
using fcitx::AddonManager;
using fcitx::Event;
using fcitx::EventHandler;
using fcitx::EventSourceIO;
using fcitx::EventSourceTime;
using fcitx::IOEventFlag;
using fcitx::IOEventFlags;
using fcitx::InputContext;
using fcitx::InputContextEvent;
using fcitx::Instance;
using fcitx::KeyEvent;
using fcitx::Key;
using fcitx::TrackableObjectReference;

constexpr int kReconnectDelayUs = 1000 * 1000;
// Controller 的硬上限是 300 s；ticket 多留 30 s，避免长口述在 commit 前刚好过期。
constexpr int kTicketTtlSeconds = 330;
// X11 自动重复会成对发送 release+press。真实松键在 XQueryKeymap 里按键已经
// 抬起，可以立即上报；只有“物理键仍按下”的 release 才可能是自动重复，需要
// 等下一次 press 的服务器时间戳确认。确认窗口必须大于常见自动重复间隔。
constexpr int kAutoRepeatConfirmMs = 45;
// 自动重复的 release→press 间隔通常是 1–5 ms；超过这个值就视为用户真的
// 松开后又按了一次，必须切成两个 session。
constexpr int kRepeatPressMaxGapMs = 15;
// 单修饰键录音不能按下即触发：先观察 250 ms，期间出现任何其他键就判定为
// 普通快捷键（Ctrl+C、Alt+Tab），取消录音意图且不吞键。
constexpr int kModifierHoldMs = 300;
// 与 addon 同机的 CLOCK_MONOTONIC 毫秒。只用于计算物理按住时长，
// 不参与 wall-clock 展示；跨进程比较时两端都来自同一时钟。
quint64 monotonicMs()
{
    return fcitx::now(CLOCK_MONOTONIC) / 1000;
}
// 桌面弹窗/浏览器切窗可能造成短暂 FocusOut。给 400 ms 宽限：
// 同一 InputContext 在宽限内回来则继续本次录音，超过才向 UI 取消。
constexpr int kFocusGraceMs = 400;

Key parseHotkey(const QString &value)
{
    if (value == QLatin1String("Control"))
        return Key(FcitxKey_Control_L);
    if (value == QLatin1String("Alt"))
        return Key(FcitxKey_Alt_L);
    if (value == QLatin1String("Shift"))
        return Key(FcitxKey_Shift_L);
    if (value == QLatin1String("Super"))
        return Key(FcitxKey_Super_L);
    return Key(value.toStdString());
}

Key parseCancelHotkey(const QString &value)
{
    const QString trimmed = value.trimmed();
    const QString lower = trimmed.toLower();
    if (lower == QLatin1String("backspace") || lower == QLatin1String("back"))
        return Key(FcitxKey_BackSpace);
    if (lower == QLatin1String("control+backspace")
        || lower == QLatin1String("ctrl+backspace")) {
        return Key(FcitxKey_BackSpace, fcitx::KeyState::Ctrl);
    }
    if (lower == QLatin1String("escape") || lower == QLatin1String("esc"))
        return Key(FcitxKey_Escape);
    return Key(trimmed.toStdString());
}

bool keyMatches(const Key &event, const Key &configured)
{
    if (!configured.isValid())
        return false;
    if (configured.isModifier()) {
        const auto sym = configured.sym();
        if (sym == FcitxKey_Control_L || sym == FcitxKey_Control_R)
            return event.sym() == FcitxKey_Control_L || event.sym() == FcitxKey_Control_R;
        if (sym == FcitxKey_Alt_L || sym == FcitxKey_Alt_R)
            return event.sym() == FcitxKey_Alt_L || event.sym() == FcitxKey_Alt_R;
        if (sym == FcitxKey_Shift_L || sym == FcitxKey_Shift_R)
            return event.sym() == FcitxKey_Shift_L || event.sym() == FcitxKey_Shift_R;
        if (sym == FcitxKey_Super_L || sym == FcitxKey_Super_R
            || sym == FcitxKey_Meta_L || sym == FcitxKey_Meta_R)
            return event.sym() == FcitxKey_Super_L || event.sym() == FcitxKey_Super_R
                   || event.sym() == FcitxKey_Meta_L || event.sym() == FcitxKey_Meta_R;
    }
    return event.check(configured);
}

bool modifierOnlyConflict(const QString &a, const QString &b)
{
    auto modifierOnly = [](const QString &value) {
        return value == QLatin1String("Control") || value == QLatin1String("Alt")
               || value == QLatin1String("Shift") || value == QLatin1String("Super");
    };
    auto uses = [](const QString &value, const QString &modifier) {
        return value == modifier || value.startsWith(modifier + QLatin1Char('+'));
    };
    return (modifierOnly(a) && uses(b, a)) || (modifierOnly(b) && uses(a, b));
}

class VoiceBrokerAddon : public AddonInstance {
public:
    explicit VoiceBrokerAddon(AddonManager *manager)
        : m_instance(manager->instance())
    {
        if (!m_instance) {
            return;
        }
        loadHotkeys();
        m_keyWatcher = m_instance->watchEvent(
            fcitx::EventType::InputContextKeyEvent,
            fcitx::EventWatcherPhase::PreInputMethod,
            [this](Event &event) { onKeyEvent(event); });
        m_focusInWatcher = m_instance->watchEvent(
            fcitx::EventType::InputContextFocusIn,
            fcitx::EventWatcherPhase::PreInputMethod,
            [this](Event &event) { onFocusIn(event); });
        m_focusOutWatcher = m_instance->watchEvent(
            fcitx::EventType::InputContextFocusOut,
            fcitx::EventWatcherPhase::PreInputMethod,
            [this](Event &event) { onFocusOut(event); });
        m_capabilityWatcher = m_instance->watchEvent(
            fcitx::EventType::InputContextCapabilityChanged,
            fcitx::EventWatcherPhase::PreInputMethod,
            [this](Event &event) { onCapabilityChanged(event); });

        connectToUi();
    }

    ~VoiceBrokerAddon() override
    {
        disconnectFromUi();
#ifdef VOICE_HAVE_X11
        if (m_display) {
            XCloseDisplay(m_display);
        }
#endif
    }

private:
    void loadHotkeys()
    {
        QString root = QStandardPaths::writableLocation(QStandardPaths::ConfigLocation);
        if (root.isEmpty()) {
            root = QDir::homePath() + QStringLiteral("/.config");
        }
        QFile file(root + QStringLiteral("/voice-stack/settings.json"));
        QString recording = QStringLiteral("F8");
        QString settings = QStringLiteral("Control+Alt+V");
        QString cancel = QStringLiteral("Escape");
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
            if (doc.isObject()) {
                const QJsonObject object = doc.object();
                const QString value = object.value(QStringLiteral("recording_hotkey")).toString();
                if (!value.isEmpty())
                    recording = value;
                const QString settingsValue =
                    object.value(QStringLiteral("settings_hotkey")).toString();
                if (!settingsValue.isEmpty())
                    settings = settingsValue;
                const QString cancelValue =
                    object.value(QStringLiteral("cancel_hotkey")).toString();
                if (!cancelValue.isEmpty())
                    cancel = cancelValue;
            }
        }

        fcitx::Key recordingKey = parseHotkey(recording);
        if (!recordingKey.isValid())
            recordingKey = fcitx::Key(FcitxKey_F8);
        fcitx::Key settingsKey = parseHotkey(settings);
        // 设置键只用单个修饰键会在每次按 Ctrl/Alt 时弹窗，视为无效配置。
        if (!settingsKey.isValid() || settingsKey.isModifier())
            settingsKey = parseHotkey(QStringLiteral("Control+Alt+V"));
        if (modifierOnlyConflict(recording, settings))
            settingsKey = fcitx::Key();
        else if (settingsKey.normalize() == recordingKey.normalize())
            settingsKey = parseHotkey(QStringLiteral("Control+Alt+V"));
        if (settingsKey.normalize() == recordingKey.normalize()) {
            // 配置文件被手工改成同一个键时，宁可关闭设置键，也不要让录音键被抢走。
            settingsKey = fcitx::Key();
            FCITX_WARN() << "voicebroker: recording/settings hotkey collide; settings hotkey disabled";
        }
        fcitx::Key cancelKey = parseCancelHotkey(cancel);
        if (!cancelKey.isValid())
            cancelKey = fcitx::Key(FcitxKey_Escape);
        if (cancelKey.normalize() == recordingKey.normalize()
            || cancelKey.normalize() == settingsKey.normalize()) {
            cancelKey = fcitx::Key(FcitxKey_Escape);
            FCITX_WARN() << "voicebroker: cancel hotkey collides; fallback to Escape";
        }
        m_recordingKey = recordingKey.normalize();
        m_settingsKey = settingsKey.normalize();
        m_cancelKey = cancelKey.normalize();
        FCITX_INFO() << "voicebroker: hotkeys"
                     << m_recordingKey.toString().c_str()
                     << m_settingsKey.toString().c_str()
                     << m_cancelKey.toString().c_str();
    }

    void connectToUi()
    {
        if (m_fd >= 0) {
            return;
        }
        const QString path = voice::ui::broker::socketPath();
        const QByteArray nativePath = path.toLocal8Bit();

        sockaddr_un addr{};
        if (nativePath.size() >= static_cast<int>(sizeof(addr.sun_path))) {
            FCITX_ERROR() << "voicebroker: socket path too long" << path.toStdString();
            scheduleReconnect();
            return;
        }

        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            scheduleReconnect();
            return;
        }

        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, nativePath.constData(), nativePath.size());
        if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            const int error = errno;
            // UI 未启动/未配置时 1 s 重连一次；只告警一次，后续降到 debug，
            // 避免终端和 journal 被同一条 "拒绝连接" 刷满。
            if (!m_connectFailureLogged) {
                FCITX_WARN() << "voicebroker: connect failed" << path.toStdString()
                             << std::strerror(error)
                             << "(UI 未启动或未配置；稍后自动重连)";
                m_connectFailureLogged = true;
            } else {
                FCITX_DEBUG() << "voicebroker: connect retry" << path.toStdString()
                              << std::strerror(error);
            }
            ::close(fd);
            scheduleReconnect();
            return;
        }

        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        m_fd = fd;
        m_buffer.clear();
        m_helloAck = false;
        m_connected = false;
        m_connectFailureLogged = false;
        m_io = m_instance->eventLoop().addIOEvent(
            fd, IOEventFlags{IOEventFlag::In, IOEventFlag::Err, IOEventFlag::Hup},
            [this](EventSourceIO *, int, IOEventFlags flags) {
                if (flags.test(IOEventFlag::Err) || flags.test(IOEventFlag::Hup)) {
                    disconnectFromUi();
                    scheduleReconnect();
                    return false;
                }
                if (flags.test(IOEventFlag::In)) {
                    readFromUi();
                }
                return m_fd >= 0;
            });

        QJsonObject hello;
        hello.insert(QStringLiteral("type"), QStringLiteral("hello"));
        hello.insert(QStringLiteral("protocol"), voice::ui::broker::kProtocolVersion);
        hello.insert(QStringLiteral("pid"), static_cast<double>(::getpid()));
        writeJson(hello);
    }

    void scheduleReconnect()
    {
        if (!m_instance || m_reconnectTimer) {
            return;
        }
        m_reconnectTimer = m_instance->eventLoop().addTimeEvent(
            CLOCK_MONOTONIC,
            fcitx::now(CLOCK_MONOTONIC) + kReconnectDelayUs,
            0,
            [this](EventSourceTime *, uint64_t) {
                m_reconnectTimer.reset();
                FCITX_INFO() << "voicebroker: reconnect timer";
                connectToUi();
                return false;
            });
    }

    void disconnectFromUi()
    {
        m_releaseTimer.reset();
        m_modifierArmTimer.reset();
        m_focusOutTimer.reset();
        m_focusOutTicket.clear();
        m_io.reset();
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
        m_buffer.clear();
        m_connected = false;
        m_helloAck = false;
        m_pressed = false;
        m_keyHeld = false;
        m_activePressSerial = 0;
        m_modifierRecording = false;
        m_settingsKeyHeld = false;
        m_cancelConsumed = false;
    }

    void readFromUi()
    {
        char buffer[4096];
        while (true) {
            const ssize_t n = ::read(m_fd, buffer, sizeof(buffer));
            if (n > 0) {
                m_buffer.append(buffer, static_cast<int>(n));
                continue;
            }
            if (n == 0) {
                disconnectFromUi();
                scheduleReconnect();
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            disconnectFromUi();
            scheduleReconnect();
            return;
        }

        while (true) {
            const int newline = m_buffer.indexOf('\n');
            if (newline < 0) {
                break;
            }
            const QByteArray line = m_buffer.left(newline);
            m_buffer.remove(0, newline + 1);
            if (line.trimmed().isEmpty()) {
                continue;
            }
            QJsonObject message;
            if (!voice::ui::broker::decodeLine(line, &message)) {
                FCITX_WARN() << "voicebroker: invalid JSON from UI";
                continue;
            }
            handleUiMessage(message);
        }
    }

    bool writeJson(const QJsonObject &message)
    {
        if (m_fd < 0) {
            return false;
        }
        const QByteArray line = voice::ui::broker::encodeLine(message);
        size_t offset = 0;
        while (offset < static_cast<size_t>(line.size())) {
            const ssize_t n = ::write(m_fd, line.constData() + offset, line.size() - offset);
            if (n > 0) {
                offset += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                // 协议消息很小；本地 socket 出现 EAGAIN 视为连接异常，避免阻塞输入线程。
                disconnectFromUi();
                scheduleReconnect();
                return false;
            }
            disconnectFromUi();
            scheduleReconnect();
            return false;
        }
        return true;
    }

    void handleUiMessage(const QJsonObject &message)
    {
        const QString type = message.value(QStringLiteral("type")).toString();
        if (type == QStringLiteral("hello_ack")) {
            if (message.value(QStringLiteral("protocol")).toInt(0)
                == voice::ui::broker::kProtocolVersion) {
                m_helloAck = true;
                m_connected = true;
                loadHotkeys();
                FCITX_INFO() << "voicebroker: connected to voice-stack UI";
            } else {
                disconnectFromUi();
                scheduleReconnect();
            }
            return;
        }
        if (type == QStringLiteral("hello_error")) {
            disconnectFromUi();
            scheduleReconnect();
            return;
        }
        if (type == QStringLiteral("commit")) {
            handleCommit(message);
            return;
        }
        if (type == QStringLiteral("error")) {
            FCITX_WARN() << "voicebroker: UI error"
                         << message.value(QStringLiteral("detail")).toString().toStdString();
        }
    }

    void handleCommit(const QJsonObject &message)
    {
        const QString requestId = message.value(QStringLiteral("request_id")).toString();
        const QString ticketId = message.value(QStringLiteral("ticket_id")).toString();
        const quint64 focusEpoch = static_cast<quint64>(
            message.value(QStringLiteral("focus_epoch")).toDouble());
        const QString text = message.value(QStringLiteral("text")).toString();

        QString outcome;
        QString detail;

        InputContext *context = m_context.get();
        if (qgetenv("VOICE_BROKER_FORCE_COMMIT_UNAVAILABLE") == "1") {
            outcome = QStringLiteral("TargetUnavailable");
            detail = QStringLiteral("测试注入：强制 commit 失败");
        } else if (!context || !context->hasFocus()) {
            outcome = QStringLiteral("TargetUnavailable");
            detail = QStringLiteral("目标输入框已失焦");
        } else if (m_ticketCreatedAt.addSecs(kTicketTtlSeconds)
                       <= QDateTime::currentDateTimeUtc()) {
            outcome = QStringLiteral("TargetUnavailable");
            detail = QStringLiteral("ticket 已过期");
        } else if (ticketId != m_ticketId || focusEpoch != m_focusEpoch) {
            outcome = QStringLiteral("TargetUnavailable");
            detail = QStringLiteral("ticket 不匹配或 focus epoch 已变化");
        } else if (context->capabilityFlags().test(fcitx::CapabilityFlag::PasswordOrSensitive)) {
            outcome = QStringLiteral("SensitiveBlocked");
            detail = QStringLiteral("目标输入框为密码/敏感字段");
        } else if (text.trimmed().isEmpty()) {
            outcome = QStringLiteral("Unsupported");
            detail = QStringLiteral("空文本不提交");
        } else {
            context->commitString(text.toStdString());
            outcome = QStringLiteral("Inserted");
            detail = QStringLiteral("已插入");
            FCITX_INFO() << "voicebroker: committed" << text.size() << "chars";
            // commit 只结束“这一段文本的交付”，不结束“当前按键仍被按住”。
            // 旧会话的 deferred final 可能在新一轮 press 期间到达；如果这里清
            // m_pressed，当前 press 的 release 会被 scheduleRelease 静默丢掉，
            // UI 就会把下一段话接在上一条长录音后面。
        }

        QJsonObject result;
        result.insert(QStringLiteral("type"), QStringLiteral("commit_result"));
        result.insert(QStringLiteral("request_id"), requestId);
        result.insert(QStringLiteral("outcome"), outcome);
        result.insert(QStringLiteral("detail"), detail);
        writeJson(result);
    }

    void sendOpenSettings()
    {
        if (!m_connected) {
            return;
        }
        QJsonObject message;
        message.insert(QStringLiteral("type"), QStringLiteral("open_settings"));
        writeJson(message);
    }

    void sendCancel()
    {
        if (!m_connected) {
            return;
        }
        QJsonObject message;
        message.insert(QStringLiteral("type"), QStringLiteral("cancel"));
        message.insert(QStringLiteral("ticket_id"), m_ticketId);
        message.insert(QStringLiteral("event_ms"), static_cast<double>(monotonicMs()));
        writeJson(message);
        m_pressed = false;
    }

    void sendFocusOut(const QString &ticketId)
    {
        if (!m_connected || ticketId.isEmpty()) {
            return;
        }
        QJsonObject message;
        message.insert(QStringLiteral("type"), QStringLiteral("focus_out"));
        message.insert(QStringLiteral("ticket_id"), ticketId);
        writeJson(message);
    }

    void cancelFocusOutGrace()
    {
        m_focusOutTimer.reset();
        m_focusOutTicket.clear();
    }

    void flushFocusOutNow()
    {
        if (m_focusOutTimer) {
            m_focusOutTimer.reset();
        }
        if (m_pressed && !m_ticketId.isEmpty()) {
            sendFocusOut(m_ticketId);
            m_pressed = false;
        }
        m_focusOutTicket.clear();
    }

    void scheduleFocusOutGrace()
    {
        if (!m_instance || m_focusOutTimer) {
            return;
        }
        m_focusOutTicket = m_ticketId;
        m_focusOutTimer = m_instance->eventLoop().addTimeEvent(
            CLOCK_MONOTONIC,
            fcitx::now(CLOCK_MONOTONIC) + static_cast<uint64_t>(kFocusGraceMs) * 1000,
            0,
            [this](EventSourceTime *, uint64_t) {
                m_focusOutTimer.reset();
                const QString ticket = m_focusOutTicket;
                m_focusOutTicket.clear();
                if (!m_pressed || m_ticketId.isEmpty() || m_ticketId != ticket) {
                    return false;
                }
                InputContext *ctx = m_context.get();
                if (ctx && ctx->hasFocus()) {
                    // 同一 target 在宽限内回来了；本次录音继续。
                    return false;
                }
                FCITX_INFO() << "voicebroker: focus grace expired";
                sendFocusOut(ticket);
                m_context.unwatch();
                m_ticketId.clear();
                m_pressed = false;
                // 不清 m_keyHeld：用户可能还按着录音键，自动重复不能再开 session。
                return false;
            });
    }

    void onKeyEvent(Event &event)
    {
        auto &keyEvent = static_cast<KeyEvent &>(event);
        const fcitx::Key key = keyEvent.key().normalize();
        // 单修饰键录音只是“按下意图”，出现任何其他键就说明用户在做快捷键。
        // 此时必须立刻撤销，且不能 filter，保证 Ctrl+C/Alt+Tab 原样到达应用。
        if (m_modifierArmTimer && !keyMatches(key, m_recordingKey)) {
            cancelModifierArm();
        }
        if (m_modifierRecording && !keyMatches(key, m_recordingKey)
            && !keyEvent.isRelease()) {
            FCITX_INFO() << "voicebroker: modifier recording canceled by combo key";
            m_modifierRecording = false;
            m_keyHeld = false;
            m_pressed = false;
            if (m_connected)
                sendCancel();
            m_ticketId.clear();
        }
        // 设置快捷键：只在按下时发一次，自动重复和 release 都吃掉，
        // 避免长按弹出多个设置请求。
        if (m_settingsKey.isValid() && keyMatches(key, m_settingsKey)) {
            keyEvent.filterAndAccept();
            if (keyEvent.isRelease()) {
                m_settingsKeyHeld = false;
                return;
            }
            if (!m_settingsKeyHeld) {
                m_settingsKeyHeld = true;
                // 录音中不抢焦点；否则设置窗口一出现，当前 target 就失焦。
                if (!m_pressed)
                    sendOpenSettings();
            }
            return;
        }
        // 取消键只在录音会话活跃时被拦截。空闲时 Esc/Backspace 必须原样
        // 交给应用，否则会把编辑器/浏览器的正常 Esc、删除键抢掉。
        if (m_cancelKey.isValid() && keyMatches(key, m_cancelKey)) {
            if (m_cancelConsumed) {
                keyEvent.filterAndAccept();
                if (keyEvent.isRelease()) {
                    m_cancelConsumed = false;
                }
                return;
            }
            if (keyEvent.isRelease()) {
                return;
            }
            if (!m_pressed || !m_connected) {
                return;
            }
            m_cancelConsumed = true;
            keyEvent.filterAndAccept();
            FCITX_INFO() << "voicebroker: cancel key"
                         << m_cancelKey.toString().c_str();
            sendCancel();
            return;
        }
        if (!m_recordingKey.isValid() || !keyMatches(key, m_recordingKey)) {
            return;
        }
        const quint64 eventMs = monotonicMs();
        if (!m_connected) {
            return;
        }
        // 以本次按键事件携带的 InputContext 为准。焦点切换事件的到达顺序
        // 并不保证先于按键；只信 watch() 缓存会让录音键漏给其它 addon。
        InputContext *context = keyEvent.inputContext();
        if (!context || !context->hasFocus()) {
            return;
        }
        if (context != m_context.get()) {
            // 焦点切换事件可能晚于按键事件。若旧会话还在按住，先显式取消，
            // 避免旧 session 继续录音、最后拿旧 ticket 去提交新窗口。
            const bool wasHeld = m_keyHeld;
            flushFocusOutNow();
            m_context = context->watch();
            ++m_focusEpoch;
            m_ticketId.clear();
            m_ticketCreatedAt = QDateTime::currentDateTimeUtc();
            m_pressed = false;
            m_releaseTimer.reset();
            m_modifierArmTimer.reset();
            m_modifierRecording = false;
            if (wasHeld) {
                // 键仍被按住；这次按键只是焦点切换后的自动重复，不能开新会话。
                m_keyHeld = true;
                if (!m_recordingKey.isModifier())
                    keyEvent.filterAndAccept();
                return;
            }
        }

        if (keyEvent.isRelease()) {
            if (m_modifierArmTimer) {
                // 单修饰键没按住阈值就松开：只当过普通修饰键，不启动会话。
                cancelModifierArm();
                m_context.unwatch();
                m_ticketId.clear();
                return;
            }
            if (!m_keyHeld || m_releaseTimer) {
                return;
            }
            if (!m_modifierRecording)
                keyEvent.filterAndAccept();
            m_modifierRecording = false;
            scheduleRelease(eventMs, keyEvent.time());
            return;
        }

        if (m_modifierArmTimer) {
            // 单修饰键 armed 期间的自动重复：既不吞键，也不重复 arm。
            return;
        }
        if (m_releaseTimer) {
            // 这一次 press 紧跟在 release 后面。只有服务器时间戳差在自动重复
            // 间隔内才是长按重复；否则是用户真的松开又按，先把旧段结束掉，
            // 再继续走下面的新 press 流程。
            const int releaseToPressMs = keyEvent.time() - m_releaseEventTime;
            if (releaseToPressMs >= 0 && releaseToPressMs <= kRepeatPressMaxGapMs) {
                m_releaseTimer.reset();
                m_keyHeld = true;
                if (!m_recordingKey.isModifier())
                    keyEvent.filterAndAccept();
                return;
            }
            flushPendingRelease();
        }
        if (m_keyHeld) {
            // 已经按着录音键；重复 press 只过滤，不重复开 session。
            if (!m_recordingKey.isModifier())
                keyEvent.filterAndAccept();
            return;
        }

        if (m_recordingKey.isModifier()) {
            // 裸 Ctrl/Alt 不能按下即开麦：先等 250 ms，期间任何其他键都会撤销。
            // 这里不 filter，应用仍能看到 Ctrl/Alt 本身。
            m_context = context->watch();
            m_ticketId.clear();
            m_ticketCreatedAt = QDateTime::currentDateTimeUtc();
            ensureTicket();
            m_modifierPressedMonoMs = eventMs;
            if (!m_instance) {
                return;
            }
            m_modifierArmTimer = m_instance->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC,
                fcitx::now(CLOCK_MONOTONIC) + static_cast<uint64_t>(kModifierHoldMs) * 1000,
                0,
                [this](EventSourceTime *, uint64_t) {
                    m_modifierArmTimer.reset();
                    InputContext *ctx = m_context.get();
                    if (!m_connected || !ctx || !ctx->hasFocus()
                        || m_ticketId.isEmpty()) {
                        m_pressed = false;
                        return false;
                    }
                    m_keyHeld = true;
                    m_modifierRecording = true;
                    refreshTargetIdentity();
                    ensureTicket();
                    sendRecordPress(m_modifierPressedMonoMs);
                    return false;
                });
            return;
        }

        m_keyHeld = true;
        refreshTargetIdentity();
        ensureTicket();
        sendRecordPress(eventMs);
        keyEvent.filterAndAccept();
    }

    void onFocusIn(Event &event)
    {
        InputContext *context = static_cast<InputContextEvent &>(event).inputContext();
        if (!context) {
            return;
        }
        m_settingsKeyHeld = false;
        if (context == m_context.get()) {
            // 短暂失焦后回到同一 InputContext：撤销待发送 focus_out，继续本次会话。
            cancelFocusOutGrace();
            return;
        }
        flushFocusOutNow();
        m_context = context->watch();
        ++m_focusEpoch;
        m_ticketId.clear();
        m_ticketCreatedAt = QDateTime::currentDateTimeUtc();
        m_pressed = false;
    }

    void onFocusOut(Event &event)
    {
        InputContext *context = static_cast<InputContextEvent &>(event).inputContext();
        if (!context || context != m_context.get()) {
            return;
        }
        m_settingsKeyHeld = false;
        if (m_pressed && !m_ticketId.isEmpty()) {
            scheduleFocusOutGrace();
            return;
        }
        m_context.unwatch();
        m_ticketId.clear();
        m_pressed = false;
        // 不清 m_keyHeld：用户可能还按着录音键，自动重复不能再开 session。
    }

    void onCapabilityChanged(Event &event)
    {
        InputContext *context = static_cast<InputContextEvent &>(event).inputContext();
        if (!context || context != m_context.get()) {
            return;
        }
        if (context->capabilityFlags().test(fcitx::CapabilityFlag::PasswordOrSensitive)
            && m_pressed) {
            // 录音过程中切到密码框：不让宽限继续，立即让 UI 取消并给出可见错误。
            cancelFocusOutGrace();
            if (m_connected) {
                sendFocusOut(m_ticketId);
            }
            m_pressed = false;
            // 不清 m_keyHeld；松开后才允许下一次按键开 session。
        }
    }

    void cancelModifierArm()
    {
        if (!m_modifierArmTimer)
            return;
        m_modifierArmTimer.reset();
        m_modifierRecording = false;
        m_keyHeld = false;
        m_pressed = false;
        m_context.unwatch();
        m_ticketId.clear();
        FCITX_INFO() << "voicebroker: modifier recording canceled by other key";
    }

    void sendRecordPress(quint64 eventMs)
    {
        m_pressed = true;
        m_activePressSerial = ++m_pressSerial;
        m_pressEventMonoMs = eventMs;
        FCITX_INFO() << "voicebroker: record press"
                     << "pid=" << m_targetPid
                     << "window=" << m_targetWindowId.toStdString()
                     << "sensitive=" << (isSensitive() ? 1 : 0);

        QJsonObject press;
        press.insert(QStringLiteral("type"), QStringLiteral("press"));
        press.insert(QStringLiteral("event_ms"), static_cast<double>(m_pressEventMonoMs));
        press.insert(QStringLiteral("ticket"), ticketJson());
        writeJson(press);
    }

    void scheduleRelease(quint64 eventMs, int eventTime)
    {
        if (!m_instance) {
            return;
        }
        const quint64 pressSerial = m_activePressSerial;
        m_pendingReleaseSerial = pressSerial;
        m_pendingReleaseMonoMs = eventMs;
        m_releaseEventTime = eventTime;
        // 真实松键时物理键已经抬起，直接上报，不再等 60 ms。
        if (!recordingKeyPhysicallyDown()) {
            sendReleaseNow(pressSerial, eventMs);
            return;
        }
        // 物理键仍按下：可能是自动重复。等一次后续 press 的时间戳来判定；
        // 等不到就把这次 release 当作真实松键上报。
        m_releaseTimer = m_instance->eventLoop().addTimeEvent(
            CLOCK_MONOTONIC,
            fcitx::now(CLOCK_MONOTONIC) + static_cast<uint64_t>(kAutoRepeatConfirmMs) * 1000,
            0,
            [this, pressSerial](EventSourceTime *, uint64_t) {
                if (m_activePressSerial != pressSerial || !m_pressed) {
                    return false;
                }
                sendReleaseNow(pressSerial, m_pendingReleaseMonoMs);
                return false;
            });
    }

    bool recordingKeyPhysicallyDown()
    {
#ifdef VOICE_HAVE_X11
        if (!m_display) {
            m_display = XOpenDisplay(nullptr);
        }
        if (!m_display) {
            return true;
        }
        const KeyCode code = XKeysymToKeycode(m_display, m_recordingKey.sym());
        if (!code) {
            return true;
        }
        char keys[32]{};
        XQueryKeymap(m_display, keys);
        return (keys[code / 8] & (1 << (code % 8))) != 0;
#else
        return true;
#endif
    }

    void flushPendingRelease()
    {
        if (!m_releaseTimer) {
            return;
        }
        sendReleaseNow(m_pendingReleaseSerial, m_pendingReleaseMonoMs);
    }

    void sendReleaseNow(quint64 pressSerial, quint64 eventMs)
    {
        m_releaseTimer.reset();
        if (m_activePressSerial != pressSerial) {
            return;
        }
        // 取消/失焦/敏感框路径会先把 m_pressed 置 false，但物理键仍然按着。
        // 这里必须先按当前 press serial 清掉 m_keyHeld，否则松键时会被
        // `!m_pressed` 提前返回，m_keyHeld 永远为 true，下一次按键会被当成
        // 长按重复吞掉，表现为“取消一次后不能再开始”。
        m_keyHeld = false;
        m_modifierRecording = false;
        m_cancelConsumed = false;
        if (!m_pressed) {
            return;
        }
        if (m_focusOutTimer) {
            // 松键时目标仍在宽限期内失焦：按取消处理，不向旧 target 提交。
            flushFocusOutNow();
            return;
        }
        m_pressed = false;
        if (!m_connected) {
            return;
        }
        FCITX_INFO() << "voicebroker: record release"
                     << "press_serial=" << pressSerial;
        QJsonObject release;
        release.insert(QStringLiteral("type"), QStringLiteral("release"));
        release.insert(QStringLiteral("event_ms"), static_cast<double>(eventMs));
        writeJson(release);
    }

    void refreshTargetIdentity()
    {
        m_targetPid = 0;
        m_targetWindowId.clear();
#ifdef VOICE_HAVE_X11
        if (!m_display) {
            m_display = XOpenDisplay(nullptr);
        }
        if (!m_display) {
            return;
        }
        Display *display = m_display;

        Window root = DefaultRootWindow(display);
        Atom activeAtom = XInternAtom(display, "_NET_ACTIVE_WINDOW", True);
        Atom pidAtom = XInternAtom(display, "_NET_WM_PID", True);
        unsigned char *data = nullptr;
        unsigned long items = 0;
        unsigned long remaining = 0;
        int format = 0;
        Atom type = None;

        if (activeAtom != None
            && XGetWindowProperty(display, root, activeAtom, 0, 1, False,
                                  XA_WINDOW, &type, &format, &items, &remaining,
                                  &data) == Success
            && data && items == 1) {
            Window window = *reinterpret_cast<Window *>(data);
            XFree(data);
            data = nullptr;

            XWindowAttributes attributes{};
            if (window != None && XGetWindowAttributes(display, window, &attributes)) {
                m_targetWindowId = QString::number(static_cast<qulonglong>(window));

                if (pidAtom != None
                    && XGetWindowProperty(display, window, pidAtom, 0, 1, False,
                                          XA_CARDINAL, &type, &format, &items,
                                          &remaining, &data) == Success
                    && data && items == 1) {
                    m_targetPid = static_cast<qint64>(
                        *reinterpret_cast<unsigned long *>(data));
                }
            }
        }
        if (data) {
            XFree(data);
        }
#endif
    }

    void ensureTicket()
    {
        if (m_ticketId.isEmpty()) {
            m_ticketId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        }
        // 票据 TTL 从“本次按下”起算，而不是从 focus-in 起算。否则用户在
        // 同一个输入框停留超过 330 s 后，后续每次录音都会拿一张过期票。
        // ticket_id 保持不变，deferred 旧 final 仍能用同一目标提交。
        m_ticketCreatedAt = QDateTime::currentDateTimeUtc();
    }

    bool isSensitive() const
    {
        InputContext *context = m_context.get();
        return context
               && context->capabilityFlags().test(fcitx::CapabilityFlag::PasswordOrSensitive);
    }

    QJsonObject ticketJson() const
    {
        InputContext *context = m_context.get();
        QJsonObject ticket;
        ticket.insert(QStringLiteral("ticket_id"), m_ticketId);
        ticket.insert(QStringLiteral("app_id"),
                      context ? QString::fromStdString(context->program())
                              : QStringLiteral("fcitx5-input-context"));
        ticket.insert(QStringLiteral("pid"), static_cast<double>(m_targetPid));
        ticket.insert(QStringLiteral("window_id"), m_targetWindowId);
        ticket.insert(QStringLiteral("focus_epoch"), static_cast<double>(m_focusEpoch));
        ticket.insert(QStringLiteral("sensitive"), isSensitive());
        ticket.insert(QStringLiteral("created_at"),
                      m_ticketCreatedAt.toString(Qt::ISODateWithMs));
        ticket.insert(QStringLiteral("expires_at"),
                      m_ticketCreatedAt.addSecs(kTicketTtlSeconds)
                          .toString(Qt::ISODateWithMs));
        return ticket;
    }

    Instance *m_instance = nullptr;
    TrackableObjectReference<InputContext> m_context;
    quint64 m_focusEpoch = 0;
    QString m_ticketId;
    QDateTime m_ticketCreatedAt;
    qint64 m_targetPid = 0;
    QString m_targetWindowId;
#ifdef VOICE_HAVE_X11
    Display *m_display = nullptr;
#endif

    int m_fd = -1;
    bool m_connected = false;
    bool m_helloAck = false;
    bool m_connectFailureLogged = false;
    bool m_pressed = false;
    bool m_keyHeld = false;
    // press 代际只用于让“旧 release 定时器”失效；commit 不拥有它。
    quint64 m_pressSerial = 0;
    quint64 m_activePressSerial = 0;
    bool m_settingsKeyHeld = false;
    // 单修饰键录音：先 armed，按住超过阈值才真正按下；其他键会撤销 armed。
    bool m_modifierRecording = false;
    quint64 m_modifierPressedMonoMs = 0;
    fcitx::Key m_recordingKey{FcitxKey_F8};
    fcitx::Key m_settingsKey;
    fcitx::Key m_cancelKey{FcitxKey_Escape};
    // 当前取消键序列已被 addon 吃掉，release 也要吃掉，避免半套按键漏给应用。
    bool m_cancelConsumed = false;
    quint64 m_pressEventMonoMs = 0;
    // release 定时器只用于“物理键仍按下”的自动重复确认；真实松键直接上报。
    quint64 m_pendingReleaseSerial = 0;
    quint64 m_pendingReleaseMonoMs = 0;
    int m_releaseEventTime = 0;
    QByteArray m_buffer;

    std::unique_ptr<EventSourceTime> m_releaseTimer;
    std::unique_ptr<EventSourceTime> m_modifierArmTimer;
    std::unique_ptr<EventSourceTime> m_focusOutTimer;
    QString m_focusOutTicket;
    std::unique_ptr<EventSourceIO> m_io;
    std::unique_ptr<EventSourceTime> m_reconnectTimer;
    std::unique_ptr<fcitx::HandlerTableEntry<EventHandler>> m_keyWatcher;
    std::unique_ptr<fcitx::HandlerTableEntry<EventHandler>> m_focusInWatcher;
    std::unique_ptr<fcitx::HandlerTableEntry<EventHandler>> m_focusOutWatcher;
    std::unique_ptr<fcitx::HandlerTableEntry<EventHandler>> m_capabilityWatcher;
};

class VoiceBrokerFactory : public fcitx::AddonFactory {
public:
    AddonInstance *create(AddonManager *manager) override
    {
        return new VoiceBrokerAddon(manager);
    }
};

} // namespace

FCITX_ADDON_FACTORY_V2(voicebroker, VoiceBrokerFactory)
