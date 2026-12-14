#include <QtTest>

#include "TestSupport.h"
#include "core/config/ConfigManager.h"
#include "core/config/Defaults.h"
#include "core/document/DocumentCache.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

#include <limits>

namespace {

QString writeFile(const QString& name, const QByteArray& content)
{
    QDir().mkpath(TestSupport::tempDir());
    const QString path = TestSupport::tempDir() + QLatin1Char('/') + name;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return QString();
    file.write(content);
    return path;
}

QString readFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return QString();
    return QString::fromUtf8(file.readAll());
}

QJsonObject readObject(const QString& path)
{
    const QJsonDocument document = QJsonDocument::fromJson(readFile(path).toUtf8());
    return document.isObject() ? document.object() : QJsonObject();
}

QString sampleOf(const QByteArray& request)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(request, QCryptographicHash::Sha256).toHex());
}

QString failureDir(const QString& root)
{
    return QDir(root).filePath(QStringLiteral("failure"));
}

QStringList jsonFiles(const QString& path)
{
    return QDir(path).entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
}

QJsonArray entriesOf(const QString& path)
{
    return readObject(path).value(QStringLiteral("entries")).toArray();
}

} // namespace

class TestDocumentCache : public QObject
{
    Q_OBJECT

private slots:
    void usesTheStandardCacheLocation();
    void roundTripsAnswersByName();
    void appendsRecordsInOrder();
    void answersTheNewestMatchingRecord();
    void fallsBackOnlyInLooseMode();
    void keepsAndClearsFailures();
    void removesOnlyTheNamedFailure();
    void storesNothingWithoutSamples();
    void keepsAnswersFlatInTheDocumentCache();
    void clearsEveryDocumentCache();
    void replacesAnUnreadableCacheFile();
    void refusesToAppendPastTheSequenceLimit();
    void cachesWithStrictModeOffByDefault();
};

// Without a root of its own the cache lives in the document directory of the
// standard cache location, and a given root is used as it stands.
void TestDocumentCache::usesTheStandardCacheLocation()
{
    const QString standard = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    QVERIFY(!standard.isEmpty());
    QCOMPARE(DocumentCache().rootPath(), QDir(standard).filePath(QStringLiteral("document")));
    QCOMPARE(DocumentCache(TestSupport::tempDir()).rootPath(), TestSupport::tempDir());
}

// An answer is stored under its loose sample with its strict sample and sequence.
void TestDocumentCache::roundTripsAnswersByName()
{
    const QDir root(TestSupport::tempDir());
    const DocumentCache cache(root.path());
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    const QString strict = sampleOf(QByteArrayLiteral("request one"));
    QCOMPARE(loose.size(), 64);
    QVERIFY(!cache.cachedAnswer(loose, strict));

    const QString answer = QStringLiteral("{\n    \"1\": \"译文\"\n}");
    QVERIFY(cache.storeAnswer(loose, strict, answer));
    QVERIFY(cache.cachedAnswer(loose, strict) == answer);
    QVERIFY(cache.cachedAnswer(loose, strict, DocumentCache::Mode::Strict) == answer);
    QCOMPARE(root.entryList(QDir::Files, QDir::Name),
             QStringList{loose + QStringLiteral(".json")});

    const QString path = root.filePath(loose + QStringLiteral(".json"));
    QCOMPARE(readObject(path).value(QStringLiteral("version")).toInt(), 1);
    const QJsonArray entries = entriesOf(path);
    QCOMPARE(entries.size(), 1);
    const QJsonObject entry = entries.first().toObject();
    QCOMPARE(entry.value(QStringLiteral("sequence")).toInt(), 1);
    QCOMPARE(entry.value(QStringLiteral("sample")).toString(), strict);
    QCOMPARE(entry.value(QStringLiteral("answer")).toString(), answer);
}

// Every stored answer appends a record with the next sequence.
void TestDocumentCache::appendsRecordsInOrder()
{
    const QString path = QDir(TestSupport::tempDir())
                             .filePath(sampleOf(QByteArrayLiteral("window one"))
                                       + QStringLiteral(".json"));
    const DocumentCache cache(TestSupport::tempDir());
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    QVERIFY(cache.storeAnswer(loose, sampleOf(QByteArrayLiteral("request one")),
                              QStringLiteral("{}")));
    QVERIFY(cache.storeAnswer(loose, sampleOf(QByteArrayLiteral("request two")),
                              QStringLiteral("{}")));
    QVERIFY(cache.storeAnswer(loose, sampleOf(QByteArrayLiteral("request one")),
                              QStringLiteral("{}")));

    const QJsonArray entries = entriesOf(path);
    QCOMPARE(entries.size(), 3);
    for (int index = 0; index < entries.size(); ++index)
        QCOMPARE(entries.at(index).toObject().value(QStringLiteral("sequence")).toInt(),
                 index + 1);
}

