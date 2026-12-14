#include <QtTest>

#include "TestSupport.h"
#include "core/config/ConfigManager.h"
#include "core/config/Defaults.h"
#include "core/document/DocumentCache.h"
#include "core/document/DocumentSegmenter.h"
#include "core/translation/DocumentTranslator.h"
#include "utils/TextUtils.h"

#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <functional>
#include <memory>
#include <utility>

namespace {

// Answers chat-completions requests with one translated line per window line, so
// a run can be driven without a provider. A pending failure answers with the
// error the provider returns when it runs out of context. Answers can be held
// back, which lets a run's requests overlap and be counted while they wait.
class StubApi
{
public:
    StubApi()
    {
        m_server.listen(QHostAddress::LocalHost);
        QObject::connect(&m_server, &QTcpServer::newConnection, &m_server, [this]() {
            accept(m_server.nextPendingConnection());
        });
    }

    quint16 port() const { return m_server.serverPort(); }

    // Requests answered with a failure before one is answered normally.
    int failuresLeft = 0;
    // Requests whose user prompt holds this text are answered with a failure; a
    // specific window fails whatever order the requests arrive in. The window
    // fails once, so its retry is answered normally. The text must be the
    // window's own JSON key, since the neighbouring segments are plain text.
    QString failingPrompt;
    bool failingPromptSpent = false;
    // Delay before a request is answered: the delay of the first marker the prompt
    // holds wins, otherwise \p answerDelayMs. A marker is the window's own JSON
    // key, since the neighbouring segments are plain text.
    QVector<std::pair<QString, int>> answerDelays;
    // Requests answered with a window of the wrong shape before one is answered
    // normally.
    int malformedLeft = 0;
    // Requests answered with the failure of an endpoint out of context: every
    // request arriving while another is unanswered. \p refusals counts them, so a
    // run that keeps its requests apart is told from one that does not.
    bool refusesConcurrent = false;
    int refusals = 0;
    int requests = 0;
    // Pause between reading a request and answering it.
    int answerDelayMs = 0;
    // Requests read but not yet answered, and the most that were pending at once.
    int pending = 0;
    int peakPending = 0;
    QStringList prompts;
    QVector<QJsonObject> windows;
    // Runs while a request is read and before it is answered, so a case can look at
    // the cache as it stands when the request goes out.
    std::function<void()> onRequest;

private:
    void accept(QTcpSocket* socket)
    {
        auto buffer = std::make_shared<QByteArray>();
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket, buffer]() {
            buffer->append(socket->readAll());
            const QString request = QString::fromUtf8(*buffer);
            const int headerEnd = request.indexOf(QStringLiteral("\r\n\r\n"));
            if (headerEnd < 0)
                return;
            const int lengthAt = request.indexOf(QStringLiteral("Content-Length:"), 0,
                                                 Qt::CaseInsensitive);
            const int length = request.mid(lengthAt).section(QLatin1Char(':'), 1, 1)
                                   .section(QStringLiteral("\r\n"), 0, 0).trimmed().toInt();
            if (buffer->size() < headerEnd + 4 + length)
                return;

            const QByteArray body = buffer->mid(headerEnd + 4, length);
            const QString prompt = TestSupport::requestUserPrompt(body);
            ++requests;
            prompts.append(prompt);
            windows.append(TestSupport::documentWindowIn(prompt));
            if (onRequest)
                onRequest();
            ++pending;
            peakPending = (std::max)(peakPending, pending);
            // An endpoint out of context refuses a request that arrives while
            // another is unanswered.
            const bool crowded = refusesConcurrent && pending > 1;
            if (crowded)
                ++refusals;
            // The delayed failure targets one window; a failure counter is spent
            // by whichever request arrives first.
            const bool named = !failingPrompt.isEmpty() && prompt.contains(failingPrompt);
            const bool failing = !crowded
                && ((named && !failingPromptSpent)
                    || (failingPrompt.isEmpty() && failuresLeft > 0));
            if (named && !failingPromptSpent)
                failingPromptSpent = true;
            const QByteArray answer = (crowded || failing) ? failure() : translationOf(prompt);
            if (failing && !named && failuresLeft > 0)
                --failuresLeft;
            if (!crowded && !failing && malformedLeft > 0)
                --malformedLeft;
            // A named failure answers ahead of the requests beside it, which
            // keeps them on the wire when the run gives up. A marker delay lets a
            // test place one window's answer before or after the others.
            int delay = answerDelayMs;
            for (const std::pair<QString, int>& marker : answerDelays) {
                if (prompt.contains(marker.first)) {
                    delay = marker.second;
                    break;
                }
            }
            QTimer::singleShot(delay, socket, [this, socket, answer]() {
                --pending;
                socket->write(answer);
                socket->flush();
                socket->disconnectFromHost();
            });
        });
    }

    QByteArray failure() const
    {
        const QByteArray body =
            R"({"error":{"code":500,"message":"Context size has been exceeded."}})";
        return "HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\n"
               "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
    }

    // One JSON entry per window line, keyed from 1 on. A pending malformed answer
    // loses an entry, which breaks the mapping without failing the request.
    QByteArray translationOf(const QString& prompt) const
    {
        const QJsonObject window = TestSupport::documentWindowIn(prompt);
        QJsonObject answer;
        for (auto it = window.constBegin(); it != window.constEnd(); ++it)
            answer.insert(it.key(), QStringLiteral("译文 %1").arg(it.value().toString()));
        if (malformedLeft > 0 && !answer.isEmpty())
            answer.remove(answer.keys().constLast());

        const QJsonObject choice{
            {QStringLiteral("message"),
             QJsonObject{{QStringLiteral("content"),
                          QString::fromUtf8(QJsonDocument(answer).toJson(QJsonDocument::Compact))}}},
            {QStringLiteral("finish_reason"), QStringLiteral("stop")}
        };
        const QByteArray payload = QJsonDocument(
            QJsonObject{{QStringLiteral("choices"), QJsonArray{choice}}}).toJson(QJsonDocument::Compact);
        return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
            + QByteArray::number(payload.size()) + "\r\n\r\n" + payload;
    }

    QTcpServer m_server;
};

// Document of \p windows windows holding \p linesPerWindow distinct lines each,
// sized so a window holds exactly the lines it is asked to.
QVector<DocumentWindow> document(int windows, int linesPerWindow)
{
    QStringList lines;
    for (int window = 0; window < windows; ++window) {
        for (int line = 0; line < linesPerWindow; ++line)
            lines << QStringLiteral("window %1 line %2").arg(window).arg(line);
        lines << QString();
    }
    // Every line of a window holds four words, so a window holds \p
    // linesPerWindow of them.
    const int words = TextUtils::wordCount(QStringLiteral("window 0 line 0"));
    return DocumentSegmenter::partition(lines.join(QLatin1Char('\n')),
                                        words * linesPerWindow, linesPerWindow);
}

// Request body carrying \p prompt as the user message, for a request the pool
// takes without a document run.
QJsonObject chatBody(const QString& prompt)
{
    return QJsonObject{
        {QStringLiteral("model"), QStringLiteral("test-model")},
        {QStringLiteral("messages"),
         QJsonArray{QJsonObject{{QStringLiteral("role"), QStringLiteral("user")},
                                {QStringLiteral("content"), prompt}}}}
    };
}

// Cache files are named by their loose sample; failures sit in their own directory.
const QString kCacheSuffix = QStringLiteral(".json");
const QString kFailureDir = QStringLiteral("failure");

// Cache files one cache holds, sorted so a case can rely on their order.
QStringList cacheFiles(const DocumentCache& cache)
{
    return QDir(cache.rootPath()).entryList({QStringLiteral("*") + kCacheSuffix}, QDir::Files,
                                             QDir::Name);
}

QStringList failureFiles(const DocumentCache& cache)
{
    return QDir(QDir(cache.rootPath()).filePath(kFailureDir))
        .entryList({QStringLiteral("*") + kCacheSuffix}, QDir::Files, QDir::Name);
}

QString cachePath(const DocumentCache& cache, const QString& name)
{
    return QDir(cache.rootPath()).filePath(name);
}

QString failurePath(const DocumentCache& cache, const QString& name)
{
    return QDir(QDir(cache.rootPath()).filePath(kFailureDir)).filePath(name);
}

// Cache file holding \p marker, which tells one window's answer from another's.
QString cacheFileHolding(const DocumentCache& cache, const QString& marker)
{
    for (const QString& name : cacheFiles(cache)) {
        QFile cached(cachePath(cache, name));
        if (cached.open(QIODevice::ReadOnly) && QString::fromUtf8(cached.readAll()).contains(marker))
            return name;
    }
    return QString();
}

QJsonArray cacheRecordsIn(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    if (!document.isObject())
        return {};
    return document.object().value(QStringLiteral("entries")).toArray();
}

QJsonObject cacheAnswerIn(const QJsonObject& record)
{
    const QJsonDocument document = QJsonDocument::fromJson(
        record.value(QStringLiteral("answer")).toString().toUtf8());
    return document.isObject() ? document.object() : QJsonObject();
}

// The point past which a stopped run can no longer report anything.
bool poolIdle()
{
    return TestSupport::waitFor([] { return !TranslationPool::instance()->isBusy(); });
}

