#include <QtTest>

#include <QDir>
#include <QFile>
#include <QLocale>

#include "TestSupport.h"
#include "core/config/ConfigManager.h"
#include "core/config/Defaults.h"

class TestConfigManager : public QObject
{
    Q_OBJECT

private slots:
    void fallsBackToDefaults();
    void storesOnlyNonDefaults();
    void persistsAcrossInstances();
    void flushesPendingSaveOnRecreate();
    void keepsConnectionsAcrossRecreate();
    void valueEqualityMatchesDefaults();
    void resolvesUiLocaleScript();
    void rejectsUnofferedUiLanguage();
    void ignoresUnchangedSetValue();
    void keepsTheConfigFileToItsOwner();
    void keepsTheCorruptConfigFile();
};

void TestConfigManager::fallsBackToDefaults()
{
    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());
    QCOMPARE(ConfigManager::instance()->stringValue(Keys::apiModel), Defaults::apiModel);
    QCOMPARE(ConfigManager::instance()->doubleValue(Keys::apiTemperature), Defaults::apiTemperature);
    QCOMPARE(ConfigManager::instance()->intValue(Keys::apiTimeoutMs), Defaults::apiTimeoutMs);
    QCOMPARE(ConfigManager::instance()->stringValue(Keys::translationTargetLang), QStringLiteral("zh"));
    QCOMPARE(ConfigManager::instance()->intValue(Keys::documentWindowWords),
             Defaults::documentWindowWords);
    QCOMPARE(ConfigManager::instance()->intValue(Keys::documentWindowLines),
             Defaults::documentWindowLines);
    QCOMPARE(ConfigManager::instance()->intValue(Keys::apiMaxTokens),
             Defaults::apiMaxTokens);
    QCOMPARE(ConfigManager::instance()->intValue(Keys::apiMaxConcurrency),
             Defaults::apiMaxConcurrency);
    QCOMPARE(ConfigManager::instance()->boolValue(Keys::documentConcurrent),
             Defaults::documentConcurrent);
    QCOMPARE(ConfigManager::instance()->boolValue(Keys::documentStrictCache),
             Defaults::documentStrictCache);
    QCOMPARE(Defaults::apiMaxTokens, 8192);
    QCOMPARE(Defaults::apiMaxConcurrency, 1);
    QVERIFY(Defaults::documentConcurrent);
    QVERIFY(!Defaults::documentStrictCache);
    QVERIFY(ConfigManager::instance()->isDefault(Keys::apiModel));
    QFile file(ConfigManager::instance()->configFilePath());
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(QJsonDocument::fromJson(file.readAll()).object(), QJsonObject());
}

void TestConfigManager::storesOnlyNonDefaults()
{
    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());

    ConfigManager::instance()->setValue(Keys::apiTemperature, 0.7);
    QVERIFY(!ConfigManager::instance()->isDefault(Keys::apiTemperature));
    QCOMPARE(ConfigManager::instance()->doubleValue(Keys::apiTemperature), 0.7);

    ConfigManager::instance()->flush();
    {
        QFile file(ConfigManager::instance()->configFilePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject doc = QJsonDocument::fromJson(file.readAll()).object();
        QCOMPARE(doc.value(QStringLiteral("api")).toObject().value(QStringLiteral("temperature")).toDouble(), 0.7);
        QVERIFY(!doc.value(QStringLiteral("api")).toObject().contains(QStringLiteral("stream")));
    }

    ConfigManager::instance()->setValue(Keys::apiTemperature, Defaults::apiTemperature);
    ConfigManager::instance()->flush();
    {
        QFile file(ConfigManager::instance()->configFilePath());
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject after = QJsonDocument::fromJson(file.readAll()).object();
        QVERIFY(!after.value(QStringLiteral("api")).toObject().contains(QStringLiteral("temperature")));
    }
    QVERIFY(ConfigManager::instance()->isDefault(Keys::apiTemperature));
}

void TestConfigManager::persistsAcrossInstances()
{
    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());
    ConfigManager::instance()->setValue(Keys::uiLanguage, QStringLiteral("zh"));
    ConfigManager::instance()->setValue(Keys::translationTargetLang, QStringLiteral("ja"));
    ConfigManager::instance()->flush();

    ConfigManager::createInstance(TestSupport::tempDir());
    QCOMPARE(ConfigManager::instance()->stringValue(Keys::uiLanguage), QStringLiteral("zh"));
    QCOMPARE(ConfigManager::instance()->stringValue(Keys::translationTargetLang), QStringLiteral("ja"));
    QCOMPARE(ConfigManager::instance()->intValue(Keys::uiFontSize), 10);
}

