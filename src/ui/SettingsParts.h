#pragma once

// The pieces the Settings window is made of (SettingsDialog.cpp): the switch, one setting's row, a
// section with its rows, the entry of a section in the list on the left, and the theme pictures.
// All of them paint from the active PainterTheme, read again on every palette change.

#include "painter/PainterTheme.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPainter>
#include <QPolygonF>
#include <QPushButton>
#include <QSettings>
#include <QVBoxLayout>
#include <QVector>
#include <functional>

namespace talq::settingsui {

// The theme as the picker stored it: the same key the main window reads.
inline const PainterTheme &theme()
{
    // Asked for by every paint here; built again only when another theme is stored.
    static QString id;
    static PainterTheme held(PainterTheme::Theme::Vivid);
    const QSettings s(QStringLiteral("TalQ"), QStringLiteral("TalQ"));
    if (const QString now = s.value(QStringLiteral("Theme/theme")).toString(); now != id) {
        id = now;
        held = PainterTheme(PainterTheme::themeFromId(id, PainterTheme::Theme::Vivid));
    }
    return held;
}

// Fields, drop-downs and buttons with an edge that can be seen (3:1), and hints in a field that can be read (4.5:1).
// For a window's own sheet; the app's sheet draws both much fainter.
inline QString controlSheet(const PainterTheme &t)
{
    const auto hx = [](const QColor &c) { return c.name(QColor::HexRgb); };
    return QStringLiteral(
        "QPushButton[variant=\"default\"], QComboBox { border: 1px solid %1; }"
        "QPushButton[variant=\"default\"]:hover, QComboBox:hover, QPushButton[variant=\"default\"]:focus { border-color: %2; }"
        "QPushButton[variant=\"default\"]:disabled { border-color: %3; }"
        "QLineEdit, QPlainTextEdit { placeholder-text-color: %4; }")
        .arg(hx(t.textMuted), hx(t.accent), hx(t.divider), hx(t.textSecondary));
}

// An on/off switch. A check box in everything but its looks, so keyboard, screen reader and every
// existing handler work as they did.
class Switch : public QCheckBox
{
public:
    explicit Switch(QWidget *parent = nullptr) : QCheckBox(parent)
    {
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
    }
    QSize sizeHint() const override { return { 46, 28 }; }
    QSize minimumSizeHint() const override { return sizeHint(); }

protected:
    bool hitButton(const QPoint &p) const override { return rect().contains(p); }
    void enterEvent(QEnterEvent *e) override { QCheckBox::enterEvent(e); update(); }
    void leaveEvent(QEvent *e) override { QCheckBox::leaveEvent(e); update(); }
    void paintEvent(QPaintEvent *) override
    {
        const PainterTheme t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF track(width() - 43, (height() - 24) / 2.0, 42, 24);
        QColor fill = isChecked() ? t.accent : t.bgSurface;
        QColor edge = isChecked() ? t.accent : t.textSecondary;   // off: an outline that holds 3:1 on every ground
        QColor knob = isChecked() ? t.inkOn(t.accent) : t.textSecondary;
        if (!isEnabled()) {
            for (QColor *c : { &fill, &edge, &knob }) c->setAlphaF(0.4f);
        } else if (underMouse() && !isChecked()) {
            edge = knob = t.textPrimary;
        }
        p.setPen(QPen(edge, 1.5));
        p.setBrush(fill);
        p.drawRoundedRect(track.adjusted(0.75, 0.75, -0.75, -0.75), 11.25, 11.25);
        p.setPen(Qt::NoPen);
        p.setBrush(knob);
        const qreal r = isChecked() ? 8 : 6;
        p.drawEllipse(QPointF(isChecked() ? track.right() - 12 : track.left() + 12, track.center().y()), r, r);
        if (hasFocus() && focusShown) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(t.accentText, 2));
            p.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), 13, 13);
        }
    }
    // The ring only for somebody who got here with the keyboard.
    void focusInEvent(QFocusEvent *e) override
    {
        focusShown = e->reason() != Qt::MouseFocusReason && e->reason() != Qt::ActiveWindowFocusReason
                     && e->reason() != Qt::PopupFocusReason;
        QCheckBox::focusInEvent(e);
    }

private:
    bool focusShown = false;
};

