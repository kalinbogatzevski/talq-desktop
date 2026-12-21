#pragma once

// A list of people or files, painted from the active theme: a picture (or an icon), a name, a quiet
// line under it, and on the right a word that acts ("Add") or the three dots of a menu. Used by the
// Conversation info window. Only what is painted asks for its picture, so a room of a thousand
// people costs no more than the rows on screen.

#include "painter/PainterTheme.h"
#include "ui/SettingsParts.h"

#include <QContextMenuEvent>
#include <QHash>
#include <QHelpEvent>
#include <QImage>
#include <QListWidget>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QSet>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QToolTip>
#include <functional>

namespace talq {

class LineList : public QListWidget
{
public:
    enum class Kind { Heading, Entry, Note };
    struct Line {
        Kind kind = Kind::Entry;
        QString title, sub;
        QString picture;       // the user id whose picture is shown; empty = `glyph`
        QString glyph;         // Segoe Fluent Icons
        QString action;        // a button on the right; with the mouse only the button does it
        bool menu = false;     // the three dots
        bool dim = false;
        bool bad = false;      // `sub` says what went wrong
        bool click = false;    // a click on the row does something
        // What the line stands for; the list only carries these.
        QString id, extra;
        QString tip, menuTip;  // over the row, over the three dots
        qint64 number = 0;
        int type = 0;
    };

    std::function<void(const Line &, const QRect &rowOnScreen)> onClick;
    std::function<void(const Line &, const QPoint &onScreen)> onMenu;
    std::function<void(const QString &userId)> onPictureNeeded;

    explicit LineList(QWidget *parent = nullptr) : QListWidget(parent)
    {
        setItemDelegate(new Painter(this));
        setSelectionMode(QAbstractItemView::NoSelection);
        setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setFrameShape(QFrame::NoFrame);
        setMouseTracking(true);
        setResizeMode(QListView::Adjust);
        setStyleSheet(QStringLiteral("QListWidget { background: transparent; border: none; }"));
        viewport()->setAutoFillBackground(false);
    }

    // The place in the list and the keyboard's row stay where they were.
    void setLines(const QVector<Line> &lines)
    {
        const int at = verticalScrollBar()->value();
        const QString current = currentRow() >= 0 && currentRow() < m_lines.size() ? m_lines[currentRow()].id : QString();
        clear();
        m_lines = lines;
        for (const Line &l : m_lines) {
            auto *item = new QListWidgetItem(l.title, this);
            QStringList spoken{ l.title };
            if (!l.sub.isEmpty()) spoken << l.sub;
            if (!l.action.isEmpty()) spoken << l.action;
            if (l.menu) spoken << QObject::tr("menu with the right arrow key");
            item->setData(Qt::AccessibleTextRole, spoken.join(QStringLiteral(", ")));
            if (l.kind != Kind::Entry) item->setFlags(Qt::NoItemFlags);
            if (!current.isEmpty() && l.id == current) setCurrentItem(item, QItemSelectionModel::NoUpdate);
        }
        doItemsLayout();
        verticalScrollBar()->setValue(at);
    }
    const QVector<Line> &lines() const { return m_lines; }

