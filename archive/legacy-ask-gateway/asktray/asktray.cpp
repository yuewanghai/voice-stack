// asktray —— ask-gateway 的托盘（控制面，独立进程）
//
// 只做三件事：显示宿主状态、改主题/标题栏、开关自启与守护。
// 不承载提问窗口（窗口是 askwin 的一次性进程），所以托盘崩了也不会丢问题。
//
//   asktray                 常驻托盘（systemd 里跑）
//   asktray --status        打印宿主 health
//   asktray --set-theme aurora|cyber|paper|graphite
//   asktray --set-decor integrated|native
//   asktray --remember on|off
//   asktray --reset-position
#include <QActionGroup>
#include <QElapsedTimer>
#include <QIcon>
#include <QLinearGradient>
#include <QPixmap>
#include <QStandardPaths>
#include <cstdio>
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QLockFile>
#include <QGuiApplication>
#include <QMenu>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QScreen>
#include <QMessageBox>
#include <QPainter>
#include <QProcess>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QVariant>


#include <functional>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include "config.h"



static QString themeAccent(const QString &t);

// ---------- 角标：托盘不可用时的可见入口（圆角小钮，贴在屏右下） ----------
class Chip : public QWidget {
public:
    explicit Chip(std::function<void(QPoint)> onClick) : m_click(std::move(onClick)) {
        setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::NoDropShadowWindowHint);
        setAttribute(Qt::WA_TranslucentBackground);
        setFixedSize(46, 46);
        setCursor(Qt::PointingHandCursor);
        setToolTip(QString::fromUtf8("ask-gateway · 点一下是设置，拖一下是挪位置"));
        const QJsonObject pos = cfgGet("chip_pos").toObject();
        if (pos.contains("x")) move(pos.value("x").toInt(), pos.value("y").toInt());
        else if (const QScreen *sc = QGuiApplication::primaryScreen()) {
            const QRect g = sc->availableGeometry();
            move(g.right() - 70, g.bottom() - 90);
        }
    }
    void reload() {
        const QJsonObject pos = cfgGet("chip_pos").toObject();
        if (pos.contains("x")) move(pos.value("x").toInt(), pos.value("y").toInt());
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QString t = cfgGet("theme", "graphite").toString();
        QLinearGradient g(0, 0, width(), height());
        g.setColorAt(0, QColor(themeAccent(t)));
        g.setColorAt(1, QColor("#2b3a63"));
        p.setBrush(g);
        p.setPen(Qt::NoPen);
        p.drawEllipse(QRectF(3, 3, width() - 6, height() - 6));
        p.setBrush(QColor("#eef2ff"));
        for (int i = 0; i < 3; ++i) p.drawEllipse(QPointF(15 + i * 8, height() / 2.0), 2.6, 2.6);
    }
    void mousePressEvent(QMouseEvent *e) override {
        m_press = e->globalPosition().toPoint();
        m_start = pos();
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (!(e->buttons() & Qt::LeftButton)) return;
        const QPoint d = e->globalPosition().toPoint() - m_press;
        if (d.manhattanLength() > 4) { m_drag = true; move(m_start + d); }
    }
    void mouseReleaseEvent(QMouseEvent *e) override {
        if (m_drag) {
            cfgSet("chip_pos", QJsonObject{{"x", x()}, {"y", y()}});
            m_drag = false;
            return;
        }
        if (e->button() == Qt::LeftButton || e->button() == Qt::RightButton)
            m_click(e->globalPosition().toPoint());
    }
private:
    std::function<void(QPoint)> m_click;
    QPoint m_press, m_start;
    bool m_drag = false;
};

