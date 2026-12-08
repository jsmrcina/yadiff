#pragma once

#include "DiffModel.h"
#include "GitHubReview.h"
#include "GitRepo.h"

#include <QBrush>
#include <QHash>
#include <QPlainTextEdit>

class CommentWidget;

// One displayed row in a CodeView. Filler rows pad side-by-side views so that
// both sides stay aligned; fold rows stand in for a collapsed run of unchanged lines.
struct Row {
    LineKind kind = LineKind::Equal;
    bool filler = false;
    bool fold = false;
    bool comment = false;   // a review-comment thread shown under the line it belongs to
    qint64 threadId = 0;    // comment rows: id of the thread's first comment
    bool commentExpanded = false; // shown in full (rich text over the row) instead of one summary line
    QString commentHtml;          // expanded comment rows: the rendered thread
    bool commentDone = false;     // the thread is resolved (or closed): its summary is greyed
    // Every thread is drawn as a card over its row: one line while collapsed (the author's
    // avatar and commentSummaryHtml), the whole thread (commentHtml) when expanded. The
    // card's edge takes the status's colour.
    GitHubReview::ThreadStatus commentStatus = GitHubReview::ThreadStatus::None;
    QString commentAuthor;
    QString commentSummaryHtml;
    QHash<QString, QString> commentTips; // expanded: tooltips of the thread's links, by href
    // Expanded comment rows being written to: an editor under the thread (a reply), or
    // alone (a new thread). The text survives rebuilds through the row.
    bool compose = false;
    QString composeText;
    int composeCursor = 0;
    bool composeBusy = false;    // posting: the editor is read-only
    bool composeFocus = false;   // give the editor the keyboard focus
    QString composeLabel;        // beside the buttons, e.g. "Comment on line 12 (new side)"
    QString composeAction;       // the post button, e.g. "Reply"
    int foldFirstLine = -1; // fold rows: first hidden FileDiff line
    int foldCount = 0;      // fold rows: number of hidden lines
    int oldNo = 0;
    int newNo = 0;
    int lineIndex = -1;     // index into FileDiff::lines, -1 for filler and fold rows
    bool moved = false;
    bool unimportant = false; // differs only in ignored ways (DiffLine::unimportant)
    bool anchored = false;    // manually aligned with the other side
    bool moveStart = false; // first row of a moved block
    bool moveEnd = false;   // last row of a moved block
    QString moveLabel;      // short annotation drawn on the first row of a moved block
    QString tooltip;
    QString text;
    QVector<Span> highlights;
};

struct ViewPalette {
    QColor added, removed, moved;
    QColor unimportant;
    QColor addedEmph, removedEmph, movedEmph;
    QBrush filler;
    QColor fold;
    QColor gutterBg, gutterText, current;
    QColor match, currentMatch;
    QColor comment;
    // Review thread cards: their background and frame, and whether the theme is dark (for
    // the status colours).
    QColor card, cardBorder;
    bool dark = false;
};

// A search hit to highlight: row in this view, character range in that row.
struct ViewHit {
    int row = 0;
    int start = 0;
    int length = 0;
};

// Read-only (or, for the working-tree side, editable) text view with a line-number
// gutter, line backgrounds, moved-block annotations, folds and search highlights.
class CodeView : public QPlainTextEdit
{
    Q_OBJECT
public:
    enum class Numbers { Old, New, Both };

    explicit CodeView(Numbers numbers, QWidget *parent = nullptr);
    Numbers numbers() const { return m_numbers; }

    void setRows(const QVector<Row> &rows, const ViewPalette &palette, const QFont &font, int tabWidth);
    const QVector<Row> &rows() const { return m_rows; }

    void setSyntax(const QString &language, bool darkTheme);
    void setShowWhitespace(bool on);
    void setWordWrap(bool on);
    bool wordWrap() const { return m_wrap; }

    // Word wrap in side-by-side: visual lines a row needs at the current width
    // (ignoring padding), and extra blank visual lines to append so both sides match.
    int naturalLineCount(int row) const;
    void setWrapPadding(const QVector<int> &extraLines);

