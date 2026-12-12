#include "PromptPreviewDialog.h"

#include "core/config/ConfigManager.h"
#include "core/config/Defaults.h"
#include "core/models/Glossary.h"
#include "core/translation/Language.h"
#include "core/translation/PromptBuilder.h"
#include "ui/widgets/AppFonts.h"
#include "ui/widgets/ConfigEditors.h"
#include "ui/widgets/TranslationEdit.h"
#include "ui/widgets/WindowState.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QSplitter>
#include <QTextDocument>
#include <QVBoxLayout>
#include <QtMath>

#include <algorithm>
#include <utility>

namespace {

constexpr int kInputLines = 4;

void updatePane(TranslationEdit* pane, const QString& text)
{
    if (pane->toPlainText() == text)
        return;

    const QTextCursor cursor = pane->textCursor();
    const int position = cursor.position();
    const int anchor = cursor.anchor();
    const int vertical = pane->verticalScrollBar()->value();
    const int horizontal = pane->horizontalScrollBar()->value();

    pane->setResult(text);

    const int length = pane->document()->characterCount() - 1;
    QTextCursor restored(pane->document());
    restored.setPosition((std::min)(anchor, length));
    restored.setPosition((std::min)(position, length), QTextCursor::KeepAnchor);
    pane->setTextCursor(restored);
    pane->verticalScrollBar()->setValue(vertical);
    pane->horizontalScrollBar()->setValue(horizontal);
}

}

PromptPreviewDialog::PromptPreviewDialog(QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Prompt preview"));
    ConfigManager* config = ConfigManager::instance();
    m_glossaryEnabled = config->boolValue(Keys::glossaryEnabled);
    m_glossary = Glossary::loadFromConfig().entries;
    const QVector<CustomLanguage> custom = Languages::customFromJson(
        config->value(Keys::translationCustomLanguages).toArray());

    auto* layout = new QVBoxLayout(this);

    auto* form = new QFormLayout();
    m_source = createTextBox();
    m_source->setPlainText(QStringLiteral("Hello, world!"));
    m_sourceLang = new QComboBox(this);
    for (const std::pair<QString, QString>& item : languageItems(true, custom))
        m_sourceLang->addItem(item.first, item.second);
    selectComboItem(m_sourceLang, config->stringValue(Keys::translationSourceLang),
                    Defaults::value(Keys::translationSourceLang).toString());
    m_target = new QComboBox(this);
    for (const std::pair<QString, QString>& item : languageItems(false, custom))
        m_target->addItem(item.first, item.second);
    selectComboItem(m_target, config->stringValue(Keys::translationTargetLang),
                    Defaults::value(Keys::translationTargetLang).toString());
    m_tone = new QComboBox(this);
    for (const std::pair<QString, QString>& item
         : toneItems(config->value(Keys::translationCustomTones).toArray())) {
        m_tone->addItem(item.first, item.second);
    }
    selectComboItem(m_tone, config->stringValue(Keys::translationTone),
                    Defaults::value(Keys::translationTone).toString());
    m_style = createTextBox();
    m_style->setPlainText(config->stringValue(Keys::translationStyle));
    m_background = createTextBox();
    m_background->setPlainText(config->stringValue(Keys::translationBackground));
    form->addRow(tr("Text to translate"), m_source);
    form->addRow(tr("Source language"), m_sourceLang);
    form->addRow(tr("Target language"), m_target);
    form->addRow(tr("Tone"), m_tone);
    form->addRow(tr("Style"), m_style);
    form->addRow(tr("Background"), m_background);
    layout->addLayout(form);

    auto* previewGroup = new QGroupBox(tr("Preview"), this);
    auto* previewLayout = new QVBoxLayout(previewGroup);
    auto* splitter = new QSplitter(Qt::Vertical, previewGroup);
    m_system = createPreviewPane();
    m_user = createPreviewPane();
    const auto addPane = [previewGroup, splitter](const QString& labelText,
                                                       TranslationEdit* pane) {
        auto* paneWidget = new QWidget(previewGroup);
        auto* paneLayout = new QVBoxLayout(paneWidget);
        auto* label = new QLabel(labelText, paneWidget);
        label->setBuddy(pane);
        paneLayout->addWidget(label);
        paneLayout->addWidget(pane, 1);
        splitter->addWidget(paneWidget);
    };
    // The role names the model reads the two prompts under, so they stay English.
    addPane(QStringLiteral("System"), m_system);
    addPane(QStringLiteral("User"), m_user);
    splitter->setChildrenCollapsible(false);
    previewLayout->addWidget(splitter);
    layout->addWidget(previewGroup, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);

    connect(m_source, &QPlainTextEdit::textChanged, this, &PromptPreviewDialog::refresh);
    connect(m_sourceLang, &QComboBox::currentIndexChanged, this, &PromptPreviewDialog::refresh);
    connect(m_target, &QComboBox::currentIndexChanged, this, &PromptPreviewDialog::refresh);
    connect(m_tone, &QComboBox::currentIndexChanged, this, &PromptPreviewDialog::refresh);
    connect(m_style, &QPlainTextEdit::textChanged, this, &PromptPreviewDialog::refresh);
    connect(m_background, &QPlainTextEdit::textChanged, this, &PromptPreviewDialog::refresh);
    refresh();
    WindowState::track(this, WindowState::Id::promptPreview, splitter);
}

QPlainTextEdit* PromptPreviewDialog::createTextBox()
{
    auto* view = new QPlainTextEdit(this);
    view->setTabChangesFocus(true);
    view->setMinimumHeight(kInputLines * view->fontMetrics().lineSpacing()
                           + 2 * qRound(view->document()->documentMargin())
                           + 2 * view->frameWidth());
    return view;
}

TranslationEdit* PromptPreviewDialog::createPreviewPane()
{
    auto* view = new TranslationEdit(this);
    view->setFont(AppFonts::fixedWidth());
    view->setLineWrapMode(QTextEdit::NoWrap);
    view->setWordSelectionEnabled(false);
    view->setPlaceholderText(tr("(empty prompt)"));
    return view;
}

void PromptPreviewDialog::refresh()
{
    TranslationContext context;
    context.sourceText = m_source->toPlainText();
    context.sourceLang = m_sourceLang->currentData().toString();
    context.targetLang = m_target->currentData().toString();
    context.tone = m_tone->currentData().toString();
    context.style = m_style->toPlainText();
    context.background = m_background->toPlainText();
    context.glossaryEnabled = m_glossaryEnabled;
    context.glossary = m_glossary;
    const PromptBuilder::Result result = PromptBuilder::build(context);
    updatePane(m_system, result.system);
    updatePane(m_user, result.user);
}
