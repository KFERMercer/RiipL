#include "DocumentTranslator.h"

#include "core/config/ConfigManager.h"
#include "core/config/Defaults.h"
#include "core/translation/TranslationEngine.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QMultiMap>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace {

// Characters of the request digest that name a window the run left out.
constexpr int kReportedSampleCharacters = 8;

QJsonArray canonicalHeaders(const QString& raw)
{
    const QMultiMap<QByteArray, QByteArray> headers =
        ApiClient::parseCustomHeaders(raw).toMultiMap();
    QJsonArray pairs;
    for (auto it = headers.constBegin(); it != headers.constEnd(); ++it)
        pairs.append(QJsonArray{QString::fromLatin1(it.key()), QString::fromLatin1(it.value())});
    return pairs;
}

QString digestOf(const QJsonDocument& document)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(document.toJson(QJsonDocument::Compact));
    return QString::fromLatin1(hash.result().toHex());
}

}

DocumentTranslator::DocumentTranslator(QObject* parent)
    : QObject(parent)
{
}

DocumentTranslator::~DocumentTranslator()
{
    cancelRun();
}

void DocumentTranslator::start(const QVector<DocumentWindow>& windows,
                               const TranslationContext& context, std::optional<DocumentCache> cache,
                               const DocumentRunOptions& options)
{
    cancelRun();
    m_windows = windows;
    m_sources.clear();
    m_sources.reserve(m_windows.size());
    for (const DocumentWindow& window : std::as_const(m_windows))
        m_sources.append(window.source());

    m_translations.clear();
    // A window without an answer yet renders as its own source text.
    m_translations.resize(m_windows.size());
    m_jobs.assign(m_windows.size(), 0);
    m_strictSamples.assign(m_windows.size(), QString());
    m_attempts.assign(m_windows.size(), 0);
    m_settled.assign(m_windows.size(), false);
    m_context = context;
    m_options = options;
    m_retries = options.retryCount
        ? (std::max)(0, *options.retryCount)
        : (std::max)(0, ConfigManager::instance()->intValue(Keys::documentRetryCount));
    m_retryDelayMs = (std::max)(0, options.retryDelayMs);
    m_cache = std::move(cache);
    m_cacheMode = ConfigManager::instance()->boolValue(Keys::documentStrictCache)
        ? DocumentCache::Mode::Strict
        : DocumentCache::Mode::Loose;
    m_failedSamples.clear();
    m_nextWindow = 0;
    m_completed = 0;
    m_serial = !ConfigManager::instance()->boolValue(Keys::documentConcurrent);

    if (m_windows.isEmpty()) {
        emit finished(QString());
        return;
    }

    m_active = true;
    // Reported with the run under way, so a slot that stops here stops it.
    emit progressChanged(m_completed, m_windows.size());
    dispatchPending();
}

DocumentWindowPrompt DocumentTranslator::windowPrompt(int index) const
{
    DocumentWindowPrompt prompt;
    for (const DocumentLine& line : m_windows.at(index).lines)
        prompt.lines.append(line.text);
    if (index > 0)
        prompt.previous = m_sources.at(index - 1);
    if (index + 1 < m_windows.size())
        prompt.next = m_sources.at(index + 1);
    return prompt;
}

// The strict sample covers what the model is asked: the endpoint, headers and body.
// The loose sample covers only the window's source text and target language.
// Neither includes the window number.
DocumentTranslator::WindowRequest DocumentTranslator::buildRequest(int index) const
{
    TranslationContext context = m_context;
    context.sourceText = m_sources.at(index);
    const PromptBuilder::Result prompt =
        PromptBuilder::buildDocument(context, windowPrompt(index));

    const QJsonObject body = ApiClient::withExtraBody(TranslationEngine::buildRequestBody(
        prompt, ConfigManager::instance()->boolValue(Keys::apiStream)));
    // Streaming decides how the answer arrives, not what it says.
    QJsonObject digestBody = body;
    digestBody.remove(QStringLiteral("stream"));

    const ApiClient::Connection connection = ApiClient::Connection::configured();
    const QJsonObject identity{
        {QStringLiteral("base_url"), connection.baseUrl},
        {QStringLiteral("headers"), canonicalHeaders(connection.customHeaders)},
        {QStringLiteral("body"), digestBody}
    };

    WindowRequest request;
    request.body = body;
    request.strictSample = digestOf(QJsonDocument(identity));
    request.looseSample = looseSample(index);
    return request;
}

QString DocumentTranslator::looseSample(int index) const
{
    const QJsonArray sample{m_sources.at(index), m_context.targetLang};
    return digestOf(QJsonDocument(sample));
}

std::optional<QStringList> DocumentTranslator::cachedTranslation(int index,
                                                                 const WindowRequest& request) const
{
    if (!m_cache)
        return std::nullopt;
    const std::optional<QString> answer = m_cache->cachedAnswer(
        request.looseSample, request.strictSample, m_cacheMode);
    if (!answer)
        return std::nullopt;
    return DocumentSegmenter::splitTranslation(m_windows.at(index), *answer);
}

QString DocumentTranslator::document() const
{
    return DocumentSegmenter::assemble(m_windows, m_translations);
}

void DocumentTranslator::stop()
{
    if (!m_active)
        return;
    cancelRun();
    emit stopped();
}

void DocumentTranslator::cancelRun()
{
    // Any retry a window is waiting out belongs to the run that just ended.
    ++m_generation;
    m_active = false;
    cancelJobs();
    m_nextWindow = 0;
}