// Run options that pace a retry at \p delayMs instead of the production pause.
DocumentRunOptions retryPause(int delayMs = 0)
{
    DocumentRunOptions options;
    options.retryDelayMs = delayMs;
    return options;
}

} // namespace

class TestDocumentTranslator : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void translatesEveryWindowInOrder();
    void foldsRepeatsAcrossBlankLines();
    void restoresWhitespaceAroundEveryLine();
    void sendsNeighboursWithoutTheirWhitespace();
    void sendsQuotedLinesAsEscapedValues();
    void sendsWindowsUpToTheConfiguredConcurrency();
    void interactiveRequestTakesTheNextSlot();
    void retryOutranksAQueuedWindow();
    void lowersConcurrencyWhenTheEndpointRunsOutOfContext();
    void capsConcurrencyAfterTheLastWindow();
    void runsSerialWhenConcurrencyIsOff();
    void runsSerialAtOneRequest();
    void runsSerialOverCachedWindows();
    void retriesInSerialMode();
    void reassemblesDocumentsFromOverlappingAnswers();
    void reportsEveryWindowOnceInDocumentOrder();
    void showsAnswersWhereTheyBelongWhateverTheirOrder();
    void retriesOneWindowWhileOthersAreInFlight();
    void stopsEveryRequestInFlight();
    void stopsOnTheLastWindow();
    void leavesOutAWindowThatCannotBeTranslated();
    void reusesTheSamePoolForASecondRun();
    void cachesAcceptedAnswers();
    void cachesAnswersInLineOrder();
    void reusesCachedAnswersOnTheNextRun();
    void sharesTheCacheWithAnotherDocument();
    void requestsOnlyTheWindowsTheCacheMisses();
    void handsTheFirstWindowOverBeforeTheRest();
    void reportsTheCachedWindowsBeforeTheModel();
    void reportsTheCachedWindowsWhileTheModelAnswers();
    void documentsARunThatEndsEarly();
    void documentsTheWindowsARunLeftOut();
    void restartsFromTheReportOfACachedWindow();
    void restartsFromTheReportOfAWindow();
    void separatesTheCacheByRequest();
    void separatesTheCacheByRequestBody();
    void separatesTheCacheByConnection();
    void ignoresTheOrderHeadersAreTypedIn();
    void ignoresSettingsThatDoNotShapeTheAnswer();
    void ignoresCachedAnswersOfTheWrongShape();
    void retiresTheFailureOfAnAnsweredRequest();
    void stopsOnTheReportOfACachedWindow();
    void keepsUnusableAnswersAsFailures();
    void namesEveryFailedSample();
    void dropsTheFailureBeforeSending();
    void resendsTheSamePromptOnRetry();
    void retriesAnswerOfTheWrongShape();
    void failsOnceMalformedAnswersAreExhausted();
    void failsOnceAttemptsAreExhausted();
    void retriesAgainOnTheNextRun();
    void retriesAsOftenAsConfigured();
    void usesTheDefaultRetryCount();
    void honorsTheRunRetryCount();
    void honorsTheRunPriority();
    void stopsDuringResultDelivery();
    void stopsWhileARetryIsPending();
    void finishesEmptyInputWithoutRequest();
    void failsEveryWindowOnceWithoutAnEndpoint();

private:
    StubApi m_api;
};

void TestDocumentTranslator::init()
{
    TranslationPool::instance()->reset();
    m_api.failuresLeft = 0;
    m_api.malformedLeft = 0;
    m_api.refusesConcurrent = false;
    m_api.refusals = 0;
    m_api.requests = 0;
    m_api.answerDelayMs = 0;
    m_api.pending = 0;
    m_api.peakPending = 0;
    m_api.failingPrompt.clear();
    m_api.failingPromptSpent = false;
    m_api.answerDelays.clear();
    m_api.prompts.clear();
    m_api.windows.clear();
    m_api.onRequest = {};

    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());
    ConfigManager* config = ConfigManager::instance();
    config->setValue(Keys::apiBaseUrl, QStringLiteral("http://127.0.0.1:%1/v1").arg(m_api.port()));
    config->setValue(Keys::apiStream, false);
    // Two retries keep the counting of the cases below at three requests.
    config->setValue(Keys::documentRetryCount, 2);
}

void TestDocumentTranslator::translatesEveryWindowInOrder()
{
    const QVector<DocumentWindow> windows = document(3, 4);
    QCOMPARE(windows.size(), 3);

    TranslationContext context;
    context.sourceLang = QStringLiteral("en");
    context.targetLang = QStringLiteral("zh");

    DocumentTranslator translator;
    QString finished;
    QVector<std::pair<int, int>> progress;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&progress](int completed, int total) { progress.append({completed, total}); });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return progress.size() == 4; }, 5000));
    QCOMPARE(progress.size(), 4);
    QVERIFY(!finished.isEmpty());
    QCOMPARE(m_api.requests, 3);
    QCOMPARE(progress.first(), qMakePair(0, 3));
    QCOMPARE(progress.last(), qMakePair(3, 3));
    QCOMPARE(translator.document(), finished);

    // Every line of the document is answered on its own, blanks included.
    const QStringList source = DocumentSegmenter::assemble(windows, {}).split(QLatin1Char('\n'));
    const QStringList result = finished.split(QLatin1Char('\n'));
    QCOMPARE(result.size(), source.size());
    for (int line = 0; line < source.size(); ++line) {
        if (source.at(line).isEmpty())
            QVERIFY2(result.at(line).isEmpty(), qPrintable(result.at(line)));
        else
            QCOMPARE(result.at(line), QStringLiteral("译文 %1").arg(source.at(line)));
    }

    // Every request carries its window as numbered JSON, and only the first one
    // has no preceding segment.
    QCOMPARE(m_api.windows.size(), 3);
    const QJsonObject first = m_api.windows.first();
    QCOMPARE(first.keys(), QStringList({QStringLiteral("1"), QStringLiteral("2"),
                                        QStringLiteral("3"), QStringLiteral("4")}));
    QCOMPARE(first.value(QStringLiteral("1")).toString(), QStringLiteral("window 0 line 0"));
    QCOMPARE(first.value(QStringLiteral("4")).toString(), QStringLiteral("window 0 line 3"));
    QVERIFY(m_api.prompts.first().contains(QStringLiteral("None")));
    QVERIFY(m_api.prompts.first().contains(QStringLiteral("window 1 line 0")));
}

// A line repeated across blank lines reaches the model once, whatever blanks
// stand between its occurrences.
void TestDocumentTranslator::foldsRepeatsAcrossBlankLines()
{
    const QVector<DocumentWindow> windows = DocumentSegmenter::partition(
        QStringLiteral("aaa\nbbb\n\nbbb\n\n\nbbb\nccc\n"));
    QCOMPARE(windows.size(), 1);
    QCOMPARE(windows.first().lineCount(), 3);

    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 5000));
    QCOMPARE(m_api.requests, 1);
    QCOMPARE(m_api.windows.first().keys(),
             QStringList({QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3")}));
    QCOMPARE(m_api.windows.first().value(QStringLiteral("2")).toString(), QStringLiteral("bbb"));

    // The answer of the folded line is written back at every occurrence, and the
    // blank lines the document holds come back with it.
    QCOMPARE(finished, QStringLiteral("译文 aaa\n译文 bbb\n\n译文 bbb\n\n\n译文 bbb\n译文 ccc\n"));
}

// The whitespace around a line never reaches the model, and the answer is written
// back between exactly those runs.
void TestDocumentTranslator::restoresWhitespaceAroundEveryLine()
{
    const QString document = QStringLiteral("\tfirst line \t\n"
                                            "    \n"
                                            "  second line  \n"
                                            "\tsecond line\t\n");
    const QVector<DocumentWindow> windows = DocumentSegmenter::partition(document);
    QCOMPARE(windows.size(), 1);

    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 5000));
    QCOMPARE(m_api.requests, 1);

    // Both occurrences of the repeated line reach the model as one line.
    const QJsonObject window = m_api.windows.first();
    QCOMPARE(window.keys(), QStringList({QStringLiteral("1"), QStringLiteral("2")}));
    QCOMPARE(window.value(QStringLiteral("1")).toString(), QStringLiteral("first line"));
    QCOMPARE(window.value(QStringLiteral("2")).toString(), QStringLiteral("second line"));

    QCOMPARE(finished, QStringLiteral("\t译文 first line \t\n    \n  译文 second line  \n"
                                      "\t译文 second line\t\n"));
}

// A neighbour reaches a request as its text alone.
void TestDocumentTranslator::sendsNeighboursWithoutTheirWhitespace()
{
    // A tab cannot come from the template, which indents with spaces.
    const QVector<DocumentWindow> windows =
        DocumentSegmenter::partition(QStringLiteral("\tfirst line\n\tsecond line\n"), 10, 1);
    QCOMPARE(windows.size(), 2);

    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 5000));
    QCOMPARE(m_api.requests, 2);
    for (const QString& prompt : std::as_const(m_api.prompts))
        QVERIFY2(!prompt.contains(QLatin1Char('\t')), qPrintable(prompt));

    QCOMPARE(finished, QStringLiteral("\t译文 first line\n\t译文 second line\n"));
}