    void setPicture(const QString &userId, const QImage &image)
    {
        if (image.isNull()) return;
        const qreal dpr = devicePixelRatioF();
        const int px = qRound(kPicture * dpr);
        QPixmap pm = QPixmap::fromImage(PainterTheme::cropToRoundedSquare(image, px, px / 2));
        pm.setDevicePixelRatio(dpr);
        m_pictures.insert(userId, pm);
        viewport()->update();
    }
    // The first row, or the first one that offers an action.
    void focusFirst(bool withAction = false)
    {
        for (int i = 0; i < m_lines.size(); ++i)
            if (m_lines[i].kind == Kind::Entry && (!withAction || !m_lines[i].action.isEmpty())) { setCurrentRow(i, QItemSelectionModel::NoUpdate); break; }
        setFocus(Qt::TabFocusReason);
    }

protected:
    void mousePressEvent(QMouseEvent *e) override
    {
        QListWidget::mousePressEvent(e);
        m_pressed = e->button() == Qt::LeftButton ? row(itemAt(e->position().toPoint())) : -1;
        m_keyboard = false;
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        QListWidget::mouseReleaseEvent(e);
        QListWidgetItem *item = itemAt(e->position().toPoint());
        const int i = item ? row(item) : -1;
        const bool same = e->button() == Qt::LeftButton && i >= 0 && i == m_pressed;
        m_pressed = -1;
        if (!same || m_lines[i].kind != Kind::Entry) return;
        const Line line = m_lines[i];   // a copy: what it starts may fill the list anew
        const QRect r = visualItemRect(item);
        if (line.menu && e->position().x() >= r.right() - kDots) {
            if (onMenu) onMenu(line, e->globalPosition().toPoint());
        } else if (line.click && onClick && (line.action.isEmpty() || actionRect(line, r).contains(e->position().toPoint()))) {
            onClick(line, QRect(viewport()->mapToGlobal(r.topLeft()), r.size()));
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        QListWidget::mouseMoveEvent(e);
        m_mouse = e->position().toPoint();
        const int i = row(itemAt(m_mouse));
        const bool hand = i >= 0 && m_lines[i].kind == Kind::Entry
            && ((m_lines[i].click && (m_lines[i].action.isEmpty()
                                      || actionRect(m_lines[i], visualItemRect(item(i))).contains(m_mouse))) || (m_lines[i].menu && m_mouse.x() >= visualItemRect(item(i)).right() - kDots));
        viewport()->setCursor(hand ? Qt::PointingHandCursor : Qt::ArrowCursor);
        viewport()->update();
    }
    bool viewportEvent(QEvent *e) override
    {
        if (e->type() == QEvent::ToolTip) {
            auto *help = static_cast<QHelpEvent *>(e);
            QListWidgetItem *item = itemAt(help->pos());
            const Line *l = item ? &m_lines[row(item)] : nullptr;
            const QString tip = !l ? QString()
                : l->menu && help->pos().x() >= visualItemRect(item).right() - kDots ? l->menuTip : l->tip;
            if (tip.isEmpty()) QToolTip::hideText();
            else               QToolTip::showText(help->globalPos(), tip.toHtmlEscaped(), viewport());
            return true;
        }
        return QListWidget::viewportEvent(e);
    }
    void leaveEvent(QEvent *e) override
    {
        QListWidget::leaveEvent(e);
        m_mouse = QPoint(-1, -1);
        viewport()->update();
    }
    void contextMenuEvent(QContextMenuEvent *e) override
    {
        const bool keys = e->reason() == QContextMenuEvent::Keyboard;
        QListWidgetItem *item = keys ? currentItem() : itemAt(viewport()->mapFromGlobal(e->globalPos()));
        if (!item || !m_lines[row(item)].menu || !onMenu) return;
        const Line line = m_lines[row(item)];
        onMenu(line, keys ? viewport()->mapToGlobal(visualItemRect(item).center()) : e->globalPos());
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter || e->key() == Qt::Key_Space) {
            e->accept();
            const int i = currentRow();
            if (i < 0 || m_lines[i].kind != Kind::Entry || e->isAutoRepeat()) return;
            const Line line = m_lines[i];
            const QRect r = visualItemRect(item(i));
            if (line.click && onClick)     onClick(line, QRect(viewport()->mapToGlobal(r.topLeft()), r.size()));
            else if (line.menu && onMenu)  onMenu(line, viewport()->mapToGlobal(r.center()));
            return;
        }
        // Right opens the row's menu: Enter shows the person.
        if (const int i = currentRow(); e->key() == Qt::Key_Right && i >= 0 && m_lines[i].menu && onMenu) {
            const Line line = m_lines[i];
            const QRect r = visualItemRect(item(i));
            onMenu(line, viewport()->mapToGlobal(QPoint(r.right() - kDots, r.center().y())));
            return;
        }
        // Letters belong to the search field: the window takes them.
        if (const QString text = e->text(); !text.isEmpty() && text.at(0).isLetterOrNumber()
            && !(e->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
            e->ignore();
            return;
        }
        m_keyboard = true;
        QListWidget::keyPressEvent(e);
    }
    void focusInEvent(QFocusEvent *e) override
    {
        m_keyboard = e->reason() == Qt::TabFocusReason || e->reason() == Qt::BacktabFocusReason;
        QListWidget::focusInEvent(e);
    }

private:
    static constexpr int kPicture = 36, kDots = 44;

    static QRect actionRect(const Line &l, const QRect &row)
    {
        const int w = QFontMetrics(sized(QApplication::font(), 13, QFont::DemiBold)).horizontalAdvance(l.action) + 26;
        return { row.right() - 8 - w, row.center().y() - 14, w, 30 };
    }
    static QFont sized(QFont f, int px, QFont::Weight w = QFont::Normal)
    {
        f.setPixelSize(px);
        f.setWeight(w);
        return f;
    }
    static QFont icons(int px)
    {
        QFont f(QStringLiteral("Segoe Fluent Icons"));
        f.setFamilies({ QStringLiteral("Segoe Fluent Icons"), QStringLiteral("Segoe MDL2 Assets") });
        f.setPixelSize(px);
        return f;
    }

    class Painter : public QStyledItemDelegate
    {
    public:
        explicit Painter(LineList *list) : QStyledItemDelegate(list), m_list(list) {}
        QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &i) const override
        {
            const Line &l = m_list->m_lines.at(i.row());
            if (l.kind != Kind::Note) return { 100, l.kind == Kind::Heading ? 40 : 54 };
            // A sentence takes the lines it needs.
            const QRect room(0, 0, qMax(80, m_list->viewport()->width() - 16), 1000);
            return { 100, 18 + QFontMetrics(sized(QApplication::font(), 13)).boundingRect(room, Qt::TextWordWrap, l.title).height() };
        }
        void paint(QPainter *p, const QStyleOptionViewItem &o, const QModelIndex &i) const override
        {
            m_list->paintLine(p, o.rect, i.row());
        }
    private:
        LineList *m_list;
    };