void TestConfigManager::flushesPendingSaveOnRecreate()
{
    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());
    ConfigManager::instance()->setValue(Keys::translationTargetLang, QStringLiteral("ja"));
    ConfigManager::createInstance(TestSupport::tempDir());
    QCOMPARE(ConfigManager::instance()->stringValue(Keys::translationTargetLang),
             QStringLiteral("ja"));
}

void TestConfigManager::keepsConnectionsAcrossRecreate()
{
    ConfigManager::createInstance(TestSupport::tempDir() + QStringLiteral("/first"));
    ConfigManager* config = ConfigManager::instance();
    QSignalSpy spy(config, &ConfigManager::changed);

    ConfigManager::createInstance(TestSupport::tempDir() + QStringLiteral("/second"));
    QVERIFY(ConfigManager::instance() == config);

    config->setValue(Keys::apiModel, QStringLiteral("gpt-4o"));
    QCOMPARE(spy.count(), 1);
}

void TestConfigManager::valueEqualityMatchesDefaults()
{
    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());
    ConfigManager* config = ConfigManager::instance();

    // Non-default values, including nested ones, are detected as changes.
    config->setValue(Keys::translationCustomTones,
                     QJsonArray{QJsonObject{{QStringLiteral("key"), QStringLiteral("x")}}});
    QVERIFY(!config->isDefault(Keys::translationCustomTones));
    config->setValue(Keys::translationCustomTones, config->value(Keys::translationCustomTones));
    QCOMPARE(config->value(Keys::translationCustomTones).toArray().size(), 1);

    config->setValue(Keys::translationCustomTones, QJsonArray());
    QVERIFY(config->isDefault(Keys::translationCustomTones));

    // A stored integer compares equal to the default that stores the same
    // number as a double, so the override is dropped instead of persisting.
    QCOMPARE(Defaults::value(Keys::uiFontSize).type(), QJsonValue::Double);
    config->setValue(Keys::uiFontSize, QJsonValue(int(Defaults::uiFontSize)));
    QVERIFY(config->isDefault(Keys::uiFontSize));
    QCOMPARE(config->value(Keys::uiFontSize).toInt(), Defaults::uiFontSize);

    config->setValue(Keys::uiFontSize, 14);
    QCOMPARE(config->value(Keys::uiFontSize).toInt(), 14);
    QVERIFY(!config->isDefault(Keys::uiFontSize));
    config->setValue(Keys::uiFontSize, Defaults::uiFontSize);
    QVERIFY(config->isDefault(Keys::uiFontSize));

    // Values of different JSON types are never treated as equal.
    config->setValue(Keys::apiKey, QJsonValue(QStringLiteral("10")));
    QVERIFY(!config->isDefault(Keys::apiKey));
}

void TestConfigManager::resolvesUiLocaleScript()
{
    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());
    QVERIFY(ConfigManager::instance()->isDefault(Keys::uiLanguage));

    // A stored language resolves to that language, whatever the session speaks.
    ConfigManager::instance()->setValue(Keys::uiLanguage, QStringLiteral("en"));
    QCOMPARE(ConfigManager::instance()->uiLocale().language(), QLocale::English);
    ConfigManager::instance()->setValue(Keys::uiLanguage, QStringLiteral("zh"));
    QCOMPARE(ConfigManager::instance()->uiLocale().language(), QLocale::Chinese);

    // The result always names an offered language, so a catalog exists for it.
    for (const QString& stored : {QStringLiteral("auto"), QStringLiteral("zh"),
                                  QStringLiteral("en")}) {
        ConfigManager::instance()->setValue(Keys::uiLanguage, stored);
        const QString resolved =
            QLocale::languageToCode(ConfigManager::instance()->uiLocale().language());
        QVERIFY2(Keys::uiLanguageCodes().contains(resolved), qPrintable(resolved));
    }
}

