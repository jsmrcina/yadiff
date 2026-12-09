#include "CodeView.h"

#include "ReviewStyle.h"
#include "Settings.h"
#include "Syntax.h"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QTextBrowser>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QContextMenuEvent>
#include <QDateTime>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScrollBar>
#include <QTextBlock>
#include <QToolTip>

#include <cmath>
#include <functional>

namespace {
constexpr int kPad = 6;
constexpr int kMarkerWidth = 16;
constexpr QChar kPadChar = QChar(0x2028); // line separator: an extra visual line inside one block
// Each block records which row it came from in a block-format property (userState()
// can't be used: the syntax highlighter owns it). Real rows store their row index
// (>= 0); blocks the user creates while editing have no property.
constexpr int kRowProperty = QTextFormat::UserProperty + 1;
constexpr int kFillerState = -2;
constexpr int kFoldState = -3;
constexpr int kNewState = -1;
constexpr int kCommentState = -4;

int rowState(const QTextBlock &b)
{
    const QVariant v = b.blockFormat().property(kRowProperty);
    return v.isValid() ? v.toInt() : kNewState;
}
} // namespace

class CodeView::Gutter : public QWidget
{
public:
    explicit Gutter(CodeView *view) : QWidget(view), m_view(view) {}
    QSize sizeHint() const override { return {m_view->gutterWidth(), 0}; }

protected:
    void paintEvent(QPaintEvent *e) override { m_view->paintGutter(e); }
    bool event(QEvent *e) override { return m_view->gutterEvent(e) || QWidget::event(e); }
    void mousePressEvent(QMouseEvent *e) override
    {
        const int row = m_view->rowAt(QPoint(0, int(e->position().y())));
        if (row < 0 || row >= m_view->rows().size())
            return;
        if (e->position().x() < m_view->blameWidth()) {
            if (const BlameLine *b = m_view->blameFor(row); b && !b->hash.isEmpty())
                emit m_view->blameClicked(b->hash);
            return;
        }
        if (m_view->rows()[row].fold)
            emit m_view->foldClicked(row);
        else if (m_view->rows()[row].comment)
            emit m_view->commentToggled(m_view->rows()[row].threadId);
    }
    void mouseDoubleClickEvent(QMouseEvent *e) override
    {
        const int row = m_view->rowAt(QPoint(0, int(e->position().y())));
        if (row >= 0 && row < m_view->rows().size() && m_view->rows()[row].moved)
            emit m_view->moveJumpRequested(row);
    }
    void contextMenuEvent(QContextMenuEvent *e) override
    {
        emit m_view->contextMenuRequested(m_view->rowAt(QPoint(0, e->pos().y())), e->globalPos());
    }

private:
    CodeView *m_view;
};

CodeView::CodeView(Numbers numbers, QWidget *parent) : QPlainTextEdit(parent), m_numbers(numbers)
{
    m_gutter = new Gutter(this);
    setReadOnly(true);
    setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    setLineWrapMode(QPlainTextEdit::NoWrap);
    setWordWrapMode(QTextOption::NoWrap);
    setUndoRedoEnabled(false);
    setFrameShape(QFrame::NoFrame);
    viewport()->setMouseTracking(true);
    connect(this, &QPlainTextEdit::updateRequest, this, [this](const QRect &rect, int dy) {
        if (dy)
            m_gutter->scroll(0, dy);
        else
            m_gutter->update(0, rect.y(), m_gutter->width(), rect.height());
        if (!m_commentWidgets.isEmpty())
            layoutCommentWidgets(); // keep comment overlays on their rows while scrolling
    });
    connect(document(), &QTextDocument::contentsChanged, this, [this] {
        if (m_editing && !m_rebuildingAfterEdit)
            rebuildRowsAfterEdit();
    });
    connect(document(), &QTextDocument::modificationChanged, this, [this](bool m) {
        if (m_editing)
            emit modifiedChanged(m);
    });
    updateGutterWidth();
}

int CodeView::maxLineNumber() const
{
    int m = 0;
    for (const Row &r : m_rows)
        m = std::max({m, r.oldNo, r.newNo});
    return m;
}

int CodeView::gutterWidth() const
{
    const int digits = std::max(3, int(QString::number(maxLineNumber()).size()));
    const int numberWidth = fontMetrics().horizontalAdvance(u'9') * digits;
    const int columns = !m_lineNumbers ? 0 : m_numbers == Numbers::Both ? 2 : 1;
    return blameWidth() + kPad + columns * (numberWidth + kPad) + kMarkerWidth + 2;
}

void CodeView::updateGutterWidth()
{
    setViewportMargins(gutterWidth(), 0, 0, 0);
    const QRect cr = contentsRect();
    m_gutter->setGeometry(QRect(cr.left(), cr.top(), gutterWidth(), cr.height()));
    m_gutter->update();
}

void CodeView::resizeEvent(QResizeEvent *event)
{
    QPlainTextEdit::resizeEvent(event);
    const QRect cr = contentsRect();
    m_gutter->setGeometry(QRect(cr.left(), cr.top(), gutterWidth(), cr.height()));
    layoutCommentWidgets();
}

QColor CodeView::rowColor(const Row &r) const
{
    if (r.filler)
        return {};
    if (r.fold)
        return m_pal.fold;
    if (r.comment)
        return {}; // the thread's card is drawn over it
    // Moved lines keep the colour of the side they're on (taken away, or put in); the
    // move colour marks them with a frame, a label and an edge (see paintEvent).
    if (r.unimportant && !r.moved)
        return m_pal.unimportant;
    switch (r.kind) {
    case LineKind::Added: return m_pal.added;
    case LineKind::Removed: return m_pal.removed;
    case LineKind::Equal: break;
    }
    return {};
}

void CodeView::applyTextOptions()
{
    QTextOption opt = document()->defaultTextOption();
    QTextOption::Flags flags = opt.flags();
    flags.setFlag(QTextOption::ShowTabsAndSpaces, m_showWhitespace);
    opt.setFlags(flags);
    opt.setWrapMode(m_wrap ? QTextOption::WrapAnywhere : QTextOption::NoWrap);
    document()->setDefaultTextOption(opt);
}