    void paintLine(QPainter *p, const QRect &r, int i)
    {
        const PainterTheme &t = settingsui::theme();
        const Line &l = m_lines.at(i);
        p->save();
        p->setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
        if (l.kind != Kind::Entry) {
            const bool heading = l.kind == Kind::Heading;
            p->setFont(sized(QApplication::font(), heading ? 15 : 13, heading ? QFont::DemiBold : QFont::Normal));
            p->setPen(heading ? t.textPrimary : t.textSecondary);
            p->drawText(r.adjusted(8, heading ? 12 : 0, -8, 0),
                        Qt::AlignLeft | Qt::AlignVCenter | (heading ? 0 : Qt::TextWordWrap), l.title);
            p->restore();
            return;
        }
        const bool over = r.contains(m_mouse);
        if (over && ((l.click && l.action.isEmpty()) || l.menu)) {
            p->setPen(Qt::NoPen);
            p->setBrush(t.bgHover);
            p->drawRoundedRect(r.adjusted(0, 1, 0, -1), PainterTheme::radiusControl, PainterTheme::radiusControl);
        }
        if (m_keyboard && hasFocus() && currentRow() == i) {
            p->setBrush(Qt::NoBrush);
            p->setPen(QPen(t.accentText, 1.5));
            p->drawRoundedRect(QRectF(r).adjusted(1, 2, -1, -2), PainterTheme::radiusControl, PainterTheme::radiusControl);
        }

        const QRect pic(r.left() + 8, r.center().y() - kPicture / 2 + 1, kPicture, kPicture);
        if (l.dim) p->setOpacity(0.55);
        if (l.picture.isEmpty()) {
            p->setFont(icons(20));
            p->setPen(t.textSecondary);
            p->drawText(pic, Qt::AlignCenter, l.glyph);
        } else if (const auto held = m_pictures.constFind(l.picture); held != m_pictures.cend()) {
            p->drawPixmap(pic, *held);
        } else {
            const QColor fill = PainterTheme::authorColor(l.title);
            p->setPen(Qt::NoPen);
            p->setBrush(fill);
            p->drawEllipse(pic);
            p->setFont(sized(QApplication::font(), 15, QFont::DemiBold));
            p->setPen(t.inkOn(fill));
            p->drawText(pic, Qt::AlignCenter, l.title.left(1).toUpper());
            if (!m_asked.contains(l.picture)) {
                m_asked.insert(l.picture);
                const QString id = l.picture;
                QTimer::singleShot(0, this, [this, id]() { if (onPictureNeeded) onPictureNeeded(id); });
            }
        }
        p->setOpacity(1);

        int right = r.right() - 12;
        if (l.menu) {
            const QRect dots(r.right() - kDots + 4, r.top(), kDots - 8, r.height());
            p->setFont(icons(16));
            p->setPen(over && m_mouse.x() >= r.right() - kDots ? t.accentText : t.textSecondary);
            p->drawText(dots, Qt::AlignCenter, QStringLiteral("\uE712"));
            right = dots.left() - 8;
        }
        if (!l.action.isEmpty()) {
            const QRect b = actionRect(l, r);
            if (l.click) {
                const bool on = over && b.contains(m_mouse);
                p->setPen(QPen(on ? t.accentText : t.textMuted, 1));
                p->setBrush(on ? QBrush(t.accentSoft) : QBrush(Qt::NoBrush));
                p->drawRoundedRect(QRectF(b).adjusted(0.5, 0.5, -0.5, -0.5), PainterTheme::radiusControl, PainterTheme::radiusControl);
            }
            p->setFont(sized(QApplication::font(), 13, QFont::DemiBold));
            p->setPen(l.click ? t.accentText : t.textSecondary);
            p->drawText(b, Qt::AlignCenter, l.action);
            right = b.left() - 12;
        }
        const int x = pic.right() + 13, w = right - x;
        p->setFont(sized(QApplication::font(), 14));
        p->setPen(t.textPrimary);
        const bool two = !l.sub.isEmpty();
        p->drawText(QRect(x, r.top() + (two ? 7 : 0), w, two ? 21 : r.height()), Qt::AlignLeft | Qt::AlignVCenter,
                    p->fontMetrics().elidedText(l.title, Qt::ElideRight, w));
        if (two) {
            p->setFont(sized(QApplication::font(), 12));
            p->setPen(l.bad ? t.danger : t.textSecondary);
            p->drawText(QRect(x, r.top() + 28, w, 18), Qt::AlignLeft | Qt::AlignVCenter,
                        p->fontMetrics().elidedText(l.sub, Qt::ElideRight, w));
        }
        p->restore();
    }

    QVector<Line> m_lines;
    QHash<QString, QPixmap> m_pictures;
    QSet<QString> m_asked;
    QPoint m_mouse { -1, -1 };
    int m_pressed = -1;
    bool m_keyboard = false;
};

} // namespace talq
