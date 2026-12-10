#include "session_snapshot.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtTest>

using namespace voice::ui;

class SessionSnapshotTest : public QObject {
    Q_OBJECT

private slots:
    void decodeFields();
    void missingLevelIsDistinctFromZero();
    void rejectsStaleSequence();
    void dedupesCommittedSid();
    void keepsPartialWhenComposingEmpty();
    void clearsPartialOnExplicitComposingNull();
    void recordsEndedSeq();
    void joinsSentencesWithConfiguredSeparator();
};

void SessionSnapshotTest::decodeFields()
{
    QJsonObject root;
    root.insert(QStringLiteral("seq"), 42);
    root.insert(QStringLiteral("state"), QStringLiteral("streaming"));
    root.insert(QStringLiteral("level"), 7);
    root.insert(QStringLiteral("ended_seq"), 3);

    QJsonObject composing;
    composing.insert(QStringLiteral("sid"), 11);
    composing.insert(QStringLiteral("text"), QStringLiteral("正在识别"));
    root.insert(QStringLiteral("composing"), composing);

    QJsonArray tail;
    QJsonObject sentence;
    sentence.insert(QStringLiteral("sid"), 12);
    sentence.insert(QStringLiteral("text"), QStringLiteral("第一句"));
    tail.append(sentence);
    root.insert(QStringLiteral("committed_tail"), tail);

    QJsonObject error;
    error.insert(QStringLiteral("code"), 1008);
    error.insert(QStringLiteral("msg"), QStringLiteral("boom"));
    root.insert(QStringLiteral("last_error"), error);

    const SnapshotFrame frame = decodeSnapshot(root);
    QVERIFY(frame.valid);
    QCOMPARE(frame.seq, 42);
    QCOMPARE(frame.state, QStringLiteral("streaming"));
    QVERIFY(frame.hasLevel);
    QCOMPARE(frame.level, 7);
    QCOMPARE(frame.composingText, QStringLiteral("正在识别"));
    QCOMPARE(frame.endedSeq, 3);
    QCOMPARE(frame.errorCode, 1008);
    QCOMPARE(frame.errorMessage, QStringLiteral("boom"));
    QCOMPARE(frame.committedTail.size(), 1);
    QCOMPARE(frame.committedTail.first().sid, 12);
    QCOMPARE(frame.committedTail.first().text, QStringLiteral("第一句"));
}

void SessionSnapshotTest::missingLevelIsDistinctFromZero()
{
    QJsonObject root;
    root.insert(QStringLiteral("seq"), 43);
    root.insert(QStringLiteral("state"), QStringLiteral("streaming"));
    root.insert(QStringLiteral("level"), 0);
    SnapshotFrame zero = decodeSnapshot(root);
    QVERIFY(zero.hasLevel);
    QCOMPARE(zero.level, 0);

    root.remove(QStringLiteral("level"));
    SnapshotFrame missing = decodeSnapshot(root);
    QVERIFY(missing.valid);
    QVERIFY(!missing.hasLevel);
    QCOMPARE(missing.level, 0);
}

void SessionSnapshotTest::rejectsStaleSequence()
{
    SnapshotTextAccumulator acc;
    QVERIFY(acc.acceptSequence(10));
    QVERIFY(!acc.acceptSequence(9));
    QVERIFY(acc.acceptSequence(11));
    QCOMPARE(acc.lastSeq(), 11);
}

void SessionSnapshotTest::dedupesCommittedSid()
{
    SnapshotTextAccumulator acc;
    SnapshotFrame frame;
    frame.state = QStringLiteral("streaming");
    frame.seq = 1;
    frame.committedTail = {
        CommittedSentence{1, QStringLiteral("甲")},
        CommittedSentence{2, QStringLiteral("乙")},
    };
    QVERIFY(acc.acceptSequence(frame.seq));
    const auto first = acc.applyText(frame);
    QVERIFY(first.finalChanged);
    QCOMPARE(first.finalText, QStringLiteral("甲\n乙"));

    SnapshotFrame duplicate = frame;
    duplicate.seq = 2;
    duplicate.committedTail = {
        CommittedSentence{2, QStringLiteral("乙")},
        CommittedSentence{3, QStringLiteral("丙")},
    };
    QVERIFY(acc.acceptSequence(duplicate.seq));
    const auto second = acc.applyText(duplicate);
    QVERIFY(second.finalChanged);
    QCOMPARE(second.finalText, QStringLiteral("甲\n乙\n丙"));
}