// Original text that would break the JSON of a request is escaped in the value it
// is sent as.
void TestDocumentTranslator::sendsQuotedLinesAsEscapedValues()
{
    const QStringList lines = {QStringLiteral("\"I'm glad you could come to the party,\" He said."),
                               QStringLiteral("Path: C:\\tmp\\a.txt")};
    const QVector<DocumentWindow> windows =
        DocumentSegmenter::partition(lines.join(QLatin1Char('\n')));
    QCOMPARE(windows.size(), 1);

    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 5000));
    QCOMPARE(m_api.requests, 1);

    const QString escapedQuote =
        QStringLiteral("\"1\":\"\\\"I'm glad you could come to the party,\\\" He said.\"");
    QVERIFY2(m_api.prompts.first().contains(escapedQuote), qPrintable(m_api.prompts.first()));
    QCOMPARE(m_api.windows.first().value(QStringLiteral("1")).toString(), lines.at(0));
    QCOMPARE(m_api.windows.first().value(QStringLiteral("2")).toString(), lines.at(1));

    // The answer reaches the document unescaped.
    QCOMPARE(finished, QStringLiteral("译文 %1\n译文 %2").arg(lines.at(0), lines.at(1)));
}

// The configured count is how many windows a run sends at once.
void TestDocumentTranslator::sendsWindowsUpToTheConfiguredConcurrency()
{
    m_api.answerDelayMs = 50;
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 3);

    const QVector<DocumentWindow> windows = document(6, 3);
    QCOMPARE(windows.size(), 6);

    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    QVector<int> completed;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&completed](int count, int) { completed.append(count); });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 20000));

    // Three requests overlap, and the run never exceeds the limit.
    QCOMPARE(m_api.peakPending, 3);
    QCOMPARE(m_api.requests, 6);
    QCOMPARE(completed.size(), 7);
    QCOMPARE(completed.first(), 0);
    QCOMPARE(completed.last(), 6);
    // Completion order follows the answers, so the document is rebuilt by window
    // number rather than by arrival.
    QCOMPARE(finished.split(QLatin1Char('\n')).size(),
             DocumentSegmenter::assemble(windows, {}).split(QLatin1Char('\n')).size());
    QVERIFY(finished.startsWith(QStringLiteral("译文 window 0 line 0")));
}

// A request the user is waiting for takes the connection ahead of the document
// windows queued behind it.
void TestDocumentTranslator::interactiveRequestTakesTheNextSlot()
{
    m_api.answerDelayMs = 100;
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 1);

    const QVector<DocumentWindow> windows = document(3, 3);
    DocumentTranslator translator;
    translator.start(windows, TranslationContext());
    QVERIFY(TestSupport::waitFor([&] { return m_api.requests == 1; }, 10000));
    QCOMPARE(m_api.requests, 1);

    TranslationEngine engine;
    QString translated;
    connect(&engine, &TranslationEngine::finished, this,
            [&translated](const QString& text) { translated = text; });
    TranslationContext context;
    context.sourceText = QStringLiteral("Hello");
    context.targetLang = QStringLiteral("zh");
    engine.translateText(context);

    QVERIFY(TestSupport::waitFor([&] { return !translated.isEmpty(); }, 10000));

    // The translation the user asked for went out before the document windows
    // that were already waiting for the one connection.
    QVERIFY(TestSupport::waitFor([&] { return m_api.prompts.size() >= 2; }, 10000));
    QVERIFY(m_api.prompts.at(1).contains(QStringLiteral("Hello")));
}

// A window's retry goes out before the windows still waiting for their first
// attempt.
void TestDocumentTranslator::retryOutranksAQueuedWindow()
{
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 1);
    // The window in flight answers long after the failed window's retry is
    // queued, so the retry waits while it is still on the wire.
    m_api.answerDelayMs = 120;
    m_api.failingPrompt = QStringLiteral("\"1\":\"window 0 line 0\"");
    m_api.answerDelays.append({m_api.failingPrompt, 10});
    m_api.answerDelays.append({QStringLiteral("\"1\":\"window 1 line 0\""), 250});

    const QVector<DocumentWindow> windows = document(3, 3);
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 20000));

    // The retry of the first window is the third request, ahead of the window
    // that was still queued when it went out.
    QCOMPARE(m_api.requests, 4);
    QCOMPARE(m_api.prompts.at(2), m_api.prompts.at(0));
}

// A run that meets an endpoint out of context finishes anyway: the pool halves the
// requests it keeps in flight on a failure and gives a halving back once the
// reduced width has been filled and answered twice, so the windows the endpoint
// refused are still translated.
void TestDocumentTranslator::lowersConcurrencyWhenTheEndpointRunsOutOfContext()
{
    m_api.answerDelayMs = 20;
    m_api.refusesConcurrent = true;
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 4);

    const QVector<DocumentWindow> windows = document(6, 3);
    DocumentTranslator translator;
    QString finished;
    QStringList failed;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });
    connect(&translator, &DocumentTranslator::failed, this,
            [&failed](const QStringList& samples) { failed = samples; });

    translator.start(windows, TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty() || !failed.isEmpty(); }, 20000));

    // The pool fills the width it was given, and the endpoint refuses every request
    // that arrives beside the one it is answering. How many of the refused windows
    // collide again before the back-off settles depends on the timing, so only the
    // collision of the first batch is fixed; every refusal costs one more request,
    // whichever order the retries go out in.
    QCOMPARE(m_api.peakPending, 4);
    QVERIFY2(m_api.refusals >= 3, qPrintable(QString::number(m_api.refusals)));
    QVERIFY2(m_api.refusals <= windows.size(), qPrintable(QString::number(m_api.refusals)));
    QCOMPARE(m_api.requests, windows.size() + m_api.refusals);
    QVERIFY(failed.isEmpty());
    QVERIFY(!finished.isEmpty());
    for (const DocumentWindow& window : windows) {
        for (const DocumentLine& line : window.lines)
            QVERIFY2(finished.contains(QStringLiteral("译文 %1").arg(line.text)),
                     qPrintable(line.text));
    }
}

// A run of fewer windows than the limit never leaves a request idle.
void TestDocumentTranslator::capsConcurrencyAfterTheLastWindow()
{
    m_api.answerDelayMs = 50;
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 16);

    const QVector<DocumentWindow> windows = document(3, 3);
    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // Only the three windows there are go out, however high the limit is.
    QCOMPARE(m_api.requests, 3);
    QCOMPARE(m_api.peakPending, 3);
}

// Turning the switch off keeps one request at a time.
void TestDocumentTranslator::runsSerialWhenConcurrencyIsOff()
{
    m_api.answerDelayMs = 20;
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 8);
    ConfigManager::instance()->setValue(Keys::documentConcurrent, false);

    const QVector<DocumentWindow> windows = document(4, 3);
    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    QCOMPARE(m_api.requests, 4);
    QCOMPARE(m_api.peakPending, 1);
}

// The default limit of one request is a run that never overlaps.
void TestDocumentTranslator::runsSerialAtOneRequest()
{
    m_api.answerDelayMs = 20;
    QCOMPARE(ConfigManager::instance()->intValue(Keys::apiMaxConcurrency), 1);
    QVERIFY(ConfigManager::instance()->boolValue(Keys::documentConcurrent));

    const QVector<DocumentWindow> windows = document(3, 3);
    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    QCOMPARE(m_api.requests, 3);
    QCOMPARE(m_api.peakPending, 1);
}

// A run translating one window at a time carries on over the windows the cache
// answers instead of stopping on them.
void TestDocumentTranslator::runsSerialOverCachedWindows()
{
    m_api.answerDelayMs = 20;
    ConfigManager::instance()->setValue(Keys::documentConcurrent, false);

    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));
    QCOMPARE(m_api.requests, 3);

    // One window stays cached, and it is not the one the run takes first.
    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 3);
    const QString kept = cacheFileHolding(cache, QStringLiteral("window 1 line 0"));
    QVERIFY(!kept.isEmpty());
    for (const QString& file : files) {
        if (file != kept)
            QVERIFY(QFile::remove(cachePath(cache, file)));
    }

    m_api.requests = 0;
    m_api.peakPending = 0;
    finished.clear();
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // The cached window is answered without a request, and the run stays serial.
    QCOMPARE(m_api.requests, 2);
    QCOMPARE(m_api.peakPending, 1);
    QVERIFY(finished.contains(QStringLiteral("译文 window 1 line 0")));
}

// A run translating one window at a time retries the window in hand before it
// starts the one behind it.
void TestDocumentTranslator::retriesInSerialMode()
{
    m_api.answerDelayMs = 20;
    m_api.failuresLeft = 1;
    ConfigManager::instance()->setValue(Keys::documentConcurrent, false);

    const QVector<DocumentWindow> windows = document(2, 3);
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 15000));

    // The retry repeats the first window's request, before the window behind it.
    QCOMPARE(m_api.requests, 3);
    QCOMPARE(m_api.peakPending, 1);
    QCOMPARE(m_api.prompts.at(1), m_api.prompts.at(0));
    QVERIFY(finished.contains(QStringLiteral("译文 window 1 line 0")));
}

