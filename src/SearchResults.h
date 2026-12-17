#pragma once

#include "DiffModel.h"

#include <QWidget>

class QLabel;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;

// Find in all files: every match, grouped by file, in a pane under the diff. Clicking a
// match (or Enter on it) emits matchActivated.
class SearchResults : public QWidget
{
    Q_OBJECT
public:
    struct Hit {
        int match = 0;           // the match's index among the file's matches (DiffPane::goToMatch)
        int line = 0;            // line number on its side
        LineKind kind = LineKind::Equal;
        QString text;            // the line, maybe shortened around the match
        Span span;               // the match within `text`
    };
    struct File {
        int index = 0;           // into the window's changes
        QString path;
        int total = 0;           // matches in the file (hits may hold fewer)
        QVector<Hit> hits;
    };

    explicit SearchResults(QWidget *parent = nullptr);

    // A finished search; `limited`: hits stopped at the cap (counts are still whole).
    void setResults(const QString &what, const QVector<File> &files, bool limited);
    void setStatus(const QString &text); // "Searching…" and the like, keeping the results
    void clear();
    // Marks the hit shown in the diff (or none, with match -1).
    void setCurrent(int fileIndex, int match);

    QTreeWidget *tree() const { return m_tree; }
    int fileCount() const;
    int hitCount() const;

    // At most this many hits are listed, and lines are cut around their match to this.
    static constexpr int kMaxHits = 5000;
    static constexpr int kMaxLine = 240;
    // `line` cut to at most kMaxLine characters around `span` (adjusted to match).
    static QString excerpt(const QString &line, Span *span);

signals:
    void matchActivated(int fileIndex, int match);
    void closed();

protected:
    void keyPressEvent(QKeyEvent *event) override;

private:
    void activate(QTreeWidgetItem *item);

    QLabel *m_summary = nullptr;
    QToolButton *m_collapse = nullptr;
    QTreeWidget *m_tree = nullptr;
};