// Both modes choose the newest matching record, even if another record is newer.
void TestDocumentCache::answersTheNewestMatchingRecord()
{
    const DocumentCache cache(TestSupport::tempDir());
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    const QString first = sampleOf(QByteArrayLiteral("request one"));
    const QString second = sampleOf(QByteArrayLiteral("request two"));
    QVERIFY(cache.storeAnswer(loose, first, QStringLiteral("first")));
    QVERIFY(cache.storeAnswer(loose, second, QStringLiteral("second")));
    QVERIFY(cache.cachedAnswer(loose, first) == QStringLiteral("first"));
    QVERIFY(cache.storeAnswer(loose, first, QStringLiteral("newest first")));

    QVERIFY(cache.cachedAnswer(loose, first) == QStringLiteral("newest first"));
    QVERIFY(cache.cachedAnswer(loose, first, DocumentCache::Mode::Strict)
            == QStringLiteral("newest first"));
    QVERIFY(cache.cachedAnswer(loose, second) == QStringLiteral("second"));
    QVERIFY(cache.cachedAnswer(loose, second, DocumentCache::Mode::Strict)
            == QStringLiteral("second"));
}

// Loose mode falls back to the newest record; strict mode does not.
void TestDocumentCache::fallsBackOnlyInLooseMode()
{
    const DocumentCache cache(TestSupport::tempDir());
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    const QString stored = sampleOf(QByteArrayLiteral("request one"));
    const QString other = sampleOf(QByteArrayLiteral("request two"));
    const QString unknown = sampleOf(QByteArrayLiteral("request three"));
    QVERIFY(cache.storeAnswer(loose, stored, QStringLiteral("answer")));
    QVERIFY(cache.storeAnswer(loose, other, QStringLiteral("newer")));

    QVERIFY(cache.cachedAnswer(loose, unknown) == QStringLiteral("newer"));
    QVERIFY(!cache.cachedAnswer(loose, unknown, DocumentCache::Mode::Strict));
    QVERIFY(!cache.cachedAnswer(sampleOf(QByteArrayLiteral("window two")), unknown));
}

// A failure is the raw reply under its strict sample; removing it drops the file.
void TestDocumentCache::keepsAndClearsFailures()
{
    const QDir root(TestSupport::tempDir());
    const DocumentCache cache(root.path());
    const QString strict = sampleOf(QByteArrayLiteral("request one"));
    const QString broken = QStringLiteral("{\"1\": \"译文\", \"2\":");
    const QString path = QDir(failureDir(root.path())).filePath(strict + QStringLiteral(".json"));

    QVERIFY(cache.storeFailure(strict, broken));
    QCOMPARE(readFile(path), broken);

    cache.removeFailure(strict);
    QVERIFY(!QFile::exists(path));
}

// Removing one failure leaves another request's failure.
void TestDocumentCache::removesOnlyTheNamedFailure()
{
    const DocumentCache cache(TestSupport::tempDir());
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    const QString first = sampleOf(QByteArrayLiteral("request one"));
    const QString second = sampleOf(QByteArrayLiteral("request two"));
    QVERIFY(cache.storeAnswer(loose, first, QStringLiteral("{}")));
    QVERIFY(cache.storeFailure(first, QStringLiteral("{")));
    QVERIFY(cache.storeFailure(second, QStringLiteral("{")));

    cache.removeFailure(first);

    QCOMPARE(jsonFiles(failureDir(TestSupport::tempDir())),
             QStringList{second + QStringLiteral(".json")});
    QVERIFY(cache.cachedAnswer(loose, first) == QStringLiteral("{}"));

    cache.removeFailure(second);
    QVERIFY(jsonFiles(failureDir(TestSupport::tempDir())).isEmpty());
}

// An answer needs both samples, and a failure needs its strict sample.
void TestDocumentCache::storesNothingWithoutSamples()
{
    const DocumentCache cache(TestSupport::tempDir());
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    const QString strict = sampleOf(QByteArrayLiteral("request one"));
    QVERIFY(!cache.storeAnswer(QString(), strict, QStringLiteral("{}")));
    QVERIFY(!cache.storeAnswer(loose, QString(), QStringLiteral("{}")));
    QVERIFY(!cache.storeFailure(QString(), QStringLiteral("{")));
    QVERIFY(!cache.cachedAnswer(QString(), strict));
    QVERIFY(!cache.cachedAnswer(loose, QString()));
    cache.removeFailure(QString());
    QVERIFY(QDir(TestSupport::tempDir()).entryList(QDir::Files).isEmpty());
    QVERIFY(!QDir(failureDir(TestSupport::tempDir())).exists());
}