// Answers that arrive out of order still rebuild the document in order.
void TestDocumentTranslator::reassemblesDocumentsFromOverlappingAnswers()
{
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 4);

    const QVector<DocumentWindow> windows = document(5, 2);
    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // Every line is translated once, in document order, whatever order the
    // answers came back in.
    const QStringList source = DocumentSegmenter::assemble(windows, {}).split(QLatin1Char('\n'));
    const QStringList result = finished.split(QLatin1Char('\n'));
    QCOMPARE(result.size(), source.size());
    for (int line = 0; line < source.size(); ++line) {
        if (source.at(line).isEmpty())
            QCOMPARE(result.at(line), QString());
        else
            QCOMPARE(result.at(line), QStringLiteral("译文 %1").arg(source.at(line)));
    }
}

// Every window is reported once, in document order, so a consumer appends the text
// it is handed instead of rebuilding the document per answer.
void TestDocumentTranslator::reportsEveryWindowOnceInDocumentOrder()
{
    const QVector<DocumentWindow> windows = document(3, 3);

    DocumentTranslator translator;
    QVector<int> indices;
    QString document;
    QString finished;
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [&indices, &document](int index, const QString& text) {
                indices.append(index);
                document += text;
            });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext());

    // A window goes out once it is answered or left out; nothing is reported ahead
    // of that.
    QCOMPARE(indices.size(), 0);

    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    QCOMPARE(indices, QVector<int>({0, 1, 2}));
    QCOMPARE(document, finished);
}

// Each window is handed over as soon as it settles, whatever place it holds, so a
// consumer places it by the index it carries.
void TestDocumentTranslator::showsAnswersWhereTheyBelongWhateverTheirOrder()
{
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 3);
    // The last window answers first, the middle one next, the first one last.
    m_api.answerDelays = {{QStringLiteral("\"1\":\"window 2 line 0\""), 20},
                          {QStringLiteral("\"1\":\"window 1 line 0\""), 120},
                          {QStringLiteral("\"1\":\"window 0 line 0\""), 240}};

    const QVector<DocumentWindow> windows = document(3, 3);
    TranslationContext context;
    DocumentTranslator translator;
    // Windows reported, in the order the consumer was handed them.
    QVector<int> indices;
    QStringList reports;
    QString finished;
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [&indices, &reports](int index, const QString& text) {
                indices.append(index);
                reports.append(text);
            });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 15000));

    // The report follows the answers, not the document.
    QCOMPARE(indices, QVector<int>({2, 1, 0}));

    // Placed by index, the windows build the document the run ends with.
    QVector<QString> placed(windows.size());
    for (int at = 0; at < indices.size(); ++at)
        placed[indices.at(at)] = reports.at(at);
    QString document;
    for (const QString& text : std::as_const(placed))
        document += text;
    QCOMPARE(document, finished);

    // The run ends with the whole document translated.
    const QStringList last = finished.split(QLatin1Char('\n'));
    QCOMPARE(last.at(0), QStringLiteral("译文 window 0 line 0"));
    QCOMPARE(last.at(8), QStringLiteral("译文 window 2 line 0"));
}

// One window failing does not disturb the windows answered beside it.
void TestDocumentTranslator::retriesOneWindowWhileOthersAreInFlight()
{
    m_api.answerDelayMs = 20;
    // The last window fails once and then answers after the others, so its retry
    // is certainly in flight while the earlier windows are accepted.
    m_api.failingPrompt = QStringLiteral("\"1\":\"window 3 line 0\"");
    m_api.answerDelays.append({m_api.failingPrompt, 100});
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 4);

    const QVector<DocumentWindow> windows = document(4, 3);
    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    int failures = 0;
    // Requests sent when the third window was accepted.
    int requestsAtThird = -1;
    int completed = 0;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failures](const QStringList&) { ++failures; });
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [this, &requestsAtThird, &completed](int count, int) {
                completed = count;
                if (count == 3)
                    requestsAtThird = m_api.requests;
            });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context, std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 20000));

    // The failed window is retried after the three windows beside it have been
    // accepted: the fifth request is the retry, and it went out past the third
    // completion rather than in the first batch.
    QCOMPARE(failures, 0);
    QCOMPARE(requestsAtThird, 4);
    QCOMPARE(m_api.requests, 5);
    QCOMPARE(completed, 4);
    QVERIFY(finished.startsWith(QStringLiteral("译文 window 0 line 0")));
    // The window that failed once is in the document like the others.
    QVERIFY(finished.contains(QStringLiteral("译文 window 3 line 2")));
}

// A stop that lands on the last window ends the run without reporting its end.
void TestDocumentTranslator::stopsOnTheLastWindow()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    DocumentTranslator translator;
    bool stopped = false;
    QString finished;
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&translator](int completed, int) {
                if (completed == 1)
                    translator.stop();
            });
    connect(&translator, &DocumentTranslator::stopped, this, [&stopped]() { stopped = true; });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext());
    QVERIFY(TestSupport::waitFor([&] { return stopped; }, 10000));

    QVERIFY(poolIdle());
    QVERIFY(finished.isEmpty());
}

// Stopping ends every request the run had in flight.
void TestDocumentTranslator::stopsEveryRequestInFlight()
{
    // Answers take long enough that the whole first batch is still on the wire
    // when the stop lands.
    m_api.answerDelayMs = 200;
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 4);

    const QVector<DocumentWindow> windows = document(6, 3);
    TranslationContext context;
    DocumentTranslator translator;
    bool stopped = false;
    QString finished;
    connect(&translator, &DocumentTranslator::stopped, this, [&stopped]() { stopped = true; });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context);
    // The first batch of four windows is out, and the fifth is still queued.
    QVERIFY(TestSupport::waitFor([&] { return m_api.requests == 4; }, 10000));
    QCOMPARE(m_api.requests, 4);
    translator.stop();
    QVERIFY(TestSupport::waitFor([&] { return stopped; }, 10000));

    // No further window is sent, and the answers still on the wire are not
    // reported as a finished document.
    QVERIFY(poolIdle());
    QCOMPARE(m_api.requests, 4);
    QVERIFY(finished.isEmpty());
}

// A window that cannot be translated is left out, and the run carries on with the
// windows beside it.
void TestDocumentTranslator::leavesOutAWindowThatCannotBeTranslated()
{
    m_api.answerDelayMs = 20;
    // The first window fails every time and answers ahead of the others.
    m_api.failingPrompt = QStringLiteral("\"1\":\"window 0 line 0\"");
    m_api.answerDelays.append({m_api.failingPrompt, 10});
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 3);
    ConfigManager::instance()->setValue(Keys::documentRetryCount, 0);

    const QVector<DocumentWindow> windows = document(5, 3);
    DocumentTranslator translator;
    QStringList failed;
    QStringList reports;
    QString finished;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failed](const QStringList& samples) { failed = samples; });
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [&reports](int, const QString& text) { reports.append(text); });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failed.size() == 1; }, 10000));
    QCOMPARE(failed.size(), 1);

    // Every window was sent, and the one that failed is reported by the head of
    // its request digest.
    QVERIFY(poolIdle());
    QCOMPARE(m_api.requests, 5);
    QCOMPARE(failed.first().size(), 8);
    QVERIFY(finished.isEmpty());

    // Every window is reported once, and the one the run left out carries its
    // source text rather than a hole in the document.
    QCOMPARE(reports.size(), 5);
    QCOMPARE(reports.at(0), DocumentSegmenter::renderWindow(windows.at(0), {}));
    QVector<QStringList> translated;
    for (const DocumentWindow& window : windows) {
        QStringList lines;
        for (const DocumentLine& line : window.lines)
            lines << QStringLiteral("译文 %1").arg(line.text);
        translated.append(lines);
    }
    translated[0] = QStringList();
    QCOMPARE(reports.join(QString()), DocumentSegmenter::assemble(windows, translated));
}

// A second run reuses the pool the first one left behind.
void TestDocumentTranslator::reusesTheSamePoolForASecondRun()
{
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 2);

    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    int finishedRuns = 0;
    connect(&translator, &DocumentTranslator::finished, this, [&finished, &finishedRuns](const QString& text) {
        finished = text;
        ++finishedRuns;
    });

    const QVector<DocumentWindow> first = document(2, 3);
    translator.start(first, context);
    QVERIFY(TestSupport::waitFor([&] { return finishedRuns == 1; }, 10000));
    QCOMPARE(finishedRuns, 1);
    QCOMPARE(finished.split(QLatin1Char('\n')).size(),
             DocumentSegmenter::assemble(first, {}).split(QLatin1Char('\n')).size());

    m_api.requests = 0;
    const QVector<DocumentWindow> second = document(4, 3);
    translator.start(second, context);
    QVERIFY(TestSupport::waitFor([&] { return finishedRuns == 2; }, 10000));
    QCOMPARE(finishedRuns, 2);

    // The larger second run still sends every window once.
    QCOMPARE(m_api.requests, 4);
    const QStringList source = DocumentSegmenter::assemble(second, {}).split(QLatin1Char('\n'));
    const QStringList result = finished.split(QLatin1Char('\n'));
    QCOMPARE(result.size(), source.size());
    for (int line = 0; line < source.size(); ++line) {
        if (!source.at(line).isEmpty())
            QCOMPARE(result.at(line), QStringLiteral("译文 %1").arg(source.at(line)));
    }
}

