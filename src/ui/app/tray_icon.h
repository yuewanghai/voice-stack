#pragma once

#include <QObject>
#include <QString>

class QAction;
class QMenu;
class QSystemTrayIcon;

namespace voice::ui {
class VoiceSessionController;
}

// 常驻托盘入口：只负责“打开设置 / 重启语音服务 / 提示”，
// 不持有会话状态，也不创建任何输入窗口。
class TrayIcon : public QObject
{
    Q_OBJECT

public:
    explicit TrayIcon(voice::ui::VoiceSessionController *controller, QObject *parent = nullptr);
    ~TrayIcon() override;

private:
    void openSettings();
    void restartService();
    void updateMicrophoneStatus();
    bool realtimeCaptureEnabled() const;

    voice::ui::VoiceSessionController *m_controller = nullptr;
    QSystemTrayIcon *m_tray = nullptr;
    QMenu *m_menu = nullptr;
    QAction *m_settingsAction = nullptr;
    QAction *m_restartAction = nullptr;
    QAction *m_micStatusAction = nullptr;
    bool m_realtimeCapture = true;
};