// Every answer sits in the document cache itself: a window is found by name, and
// any cache reads what another wrote.
void TestDocumentCache::keepsAnswersFlatInTheDocumentCache()
{
    const QDir root(TestSupport::tempDir());
    const DocumentCache first(root.path());
    const DocumentCache second(root.path());
    const QString one = sampleOf(QByteArrayLiteral("window one"));
    const QString two = sampleOf(QByteArrayLiteral("window two"));
    const QString strict = sampleOf(QByteArrayLiteral("request one"));
    QVERIFY(first.storeAnswer(one, strict, QStringLiteral("{}")));
    QVERIFY(second.storeAnswer(two, strict, QStringLiteral("{}")));

    QCOMPARE(root.entryList(QDir::Files, QDir::Name),
             QStringList({one + QStringLiteral(".json"), two + QStringLiteral(".json")}));
    QVERIFY(root.entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    QVERIFY(second.cachedAnswer(one, strict) == QStringLiteral("{}"));
}

// Clearing takes the whole document cache and leaves the rest of the cache
// location alone.
void TestDocumentCache::clearsEveryDocumentCache()
{
    const QString documentRoot = QDir(TestSupport::tempDir()).filePath(QStringLiteral("document"));
    const DocumentCache cache(documentRoot);
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    const QString other = sampleOf(QByteArrayLiteral("window two"));
    const QString strict = sampleOf(QByteArrayLiteral("request one"));
    QVERIFY(cache.storeAnswer(loose, strict, QStringLiteral("{}")));
    QVERIFY(cache.storeFailure(strict, QStringLiteral("{")));
    QVERIFY(cache.storeFailure(other, QStringLiteral("{")));
    const QString unrelated =
        writeFile(QStringLiteral("unrelated.txt"), QByteArrayLiteral("keep me"));

    DocumentCache::clearAll(documentRoot);

    QVERIFY(!QDir(documentRoot).exists());
    QVERIFY(QFile::exists(unrelated));
}

// An unreadable cache file is a miss and is replaced by the next write.
void TestDocumentCache::replacesAnUnreadableCacheFile()
{
    const QDir root(TestSupport::tempDir());
    const DocumentCache cache(root.path());
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    const QString strict = sampleOf(QByteArrayLiteral("request one"));
    const QString path = writeFile(loose + QStringLiteral(".json"), QByteArrayLiteral("{\"1\":"));
    QVERIFY(!path.isEmpty());

    QVERIFY(!cache.cachedAnswer(loose, strict));
    QVERIFY(!cache.cachedAnswer(loose, strict, DocumentCache::Mode::Strict));
    QVERIFY(cache.storeAnswer(loose, strict, QStringLiteral("{}")));
    QVERIFY(cache.cachedAnswer(loose, strict) == QStringLiteral("{}"));
    QCOMPARE(entriesOf(path).size(), 1);
}

// A sequence at the limit keeps its record and refuses further appends.
void TestDocumentCache::refusesToAppendPastTheSequenceLimit()
{
    const DocumentCache cache(TestSupport::tempDir());
    const QString loose = sampleOf(QByteArrayLiteral("window one"));
    const QString strict = sampleOf(QByteArrayLiteral("request one"));
    const QJsonObject document{
        {QStringLiteral("version"), 1},
        {QStringLiteral("entries"),
         QJsonArray{QJsonObject{
             {QStringLiteral("sequence"), (std::numeric_limits<int>::max)()},
             {QStringLiteral("sample"), strict},
             {QStringLiteral("answer"), QStringLiteral("{}")}
         }}}
    };
    const QString path =
        writeFile(loose + QStringLiteral(".json"),
                  QJsonDocument(document).toJson(QJsonDocument::Compact));
    QVERIFY(!path.isEmpty());

    QVERIFY(cache.cachedAnswer(loose, strict) == QStringLiteral("{}"));
    QVERIFY(!cache.storeAnswer(loose, strict, QStringLiteral("{}")));
    QCOMPARE(entriesOf(path).size(), 1);
}

void TestDocumentCache::cachesWithStrictModeOffByDefault()
{
    ConfigManager::createInstance(TestSupport::tempDir());
    QCOMPARE(Defaults::documentCacheEnabled, true);
    QCOMPARE(Defaults::documentStrictCache, false);
    QVERIFY(ConfigManager::instance()->boolValue(Keys::documentCacheEnabled));
    QVERIFY(!ConfigManager::instance()->boolValue(Keys::documentStrictCache));
}

QTEST_MAIN(TestDocumentCache)
#include "tst_documentcache.moc"
