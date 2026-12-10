#ifndef VOICE_UI_SESSION_SNAPSHOT_H
#define VOICE_UI_SESSION_SNAPSHOT_H

#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QVector>
#include <QtGlobal>

namespace voice::ui {

/**
 * 一帧 ASR 快照的只读视图。
 *
 * 解析从 VoiceSessionController 拆出：Controller 不再直接读 JSON 字段，
 * 只消费这个结构并驱动状态机。这样快照格式变化只影响解码器。
 */
struct CommittedSentence {
    int sid = 0;
    QString text;
};

struct SnapshotFrame {
    bool valid = false;
    int seq = -1;
    // 宿主 start 命令分配的会话号；ASR 原样回传，用于丢弃迟到旧帧。
    quint64 sessionId = 0;
    QString state;
    // ASR 只在状态变化帧和心跳帧里带 level；纯文本帧没有这个字段。
    // 解析时必须区分“没有 level”和“level=0”，否则文本帧会把电平清零。
    bool hasLevel = false;
    int level = 0;
    // 区分“心跳帧没带 composing 字段”与“显式 composing:null”。
    // 只有后者表示当前 partial 已经结束，应清空；前者必须保留旧 partial。
    bool hasComposing = false;
    QString composingText;
    int endedSeq = 0;
    int errorCode = 0;
    QString errorMessage;
    QVector<CommittedSentence> committedTail;
};

SnapshotFrame decodeSnapshot(const QJsonObject &root);
// 把已用换行拼接的句子文本转换成设置项对应的分隔方式。
QString applySentenceSeparator(const QString &text, const QString &separator);
SnapshotFrame decodeSnapshotJson(const QString &json, QString *error = nullptr);

/**
 * 快照文本累积器：seq 去重、composing 更新、committed_tail 按 sid 去重追加。
 *
 * 它只维护文本和 endedSeq，不碰会话状态、定时器或交付。
 */
class SnapshotTextAccumulator {
public:
    struct TextChange {
        bool partialChanged = false;
        bool finalChanged = false;
        QString partialText;
        QString finalText;
    };

    // 返回 false 表示 seq 比已应用的旧，整帧应丢弃。
    bool acceptSequence(int seq);
    // 调用前必须先 acceptSequence；这里只更新 composing/committed/endedSeq。
    TextChange applyText(const SnapshotFrame &frame);
    void reset();

    QString partialText() const { return m_partialText; }
    QString finalText() const { return m_finalText; }
    int endedSeq() const { return m_endedSeq; }
    int lastSeq() const { return m_lastSeq; }

    // 句间拼接：newline / space / period，默认 newline。
    void setSentenceSeparator(const QString &separator) { m_sentenceSeparator = separator; }

private:
    int m_lastSeq = -1;
    int m_endedSeq = 0;
    QString m_partialText;
    QString m_finalText;
    QString m_sentenceSeparator = QStringLiteral("newline");
    QHash<int, QString> m_committedById;
};

} // namespace voice::ui

#endif // VOICE_UI_SESSION_SNAPSHOT_H
