#include "tray_icon.h"

#include "voice_session_controller.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

#include <QAction>
#include <QDebug>
#include <QIcon>
#include <QMenu>
#include <QPainter>
#include <QPixmap>
#include <QProcess>
#include <QStandardPaths>
#include <QSystemTrayIcon>

namespace {
QIcon trayIcon()
{
    // 优先使用安装到 hicolor 的应用图标；开发环境未安装时退回蓝底麦克风。
    const QIcon themed = QIcon::fromTheme(QStringLiteral("voice-stack"));
    if (!themed.isNull())
        return themed;

    // 固定使用蓝底白麦克风，保证在深色/浅色任务栏都可辨认。
    QPixmap pixmap(32, 32);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(QStringLiteral("#4D6BFE")));
    painter.drawRoundedRect(QRectF(1, 1, 30, 30), 8, 8);

    painter.setPen(QPen(Qt::white, 2.0));
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(QRectF(12.5, 6, 7, 12), 3.5, 3.5);
    painter.drawArc(QRectF(9, 12, 14, 11), 180 * 16, 180 * 16);
    painter.drawLine(QPointF(16, 23), QPointF(16, 26));
    painter.drawLine(QPointF(12, 26), QPointF(20, 26));
    painter.end();
    return QIcon(pixmap);
}
} // namespace

TrayIcon::TrayIcon(voice::ui::VoiceSessionController *controller, QObject *parent)
    : QObject(parent)
    , m_controller(controller)
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        qWarning("voice-ui: system tray unavailable; tray entry disabled");
        return;
    }

    m_tray = new QSystemTrayIcon(trayIcon(), this);

    m_menu = new QMenu();
    m_micStatusAction = m_menu->addAction(QString());
    m_micStatusAction->setEnabled(false);
    m_settingsAction = m_menu->addAction(QStringLiteral("打开设置"));
    connect(m_settingsAction, &QAction::triggered, this, &TrayIcon::openSettings);

    m_restartAction = m_menu->addAction(QStringLiteral("重启语音服务"));
    connect(m_restartAction, &QAction::triggered, this, &TrayIcon::restartService);

    m_tray->setContextMenu(m_menu);
    if (m_controller) {
        connect(m_controller, &voice::ui::VoiceSessionController::stateChanged,
                this, &TrayIcon::updateMicrophoneStatus);
        connect(m_controller, &voice::ui::VoiceSessionController::captureSuspendedChanged,
                this, &TrayIcon::updateMicrophoneStatus);
        connect(m_controller, &voice::ui::VoiceSessionController::notice,
                this, [this](const QString &text) {
                    if (m_tray)
                        m_tray->showMessage(QStringLiteral("Voice Stack"), text,
                                            QSystemTrayIcon::Information, 2500);
                });
    }
    updateMicrophoneStatus();

    connect(m_tray, &QSystemTrayIcon::activated, this,
            [this](QSystemTrayIcon::ActivationReason reason) {
                if (reason == QSystemTrayIcon::Trigger
                    || reason == QSystemTrayIcon::DoubleClick) {
                    openSettings();
                }
            });
    m_tray->show();
}

TrayIcon::~TrayIcon()
{
    if (m_tray)
        m_tray->hide();
    delete m_menu;
}

bool TrayIcon::realtimeCaptureEnabled() const
{
    const QString path = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
        + QStringLiteral("/voice-stack/settings.json");
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return true;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    const QJsonValue value = root.value(QStringLiteral("realtime_capture"));
    return value.isBool() ? value.toBool() : true;
}

void TrayIcon::updateMicrophoneStatus()
{
    const QString state = m_controller ? m_controller->state() : QString();
    const bool realtime = realtimeCaptureEnabled();
    const bool suspended = m_controller && m_controller->captureSuspended();
    QString text;
    if (state == QStringLiteral("Recording") || state == QStringLiteral("Finalizing")) {
        text = QStringLiteral("麦克风：正在使用（录音中）");
    } else if (suspended) {
        text = realtime
            ? QStringLiteral("麦克风：已暂停（锁屏后按键开麦）")
            : QStringLiteral("麦克风：已关闭（按键时才开麦）");
    } else if (realtime) {
        text = QStringLiteral("麦克风：待机（仅保留最近 1 秒）");
    } else {
        text = QStringLiteral("麦克风：已关闭（按键时才开麦）");
    }

    if (m_micStatusAction)
        m_micStatusAction->setText(text);
    if (m_tray)
        m_tray->setToolTip(QStringLiteral("Voice Stack 语音输入 · ") + text);
}

void TrayIcon::openSettings()
{
    if (m_controller && m_controller->openSettings())
        return;

    if (m_tray) {
        m_tray->showMessage(QStringLiteral("Voice Stack"),
                            QStringLiteral("未找到 voice-stack-settings；请先执行系统级安装"),
                            QSystemTrayIcon::Warning,
                            4000);
    }
}

void TrayIcon::restartService()
{
    const QString systemctl = QStandardPaths::findExecutable(QStringLiteral("systemctl"));
    if (systemctl.isEmpty()) {
        if (m_tray)
            m_tray->showMessage(QStringLiteral("Voice Stack"),
                                QStringLiteral("未找到 systemctl，无法重启服务"),
                                QSystemTrayIcon::Warning,
                                3000);
        return;
    }

    QProcess::startDetached(systemctl,
                            {QStringLiteral("--user"),
                             QStringLiteral("restart"),
                             QStringLiteral("voice-stack-ui.service")});
}
