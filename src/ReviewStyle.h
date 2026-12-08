#pragma once

#include "GitHubReview.h"

#include <QColor>
#include <QHash>
#include <QImage>
#include <QString>
#include <QTextBrowser>

// How review threads look, wherever they show: status colours, author avatars, and the
// browser that draws them.
namespace ReviewStyle {

// a blended toward b by t (0..1).
QColor mix(const QColor &a, const QColor &b, double t);

// The colour of a thread's status: blue while open, amber pending, green resolved, grey
// for the other closed states.
QColor statusColor(GitHubReview::ThreadStatus status, bool dark);

// A round avatar with the author's initials, in a colour of their own; `px` device pixels.
QImage avatar(const QString &author, int px);
// The image name for an author's avatar in a thread's HTML (see Browser).
QString avatarUrl(const QString &author);

// Takes the underline off links: Qt's HTML import underlines every one, and a thread's
// links are buttons, names and times.
void plainLinks(QTextDocument *doc);

// HTML for a small coloured label with white text ("Active", "Resolved").
QString pill(const QString &text, const QColor &background);

} // namespace ReviewStyle

// A QTextBrowser that draws the avatars named by ReviewStyle::avatarUrl().
// Also shows `tips` over the links they belong to (by href): Qt 6.8's HTML import drops
// the title attribute.
class ReviewBrowser : public QTextBrowser
{
public:
    using QTextBrowser::QTextBrowser;
    QHash<QString, QString> tips;
    QVariant loadResource(int type, const QUrl &name) override;
    // The tooltip over a point of the viewport (empty: none).
    QString tipAt(const QPoint &viewportPos) const { return tips.value(anchorAt(viewportPos)); }

protected:
    bool viewportEvent(QEvent *event) override;
};