// A run stores accepted window answers under their loose sample.
void TestDocumentTranslator::cachesAcceptedAnswers()
{
    const QVector<DocumentWindow> windows = document(2, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));
    QCOMPARE(m_api.requests, 2);

    // Each window file holds one record with its strict sample and answer lines.
    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 2);
    QSet<QString> firstLines;
    for (const QString& file : files) {
        QCOMPARE(file.size(), 64 + kCacheSuffix.size());
        const QJsonArray records = cacheRecordsIn(cachePath(cache, file));
        QCOMPARE(records.size(), 1);
        const QJsonObject record = records.first().toObject();
        QCOMPARE(record.value(QStringLiteral("sequence")).toInt(), 1);
        QCOMPARE(record.value(QStringLiteral("sample")).toString().size(), 64);
        const QJsonObject answer = cacheAnswerIn(record);
        QCOMPARE(answer.size(), 3);
        for (auto it = answer.constBegin(); it != answer.constEnd(); ++it)
            QVERIFY(it.value().toString().startsWith(QStringLiteral("译文 window ")));
        firstLines.insert(answer.value(QStringLiteral("1")).toString());
    }
    QCOMPARE(firstLines.size(), 2);
}

// A cache file lists its lines in the order of the document: the text order of
// the keys would put line 10 before line 2.
void TestDocumentTranslator::cachesAnswersInLineOrder()
{
    // Ten lines, so the text order of the keys would show.
    const QVector<DocumentWindow> windows = document(1, 10);
    const int count = windows.first().lineCount();
    QVERIFY(count > 9);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 1);
    const QJsonArray records = cacheRecordsIn(cachePath(cache, files.first()));
    QCOMPARE(records.size(), 1);
    const QString answer = records.first().toObject().value(QStringLiteral("answer")).toString();

    int previous = -1;
    QStringList lines;
    for (int line = 1; line <= count; ++line) {
        const int at = answer.indexOf(QStringLiteral("\"%1\":").arg(line));
        QVERIFY2(at > previous, qPrintable(answer));
        previous = at;
    }
    for (const DocumentLine& line : windows.first().lines)
        lines << QStringLiteral("译文 %1").arg(line.text);
    QCOMPARE(answer, PromptBuilder::documentWindowData(lines));
}

// A document the cache holds in full is translated without a single request.
void TestDocumentTranslator::reusesCachedAnswersOnTheNextRun()
{
    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QStringList finished;
    QVector<std::pair<int, int>> progress;
    int reports = 0;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&progress](int completed, int total) { progress.append({completed, total}); });
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [&reports](int, const QString&) { ++reports; });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);
    QCOMPARE(m_api.requests, 3);

    m_api.requests = 0;
    progress.clear();
    reports = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);

    // The run answers itself from the cache, a window at a time, and reports each
    // window as it goes.
    QCOMPARE(m_api.requests, 0);
    QCOMPARE(finished.at(1), finished.at(0));
    QCOMPARE(progress.size(), 4);
    QCOMPARE(progress.first(), qMakePair(0, 3));
    QCOMPARE(progress.last(), qMakePair(3, 3));
    QCOMPARE(reports, 3);
}

// Another document with the same loose sample reuses the cache; strict mode needs
// the same request.
void TestDocumentTranslator::sharesTheCacheWithAnotherDocument()
{
    const QVector<DocumentWindow> full = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QStringList finished;
    QVector<std::pair<int, int>> progress;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&progress](int completed, int total) { progress.append({completed, total}); });

    translator.start(full, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);
    QCOMPARE(m_api.requests, 3);

    // The last tail window matches its full-document request; the one before it only
    // shares the loose sample.
    const QVector<DocumentWindow> tail = full.mid(1);
    m_api.requests = 0;
    progress.clear();
    translator.start(tail, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);

    QCOMPARE(m_api.requests, 0);
    QCOMPARE(progress.first(), qMakePair(0, 2));
    QCOMPARE(progress.last(), qMakePair(2, 2));

    // Strict cache makes the differing window ask again.
    ConfigManager::instance()->setValue(Keys::documentStrictCache, true);
    m_api.requests = 0;
    translator.start(tail, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 3; }, 10000));
    QCOMPARE(finished.size(), 3);
    QCOMPARE(m_api.requests, 1);
}

// A partly cached document sends only the windows the cache does not hold.
void TestDocumentTranslator::requestsOnlyTheWindowsTheCacheMisses()
{
    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QStringList finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);

    // One cached window is dropped, as a run that failed before would have left it.
    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 3);
    const QString dropped = cacheFileHolding(cache, QStringLiteral("window 1 line 0"));
    QVERIFY(!dropped.isEmpty());
    QVERIFY(QFile::remove(cachePath(cache, dropped)));

    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);

    QCOMPARE(m_api.requests, 1);
    QCOMPARE(finished.at(1), finished.at(0));
    QCOMPARE(cacheFiles(cache).size(), 3);
}

// The run hands a window over as it is taken, so the windows behind the first one
// are not processed before its request reaches the pool.
void TestDocumentTranslator::handsTheFirstWindowOverBeforeTheRest()
{
    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QString finished;
    QVector<std::pair<int, int>> progress;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&progress](int completed, int total) { progress.append({completed, total}); });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // The cache holds the two windows behind the first one.
    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 3);
    const QString dropped = cacheFileHolding(cache, QStringLiteral("window 0 line 0"));
    QVERIFY(!dropped.isEmpty());
    QVERIFY(QFile::remove(cachePath(cache, dropped)));

    m_api.requests = 0;
    progress.clear();
    finished.clear();
    translator.start(windows, TranslationContext(), cache);

    // Only the first window has been taken when the run returns: the windows the
    // cache answers behind it wait for their own turn.
    QCOMPARE(progress.size(), 1);
    QCOMPARE(progress.first(), qMakePair(0, 3));
    QVERIFY(finished.isEmpty());

    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));
    QCOMPARE(m_api.requests, 1);
    QCOMPARE(progress.last(), qMakePair(3, 3));
}

// The windows the cache answers are reported before the run waits on the model.
void TestDocumentTranslator::reportsTheCachedWindowsBeforeTheModel()
{
    m_api.answerDelayMs = 50;
    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QStringList reports;
    QString finished;
    // Requests the endpoint had read when each report went out.
    QVector<int> requestsWhenReported;
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [this, &reports, &requestsWhenReported](int, const QString& text) {
                reports.append(text);
                requestsWhenReported.append(m_api.requests);
            });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // The cache holds the first two windows.
    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 3);
    const QString dropped = cacheFileHolding(cache, QStringLiteral("window 2 line 0"));
    QVERIFY(!dropped.isEmpty());
    QVERIFY(QFile::remove(cachePath(cache, dropped)));

    reports.clear();
    requestsWhenReported.clear();
    finished.clear();
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // The two cached windows went out before the request of the third one reached
    // the endpoint; its own answer is the last report.
    QCOMPARE(reports.size(), 3);
    QCOMPARE(requestsWhenReported.at(0), 0);
    QCOMPARE(requestsWhenReported.at(1), 0);
    QVERIFY(reports.at(0).contains(QStringLiteral("译文 window 0 line 0")));
    QVERIFY(reports.at(1).contains(QStringLiteral("译文 window 1 line 0")));
    QVERIFY(!reports.at(1).contains(QStringLiteral("译文 window 0 line 0")));
    QCOMPARE(requestsWhenReported.at(2), 1);
    QVERIFY(reports.at(2).contains(QStringLiteral("译文 window 2 line 0")));
    QCOMPARE(m_api.requests, 1);
}

// The windows the cache answers are handed over at once, ahead of the one still on
// the wire, which costs no request of its own.
void TestDocumentTranslator::reportsTheCachedWindowsWhileTheModelAnswers()
{
    m_api.answerDelayMs = 200;
    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QVector<int> indices;
    QStringList reports;
    QString finished;
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [&indices, &reports](int index, const QString& text) {
                indices.append(index);
                reports.append(text);
            });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // The cache holds the two windows behind the first one.
    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 3);
    const QString dropped = cacheFileHolding(cache, QStringLiteral("window 0 line 0"));
    QVERIFY(!dropped.isEmpty());
    QVERIFY(QFile::remove(cachePath(cache, dropped)));

    indices.clear();
    reports.clear();
    finished.clear();
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // Only the window the cache misses is requested, and the two it answers go out
    // before its answer lands.
    QCOMPARE(m_api.requests, 1);
    QCOMPARE(indices, QVector<int>({1, 2, 0}));
    QVERIFY(reports.at(0).contains(QStringLiteral("译文 window 1 line 0")));
    QVERIFY(reports.at(1).contains(QStringLiteral("译文 window 2 line 0")));
    QCOMPARE(reports.at(2) + reports.at(0) + reports.at(1), finished);
}

// The document of a run that ends early holds the windows it answered and the source
// text of the ones it did not reach.
void TestDocumentTranslator::documentsARunThatEndsEarly()
{
    const QVector<DocumentWindow> windows = document(3, 2);
    DocumentTranslator translator;
    bool stopped = false;
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [&translator](int, const QString&) { translator.stop(); });
    connect(&translator, &DocumentTranslator::stopped, this, [&stopped]() { stopped = true; });

    translator.start(windows, TranslationContext());
    QVERIFY(TestSupport::waitFor([&] { return stopped; }, 10000));

    const QString document = translator.document();
    QVERIFY(document.contains(QStringLiteral("译文 window 0 line 0")));
    QVERIFY(!document.contains(QStringLiteral("译文 window 1 line 0")));
    QVERIFY(document.contains(QStringLiteral("window 1 line 0")));
    QVERIFY(document.contains(QStringLiteral("window 2 line 0")));
}