void CodeView::setRows(const QVector<Row> &rows, const ViewPalette &palette, const QFont &font, int tabWidth)
{
    if (m_editing)
        setEditing(false);
    clearCommentWidgets();
    m_rows = rows;
    m_pal = palette;
    m_padding.fill(0, rows.size());
    m_currentFirst = m_currentLast = -1;

    setFont(font);
    m_gutter->setFont(font);
    setTabStopDistance(fontMetrics().horizontalAdvance(u' ') * tabWidth);

    QStringList texts;
    texts.reserve(rows.size());
    for (const Row &r : rows)
        texts << r.text;

    Syntax::suspend(m_highlighter);
    // Rebuild the document with explicitly empty formats. setPlainText() would insert
    // the new text using the text cursor's current character format, so a cursor
    // left inside a highlighted word painted every line of the next file.
    setTextCursor(QTextCursor(document()));
    setCurrentCharFormat(QTextCharFormat());
    document()->clear();
    {
        QTextCursor init(document());
        init.setBlockFormat(QTextBlockFormat());
        init.setBlockCharFormat(QTextCharFormat());
        init.insertText(texts.join(u'\n'), QTextCharFormat());
    }
    setTextCursor(QTextCursor(document()));

    QTextCursor c(document());
    c.beginEditBlock();
    QTextBlock b = document()->firstBlock();
    for (int i = 0; i < m_rows.size() && b.isValid(); ++i, b = b.next()) {
        const Row &r = m_rows[i];
        QBrush bg;
        if (r.filler)
            bg = m_pal.filler;
        else if (const QColor col = rowColor(r); col.isValid())
            bg = col;
        c.setPosition(b.position());
        QTextBlockFormat f;
        if (bg.style() != Qt::NoBrush)
            f.setBackground(bg);
        f.setProperty(kRowProperty, r.filler ? kFillerState : r.fold ? kFoldState : r.comment ? kCommentState : i);
        if (r.fold || r.comment || r.filler)
            f.setProperty(Syntax::kPlainBlockProperty, true);
        c.setBlockFormat(f);
        if (r.fold || (r.comment && r.commentDone && !r.commentExpanded)) {
            QTextCharFormat cf;
            cf.setForeground(m_pal.gutterText);
            cf.setFontItalic(r.fold);
            c.setPosition(b.position());
            c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
            c.mergeCharFormat(cf);
        }
        if (!r.highlights.isEmpty()) {
            QTextCharFormat cf;
            cf.setBackground(r.kind == LineKind::Added ? m_pal.addedEmph : m_pal.removedEmph);
            for (const Span &s : r.highlights) {
                c.setPosition(b.position() + s.start);
                c.setPosition(b.position() + s.start + s.length, QTextCursor::KeepAnchor);
                c.mergeCharFormat(cf);
            }
        }
    }
    c.endEditBlock();
    applyTextOptions();
    Syntax::resume(m_highlighter, document());
    document()->setModified(false);

    m_gutter->setPalette(this->palette());
    updateGutterWidth();
    m_searchSelections.clear();
    m_wordSelections.clear();
    setExtraSelections({});
    for (int i = 0; i < m_rows.size(); ++i)
        if (m_rows[i].comment)
            m_commentWidgets.insert(i, makeCommentWidget(i));
    verticalScrollBar()->setValue(0);
    horizontalScrollBar()->setValue(0);
}

void CodeView::setSyntax(const QString &language, bool darkTheme)
{
    if (language == m_language && darkTheme == m_dark && m_themeGeneration == Syntax::themeGeneration()
        && (m_highlighter || language.isEmpty()))
        return;
    m_themeGeneration = Syntax::themeGeneration();
    m_language = language;
    m_dark = darkTheme;
    m_highlighter = Syntax::apply(m_highlighter, document(), language, darkTheme);
}

void CodeView::setShowWhitespace(bool on)
{
    m_showWhitespace = on;
    applyTextOptions();
}

void CodeView::setWordWrap(bool on)
{
    m_wrap = on;
    setLineWrapMode(on ? QPlainTextEdit::WidgetWidth : QPlainTextEdit::NoWrap);
    setWordWrapMode(on ? QTextOption::WrapAnywhere : QTextOption::NoWrap);
    applyTextOptions();
    if (!on)
        setWrapPadding({});
}

QString CodeView::stripPadding(const QString &s)
{
    qsizetype n = s.size();
    while (n > 0 && s.at(n - 1) == kPadChar)
        --n;
    return s.left(n);
}

int CodeView::naturalLineCount(int row) const
{
    const QTextBlock b = document()->findBlockByNumber(row);
    if (!b.isValid())
        return 1;
    document()->documentLayout()->blockBoundingRect(b); // forces the block's layout
    const int lines = b.layout() ? b.layout()->lineCount() : 1;
    return std::max(1, lines - m_padding.value(row, 0));
}

void CodeView::setWrapPadding(const QVector<int> &extraLines)
{
    if (m_editing)
        return;
    QTextCursor c(document());
    bool changed = false;
    for (int row = 0; row < m_rows.size(); ++row) {
        const int want = extraLines.value(row, 0);
        const int have = m_padding.value(row, 0);
        if (want == have)
            continue;
        if (!changed) {
            c.beginEditBlock();
            changed = true;
        }
        const QTextBlock b = document()->findBlockByNumber(row);
        c.setPosition(b.position() + b.length() - 1);
        if (have > 0) {
            c.setPosition(b.position() + b.length() - 1 - have, QTextCursor::KeepAnchor);
            c.removeSelectedText();
        }
        if (want > 0)
            c.insertText(QString(want, kPadChar), QTextCharFormat());
        m_padding[row] = want;
    }
    if (changed) {
        c.endEditBlock();
        document()->setModified(false);
    }
}

