#include "desktop_badge.h"

#include "voice_session_controller.h"

#include <QEnterEvent>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QScreen>
#include <QToolTip>
#include <QTransform>
#include <QWidget>

#include <functional>

namespace {
QIcon gearIcon()
{
    QPixmap pixmap(64, 64);
    pixmap.fill(Qt::transparent);

    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);

    QPainterPath gear;
    for (int i = 0; i < 8; ++i) {
        QPainterPath tooth;
        tooth.addRoundedRect(QRectF(-5, -30, 10, 14), 2.5, 2.5);
        QTransform transform;
        transform.translate(32, 32);
        transform.rotate(i * 45.0);
        gear = gear.united(transform.map(tooth));
    }
    gear.addEllipse(QPointF(32, 32), 20, 20);

    QPainterPath hole;
    hole.addEllipse(QPointF(32, 32), 8, 8);
    gear = gear.subtracted(hole);

    painter.setPen(Qt::NoPen);
    painter.setBrush(Qt::white);
    painter.drawPath(gear);
    painter.end();

    return QIcon(pixmap);
}

class BadgeButton : public QWidget
{
public:
    explicit BadgeButton(std::function<void()> onClick)
        : m_onClick(std::move(onClick))
    {
        setFixedSize(40, 40);
        setCursor(Qt::PointingHandCursor);
        setToolTip(QStringLiteral("Voice Stack 设置"));
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);

        QColor background(QStringLiteral("#4D6BFE"));
        if (m_pressed)
            background = QColor(QStringLiteral("#3D5BEE"));
        else if (m_hover)
            background = QColor(QStringLiteral("#5B78FF"));

        painter.setPen(Qt::NoPen);
        painter.setBrush(background);
        painter.drawRoundedRect(rect(), 12, 12);

        static const QIcon icon = gearIcon();
        icon.paint(&painter, QRect(8, 8, 24, 24));
    }

    void enterEvent(QEnterEvent *) override
    {
        m_hover = true;
        update();
    }

    void leaveEvent(QEvent *) override
    {
        m_hover = false;
        m_pressed = false;
        update();
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            m_pressed = true;
            update();
        }
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && m_pressed
            && rect().contains(event->pos())) {
            m_pressed = false;
            update();
            if (m_onClick)
                m_onClick();
            return;
        }
        m_pressed = false;
        update();
    }

private:
    std::function<void()> m_onClick;
    bool m_hover = false;
    bool m_pressed = false;
};
} // namespace

DesktopBadge::DesktopBadge(voice::ui::VoiceSessionController *controller, QObject *parent)
    : QObject(parent)
    , m_controller(controller)
{
    m_window = new QWidget();
    m_window->setObjectName(QStringLiteral("voiceStackDesktopBadge"));
    m_window->setWindowFlags(Qt::Tool
                             | Qt::FramelessWindowHint
                             | Qt::WindowStaysOnTopHint
                             | Qt::WindowDoesNotAcceptFocus
                             | Qt::NoDropShadowWindowHint);
    m_window->setAttribute(Qt::WA_TranslucentBackground);
    m_window->setAttribute(Qt::WA_ShowWithoutActivating);
    m_window->setAttribute(Qt::WA_NoSystemBackground);

    auto *layout = new QHBoxLayout(m_window);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    m_button = new BadgeButton([this]() { openSettings(); });
    layout->addWidget(m_button);

    m_window->resize(40, 40);
    if (QScreen *screen = QGuiApplication::primaryScreen()) {
        const QRect available = screen->availableGeometry();
        // 底部留出一段距离，避开 dock 上方常见的应用浮动按钮。
        m_window->move(available.right() - m_window->width() - 16,
                       available.bottom() - m_window->height() - 56);
    }
    m_window->show();
}

DesktopBadge::~DesktopBadge()
{
    delete m_window;
}

void DesktopBadge::openSettings()
{
    if (m_controller && m_controller->openSettings())
        return;

    if (m_button) {
        QToolTip::showText(m_button->mapToGlobal(QPoint(0, 0)),
                           QStringLiteral("未找到 voice-stack-settings；请先执行系统级安装"),
                           m_button);
    }
}
