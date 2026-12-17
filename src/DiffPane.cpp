#include "DiffPane.h"

#include "ImageDiffView.h"
#include "TableDiffView.h"
#include "OverviewBar.h"
#include "ReviewStyle.h"
#include "Settings.h"
#include "Syntax.h"

#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QPushButton>
#include <QUrl>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QScrollBar>
#include <QSplitter>
#include <QStackedWidget>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QTextTable>
#include <QRegularExpression>
#include <QTimer>
#include <QVBoxLayout>

namespace {

QLabel *makeHeaderLabel()
{
    auto *l = new QLabel;
    l->setTextFormat(Qt::PlainText);
    l->setContentsMargins(6, 3, 6, 3);
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return l;
}

QWidget *labelled(QLabel *label, QWidget *content)
{
    auto *w = new QWidget;
    auto *v = new QVBoxLayout(w);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);
    v->addWidget(label);
    v->addWidget(content, 1);
    return w;
}

QString rangeText(int first, int last)
{
    return first == last ? QStringLiteral("line %1").arg(first) : QStringLiteral("lines %1–%2").arg(first).arg(last);
}

void copyToClipboard(const QString &text, const QString &html = {})
{
    auto *mime = new QMimeData;
    mime->setText(text);
    if (!html.isEmpty())
        mime->setHtml(html);
    QApplication::clipboard()->setMimeData(mime);
}

OverviewBar::Mark markFor(const Row &r)
{
    if (r.filler)
        return OverviewBar::Mark::Filler;
    if (r.moved)
        return OverviewBar::Mark::Moved;
    if (r.kind == LineKind::Added)
        return OverviewBar::Mark::Added;
    if (r.kind == LineKind::Removed)
        return OverviewBar::Mark::Removed;
    return OverviewBar::Mark::None;
}

} // namespace

DiffPane::DiffPane(QWidget *parent) : QWidget(parent)
{
    m_title = makeHeaderLabel();
    QFont tf = m_title->font();
    tf.setBold(true);
    m_title->setFont(tf);

    m_inline = new CodeView(CodeView::Numbers::Both);
    m_left = new CodeView(CodeView::Numbers::Old);
    m_right = new CodeView(CodeView::Numbers::New);
    m_inlineLabel = makeHeaderLabel();
    m_leftLabel = makeHeaderLabel();
    m_rightLabel = makeHeaderLabel();

    // Keep both side-by-side panes scrolled together. Rows are aligned with filler
    // lines (and, with word wrap, padding), so equal values mean equal positions.
    auto sync = [](QScrollBar *a, QScrollBar *b) {
        QObject::connect(a, &QScrollBar::valueChanged, b, &QScrollBar::setValue);
        QObject::connect(b, &QScrollBar::valueChanged, a, &QScrollBar::setValue);
    };
    sync(m_left->verticalScrollBar(), m_right->verticalScrollBar());
    sync(m_left->horizontalScrollBar(), m_right->horizontalScrollBar());
    // No vertical scrollbars: the overview strip beside them is the scrollbar.
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto *splitter = new QSplitter(Qt::Horizontal);
    m_leftBox = labelled(m_leftLabel, m_left);
    m_rightBox = labelled(m_rightLabel, m_right);
    splitter->addWidget(m_leftBox);
    splitter->addWidget(m_rightBox);
    splitter->setChildrenCollapsible(false);
    m_sidePage = splitter;

    m_message = new QLabel;
    m_message->setAlignment(Qt::AlignCenter);
    m_message->setWordWrap(true);
    m_showAnyway = new QPushButton(tr("Show anyway"));
    m_showAnyway->setVisible(false);
    connect(m_showAnyway, &QPushButton::clicked, this, &DiffPane::showLargeRequested);
    m_messagePage = new QWidget;
    {
        auto *v = new QVBoxLayout(m_messagePage);
        v->addStretch(1);
        v->addWidget(m_message);
        v->addWidget(m_showAnyway, 0, Qt::AlignHCenter);
        v->addStretch(1);
    }
    m_image = new ImageDiffView;

    m_stack = new QStackedWidget;
    m_stack->addWidget(labelled(m_inlineLabel, m_inline)); // 0
    m_stack->addWidget(m_sidePage);                        // 1
    m_stack->addWidget(m_messagePage);                     // 2
    m_stack->addWidget(m_image);                           // 3
    m_table = new TableDiffView;
    m_stack->addWidget(m_table);                           // 4
    connect(m_table, &TableDiffView::textViewRequested, this, &DiffPane::textViewRequested);
    connect(m_table, &TableDiffView::currentChangeChanged, this, [this](int index, int count) {
        if (showsTable())
            emit currentChangeChanged(index, count);
    });

    m_overview = new OverviewBar;
    auto *body = new QHBoxLayout;
    body->setContentsMargins(0, 0, 0, 0);
    body->setSpacing(0);
    body->addWidget(m_stack, 1);
    body->addWidget(m_overview);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_title);
    layout->addLayout(body, 1);

    m_wrapTimer = new QTimer(this);
    m_wrapTimer->setSingleShot(true);
    m_wrapTimer->setInterval(80);
    connect(m_wrapTimer, &QTimer::timeout, this, &DiffPane::relayout);

    for (CodeView *v : {m_inline, m_left, m_right}) {
        connect(v, &CodeView::moveJumpRequested, this, [this, v](int row) { jumpToMovePartner(v, row); });
        connect(v, &CodeView::contextMenuRequested, this,
                [this, v](int row, const QPoint &pos) { showContextMenu(v, row, pos); });
        connect(v, &CodeView::commentToggled, this, &DiffPane::toggleThread);
        // Queued: these rebuild the rows, and with them the widget that sent the signal.
        connect(v, &CodeView::commentAction, this, &DiffPane::threadAction, Qt::QueuedConnection);
        connect(v, &CodeView::composeSubmitted, this, &DiffPane::submitDraft, Qt::QueuedConnection);
        connect(v, &CodeView::composeCancelled, this, &DiffPane::cancelDraft, Qt::QueuedConnection);
        connect(v, &CodeView::composeEdited, this, [this](qint64 threadId, const QString &text, int cursor) {
            if (m_draft && m_draft->threadId == threadId && !m_draft->busy) {
                m_draft->text = text;
                m_draft->cursor = cursor;
            }
        });
        connect(v, &CodeView::wordClicked, this, &DiffPane::highlightWord);
        connect(v, &CodeView::blameClicked, this, &DiffPane::blameCommitRequested);
        connect(v, &CodeView::cursorPositionChanged, this, [this, v] { m_lastFocused = v; });
        connect(v, &CodeView::rowChosen, this, &DiffPane::placeCursorAt);
        connect(v, &CodeView::foldClicked, this, [v, this](int row) {
            if (row >= 0 && row < v->rows().size())
                expandFold(v->rows()[row].foldFirstLine);
        });
        connect(v->verticalScrollBar(), &QScrollBar::valueChanged, this, &DiffPane::updateVisibleRange);
    }
    connect(m_right, &CodeView::modifiedChanged, this, &DiffPane::modifiedChanged);
    // The side last clicked in is where a search starts (focus moves to the find bar).
    connect(qApp, &QApplication::focusChanged, this, [this](QWidget *, QWidget *now) {
        for (CodeView *v : {m_inline, m_left, m_right})
            if (now && (now == v || v->isAncestorOf(now)))
                m_cursorView = v;
    });
    connect(m_overview, &OverviewBar::rowRequested, this, [this](int row) {
        CodeView *v = activeView();
        const int visible = v->viewport()->height() / std::max(1, v->fontMetrics().lineSpacing());
        const QTextBlock b = v->document()->findBlockByNumber(row);
        if (b.isValid())
            v->verticalScrollBar()->setValue(std::max(0, b.firstLineNumber() - visible / 2));
    });
    connect(m_overview, &OverviewBar::topRowRequested, this, [this](int row) {
        CodeView *v = activeView();
        const QTextBlock b = v->document()->findBlockByNumber(row);
        if (b.isValid())
            v->verticalScrollBar()->setValue(b.firstLineNumber());
    });
    // The wheel over the strip scrolls the diff, as over a scrollbar.
    connect(m_overview, &OverviewBar::wheelTurned, this,
            [this](QWheelEvent *event) { QCoreApplication::sendEvent(activeView()->verticalScrollBar(), event); });

    // Re-pad wrapped rows when a pane changes width.
    class ResizeWatcher : public QObject
    {
    public:
        explicit ResizeWatcher(DiffPane *pane) : QObject(pane), m_pane(pane) {}
        bool eventFilter(QObject *, QEvent *e) override
        {
            if (e->type() == QEvent::Resize) {
                m_pane->scheduleWrapPadding();
                m_pane->updateVisibleRange();
            }
            return false;
        }

    private:
        DiffPane *m_pane;
    };
    auto *watcher = new ResizeWatcher(this);
    for (CodeView *v : {m_inline, m_left, m_right})
        v->viewport()->installEventFilter(watcher);

    showMessage(QString(), tr("No file selected"));
}

CodeView *DiffPane::activeView() const
{
    return m_mode == Mode::Inline ? m_inline : m_right;
}

ViewPalette diffPalette(const QWidget *w)
{
    const QPalette &pal = w->palette();
    const DiffColors c = Settings::colors();
    ViewPalette p;
    p.added = c.added;
    p.removed = c.removed;
    p.moved = c.moved;
    {
        // Unimportant differences: a faint grey, whatever the colour theme.
        const QColor text = pal.color(QPalette::Text), bg = pal.color(QPalette::Base);
        p.unimportant = QColor((text.red() + 9 * bg.red()) / 10, (text.green() + 9 * bg.green()) / 10,
                               (text.blue() + 9 * bg.blue()) / 10);
    }
    p.addedEmph = Settings::emphasis(c.added);
    p.removedEmph = Settings::emphasis(c.removed);
    p.movedEmph = Settings::emphasis(c.moved);
    QColor hatch = pal.color(QPalette::Text);
    hatch.setAlpha(45);
    p.filler = QBrush(hatch, Qt::BDiagPattern);
    const QColor base = pal.color(QPalette::Base);
    const bool dark = Settings::isDarkTheme();
    p.fold = dark ? base.lighter(140) : base.darker(110);
    p.gutterBg = dark ? base.lighter(125) : base.darker(106);
    p.gutterText = pal.color(QPalette::PlaceholderText);
    p.current = pal.color(QPalette::Highlight);
    p.comment = dark ? QColor(0x3a, 0x36, 0x1c) : QColor(0xff, 0xf8, 0xc5);
    const QColor text = pal.color(QPalette::Text);
    p.card = ReviewStyle::mix(base, text, dark ? 0.07 : 0.03);
    p.cardBorder = ReviewStyle::mix(base, text, dark ? 0.22 : 0.17);
    p.dark = dark;
    p.match = QColor(0xff, 0xe0, 0x66);
    p.currentMatch = QColor(0xff, 0x96, 0x32);
    return p;
}

