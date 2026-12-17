#pragma once

#include "CodeView.h"
#include "DiffFormat.h"
#include "DiffModel.h"
#include "GitHubReview.h"
#include "Search.h"

#include <QImage>
#include <limits>
#include <optional>
#include <QSet>
#include <QWidget>

class ImageDiffView;
class OverviewBar;
class QPushButton;
class QLabel;
class QMenu;
class QStackedWidget;
class QTimer;

// The diff colours (theme and Settings) for views shown in `w`.
ViewPalette diffPalette(const QWidget *w);

// Everything DiffPane needs to show one file.
struct FileView {
    FileDiff diff;
    QString title;
    QString leftLabel, rightLabel;
    DiffFormat::Paths paths;
    QString fileName;       // for syntax detection
    bool oldOnDisk = false; // the old side is a file that can be written
    bool newOnDisk = false; // the new side is a file that can be written (and edited)

    // Images: shown in the image view instead of "binary file differs".
    bool isImage = false;
    QImage oldImage, newImage;
    qint64 oldBytes = 0, newBytes = 0;

    // GitHub pull request review: comment threads for this file, and whether new
    // comments can be added.
    QVector<GitHubReview::Thread> threads;
    bool reviewEnabled = false;
    // Azure DevOps takes comments on any line; GitHub only inside its diff hunks.
    bool commentOnAnyLine = false;
    // The thread states the host offers, with its names for them (for the context menu).
    QVector<std::pair<GitHubReview::ThreadStatus, QString>> threadStatuses;

    // Git blame per line of each side; empty when blame is off or not available.
    QVector<BlameLine> oldBlame, newBlame;

    // CSV / TSV: both sides' text, for the table view (empty sides are missing files).
    bool isTable = false;
    QString oldTable, newTable;
    // A binary file shown as a hex dump (read only).
    bool isHex = false;

    // Line staging that works on this file (stage, unstage, discard).
    QVector<GitRepo::LineOp> lineOps;
};

// Right-hand side of the window: shows one file's diff inline or side by side and
// tracks the current change, search matches, folds and edits.
class DiffPane : public QWidget
{
    Q_OBJECT
public:
    enum class Mode { Inline, SideBySide };
    enum class SearchScope { Selection, File };

    explicit DiffPane(QWidget *parent = nullptr);

    void setFile(const FileView &file);
    void showMessage(const QString &title, const QString &message);
    // A diff too large to show straight away; "Show anyway" emits showLargeRequested().
    void showLargeNotice(const QString &title, int lineCount);
    // Replace the review threads of the current file, keeping the scroll position.
    void setThreads(const QVector<GitHubReview::Thread> &threads);
    bool hasDiff() const { return m_hasDiff; }
    const FileDiff &diff() const { return m_file.diff; }

    void setMode(Mode mode);
    Mode mode() const { return m_mode; }
    void applySettings();

    // View options.
    void setCollapseUnchanged(bool on);
    void expandAll();
    void setShowWhitespace(bool on);
    void setWordWrap(bool on);

    // Which panes side-by-side shows: 0 both, 1 left only, 2 right only.
    void setPaneVisibility(int which);
    int paneVisibility() const { return m_paneVisibility; }
    void setShowLineNumbers(bool on);
    void setSyntaxEnabled(bool on);
    void setHighlightClickedWord(bool on);
    void setZoom(int percent);
    // Replaces the blame of the current file (both empty hides the blame column).
    void setBlame(const QVector<BlameLine> &oldSide, const QVector<BlameLine> &newSide);

    // Changed lines (FileDiff line indices) to stage, unstage or discard: the selected
    // rows when the selection covers changed lines, otherwise the current change.
    QVector<int> linesForLineOp() const;
    bool canLineOp(GitRepo::LineOp op) const { return m_hasDiff && !isEditing() && m_file.lineOps.contains(op); }

    // Moves to line `line` of the new (or old) side; false when there is no such line.
    bool goToLine(int line, bool newSide);
    // Line number at the cursor (or top of the view) on one side, 0 when unknown.
    int currentLine(bool newSide) const;

    enum class CopyKind { Rich, Plain, Markdown, CodeReview };
    // Copies the selection of the focused view; false when nothing is selected.
    bool copySelection(CopyKind kind);
    void selectAll();

    struct ScrollState {
        int top = -1;     // first visible row
        int change = -1;  // current change
        bool valid() const { return top >= 0; }
    };
    ScrollState scrollState() const;
    void restoreScroll(const ScrollState &state);