void CodeView::setSearchHits(const QVector<ViewHit> &hits, int current)
{
    QList<QTextEdit::ExtraSelection> sels;
    sels.reserve(hits.size());
    for (int i = 0; i < hits.size(); ++i) {
        const QTextBlock b = document()->findBlockByNumber(hits[i].row);
        if (!b.isValid())
            continue;
        QTextEdit::ExtraSelection s;
        s.cursor = QTextCursor(document());
        s.cursor.setPosition(b.position() + hits[i].start);
        s.cursor.setPosition(b.position() + hits[i].start + hits[i].length, QTextCursor::KeepAnchor);
        s.format.setBackground(i == current ? m_pal.currentMatch : m_pal.match);
        s.format.setForeground(Qt::black);
        sels << s;
    }
    m_searchSelections = sels;
    updateExtraSelections();
}

void CodeView::setEditing(bool on)
{
    if (on == m_editing)
        return;
    if (on) {
        setWrapPadding({});
        m_editing = true;
        setReadOnly(false);
        setTextInteractionFlags(Qt::TextEditorInteraction);
        setUndoRedoEnabled(true);
        document()->clearUndoRedoStacks();
        document()->setModified(false);
        viewport()->setCursor(Qt::IBeamCursor);
    } else {
        m_editing = false;
        setReadOnly(true);
        setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        setUndoRedoEnabled(false);
    }
}

bool CodeView::isModified() const
{
    return m_editing && document()->isModified();
}

QStringList CodeView::editedLines() const
{
    QStringList out;
    for (QTextBlock b = document()->firstBlock(); b.isValid(); b = b.next()) {
        const QString text = stripPadding(b.text());
        const int state = rowState(b);
        if (state == kCommentState || ((state == kFillerState || state == kFoldState) && text.isEmpty()))
            continue;
        out << text;
    }
    return out;
}

void CodeView::rebuildRowsAfterEdit()
{
    // Keep the gutter in step with what the user typed: original rows keep their
    // look, new lines show as additions, and numbers count the real lines.
    m_rebuildingAfterEdit = true;
    const QVector<Row> original = m_rows;
    QVector<Row> rows;
    int newNo = 0;
    for (QTextBlock b = document()->firstBlock(); b.isValid(); b = b.next()) {
        const int state = rowState(b);
        const bool emptyFiller = state == kCommentState
                              || ((state == kFillerState || state == kFoldState) && stripPadding(b.text()).isEmpty());
        Row r;
        if (emptyFiller) {
            r.filler = true;
        } else {
            if (b.blockFormat().boolProperty(Syntax::kPlainBlockProperty)) {
                // Typed into a former filler row: it is code now, so highlight it.
                QTextCursor bc(b);
                QTextBlockFormat f = b.blockFormat();
                f.clearProperty(Syntax::kPlainBlockProperty);
                f.clearProperty(kRowProperty);
                f.clearBackground();
                bc.setBlockFormat(f);
            }
            if (state >= 0 && state < original.size())
                r = original[state];
            else
                r.kind = LineKind::Added;
            r.filler = false;
            r.fold = false;
            r.newNo = ++newNo;
            r.text = b.text();
        }
        rows << r;
    }
    m_rows = rows;
    // Thread cards follow their rows as lines are added or removed above them.
    if (!m_commentWidgets.isEmpty()) {
        QVector<int> commentRows;
        int i = 0;
        for (QTextBlock b = document()->firstBlock(); b.isValid(); b = b.next(), ++i)
            if (rowState(b) == kCommentState)
                commentRows << i;
        QList<int> keys = m_commentWidgets.keys();
        std::sort(keys.begin(), keys.end());
        if (keys.size() == commentRows.size()) {
            QHash<int, CommentWidget *> moved;
            for (int k = 0; k < keys.size(); ++k)
                moved.insert(commentRows[k], m_commentWidgets.value(keys[k]));
            m_commentWidgets = moved;
        } else {
            clearCommentWidgets(); // one was deleted with the text around it
        }
        layoutCommentWidgets();
    }
    m_rebuildingAfterEdit = false;
    m_gutter->update();
}

void CodeView::setCurrentRange(int first, int last)
{
    m_currentFirst = first;
    m_currentLast = last;
    m_gutter->update();
}

void CodeView::scrollToRow(int row)
{
    const QTextBlock b = document()->findBlockByNumber(std::max(0, row));
    if (!b.isValid())
        return;
    if (!m_editing)
        setTextCursor(QTextCursor(b));
    const int lineHeight = std::max(1, fontMetrics().lineSpacing());
    const int visible = viewport()->height() / lineHeight;
    // With wrapping the scrollbar counts visual lines, not rows.
    verticalScrollBar()->setValue(std::max(0, b.firstLineNumber() - visible / 3));
}

void CodeView::selectRow(int row)
{
    const QTextBlock b = document()->findBlockByNumber(row);
    if (!b.isValid())
        return;
    QTextCursor c(b);
    c.setPosition(b.position() + stripPadding(b.text()).size(), QTextCursor::KeepAnchor);
    setTextCursor(c);
}

int CodeView::topRow() const
{
    return firstVisibleBlock().blockNumber();
}

int CodeView::rowAt(const QPoint &viewportPos) const
{
    QTextBlock block = firstVisibleBlock();
    qreal top = blockBoundingGeometry(block).translated(contentOffset()).top();
    while (block.isValid()) {
        const qreal bottom = top + blockBoundingRect(block).height();
        if (viewportPos.y() >= top && viewportPos.y() < bottom)
            return block.blockNumber();
        top = bottom;
        block = block.next();
    }
    return -1;
}

