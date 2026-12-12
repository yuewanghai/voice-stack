#include "session_target_state.h"

#include <QtTest>

using voice::ui::SessionTargetState;
using voice::ui::TargetTicket;

namespace {

TargetTicket ticket(const QString &id)
{
    TargetTicket t;
    t.ticketId = id;
    t.appId = QStringLiteral("app-") + id;
    return t;
}

} // namespace

class SessionTargetStateTest : public QObject {
    Q_OBJECT

private slots:
    void beginSessionFreezesCurrent()
    {
        SessionTargetState state;
        state.setCurrent(ticket(QStringLiteral("t1")));
        state.beginSession(false);

        QCOMPARE(state.session().ticketId, QStringLiteral("t1"));
        QCOMPARE(state.current().ticketId, QStringLiteral("t1"));
        QVERIFY(!state.restorePreviousOnDiscard());
    }

    void overlapKeepsOldSession()
    {
        SessionTargetState state;
        state.setCurrent(ticket(QStringLiteral("old")));
        state.beginSession(false);
        state.setCurrent(ticket(QStringLiteral("new")));
        state.beginSession(true);

        QCOMPARE(state.session().ticketId, QStringLiteral("new"));
        QVERIFY(state.restorePreviousOnDiscard());
        QCOMPARE(state.session().ticketId, QStringLiteral("old"));
        QVERIFY(!state.restorePreviousOnDiscard());
    }

    void nonOverlapClearsStalePrevious()
    {
        SessionTargetState state;
        state.setCurrent(ticket(QStringLiteral("old")));
        state.beginSession(false);
        state.setCurrent(ticket(QStringLiteral("new")));
        state.beginSession(true);
        state.beginSession(false);

        QCOMPARE(state.session().ticketId, QStringLiteral("new"));
        QVERIFY(!state.restorePreviousOnDiscard());
    }

    void cancelMatchesCurrentOrSession()
    {
        SessionTargetState state;
        state.setCurrent(ticket(QStringLiteral("current")));
        state.beginSession(false);
        state.setCurrent(ticket(QStringLiteral("next")));

        QVERIFY(state.matchesCancel(QStringLiteral("current")));
        QVERIFY(state.matchesCancel(QStringLiteral("next")));
        QVERIFY(!state.matchesCancel(QStringLiteral("other")));
        QVERIFY(!state.matchesCancel(QString()));
    }

    void focusMatchesActiveSessionOrCurrent()
    {
        SessionTargetState state;
        state.setCurrent(ticket(QStringLiteral("current")));
        state.beginSession(false);

        QVERIFY(state.matchesFocus(QStringLiteral("current"), true));
        QVERIFY(state.matchesFocus(QStringLiteral("current"), false));
        QVERIFY(state.matchesFocus(QString(), false));
    }

    void focusDoesNotMatchInactiveSession()
    {
        SessionTargetState state;
        state.setCurrent(ticket(QStringLiteral("session")));
        state.beginSession(false);
        state.setCurrent(ticket(QStringLiteral("other")));

        QVERIFY(!state.matchesFocus(QStringLiteral("session"), false));
        QVERIFY(state.matchesFocus(QStringLiteral("session"), true));
    }

    void invalidateOnlyClearsCurrent()
    {
        SessionTargetState state;
        state.setCurrent(ticket(QStringLiteral("t1")));
        state.beginSession(false);
        state.invalidateCurrent();

        QVERIFY(!state.current().isValid());
        QCOMPARE(state.session().ticketId, QStringLiteral("t1"));
    }
};

QTEST_GUILESS_MAIN(SessionTargetStateTest)

#include "session_target_state_test.moc"
