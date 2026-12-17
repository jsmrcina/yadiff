#include "SearchResults.h"

#include "ReviewStyle.h"

#include <algorithm>

#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace {

enum Role {
    kFileRole = Qt::UserRole + 1, // window's change index (both kinds of rows)
    kMatchRole,                   // -1 on a file row
    kLineRole,
    kKindRole,
    kTextRole,
    kSpanStartRole,
    kSpanLengthRole,
    kPathRole,
    kCountRole,
    kCurrentRole,                 // the hit shown in the diff
};

// File rows: the name in bold, its folder muted, the count in a pill on the right.
// Hit rows: the line number, + or − for added and removed lines, and the line with the
// match marked.
class ResultDelegate : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QSize s = QStyledItemDelegate::sizeHint(option, index);
        s.setHeight(std::max(s.height(), option.fontMetrics.height() + 6));
        return s;
    }

    void paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        opt.text.clear();
        const QWidget *w = opt.widget;
        QStyle *style = w ? w->style() : nullptr;
        if (style)
            style->drawControl(QStyle::CE_ItemViewItem, &opt, p, w);

        const bool selected = opt.state & QStyle::State_Selected;
        const QPalette &pal = opt.palette;
        const QColor text = pal.color(selected ? QPalette::HighlightedText : QPalette::Text);
        const QColor base = pal.color(selected ? QPalette::Highlight : QPalette::Base);
        const QColor muted = ReviewStyle::mix(text, base, 0.45);
        QRect r = opt.rect.adjusted(4, 0, -6, 0);
        p->save();
        p->setClipRect(opt.rect);
        QFont font = opt.font;
        const QFontMetrics fm(font);

        if (index.data(kMatchRole).toInt() < 0) {
            const QString path = index.data(kPathRole).toString();
            const QString name = QFileInfo(path).fileName();
            QString dir = path.left(path.size() - name.size());
            if (dir.endsWith(u'/'))
                dir.chop(1);
            // The count, in a pill at the right.
            const QString count = QString::number(index.data(kCountRole).toInt());
            const int pillW = fm.horizontalAdvance(count) + 12;
            const QRect pill(r.right() - pillW, r.center().y() - fm.height() / 2, pillW, fm.height());
            p->setRenderHint(QPainter::Antialiasing);
            p->setPen(Qt::NoPen);
            p->setBrush(ReviewStyle::mix(base, text, 0.15));
            p->drawRoundedRect(pill, pill.height() / 2.0, pill.height() / 2.0);
            p->setPen(text);
            p->drawText(pill, Qt::AlignCenter, count);
            r.setRight(pill.left() - 8);

            QFont bold = font;
            bold.setBold(true);
            p->setFont(bold);
            const QFontMetrics bfm(bold);
            const QString shownName = bfm.elidedText(name, Qt::ElideMiddle, r.width());
            p->drawText(r, Qt::AlignVCenter | Qt::AlignLeft, shownName);
            const int used = bfm.horizontalAdvance(shownName) + fm.horizontalAdvance(QStringLiteral("  "));
            if (!dir.isEmpty() && used < r.width()) {
                p->setFont(font);
                p->setPen(muted);
                p->drawText(r.adjusted(used, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft,
                            fm.elidedText(dir, Qt::ElideLeft, r.width() - used));
            }
            p->restore();
            return;
        }

        // Line number, right-aligned in a column wide enough for five digits.
        const int numW = fm.horizontalAdvance(QStringLiteral("00000"));
        const QRect numRect(r.left(), r.top(), numW, r.height());
        p->setPen(muted);
        p->drawText(numRect, Qt::AlignVCenter | Qt::AlignRight, QString::number(index.data(kLineRole).toInt()));
        // + or − for changed lines.
        const auto kind = LineKind(index.data(kKindRole).toInt());
        const int markW = fm.horizontalAdvance(QStringLiteral(" − "));
        const QRect markRect(numRect.right() + 1, r.top(), markW, r.height());
        if (kind != LineKind::Equal) {
            const bool dark = pal.color(QPalette::Base).lightness() < 128;
            QColor c = kind == LineKind::Added ? (dark ? QColor(0x7e, 0xc6, 0x99) : QColor(0x1a, 0x7f, 0x37))
                                               : (dark ? QColor(0xf0, 0x8a, 0x8a) : QColor(0xcf, 0x22, 0x2e));
            if (selected)
                c = text;
            p->setPen(c);
            p->drawText(markRect, Qt::AlignCenter, kind == LineKind::Added ? QStringLiteral("+") : QStringLiteral("−"));
        }
        // The line: before, the match (marked), after.
        const QString line = index.data(kTextRole).toString();
        const int start = std::clamp(index.data(kSpanStartRole).toInt(), 0, int(line.size()));
        const int length = std::clamp(index.data(kSpanLengthRole).toInt(), 0, int(line.size()) - start);
        int x = markRect.right() + 4;
        const int y = r.top() + (r.height() - fm.height()) / 2 + fm.ascent();
        const QString before = line.left(start), match = line.mid(start, length), after = line.mid(start + length);
        // Keep the match in view: when what comes before it is too wide, show its end only.
        const int room = r.right() - x;
        QString shownBefore = before;
        if (fm.horizontalAdvance(before) + fm.horizontalAdvance(match) > room)
            shownBefore = fm.elidedText(before, Qt::ElideLeft, std::max(room / 3, fm.horizontalAdvance(QStringLiteral("…"))));
        p->setPen(text);
        p->drawText(x, y, shownBefore);
        x += fm.horizontalAdvance(shownBefore);
        QFont bold = font;
        bold.setBold(true);
        const QFontMetrics bfm(bold);
        const int mw = bfm.horizontalAdvance(match);
        p->setRenderHint(QPainter::Antialiasing);
        p->setPen(Qt::NoPen);
        QColor mark = pal.color(QPalette::Base).lightness() < 128 ? QColor(0xe5, 0xb4, 0x2a, 110) : QColor(0xf5, 0xc5, 0x18, 130);
        p->setBrush(mark);
        p->drawRoundedRect(QRectF(x - 1, r.top() + 3, mw + 2, r.height() - 6), 3, 3);
        p->setFont(bold);
        p->setPen(text);
        p->drawText(x, y, match);
        x += mw;
        p->setFont(font);
        p->drawText(x, y, after);
        p->restore();
    }
};

} // namespace