void CodeView::paintGutter(QPaintEvent *event)
{
    QPainter p(m_gutter);
    p.fillRect(event->rect(), m_pal.gutterBg);

    const QFontMetrics fm(font());
    const int digits = std::max(3, int(QString::number(maxLineNumber()).size()));
    const int numberWidth = fm.horizontalAdvance(u'9') * digits;
    const int w = m_gutter->width();
    const int lineH = fm.lineSpacing();

    QTextBlock block = firstVisibleBlock();
    int top = qRound(blockBoundingGeometry(block).translated(contentOffset()).top());
    while (block.isValid() && top <= event->rect().bottom()) {
        const int h = qRound(blockBoundingRect(block).height());
        const int row = block.blockNumber();
        if (row < m_rows.size()) {
            const Row &r = m_rows[row];
            const int blameW = blameWidth(); // the blame column keeps the gutter background
            const QRect rowRect(blameW, top, w - blameW, h);
            const int textH = std::min(h, lineH); // numbers sit on the first visual line
            if (r.filler)
                p.fillRect(rowRect, m_pal.filler);
            else if (const QColor col = rowColor(r); col.isValid())
                p.fillRect(rowRect, col);

            if (const int bw = blameW; bw > 0) {
                const BlameLine *b = blameFor(row);
                const BlameLine *prev = row > 0 ? blameFor(row - 1) : nullptr;
                if (b && !r.filler && !r.comment && !r.fold) {
                    // Newer commits get a stronger tint.
                    double age = 0.5;
                    if (m_blameNewest > m_blameOldest && b->time > 0)
                        age = double(b->time - m_blameOldest) / double(m_blameNewest - m_blameOldest);
                    QColor tint = m_pal.current;
                    tint.setAlphaF(float(b->hash.isEmpty() ? 0.35 : 0.06 + 0.24 * age));
                    p.fillRect(QRect(0, top, bw - 2, h), tint);
                    const bool sameAsAbove = prev && prev->hash == b->hash && !m_rows[row - 1].filler
                                             && m_rows[row - 1].kind == r.kind;
                    if (!sameAsAbove) {
                        QString label;
                        if (b->hash.isEmpty())
                            label = tr("not committed yet");
                        else
                            label = QStringLiteral("%1 %2 %3")
                                        .arg(b->hash.left(7), QDateTime::fromSecsSinceEpoch(b->time).toString(QStringLiteral("yyyy-MM-dd")),
                                             b->author);
                        p.setPen(m_pal.gutterText);
                        p.drawText(QRect(4, top, bw - 8, textH), Qt::AlignLeft | Qt::AlignVCenter,
                                   fm.elidedText(label, Qt::ElideRight, bw - 8));
                    }
                }
                p.translate(bw, 0);
            }
            p.setPen(m_pal.gutterText);
            if (r.fold) {
                p.drawText(QRect(0, top, w, textH), Qt::AlignCenter, QStringLiteral("⋯"));
            } else if (r.comment) {
                // Click the arrow (or the summary line) to open or close the thread.
                p.drawText(QRect(0, top, w - 4, textH), Qt::AlignRight | Qt::AlignVCenter,
                           r.commentExpanded ? QStringLiteral("\u25BE") : QStringLiteral("\u25B8"));
            } else {
                int x = kPad;
                auto drawNumber = [&](int n) {
                    if (n > 0)
                        p.drawText(QRect(x, top, numberWidth, textH), Qt::AlignRight | Qt::AlignVCenter, QString::number(n));
                    x += numberWidth + kPad;
                };
                if (m_lineNumbers && m_numbers != Numbers::New)
                    drawNumber(r.oldNo);
                if (m_lineNumbers && m_numbers != Numbers::Old)
                    drawNumber(r.newNo);

                QString marker;
                if (r.anchored)
                    marker = QStringLiteral("\u2194"); // ↔ aligned by hand
                else if (r.unimportant)
                    marker = QStringLiteral("\u00B7"); // · ignored difference
                else if (r.moved)
                    marker = QStringLiteral("⇄"); // ⇄
                else if (r.kind == LineKind::Added)
                    marker = QStringLiteral("+");
                else if (r.kind == LineKind::Removed)
                    marker = QStringLiteral("−"); // −
                if (!marker.isEmpty()) {
                    if (r.moved)
                        p.setPen(m_pal.movedEmph);
                    p.drawText(QRect(x, top, kMarkerWidth, textH), Qt::AlignCenter, marker);
                }
            }

            if (row >= m_currentFirst && row <= m_currentLast)
                p.fillRect(QRect(0, top, 3, h), m_pal.current);
            p.resetTransform();
        }
        block = block.next();
        top += h;
    }
    p.setPen(m_pal.gutterText);
    p.drawLine(w - 1, event->rect().top(), w - 1, event->rect().bottom());
    if (m_editing) {
        // A coloured edge shows this side is being edited.
        p.fillRect(QRect(w - 3, event->rect().top(), 3, event->rect().height()), m_pal.current);
    }
}

void CodeView::paintEvent(QPaintEvent *event)
{
    QPlainTextEdit::paintEvent(event);

    // Mark moved blocks with dashed borders, an edge and a label so they read as one unit.
    QPainter p(viewport());
    QPen pen(m_pal.movedEmph, 1, Qt::DashLine);
    const int w = viewport()->width();
    const int lineH = fontMetrics().lineSpacing();
    QTextBlock block = firstVisibleBlock();
    int top = qRound(blockBoundingGeometry(block).translated(contentOffset()).top());
    QFont labelFont = font();
    labelFont.setPointSizeF(std::max(6.0, labelFont.pointSizeF() * 0.85));
    const QFontMetrics lfm(labelFont);
    while (block.isValid() && top <= event->rect().bottom()) {
        const int h = qRound(blockBoundingRect(block).height());
        const int row = block.blockNumber();
        if (row < m_rows.size() && m_rows[row].moved) {
            const Row &r = m_rows[row];
            p.fillRect(QRect(0, top, 3, h), m_pal.movedEmph);
            p.setPen(pen);
            if (r.moveStart)
                p.drawLine(0, top, w, top);
            if (r.moveEnd)
                p.drawLine(0, top + h - 1, w, top + h - 1);
            if (r.moveStart && !r.moveLabel.isEmpty()) {
                const int lw = lfm.horizontalAdvance(r.moveLabel) + 12;
                const QRect box(w - lw - 6, top + 1, lw, std::min(h, lineH) - 2);
                p.setPen(Qt::NoPen);
                p.setBrush(m_pal.movedEmph);
                p.drawRoundedRect(box, 4, 4);
                p.setPen(m_pal.movedEmph.lightness() > 128 ? Qt::black : Qt::white);
                p.setFont(labelFont);
                p.drawText(box, Qt::AlignCenter, r.moveLabel);
                p.setBrush(Qt::NoBrush);
            }
        }
        block = block.next();
        top += h;
    }
}