ViewPalette DiffPane::makePalette() const
{
    return diffPalette(this);
}

Row DiffPane::makeRow(int i) const
{
    const FileDiff &d = m_file.diff;
    const DiffLine &l = d.lines[i];
    Row r;
    if (l.gap) { // lines the diff doesn't have: like a fold that can't open
        r.fold = true;
        r.text = QStringLiteral("\u2002\u2002") + QString(l.text).replace(u' ', u'\u2002');
        r.tooltip = tr("These lines aren't in the patch");
        return r;
    }
    r.kind = l.kind;
    r.oldNo = l.oldNo;
    r.newNo = l.newNo;
    r.lineIndex = i;
    r.text = l.text;
    r.highlights = l.highlights;
    r.unimportant = l.unimportant;
    r.anchored = l.anchored;
    if (r.anchored)
        r.tooltip = tr("Aligned by hand (right-click → Remove manual alignment)");
    else if (r.unimportant)
        r.tooltip = l.kind == LineKind::Equal ? tr("Differs only in ways the current options ignore")
                                              : tr("Doesn't count as a change: only ignored text (comments, unimportant text or blank)");
    if (l.moveId >= 0) {
        const MoveBlock &mb = d.moves[l.moveId];
        const int ownFirst = l.kind == LineKind::Removed ? mb.removedFirst : mb.addedFirst;
        const int otherFirst = l.kind == LineKind::Removed ? mb.addedFirst : mb.removedFirst;
        r.moved = true;
        r.moveStart = i == ownFirst;
        r.moveEnd = i == ownFirst + mb.count - 1;
        const QString arrow = otherFirst > ownFirst ? QStringLiteral("↓") : QStringLiteral("↑");
        if (l.kind == LineKind::Removed) {
            const QString target = rangeText(d.lines[mb.addedFirst].newNo, d.lines[mb.addedFirst + mb.count - 1].newNo);
            r.moveLabel = QStringLiteral("%1 moved to new %2").arg(arrow, target);
            r.tooltip = tr("Moved block: these lines were moved to new %1.\nDouble-click to jump there.").arg(target);
        } else {
            const QString source = rangeText(d.lines[mb.removedFirst].oldNo, d.lines[mb.removedFirst + mb.count - 1].oldNo);
            r.moveLabel = QStringLiteral("%1 moved from old %2").arg(arrow, source);
            r.tooltip = tr("Moved block: these lines were moved here from old %1.\nDouble-click to jump there.").arg(source);
        }
    }
    return r;
}

Row DiffPane::makeFoldRow(int firstHidden, int count) const
{
    Row r;
    r.fold = true;
    r.foldFirstLine = firstHidden;
    r.foldCount = count;
    // En spaces (U+2002), not ordinary ones, so "show whitespace" leaves the label alone.
    r.text = tr("\u2002\u2002\u22EF\u2002%1\u2002unchanged\u2002lines\u2002\u2014\u2002click\u2002to\u2002expand").arg(count);
    r.tooltip = tr("Click to show these %1 unchanged lines").arg(count);
    return r;
}

void DiffPane::setFile(const FileView &file)
{
    if (isEditing())
        m_right->setEditing(false);
    if (file.paths.newPath != m_file.paths.newPath || file.paths.oldPath != m_file.paths.oldPath)
        m_alignPending = {}; // a pending alignment belongs to one file
    m_file = file;
    m_hasDiff = true;
    m_expanded.clear();
    m_title->setText(file.title);
    m_leftLabel->setText(file.leftLabel);
    m_rightLabel->setText(file.rightLabel);
    m_leftName = file.leftLabel.section(QStringLiteral(": "), 0, 0);
    m_rightName = file.rightLabel.section(QStringLiteral(": "), 0, 0);
    m_inlineLabel->setText(QStringLiteral("%1   →   %2").arg(file.leftLabel, file.rightLabel));
    m_current = -1;
    m_matches.clear();
    m_currentMatch = -1;
    m_selView = nullptr;
    m_cursorView = nullptr;
    m_showAnyway->setVisible(false);
    indexThreads();
    if (!m_file.isImage)
        rebuild();
    if (m_file.isImage) {
        m_image->setImages(m_file.oldImage, m_file.newImage, m_file.oldBytes, m_file.newBytes);
        m_stack->setCurrentIndex(3);
        m_overview->setRows({}, {});
    } else if (showsTable()) {
        const DiffColors c = Settings::colors();
        m_table->setColors(c.added, c.removed, Settings::emphasis(c.added));
        m_table->setTables(m_file.oldTable, m_file.newTable, m_file.fileName);
        m_stack->setCurrentIndex(4);
    } else if (!m_file.diff.message.isEmpty() && m_file.diff.lines.isEmpty()) {
        m_message->setText(m_file.diff.message);
        m_stack->setCurrentIndex(2);
    }
    if (!m_query.isEmpty())
        recomputeMatches();
    m_changesAbove = 0;
    goToFirstChange();
    if (m_file.diff.chunks.isEmpty())
        emit currentChangeChanged(-1, 0);
}

void DiffPane::showLargeNotice(const QString &title, int lineCount)
{
    showMessage(title, tr("This diff has %1 lines, which may take a while to show.").arg(lineCount));
    m_showAnyway->setVisible(true);
}

void DiffPane::setThreads(const QVector<GitHubReview::Thread> &threads)
{
    m_file.threads = threads;
    indexThreads();
    if (m_hasDiff && !m_file.isImage && !m_file.diff.lines.isEmpty() && m_stack->currentIndex() != 2) {
        // Already showing this file: rebuild in place.
        CodeView *v = activeView();
        const int top = v->verticalScrollBar()->value();
        rebuild();
        if (m_current >= 0) {
            const auto &ranges = m_mode == Mode::Inline ? m_inlineChunkRows : m_sideChunkRows;
            if (m_current < ranges.size())
                for (CodeView *cv : {m_inline, m_left, m_right})
                    cv->setCurrentRange(ranges[m_current].first, ranges[m_current].second);
        }
        v->verticalScrollBar()->setValue(top);
    }
}

void DiffPane::indexThreads()
{
    const QVector<GitHubReview::Thread> &threads = m_file.threads;
    m_threadsAt.clear();
    const FileDiff &d = m_file.diff;
    QHash<int, int> byOld, byNew; // line number -> FileDiff line index
    for (int i = 0; i < d.lines.size(); ++i) {
        if (d.lines[i].kind != LineKind::Added && d.lines[i].oldNo > 0)
            byOld.insert(d.lines[i].oldNo, i);
        if (d.lines[i].kind != LineKind::Removed && d.lines[i].newNo > 0)
            byNew.insert(d.lines[i].newNo, i);
    }
    for (int t = 0; t < threads.size(); ++t) {
        const GitHubReview::Comment &c = threads[t].first();
        if (c.outdated())
            continue;
        const int idx = (c.side == QLatin1String("LEFT") ? byOld : byNew).value(c.line, -1);
        if (idx >= 0)
            m_threadsAt[idx].push_back(t);
    }
    // A new thread being written, under its line when this is its file.
    if (m_draft && m_draft->threadId == kNewThread && !m_draftThread.isEmpty()) {
        const GitHubReview::Comment &c = m_draftThread.first();
        if (c.path == m_file.paths.newPath || c.path == m_file.paths.oldPath) {
            const int idx = (c.side == QLatin1String("LEFT") ? byOld : byNew).value(c.line, -1);
            if (idx >= 0)
                m_threadsAt[idx].push_back(-1);
        }
    }
}