void DocumentTranslator::cancelJobs()
{
    if (m_jobs.isEmpty())
        return;
    TranslationPool* pool = TranslationPool::instance();
    for (TranslationPool::JobId& job : m_jobs) {
        pool->cancel(job);
        job = 0;
    }
}

void DocumentTranslator::dispatchPending()
{
    if (!m_active)
        return;

    while (m_nextWindow < m_windows.size()
           && (m_settled.at(m_nextWindow)
               || (!m_serial && m_attempts.at(m_nextWindow) > 0)))
        ++m_nextWindow;
    if (m_nextWindow >= m_windows.size() || (m_serial && m_attempts.at(m_nextWindow) > 0))
        return;

    // The walk takes one window per turn of the event loop, so the request of a
    // window leaves as soon as the window is built.
    const quint64 generation = m_generation;
    const int index = m_nextWindow;
    processWindow(index);
    if (generation != m_generation)
        return;
    if (m_serial && !m_settled.at(index))
        return;
    ++m_nextWindow;
    QMetaObject::invokeMethod(this, &DocumentTranslator::dispatchPending, Qt::QueuedConnection);
}

void DocumentTranslator::processWindow(int index)
{
    const quint64 generation = m_generation;
    const WindowRequest request = buildRequest(index);
    if (m_cache) {
        if (const std::optional<QStringList> lines = cachedTranslation(index, request)) {
            // The answer stands in place of the attempts that failed.
            m_cache->removeFailure(request.strictSample);
            acceptWindow(index, *lines);
            return;
        }
    }
    if (generation != m_generation)
        return;
    sendWindow(index, request);
}

// The strict sample travels with the attempt that produces the answer.
void DocumentTranslator::sendWindow(int index, const WindowRequest& request)
{
    const int priority = m_attempts.at(index) > 0 ? m_options.priorityRetry
                                                  : m_options.priority;
    ++m_attempts[index];
    m_strictSamples[index] = request.strictSample;
    if (m_cache)
        m_cache->removeFailure(request.strictSample);

    m_jobs[index] = TranslationPool::instance()->enqueue(request.body, priority,
        [this, index](const QString& response) { handleWindowFinished(index, response); },
        {},
        [this, index](const ApiClient::Error&) { handleWindowError(index); });
}

void DocumentTranslator::acceptWindow(int index, const QStringList& lines)
{
    const quint64 generation = m_generation;
    m_translations[index] = lines;
    m_settled[index] = true;
    ++m_completed;
    // The window goes out before the counter, so a stop from either signal keeps it.
    emit windowTranslated(index, DocumentSegmenter::renderWindow(m_windows.at(index), lines));
    if (generation != m_generation)
        return;
    emit progressChanged(m_completed, m_windows.size());
    if (generation != m_generation)
        return;
    if (allWindowsSettled())
        finishRun();
}

void DocumentTranslator::handleWindowFinished(int index, const QString& response)
{
    if (!m_active || m_settled.at(index))
        return;
    m_jobs[index] = 0;

    const DocumentWindow& window = m_windows.at(index);
    const std::optional<QStringList> lines = DocumentSegmenter::splitTranslation(window, response);
    if (!lines) {
        // Kept as it came back, so a window that keeps failing can be inspected.
        if (m_cache)
            m_cache->storeFailure(m_strictSamples.at(index), response);
        retryOrFail(index);
        return;
    }

    // The answer is kept for the next run; the failures of the attempts before it
    // go.
    if (m_cache) {
        const QString loose = looseSample(index);
        m_cache->storeAnswer(loose, m_strictSamples.at(index),
                             PromptBuilder::documentWindowData(*lines));
        m_cache->removeFailure(m_strictSamples.at(index));
    }
    const quint64 generation = m_generation;
    acceptWindow(index, *lines);
    // A run that took over is walked by the dispatch its start queued.
    if (generation == m_generation && m_active)
        dispatchPending();
}

void DocumentTranslator::handleWindowError(int index)
{
    if (!m_active || m_settled.at(index))
        return;
    m_jobs[index] = 0;
    retryOrFail(index);
}

// A window that has used its attempts is left out while the run carries on, so one
// bad reply does not cost the rest of the document.
void DocumentTranslator::retryOrFail(int index)
{
    if (!m_active)
        return;

    const int retries = m_retries;
    if (m_attempts.at(index) <= retries) {
        const quint64 generation = m_generation;
        QTimer::singleShot(m_retryDelayMs * m_attempts.at(index), this, [this, index, generation]() {
            if (!m_active || generation != m_generation || m_settled.at(index)
                || m_jobs.at(index) != 0)
                return;
            sendWindow(index, buildRequest(index));
        });
        return;
    }

    const quint64 generation = m_generation;
    m_settled[index] = true;
    m_failedSamples.append(m_strictSamples.at(index).left(kReportedSampleCharacters));
    // The window goes out as its source text, so the document keeps its place.
    emit windowTranslated(index, DocumentSegmenter::renderWindow(m_windows.at(index), QStringList()));
    if (generation != m_generation)
        return;

    if (allWindowsSettled()) {
        finishRun();
        return;
    }
    dispatchPending();
}

bool DocumentTranslator::allWindowsSettled() const
{
    return m_completed + m_failedSamples.size() == m_windows.size();
}

void DocumentTranslator::finishRun()
{
    m_active = false;
    if (!m_failedSamples.isEmpty()) {
        emit failed(m_failedSamples);
        return;
    }
    emit finished(DocumentSegmenter::assemble(m_windows, m_translations));
}