bool CodeView::viewportEvent(QEvent *event)
{
    if (event->type() == QEvent::ToolTip) {
        auto *he = static_cast<QHelpEvent *>(event);
        const int row = rowAt(he->pos());
        if (row >= 0 && row < m_rows.size() && !m_rows[row].tooltip.isEmpty())
            QToolTip::showText(he->globalPos(), m_rows[row].tooltip, viewport());
        else
            QToolTip::hideText();
        return true;
    }
    return QPlainTextEdit::viewportEvent(event);
}

bool CodeView::gutterEvent(QEvent *event)
{
    if (event->type() != QEvent::ToolTip)
        return false;
    auto *he = static_cast<QHelpEvent *>(event);
    const int row = rowAt(QPoint(0, he->pos().y()));
    if (he->pos().x() < blameWidth()) {
        if (const BlameLine *b = blameFor(row)) {
            const QString text = b->hash.isEmpty()
                                     ? tr("Not committed yet")
                                     : tr("%1\n%2, %3\n%4\n\nClick to open this commit")
                                           .arg(b->hash.left(12), b->author,
                                                QDateTime::fromSecsSinceEpoch(b->time).toString(QStringLiteral("yyyy-MM-dd HH:mm")),
                                                b->summary);
            QToolTip::showText(he->globalPos(), text, m_gutter);
            return true;
        }
    }
    if (row >= 0 && row < m_rows.size() && !m_rows[row].tooltip.isEmpty())
        QToolTip::showText(he->globalPos(), m_rows[row].tooltip, m_gutter);
    else
        QToolTip::hideText();
    return true;
}

void CodeView::mousePressEvent(QMouseEvent *event)
{
    const int row = rowAt(event->position().toPoint());
    if (event->button() == Qt::LeftButton && row >= 0 && row < m_rows.size() && m_rows[row].fold) {
        emit foldClicked(row);
        event->accept();
        return;
    }
    if (event->button() == Qt::LeftButton && row >= 0 && row < m_rows.size() && m_rows[row].comment) {
        emit commentToggled(m_rows[row].threadId);
        event->accept();
        return;
    }
    QPlainTextEdit::mousePressEvent(event);
    if (event->button() == Qt::LeftButton)
        emit rowChosen(cursorRow());
}

void CodeView::keyPressEvent(QKeyEvent *event)
{
    const int before = cursorRow();
    QPlainTextEdit::keyPressEvent(event);
    if (cursorRow() != before)
        emit rowChosen(cursorRow());
}

void CodeView::mouseMoveEvent(QMouseEvent *event)
{
    const int row = rowAt(event->position().toPoint());
    const bool overFold = row >= 0 && row < m_rows.size() && (m_rows[row].fold || m_rows[row].comment);
    viewport()->setCursor(overFold ? Qt::PointingHandCursor : Qt::IBeamCursor);
    QPlainTextEdit::mouseMoveEvent(event);
}

void CodeView::mouseDoubleClickEvent(QMouseEvent *event)
{
    const int row = rowAt(event->position().toPoint());
    if (!m_editing && row >= 0 && row < m_rows.size() && m_rows[row].moved) {
        emit moveJumpRequested(row);
        event->accept();
        return;
    }
    QPlainTextEdit::mouseDoubleClickEvent(event);
}

void CodeView::contextMenuEvent(QContextMenuEvent *event)
{
    // QAbstractScrollArea forwards the viewport's event, so pos() is viewport-relative.
    emit contextMenuRequested(rowAt(event->pos()), event->globalPos());
}

// ---- Review comment overlays ---------------------------------------------

namespace {
// Forwards wheel scrolling over a comment to the code view underneath.
class WheelForwarder : public QObject
{
public:
    WheelForwarder(QObject *parent, QWidget *target) : QObject(parent), m_target(target) {}
    bool eventFilter(QObject *, QEvent *e) override
    {
        if (e->type() != QEvent::Wheel)
            return false;
        QApplication::sendEvent(m_target, e);
        return true;
    }

private:
    QWidget *m_target;
};

// Ctrl+Enter and Esc in a comment editor, ahead of the window's shortcuts.
class ComposeKeys : public QObject
{
public:
    ComposeKeys(QObject *parent, std::function<void()> submit, std::function<void()> cancel)
        : QObject(parent), m_submit(std::move(submit)), m_cancel(std::move(cancel))
    {
    }
    bool eventFilter(QObject *, QEvent *e) override
    {
        if (e->type() != QEvent::ShortcutOverride && e->type() != QEvent::KeyPress)
            return false;
        auto *ke = static_cast<QKeyEvent *>(e);
        const bool enter = (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) && (ke->modifiers() & Qt::ControlModifier);
        const bool esc = ke->key() == Qt::Key_Escape && ke->modifiers() == Qt::NoModifier;
        if (!enter && !esc)
            return false;
        if (e->type() == QEvent::ShortcutOverride) {
            e->accept(); // ours, not a window shortcut's
            return true;
        }
        (enter ? m_submit : m_cancel)();
        return true;
    }

private:
    std::function<void()> m_submit, m_cancel;
};
} // namespace

