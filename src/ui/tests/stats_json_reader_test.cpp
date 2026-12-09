#include "stats_json_reader.h"

#include <QJsonObject>
#include <QtTest>

namespace {

struct FakeStats {
    QByteArray json;
    int calls = 0;
    size_t firstNeed = 0;
    size_t secondCap = 0;
    bool writePastCap = false;

    int probe(char *buf, size_t *len)
    {
        ++calls;
        const size_t need = static_cast<size_t>(json.size()) + 1;
        if (buf == nullptr) {
            firstNeed = need;
            *len = need;
            return 0;
        }
        secondCap = *len;
        if (*len < need) {
            *len = need;
            return 0;
        }
        if (writePastCap) {
            std::memcpy(buf, json.constData(), need + 8);
        } else {
            std::memcpy(buf, json.constData(), static_cast<size_t>(json.size()));
            buf[json.size()] = '\0';
        }
        *len = need;
        return 0;
    }
};

} // namespace

class StatsJsonReaderTest : public QObject {
    Q_OBJECT

private slots:
    void exactNeedIsAllocatedAndParsed()
    {
        FakeStats fake;
        fake.json = R"({"lag_ms":12,"vad":{"state":2}})";
        const QJsonObject obj = voice::ui::detail::readStatsJson(
            [&fake](char *buf, size_t *len) { return fake.probe(buf, len); });

        QCOMPARE(fake.calls, 2);
        QVERIFY(fake.secondCap >= fake.firstNeed);
        QCOMPARE(static_cast<size_t>(fake.firstNeed), static_cast<size_t>(fake.json.size() + 1));
        QCOMPARE(obj.value(QStringLiteral("lag_ms")).toInt(), 12);
        QCOMPARE(obj.value(QStringLiteral("vad")).toObject()
                     .value(QStringLiteral("state")).toInt(), 2);
    }

    void probeFailureReturnsEmpty()
    {
        const QJsonObject obj = voice::ui::detail::readStatsJson(
            [](char *, size_t *) { return 1010; });
        QVERIFY(obj.isEmpty());
    }

    void overlongReportedLengthIsRejected()
    {
        FakeStats fake;
        fake.json = R"({"ok":true})";
        const QJsonObject obj = voice::ui::detail::readStatsJson(
            [&fake](char *buf, size_t *len) {
                const int rc = fake.probe(buf, len);
                if (buf != nullptr) {
                    *len += 16;
                }
                return rc;
            });
        QVERIFY(obj.isEmpty());
    }

    void invalidJsonReturnsEmpty()
    {
        FakeStats fake;
        fake.json = QByteArrayLiteral("not-json");
        const QJsonObject obj = voice::ui::detail::readStatsJson(
            [&fake](char *buf, size_t *len) { return fake.probe(buf, len); });
        QVERIFY(obj.isEmpty());
    }
};

QTEST_MAIN(StatsJsonReaderTest)
#include "stats_json_reader_test.moc"
