#include "DocumentCache.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QVector>

#include <algorithm>
#include <limits>

namespace {

const QString kDocumentDir = QStringLiteral("document");
const QString kFailureDir = QStringLiteral("failure");
const QString kFileSuffix = QStringLiteral(".json");
const QString kVersionKey = QStringLiteral("version");
const QString kEntriesKey = QStringLiteral("entries");
const QString kSequenceKey = QStringLiteral("sequence");
const QString kSampleKey = QStringLiteral("sample");
const QString kAnswerKey = QStringLiteral("answer");
constexpr int kFormatVersion = 1;

struct Record
{
    int sequence = 0;
    QString sample;
    QString payload;
};

enum class RecordMatch {
    Matching,
    Any,
};

QVector<Record> readRecords(const QString& path)
{
    QVector<Record> records;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return records;

    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    if (!document.isObject())
        return records;
    const QJsonObject root = document.object();
    if (root.value(kVersionKey).toInt() != kFormatVersion)
        return records;
    const QJsonValue entries = root.value(kEntriesKey);
    if (!entries.isArray())
        return records;

    for (const QJsonValue& value : entries.toArray()) {
        if (!value.isObject())
            continue;
        const QJsonObject entry = value.toObject();
        const int sequence = entry.value(kSequenceKey).toInt(-1);
        const QJsonValue sample = entry.value(kSampleKey);
        const QJsonValue payload = entry.value(kAnswerKey);
        if (sequence < 0 || !sample.isString() || !payload.isString())
            continue;
        records.append({sequence, sample.toString(), payload.toString()});
    }
    return records;
}

QString serializeRecords(const QVector<Record>& records)
{
    QJsonArray entries;
    for (const Record& record : records) {
        entries.append(QJsonObject{
            {kSequenceKey, record.sequence},
            {kSampleKey, record.sample},
            {kAnswerKey, record.payload}
        });
    }
    return QString::fromUtf8(
        QJsonDocument(QJsonObject{{kVersionKey, kFormatVersion}, {kEntriesKey, entries}})
            .toJson(QJsonDocument::Compact));
}

std::optional<int> nextSequence(const QVector<Record>& records)
{
    qint64 sequence = 0;
    for (const Record& record : records)
        sequence = (std::max)(sequence, static_cast<qint64>(record.sequence));
    if (sequence >= (std::numeric_limits<int>::max)())
        return std::nullopt;
    return static_cast<int>(sequence + 1);
}

const Record* newestRecord(const QVector<Record>& records, const QString& sample,
                           RecordMatch match)
{
    const Record* chosen = nullptr;
    for (const Record& record : records) {
        if (match == RecordMatch::Matching && record.sample != sample)
            continue;
        if (!chosen || record.sequence >= chosen->sequence)
            chosen = &record;
    }
    return chosen;
}

std::optional<QString> selectPayload(const QVector<Record>& records,
                                     const QString& strictSample, DocumentCache::Mode mode)
{
    if (const Record* record = newestRecord(records, strictSample, RecordMatch::Matching))
        return record->payload;
    if (mode == DocumentCache::Mode::Strict)
        return std::nullopt;
    if (const Record* record = newestRecord(records, strictSample, RecordMatch::Any))
        return record->payload;
    return std::nullopt;
}

}

DocumentCache::DocumentCache(const QString& rootPath)
    : m_rootPath(rootPath.isEmpty() ? standardRootPath() : rootPath)
{
}

QString DocumentCache::standardRootPath()
{
    const QString cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (cache.isEmpty())
        return QString();
    return QDir(cache).filePath(kDocumentDir);
}

QString DocumentCache::answerPath(const QString& looseSample) const
{
    if (looseSample.isEmpty() || m_rootPath.isEmpty())
        return QString();
    return QDir(m_rootPath).filePath(looseSample + kFileSuffix);
}

QString DocumentCache::failurePath(const QString& strictSample) const
{
    if (strictSample.isEmpty() || m_rootPath.isEmpty())
        return QString();
    return QDir(QDir(m_rootPath).filePath(kFailureDir)).filePath(strictSample + kFileSuffix);
}

// QSaveFile leaves the previous file rather than half a JSON file on a short write.
bool DocumentCache::write(const QString& path, const QString& text) const
{
    if (path.isEmpty())
        return false;
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const QByteArray data = text.toUtf8();
    if (file.write(data) != data.size())
        return false;
    return file.commit();
}

std::optional<QString> DocumentCache::cachedAnswer(const QString& looseSample,
                                                   const QString& strictSample, Mode mode) const
{
    if (looseSample.isEmpty() || strictSample.isEmpty())
        return std::nullopt;
    return selectPayload(readRecords(answerPath(looseSample)), strictSample, mode);
}

bool DocumentCache::storeAnswer(const QString& looseSample, const QString& strictSample,
                                const QString& answer) const
{
    if (looseSample.isEmpty() || strictSample.isEmpty())
        return false;
    const QString path = answerPath(looseSample);
    if (path.isEmpty())
        return false;
    QVector<Record> records = readRecords(path);
    const std::optional<int> sequence = nextSequence(records);
    if (!sequence)
        return false;
    records.append({*sequence, strictSample, answer});
    return write(path, serializeRecords(records));
}

bool DocumentCache::storeFailure(const QString& strictSample, const QString& reply) const
{
    if (strictSample.isEmpty())
        return false;
    return write(failurePath(strictSample), reply);
}

void DocumentCache::removeFailure(const QString& strictSample) const
{
    const QString path = failurePath(strictSample);
    if (!path.isEmpty())
        QFile::remove(path);
}

void DocumentCache::clearAll(const QString& rootPath)
{
    const QString root = rootPath.isEmpty() ? standardRootPath() : rootPath;
    if (!root.isEmpty())
        QDir(root).removeRecursively();
}