namespace {
// Tidies comment markup the way Azure DevOps shows it: hidden HTML comments dropped,
// <details> folded to its summary, and badge-like adjacent tags kept apart.
QString cleanMarkup(QString body)
{
    static const QRegularExpression htmlComment(QStringLiteral("<!--[\\s\\S]*?-->"));
    static const QRegularExpression details(
        QStringLiteral("<details[^>]*>(?:\\s*<summary[^>]*>([\\s\\S]*?)</summary>)?[\\s\\S]*?</details>"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression tags(QStringLiteral("<[^>]+>"));
    static const QRegularExpression adjacent(QStringLiteral("(</(?:span|small|b|strong|em|code)>)(?=<)"),
                                             QRegularExpression::CaseInsensitiveOption);
    body.remove(htmlComment);
    QString out;
    qsizetype pos = 0;
    for (auto it = details.globalMatch(body); it.hasNext();) {
        const auto m = it.next();
        out += body.mid(pos, m.capturedStart() - pos);
        QString summary = m.captured(1);
        summary.remove(tags);
        summary = summary.simplified();
        if (!summary.isEmpty())
            out += QStringLiteral("\n\n*▸ %1*\n\n").arg(summary);
        pos = m.capturedEnd();
    }
    out += body.mid(pos);
    out.replace(adjacent, QStringLiteral("\\1 "));
    return out;
}

// Plain-text gist of a comment for its summary row: the first substantial line (short
// title lines such as a bot's name come second), else the first non-empty one.
QString firstLine(const QString &body)
{
    const QString text =
        QTextDocumentFragment::fromMarkdown(cleanMarkup(body), QTextDocument::MarkdownDialectGitHub).toPlainText();
    QString fallback;
    for (const QString &line : text.split(QRegularExpression(QStringLiteral("[\\n\\x{2029}\\x{2028}]")))) {
        const QString t = line.simplified();
        if (t.isEmpty())
            continue;
        if (fallback.isEmpty())
            fallback = t;
        if (t.size() >= 30)
            return t;
    }
    return fallback;
}
} // namespace

Row DiffPane::makeCommentRow(const GitHubReview::Thread &t) const
{
    const GitHubReview::Comment &first = t.first();
    Row r;
    r.comment = true;
    r.threadId = first.id;
    r.commentStatus = first.status;
    r.commentAuthor = first.author;
    const bool drafting = m_draft && m_draft->threadId == first.id;
    if (drafting) {
        r.compose = true;
        r.composeText = m_draft->text;
        r.composeCursor = m_draft->cursor;
        r.composeBusy = m_draft->busy;
        r.composeFocus = m_draftFocus;
    }
    if (first.id == kNewThread) {
        // A new thread: just the editor.
        r.commentExpanded = true;
        const QString where = first.startLine ? tr("lines %1\u2013%2").arg(first.startLine).arg(first.line) : tr("line %1").arg(first.line);
        r.composeLabel = tr("New comment on %1 (%2 side)").arg(where, first.side == QLatin1String("LEFT") ? tr("old") : tr("new"));
        r.composeAction = tr("Comment");
        return r;
    }
    r.commentExpanded = m_expandedThreads.contains(first.id);
    if (r.commentExpanded) {
        // The text is only reserved space; the thread is drawn over it (see CodeView).
        r.commentHtml = threadHtml(t, &r.commentTips);
        r.composeLabel = tr("Reply to %1").arg(first.author);
        r.composeAction = tr("Reply");
        r.tooltip = tr("Right-click to reply.");
        return r;
    }
    r.compose = false; // collapsed: the draft waits
    // Collapsed: one line. Click it (or the arrow in the gutter) to read the thread.
    // Resolved threads are greyed, and say so first.
    r.commentDone = !GitHubReview::isOpen(first.status);
    int likes = 0;
    for (const GitHubReview::Comment &c : t)
        likes += c.likes;
    QString summary = QStringLiteral("\U0001F4AC %1 · %2").arg(first.author, GitHubReview::displayTime(first.createdAt));
    if (r.commentDone || first.status == GitHubReview::ThreadStatus::Pending)
        summary = QStringLiteral("%1%2 · ").arg(r.commentDone ? QStringLiteral("✓ ") : QString(),
                                                 GitHubReview::statusName(first.status))
                + summary;
    if (t.size() > 1)
        summary += t.size() == 2 ? tr(" · 1 reply") : tr(" · %1 replies").arg(t.size() - 1);
    if (likes > 0)
        summary += QStringLiteral(" · \U0001F44D %1").arg(likes);
    if (drafting)
        summary += tr(" · ✎ your reply");
    QString gist = firstLine(first.body);
    if (gist.size() > 110)
        gist = gist.left(108) + QStringLiteral("…");
    if (!gist.isEmpty())
        summary += QStringLiteral(" — ") + gist;
    r.text = summary;

    // The card's line: who, when, the state when it isn't simply open, counts, the gist.
    const QString muted = ReviewStyle::mix(palette().color(QPalette::Text), palette().color(QPalette::Base), 0.45).name();
    const QString main = r.commentDone ? muted : palette().color(QPalette::Text).name();
    QString html = QStringLiteral("<span style=\"color:%1\"><b>%2</b></span>").arg(main, first.author.toHtmlEscaped());
    html += QStringLiteral(" <span style=\"color:%1\">%2</span>").arg(muted, GitHubReview::displayTime(first.createdAt));
    if (first.status != GitHubReview::ThreadStatus::None && first.status != GitHubReview::ThreadStatus::Active)
        html += QStringLiteral("&nbsp; ") + ReviewStyle::pill(GitHubReview::statusName(first.status),
                                                            ReviewStyle::statusColor(first.status, Settings::isDarkTheme()));
    QStringList counts;
    if (t.size() > 1)
        counts << (t.size() == 2 ? tr("1 reply") : tr("%1 replies").arg(t.size() - 1));
    if (likes > 0)
        counts << QStringLiteral("\U0001F44D %1").arg(likes);
    if (drafting)
        counts << tr("✎ your reply");
    if (!counts.isEmpty())
        html += QStringLiteral(" <span style=\"color:%1\">&nbsp;·&nbsp; %2</span>").arg(muted, counts.join(QStringLiteral(" &nbsp;·&nbsp; ")));
    if (!gist.isEmpty())
        html += QStringLiteral(" <span style=\"color:%1\">&nbsp;—&nbsp; %2</span>").arg(main, gist.toHtmlEscaped());
    r.commentSummaryHtml = QStringLiteral("<span style=\"white-space:pre\">%1</span>").arg(html);
    r.tooltip = tr("Review comment by %1. Click to read it; right-click to reply.").arg(first.author);
    return r;
}

QString DiffPane::threadHtml(const GitHubReview::Thread &t, QHash<QString, QString> *tips) const
{
    // Built as a document so each comment's Markdown (and the HTML inside it, as Azure
    // DevOps bots write) is rendered properly, then handed to the card as HTML.
    QTextDocument doc;
    doc.setDocumentMargin(0);
    QTextCursor c(&doc);
    const QPalette pal = palette();
    const QColor base = pal.color(QPalette::Base), text = pal.color(QPalette::Text), link = pal.color(QPalette::Link);
    const QString muted = ReviewStyle::mix(text, base, 0.45).name();
    const QColor rule = makePalette().cardBorder;
    const GitHubReview::Comment &root = t.first();
    const bool reviewing = m_file.reviewEnabled;

    // The header: collapse arrow, state, where, how many.
    QString head = QStringLiteral("<a href=\"yadiff:collapse\" style=\"text-decoration:none\">▾</a>&nbsp;&nbsp;");
    if (tips)
        tips->insert(QStringLiteral("yadiff:collapse"), tr("Collapse the thread"));
    if (root.status != GitHubReview::ThreadStatus::None)
        head += ReviewStyle::pill(GitHubReview::statusName(root.status), ReviewStyle::statusColor(root.status, Settings::isDarkTheme()))
              + QStringLiteral("&nbsp;&nbsp;");
    QStringList where;
    where << (root.startLine > 0 && root.startLine < root.line ? tr("Lines %1–%2").arg(root.startLine).arg(root.line)
                                                                 : tr("Line %1").arg(root.line));
    where << (t.size() == 1 ? tr("1 comment") : tr("%1 comments").arg(t.size()));
    head += QStringLiteral("<span style=\"color:%1\">%2</span>").arg(muted, where.join(QStringLiteral(" · ")));
    c.insertHtml(head);

    QTextTableFormat table;
    table.setBorder(0);
    table.setBorderCollapse(true);
    table.setCellPadding(0);
    table.setCellSpacing(0);
    table.setWidth(QTextLength(QTextLength::PercentageLength, 100));
    table.setColumnWidthConstraints({QTextLength(QTextLength::FixedLength, 40), QTextLength(QTextLength::VariableLength, 0)});
    for (int i = 0; i < t.size(); ++i) {
        const GitHubReview::Comment &cm = t[i];
        c.insertBlock(QTextBlockFormat(), QTextCharFormat());
        table.setTopMargin(i == 0 ? 4 : 0);
        QTextTable *row = c.insertTable(1, 2, table);
        // A rule over each reply, across both columns.
        if (i > 0)
            for (int col = 0; col < 2; ++col) {
                QTextTableCellFormat cell;
                cell.setTopBorder(1);
                cell.setTopBorderBrush(rule);
                cell.setTopBorderStyle(QTextFrameFormat::BorderStyle_Solid);
                cell.setTopPadding(8);
                row->cellAt(0, col).setFormat(cell);
            }
        QTextCursor face = row->cellAt(0, 0).firstCursorPosition();
        QTextImageFormat img;
        img.setName(ReviewStyle::avatarUrl(cm.author));
        img.setWidth(28);
        img.setHeight(28);
        face.insertImage(img);

        QTextCursor body = row->cellAt(0, 1).firstCursorPosition();
        const QString who = QStringLiteral("<b>%1</b>").arg(cm.author.toHtmlEscaped());
        QString line = cm.url.isEmpty() ? who : QStringLiteral("<a href=\"%1\" style=\"text-decoration:none; color:%2\">%3</a>")
                                                    .arg(cm.url.toHtmlEscaped(), text.name(), who);
        line += QStringLiteral("&nbsp;&nbsp;<span style=\"color:%1\">%2</span>").arg(muted, GitHubReview::displayTime(cm.createdAt));
        body.insertHtml(line);
        QTextBlockFormat bodyFormat;
        bodyFormat.setTopMargin(3);
        body.insertBlock(bodyFormat, QTextCharFormat());
        body.insertFragment(QTextDocumentFragment::fromMarkdown(cleanMarkup(cm.body), QTextDocument::MarkdownDialectGitHub));

        // The upvote: a button with the count, coloured once it's yours.
        if (reviewing || cm.likes > 0) {
            QTextBlockFormat likeFormat;
            likeFormat.setTopMargin(4);
            body.insertBlock(likeFormat, QTextCharFormat());
            const QString label = cm.likes > 0 ? QStringLiteral("\U0001F44D&nbsp;%1").arg(cm.likes)
                                               : QStringLiteral("\U0001F44D&nbsp;%1").arg(tr("Upvote"));
            QString tip = cm.likedByMe ? tr("You upvoted this. Click to take it back.") : tr("Upvote");
            if (!cm.likedBy.isEmpty())
                tip = tr("Upvoted by %1").arg(cm.likedBy.join(QStringLiteral(", "))) + QStringLiteral("\n") + tip;
            const QColor bg = cm.likedByMe ? ReviewStyle::mix(base, link, 0.22) : ReviewStyle::mix(base, text, 0.11);
            const QString fg = cm.likedByMe ? link.name() : muted;
            const QString chip = QStringLiteral("<span style=\"background-color:%1; color:%2;%3\">&nbsp;%4&nbsp;</span>")
                                     .arg(bg.name(), fg, cm.likedByMe ? QStringLiteral(" font-weight:600;") : QString(), label);
            const QString href = QStringLiteral("yadiff:like/%1").arg(cm.id);
            if (tips)
                tips->insert(href, tip);
            body.insertHtml(reviewing ? QStringLiteral("<a href=\"%1\" style=\"text-decoration:none\">%2</a>").arg(href, chip) : chip);
        }
        c.movePosition(QTextCursor::End);
    }
    // Reply and resolve, unless a reply is being written.
    if (reviewing && !(m_draft && m_draft->threadId == root.id)) {
        QTextBlockFormat links;
        links.setTopMargin(8);
        c.insertBlock(links, QTextCharFormat());
        const QString button = QStringLiteral("<a href=\"yadiff:%1\" style=\"text-decoration:none\"><span style=\"background-color:%2; "
                                              "color:%3;\">&nbsp;&nbsp;%4&nbsp;&nbsp;</span></a>");
        const QString bg = ReviewStyle::mix(base, link, 0.13).name();
        QString html = button.arg(QStringLiteral("reply"), bg, link.name(), tr("Reply"));
        if (!m_file.threadStatuses.isEmpty()) {
            const bool open = GitHubReview::isOpen(root.status);
            html += QStringLiteral("&nbsp;&nbsp;")
                  + button.arg(open ? QStringLiteral("resolve") : QStringLiteral("reactivate"), bg, link.name(),
                               open ? tr("Resolve") : tr("Reactivate"));
        }
        c.insertHtml(html);
    }
    // Code (inline and fenced blocks) in the diff's monospace font; blocks on a shaded band.
    const QFont mono = Settings::font();
    QColor codeBg = text;
    codeBg.setAlpha(22);
    for (QTextBlock b = doc.begin(); b.isValid(); b = b.next()) {
        const bool fence = b.blockFormat().hasProperty(QTextFormat::BlockCodeFence);
        if (fence) {
            QTextCursor bc(b);
            QTextBlockFormat f = b.blockFormat();
            f.setBackground(codeBg);
            bc.setBlockFormat(f);
        }
        for (auto it = b.begin(); !it.atEnd(); ++it) {
            const QTextFragment frag = it.fragment();
            if (!fence && !frag.charFormat().fontFixedPitch())
                continue;
            QTextCursor fc(&doc);
            fc.setPosition(frag.position());
            fc.setPosition(frag.position() + frag.length(), QTextCursor::KeepAnchor);
            QTextCharFormat cf;
            cf.setFontFamilies({mono.family()});
            cf.setFontPointSize(std::max(7.0, mono.pointSizeF() * 0.95));
            if (!fence)
                cf.setBackground(codeBg);
            fc.mergeCharFormat(cf);
        }
    }
    return doc.toHtml();
}

void DiffPane::toggleThread(qint64 threadId)
{
    if (threadId == kNewThread)
        return;
    if (!m_expandedThreads.remove(threadId))
        m_expandedThreads.insert(threadId);
    rebuildKeepingScroll();
}

void DiffPane::rebuildKeepingScroll()
{
    CodeView *v = activeView();
    const int top = v->verticalScrollBar()->value();
    rebuild();
    v->verticalScrollBar()->setValue(top);
}

void DiffPane::threadAction(qint64 threadId, const QString &action)
{
    if (action == QLatin1String("reply"))
        startReply(threadId);
    else if (action == QLatin1String("resolve"))
        emit threadStatusRequested(threadId, GitHubReview::ThreadStatus::Resolved);
    else if (action == QLatin1String("reactivate"))
        emit threadStatusRequested(threadId, GitHubReview::ThreadStatus::Active);
    else if (action.startsWith(QLatin1String("like/")))
        toggleLike(action.mid(5).toLongLong());
}

void DiffPane::toggleLike(qint64 commentId)
{
    for (const GitHubReview::Thread &t : std::as_const(m_file.threads))
        for (const GitHubReview::Comment &c : t)
            if (c.id == commentId) {
                emit likeRequested(commentId, !c.likedByMe);
                return;
            }
}

bool DiffPane::replaceDraft()
{
    // One comment at a time: a draft being posted stays, one with text is given up only on request.
    if (!m_draft)
        return true;
    if (m_draft->busy) {
        emit hint(tr("Still posting the last comment"));
        return false;
    }
    if (!m_draft->text.trimmed().isEmpty()
        && QMessageBox::question(this, tr("Review comment"), tr("Discard the comment you are writing?")) != QMessageBox::Yes)
        return false;
    m_draft.reset();
    return true;
}

void DiffPane::startReply(qint64 threadId)
{
    if (m_draft && m_draft->threadId == threadId) { // already replying: show it
        m_draft->focus = true;
    } else {
        if (!replaceDraft())
            return;
        m_draft.emplace();
        m_draft->threadId = threadId;
    }
    m_expandedThreads.insert(threadId);
    indexThreads();
    rebuildKeepingScroll();
}

void DiffPane::startComment(const QString &path, const QString &side, int line, int startLine)
{
    if (!replaceDraft())
        return;
    GitHubReview::Comment anchor;
    anchor.id = kNewThread;
    anchor.path = path;
    anchor.side = side;
    anchor.line = line;
    anchor.startLine = startLine;
    m_draftThread = {anchor};
    m_draft.emplace();
    m_draft->threadId = kNewThread;
    indexThreads();
    rebuildKeepingScroll();
}

void DiffPane::submitDraft(qint64 threadId, const QString &text)
{
    if (!m_draft || m_draft->threadId != threadId || m_draft->busy)
        return;
    m_draft->text = text;
    m_draft->busy = true;
    if (threadId != kNewThread) {
        emit replySubmitted(threadId, text);
        return;
    }
    const GitHubReview::Comment &c = m_draftThread.first();
    emit commentSubmitted(c.path, c.side, c.line, c.startLine, text);
}

void DiffPane::cancelDraft()
{
    if (!m_draft || m_draft->busy)
        return;
    if (!m_draft->text.trimmed().isEmpty()
        && QMessageBox::question(this, tr("Review comment"), tr("Discard the comment you are writing?")) != QMessageBox::Yes)
        return;
    m_draft.reset();
    indexThreads();
    rebuildKeepingScroll();
    activeView()->setFocus();
}

void DiffPane::draftPosted(qint64 threadId)
{
    // The caller shows the posted comment with setThreads().
    m_draft.reset();
    if (threadId)
        m_expandedThreads.insert(threadId);
    indexThreads();
}

void DiffPane::draftFailed()
{
    if (!m_draft)
        return;
    m_draft->busy = false;
    m_draft->focus = true;
    if (m_hasDiff)
        rebuildKeepingScroll();
}

void DiffPane::setCommentsExpanded(bool expanded)
{
    m_expandedThreads.clear();
    if (expanded)
        for (const GitHubReview::Thread &t : std::as_const(m_file.threads))
            m_expandedThreads.insert(t.first().id);
    if (!m_hasDiff || m_file.threads.isEmpty())
        return;
    CodeView *v = activeView();
    const int top = v->verticalScrollBar()->value();
    rebuild();
    v->verticalScrollBar()->setValue(top);
}

void DiffPane::applyCommentHeights()
{
    // Expanded threads reserve exactly the height their text needs, on both sides.
    auto apply = [](CodeView *v, CodeView *other) {
        const QVector<Row> &rows = v->rows();
        for (int i = 0; i < rows.size(); ++i) {
            if (!rows[i].comment)
                continue;
            const int lines = v->commentLinesNeeded(i);
            v->setRowLineCount(i, lines);
            if (other)
                other->setRowLineCount(i, lines);
        }
    };
    if (m_mode == Mode::Inline) {
        apply(m_inline, nullptr);
    } else {
        apply(m_left, m_right);
        apply(m_right, m_left);
    }
}

void DiffPane::relayout()
{
    applyCommentHeights();
    applyWrapPadding();
}

Row DiffPane::makeSpacerRow(const Row &comment) const
{
    // Opposite a comment: an empty row, resized to match when the thread is expanded.
    Q_UNUSED(comment);
    Row r;
    r.filler = true;
    return r;
}

bool DiffPane::nearChange(int lineIndex) const
{
    // GitHub only accepts comments inside its diff hunks (3 lines of context).
    for (const Chunk &c : m_file.diff.chunks)
        if (lineIndex >= c.first - 3 && lineIndex <= c.last + 3)
            return true;
    return false;
}

void DiffPane::showMessage(const QString &title, const QString &message)
{
    m_showAnyway->setVisible(false);
    if (isEditing())
        m_right->setEditing(false);
    m_file = FileView();
    m_hasDiff = false;
    m_current = -1;
    m_matches.clear();
    m_currentMatch = -1;
    m_title->setText(title);
    m_message->setText(message);
    m_stack->setCurrentIndex(2);
    m_overview->setRows({}, {});
    emit currentChangeChanged(-1, 0);
    emit searchResultsChanged(0, -1);
}

void DiffPane::setMode(Mode mode)
{
    if (m_mode == mode)
        return;
    m_mode = mode;
    emit modeChanged(mode);
    if (!m_hasDiff)
        return;
    const int keep = m_current;
    rebuild();
    if (keep >= 0)
        showChange(keep);
}

void DiffPane::applySettings()
{
    if (!m_hasDiff)
        return;
    const int keep = m_current;
    rebuild();
    if (keep >= 0)
        showChange(keep);
}

void DiffPane::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    // The rows cache the palette's colours (the gutter, folds, fillers). A new theme
    // reaches this widget after MainWindow has already rebuilt with the old palette, so
    // rebuild again once it has.
    if (event->type() == QEvent::PaletteChange)
        applySettings();
}

void DiffPane::setCollapseUnchanged(bool on)
{
    if (m_collapse == on)
        return;
    m_collapse = on;
    m_expanded.clear();
    applySettings();
}

void DiffPane::expandAll()
{
    if (!m_collapse || !m_hasDiff)
        return;
    for (int key : std::as_const(m_foldOfLine))
        if (key >= 0)
            m_expanded.insert(key);
    applySettings();
}

void DiffPane::expandFold(int foldKey)
{
    if (foldKey < 0)
        return;
    CodeView *v = activeView();
    const int top = v->verticalScrollBar()->value();
    m_expanded.insert(foldKey);
    rebuild();
    if (m_current >= 0) {
        const auto &ranges = m_mode == Mode::Inline ? m_inlineChunkRows : m_sideChunkRows;
        if (m_current < ranges.size())
            for (CodeView *cv : {m_inline, m_left, m_right})
                cv->setCurrentRange(ranges[m_current].first, ranges[m_current].second);
    }
    v->verticalScrollBar()->setValue(top);
}

void DiffPane::setShowWhitespace(bool on)
{
    m_showWhitespace = on;
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setShowWhitespace(on);
}

void DiffPane::setWordWrap(bool on)
{
    m_wrap = on;
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setWordWrap(on);
    scheduleWrapPadding();
}

void DiffPane::setLanguageOverride(const QString &language)
{
    m_languageOverride = language;
    applySyntax();
}

QString DiffPane::detectedLanguage() const
{
    return Syntax::detect(m_file.fileName);
}

QString DiffPane::effectiveLanguage() const
{
    if (m_languageOverride == QLatin1String("-"))
        return {}; // explicitly "None"
    return m_languageOverride.isEmpty() ? detectedLanguage() : m_languageOverride;
}

void DiffPane::applySyntax()
{
    // Highlighting very large documents makes the UI sluggish; skip it there.
    const bool tooBig = m_file.diff.lines.size() > 30000;
    const QString lang = m_hasDiff && !tooBig && m_syntaxEnabled ? effectiveLanguage() : QString();
    const bool dark = Settings::isDarkTheme();
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setSyntax(lang, dark);
}

void DiffPane::rebuild()
{
    // A comment editor that has the focus gets it back in the new rows.
    m_draftFocus = m_draft && (m_draft->focus || m_inline->composerHasFocus() || m_left->composerHasFocus() || m_right->composerHasFocus());
    if (m_draft)
        m_draft->focus = false;
    const ViewPalette pal = makePalette();
    QFont font = Settings::font();
    if (m_zoom != 100)
        font.setPointSizeF(std::max(4.0, font.pointSizeF() * m_zoom / 100.0));
    const int tab = Settings::tabWidth();
    const FileDiff &d = m_file.diff;
    const int n = int(d.lines.size());
    const bool folding = m_collapse && !isEditing();
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setBlame(m_file.oldBlame, m_file.newBlame);

    m_inlineChunkRows.clear();
    m_sideChunkRows.clear();
    m_inlineRowOfLine.fill(-1, n);
    m_leftRowOfLine.fill(-1, n);
    m_rightRowOfLine.fill(-1, n);
    m_foldOfLine.fill(-1, n);

    // Splits an unchanged run [s, e] into shown head, hidden middle and shown tail.
    struct RunPlan {
        int headEnd, hiddenFirst, hiddenCount;
    };
    auto plan = [&](int s, int e) -> RunPlan {
        const int len = e - s + 1;
        if (!folding)
            return {e, -1, 0};
        const int head = s == 0 ? 0 : m_context;
        const int tail = e == n - 1 ? 0 : m_context;
        const int hidden = len - head - tail;
        if (hidden < 2 || m_expanded.contains(s + head))
            return {e, -1, 0};
        for (int k = s + head; k < s + head + hidden; ++k)
            if (m_threadsAt.contains(k))
                return {e, -1, 0}; // keep review comments visible
        for (int i = s + head; i < s + head + hidden; ++i)
            m_foldOfLine[i] = s + head;
        return {s + head - 1, s + head, hidden};
    };

    // Chunks are the runs of changed lines that have a line that counts.
    QSet<int> chunkStarts;
    for (const Chunk &c : d.chunks)
        chunkStarts.insert(c.first);
    auto startsChunk = [&](int line) { return chunkStarts.contains(line); };

    if (m_mode == Mode::Inline) {
        QVector<Row> rows;
        rows.reserve(n);
        int i = 0;
        while (i < n) {
            if (d.lines[i].kind == LineKind::Equal) {
                int e = i;
                while (e + 1 < n && d.lines[e + 1].kind == LineKind::Equal)
                    ++e;
                const RunPlan p = plan(i, e);
                for (int k = i; k <= e; ++k) {
                    if (p.hiddenCount && k >= p.hiddenFirst && k < p.hiddenFirst + p.hiddenCount) {
                        if (k == p.hiddenFirst)
                            rows.push_back(makeFoldRow(p.hiddenFirst, p.hiddenCount));
                        continue;
                    }
                    m_inlineRowOfLine[k] = int(rows.size());
                    rows.push_back(makeRow(k));
                    for (int t : m_threadsAt.value(k))
                        rows.push_back(makeCommentRow(threadAt(t)));
                }
                i = e + 1;
                continue;
            }
            const int start = int(rows.size());
            const bool isChunk = startsChunk(i); // runs of only unimportant lines aren't changes
            while (i < n && d.lines[i].kind != LineKind::Equal) {
                m_inlineRowOfLine[i] = int(rows.size());
                rows.push_back(makeRow(i));
                for (int t : m_threadsAt.value(i))
                    rows.push_back(makeCommentRow(threadAt(t)));
                ++i;
            }
            if (isChunk)
                m_inlineChunkRows.push_back({start, int(rows.size()) - 1});
        }
        m_inline->setRows(rows, pal, font, tab);
        m_stack->setCurrentIndex(0);
    } else {
        QVector<Row> left, right;
        left.reserve(n);
        right.reserve(n);
        Row filler;
        filler.filler = true;
        // Review threads go under their line, on their side, with a spacer opposite.
        auto addThreads = [&](int lineIndex) {
            for (int t : m_threadsAt.value(lineIndex)) {
                const Row c = makeCommentRow(threadAt(t));
                const Row sp = makeSpacerRow(c);
                const bool onLeft = threadAt(t).first().side == QLatin1String("LEFT");
                left.push_back(onLeft ? c : sp);
                right.push_back(onLeft ? sp : c);
            }
        };
        int i = 0;
        while (i < n) {
            if (d.lines[i].kind == LineKind::Equal) {
                int e = i;
                while (e + 1 < n && d.lines[e + 1].kind == LineKind::Equal)
                    ++e;
                const RunPlan p = plan(i, e);
                for (int k = i; k <= e; ++k) {
                    if (p.hiddenCount && k >= p.hiddenFirst && k < p.hiddenFirst + p.hiddenCount) {
                        if (k == p.hiddenFirst) {
                            const Row fold = makeFoldRow(p.hiddenFirst, p.hiddenCount);
                            left.push_back(fold);
                            right.push_back(fold);
                        }
                        continue;
                    }
                    m_leftRowOfLine[k] = int(left.size());
                    m_rightRowOfLine[k] = int(right.size());
                    const Row r = makeRow(k);
                    Row l = r;
                    if (!m_file.diff.lines[k].oldText.isNull())
                        l.text = m_file.diff.lines[k].oldText; // differs only in ignored ways
                    left.push_back(l);
                    right.push_back(r);
                    addThreads(k);
                }
                i = e + 1;
                continue;
            }
            QVector<int> removed, added;
            const bool isChunk = startsChunk(i);
            while (i < n && d.lines[i].kind != LineKind::Equal) {
                (d.lines[i].kind == LineKind::Removed ? removed : added).push_back(i);
                ++i;
            }
            const int startRow = int(left.size());
            // Lay out unpaired lines stacked, and put each similar (edited) pair on one row.
            auto emitRows = [&](qsizetype rFrom, qsizetype rTo, qsizetype aFrom, qsizetype aTo) {
                const qsizetype count = std::max(rTo - rFrom, aTo - aFrom);
                for (qsizetype k = 0; k < count; ++k) {
                    if (rFrom + k < rTo) {
                        m_leftRowOfLine[removed[rFrom + k]] = int(left.size());
                        left.push_back(makeRow(removed[rFrom + k]));
                    } else {
                        left.push_back(filler);
                    }
                    if (aFrom + k < aTo) {
                        m_rightRowOfLine[added[aFrom + k]] = int(right.size());
                        right.push_back(makeRow(added[aFrom + k]));
                    } else {
                        right.push_back(filler);
                    }
                    if (rFrom + k < rTo)
                        addThreads(removed[rFrom + k]);
                    if (aFrom + k < aTo)
                        addThreads(added[aFrom + k]);
                }
            };
            qsizetype r = 0, a = 0;
            for (qsizetype ri = 0; ri < removed.size(); ++ri) {
                const int partner = d.lines[removed[ri]].pair;
                if (partner < 0)
                    continue;
                const qsizetype ai = added.indexOf(partner, a);
                if (ai < 0)
                    continue;
                emitRows(r, ri, a, ai);
                emitRows(ri, ri + 1, ai, ai + 1);
                r = ri + 1;
                a = ai + 1;
            }
            emitRows(r, removed.size(), a, added.size());
            if (isChunk)
                m_sideChunkRows.push_back({startRow, int(left.size()) - 1});
        }
        m_left->setRows(left, pal, font, tab);
        m_right->setRows(right, pal, font, tab);
        m_stack->setCurrentIndex(1);
    }
    if (showsTable())
        m_stack->setCurrentIndex(4); // the text views stay ready behind it
    applySyntax();
    for (CodeView *v : {m_inline, m_left, m_right}) {
        v->setShowWhitespace(m_showWhitespace);
        v->setShowLineNumbers(m_lineNumbers);
        v->setHighlightClickedWord(m_clickWord);
        v->setWordWrap(m_wrap);
    }
    m_overview->setColors(Settings::emphasis(pal.added), Settings::emphasis(pal.removed), pal.movedEmph,
                          pal.currentMatch);
    applyCommentHeights();
    updateOverview();
    applySearchHighlights();
    if (!m_highlightedWord.isEmpty())
        highlightWord(m_highlightedWord);
    scheduleWrapPadding();
}

void DiffPane::updateOverview()
{
    QVector<OverviewBar::Mark> left, right;
    if (m_mode == Mode::Inline) {
        for (const Row &r : m_inline->rows())
            left << markFor(r);
        m_overview->setRows(left, left);
    } else {
        for (const Row &r : m_left->rows())
            left << markFor(r);
        for (const Row &r : m_right->rows())
            right << markFor(r);
        m_overview->setRows(left, right);
    }
    updateVisibleRange();
}

void DiffPane::updateVisibleRange()
{
    CodeView *v = activeView();
    const int visible = v->viewport()->height() / std::max(1, v->fontMetrics().lineSpacing());
    m_overview->setVisibleRange(v->topRow(), visible);
}

void DiffPane::scheduleWrapPadding()
{
    if (m_hasDiff)
        m_wrapTimer->start(); // comment heights and (side by side) wrap padding
}

void DiffPane::applyWrapPadding()
{
    if (m_mode != Mode::SideBySide || isEditing())
        return;
    const int rows = int(std::min(m_left->rows().size(), m_right->rows().size()));
    if (!m_wrap) {
        m_left->setWrapPadding({});
        m_right->setWrapPadding({});
        return;
    }
    const int top = m_right->topRow();
    QVector<int> padLeft(rows, 0), padRight(rows, 0);
    for (int i = 0; i < rows; ++i) {
        const int a = m_left->naturalLineCount(i);
        const int b = m_right->naturalLineCount(i);
        padLeft[i] = std::max(0, b - a);
        padRight[i] = std::max(0, a - b);
    }
    m_left->setWrapPadding(padLeft);
    m_right->setWrapPadding(padRight);
    // Keep the same row at the top after the line counts changed.
    const QTextBlock b = m_right->document()->findBlockByNumber(top);
    if (b.isValid())
        m_right->verticalScrollBar()->setValue(b.firstLineNumber());
    applySearchHighlights();
}

void DiffPane::showChange(int index)
{
    const auto &ranges = m_mode == Mode::Inline ? m_inlineChunkRows : m_sideChunkRows;
    if (index < 0 || index >= ranges.size())
        return;
    m_current = index;
    const auto [first, last] = ranges[index];
    if (m_mode == Mode::Inline) {
        m_inline->setCurrentRange(first, last);
        m_inline->scrollToRow(first);
    } else {
        m_left->setCurrentRange(first, last);
        m_right->setCurrentRange(first, last);
        m_right->scrollToRow(first);
        m_left->verticalScrollBar()->setValue(m_right->verticalScrollBar()->value());
    }
    m_overview->setCurrentRange(first, last);
    emit currentChangeChanged(m_current, changeCount());
}

void DiffPane::placeCursorAt(int row)
{
    const auto &ranges = m_mode == Mode::Inline ? m_inlineChunkRows : m_sideChunkRows;
    if (!m_hasDiff || ranges.isEmpty())
        return;
    int above = 0;
    while (above < ranges.size() && ranges[above].second < row)
        ++above;
    if (above < ranges.size() && ranges[above].first <= row) {
        // On a change: it becomes the current one, without scrolling.
        m_current = above;
        const auto [first, last] = ranges[above];
        for (CodeView *cv : {m_inline, m_left, m_right})
            cv->setCurrentRange(first, last);
        m_overview->setCurrentRange(first, last);
    } else {
        m_current = -1;
        m_changesAbove = above;
        for (CodeView *cv : {m_inline, m_left, m_right})
            cv->setCurrentRange(-1, -1);
        m_overview->setCurrentRange(-1, -1);
    }
    emit currentChangeChanged(m_current, changeCount());
}

void DiffPane::setTableView(bool on)
{
    if (m_tableView == on)
        return;
    m_tableView = on;
    if (m_hasDiff && m_file.isTable)
        setFile(FileView(m_file)); // shows the other view
}

bool DiffPane::nextChange()
{
    if (showsTable())
        return m_table->nextChange();
    const int next = m_current >= 0 ? m_current + 1 : m_changesAbove;
    if (next >= changeCount())
        return false;
    showChange(next);
    return true;
}

bool DiffPane::prevChange()
{
    if (showsTable())
        return m_table->prevChange();
    const int prev = m_current >= 0 ? m_current - 1 : m_changesAbove - 1;
    if (prev < 0)
        return false;
    showChange(prev);
    return true;
}

void DiffPane::goToFirstChange()
{
    if (showsTable()) {
        m_table->goToChange(0);
        return;
    }
    if (changeCount() > 0)
        showChange(0);
}

void DiffPane::goToLastChange()
{
    if (showsTable()) {
        m_table->goToChange(m_table->changeCount() - 1);
        return;
    }
    if (changeCount() > 0)
        showChange(changeCount() - 1);
}

void DiffPane::goToChange(int index)
{
    if (changeCount() > 0)
        showChange(std::clamp(index, 0, changeCount() - 1));
}

// ---- Search ---------------------------------------------------------------

bool DiffPane::hasSelection() const
{
    for (CodeView *v : {m_inline, m_left, m_right})
        if (v->isVisible() && v->textCursor().hasSelection())
            return true;
    return false;
}

bool DiffPane::hasSearchSelection() const
{
    return hasSelection() || (m_selView && m_selView->isVisible());
}

QString DiffPane::selectedWord() const
{
    for (CodeView *v : {m_inline, m_left, m_right}) {
        if (!v->isVisible() || !v->textCursor().hasSelection())
            continue;
        const QString text = v->textCursor().selectedText();
        if (!text.contains(QChar::ParagraphSeparator) && !text.contains(u'\n') && !text.trimmed().isEmpty())
            return text;
    }
    return {};
}

void DiffPane::setSearch(const SearchQuery &query, SearchScope scope)
{
    m_query = query;
    m_scope = scope;
    // Start from the cursor: the first match at or after it, so a selected word that is
    // also the search text is the current match.
    CodeView *at = nullptr;
    for (CodeView *v : {m_inline, m_left, m_right})
        if (v->isVisible() && v->textCursor().hasSelection() && (!at || v->hasFocus()))
            at = v;
    if (!at && m_cursorView && m_cursorView->isVisible())
        at = m_cursorView; // where the last match put the cursor
    if (!at)
        at = activeView();
    const QTextCursor atCursor = at ? at->textCursor() : QTextCursor();
    if (scope == SearchScope::Selection) {
        // Remember the selection now: moving to a match replaces the text cursor, so
        // the next keystroke in the find bar searches the selection remembered here.
        CodeView *focused = nullptr;
        for (CodeView *v : {m_inline, m_left, m_right})
            if (v->isVisible() && v->textCursor().hasSelection() && (!focused || v->hasFocus()))
                focused = v;
        if (focused) {
            m_selView = focused;
            m_selStart = focused->textCursor().selectionStart();
            m_selEnd = focused->textCursor().selectionEnd();
        }
    }
    recomputeMatches();
    if (m_matches.isEmpty())
        return;
    int first = 0;
    if (at && scope == SearchScope::File) {
        const QVector<int> &rowOf = at == m_inline ? m_inlineRowOfLine : at == m_left ? m_leftRowOfLine : m_rightRowOfLine;
        for (int i = 0; i < m_matches.size(); ++i) {
            const int row = rowOf.value(m_matches[i].lineIndex, -1);
            if (row < 0)
                continue;
            // A selection starts at the match; a bare cursor sits after the match it
            // reached (so typing more of the search text stays on it).
            const int start = at->document()->findBlockByNumber(row).position() + m_matches[i].span.start;
            if (atCursor.hasSelection() ? start >= atCursor.selectionStart()
                                        : start + m_matches[i].span.length >= atCursor.position()) {
                first = i;
                break;
            }
        }
    }
    revealMatch(first);
}

void DiffPane::clearSearch()
{
    m_query = SearchQuery();
    m_matches.clear();
    m_currentMatch = -1;
    applySearchHighlights();
    emit searchResultsChanged(0, -1);
}

void DiffPane::recomputeMatches()
{
    m_matches.clear();
    m_currentMatch = -1;
    if (m_hasDiff && m_query.isValid()) {
        const QVector<LineMatch> all = findInDiff(m_file.diff, m_query);
        if (m_scope == SearchScope::Selection) {
            if (m_selView) {
                // Keep matches whose characters lie inside the remembered selection.
                const QVector<int> &rowOf = m_selView == m_inline ? m_inlineRowOfLine
                                            : m_selView == m_left ? m_leftRowOfLine
                                                                  : m_rightRowOfLine;
                for (const LineMatch &m : all) {
                    const int row = rowOf.value(m.lineIndex, -1);
                    if (row < 0)
                        continue;
                    const QTextBlock b = m_selView->document()->findBlockByNumber(row);
                    const int pos = b.position() + m.span.start;
                    if (pos >= m_selStart && pos + m.span.length <= m_selEnd)
                        m_matches.push_back(m);
                }
            }
        } else {
            m_matches = all;
        }
    }
    applySearchHighlights();
    emit searchResultsChanged(int(m_matches.size()), m_currentMatch);
}

void DiffPane::applySearchHighlights()
{
    QVector<ViewHit> inlineHits, leftHits, rightHits;
    int curInline = -1, curLeft = -1, curRight = -1;
    QVector<int> overviewRows;
    for (int i = 0; i < m_matches.size(); ++i) {
        const LineMatch &m = m_matches[i];
        const LineKind kind = m_file.diff.lines[m.lineIndex].kind;
        if (m_mode == Mode::Inline) {
            const int row = m_inlineRowOfLine.value(m.lineIndex, -1);
            if (row < 0)
                continue;
            if (i == m_currentMatch)
                curInline = int(inlineHits.size());
            inlineHits.push_back({row, m.span.start, m.span.length});
            overviewRows << row;
        } else {
            const int lrow = kind != LineKind::Added ? m_leftRowOfLine.value(m.lineIndex, -1) : -1;
            const int rrow = kind != LineKind::Removed ? m_rightRowOfLine.value(m.lineIndex, -1) : -1;
            if (lrow >= 0) {
                if (i == m_currentMatch)
                    curLeft = int(leftHits.size());
                leftHits.push_back({lrow, m.span.start, m.span.length});
            }
            if (rrow >= 0) {
                if (i == m_currentMatch)
                    curRight = int(rightHits.size());
                rightHits.push_back({rrow, m.span.start, m.span.length});
            }
            if (lrow >= 0 || rrow >= 0)
                overviewRows << std::max(lrow, rrow);
        }
    }
    m_inline->setSearchHits(inlineHits, curInline);
    m_left->setSearchHits(leftHits, curLeft);
    m_right->setSearchHits(rightHits, curRight);
    m_overview->setMatchRows(overviewRows);
}

void DiffPane::revealMatch(int index)
{
    if (index < 0 || index >= m_matches.size())
        return;
    m_currentMatch = index;
    const LineMatch &m = m_matches[index];
    // A match inside a collapsed region opens that region first.
    if (const int fold = m_foldOfLine.value(m.lineIndex, -1); fold >= 0) {
        m_expanded.insert(fold);
        rebuild();
    }
    const LineKind kind = m_file.diff.lines[m.lineIndex].kind;
    CodeView *v = m_inline;
    int row = m_inlineRowOfLine.value(m.lineIndex, -1);
    if (m_mode == Mode::SideBySide) {
        // The side the line is on; an unchanged line is on both, so the one shown. A
        // changed line on the hidden side brings both sides back.
        bool onLeft = kind == LineKind::Removed;
        if (kind == LineKind::Equal && m_paneVisibility != 0)
            onLeft = m_paneVisibility == 1;
        else if (m_paneVisibility == (onLeft ? 2 : 1)) {
            setPaneVisibility(0);
            emit paneVisibilityChanged(0);
            emit hint(onLeft ? tr("Showing both sides: the match is on the left")
                             : tr("Showing both sides: the match is on the right"));
        }
        v = onLeft ? m_left : m_right;
        row = (onLeft ? m_leftRowOfLine : m_rightRowOfLine).value(m.lineIndex, -1);
    }
    if (row >= 0) {
        if (m_mode == Mode::SideBySide) {
            CodeView *other = v == m_left ? m_right : m_left;
            v->scrollToRow(row);
            other->verticalScrollBar()->setValue(v->verticalScrollBar()->value());
        } else {
            v->scrollToRow(row);
        }
        // Bring the match into view horizontally too.
        const QTextBlock b = v->document()->findBlockByNumber(row);
        QTextCursor c(b);
        c.setPosition(b.position() + m.span.start + m.span.length);
        if (!v->isEditing()) {
            v->setTextCursor(c);
            m_cursorView = v;
        }
        v->ensureCursorVisible();
    }
    applySearchHighlights();
    emit searchResultsChanged(int(m_matches.size()), m_currentMatch);
}

bool DiffPane::nextMatch(bool wrap)
{
    if (m_matches.isEmpty())
        return false;
    if (m_currentMatch + 1 >= m_matches.size()) {
        if (!wrap)
            return false;
        revealMatch(0);
        return true;
    }
    revealMatch(m_currentMatch + 1);
    return true;
}

bool DiffPane::prevMatch(bool wrap)
{
    if (m_matches.isEmpty())
        return false;
    if (m_currentMatch <= 0) {
        if (!wrap)
            return false;
        revealMatch(int(m_matches.size()) - 1);
        return true;
    }
    revealMatch(m_currentMatch - 1);
    return true;
}

void DiffPane::goToMatch(int index)
{
    if (!m_matches.isEmpty())
        revealMatch(index < 0 ? int(m_matches.size()) - 1 : std::min(index, int(m_matches.size()) - 1));
}

// ---- Editing --------------------------------------------------------------

void DiffPane::setEditing(bool on)
{
    if (on == isEditing() || (on && !canEdit()))
        return;
    if (on) {
        const int keep = m_current;
        const int top = m_right->verticalScrollBar()->value();
        if (m_mode != Mode::SideBySide) {
            m_mode = Mode::SideBySide;
            emit modeChanged(m_mode);
        }
        // Editing needs every line present: rebuild without folds or wrap padding.
        const bool collapse = m_collapse;
        m_collapse = false;
        rebuild();
        m_collapse = collapse;
        m_right->setWrapPadding({});
        m_left->setWrapPadding({});
        m_right->setEditing(true);
        if (keep >= 0)
            showChange(keep);
        else
            m_right->verticalScrollBar()->setValue(top);
        m_right->setFocus();
    } else {
        m_right->setEditing(false);
        rebuild();
    }
}

bool DiffPane::isEditing() const
{
    return m_right->isEditing();
}

bool DiffPane::isModified() const
{
    return m_right->isModified();
}

QStringList DiffPane::editedLines() const
{
    return m_right->editedLines();
}

// ---- Context menu and moves ----------------------------------------------

int DiffPane::chunkAtRow(CodeView *view, int row) const
{
    if (row < 0)
        return -1;
    const auto &ranges = view == m_inline ? m_inlineChunkRows : m_sideChunkRows;
    for (int c = 0; c < ranges.size(); ++c)
        if (row >= ranges[c].first && row <= ranges[c].second)
            return c;
    return -1;
}

QVector<int> DiffPane::chunkLines(int chunk) const
{
    QVector<int> out;
    if (chunk < 0 || chunk >= m_file.diff.chunks.size())
        return out;
    for (int i = m_file.diff.chunks[chunk].first; i <= m_file.diff.chunks[chunk].last; ++i)
        out << i;
    return out;
}

QVector<int> DiffPane::selectedChangedLines() const
{
    // Side by side, a selection on either side takes whole rows: both sides' lines.
    CodeView *v = focusedView();
    const auto [a, b] = v->selectedRows();
    QVector<int> out;
    if (a < 0)
        return out;
    QList<CodeView *> views{v};
    if (m_mode == Mode::SideBySide)
        views = {m_left, m_right};
    for (int row = a; row <= b; ++row)
        for (CodeView *cv : views)
            if (row < cv->rows().size()) {
                const int i = cv->rows()[row].lineIndex;
                if (i >= 0 && m_file.diff.lines[i].kind != LineKind::Equal && !out.contains(i))
                    out << i;
            }
    std::sort(out.begin(), out.end());
    return out;
}

QVector<int> DiffPane::linesForLineOp() const
{
    const QVector<int> sel = selectedChangedLines();
    return sel.isEmpty() ? chunkLines(m_current) : sel;
}

void DiffPane::addLineOpActions(QMenu &menu, int chunk)
{
    if (m_file.lineOps.isEmpty() || isEditing())
        return;
    menu.addSeparator();
    const QVector<int> sel = selectedChangedLines();
    const QVector<int> hunk = chunkLines(chunk);
    auto add = [&](GitRepo::LineOp op, const QString &hunkText, const QString &linesText) {
        if (!m_file.lineOps.contains(op))
            return;
        QAction *h = menu.addAction(hunkText, this, [this, op, hunk] { emit lineOpRequested(op, hunk); });
        h->setEnabled(!hunk.isEmpty());
        if (!sel.isEmpty())
            menu.addAction(linesText.arg(sel.size()), this, [this, op, sel] { emit lineOpRequested(op, sel); });
    };
    add(GitRepo::LineOp::Stage, tr("S&tage this change"), tr("Stage selected lines (%1)"));
    add(GitRepo::LineOp::Unstage, tr("&Unstage this change"), tr("Unstage selected lines (%1)"));
    add(GitRepo::LineOp::Discard, tr("Discard this change\u2026"), tr("Discard selected lines (%1)\u2026"));
}

void DiffPane::addAlignmentActions(QMenu &menu, CodeView *view, int row)
{
    // Manual alignment: pick a line on one side, then the line it should line up with.
    if (isEditing() || m_file.diff.lines.isEmpty())
        return;
    menu.addSeparator();
    const Row *r = row >= 0 && row < view->rows().size() ? &view->rows()[row] : nullptr;
    bool leftSide = view == m_left;
    int no = 0;
    if (r && r->lineIndex >= 0) {
        if (view == m_inline) {
            if (r->kind != LineKind::Equal) {
                leftSide = r->kind == LineKind::Removed;
                no = leftSide ? r->oldNo : r->newNo;
            }
        } else {
            no = leftSide ? r->oldNo : r->newNo;
        }
    }
    const QString sideName = leftSide ? tr("left") : tr("right");
    if (m_alignPending.line > 0 && m_alignPending.left != leftSide && no > 0) {
        const int oldLine = leftSide ? no : m_alignPending.line;
        const int newLine = leftSide ? m_alignPending.line : no;
        menu.addAction(tr("A&lign with %1 line %2").arg(m_alignPending.left ? tr("left") : tr("right"))
                           .arg(m_alignPending.line),
                       this, [this, oldLine, newLine] {
                           m_alignPending = {};
                           emit alignRequested(oldLine, newLine);
                       });
    } else {
        QAction *start = menu.addAction(tr("A&lign this line with…"), this, [this, leftSide, no, sideName] {
            m_alignPending = {leftSide, no};
            emit hint(tr("Right-click the line on the other side that %1 line %2 should line up with, and choose "
                         "Align.")
                          .arg(sideName)
                          .arg(no));
        });
        start->setEnabled(no > 0);
        start->setStatusTip(tr("Line this line up with a line on the other side, and compare the rest around it"));
    }
    if (m_alignPending.line > 0)
        menu.addAction(tr("Cancel alignment"), this, [this] { m_alignPending = {}; });
    bool anchored = false;
    for (const DiffLine &l : m_file.diff.lines)
        anchored |= l.anchored;
    if (anchored)
        menu.addAction(tr("Remove &manual alignment"), this, [this] { emit clearAlignmentsRequested(); });
}

void DiffPane::showContextMenu(CodeView *view, int row, const QPoint &globalPos)
{
    if (!m_hasDiff)
        return;
    const FileDiff &d = m_file.diff;
    const int chunk = isEditing() ? -1 : chunkAtRow(view, row);
    const bool hasRemoved = chunk >= 0 && !DiffFormat::sideText(d, chunk, LineKind::Removed).isEmpty();
    const bool hasAdded = chunk >= 0 && !DiffFormat::sideText(d, chunk, LineKind::Added).isEmpty();

    QMenu menu(this);
    QAction *copy = menu.addAction(tr("&Copy"), view, &QPlainTextEdit::copy);
    copy->setShortcut(QKeySequence::Copy);
    copy->setEnabled(view->textCursor().hasSelection());
    menu.addSeparator();

    QAction *block = menu.addAction(tr("Copy this change as &diff"), this, [this, chunk] {
        const auto out = DiffFormat::unified(m_file.diff, m_file.paths, {chunk});
        copyToClipboard(out.text, out.html);
    });
    block->setEnabled(chunk >= 0);
    if (chunk < 0)
        block->setText(tr("Copy this change as diff (right-click a change)"));

    QAction *oldText = menu.addAction(tr("Copy &old text of this change (%1)").arg(m_leftName), this, [this, chunk] {
        copyToClipboard(DiffFormat::sideText(m_file.diff, chunk, LineKind::Removed));
    });
    oldText->setEnabled(hasRemoved);
    QAction *newText = menu.addAction(tr("Copy &new text of this change (%1)").arg(m_rightName), this, [this, chunk] {
        copyToClipboard(DiffFormat::sideText(m_file.diff, chunk, LineKind::Added));
    });
    newText->setEnabled(hasAdded);

    menu.addSeparator();
    QAction *toNew = menu.addAction(tr("Apply this change's old version to %1 (→)").arg(m_rightName), this,
                                    [this, chunk] { emit copyChangeRequested(chunk, true); });
    toNew->setEnabled(chunk >= 0 && canCopyTo(true));
    toNew->setStatusTip(tr("Replace the new side of this change with the old side, on disk"));
    QAction *toOld = menu.addAction(tr("Apply this change's new version to %1 (←)").arg(m_leftName), this,
                                    [this, chunk] { emit copyChangeRequested(chunk, false); });
    toOld->setEnabled(chunk >= 0 && canCopyTo(false));
    toOld->setStatusTip(tr("Replace the old side of this change with the new side, on disk"));

    addLineOpActions(menu, chunk);
    addAlignmentActions(menu, view, row);

    if (m_file.reviewEnabled) {
        menu.addSeparator();
        const Row *r = row >= 0 && row < view->rows().size() ? &view->rows()[row] : nullptr;
        if (r && r->comment && r->threadId == kNewThread) {
            // the new comment's editor: nothing to do with a thread yet
        } else if (r && r->comment) {
            const qint64 id = r->threadId;
            menu.addAction(tr("&Reply to this comment"), this, [this, id] { startReply(id); });
            GitHubReview::ThreadStatus current = GitHubReview::ThreadStatus::None;
            for (const GitHubReview::Thread &t : std::as_const(m_file.threads))
                if (t.first().id == id)
                    current = t.first().status;
            if (!m_file.threadStatuses.isEmpty()) {
                QMenu *status = menu.addMenu(tr("Thread &status"));
                for (const auto &[s, name] : std::as_const(m_file.threadStatuses)) {
                    QAction *a = status->addAction(name, this, [this, id, s] { emit threadStatusRequested(id, s); });
                    a->setCheckable(true);
                    a->setChecked(s == current);
                }
                // The usual two, one click away.
                const bool open = GitHubReview::isOpen(current);
                const auto target = open ? GitHubReview::ThreadStatus::Resolved : GitHubReview::ThreadStatus::Active;
                menu.addAction(open ? tr("Resol&ve thread") : tr("Reacti&vate thread"), this,
                               [this, id, target] { emit threadStatusRequested(id, target); });
            }
            for (const GitHubReview::Thread &t : std::as_const(m_file.threads))
                if (t.first().id == id && !t.first().url.isEmpty()) {
                    const QString url = t.first().url;
                    menu.addAction(tr("Open comment in the browser"), this, [url] { QDesktopServices::openUrl(QUrl(url)); });
                }
        } else {
            QString side;
            int line = 0, startLine = 0;
            if (r && r->lineIndex >= 0) {
                const bool leftSide = view == m_left || (view == m_inline && r->kind == LineKind::Removed);
                side = leftSide ? QStringLiteral("LEFT") : QStringLiteral("RIGHT");
                line = leftSide ? r->oldNo : r->newNo;
                // A selection over several rows of this view makes a multi-line comment.
                const QTextCursor sel = view->textCursor();
                if (sel.hasSelection()) {
                    const int a = view->document()->findBlock(sel.selectionStart()).blockNumber();
                    const int b = view->document()->findBlock(sel.selectionEnd()).blockNumber();
                    if (row >= a && row <= b && a < b) {
                        for (int k = a; k <= b && k < view->rows().size(); ++k) {
                            const Row &rk = view->rows()[k];
                            const int no = leftSide ? rk.oldNo : rk.newNo;
                            if (rk.lineIndex < 0 || no <= 0)
                                continue;
                            if (!startLine)
                                startLine = no;
                            line = no;
                        }
                        if (startLine == line)
                            startLine = 0;
                    }
                }
            }
            const QString what = startLine ? tr("lines %1\u2013%2").arg(startLine).arg(line) : tr("line %1").arg(line);
            QAction *add = menu.addAction(tr("Add review &comment on %1").arg(what), this,
                                          [this, side, line, startLine] {
                                              startComment(m_file.paths.newPath.isEmpty() ? m_file.paths.oldPath
                                                                                          : m_file.paths.newPath,
                                                           side, line, startLine);
                                          });
            const bool ok = r && r->lineIndex >= 0 && line > 0 && (m_file.commentOnAnyLine || nearChange(r->lineIndex));
            add->setEnabled(ok);
            if (!ok)
                add->setText(r && r->lineIndex >= 0 && line > 0 ? tr("Add review comment (GitHub takes them only on or near changed lines)")
                                                                : tr("Add review comment"));
        }
    }

    menu.addSeparator();
    QAction *file = menu.addAction(tr("Copy whole &file as diff"), this, [this] {
        const auto out = DiffFormat::unifiedFile(m_file.diff, m_file.paths);
        copyToClipboard(out.text, out.html);
    });
    file->setEnabled(!d.chunks.isEmpty());
    if (m_collapse) {
        QAction *expand = menu.addAction(tr("&Expand all unchanged regions"), this, &DiffPane::expandAll);
        expand->setEnabled(!isEditing());
    }
    menu.addSeparator();
    menu.addAction(tr("Select &all"), view, &QPlainTextEdit::selectAll);
    menu.exec(globalPos);
}

void DiffPane::jumpToMovePartner(CodeView *source, int row)
{
    const QVector<Row> &rows = source->rows();
    if (row < 0 || row >= rows.size() || rows[row].lineIndex < 0)
        return;
    const int partner = m_file.diff.lines[rows[row].lineIndex].partner;
    if (partner < 0)
        return;
    if (m_mode == Mode::Inline) {
        const int target = m_inlineRowOfLine.value(partner, -1);
        if (target < 0)
            return;
        m_inline->scrollToRow(target);
        m_inline->selectRow(target);
        return;
    }
    const bool toRight = m_file.diff.lines[partner].kind == LineKind::Added;
    CodeView *target = toRight ? m_right : m_left;
    const int targetRow = (toRight ? m_rightRowOfLine : m_leftRowOfLine).value(partner, -1);
    if (targetRow < 0)
        return;
    m_right->scrollToRow(targetRow);
    m_left->verticalScrollBar()->setValue(m_right->verticalScrollBar()->value());
    target->selectRow(targetRow);
    target->setFocus();
}

// ---- View options, copying, positions --------------------------------------

void DiffPane::setPaneVisibility(int which)
{
    m_paneVisibility = std::clamp(which, 0, 2);
    m_leftBox->setVisible(m_paneVisibility != 2);
    m_rightBox->setVisible(m_paneVisibility != 1);
}

void DiffPane::setShowLineNumbers(bool on)
{
    m_lineNumbers = on;
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setShowLineNumbers(on);
}

void DiffPane::setBlame(const QVector<BlameLine> &oldSide, const QVector<BlameLine> &newSide)
{
    m_file.oldBlame = oldSide;
    m_file.newBlame = newSide;
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setBlame(oldSide, newSide);
}

void DiffPane::setSyntaxEnabled(bool on)
{
    m_syntaxEnabled = on;
    applySyntax();
}

void DiffPane::setHighlightClickedWord(bool on)
{
    m_clickWord = on;
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setHighlightClickedWord(on);
    if (!on)
        highlightWord({});
}

void DiffPane::setZoom(int percent)
{
    m_zoom = std::clamp(percent, 30, 400);
    applySettings();
}

void DiffPane::highlightWord(const QString &word)
{
    m_highlightedWord = word;
    QColor c = palette().color(QPalette::Highlight);
    c.setAlpha(70);
    for (CodeView *v : {m_inline, m_left, m_right})
        v->setWordHighlight(word, c);
}

CodeView *DiffPane::focusedView() const
{
    for (CodeView *v : {m_inline, m_left, m_right})
        if (v->hasFocus() && v->isVisible())
            return v;
    if (m_lastFocused && m_lastFocused->isVisible())
        return m_lastFocused;
    return activeView();
}

bool DiffPane::goToLine(int line, bool newSide)
{
    const FileDiff &d = m_file.diff;
    for (int i = 0; i < d.lines.size(); ++i) {
        const DiffLine &l = d.lines[i];
        if ((newSide ? l.newNo : l.oldNo) != line)
            continue;
        if (const int fold = m_foldOfLine.value(i, -1); fold >= 0) {
            m_expanded.insert(fold);
            rebuild();
        }
        CodeView *v = m_inline;
        int row = m_inlineRowOfLine.value(i, -1);
        if (m_mode == Mode::SideBySide) {
            v = newSide ? m_right : m_left;
            row = (newSide ? m_rightRowOfLine : m_leftRowOfLine).value(i, -1);
        }
        if (row < 0)
            return false;
        if (m_mode == Mode::SideBySide) {
            m_right->scrollToRow(row);
            m_left->verticalScrollBar()->setValue(m_right->verticalScrollBar()->value());
        } else {
            v->scrollToRow(row);
        }
        v->selectRow(row);
        v->setFocus();
        return true;
    }
    return false;
}

int DiffPane::currentLine(bool newSide) const
{
    CodeView *v = m_mode == Mode::Inline ? m_inline : (newSide ? m_right : m_left);
    const int start = v->hasFocus() || v == m_lastFocused ? v->cursorRow() : v->topRow();
    const QVector<Row> &rows = v->rows();
    for (int r = std::max(0, start); r < rows.size(); ++r) {
        const int n = newSide ? rows[r].newNo : rows[r].oldNo;
        if (n > 0 && !rows[r].filler)
            return n;
    }
    return 0;
}

bool DiffPane::copySelection(CopyKind kind)
{
    CodeView *v = focusedView();
    const QString text = v->selectedPlainText();
    if (text.isEmpty())
        return false;
    auto *mime = new QMimeData;
    const QString lang = effectiveLanguage().toLower().replace(QStringLiteral("++"), QStringLiteral("pp"));
    if (kind == CopyKind::Rich) {
        mime->setText(text);
        mime->setHtml(v->selectedHtml());
    } else if (kind == CopyKind::Plain) {
        mime->setText(text);
    } else if (kind == CopyKind::Markdown) {
        mime->setText(QStringLiteral("```%1\n%2\n```\n").arg(lang, text));
    } else {
        // For pasting into a review: where it is, then the code.
        const auto [first, last] = v->selectedRows();
        const bool newSide = v != m_left;
        int from = 0, to = 0;
        for (int r = first; r <= last && r < v->rows().size(); ++r) {
            const Row &row = v->rows()[r];
            const int n = newSide ? (row.newNo ? row.newNo : row.oldNo) : row.oldNo;
            if (n <= 0)
                continue;
            if (!from)
                from = n;
            to = n;
        }
        const QString path = newSide ? m_file.paths.newPath : m_file.paths.oldPath;
        const QString where = from == to ? QStringLiteral("%1:%2").arg(path).arg(from)
                                         : QStringLiteral("%1:%2-%3").arg(path).arg(from).arg(to);
        mime->setText(QStringLiteral("`%1`\n```%2\n%3\n```\n").arg(where, lang, text));
    }
    QApplication::clipboard()->setMimeData(mime);
    return true;
}

void DiffPane::selectAll()
{
    focusedView()->selectAll();
}

DiffPane::ScrollState DiffPane::scrollState() const
{
    ScrollState s;
    if (!m_hasDiff)
        return s;
    s.top = activeView()->topRow();
    s.change = m_current;
    return s;
}

void DiffPane::restoreScroll(const ScrollState &state)
{
    if (!state.valid() || !m_hasDiff)
        return;
    if (state.change >= 0 && state.change < changeCount()) {
        const auto &ranges = m_mode == Mode::Inline ? m_inlineChunkRows : m_sideChunkRows;
        m_current = state.change;
        if (m_current < ranges.size()) {
            for (CodeView *cv : {m_inline, m_left, m_right})
                cv->setCurrentRange(ranges[m_current].first, ranges[m_current].second);
            m_overview->setCurrentRange(ranges[m_current].first, ranges[m_current].second);
        }
        emit currentChangeChanged(m_current, changeCount());
    }
    CodeView *v = activeView();
    const QTextBlock b = v->document()->findBlockByNumber(state.top);
    if (b.isValid()) {
        v->verticalScrollBar()->setValue(b.firstLineNumber());
        if (m_mode == Mode::SideBySide)
            m_left->verticalScrollBar()->setValue(m_right->verticalScrollBar()->value());
    }
}