// A drop-down that looks like one: the app's sheet leaves the arrow out.
class Combo : public QComboBox
{
public:
    using QComboBox::QComboBox;

protected:
    void paintEvent(QPaintEvent *e) override
    {
        QComboBox::paintEvent(e);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        QColor ink = theme().textSecondary;
        if (!isEnabled()) ink.setAlphaF(0.4f);
        p.setPen(QPen(ink, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        const qreal x = width() - 16, y = height() / 2.0;
        p.drawPolyline(QPolygonF({ { x - 4, y - 2 }, { x, y + 2 }, { x + 4, y - 2 } }));
        // A device's name can be longer than the box.
        const bool cut = fontMetrics().horizontalAdvance(currentText()) > width() - 44;
        if (const QString tip = cut ? currentText().toHtmlEscaped() : QString(); tip != toolTip()) setToolTip(tip);
    }
};

// Words that open something below them: an arrow and the text, in the accent.
class Link : public QPushButton
{
public:
    explicit Link(const QString &text, QWidget *parent = nullptr) : QPushButton(text, parent)
    {
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
    }
    QSize sizeHint() const override { return { 18 + QFontMetrics(words()).horizontalAdvance(text()) + 8, 26 }; }
    QSize minimumSizeHint() const override { return sizeHint(); }

protected:
    QFont words() const
    {
        QFont f = font();
        f.setPixelSize(13);
        f.setWeight(QFont::DemiBold);
        return f;
    }
    void paintEvent(QPaintEvent *) override
    {
        const PainterTheme t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QColor ink = underMouse() ? t.textPrimary : t.accentText;
        p.setPen(QPen(ink, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        const qreal y = height() / 2.0;
        if (isChecked()) p.drawPolyline(QPolygonF({ { 1, y - 2 }, { 5, y + 2 }, { 9, y - 2 } }));
        else             p.drawPolyline(QPolygonF({ { 3, y - 4 }, { 7, y }, { 3, y + 4 } }));
        p.setFont(words());
        p.drawText(QRect(18, 0, width() - 18, height()), Qt::AlignLeft | Qt::AlignVCenter, text());
        if (hasFocus()) {
            p.setPen(QPen(t.accentText, 1));
            p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 5, 5);
        }
    }
    void focusInEvent(QFocusEvent *e) override { QPushButton::focusInEvent(e); update(); }
};

// One setting: its name and a short explanation on the left, the control on the right, and whatever
// belongs under it (a status line, a preview) below. A hairline closes it.
class Row : public QWidget
{
public:
    static constexpr int kControlWidth = 236;

    Row(const QString &name, const QString &desc, QWidget *control, const QString &words = {})
        : m_name(name), m_desc(desc), m_words(words), m_control(control)
    {
        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 12, 0, 12);
        outer->setSpacing(8);
        auto *line = new QHBoxLayout;
        line->setContentsMargins(0, 0, 0, 0);
        line->setSpacing(24);
        auto *texts = new QVBoxLayout;
        texts->setContentsMargins(0, 0, 0, 0);
        texts->setSpacing(2);
        m_nameLabel = new QLabel(this);
        m_nameLabel->setProperty("role", "rowName");
        m_nameLabel->setWordWrap(true);
        m_nameLabel->setTextFormat(Qt::RichText);   // always escaped, see marked()
        texts->addWidget(m_nameLabel);
        m_descLabel = new QLabel(this);
        m_descLabel->setProperty("role", "rowDesc");
        m_descLabel->setWordWrap(true);
        m_descLabel->setTextFormat(Qt::RichText);
        texts->addWidget(m_descLabel);
        line->addLayout(texts, 1);
        if (control) {
            if (qobject_cast<QComboBox *>(control) || qobject_cast<QLineEdit *>(control))
                control->setFixedWidth(kControlWidth);
            else if (!qobject_cast<QCheckBox *>(control) && !qobject_cast<QPushButton *>(control)
                     && !control->layout())
                control->setFixedWidth(kControlWidth);
            // A button says itself what it does ("Log out"); the others have no words of their own.
            if (control->accessibleName().isEmpty() && !qobject_cast<QPushButton *>(control))
                control->setAccessibleName(name);
            if (control->accessibleDescription().isEmpty())
                control->setAccessibleDescription(desc);
            line->addWidget(control, 0, Qt::AlignVCenter);
        }
        outer->addLayout(line);
        m_below = outer;
        display(QString());
    }

    Row *below(QWidget *w, Qt::Alignment align = {}) { m_below->addWidget(w, 0, align); return this; }
    void setDesc(const QString &desc) { m_desc = desc; display(m_query); }
    // A longer explanation, opened by a click.
    Row *details(const QString &title, const QString &text)
    {
        auto *link = new Link(title, this);
        link->setFocusPolicy(Qt::TabFocus);
        auto *body = new QLabel(text, this);
        body->setProperty("role", "rowDesc");
        body->setWordWrap(true);
        body->hide();
        QObject::connect(link, &QPushButton::toggled, body, &QWidget::setVisible);
        return below(link, Qt::AlignLeft)->below(body);
    }

    // Not offered here (no receivers, nothing to switch): gone from the section and from searches.
    void setAvailable(bool on) { m_available = on; setVisible(on && matches(m_query)); }

    // Does the setting answer to what was typed? Its name, explanation, choices and extra words count.
    bool matches(const QString &query) const
    {
        if (!m_available) return false;
        if (query.isEmpty()) return true;
        QString all = m_name + QLatin1Char(' ') + m_desc + QLatin1Char(' ') + m_words;
        if (auto *combo = qobject_cast<QComboBox *>(m_control))
            for (int i = 0; i < combo->count(); ++i) all += QLatin1Char(' ') + combo->itemText(i);
        const QStringList parts = query.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (const QString &part : parts)
            if (!all.contains(part, Qt::CaseInsensitive)) return false;
        return true;
    }
    void display(const QString &query)
    {
        m_query = query;
        m_nameLabel->setText(marked(m_name));
        m_descLabel->setText(marked(m_desc));
        m_descLabel->setVisible(!m_desc.isEmpty());
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(QRect(0, height() - 1, width(), 1), theme().divider);
    }

private:
    QString marked(const QString &text) const
    {
        if (m_query.isEmpty()) return text.toHtmlEscaped();
        const PainterTheme t = theme();
        const QString word = m_query.split(QLatin1Char(' '), Qt::SkipEmptyParts).value(0);
        const qsizetype at = text.indexOf(word, 0, Qt::CaseInsensitive);
        if (word.isEmpty() || at < 0) return text.toHtmlEscaped();
        return text.left(at).toHtmlEscaped()
            + QStringLiteral("<span style=\"background-color:%1;color:%2\">").arg(t.accentSoft.name(), t.accentSoftInk.name())
            + text.mid(at, word.size()).toHtmlEscaped() + QStringLiteral("</span>")
            + text.mid(at + word.size()).toHtmlEscaped();
    }

    QString m_name, m_desc, m_words, m_query;
    bool m_available = true;
    QWidget *m_control = nullptr;
    QLabel *m_nameLabel = nullptr, *m_descLabel = nullptr;
    QVBoxLayout *m_below = nullptr;
};

// A section: its title, one line about it, its rows, and the rarely needed rows behind "More".
class Section : public QWidget
{
public:
    Section(const QString &title, const QString &about, QWidget *parent = nullptr)
        : QWidget(parent), m_title(title)
    {
        auto *lay = new QVBoxLayout(this);
        lay->setContentsMargins(0, 0, 0, 12);
        lay->setSpacing(0);
        m_titleLabel = new QLabel(title, this);
        m_titleLabel->setProperty("role", "sectionTitle");
        lay->addWidget(m_titleLabel);
        m_aboutLabel = new QLabel(about, this);
        m_aboutLabel->setProperty("role", "rowDesc");
        m_aboutLabel->setWordWrap(true);
        m_aboutLabel->setContentsMargins(0, 2, 0, 6);
        lay->addWidget(m_aboutLabel);
        m_rows = new QVBoxLayout;
        m_rows->setSpacing(0);
        lay->addLayout(m_rows);
    }
    QString title() const { return m_title; }
    void setAbout(const QString &about) { m_aboutLabel->setText(about); }

    Row *add(const QString &name, const QString &desc, QWidget *control, const QString &words = {})
    {
        // The section's own name finds all of it.
        auto *row = new Row(name, desc, control, words + QLatin1Char(' ') + m_title);
        (m_more ? m_moreRows : m_rows)->addWidget(row);
        m_all.append({ row, m_more != nullptr });
        return row;
    }
    // Something that is no setting of its own: shown with the section, never among search results.
    void addPlain(QWidget *w)
    {
        (m_more ? m_moreRows : m_rows)->addWidget(w);
        m_plain.append({ w, true });
    }
    void heading(const QString &text)
    {
        auto *l = new QLabel(text, this);
        l->setProperty("role", "groupTitle");
        l->setContentsMargins(0, 20, 0, 2);
        addPlain(l);
    }
    // Everything added after this is behind "More".
    void startMore()
    {
        m_more = new Link(QObject::tr("More"), this);
        m_more->setFocusPolicy(Qt::TabFocus);
        m_rows->addSpacing(12);
        m_rows->addWidget(m_more, 0, Qt::AlignLeft);
        m_moreBox = new QWidget(this);
        m_moreRows = new QVBoxLayout(m_moreBox);
        m_moreRows->setContentsMargins(0, 0, 0, 0);
        m_moreRows->setSpacing(0);
        m_rows->addWidget(m_moreBox);
        QObject::connect(m_more, &QPushButton::toggled, this, [this]() { arrange(); });
        arrange();
    }

    int hits(const QString &query) const
    {
        int n = 0;
        for (const Entry &e : m_all) n += e.row->matches(query);
        return n;
    }
    // Empty: the whole section. Otherwise only the settings that match.
    void setQuery(const QString &query)
    {
        m_query = query;
        arrange();
    }

private:
    struct Entry { Row *row; bool more; };
    struct Plain { QWidget *w; bool wanted; };

    void arrange()
    {
        const bool searching = !m_query.isEmpty();
        m_titleLabel->setProperty("role", searching ? "groupTitle" : "sectionTitle");
        m_aboutLabel->setVisible(!searching);
        for (const Entry &e : std::as_const(m_all)) {
            e.row->display(m_query);
            e.row->setVisible(e.row->matches(m_query));
        }
        for (const Plain &p : std::as_const(m_plain)) p.w->setVisible(!searching && p.wanted);
        if (m_more) {
            m_more->setVisible(!searching);
            m_moreBox->setVisible(searching || m_more->isChecked());
        }
    }

    QString m_title, m_query;
    QLabel *m_titleLabel = nullptr, *m_aboutLabel = nullptr;
    QVBoxLayout *m_rows = nullptr, *m_moreRows = nullptr;
    QPushButton *m_more = nullptr;
    QWidget *m_moreBox = nullptr;
    QVector<Entry> m_all;
    QVector<Plain> m_plain;
};

// A section's entry in the list on the left. In a narrow window only its icon.
class NavButton : public QPushButton
{
public:
    NavButton(const QString &glyph, const QString &text, QWidget *parent = nullptr)
        : QPushButton(parent), m_glyph(glyph)
    {
        setText(text);
        setAccessibleName(text);
        setCheckable(true);
        setCursor(Qt::PointingHandCursor);
        setMinimumHeight(26);   // 38, less on a low screen rather than one over the other
        setMaximumHeight(38);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        setFocusPolicy(Qt::TabFocus);
        setAttribute(Qt::WA_Hover);
    }
    QSize sizeHint() const override { return { 120, 38 }; }
    QSize minimumSizeHint() const override { return { 40, 26 }; }
    void setHits(int hits) { m_hits = hits; update(); }      // -1: no search
    void setCompact(bool on) { m_compact = on; setToolTip(on ? text() : QString()); update(); }

protected:
    void paintEvent(QPaintEvent *) override
    {
        const PainterTheme t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const bool on = isChecked() && m_hits < 0;
        if (on || underMouse()) {
            p.setPen(Qt::NoPen);
            p.setBrush(on ? t.bgSelected : t.bgHover);
            p.drawRoundedRect(rect(), PainterTheme::radiusControl, PainterTheme::radiusControl);
        }
        if (hasFocus()) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(t.accentText, 1.5));
            p.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), PainterTheme::radiusControl, PainterTheme::radiusControl);
        }
        if (m_hits == 0) p.setOpacity(0.45);
        p.setPen(on ? t.accentText : t.textPrimary);
        QFont icon(QStringLiteral("Segoe Fluent Icons"));
        icon.setFamilies({ QStringLiteral("Segoe Fluent Icons"), QStringLiteral("Segoe MDL2 Assets") });
        icon.setPixelSize(16);
        p.setFont(icon);
        p.drawText(m_compact ? rect() : QRect(12, 0, 20, height()), Qt::AlignCenter, m_glyph);
        if (m_compact) return;
        QFont f = font();
        f.setPixelSize(13);
        f.setWeight(on ? QFont::DemiBold : QFont::Normal);
        p.setFont(f);
        p.drawText(QRect(44, 0, width() - 80, height()), Qt::AlignLeft | Qt::AlignVCenter, text());
        if (m_hits > 0) {
            f.setWeight(QFont::DemiBold);
            p.setFont(f);
            p.setPen(t.accentText);
            p.drawText(QRect(0, 0, width() - 12, height()), Qt::AlignRight | Qt::AlignVCenter, QString::number(m_hits));
        }
    }

