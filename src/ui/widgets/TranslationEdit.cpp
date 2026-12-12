#include "TranslationEdit.h"

#include "utils/TextUtils.h"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QMouseEvent>
#include <QScrollBar>
#include <QTextDocument>

TranslationEdit::TranslationEdit(QWidget* parent)
    : QTextEdit(parent)
{
    setReadOnly(true);
    setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
}

void TranslationEdit::setWordSelectionEnabled(bool enabled)
{
    m_wordSelection = enabled;
    if (!enabled)
        clearHighlight();
}

void TranslationEdit::setResult(const QString& text)
{
    clearHighlight();
    setPlainText(text);
}

void TranslationEdit::updateResult(const QString& text)
{
    clearHighlight();
    QTextDocument* doc = document();
    const bool undoEnabled = doc->isUndoRedoEnabled();
    doc->setUndoRedoEnabled(false);
    QTextCursor cursor(doc);
    cursor.select(QTextCursor::Document);
    cursor.insertText(text);
    doc->setUndoRedoEnabled(undoEnabled);
}

QString TranslationEdit::result() const
{
    return toPlainText();
}

void TranslationEdit::appendResult(const QString& piece)
{
    if (piece.isEmpty())
        return;
    const bool follow = isScrolledToBottom();

    QTextCursor cursor(document());
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(piece);

    if (follow)
        scrollToBottom();
}

bool TranslationEdit::isScrolledToBottom() const
{
    const QScrollBar* bar = verticalScrollBar();
    return bar->value() == bar->maximum();
}

void TranslationEdit::scrollToBottom()
{
    QScrollBar* bar = verticalScrollBar();
    bar->setValue(bar->maximum());
}

void TranslationEdit::clearHighlight()
{
    setExtraSelections({});
    m_wordCursor = QTextCursor();
}

void TranslationEdit::mousePressEvent(QMouseEvent* event)
{
    m_pressValid = false;
    m_pressPos = event->pos();
    if (m_wordSelection && event->button() == Qt::LeftButton) {
        const QTextCursor hitCursor = cursorForPosition(event->pos());
        const int position = hitCursor.position();
        // Fuzzy hits snap blank clicks (below or past the text) to the end of
        // the document, so require an exact hit on an actual character.
        const QPointF docPos(event->pos().x() + horizontalScrollBar()->value(),
                             event->pos().y() + verticalScrollBar()->value());
        const int exactPosition = document()->documentLayout()->hitTest(
            docPos, Qt::ExactHit);
        const bool onCharacter = exactPosition != -1;

        int charPosition = -1;
        if (onCharacter) {
            // The insertion point lands before the clicked character on
            // left-half clicks only; pick the character under the point.
            const qreal boundaryX = cursorRect(hitCursor).center().x();
            const bool beforeBoundary = event->pos().x() < boundaryX;
            charPosition = beforeBoundary ? position - 1 : position;
        }
        const TextUtils::WordSpan span = onCharacter && charPosition >= 0
            ? TextUtils::wordSpanAt(toPlainText(), charPosition)
            : TextUtils::WordSpan{};
        if (span.isValid()) {
            QTextCursor cursor(document());
            cursor.setPosition(span.start);
            cursor.setPosition(span.end, QTextCursor::KeepAnchor);
            m_wordCursor = cursor;

            QTextEdit::ExtraSelection selection;
            selection.cursor = cursor;
            QPalette pal = palette();
            selection.format.setBackground(pal.color(QPalette::Window));
            selection.format.setForeground(pal.color(QPalette::Link));
            selection.format.setFontUnderline(true);
            setExtraSelections({selection});
            m_pressValid = true;
        } else {
            clearHighlight();
        }
    }
    QTextEdit::mousePressEvent(event);
}

void TranslationEdit::mouseReleaseEvent(QMouseEvent* event)
{
    if (m_pressValid && event->button() == Qt::LeftButton
        && (event->pos() - m_pressPos).manhattanLength()
            <= QApplication::startDragDistance()) {
        m_pressValid = false;
        const QTextCursor cursor = m_wordCursor;
        const QString word = cursor.selectedText().trimmed();
        if (!word.isEmpty()) {
            emit wordRequested(word, cursor.selectionStart(), cursor.selectionEnd(),
                               event->globalPosition().toPoint());
        }
    } else {
        m_pressValid = false;
    }
    QTextEdit::mouseReleaseEvent(event);
}

bool TranslationEdit::replaceWordAt(int start, int length, const QString& replacement)
{
    if (start < 0 || length <= 0 || start + length > toPlainText().size())
        return false;

    QTextCursor target(document());
    target.setPosition(start);
    target.setPosition(start + length, QTextCursor::KeepAnchor);
    target.insertText(replacement);
    clearHighlight();
    return true;
}