SearchResults::SearchResults(QWidget *parent) : QWidget(parent)
{
    m_summary = new QLabel;
    m_summary->setTextFormat(Qt::PlainText);
    m_summary->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    m_collapse = new QToolButton;
    m_collapse->setText(tr("Collapse all"));
    m_collapse->setToolTip(tr("Collapse or expand every file's matches"));
    m_collapse->setAutoRaise(true);
    connect(m_collapse, &QToolButton::clicked, this, [this] {
        bool anyOpen = false;
        for (int i = 0; i < m_tree->topLevelItemCount(); ++i)
            anyOpen = anyOpen || m_tree->topLevelItem(i)->isExpanded();
        anyOpen ? m_tree->collapseAll() : m_tree->expandAll();
        m_collapse->setText(anyOpen ? tr("Expand all") : tr("Collapse all"));
    });

    auto *close = new QToolButton;
    close->setIcon(QIcon::fromTheme(QStringLiteral("window-close"), style()->standardIcon(QStyle::SP_TitleBarCloseButton)));
    close->setToolTip(tr("Close the search results"));
    close->setAutoRaise(true);
    connect(close, &QToolButton::clicked, this, [this] {
        hide();
        emit closed();
    });

    m_tree = new QTreeWidget;
    m_tree->setHeaderHidden(true);
    m_tree->setColumnCount(1);
    m_tree->setRootIsDecorated(true);
    m_tree->setUniformRowHeights(true);
    m_tree->setExpandsOnDoubleClick(false);
    m_tree->setItemDelegate(new ResultDelegate(m_tree));
    m_tree->setFrameShape(QFrame::NoFrame);
    m_tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tree->setTextElideMode(Qt::ElideNone);
    connect(m_tree, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem *item) {
        if (item->data(0, kMatchRole).toInt() < 0)
            item->setExpanded(!item->isExpanded());
        else
            activate(item);
    });

    auto *head = new QHBoxLayout;
    head->setContentsMargins(8, 2, 4, 2);
    head->addWidget(m_summary, 1);
    head->addWidget(m_collapse);
    head->addWidget(close);
    auto *l = new QVBoxLayout(this);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(0);
    l->addLayout(head);
    l->addWidget(m_tree, 1);
}