// ---------- XEmbed 托盘图标（Deepin 的托盘只认 XEmbed，不渲染第三方 SNI） ----------
class XTrayIcon {
public:
    XTrayIcon(std::function<void(QPoint)> onClick, std::function<void()> repaint)
        : m_click(std::move(onClick)), m_repaint(std::move(repaint)) {
        m_dpy = XOpenDisplay(nullptr);
        if (!m_dpy) return;
        const int scr = DefaultScreen(m_dpy);
        m_win = XCreateSimpleWindow(m_dpy, RootWindow(m_dpy, scr), 0, 0, 24, 24, 0, 0, 0);
        long info[2] = {0, 1};   // version 0, XEMBED_MAPPED
        const Atom xi = XInternAtom(m_dpy, "_XEMBED_INFO", False);
        XChangeProperty(m_dpy, m_win, xi, xi, 32, PropModeReplace, (unsigned char *)info, 2);
        XSelectInput(m_dpy, m_win, ExposureMask | ButtonPressMask | StructureNotifyMask | EnterWindowMask);

        const Atom sel = XInternAtom(m_dpy, "_NET_SYSTEM_TRAY_S0", False);
        const Window owner = XGetSelectionOwner(m_dpy, sel);
        if (!owner) { XDestroyWindow(m_dpy, m_win); m_win = 0; return; }
        XClientMessageEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = ClientMessage;
        ev.window = owner;
        ev.message_type = XInternAtom(m_dpy, "_NET_SYSTEM_TRAY_OPCODE", False);
        ev.format = 32;
        ev.data.l[0] = CurrentTime;
        ev.data.l[1] = 0;            // SYSTEM_TRAY_REQUEST_DOCK
        ev.data.l[2] = m_win;
        XSendEvent(m_dpy, owner, False, NoEventMask, (XEvent *)&ev);
        XMapWindow(m_dpy, m_win);
        XFlush(m_dpy);
        m_gc = XCreateGC(m_dpy, m_win, 0, nullptr);
        m_pix = XCreatePixmap(m_dpy, m_win, 24, 24, (unsigned)DefaultDepth(m_dpy, scr));
    }
    ~XTrayIcon() {
        if (m_dpy) {
            if (m_win) XDestroyWindow(m_dpy, m_win);
            XCloseDisplay(m_dpy);
        }
    }
    bool ok() const { return m_dpy && m_win; }

    void setPixmap(const QPixmap &pm) {
        if (!ok()) return;
        QImage img = pm.toImage().convertToFormat(QImage::Format_RGB32);
        if (img.size() != QSize(24, 24)) img = img.scaled(24, 24, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                                                .convertToFormat(QImage::Format_RGB32);
        XImage *xi = XCreateImage(m_dpy, DefaultVisual(m_dpy, DefaultScreen(m_dpy)),
                                  (unsigned)DefaultDepth(m_dpy, DefaultScreen(m_dpy)), ZPixmap, 0,
                                  (char *)img.bits(), 24, 24, 32, 0);
        if (!xi) return;
        XPutImage(m_dpy, m_pix, m_gc, xi, 0, 0, 0, 0, 24, 24);
        xi->data = nullptr;
        XDestroyImage(xi);
        XSetWindowBackgroundPixmap(m_dpy, m_win, m_pix);
        XClearWindow(m_dpy, m_win);
        XFlush(m_dpy);
    }

    void poll() {
        if (!ok()) return;
        while (XPending(m_dpy)) {
            XEvent e;
            XNextEvent(m_dpy, &e);
            if (e.type == Expose) {
                XClearWindow(m_dpy, m_win);
            } else if (e.type == ButtonPress) {
                m_click(QCursor::pos());
            } else if (e.type == DestroyNotify) {
                m_win = 0;
            }
        }
    }

private:
    Display *m_dpy = nullptr;
    Window m_win = 0;
    GC m_gc = nullptr;
    Pixmap m_pix = 0;
    std::function<void(QPoint)> m_click;
    std::function<void()> m_repaint;
};

static QString sockPath() {
    return qEnvironmentVariable("ASKD_SOCK", QString("/run/user/1000/askd.sock"));
}

static QJsonObject askdCall(const QJsonObject &req, int waitMs = 1500) {
    QLocalSocket s;
    s.connectToServer(sockPath());
    if (!s.waitForConnected(1200)) return {};
    s.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + QByteArray("\n"));
    s.flush();
    QElapsedTimer t; t.start();
    while (t.elapsed() < waitMs) {
        if (s.canReadLine())
            return QJsonDocument::fromJson(s.readLine()).object();
        s.waitForReadyRead(200);
    }
    return {};
}

static QString themeAccent(const QString &t) {
    if (t == "aurora") return "#7aa2ff";
    if (t == "cyber")  return "#00e5ff";
    if (t == "paper")  return "#8a5a2b";
    return "#5b8cff";
}

static QIcon trayIcon(const QString &theme);

static QString iconFilePath() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
           + "/icons/hicolor/64x64/apps/ask-gateway.png";
}