    void setSearchHits(const QVector<ViewHit> &hits, int current);
    // Every whole-word occurrence of `word` gets a soft highlight (empty clears).
    void setWordHighlight(const QString &word, const QColor &color);
    void setShowLineNumbers(bool on);
    // Git blame beside the line numbers: one entry per line of the old and new side
    // (both empty hides the column).
    void setBlame(const QVector<BlameLine> &oldSide, const QVector<BlameLine> &newSide);
    const BlameLine *blameAt(int row) const { return blameFor(row); } // null when there is none
    void setHighlightClickedWord(bool on) { m_clickWord = on; }

    // The selection without diff placeholders (fillers, folds, comments, padding).
    QString selectedPlainText() const;
    // The selection as HTML with the syntax colours and line backgrounds.
    QString selectedHtml() const;
    // First and last rows the selection touches (-1 when nothing is selected).
    QPair<int, int> selectedRows() const;
    // Row at the text cursor.
    int cursorRow() const;

    // Expanded review threads are rich-text views laid over their row. The row reserves
    // the height: commentLinesNeeded() says how many lines a thread needs at the current
    // width, and setRowLineCount() resizes a row (also used for the spacer opposite).
    int commentLinesNeeded(int row);
    void setRowLineCount(int row, int lines);
    void layoutCommentWidgets();
    // Whether a comment editor here has the keyboard focus.
    bool composerHasFocus() const;

    // Editing (working-tree side only). Lines added by the user are shown as additions.
    void setEditing(bool on);
    bool isEditing() const { return m_editing; }
    bool isModified() const;
    QStringList editedLines() const;

    void setCurrentRange(int first, int last);
    void scrollToRow(int row);
    void selectRow(int row);
    int rowAt(const QPoint &viewportPos) const;
    int topRow() const;

    int gutterWidth() const;
    void paintGutter(QPaintEvent *event);
    bool gutterEvent(QEvent *event);

signals:
    void moveJumpRequested(int row);
    void foldClicked(int row);
    void commentToggled(qint64 threadId);
    // A link in an expanded thread: "reply", "resolve" or "reactivate".
    void commentAction(qint64 threadId, const QString &action);
    // The comment editor: its text as typed, Post (or Ctrl+Enter), Cancel (or Esc).
    void composeEdited(qint64 threadId, const QString &text, int cursor);
    void composeSubmitted(qint64 threadId, const QString &text);
    void composeCancelled(qint64 threadId);
    void contextMenuRequested(int row, const QPoint &globalPos);
    void wordClicked(const QString &word); // empty when the click was not on a word
    void blameClicked(const QString &hash);
    void modifiedChanged(bool modified);
    // The user put the cursor on a row (a click, or a cursor key).
    void rowChosen(int row);

protected:
    void resizeEvent(QResizeEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    bool viewportEvent(QEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;

private:
    QColor rowColor(const Row &r) const;
    void updateGutterWidth();
    int maxLineNumber() const;
    void applyTextOptions();
    void rebuildRowsAfterEdit();
    static QString stripPadding(const QString &s);
    void clearCommentWidgets();
    CommentWidget *makeCommentWidget(int row);

    class Gutter;
    Gutter *m_gutter = nullptr;
    Numbers m_numbers;
    QVector<Row> m_rows;
    QVector<int> m_padding;
    QHash<int, CommentWidget *> m_commentWidgets; // row -> overlay
    QList<QTextEdit::ExtraSelection> m_searchSelections, m_wordSelections;
    bool m_lineNumbers = true;
    QVector<BlameLine> m_blameOld, m_blameNew;
    qint64 m_blameOldest = 0, m_blameNewest = 0;
    int blameWidth() const;
    const BlameLine *blameFor(int row) const;
    void mousePressInGutter(const QPoint &pos);
    friend class Gutter;
    bool m_clickWord = true;
    void updateExtraSelections();
    ViewPalette m_pal;
    QObject *m_highlighter = nullptr;
    QString m_language;
    bool m_dark = false;
    int m_themeGeneration = -1;
    bool m_showWhitespace = false;
    bool m_wrap = false;
    bool m_editing = false;
    bool m_rebuildingAfterEdit = false;
    int m_currentFirst = -1;
    int m_currentLast = -1;
};