QString SearchResults::excerpt(const QString &line, Span *span)
{
    // Leading indentation says nothing here.
    int from = 0;
    while (from < span->start && from < line.size() && line[from].isSpace())
        ++from;
    int to = int(line.size());
    while (to > span->start + span->length && to > from && line[to - 1].isSpace())
        --to;
    QString prefix, suffix;
    if (to - from > kMaxLine) {
        // Some context before the match, the rest after it.
        const int lead = std::min(span->start - from, kMaxLine / 4);
        if (span->start - lead > from) {
            from = span->start - lead;
            prefix = QStringLiteral("…");
        }
        if (to - from > kMaxLine) {
            to = from + std::max(kMaxLine, lead + span->length);
            suffix = QStringLiteral("…");
        }
    }
    span->start = span->start - from + int(prefix.size());
    return prefix + line.mid(from, to - from) + suffix;
}

void SearchResults::setResults(const QString &what, const QVector<File> &files, bool limited)
{
    m_tree->setUpdatesEnabled(false);
    m_tree->clear();
    int total = 0;
    QList<QTreeWidgetItem *> tops;
    for (const File &f : files) {
        total += f.total;
        auto *top = new QTreeWidgetItem;
        top->setData(0, kFileRole, f.index);
        top->setData(0, kMatchRole, -1);
        top->setData(0, kPathRole, f.path);
        top->setData(0, kCountRole, f.total);
        top->setData(0, Qt::DisplayRole, f.path); // for accessibility and keyboard search
        top->setData(0, Qt::ToolTipRole, f.path);
        for (const Hit &h : f.hits) {
            auto *item = new QTreeWidgetItem(top);
            item->setData(0, kFileRole, f.index);
            item->setData(0, kMatchRole, h.match);
            item->setData(0, kLineRole, h.line);
            item->setData(0, kKindRole, int(h.kind));
            item->setData(0, kTextRole, h.text);
            item->setData(0, kSpanStartRole, h.span.start);
            item->setData(0, kSpanLengthRole, h.span.length);
            item->setData(0, Qt::DisplayRole, h.text);
            item->setData(0, Qt::ToolTipRole, QStringLiteral("%1:%2").arg(f.path).arg(h.line));
        }
        tops << top;
    }
    m_tree->addTopLevelItems(tops);
    m_tree->expandAll();
    m_tree->setUpdatesEnabled(true);
    m_collapse->setText(tr("Collapse all"));
    m_collapse->setEnabled(!files.isEmpty());

    const QString results = total == 1 ? tr("1 result") : tr("%1 results").arg(total);
    const QString inFiles = files.size() == 1 ? tr("1 file") : tr("%1 files").arg(files.size());
    QString text = total == 0 ? tr("No results for “%1”").arg(what) : tr("%1 in %2 for “%3”").arg(results, inFiles, what);
    if (limited)
        text += tr(" (showing the first %1)").arg(kMaxHits);
    m_summary->setText(text);
}

void SearchResults::setStatus(const QString &text)
{
    m_summary->setText(text);
}

void SearchResults::clear()
{
    m_tree->clear();
    m_summary->clear();
    m_collapse->setEnabled(false);
}

void SearchResults::setCurrent(int fileIndex, int match)
{
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *top = m_tree->topLevelItem(i);
        if (top->data(0, kFileRole).toInt() != fileIndex)
            continue;
        for (int c = 0; c < top->childCount(); ++c) {
            if (top->child(c)->data(0, kMatchRole).toInt() == match) {
                const QSignalBlocker block(m_tree);
                m_tree->setCurrentItem(top->child(c));
                m_tree->scrollToItem(top->child(c));
                return;
            }
        }
    }
    const QSignalBlocker block(m_tree);
    m_tree->setCurrentItem(nullptr);
}

int SearchResults::fileCount() const
{
    return m_tree->topLevelItemCount();
}

int SearchResults::hitCount() const
{
    int n = 0;
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i)
        n += m_tree->topLevelItem(i)->childCount();
    return n;
}

void SearchResults::activate(QTreeWidgetItem *item)
{
    if (item && item->data(0, kMatchRole).toInt() >= 0)
        emit matchActivated(item->data(0, kFileRole).toInt(), item->data(0, kMatchRole).toInt());
}

void SearchResults::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        QTreeWidgetItem *item = m_tree->currentItem();
        if (item && item->data(0, kMatchRole).toInt() < 0)
            item->setExpanded(!item->isExpanded());
        else
            activate(item);
        return;
    }
    if (event->key() == Qt::Key_Escape) {
        hide();
        emit closed();
        return;
    }
    QWidget::keyPressEvent(event);
}
