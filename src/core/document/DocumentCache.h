#pragma once

#include <QString>

#include <optional>

// Answer records live in document/<looseSample>.json, grouped by window source text
// and target language; each record carries its request's strict sample and a
// sequence. document/failure/<strictSample>.json holds a raw reply that could not be
// used. Records stay until the cache is cleared.
class DocumentCache
{
public:
    enum class Mode {
        // The newest matching record, or the newest record of the file.
        Loose,
        // The newest matching record only.
        Strict,
    };

    // An empty rootPath selects the document directory in the standard cache.
    explicit DocumentCache(const QString& rootPath = QString());

    QString rootPath() const { return m_rootPath; }

    std::optional<QString> cachedAnswer(const QString& looseSample, const QString& strictSample,
                                        Mode mode = Mode::Loose) const;
    bool storeAnswer(const QString& looseSample, const QString& strictSample,
                     const QString& answer) const;
    bool storeFailure(const QString& strictSample, const QString& reply) const;
    void removeFailure(const QString& strictSample) const;

    static void clearAll(const QString& rootPath = QString());

private:
    static QString standardRootPath();
    QString answerPath(const QString& looseSample) const;
    QString failurePath(const QString& strictSample) const;
    bool write(const QString& path, const QString& text) const;

    QString m_rootPath;
};