    // Review threads start collapsed to one summary line; these open or close them all.
    void setCommentsExpanded(bool expanded);
    bool isThreadExpanded(qint64 threadId) const { return m_expandedThreads.contains(threadId); }

    // Review comments are written inline, in an editor under the thread (a reply) or under
    // the line (a new thread). Posting emits replySubmitted() or commentSubmitted(); the
    // window then calls draftPosted() (expanding `threadId`, a new thread) or draftFailed(),
    // which keeps the text. A draft outlives switching files.
    void startReply(qint64 threadId);
    void startComment(const QString &path, const QString &side, int line, int startLine);
    void draftPosted(qint64 threadId = 0);
    void draftFailed();
    bool hasDraft() const { return m_draft.has_value(); }
    static constexpr qint64 kNewThread = std::numeric_limits<qint64>::min(); // the new thread's row

    // Syntax: empty `language` means auto-detect from the file name.
    void setLanguageOverride(const QString &language);
    QString detectedLanguage() const;
    QString effectiveLanguage() const;

    // Changes.
    int changeCount() const { return int(m_file.diff.chunks.size()); }
    int currentChange() const { return m_current; }
    bool nextChange();
    bool prevChange();
    void goToFirstChange();
    void goToLastChange();
    void goToChange(int index); // clamped to the available changes
    // When the cursor was put between changes (no current change): how many are above it.
    int changesAbove() const { return m_changesAbove; }

    // Search within this file (or the current selection).
    void setSearch(const SearchQuery &query, SearchScope scope);
    void clearSearch();
    int matchCount() const { return int(m_matches.size()); }
    int currentMatch() const { return m_currentMatch; }
    // `wrap`: past the last match comes the first again (and the other way round).
    bool nextMatch(bool wrap = false);
    bool prevMatch(bool wrap = false);
    void goToMatch(int index);
    bool hasSelection() const;
    // A selection to search in: the current one, or the one the last search remembered.
    bool hasSearchSelection() const;
    // The selected text, when it lies within one line (empty otherwise).
    QString selectedWord() const;

    // Editing the new (working-tree) side.
    bool canEdit() const { return m_hasDiff && m_file.newOnDisk && !m_file.diff.binary && !m_file.isHex && !showsTable(); }
    bool canCopyTo(bool newSide) const
    {
        return m_hasDiff && !m_file.isHex && !showsTable() && (newSide ? m_file.newOnDisk : m_file.oldOnDisk);
    }

    // CSV and TSV files show as tables while this is on.
    void setTableView(bool on);
    bool showsTable() const { return m_file.isTable && m_tableView; }
    void setEditing(bool on);
    bool isEditing() const;
    bool isModified() const;
    QStringList editedLines() const;

signals:
    void currentChangeChanged(int index, int count);
    void modeChanged(Mode mode);
    void paneVisibilityChanged(int which); // only when the pane changes it itself (to show a match)
    void modifiedChanged(bool modified);
    void copyChangeRequested(int chunk, bool toNewSide);
    void searchResultsChanged(int count, int current);
    void showLargeRequested();
    void blameCommitRequested(const QString &hash);
    // Manual alignment: line `oldLine` of the old side should line up with `newLine`.
    void alignRequested(int oldLine, int newLine);
    void clearAlignmentsRequested();
    // Stage, unstage or discard these FileDiff lines.
    void lineOpRequested(GitRepo::LineOp op, const QVector<int> &lines);
    void hint(const QString &text); // a short message for the status bar
    void textViewRequested();       // the table view's "Text view" button
    // Review: post a comment on `line` (and up from `startLine` for a range) of `side` ("LEFT"/"RIGHT").
    void commentSubmitted(const QString &path, const QString &side, int line, int startLine, const QString &body);
    void replySubmitted(qint64 threadId, const QString &body);
    void threadStatusRequested(qint64 threadId, GitHubReview::ThreadStatus status);
    // The upvote button on a comment: give an upvote (`like`) or take yours back.
    void likeRequested(qint64 commentId, bool like);

protected:
    void changeEvent(QEvent *event) override;

private:
    void rebuild();
    void showChange(int index);
    void placeCursorAt(int row); // a row the user chose becomes where changes count from
    void jumpToMovePartner(CodeView *source, int row);
    void showContextMenu(CodeView *view, int row, const QPoint &globalPos);
    void addAlignmentActions(QMenu &menu, CodeView *view, int row);
    void addLineOpActions(QMenu &menu, int chunk);
    QVector<int> selectedChangedLines() const;
    QVector<int> chunkLines(int chunk) const;
    int chunkAtRow(CodeView *view, int row) const;
    ViewPalette makePalette() const;
    Row makeRow(int lineIndex) const;
    Row makeFoldRow(int firstHidden, int count) const;
    void expandFold(int foldKey);
    void updateOverview();
    void updateVisibleRange();
    void scheduleWrapPadding();
    void applyWrapPadding();
    void applySyntax();
    void recomputeMatches();
    void applySearchHighlights();
    void revealMatch(int index);
    CodeView *activeView() const;
    CodeView *focusedView() const;
    void highlightWord(const QString &word);
    void indexThreads();
    Row makeCommentRow(const GitHubReview::Thread &t) const;
    // The thread as HTML; `tips` gets the tooltips of its links (by href).
    QString threadHtml(const GitHubReview::Thread &t, QHash<QString, QString> *tips = nullptr) const;
    void toggleThread(qint64 threadId);
    void threadAction(qint64 threadId, const QString &action);
    const GitHubReview::Thread &threadAt(int index) const { return index < 0 ? m_draftThread : m_file.threads[index]; }
    void rebuildKeepingScroll();
    bool replaceDraft();
    void toggleLike(qint64 commentId);
    void submitDraft(qint64 threadId, const QString &text);
    void cancelDraft();
    void relayout();
    void applyCommentHeights();
    Row makeSpacerRow(const Row &comment) const;
    bool nearChange(int lineIndex) const;

