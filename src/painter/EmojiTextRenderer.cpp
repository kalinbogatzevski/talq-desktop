#include "EmojiTextRenderer.h"

#include "core/EmojiData.h"

#include <QFontMetricsF>
#include <QPainter>
#include <QPixmap>
#include <QTextBoundaryFinder>

namespace EmojiTextRenderer {

namespace {

struct Run {
    bool isEmoji;
    QString text;
    qreal width;
};

QVector<Run> buildRuns(const QString &text, qreal emojiSize, const QFontMetricsF &fm)
{
    QVector<Run> runs;
    QTextBoundaryFinder bf(QTextBoundaryFinder::Grapheme, text);
    int start = 0;
    int next = bf.toNextBoundary();
    QString currentText;
    while (next != -1) {
        QString cluster = text.mid(start, next - start);
        bool emoji = EmojiData::isEmojiCluster(cluster);
        if (emoji) {
            if (!currentText.isEmpty()) {
                runs.append({false, currentText, fm.horizontalAdvance(currentText)});
                currentText.clear();
            }
            runs.append({true, cluster, emojiSize});
        } else {
            currentText += cluster;
        }
        start = next;
        next = bf.toNextBoundary();
    }
    if (!currentText.isEmpty())
        runs.append({false, currentText, fm.horizontalAdvance(currentText)});
    return runs;
}

qreal totalWidth(const QVector<Run> &runs)
{
    qreal w = 0;
    for (const Run &r : runs) w += r.width;
    return w;
}

// Trim runs from the tail until total fits, replacing the last remaining run's
// text with an elided version that ends in "…".
void elide(QVector<Run> &runs, qreal maxWidth, const QFontMetricsF &fm)
{
    const QString ell = QStringLiteral("…");
    const qreal ellW = fm.horizontalAdvance(ell);

    // Drop a trailing run only when the runs BEFORE it cannot fit with the
    // ellipsis; a text run that merely overflows is cut inside below. (This
    // dropped every run that overflowed, so "Ann: 📊 <long question>" lost the
    // whole question and read "Ann: 📊…".) An emoji cannot be cut, so one that
    // does not fit with the ellipsis goes as a whole. Track a running total
    // instead of recomputing totalWidth() each step.
    qreal total = totalWidth(runs);
    while (runs.size() > 1) {
        const Run &tail = runs.last();
        const qreal before = total - tail.width;
        if (before + ellW > maxWidth || (tail.isEmoji && total + ellW > maxWidth)) {
            total = before;
            runs.removeLast();
            continue;
        }
        break;
    }
    if (runs.isEmpty()) { runs.append({false, ell, ellW}); return; }

    Run &last = runs.last();
    if (last.isEmoji) {
        // Can't elide inside an emoji glyph; just mark truncation.
        runs.append({false, ell, ellW});
        return;
    }

    // Fit the final text run with Qt's optimized elide (binary search,
    // ellipsis embedded) rather than an O(n^2) char-by-char peel that
    // re-shaped the whole remaining string on every removed character.
    qreal prefix = 0;
    for (int i = 0; i < runs.size() - 1; ++i) prefix += runs[i].width;
    const qreal avail = qMax(ellW, maxWidth - prefix);
    const QString elided = fm.elidedText(last.text, Qt::ElideRight, avail);
    last.text = elided;
    last.width = fm.horizontalAdvance(elided);
    // QFontMetricsF::elidedText already embeds the ellipsis; no extra run.
}

} // namespace

qreal drawElided(QPainter *p, const QRectF &origin, const QString &text,
                 Qt::TextElideMode mode)
{
    QFontMetricsF fm(p->font());
    qreal emojiSize = fm.height();  // square emoji matching line height

    QVector<Run> runs = buildRuns(text, emojiSize, fm);
    if (totalWidth(runs) > origin.width()) {
        if (mode == Qt::ElideRight) {
            elide(runs, origin.width(), fm);
        }
        // ElideLeft / ElideMiddle / ElideNone — not used by sidebar/thread preview;
        // fall back to drawing as-is (may clip via painter clip rect).
    }

    qreal x = origin.left();
    qreal yBaseline = origin.center().y();
    for (const Run &r : runs) {
        if (r.isEmoji) {
            QPixmap pm = EmojiData::pixmapFor(r.text, int(emojiSize));
            if (!pm.isNull()) {
                qreal py = origin.center().y() - pm.height() / 2.0;
                p->drawPixmap(QPointF(x, py), pm);
            } else {
                // Fallback: draw the emoji glyph via system font.
                p->drawText(QPointF(x, yBaseline + fm.ascent() / 2.0 - 1.0), r.text);
            }
            x += r.width;
        } else {
            p->drawText(QRectF(x, origin.top(), r.width, origin.height()),
                        int(Qt::AlignLeft | Qt::AlignVCenter), r.text);
            x += r.width;
        }
    }
    return x;
}

} // namespace EmojiTextRenderer