static bool ensureIconFile(const QString &theme) {
    const QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/icons/hicolor";
    bool any = false;
    for (int sz : {16, 22, 24, 32, 48, 64}) {
        const QString p = QString("%1/%2x%2/apps/ask-gateway.png").arg(base).arg(sz);
        if (QFile::exists(p)) { any = true; continue; }
        QDir().mkpath(QFileInfo(p).absolutePath());
        any |= trayIcon(theme).pixmap(sz, sz).save(p, "PNG");
    }
    return any;
}

static QIcon trayIcon(const QString &theme) {
    QPixmap pm(64, 64);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    QLinearGradient g(0, 0, 64, 64);
    g.setColorAt(0, QColor(themeAccent(theme)));
    g.setColorAt(1, QColor("#2b3a63"));
    p.setBrush(g);
    p.setPen(Qt::NoPen);
    p.drawRoundedRect(QRectF(4, 4, 56, 56), 14, 14);
    p.setBrush(QColor("#eef2ff"));
    for (int i = 0; i < 3; ++i) p.drawEllipse(QPointF(20 + i * 12, 32), 3.4, 3.4);
    p.end();
    return QIcon(pm);
}

static QString sysctl(const QStringList &args) {
    QProcess p;
    p.start("systemctl", QStringList{"--user"} + args);
    if (!p.waitForFinished(4000)) { p.kill(); return "timeout"; }
    return (p.readAllStandardOutput() + p.readAllStandardError()).trimmed();
}

static bool serviceEnabled(const QString &unit) {
    return sysctl({"is-enabled", unit}) == "enabled";
}

class Tray : public QObject {
public:
    Tray() {
        m_tray = new QSystemTrayIcon(this);
        m_menu = new QMenu;
        m_tray->setContextMenu(m_menu);
        m_tray->setToolTip(QString::fromUtf8("ask-gateway"));
        connect(m_menu, &QMenu::aboutToShow, this, &Tray::rebuild);
        connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
            if (r == QSystemTrayIcon::Trigger) {
                const QJsonObject h = askdCall({{"op", "health"}});
                m_tray->showMessage(QString::fromUtf8("ask-gateway"),
                                    h.isEmpty() ? QString::fromUtf8("宿主未运行")
                                                : QString::fromUtf8("运行中 · 队列 %1").arg(h.value("health").toObject().value("queue").toInt()),
                                    QSystemTrayIcon::Information, 2500);
            }
        });
        ensureIconFile(cfgGet("theme", "graphite").toString());
        applyTheme();
        rebuild();
        m_tray->show();
        if (cfgGet("chip", true).toBool()) {
            m_chip = new Chip([this](QPoint p) { previewMenu(p); });
            m_chip->show();
        }
        m_tick = new QTimer(this);
        m_tick->setInterval(4000);
        connect(m_tick, &QTimer::timeout, this, [this] { applyTheme(); });
        m_tick->start();

    }

    void previewMenu(const QPoint &at) {
        QTimer::singleShot(0, this, [this, at] {
            rebuild();
            m_menu->popup(at);
            m_menu->raise();
        });
    }

    void notify(const QString &s) {
        m_tray->showMessage(QString::fromUtf8("ask-gateway"), s, QSystemTrayIcon::Information, 2500);
    }

