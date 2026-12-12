#include "asr_snapshot_router.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QtTest>

using voice::ui::AsrSnapshotRouter;

namespace {

QJsonObject sentence(int sid, const QString &text)
{
    return QJsonObject{{QStringLiteral("sid"), sid},
                       {QStringLiteral("text"), text}};
}

QJsonObject snapshot(quint64 sessionId, const QString &state,
                     const QJsonArray &tail = {}, const QString &composing = {})
{
    QJsonObject root{
        {QStringLiteral("session_id"), static_cast<double>(sessionId)},
        {QStringLiteral("state"), state},
        {QStringLiteral("committed_tail"), tail},
    };
    if (!composing.isEmpty()) {
        root.insert(QStringLiteral("composing"),
                    QJsonObject{{QStringLiteral("text"), composing}});
    }
    return root;
}

} // namespace

class AsrSnapshotRouterTest : public QObject {
    Q_OBJECT

private slots:
    void mergeKeepsLatestFrame()
    {
        AsrSnapshotRouter router;
        const QJsonObject first = snapshot(1, QStringLiteral("streaming"), {}, QStringLiteral("你"));
        const QJsonObject second = snapshot(1, QStringLiteral("streaming"), {}, QStringLiteral("你好"));

        QCOMPARE(router.enqueue(0, first, false), AsrSnapshotRouter::EnqueueAction::ScheduleDrain);
        QCOMPARE(router.enqueue(0, second, false), AsrSnapshotRouter::EnqueueAction::MergedIntoPending);

        QJsonObject taken;
        QVERIFY(router.takePending(0, &taken));
        QCOMPARE(taken.value(QStringLiteral("composing")).toObject()
                     .value(QStringLiteral("text")).toString(),
                 QStringLiteral("你好"));
        QVERIFY(!router.takePending(0, &taken));
    }

    void importantFrameIsNotMerged()
    {
        AsrSnapshotRouter router;
        QCOMPARE(router.enqueue(1, snapshot(7, QStringLiteral("finishing")), true),
                 AsrSnapshotRouter::EnqueueAction::DeliverImmediately);

        QJsonObject taken;
        QVERIFY(!router.takePending(1, &taken));
    }

    void resetClearsTextAndPending()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.activeSlot = true;
        const QJsonObject committed = snapshot(
            1, QStringLiteral("streaming"), QJsonArray{sentence(1, QStringLiteral("第一句"))});
        QVERIFY(router.route(0, committed, ctx).accepted);
        QCOMPARE(router.text(0), QStringLiteral("第一句"));

        router.enqueue(0, snapshot(1, QStringLiteral("streaming")), false);
        router.resetSlot(0);
        QCOMPARE(router.text(0), QString());
        QJsonObject taken;
        QVERIFY(!router.takePending(0, &taken));

        // sid 集合也被清掉，同一 sid 在新会话里可以重新累积。
        QVERIFY(router.route(0, committed, ctx).accepted);
        QCOMPARE(router.text(0), QStringLiteral("第一句"));
    }

    void committedTailDeduplicatesAndJoins()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.activeSlot = true;
        const QJsonObject root = snapshot(
            1, QStringLiteral("streaming"),
            QJsonArray{sentence(1, QStringLiteral("第一句")),
                       sentence(1, QStringLiteral("重复")),
                       sentence(2, QStringLiteral("第二句"))});
        QVERIFY(router.route(0, root, ctx).accepted);
        QCOMPARE(router.text(0), QStringLiteral("第一句\n第二句"));
    }

    void staleSessionWithPayloadLogsAndDrops()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.expectedSessionId = 2;
        const QJsonObject stale = snapshot(
            1, QStringLiteral("streaming"), QJsonArray{sentence(1, QStringLiteral("旧文本"))});

        const auto result = router.route(0, stale, ctx);
        QVERIFY(result.staleDrop);
        QVERIFY(result.staleLog);
        QVERIFY(!result.accepted);
        QCOMPARE(router.text(0), QString());
    }

    void staleIdleHeartbeatIsSilent()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.expectedSessionId = 2;

        const auto result = router.route(0, snapshot(1, QStringLiteral("idle")), ctx);
        QVERIFY(result.staleDrop);
        QVERIFY(!result.staleLog);
        QVERIFY(!result.accepted);
    }

    void awaitingStartDropsIdle()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.expectedSessionId = 1;
        ctx.activeSlot = true;
        ctx.awaitingStart = true;

        const auto result = router.route(0, snapshot(1, QStringLiteral("idle")), ctx);
        QVERIFY(result.droppedStaleIdle);
        QVERIFY(!result.accepted);
    }

    void awaitingStartClearsOnStreaming()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.expectedSessionId = 1;
        ctx.activeSlot = true;
        ctx.awaitingStart = true;

        const auto result = router.route(0, snapshot(1, QStringLiteral("streaming")), ctx);
        QVERIFY(result.accepted);
        QVERIFY(result.clearAwaitingStart);
        QVERIFY(result.emitSnapshot);
    }

    void drainingIdleReturnsTrimmedDeferredFinal()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.expectedSessionId = 1;
        ctx.draining = true;
        const QJsonObject committed = snapshot(
            1, QStringLiteral("streaming"),
            QJsonArray{sentence(1, QStringLiteral(" 旧会话 "))});

        QVERIFY(router.route(0, committed, ctx).accepted);
        const auto idle = router.route(0, snapshot(1, QStringLiteral("idle")), ctx);
        QVERIFY(idle.accepted);
        QVERIFY(idle.deferredFinal);
        QCOMPARE(idle.deferredText, QStringLiteral("旧会话"));
        QVERIFY(idle.clearDraining);
        QVERIFY(idle.clearAwaitingStart);
        QVERIFY(idle.prewarm);
        QVERIFY(idle.clearTaskActive);
        // 收尾正文只能走 deferredFinal；再进 UI 快照就会用当前会话号收口。
        QVERIFY(!idle.emitSnapshot);
    }

    void drainingFailedReturnsEmptyDeferredFinal()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.expectedSessionId = 1;
        ctx.draining = true;

        const auto failed = router.route(0, snapshot(1, QStringLiteral("failed")), ctx);
        QVERIFY(failed.accepted);
        QVERIFY(failed.deferredFinal);
        QCOMPARE(failed.deferredText, QString());
    }

    void inactiveSlotDoesNotEmitToUi()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.expectedSessionId = 1;
        ctx.activeSlot = false;

        const auto result = router.route(1, snapshot(1, QStringLiteral("streaming")), ctx);
        QVERIFY(result.accepted);
        QVERIFY(!result.emitSnapshot);
    }

    void zeroSessionIdIdleIsLegal()
    {
        AsrSnapshotRouter router;
        AsrSnapshotRouter::RouteContext ctx;
        ctx.expectedSessionId = 2;
        ctx.activeSlot = true;

        const auto result = router.route(0, snapshot(0, QStringLiteral("idle")), ctx);
        QVERIFY(result.accepted);
        QVERIFY(result.emitSnapshot);
        QVERIFY(result.clearTaskActive);
    }
};

QTEST_GUILESS_MAIN(AsrSnapshotRouterTest)

#include "asr_snapshot_router_test.moc"