void SessionSnapshotTest::joinsSentencesWithConfiguredSeparator()
{
    SnapshotFrame frame;
    frame.state = QStringLiteral("streaming");
    frame.seq = 1;
    frame.committedTail = {
        CommittedSentence{1, QStringLiteral("第一句")},
        CommittedSentence{2, QStringLiteral("第二句")},
    };

    SnapshotTextAccumulator space;
    space.setSentenceSeparator(QStringLiteral("space"));
    QVERIFY(space.acceptSequence(frame.seq));
    QCOMPARE(space.applyText(frame).finalText, QStringLiteral("第一句 第二句"));

    SnapshotTextAccumulator period;
    period.setSentenceSeparator(QStringLiteral("period"));
    QVERIFY(period.acceptSequence(frame.seq));
    QCOMPARE(period.applyText(frame).finalText, QStringLiteral("第一句。第二句"));

    QCOMPARE(applySentenceSeparator(QStringLiteral("甲\n乙"), QStringLiteral("newline")),
             QStringLiteral("甲\n乙"));
    QCOMPARE(applySentenceSeparator(QStringLiteral("甲\n乙"), QStringLiteral("space")),
             QStringLiteral("甲 乙"));
    QCOMPARE(applySentenceSeparator(QStringLiteral("甲\n乙。"), QStringLiteral("period")),
             QStringLiteral("甲。乙。"));
}

void SessionSnapshotTest::keepsPartialWhenComposingEmpty()
{
    SnapshotTextAccumulator acc;
    SnapshotFrame frame;
    frame.seq = 1;
    frame.composingText = QStringLiteral("半句");
    QVERIFY(acc.acceptSequence(frame.seq));
    const auto first = acc.applyText(frame);
    QVERIFY(first.partialChanged);
    QCOMPARE(first.partialText, QStringLiteral("半句"));

    SnapshotFrame empty = frame;
    empty.seq = 2;
    empty.composingText.clear();
    QVERIFY(acc.acceptSequence(empty.seq));
    const auto second = acc.applyText(empty);
    QVERIFY(!second.partialChanged);
    QCOMPARE(second.partialText, QStringLiteral("半句"));
}

void SessionSnapshotTest::clearsPartialOnExplicitComposingNull()
{
    SnapshotTextAccumulator acc;
    SnapshotFrame frame;
    frame.seq = 1;
    frame.hasComposing = true;
    frame.composingText = QStringLiteral("半句");
    QVERIFY(acc.acceptSequence(frame.seq));
    QVERIFY(acc.applyText(frame).partialChanged);

    SnapshotFrame finalFrame = frame;
    finalFrame.seq = 2;
    // decodeSnapshot 看到 composing:null 时会置 hasComposing=true，text 为空。
    finalFrame.hasComposing = true;
    finalFrame.composingText.clear();
    finalFrame.endedSeq = 1;
    QVERIFY(acc.acceptSequence(finalFrame.seq));
    const auto second = acc.applyText(finalFrame);
    QVERIFY(second.partialChanged);
    QVERIFY(second.partialText.isEmpty());
}

void SessionSnapshotTest::recordsEndedSeq()
{
    SnapshotTextAccumulator acc;
    SnapshotFrame frame;
    frame.endedSeq = 5;
    QVERIFY(acc.acceptSequence(1));
    acc.applyText(frame);
    QCOMPARE(acc.endedSeq(), 5);
}

QTEST_GUILESS_MAIN(SessionSnapshotTest)
#include "snapshot_test.moc"