private:
    void applyTheme() {
        static QString last;
        const QString t = cfgGet("theme", "graphite").toString();
        if (t == last && !m_tray->icon().isNull()) return;
        last = t;
        ensureIconFile(t);
        QColor bg = QColor("#171a21"), fg = QColor("#e7eaf0"), line = QColor("#2b313c"), sel = QColor("#24304a"), acc = QColor(themeAccent(t));
        if (t == "aurora") { bg = QColor("#141d33"); fg = QColor("#e8eeff"); line = QColor("#2c3d63"); sel = QColor("#22325a"); }
        if (t == "cyber")  { bg = QColor("#0e0f18"); fg = QColor("#ece9ff"); line = QColor("#2a2440"); sel = QColor("#1b1630"); }
        if (t == "paper")  { bg = QColor("#fffdf8"); fg = QColor("#221f1a"); line = QColor("#ddd6c8"); sel = QColor("#ece7db"); }
        qApp->setStyleSheet(QString(
            "QMenu{background:%1;color:%2;border:1px solid %3;border-radius:8px;padding:6px}"
            "QMenu::item{padding:6px 22px 6px 26px;border-radius:6px}"
            "QMenu::item:selected{background:%4;color:%5}"
            "QMenu::item:disabled{color:%6}"
            "QMenu::separator{height:1px;background:%3;margin:5px 10px}"
            "QMenu::right-arrow{width:10px}")
            .arg(bg.name(), fg.name(), line.name(), sel.name(), fg.name(), QColor(fg).lighter(120).name()));
        m_menu->setStyleSheet(qApp->styleSheet());
        QIcon named = QIcon::fromTheme("ask-gateway");
        m_tray->setIcon(named.isNull() ? trayIcon(t) : named);
        if (m_chip) m_chip->update();
    }

    void setTheme(const QString &t) {
        cfgSet("theme", t);
        applyTheme();
        notify(QString::fromUtf8("主题已切换：%1（下一个窗口生效）").arg(t));
    }

    void rebuild() {
        m_menu->clear();
        const QJsonObject h = askdCall({{"op", "health"}});
        const bool up = !h.isEmpty() && h.value("status").toString() == "ok";
        auto *st = m_menu->addAction(up
            ? QString::fromUtf8("● 守护运行中 · 队列 %1").arg(h.value("health").toObject().value("queue").toInt())
            : QString::fromUtf8("○ 守护未运行"));
        st->setEnabled(false);
        m_menu->addSeparator();

        const QString theme = cfgGet("theme", "graphite").toString();
        QMenu *tm = m_menu->addMenu(QString::fromUtf8("主题"));
        QActionGroup *tg = new QActionGroup(tm);
        const QStringList themes{"graphite", "aurora", "cyber", "paper"};
        for (const QString &t : themes) {
            auto *a = tm->addAction(t);
            a->setCheckable(true);
            a->setChecked(t == theme);
            tg->addAction(a);
            connect(a, &QAction::triggered, this, [this, t] { setTheme(t); });
        }

        const QString decor = cfgGet("decor", "integrated").toString();
        QMenu *dm = m_menu->addMenu(QString::fromUtf8("标题栏"));
        QActionGroup *dg = new QActionGroup(dm);
        auto *d1 = dm->addAction(QString::fromUtf8("跟随主题（无系统边框）"));
        auto *d2 = dm->addAction(QString::fromUtf8("系统原生"));
        d1->setCheckable(true); d2->setCheckable(true);
        d1->setChecked(decor != "native"); d2->setChecked(decor == "native");
        dg->addAction(d1); dg->addAction(d2);
        connect(d1, &QAction::triggered, this, [this] { cfgSet("decor", "integrated"); notify(QString::fromUtf8("标题栏：跟随主题")); });
        connect(d2, &QAction::triggered, this, [this] { cfgSet("decor", "native"); notify(QString::fromUtf8("标题栏：系统原生")); });

        auto *rp = m_menu->addAction(QString::fromUtf8("记住窗口位置"));
        rp->setCheckable(true);
        rp->setChecked(cfgGet("remember_position", true).toBool());
        connect(rp, &QAction::triggered, this, [this](bool on) { cfgSet("remember_position", on); });

        auto *ch = m_menu->addAction(QString::fromUtf8("右下角角标"));
        ch->setCheckable(true);
        ch->setChecked(cfgGet("chip", true).toBool());
        connect(ch, &QAction::triggered, this, [this](bool on) {
            cfgSet("chip", on);
            if (on && !m_chip) {
                m_chip = new Chip([this](QPoint p) { previewMenu(p); });
                m_chip->show();
            } else if (!on && m_chip) { m_chip->hide(); }
        });

        auto *reset = m_menu->addAction(QString::fromUtf8("重置窗口位置"));
        connect(reset, &QAction::triggered, this, [this] {
            QJsonObject o = cfgLoad(); o.remove("position"); cfgSave(o);
            notify(QString::fromUtf8("位置已重置，下次居中"));
        });

        m_menu->addSeparator();
        QMenu *autoM = m_menu->addMenu(QString::fromUtf8("开机自启"));
        auto *a1 = autoM->addAction(QString::fromUtf8("守护 askd.service"));
        auto *a2 = autoM->addAction(QString::fromUtf8("托盘 asktray.service"));
        a1->setCheckable(true); a2->setCheckable(true);
        a1->setChecked(serviceEnabled("askd.service"));
        a2->setChecked(serviceEnabled("asktray.service"));
        connect(a1, &QAction::triggered, this, [this](bool on) {
            sysctl(on ? QStringList{"enable", "--now", "askd.service"} : QStringList{"disable", "askd.service"});
            notify(on ? QString::fromUtf8("守护将随登录启动") : QString::fromUtf8("守护自启已关闭"));
        });
        connect(a2, &QAction::triggered, this, [this](bool on) {
            sysctl(on ? QStringList{"enable", "asktray.service"} : QStringList{"disable", "asktray.service"});
            notify(on ? QString::fromUtf8("托盘将随登录启动") : QString::fromUtf8("托盘自启已关闭"));
        });

        m_menu->addSeparator();
        auto *restart = m_menu->addAction(up ? QString::fromUtf8("重启守护") : QString::fromUtf8("启动守护"));
        connect(restart, &QAction::triggered, this, [this] {
            sysctl({"restart", "askd.service"});
            notify(QString::fromUtf8("守护已重启"));
        });
        if (up) {
            auto *stop = m_menu->addAction(QString::fromUtf8("停止守护"));
            connect(stop, &QAction::triggered, this, [this] {
                sysctl({"stop", "askd.service"});
                notify(QString::fromUtf8("守护已停止"));
            });
        }

        auto *log = m_menu->addAction(QString::fromUtf8("最近记录…"));
        connect(log, &QAction::triggered, this, [this] {
            QFile f(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/ask-gateway/answers.jsonl");
            if (!f.open(QIODevice::ReadOnly)) { notify(QString::fromUtf8("暂无留档")); return; }
            const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
            QString body;
            for (int i = qMax(0, lines.size() - 5); i < lines.size(); ++i) {
                const QJsonObject o = QJsonDocument::fromJson(lines[i].toUtf8()).object();
                body += QString::fromUtf8("%1  %2  via=%3  %4\n")
                            .arg(QDateTime::fromSecsSinceEpoch(qint64(o.value("ts").toDouble())).toString("HH:mm:ss"),
                                 o.value("headline").toString().left(28),
                                 o.value("via").toString(),
                                 o.value("choice").toString());
            }
            QMessageBox::information(nullptr, QString::fromUtf8("最近 5 条"), body);
        });

        m_menu->addSeparator();
        auto *quit = m_menu->addAction(QString::fromUtf8("退出托盘"));
        connect(quit, &QAction::triggered, this, [] {
            sysctl({"stop", "asktray.service"});
            QApplication::quit();
        });
    }

    QSystemTrayIcon *m_tray;
    Chip *m_chip = nullptr;
    QMenu *m_menu;
    QTimer *m_tick = nullptr;
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName("ask-gateway");
    QApplication::setApplicationDisplayName("ask-gateway");
    QApplication::setDesktopFileName("ask-gateway");
    QApplication::setQuitOnLastWindowClosed(false);
    const QStringList args = app.arguments();

    if (args.contains("--status")) {
        QJsonObject h = askdCall({{"op", "health"}});
        printf("%s\n", QJsonDocument(h.isEmpty() ? QJsonObject{{"status", "down"}} : h).toJson(QJsonDocument::Compact).constData());
        return 0;
    }
    if (args.contains("--set-theme")) {
        const QString t = args.value(args.indexOf("--set-theme") + 1);
        if (t.isEmpty()) return 2;
        cfgSet("theme", t);
        printf("theme=%s\n", t.toUtf8().constData());
        return 0;
    }
    if (args.contains("--set-decor")) {
        const QString d = args.value(args.indexOf("--set-decor") + 1);
        cfgSet("decor", d);
        printf("decor=%s\n", d.toUtf8().constData());
        return 0;
    }
    if (args.contains("--remember")) {
        const QString v = args.value(args.indexOf("--remember") + 1);
        cfgSet("remember_position", v != "off" && v != "0" && v != "false");
        printf("remember_position=%d\n", v != "off");
        return 0;
    }
    if (args.contains("--reset-position")) {
        QJsonObject o = cfgLoad(); o.remove("position"); cfgSave(o);
        printf("position reset\n");
        return 0;
    }

    if (args.contains("--preview-menu")) {
        Tray *t = new Tray;
        const int xi = args.indexOf("--preview-menu");
        const int x = args.value(xi + 1).toInt();
        const int y = args.value(xi + 2).toInt();
        QTimer::singleShot(300, [t, x, y] { t->previewMenu(QPoint(x, y)); });
        QTimer::singleShot(12000, [] { QApplication::quit(); });
        return app.exec();
    }

    QLockFile lock(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation) + "/ask-gateway/asktray.lock");
    if (!lock.tryLock(0)) return 0;
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        qWarning("当前桌面没有系统托盘");
        return 3;
    }
    Tray tray;
    return app.exec();
}