// A review thread over its row, drawn as a card with its status's colour down the left
// edge. Collapsed: one line (avatar, author, status, counts, the gist); click it to open.
// Expanded: the thread as rich text and, while it is being replied to (or for a new
// thread, alone), an editor with the post and cancel buttons.
class CommentWidget : public QWidget
{
public:
    CommentWidget(QWidget *parent, const ViewPalette &pal, const QColor &accent, bool collapsed)
        : QWidget(parent), m_pal(pal), m_accent(accent), m_collapsed(collapsed)
    {
        if (collapsed)
            setCursor(Qt::PointingHandCursor);
    }
    QTextBrowser *browser = nullptr;
    QPlainTextEdit *editor = nullptr;
    QWidget *buttons = nullptr;
    QWidget *summary = nullptr;
    std::function<void()> clicked;

    static constexpr int kSpacing = 6;
    static constexpr int kGap = 4;     // between the card and the code above and below it
    static constexpr int kAccent = 4;  // the status edge
    static constexpr int kPadH = 12;
    int padV() const { return m_collapsed ? 4 : 8; }
    QMargins contentMargins() const
    {
        return QMargins(kAccent + kPadH, kGap + padV(), kPadH, kGap + padV());
    }
    int heightFor(int width) const
    {
        const QMargins m = contentMargins();
        const int inner = std::max(100, width - m.left() - m.right());
        // The thread is as tall as its text; what the row has over goes below everything.
        int h = 0;
        if (summary)
            h += summary->sizeHint().height();
        if (browser) {
            browser->document()->setTextWidth(inner);
            browser->setFixedHeight(int(std::ceil(browser->document()->size().height())) + 2);
            h += browser->height();
        }
        if (editor)
            h += (browser ? kSpacing : 0) + editor->height() + kSpacing + buttons->sizeHint().height();
        return h + m.top() + m.bottom();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF card = QRectF(rect()).adjusted(0.5, kGap + 0.5, -0.5, -kGap - 0.5);
        QPainterPath path;
        path.addRoundedRect(card, 6, 6);
        p.fillPath(path, m_pal.card);
        // The status edge, clipped to the card's rounded corners.
        p.save();
        p.setClipPath(path);
        p.fillRect(QRectF(card.left(), card.top(), kAccent, card.height()), m_accent);
        p.restore();
        p.setPen(QPen(m_pal.cardBorder, 1));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (e->button() == Qt::LeftButton && clicked) {
            clicked();
            return;
        }
        QWidget::mousePressEvent(e);
    }

private:
    ViewPalette m_pal;
    QColor m_accent;
    bool m_collapsed;
};

void CodeView::clearCommentWidgets()
{
    // Later, not now: this runs from a card's own click (open, collapse), and the widget
    // handling that click must outlive it. Taken off the view at once, so it's gone from it.
    for (CommentWidget *w : std::as_const(m_commentWidgets)) {
        w->hide();
        w->setParent(nullptr);
        w->deleteLater();
    }
    m_commentWidgets.clear();
}

CommentWidget *CodeView::makeCommentWidget(int row)
{
    const Row &r = m_rows[row];
    const qint64 thread = r.threadId;
    const bool collapsed = !r.commentExpanded;
    QColor accent = ReviewStyle::statusColor(r.commentStatus, m_pal.dark);
    if (r.compose && r.commentHtml.isEmpty())
        accent = m_pal.current; // a new comment being written
    auto *w = new CommentWidget(viewport(), m_pal, accent, collapsed);
    w->setFont(QApplication::font()); // prose and buttons; the editor below keeps the code font
    w->installEventFilter(new WheelForwarder(w, viewport()));
    w->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(w, &QWidget::customContextMenuRequested, this,
            [this, w, row](const QPoint &pos) { emit contextMenuRequested(row, w->mapToGlobal(pos)); });
    auto *layout = new QVBoxLayout(w);
    layout->setContentsMargins(w->contentMargins());
    layout->setSpacing(CommentWidget::kSpacing);

    if (collapsed) {
        auto *line = new QWidget(w);
        w->summary = line;
        auto *hl = new QHBoxLayout(line);
        hl->setContentsMargins(0, 0, 0, 0);
        hl->setSpacing(8);
        auto *face = new QLabel(line);
        const int size = std::max(16, QFontMetrics(QApplication::font()).height() + 2);
        QImage img = ReviewStyle::avatar(r.commentAuthor, size * 2);
        img.setDevicePixelRatio(2.0);
        face->setPixmap(QPixmap::fromImage(img));
        face->setFixedSize(size, size);
        hl->addWidget(face);
        auto *text = new QLabel(line);
        text->setTextFormat(Qt::RichText);
        text->setText(r.commentSummaryHtml);
        text->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred); // clipped, never wider than the card
        text->setMinimumHeight(size);
        hl->addWidget(text, 1);
        layout->addWidget(line);
        w->setToolTip(r.tooltip);
        w->clicked = [this, thread] { emit commentToggled(thread); };
        w->show();
        return w;
    }

    if (!r.commentHtml.isEmpty()) {
        auto *b = new ReviewBrowser(w);
        w->browser = b;
        b->setFrameShape(QFrame::NoFrame);
        b->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        b->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        b->setOpenLinks(false);
        b->setContextMenuPolicy(Qt::CustomContextMenu);
        b->document()->setDocumentMargin(0);
        b->viewport()->setAutoFillBackground(false);
        b->setStyleSheet(QStringLiteral("QTextBrowser { background: transparent; }"));
        b->setHtml(r.commentHtml);
        b->tips = r.commentTips;
        ReviewStyle::plainLinks(b->document());
        connect(b, &QTextBrowser::anchorClicked, this, [this, thread](const QUrl &url) {
            if (url.scheme() != QLatin1String("yadiff"))
                QDesktopServices::openUrl(url);
            else if (url.path() == QLatin1String("collapse"))
                emit commentToggled(thread); // the thread's collapse link
            else
                emit commentAction(thread, url.path());
        });
        connect(b, &QWidget::customContextMenuRequested, this, [this, b, row](const QPoint &pos) {
            emit contextMenuRequested(row, b->mapToGlobal(pos));
        });
        b->viewport()->installEventFilter(new WheelForwarder(b, viewport()));
        layout->addWidget(b);
    }

    if (r.compose) {
        auto *e = new QPlainTextEdit(w);
        w->editor = e;
        e->setFont(font());
        e->setTabChangesFocus(true);
        e->setPlaceholderText(tr("Write a comment in Markdown. Ctrl+Enter posts, Esc cancels."));
        e->setPlainText(r.composeText);
        QTextCursor c = e->textCursor();
        c.setPosition(std::clamp(r.composeCursor, 0, int(r.composeText.size())));
        e->setTextCursor(c);
        e->setFixedHeight(e->fontMetrics().lineSpacing() * 5 + 2 * e->frameWidth() + 8);
        e->setReadOnly(r.composeBusy);
        layout->addWidget(e);

        auto *bar = new QWidget(w);
        w->buttons = bar;
        auto *bl = new QHBoxLayout(bar);
        bl->setContentsMargins(0, 0, 0, 0);
        auto *label = new QLabel(r.composeBusy ? tr("Posting…") : r.composeLabel, bar);
        label->setForegroundRole(QPalette::PlaceholderText);
        bl->addWidget(label, 1);
        auto *cancel = new QPushButton(tr("Cancel"), bar);
        auto *post = new QPushButton(r.composeAction.isEmpty() ? tr("Post") : r.composeAction, bar);
        post->setDefault(true);
        post->setToolTip(tr("Ctrl+Enter"));
        cancel->setToolTip(tr("Esc"));
        post->setEnabled(!r.composeBusy && !r.composeText.trimmed().isEmpty());
        cancel->setEnabled(!r.composeBusy);
        bl->addWidget(cancel);
        bl->addWidget(post);
        layout->addWidget(bar);

        const auto submit = [this, e, post, thread] {
            const QString text = e->toPlainText();
            if (e->isReadOnly() || text.trimmed().isEmpty())
                return;
            e->setReadOnly(true);
            post->setEnabled(false);
            emit composeSubmitted(thread, text);
        };
        connect(post, &QPushButton::clicked, this, submit);
        connect(cancel, &QPushButton::clicked, this, [this, thread] { emit composeCancelled(thread); });
        connect(e, &QPlainTextEdit::textChanged, this, [this, e, post, thread] {
            post->setEnabled(!e->isReadOnly() && !e->toPlainText().trimmed().isEmpty());
            emit composeEdited(thread, e->toPlainText(), e->textCursor().position());
        });
        connect(e, &QPlainTextEdit::cursorPositionChanged, this,
                [this, e, thread] { emit composeEdited(thread, e->toPlainText(), e->textCursor().position()); });
        e->installEventFilter(new ComposeKeys(e, submit, [this, thread] { emit composeCancelled(thread); }));
        if (r.composeFocus)
            QTimer::singleShot(0, e, [e] { e->setFocus(Qt::OtherFocusReason); });
    }
    layout->addStretch(1);
    w->show();
    return w;
}