// The document of a run that left a window out holds its source text.
void TestDocumentTranslator::documentsTheWindowsARunLeftOut()
{
    // The first window fails, so the run ends with the windows beside it translated.
    m_api.failingPrompt = QStringLiteral("\"1\":\"window 0 line 0\"");
    ConfigManager::instance()->setValue(Keys::documentRetryCount, 0);

    const QVector<DocumentWindow> windows = document(2, 2);
    DocumentTranslator translator;
    QStringList failed;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failed](const QStringList& samples) { failed = samples; });

    translator.start(windows, TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !failed.isEmpty(); }, 10000));

    const QString document = translator.document();
    QVERIFY(document.contains(QStringLiteral("window 0 line 0")));
    QVERIFY(!document.contains(QStringLiteral("译文 window 0 line 0")));
    QVERIFY(document.contains(QStringLiteral("译文 window 1 line 0")));
}

// A run started from the report of a window takes over without sending a window of
// the new run twice.
void TestDocumentTranslator::restartsFromTheReportOfAWindow()
{
    ConfigManager::instance()->setValue(Keys::documentConcurrent, false);

    const QVector<DocumentWindow> windows = document(3, 2);
    TranslationContext context;
    DocumentTranslator translator;
    QStringList reports;
    QString finished;
    int runs = 0;
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [&reports, &translator, &windows, &context](int index, const QString& text) {
                reports.append(text);
                // The report of the first window is where the first run is replaced.
                if (index == 0 && reports.size() == 1)
                    translator.start(windows, context);
            });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished, &runs](const QString& text) {
                finished = text;
                ++runs;
            });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return runs == 1; }, 10000));

    // Both runs reach the first window, and the run that took over reaches the rest:
    // each window of the new run is sent once.
    QCOMPARE(runs, 1);
    QCOMPARE(m_api.requests, windows.size() + 1);
    QCOMPARE(reports.size(), windows.size() + 1);
    QCOMPARE(finished.split(QLatin1Char('\n')).size(),
             DocumentSegmenter::assemble(windows, {}).split(QLatin1Char('\n')).size());
}

// A run started over one that is under way takes over: every window of the new run
// is reached.
void TestDocumentTranslator::restartsFromTheReportOfACachedWindow()
{
    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QString finished;
    int runs = 0;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished, &runs](const QString& text) {
                finished = text;
                ++runs;
            });

    // The first run fills the cache, so the next one starts on a cached window.
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return runs == 1; }, 10000));
    QCOMPARE(runs, 1);

    bool restarted = false;
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&translator, &windows, &cache, &restarted](int completed, int) {
                if (completed == 1 && !restarted) {
                    restarted = true;
                    translator.start(windows, TranslationContext(), cache);
                }
            });

    m_api.requests = 0;
    finished.clear();
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return runs == 2; }, 10000));
    QCOMPARE(runs, 2);

    // The run that took over reached every window, all of them from the cache.
    QCOMPARE(m_api.requests, 0);
    QCOMPARE(finished.split(QLatin1Char('\n')).size(),
             DocumentSegmenter::assemble(windows, {}).split(QLatin1Char('\n')).size());
}

// The answer follows the request, so another target language asks again instead
// of answering in the language of the previous run.
void TestDocumentTranslator::separatesTheCacheByRequest()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QStringList finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });

    TranslationContext context;
    context.targetLang = QStringLiteral("zh");
    translator.start(windows, context, cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);

    m_api.requests = 0;
    context.targetLang = QStringLiteral("en");
    translator.start(windows, context, cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);

    QCOMPARE(m_api.requests, 1);
}

// Strict cache makes another model or extra body ask again.
void TestDocumentTranslator::separatesTheCacheByRequestBody()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));
    ConfigManager::instance()->setValue(Keys::documentStrictCache, true);

    DocumentTranslator translator;
    QStringList finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);

    ConfigManager::instance()->setValue(Keys::apiModel, QStringLiteral("other-model"));
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);
    QCOMPARE(m_api.requests, 1);
    QCOMPARE(cacheFiles(cache).size(), 1);
    QCOMPARE(cacheRecordsIn(cachePath(cache, cacheFiles(cache).first())).size(), 2);

    ConfigManager::instance()->setValue(Keys::apiExtraBody,
                                        QStringLiteral("{\"model\": \"third-model\"}"));
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 3; }, 10000));
    QCOMPARE(finished.size(), 3);
    QCOMPARE(m_api.requests, 1);

    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 4; }, 10000));
    QCOMPARE(finished.size(), 4);
    QCOMPARE(m_api.requests, 0);
    QCOMPARE(cacheFiles(cache).size(), 1);
    QCOMPARE(cacheRecordsIn(cachePath(cache, cacheFiles(cache).first())).size(), 3);
}

// Strict cache makes another endpoint or headers ask again.
void TestDocumentTranslator::separatesTheCacheByConnection()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));
    ConfigManager::instance()->setValue(Keys::documentStrictCache, true);

    DocumentTranslator translator;
    QStringList finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);
    QCOMPARE(m_api.requests, 1);

    ConfigManager* config = ConfigManager::instance();
    config->setValue(Keys::apiCustomHeaders, QStringLiteral("X-Provider: mirror"));
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);
    QCOMPARE(m_api.requests, 1);

    // Another base URL asks again, even one that reaches the same endpoint.
    config->setValue(Keys::apiBaseUrl,
                     config->stringValue(Keys::apiBaseUrl) + QLatin1Char('/'));
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 3; }, 10000));
    QCOMPARE(finished.size(), 3);
    QCOMPARE(m_api.requests, 1);

    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 4; }, 10000));
    QCOMPARE(finished.size(), 4);
    QCOMPARE(m_api.requests, 0);
    QCOMPARE(cacheFiles(cache).size(), 1);
    QCOMPARE(cacheRecordsIn(cachePath(cache, cacheFiles(cache).first())).size(), 3);
}

// Strict cache canonicalizes header order; another value is another request.
void TestDocumentTranslator::ignoresTheOrderHeadersAreTypedIn()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));
    ConfigManager::instance()->setValue(Keys::documentStrictCache, true);

    DocumentTranslator translator;
    QStringList finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });

    ConfigManager* config = ConfigManager::instance();
    config->setValue(Keys::apiCustomHeaders,
                     QStringLiteral("X-Provider: mirror\nX-Trace: on"));
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);
    QCOMPARE(m_api.requests, 1);
    QCOMPARE(cacheFiles(cache).size(), 1);

    config->setValue(Keys::apiCustomHeaders,
                     QStringLiteral("x-trace:on\nx-provider: mirror"));
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);
    QCOMPARE(m_api.requests, 0);
    QCOMPARE(finished.at(1), finished.at(0));
    QCOMPARE(cacheFiles(cache).size(), 1);

    config->setValue(Keys::apiCustomHeaders,
                     QStringLiteral("x-trace:on\nx-provider: other"));
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 3; }, 10000));
    QCOMPARE(finished.size(), 3);
    QCOMPARE(m_api.requests, 1);
    QCOMPARE(cacheFiles(cache).size(), 1);
    QCOMPARE(cacheRecordsIn(cachePath(cache, cacheFiles(cache).first())).size(), 2);
}

// A setting that only carries the request there leaves the key alone, so the
// cached answer stands.
void TestDocumentTranslator::ignoresSettingsThatDoNotShapeTheAnswer()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));
    ConfigManager::instance()->setValue(Keys::documentStrictCache, true);

    DocumentTranslator translator;
    QStringList finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);

    ConfigManager* config = ConfigManager::instance();
    config->setValue(Keys::apiKey, QStringLiteral("another-key"));
    config->setValue(Keys::apiTimeoutMs, 20000);
    config->setValue(Keys::apiStream, true);
    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);

    QCOMPARE(m_api.requests, 0);
    QCOMPARE(finished.at(1), finished.at(0));
}

// An answer stands in place of the attempts that failed, so a run that is served
// from the cache retires the record they left behind.
void TestDocumentTranslator::retiresTheFailureOfAnAnsweredRequest()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));
    QCOMPARE(m_api.requests, 1);

    // A failed attempt is kept under the strict sample of its request.
    const QString answer = cacheFiles(cache).first();
    const QString loose = answer.left(answer.size() - kCacheSuffix.size());
    const QString strict = cacheRecordsIn(cachePath(cache, answer)).first().toObject()
                               .value(QStringLiteral("sample")).toString();
    QVERIFY(!strict.isEmpty());
    QVERIFY(cache.storeFailure(strict, QStringLiteral("{\"1\":")));

    m_api.requests = 0;
    finished.clear();
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    QCOMPARE(m_api.requests, 0);
    QVERIFY(failureFiles(cache).isEmpty());
    QVERIFY(cache.cachedAnswer(loose, strict) == PromptBuilder::documentWindowData(
                                                   {QStringLiteral("译文 window 0 line 0"),
                                                    QStringLiteral("译文 window 0 line 1"),
                                                    QStringLiteral("译文 window 0 line 2")}));
}