    FileView m_file;
    struct AlignStart {
        bool left = true;
        int line = 0; // 0: none pending
    } m_alignPending;
    QString m_leftName, m_rightName;
    bool m_hasDiff = false;
    Mode m_mode = Mode::SideBySide;
    int m_current = -1;
    int m_changesAbove = 0; // with m_current -1: where Next and Previous go from

    bool m_collapse = false;
    int m_context = 3;
    QSet<int> m_expanded; // fold keys (first hidden line) the user opened
    QVector<int> m_foldOfLine; // fold key for each hidden line, -1 when visible
    bool m_showWhitespace = false;
    bool m_wrap = false;
    QString m_languageOverride;

    SearchQuery m_query;
    SearchScope m_scope = SearchScope::File;
    CodeView *m_selView = nullptr;
    CodeView *m_cursorView = nullptr; // last focused, or where revealMatch put the cursor
    int m_selStart = -1, m_selEnd = -1; // document positions in m_selView
    QVector<LineMatch> m_matches;
    int m_currentMatch = -1;

    QLabel *m_title = nullptr;
    QStackedWidget *m_stack = nullptr;
    QWidget *m_sidePage = nullptr;
    QWidget *m_leftBox = nullptr;
    QWidget *m_rightBox = nullptr;
    int m_paneVisibility = 0;
    bool m_lineNumbers = true;
    bool m_syntaxEnabled = true;
    bool m_clickWord = true;
    int m_zoom = 100;
    QString m_highlightedWord;
    CodeView *m_lastFocused = nullptr;
    CodeView *m_inline = nullptr;
    CodeView *m_left = nullptr;
    CodeView *m_right = nullptr;
    QLabel *m_leftLabel = nullptr;
    QLabel *m_rightLabel = nullptr;
    QLabel *m_inlineLabel = nullptr;
    QLabel *m_message = nullptr;
    QPushButton *m_showAnyway = nullptr;
    QWidget *m_messagePage = nullptr;
    ImageDiffView *m_image = nullptr;
    class TableDiffView *m_table = nullptr;
    bool m_tableView = true;
    // Review threads anchored to FileDiff lines: line index -> thread indices (-1: the
    // new thread being written, m_draftThread).
    QHash<int, QVector<int>> m_threadsAt;
    struct Draft {
        qint64 threadId = 0; // the thread replied to, or kNewThread
        QString text;
        int cursor = 0;
        bool busy = false;   // being posted
        bool focus = true;   // the editor gets the focus when next shown
    };
    std::optional<Draft> m_draft;
    GitHubReview::Thread m_draftThread; // a new thread's place: path, side and lines
    bool m_draftFocus = false;          // during rebuild()
    QSet<qint64> m_expandedThreads; // review threads shown in full
    OverviewBar *m_overview = nullptr;
    QTimer *m_wrapTimer = nullptr;

    // Row ranges of each chunk, per mode.
    QVector<QPair<int, int>> m_inlineChunkRows;
    QVector<QPair<int, int>> m_sideChunkRows;
    // Map from FileDiff line index to row in each view (-1 if absent or folded).
    QVector<int> m_inlineRowOfLine;
    QVector<int> m_leftRowOfLine;
    QVector<int> m_rightRowOfLine;
};