bool CodeView::composerHasFocus() const
{
    const QWidget *f = QApplication::focusWidget();
    for (const CommentWidget *w : m_commentWidgets)
        if (w->editor && f == w->editor)
            return true;
    return false;
}

int CodeView::commentLinesNeeded(int row)
{
    CommentWidget *w = m_commentWidgets.value(row);
    if (!w)
        return 1;
    const int width = std::max(200, viewport()->width() - 8);
    const int height = w->heightFor(width);
    return std::max(1, int(std::ceil((height + 4.0) / std::max(1, fontMetrics().lineSpacing()))));
}

void CodeView::setRowLineCount(int row, int lines)
{
    const QTextBlock b = document()->findBlockByNumber(row);
    if (!b.isValid())
        return;
    const QString want(std::max(0, lines - 1), QChar(0x2028));
    if (b.text() == want)
        return;
    const bool modified = document()->isModified();
    QTextCursor c(b);
    c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
    c.insertText(want, QTextCharFormat());
    if (row < m_padding.size())
        m_padding[row] = 0;
    document()->setModified(modified);
    layoutCommentWidgets();
}

void CodeView::layoutCommentWidgets()
{
    const int width = std::max(200, viewport()->width() - 8);
    for (auto it = m_commentWidgets.constBegin(); it != m_commentWidgets.constEnd(); ++it) {
        const QTextBlock b = document()->findBlockByNumber(it.key());
        if (!b.isValid())
            continue;
        const QRectF r = blockBoundingGeometry(b).translated(contentOffset());
        CommentWidget *w = it.value();
        if (r.bottom() < 0 || r.top() > viewport()->height()) {
            w->hide();
            continue;
        }
        // Pinned to the left edge: scrolling the code sideways doesn't move comments.
        w->setGeometry(QRect(4, int(r.top()), width, std::max(1, int(r.height()))));
        w->show();
    }
}

// ---- Word highlight, line numbers, copying ---------------------------------

void CodeView::updateExtraSelections()
{
    // Search hits drawn last so they stay visible on top of a highlighted word.
    setExtraSelections(m_wordSelections + m_searchSelections);
}

void CodeView::setWordHighlight(const QString &word, const QColor &color)
{
    m_wordSelections.clear();
    if (!word.isEmpty()) {
        QTextCursor c(document());
        const QTextDocument::FindFlags flags = QTextDocument::FindCaseSensitively | QTextDocument::FindWholeWords;
        int guard = 0;
        while (guard++ < 5000) {
            c = document()->find(word, c, flags);
            if (c.isNull())
                break;
            QTextEdit::ExtraSelection sel;
            sel.cursor = c;
            sel.format.setBackground(color);
            m_wordSelections << sel;
        }
    }
    updateExtraSelections();
}

void CodeView::setShowLineNumbers(bool on)
{
    m_lineNumbers = on;
    updateGutterWidth();
}

void CodeView::mouseReleaseEvent(QMouseEvent *event)
{
    QPlainTextEdit::mouseReleaseEvent(event);
    if (!m_clickWord || event->button() != Qt::LeftButton || textCursor().hasSelection())
        return;
    QTextCursor c = cursorForPosition(event->position().toPoint());
    c.select(QTextCursor::WordUnderCursor);
    QString word = c.selectedText();
    if (word.isEmpty() || (!word.at(0).isLetterOrNumber() && word.at(0) != u'_'))
        word.clear();
    emit wordClicked(word);
}

