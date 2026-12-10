#include "session_snapshot.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QStringList>

namespace voice::ui {

SnapshotFrame decodeSnapshot(const QJsonObject &root)
{
    SnapshotFrame frame;
    frame.valid = true;
    frame.seq = root.value(QStringLiteral("seq")).toInt(-1);
    frame.sessionId = static_cast<quint64>(
        root.value(QStringLiteral("session_id")).toDouble(0));
    frame.state = root.value(QStringLiteral("state")).toString();
    if (root.contains(QStringLiteral("level"))) {
        frame.hasLevel = true;
        frame.level = root.value(QStringLiteral("level")).toInt(0);
    }
    frame.endedSeq = root.value(QStringLiteral("ended_seq")).toInt(0);

    if (root.contains(QStringLiteral("composing"))) {
        frame.hasComposing = true;
        const QJsonObject composing = root.value(QStringLiteral("composing")).toObject();
        frame.composingText = composing.value(QStringLiteral("text")).toString();
    }

    const QJsonArray tail = root.value(QStringLiteral("committed_tail")).toArray();
    frame.committedTail.reserve(tail.size());
    for (const QJsonValue &value : tail) {
        const QJsonObject sentence = value.toObject();
        CommittedSentence item;
        item.sid = sentence.value(QStringLiteral("sid")).toInt(0);
        item.text = sentence.value(QStringLiteral("text")).toString();
        frame.committedTail.append(item);
    }

    const QJsonObject lastError = root.value(QStringLiteral("last_error")).toObject();
    frame.errorCode = lastError.value(QStringLiteral("code")).toInt(0);
    frame.errorMessage = lastError.value(QStringLiteral("msg")).toString();
    return frame;
}

QString applySentenceSeparator(const QString &text, const QString &separator)
{
    if (separator == QLatin1String("newline") || separator.isEmpty()) {
        return text;
    }
    QStringList parts = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (parts.isEmpty()) {
        return text;
    }
    if (separator == QLatin1String("space")) {
        for (QString &part : parts) {
            part = part.trimmed();
        }
        return parts.join(QLatin1Char(' '));
    }
    if (separator == QLatin1String("period")) {
        QString out;
        for (QString part : parts) {
            part = part.trimmed();
            if (part.isEmpty()) {
                continue;
            }
            out += part;
            if (!part.endsWith(QChar(0x3002)) && !part.endsWith(QChar(0xFF01))
                && !part.endsWith(QChar(0xFF1F)) && !part.endsWith(QLatin1Char('.'))
                && !part.endsWith(QLatin1Char('!')) && !part.endsWith(QLatin1Char('?'))) {
                out += QChar(0x3002); // 。
            }
        }
        return out;
    }
    return text;
}

SnapshotFrame decodeSnapshotJson(const QString &json, QString *error)
{
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        if (error) {
            *error = parseError.errorString();
        }
        return {};
    }
    return decodeSnapshot(doc.object());
}

bool SnapshotTextAccumulator::acceptSequence(int seq)
{
    if (seq >= 0) {
        if (seq <= m_lastSeq) {
            return false;
        }
        m_lastSeq = seq;
    }
    return true;
}

SnapshotTextAccumulator::TextChange SnapshotTextAccumulator::applyText(const SnapshotFrame &frame)
{
    TextChange change;
    if (frame.hasComposing && frame.composingText.isEmpty()) {
        // final 后 ASR 会显式发 composing:null；清掉上一句的 partial，
        // 避免 Finalizing 阶段胶囊还显示已经结束的半句。
        if (!m_partialText.isEmpty()) {
            m_partialText.clear();
            change.partialChanged = true;
        }
    } else if (!frame.composingText.isEmpty() && frame.composingText != m_partialText) {
        m_partialText = frame.composingText;
        change.partialChanged = true;
    }

    for (const CommittedSentence &sentence : frame.committedTail) {
        if (sentence.sid <= 0 || sentence.text.isEmpty()
            || m_committedById.contains(sentence.sid)) {
            continue;
        }
        m_committedById.insert(sentence.sid, sentence.text);
        if (!m_finalText.isEmpty()) {
            if (m_sentenceSeparator == QLatin1String("period")) {
                if (!m_finalText.endsWith(QChar(0x3002)) && !m_finalText.endsWith(QChar(0xFF01))
                    && !m_finalText.endsWith(QChar(0xFF1F)) && !m_finalText.endsWith(QLatin1Char('.'))
                    && !m_finalText.endsWith(QLatin1Char('!')) && !m_finalText.endsWith(QLatin1Char('?'))) {
                    m_finalText += QChar(0x3002);
                }
            } else if (m_sentenceSeparator == QLatin1String("space")) {
                m_finalText += QLatin1Char(' ');
            } else {
                m_finalText += QLatin1Char('\n');
            }
        }
        m_finalText += sentence.text;
        change.finalChanged = true;
    }

    if (frame.endedSeq > 0) {
        m_endedSeq = frame.endedSeq;
    }

    change.partialText = m_partialText;
    change.finalText = m_finalText;
    return change;
}

void SnapshotTextAccumulator::reset()
{
    m_lastSeq = -1;
    m_endedSeq = 0;
    m_partialText.clear();
    m_finalText.clear();
    m_committedById.clear();
}

} // namespace voice::ui