void TestConfigManager::rejectsUnofferedUiLanguage()
{
    const QString dir = TestSupport::tempDir() + QStringLiteral("/invalid");
    QDir().mkpath(dir);
    ConfigManager::createInstance(dir);

    // An unoffered language is refused outright.
    ConfigManager::instance()->setValue(Keys::uiLanguage, QStringLiteral("ja"));
    QVERIFY(ConfigManager::instance()->isDefault(Keys::uiLanguage));
    const QLocale::Language resolved = ConfigManager::instance()->uiLocale().language();
    QVERIFY(resolved == QLocale::English || resolved == QLocale::Chinese);

    // "auto" is accepted although it names no catalog.
    ConfigManager::instance()->setValue(Keys::uiLanguage, QStringLiteral("auto"));
    QVERIFY(ConfigManager::instance()->isDefault(Keys::uiLanguage));

    // A value written straight into the file is not rewritten on load.
    {
        QFile file(ConfigManager::instance()->configFilePath());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("{\"ui\":{\"language\":\"ja\"}}");
    }
    ConfigManager::createInstance(dir);
    QCOMPARE(ConfigManager::instance()->stringValue(Keys::uiLanguage), QStringLiteral("ja"));
    QVERIFY(Keys::uiLanguageCodes().contains(
        QLocale::languageToCode(ConfigManager::instance()->uiLocale().language())));
}

void TestConfigManager::ignoresUnchangedSetValue()
{
    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());

    QSignalSpy spy(ConfigManager::instance(), &ConfigManager::changed);
    ConfigManager::instance()->setValue(Keys::apiModel, QStringLiteral("gpt-4o"));
    QCOMPARE(spy.count(), 1);
    // Rewriting the same value wakes no subscriber and reloads no translator.
    ConfigManager::instance()->setValue(Keys::apiModel, QStringLiteral("gpt-4o"));
    QCOMPARE(spy.count(), 1);
    ConfigManager::instance()->removeValue(Keys::uiLanguage);
    const int afterFirstRemove = spy.count();
    ConfigManager::instance()->removeValue(Keys::uiLanguage);
    QCOMPARE(spy.count(), afterFirstRemove);
}

// The stored API key is not for other accounts on the machine.
void TestConfigManager::keepsTheConfigFileToItsOwner()
{
    QDir().mkpath(TestSupport::tempDir());
    ConfigManager::createInstance(TestSupport::tempDir());
    ConfigManager::instance()->setValue(Keys::apiKey, QStringLiteral("secret"));
    ConfigManager::instance()->flush();

    const QFile::Permissions permissions =
        QFileInfo(ConfigManager::instance()->configFilePath()).permissions();
    QVERIFY(permissions & QFile::ReadOwner);
    QVERIFY(!(permissions & QFile::ReadGroup));
    QVERIFY(!(permissions & QFile::ReadOther));
    QVERIFY(!(permissions & QFile::WriteGroup));
    QVERIFY(!(permissions & QFile::WriteOther));
}

// A file the parser cannot read is kept aside, not overwritten by the next save.
void TestConfigManager::keepsTheCorruptConfigFile()
{
    const QString dir = TestSupport::tempDir() + QStringLiteral("/corrupt");
    QDir().mkpath(dir);
    const QString path = dir + QStringLiteral("/config.json");
    const QByteArray corrupted = QByteArrayLiteral("{\"api\":{\"api_key\":\"secret\"}");
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(corrupted), corrupted.size());
    }

    ConfigManager::createInstance(dir);
    QVERIFY(!QFile::exists(path));
    QVERIFY(ConfigManager::instance()->isDefault(Keys::apiModel));

    const QStringList backups =
        QDir(dir).entryList({QStringLiteral("config.json.corrupt-*.bak")}, QDir::Files);
    QCOMPARE(backups.size(), 1);
    QFile backup(dir + QLatin1Char('/') + backups.first());
    QVERIFY(backup.open(QIODevice::ReadOnly));
    QCOMPARE(backup.readAll(), corrupted);

    // The new file starts from defaults, and the quarantined copy stays put.
    ConfigManager::instance()->setValue(Keys::apiModel, QStringLiteral("gpt-4o"));
    ConfigManager::instance()->flush();
    QVERIFY(QFile::exists(path));
    QCOMPARE(ConfigManager::instance()->stringValue(Keys::apiModel), QStringLiteral("gpt-4o"));
    QCOMPARE(QDir(dir).entryList({QStringLiteral("config.json.corrupt-*.bak")}, QDir::Files).size(), 1);
}

QTEST_MAIN(TestConfigManager)
#include "tst_configmanager.moc"