private:
    QString m_glyph;
    int m_hits = -1;
    bool m_compact = false;
};

// The four themes as small pictures. The combo box behind it (not shown) stays what is read and set.
class ThemeCards : public QWidget
{
public:
    explicit ThemeCards(QComboBox *themes, QWidget *parent = nullptr) : QWidget(parent), m_themes(themes)
    {
        setFixedHeight(96);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setAccessibleName(QObject::tr("Theme"));
        QObject::connect(themes, &QComboBox::currentIndexChanged, this, [this]() { update(); });
    }

protected:
    QRectF card(int i) const
    {
        const qreal w = qMin(130.0, (width() - 10.0 * (m_themes->count() - 1)) / m_themes->count());
        return { i * (w + 10), 0, w, 92 };
    }
    void mouseReleaseEvent(QMouseEvent *e) override
    {
        for (int i = 0; i < m_themes->count(); ++i)
            if (card(i).contains(e->position())) m_themes->setCurrentIndex(i);
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        const int step = e->key() == Qt::Key_Right ? 1 : e->key() == Qt::Key_Left ? -1 : 0;
        if (!step) { QWidget::keyPressEvent(e); return; }
        m_themes->setCurrentIndex(qBound(0, m_themes->currentIndex() + step, m_themes->count() - 1));
    }
    void focusInEvent(QFocusEvent *e) override { QWidget::focusInEvent(e); update(); }
    void focusOutEvent(QFocusEvent *e) override { QWidget::focusOutEvent(e); update(); }
    void paintEvent(QPaintEvent *) override
    {
        const PainterTheme now = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        for (int i = 0; i < m_themes->count(); ++i) {
            const PainterTheme t(PainterTheme::themeFromId(m_themes->itemData(i).toString(), PainterTheme::Theme::Vivid));
            const bool on = i == m_themes->currentIndex();
            const QRectF r = card(i).adjusted(1, 1, -1, -1);
            p.setPen(QPen(on ? now.accentText : now.divider, on ? 2 : 1));
            p.setBrush(now.bgSurface);
            p.drawRoundedRect(r, 10, 10);
            // A chat in that theme: the list, a message of someone else's, one of one's own.
            const QRectF pic = r.adjusted(7, 7, -7, -28);
            p.setPen(Qt::NoPen);
            p.setBrush(t.bgPrimary);
            p.drawRoundedRect(pic, 6, 6);
            p.setBrush(t.bgSidebar);
            p.drawRoundedRect(QRectF(pic.left(), pic.top(), pic.width() * 0.28, pic.height()), 6, 6);
            const qreal x = pic.left() + pic.width() * 0.36, w = pic.width() * 0.58;
            p.setBrush(t.bgSurface);
            p.drawRoundedRect(QRectF(x, pic.top() + 8, w * 0.7, 13), 5, 5);
            p.setBrush(t.accent);
            p.drawRoundedRect(QRectF(x + w * 0.45, pic.top() + 28, w * 0.55, 13), 5, 5);
            QFont f = font();
            f.setPixelSize(12);
            f.setWeight(on ? QFont::DemiBold : QFont::Normal);
            p.setFont(f);
            p.setPen(on ? now.accentText : now.textPrimary);
            p.drawText(QRectF(r.left() + 9, r.bottom() - 25, r.width() - 18, 22), Qt::AlignLeft | Qt::AlignVCenter,
                       m_themes->itemText(i));
            if (on && hasFocus()) {
                p.setBrush(Qt::NoBrush);
                p.setPen(QPen(now.accentText, 1));
                p.drawRoundedRect(r.adjusted(3, 3, -3, -3), 8, 8);
            }
        }
    }

private:
    QComboBox *m_themes;
};

} // namespace talq::settingsui
