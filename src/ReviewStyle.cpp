#include "ReviewStyle.h"

#include <QFont>
#include <QHelpEvent>
#include <QToolTip>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QPainter>
#include <QRegularExpression>
#include <QUrl>

namespace ReviewStyle {

QColor mix(const QColor &a, const QColor &b, double t)
{
    return QColor::fromRgbF(float(a.redF() + (b.redF() - a.redF()) * t), float(a.greenF() + (b.greenF() - a.greenF()) * t),
                            float(a.blueF() + (b.blueF() - a.blueF()) * t));
}

QColor statusColor(GitHubReview::ThreadStatus status, bool dark)
{
    using S = GitHubReview::ThreadStatus;
    switch (status) {
    case S::None:
    case S::Active:
        return dark ? QColor(0x44, 0x93, 0xf8) : QColor(0x09, 0x69, 0xda);
    case S::Pending:
        return dark ? QColor(0xd2, 0x99, 0x22) : QColor(0xbf, 0x87, 0x00);
    case S::Resolved:
        return dark ? QColor(0x3f, 0xb9, 0x50) : QColor(0x1a, 0x7f, 0x37);
    case S::WontFix:
    case S::ByDesign:
    case S::Closed:
        break;
    }
    return dark ? QColor(0x8b, 0x94, 0x9e) : QColor(0x6e, 0x77, 0x81);
}

QImage avatar(const QString &author, int px)
{
    // A steady colour per name: the same person looks the same in every thread.
    uint hash = 2166136261u; // FNV-1a: qHash is seeded per process
    for (const QChar ch : author.toLower())
        hash = (hash ^ ch.unicode()) * 16777619u;
    const QColor fill = QColor::fromHsl(int(hash % 360), 120 + int((hash >> 9) % 60), 105 + int((hash >> 17) % 30));
    QString initials;
    for (const QString &part : author.split(QRegularExpression(QStringLiteral("[\\s._@-]+")), Qt::SkipEmptyParts)) {
        if (const QChar c = part.at(0); c.isLetterOrNumber())
            initials += c.toUpper();
        if (initials.size() == 2)
            break;
    }
    if (initials.isEmpty())
        initials = QStringLiteral("?");
    QImage img(px, px, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawEllipse(QRectF(0, 0, px, px));
    QFont f;
    f.setPixelSize(std::max(6, int(px * (initials.size() > 1 ? 0.38 : 0.46))));
    f.setBold(true);
    p.setFont(f);
    p.setPen(Qt::white);
    p.drawText(QRectF(0, 0, px, px), Qt::AlignCenter, initials);
    return img;
}

QString avatarUrl(const QString &author)
{
    return QStringLiteral("yadiff-avatar:") + QString::fromLatin1(QUrl::toPercentEncoding(author));
}

void plainLinks(QTextDocument *doc)
{
    QTextCharFormat plain;
    plain.setFontUnderline(false);
    for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
        for (auto it = b.begin(); !it.atEnd(); ++it)
            if (const QTextFragment f = it.fragment(); f.charFormat().isAnchor()) {
                QTextCursor c(doc);
                c.setPosition(f.position());
                c.setPosition(f.position() + f.length(), QTextCursor::KeepAnchor);
                c.mergeCharFormat(plain);
            }
}

QString pill(const QString &text, const QColor &background)
{
    return QStringLiteral("<span style=\"background-color:%1; color:#ffffff; font-weight:600;\">&nbsp;%2&nbsp;</span>")
        .arg(background.name(), text.toHtmlEscaped());
}

} // namespace ReviewStyle

bool ReviewBrowser::viewportEvent(QEvent *event)
{
    if (event->type() == QEvent::ToolTip) {
        const auto *help = static_cast<QHelpEvent *>(event);
        if (const QString tip = tipAt(help->pos()); !tip.isEmpty())
            QToolTip::showText(help->globalPos(), tip, viewport());
        else
            QToolTip::hideText();
        return true;
    }
    return QTextBrowser::viewportEvent(event);
}

QVariant ReviewBrowser::loadResource(int type, const QUrl &name)
{
    if (type == QTextDocument::ImageResource && name.scheme() == QLatin1String("yadiff-avatar")) {
        // Drawn at twice the size the HTML asks for, so it stays sharp on high-DPI screens.
        QImage img = ReviewStyle::avatar(QUrl::fromPercentEncoding(name.path().toLatin1()), 56);
        img.setDevicePixelRatio(2.0);
        return img;
    }
    return QTextBrowser::loadResource(type, name);
}
