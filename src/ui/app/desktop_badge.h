#pragma once

#include <QObject>
#include <QWidget>

class QWidget;

namespace voice::ui {
class VoiceSessionController;
}

// 右下角常驻设置入口。系统托盘在部分桌面会被折进“展开”区，
// 这里再提供一个始终可见的小角标；只负责打开设置，不持有会话状态。
class DesktopBadge : public QObject
{
    Q_OBJECT

public:
    explicit DesktopBadge(voice::ui::VoiceSessionController *controller,
                          QObject *parent = nullptr);
    ~DesktopBadge() override;

private:
    void openSettings();

    voice::ui::VoiceSessionController *m_controller = nullptr;
    QWidget *m_window = nullptr;
    QWidget *m_button = nullptr;
};
