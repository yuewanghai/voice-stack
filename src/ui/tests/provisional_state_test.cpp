#include "provisional_state.h"

#include <QtTest>

using voice::ui::ProvisionalState;

class ProvisionalStateTest : public QObject {
    Q_OBJECT

private slots:
    void defaultIsIdle()
    {
        ProvisionalState state;
        QVERIFY(!state.active());
        QVERIFY(!state.hadVoice());
        QCOMPARE(state.onsetMs(), -1);
        QCOMPARE(state.retryStartMonoMs(), qint64(0));
        QVERIFY(!state.releasePending());
    }

    void beginStartsEmptyWindow()
    {
        ProvisionalState state;
        state.begin();
        QVERIFY(state.active());
        QVERIFY(!state.hadVoice());
        QCOMPARE(state.onsetMs(), -1);
        QCOMPARE(state.retryStartMonoMs(), qint64(0));
        QVERIFY(!state.releasePending());
    }

    void beginResetsPreviousWindow()
    {
        ProvisionalState state;
        state.begin();
        state.markVoice(48);
        state.beginRetry(1000);
        state.markReleasePending(2000);

        state.begin();
        QVERIFY(state.active());
        QVERIFY(!state.hadVoice());
        QCOMPARE(state.onsetMs(), -1);
        QCOMPARE(state.retryStartMonoMs(), qint64(0));
        QVERIFY(!state.releasePending());
    }

    void markVoiceDoesNotImplyActive()
    {
        ProvisionalState state;
        state.markVoice(64);
        QVERIFY(!state.active());
        QVERIFY(state.hadVoice());
        QCOMPARE(state.onsetMs(), 64);
    }

    void commitStopsActiveAndClearsRetry()
    {
        ProvisionalState state;
        state.begin();
        state.markVoice(80);
        state.beginRetry(500);
        state.commit();

        QVERIFY(!state.active());
        QVERIFY(state.hadVoice());
        QCOMPARE(state.onsetMs(), 80);
        QCOMPARE(state.retryStartMonoMs(), qint64(0));
    }

    void beginRetryIsIdempotent()
    {
        ProvisionalState state;
        QVERIFY(state.beginRetry(700));
        QVERIFY(!state.beginRetry(900));
        QCOMPARE(state.retryStartMonoMs(), qint64(700));
    }

    void retryExpiresAtWindowBoundary()
    {
        ProvisionalState state;
        QVERIFY(!state.retryExpired(100, 200));
        state.beginRetry(1000);
        QVERIFY(!state.retryExpired(1199, 200));
        QVERIFY(state.retryExpired(1200, 200));
    }

    void clearRetryMakesWindowInactive()
    {
        ProvisionalState state;
        state.beginRetry(3000);
        state.clearRetry();
        QCOMPARE(state.retryStartMonoMs(), qint64(0));
        QVERIFY(!state.retryExpired(9999, 100));
    }

    void releasePendingKeepsPhysicalTime()
    {
        ProvisionalState state;
        state.markReleasePending(4321);
        QVERIFY(state.releasePending());
        QCOMPARE(state.releaseMonoMs(), qint64(4321));

        state.clearReleasePending();
        QVERIFY(!state.releasePending());
        QCOMPARE(state.releaseMonoMs(), qint64(0));
    }

    void deactivateDoesNotClearRetryByItself()
    {
        ProvisionalState state;
        state.begin();
        state.beginRetry(1234);
        state.deactivate();
        QVERIFY(!state.active());
        QCOMPARE(state.retryStartMonoMs(), qint64(1234));
    }

    void resetClearsEverything()
    {
        ProvisionalState state;
        state.begin();
        state.markVoice(15);
        state.beginRetry(100);
        state.markReleasePending(200);
        state.reset();

        QVERIFY(!state.active());
        QVERIFY(!state.hadVoice());
        QCOMPARE(state.onsetMs(), -1);
        QCOMPARE(state.retryStartMonoMs(), qint64(0));
        QVERIFY(!state.releasePending());
        QCOMPARE(state.releaseMonoMs(), qint64(0));
    }
};

QTEST_GUILESS_MAIN(ProvisionalStateTest)

#include "provisional_state_test.moc"