QPair<int, int> CodeView::selectedRows() const
{
    const QTextCursor c = textCursor();
    if (!c.hasSelection())
        return {-1, -1};
    const int a = document()->findBlock(c.selectionStart()).blockNumber();
    int b = document()->findBlock(c.selectionEnd()).blockNumber();
    // A selection ending at the start of a line doesn't include that line.
    if (b > a && document()->findBlock(c.selectionEnd()).position() == c.selectionEnd())
        --b;
    return {a, b};
}

int CodeView::cursorRow() const
{
    return textCursor().blockNumber();
}

QString CodeView::selectedPlainText() const
{
    const QTextCursor c = textCursor();
    if (!c.hasSelection())
        return {};
    const int start = c.selectionStart(), end = c.selectionEnd();
    QStringList out;
    for (QTextBlock b = document()->findBlock(start); b.isValid() && b.position() <= end; b = b.next()) {
        const int row = b.blockNumber();
        if (row < m_rows.size() && (m_rows[row].filler || m_rows[row].fold || m_rows[row].comment))
            continue;
        const int from = std::max(0, start - b.position());
        const int to = std::min(int(b.length()) - 1, end - b.position());
        if (to < from)
            continue;
        out << stripPadding(b.text().mid(from, to - from));
    }
    return out.join(u'\n');
}

QString CodeView::selectedHtml() const
{
    const QTextCursor c = textCursor();
    if (!c.hasSelection())
        return {};
    const int start = c.selectionStart(), end = c.selectionEnd();
    const QFont f = Settings::clipboardFont();
    QString html = QStringLiteral("<div style=\"font-family:'%1',monospace;font-size:%2pt;\">")
                       .arg(f.family().toHtmlEscaped())
                       .arg(f.pointSizeF());
    for (QTextBlock b = document()->findBlock(start); b.isValid() && b.position() <= end; b = b.next()) {
        const int row = b.blockNumber();
        if (row < m_rows.size() && (m_rows[row].filler || m_rows[row].fold || m_rows[row].comment))
            continue;
        const QString text = stripPadding(b.text());
        const int from = std::max(0, start - b.position());
        const int to = std::min(int(text.size()), end - b.position());
        if (to < from)
            continue;
        // Per-character colour: the highlighter's (layout) formats over the document's own.
        const QList<QTextLayout::FormatRange> ranges = b.layout() ? b.layout()->formats() : QList<QTextLayout::FormatRange>();
        auto colorAt = [&](int pos) -> QString {
            for (auto it = ranges.crbegin(); it != ranges.crend(); ++it)
                if (pos >= it->start && pos < it->start + it->length && it->format.hasProperty(QTextFormat::ForegroundBrush))
                    return it->format.foreground().color().name();
            return QString();
        };
        auto bgAt = [&](int pos) -> QString {
            for (auto it = b.begin(); !it.atEnd(); ++it) {
                const QTextFragment fr = it.fragment();
                const int p0 = fr.position() - b.position();
                if (pos >= p0 && pos < p0 + fr.length() && fr.charFormat().hasProperty(QTextFormat::BackgroundBrush))
                    return fr.charFormat().background().color().name();
            }
            return QString();
        };
        const QBrush blockBg = b.blockFormat().background();
        html += QStringLiteral("<div style=\"white-space:pre;margin:0;%1\">")
                    .arg(blockBg.style() == Qt::SolidPattern ? QStringLiteral("background:%1;").arg(blockBg.color().name())
                                                             : QString());
        int i = from;
        while (i < to) {
            const QString fg = colorAt(i), bg = bgAt(i);
            int j = i + 1;
            while (j < to && colorAt(j) == fg && bgAt(j) == bg)
                ++j;
            QString style;
            if (!fg.isEmpty())
                style += QStringLiteral("color:%1;").arg(fg);
            if (!bg.isEmpty())
                style += QStringLiteral("background:%1;").arg(bg);
            const QString part = text.mid(i, j - i).toHtmlEscaped();
            html += style.isEmpty() ? part : QStringLiteral("<span style=\"%1\">%2</span>").arg(style, part);
            i = j;
        }
        if (from == to)
            html += QStringLiteral("&nbsp;");
        html += QStringLiteral("</div>");
    }
    return html + QStringLiteral("</div>");
}

// ---- Git blame column ------------------------------------------------------

void CodeView::setBlame(const QVector<BlameLine> &oldSide, const QVector<BlameLine> &newSide)
{
    m_blameOld = oldSide;
    m_blameNew = newSide;
    m_blameOldest = m_blameNewest = 0;
    for (const auto *v : {&m_blameOld, &m_blameNew})
        for (const BlameLine &b : *v)
            if (b.time > 0) {
                m_blameOldest = m_blameOldest ? std::min(m_blameOldest, b.time) : b.time;
                m_blameNewest = std::max(m_blameNewest, b.time);
            }
    updateGutterWidth();
}

int CodeView::blameWidth() const
{
    if (m_blameOld.isEmpty() && m_blameNew.isEmpty())
        return 0;
    return fontMetrics().horizontalAdvance(u'9') * 30 + 10;
}

const BlameLine *CodeView::blameFor(int row) const
{
    if (row < 0 || row >= m_rows.size())
        return nullptr;
    const Row &r = m_rows[row];
    // Old-side numbering for the left view and removed lines; new-side otherwise.
    const bool useOld = m_numbers == Numbers::Old || (m_numbers == Numbers::Both && r.kind == LineKind::Removed);
    const int line = useOld ? r.oldNo : r.newNo;
    const QVector<BlameLine> &v = useOld ? m_blameOld : m_blameNew;
    if (line <= 0 || line > v.size())
        return nullptr;
    return &v[line - 1];
}