// A stop that lands on the window the cache answers keeps the run from reaching
// the model.
void TestDocumentTranslator::stopsOnTheReportOfACachedWindow()
{
    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QStringList finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);

    // One window stays cached, and it is the one the run takes first.
    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 3);
    const QString kept = cacheFileHolding(cache, QStringLiteral("window 0 line 0"));
    QVERIFY(!kept.isEmpty());
    for (const QString& file : files) {
        if (file != kept)
            QVERIFY(QFile::remove(cachePath(cache, file)));
    }

    bool stopped = false;
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&translator](int completed, int) {
                if (completed == 1)
                    translator.stop();
            });
    connect(&translator, &DocumentTranslator::stopped, this, [&stopped]() { stopped = true; });

    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return stopped; }, 10000));

    QVERIFY(poolIdle());
    QCOMPARE(m_api.requests, 0);
    QCOMPARE(finished.size(), 1);
}

// A stored answer that does not fit the window is translated again rather than
// rendered into the document.
void TestDocumentTranslator::ignoresCachedAnswersOfTheWrongShape()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QStringList finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished.append(text); });

    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 1; }, 10000));
    QCOMPARE(finished.size(), 1);

    const QStringList files = cacheFiles(cache);
    QCOMPARE(files.size(), 1);
    const QString path = cachePath(cache, files.first());
    QFile cached(path);
    QVERIFY(cached.open(QIODevice::ReadOnly));
    const QJsonDocument document = QJsonDocument::fromJson(cached.readAll());
    QVERIFY(document.isObject());
    const QJsonObject root = document.object();
    cached.close();
    QJsonArray records = root.value(QStringLiteral("entries")).toArray();
    QCOMPARE(records.size(), 1);
    QJsonObject record = records.first().toObject();
    record.insert(QStringLiteral("answer"), QStringLiteral("{\"1\": \"译文\"}"));
    records.replace(0, record);
    QJsonObject changed = root;
    changed.insert(QStringLiteral("entries"), records);
    QFile stale(path);
    QVERIFY(stale.open(QIODevice::WriteOnly | QIODevice::Truncate));
    stale.write(QJsonDocument(changed).toJson(QJsonDocument::Compact));
    stale.close();

    m_api.requests = 0;
    translator.start(windows, TranslationContext(), cache);
    QVERIFY(TestSupport::waitFor([&] { return finished.size() == 2; }, 10000));
    QCOMPARE(finished.size(), 2);

    QCOMPARE(m_api.requests, 1);
    const QJsonArray after = cacheRecordsIn(path);
    QCOMPARE(after.size(), 2);
    const QJsonObject answer = cacheAnswerIn(after.last().toObject());
    QCOMPARE(answer.size(), 3);
}

// A reply the translator cannot read is kept as it came back, and the next run
// replaces it with the answer that succeeded.
void TestDocumentTranslator::keepsUnusableAnswersAsFailures()
{
    m_api.malformedLeft = 10;
    ConfigManager::instance()->setValue(Keys::documentRetryCount, 0);

    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    bool reported = false;
    connect(&translator, &DocumentTranslator::failed, this,
            [&reported](const QStringList&) { reported = true; });

    translator.start(windows, TranslationContext(), cache, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return reported; }, 10000));

    // The unusable reply is stored under its strict sample, with no answer record.
    const QStringList failures = failureFiles(cache);
    QCOMPARE(failures.size(), 1);
    QCOMPARE(failures.first().size(), 64 + kCacheSuffix.size());
    QFile broken(failurePath(cache, failures.first()));
    QVERIFY(broken.open(QIODevice::ReadOnly));
    const QJsonDocument reply = QJsonDocument::fromJson(broken.readAll());
    QVERIFY(reply.isObject());
    QCOMPARE(reply.object().size(), 2);
    QVERIFY(cacheFiles(cache).isEmpty());

    // The next run reaches the model again, and its answer takes the place of
    // the failure.
    m_api.malformedLeft = 0;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), cache, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    QCOMPARE(m_api.requests, 2);
    QVERIFY(failureFiles(cache).isEmpty());
    QCOMPARE(cacheFiles(cache).size(), 1);
}

// Every window the run could not translate is reported under the short digest of
// its request, whether or not the run caches.
void TestDocumentTranslator::namesEveryFailedSample()
{
    m_api.malformedLeft = 10;
    ConfigManager::instance()->setValue(Keys::documentRetryCount, 0);

    const QVector<DocumentWindow> windows = document(3, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    QStringList failed;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failed](const QStringList& samples) { failed = samples; });

    translator.start(windows, TranslationContext(), cache, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failed.size() == 3; }, 10000));
    QCOMPARE(failed.size(), 3);

    // Each name is the head of one failure file, which is named by the whole
    // digest of the request.
    const QStringList files = failureFiles(cache);
    QCOMPARE(files.size(), 3);
    for (const QString& sample : failed) {
        QCOMPARE(sample.size(), 8);
        QVERIFY(std::any_of(files.cbegin(), files.cend(), [&sample](const QString& file) {
            return file.startsWith(sample);
        }));
    }

    // A run without a cache names the same windows.
    const QStringList cached = failed;
    m_api.malformedLeft = 10;
    failed.clear();
    translator.start(windows, TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failed.size() == 3; }, 10000));
    QCOMPARE(failed.size(), 3);
    QCOMPARE(failed, cached);
}

// A request drops the record an earlier attempt left before it goes out, so a
// failure never outlives the request that replaces it.
void TestDocumentTranslator::dropsTheFailureBeforeSending()
{
    m_api.malformedLeft = 10;
    ConfigManager::instance()->setValue(Keys::documentRetryCount, 0);

    const QVector<DocumentWindow> windows = document(1, 3);
    const DocumentCache cache(TestSupport::tempDir() + QStringLiteral("/cache"));

    DocumentTranslator translator;
    bool reported = false;
    connect(&translator, &DocumentTranslator::failed, this,
            [&reported](const QStringList&) { reported = true; });

    translator.start(windows, TranslationContext(), cache, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return reported; }, 10000));
    QCOMPARE(failureFiles(cache).size(), 1);

    // The next run reaches the model again; the record goes with the request, so
    // it is gone while the request is on the wire.
    m_api.malformedLeft = 0;
    bool failureGoneWhenSent = false;
    m_api.onRequest = [&cache, &failureGoneWhenSent]() {
        failureGoneWhenSent = failureFiles(cache).isEmpty();
    };
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext(), cache, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    QVERIFY(failureGoneWhenSent);
    QVERIFY(failureFiles(cache).isEmpty());
    QCOMPARE(cacheFiles(cache).size(), 1);
}

void TestDocumentTranslator::resendsTheSamePromptOnRetry()
{
    m_api.failuresLeft = 1;

    const QVector<DocumentWindow> windows = document(2, 3);
    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context, std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));
    // One window per request plus the one the failure made necessary.
    QCOMPARE(m_api.requests, 3);

    // A retry repeats the request as it was, neighbouring segments included. The
    // window beside the failed one goes out first, so the repeat is the last one.
    QCOMPARE(m_api.prompts.at(2), m_api.prompts.at(0));
    QVERIFY(m_api.prompts.at(0).contains(QStringLiteral("window 1 line 0")));
}

void TestDocumentTranslator::retriesAnswerOfTheWrongShape()
{
    m_api.malformedLeft = 1;

    const QVector<DocumentWindow> windows = document(1, 3);
    TranslationContext context;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context, std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));

    // An answer missing a key is sent again, and the retry repeats the request.
    QCOMPARE(m_api.requests, 2);
    QCOMPARE(m_api.prompts.at(1), m_api.prompts.at(0));
    QCOMPARE(finished, QStringLiteral("译文 window 0 line 0\n"
                                      "译文 window 0 line 1\n"
                                      "译文 window 0 line 2\n"));
}

void TestDocumentTranslator::failsOnceMalformedAnswersAreExhausted()
{
    m_api.malformedLeft = 10;

    const QVector<DocumentWindow> windows = document(2, 3);
    DocumentTranslator translator;
    QStringList failed;
    bool done = false;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failed](const QStringList& samples) { failed = samples; });
    connect(&translator, &DocumentTranslator::finished, this, [&done](const QString&) { done = true; });

    translator.start(windows, TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failed.size() == 2; }, 10000));
    QCOMPARE(failed.size(), 2);

    // A wrong shape is retried like any other failed window, and the run carries on
    // to the window beside it, so both are reported once their attempts are used.
    QVERIFY(!done);
    QCOMPARE(m_api.requests, 6);
}

void TestDocumentTranslator::failsOnceAttemptsAreExhausted()
{
    m_api.failuresLeft = 10;

    const QVector<DocumentWindow> windows = document(2, 3);
    DocumentTranslator translator;
    QStringList failed;
    bool done = false;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failed](const QStringList& samples) { failed = samples; });
    connect(&translator, &DocumentTranslator::finished, this, [&done](const QString&) { done = true; });

    translator.start(windows, TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failed.size() == 2; }, 10000));
    QCOMPARE(failed.size(), 2);
    QVERIFY(!done);
    QCOMPARE(m_api.requests, 6);
}

// A second run after a failed one is entitled to its own attempts.
void TestDocumentTranslator::retriesAgainOnTheNextRun()
{
    m_api.failuresLeft = 10;

    const QVector<DocumentWindow> windows = document(1, 3);
    TranslationContext context;
    DocumentTranslator translator;
    int failures = 0;
    QString finished;
    connect(&translator, &DocumentTranslator::failed, this, [&failures](const QStringList&) {
        ++failures;
    });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, context, std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failures == 1; }, 10000));
    QCOMPARE(m_api.requests, 3);

    m_api.failuresLeft = 1;
    translator.start(windows, context, std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));
    QCOMPARE(failures, 1);
    QCOMPARE(m_api.requests, 5);
}

// The configured count is extra attempts, so a window is sent once more than that.
void TestDocumentTranslator::retriesAsOftenAsConfigured()
{
    const QVector<DocumentWindow> windows = document(1, 3);
    TranslationContext context;
    DocumentTranslator translator;
    int failures = 0;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failures](const QStringList&) { ++failures; });

    m_api.failuresLeft = 10;
    ConfigManager::instance()->setValue(Keys::documentRetryCount, 0);
    translator.start(windows, context, std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failures == 1; }, 10000));
    QCOMPARE(m_api.requests, 1);

    m_api.failuresLeft = 10;
    ConfigManager::instance()->setValue(Keys::documentRetryCount, 2);
    translator.start(windows, context, std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failures == 2; }, 10000));
    QCOMPARE(m_api.requests, 4);
}

void TestDocumentTranslator::usesTheDefaultRetryCount()
{
    ConfigManager::instance()->removeValue(Keys::documentRetryCount);
    QCOMPARE(ConfigManager::instance()->intValue(Keys::documentRetryCount),
             Defaults::documentRetryCount);
    QCOMPARE(Defaults::documentRetryCount, 5);

    m_api.failuresLeft = 10;
    DocumentTranslator translator;
    int failures = 0;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failures](const QStringList&) { ++failures; });

    translator.start(document(1, 3), TranslationContext(), std::nullopt, retryPause());
    QVERIFY(TestSupport::waitFor([&] { return failures == 1; }, 30000));
    QCOMPARE(m_api.requests, 6);
}

// A run option fixes the attempts a window gets, overriding the configured count
// in both directions.
void TestDocumentTranslator::honorsTheRunRetryCount()
{
    m_api.failuresLeft = 10;
    ConfigManager::instance()->setValue(Keys::documentRetryCount, 3);

    DocumentTranslator translator;
    QStringList failed;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failed](const QStringList& samples) { failed = samples; });

    DocumentRunOptions none;
    none.retryCount = 0;
    none.retryDelayMs = 0;
    translator.start(document(1, 3), TranslationContext(), std::nullopt, none);
    QVERIFY(TestSupport::waitFor([&] { return failed.size() == 1; }, 10000));
    QCOMPARE(failed.size(), 1);
    QCOMPARE(m_api.requests, 1);

    // Two retries are three attempts in all, one short of the configured count.
    m_api.requests = 0;
    failed.clear();
    DocumentRunOptions twice;
    twice.retryCount = 2;
    twice.retryDelayMs = 0;
    translator.start(document(1, 3), TranslationContext(), std::nullopt, twice);
    QVERIFY(TestSupport::waitFor([&] { return failed.size() == 1; }, 15000));
    QCOMPARE(failed.size(), 1);
    QCOMPARE(m_api.requests, 3);
}

// A run option sets the priority its windows enter the pool with.
void TestDocumentTranslator::honorsTheRunPriority()
{
    ConfigManager::instance()->setValue(Keys::apiMaxConcurrency, 1);
    // Keeps the running request on the wire while the run's window queues.
    m_api.answerDelayMs = 50;
    TranslationPool* pool = TranslationPool::instance();

    pool->enqueue(chatBody(QStringLiteral("running")), DocumentPriority::window, {}, {}, {});
    QVERIFY(TestSupport::waitFor([&] { return m_api.requests == 1; }, 5000));
    QCOMPARE(m_api.requests, 1);
    pool->enqueue(chatBody(QStringLiteral("ahead")), 40, {}, {}, {});
    pool->enqueue(chatBody(QStringLiteral("behind")), 60, {}, {}, {});

    DocumentRunOptions options;
    options.priority = 50;
    options.priorityRetry = 49;
    DocumentTranslator translator;
    QString finished;
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });
    translator.start(document(1, 3), TranslationContext(), std::nullopt, options);

    QVERIFY(TestSupport::waitFor([&] { return !finished.isEmpty(); }, 10000));
    // The two requests beside the run's window leave as their connections free.
    QVERIFY(TestSupport::waitFor([&] { return m_api.prompts.size() == 4; }, 10000));
    QCOMPARE(m_api.prompts.size(), 4);

    // The run's window went out between the two requests beside it.
    QCOMPARE(m_api.prompts.size(), 4);
    QCOMPARE(m_api.prompts.at(0), QStringLiteral("running"));
    QCOMPARE(m_api.prompts.at(1), QStringLiteral("ahead"));
    QVERIFY(m_api.prompts.at(2).contains(QStringLiteral("window 0 line 0")));
    QCOMPARE(m_api.prompts.at(3), QStringLiteral("behind"));
}

void TestDocumentTranslator::stopsDuringResultDelivery()
{
    const QVector<DocumentWindow> windows = document(3, 3);
    TranslationContext context;
    DocumentTranslator translator;
    bool stopped = false;
    QString partial;
    QString finished;
    connect(&translator, &DocumentTranslator::progressChanged, this,
            [&translator](int completed, int) {
                if (completed == 1)
                    translator.stop();
            });
    connect(&translator, &DocumentTranslator::stopped, this, [&stopped]() { stopped = true; });
    connect(&translator, &DocumentTranslator::windowTranslated, this,
            [&partial](int, const QString& text) { partial += text; });
    connect(&translator, &DocumentTranslator::finished, this, [&finished](const QString& text) {
        finished = text;
    });

    translator.start(windows, context);
    QVERIFY(TestSupport::waitFor([&] { return stopped; }, 10000));
    QVERIFY(poolIdle());

    // The window accepted before the stop is handed over translated; the windows
    // the run did not reach follow no further.
    QStringList translated;
    for (const DocumentLine& line : windows.first().lines)
        translated << QStringLiteral("译文 %1").arg(line.text);
    QCOMPARE(partial, DocumentSegmenter::renderWindow(windows.first(), translated));
    QVERIFY(!partial.contains(QStringLiteral("window 1 line 0")));
    QVERIFY(finished.isEmpty());
    QCOMPARE(m_api.requests, 1);
}

void TestDocumentTranslator::stopsWhileARetryIsPending()
{
    m_api.failuresLeft = 10;

    // One window, so the run is left waiting out the retry pause after its first
    // attempt fails.
    const QVector<DocumentWindow> windows = document(1, 3);
    TranslationContext context;
    DocumentTranslator translator;
    bool stopped = false;
    QString finished;
    connect(&translator, &DocumentTranslator::stopped, this, [&stopped]() { stopped = true; });
    connect(&translator, &DocumentTranslator::finished, this, [&finished](const QString& text) {
        finished = text;
    });

    translator.start(windows, context, std::nullopt, retryPause(200));
    QVERIFY(TestSupport::waitFor([&] { return m_api.requests == 1; }, 10000));
    QCOMPARE(m_api.requests, 1);
    translator.stop();
    QVERIFY(TestSupport::waitFor([&] { return stopped; }, 10000));

    // A stop that lands while the retry waits must keep the request from going
    // out once the pause is over, so the pause has to run out here.
    QTest::qWait(300);
    QCOMPARE(m_api.requests, 1);
    QVERIFY(finished.isEmpty());
}

void TestDocumentTranslator::finishesEmptyInputWithoutRequest()
{
    DocumentTranslator translator;
    QString finished = QStringLiteral("not yet");
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start({}, TranslationContext());
    QCOMPARE(finished, QString());
    QCOMPARE(m_api.requests, 0);
}

// A window failing on its own stack must not be dispatched twice, which would
// settle it before the windows behind it were sent.
void TestDocumentTranslator::failsEveryWindowOnceWithoutAnEndpoint()
{
    ConfigManager* config = ConfigManager::instance();
    config->setValue(Keys::apiBaseUrl, QString());
    config->setValue(Keys::documentRetryCount, 0);

    const QVector<DocumentWindow> windows = document(4, 3);
    const int count = windows.size();

    DocumentTranslator translator;
    QStringList failed;
    QString finished;
    connect(&translator, &DocumentTranslator::failed, this,
            [&failed](const QStringList& samples) { failed = samples; });
    connect(&translator, &DocumentTranslator::finished, this,
            [&finished](const QString& text) { finished = text; });

    translator.start(windows, TranslationContext());
    QVERIFY(TestSupport::waitFor([&] { return failed.size() == count; }, 5000));
    QCOMPARE(failed.size(), count);
    QVERIFY(finished.isEmpty());
    QCOMPARE(m_api.requests, 0);

    // One entry per window, each the short digest of that window's request, so
    // none was skipped or counted twice.
    QCOMPARE(QSet<QString>(failed.cbegin(), failed.cend()).size(), count);
    for (const QString& sample : failed)
        QCOMPARE(sample.size(), 8);
}

QTEST_MAIN(TestDocumentTranslator)
#include "tst_documenttranslator.moc"
