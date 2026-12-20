#include "TopicListPanel.h"

#include "core/TopicTitle.h"
#include "painter/ThreadsPainter.h"
#include "ui/SearchFieldClear.h"
#include "ui/TopicMenu.h"

#include <QDateTime>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

TopicListPanel::TopicListPanel(Mode mode, QWidget *parent)
    : QWidget(parent, mode == Mode::Popup ? Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint
                                          : Qt::Widget)
    , m_mode(mode)
{
    setObjectName(QStringLiteral("topicListPanel"));
    setAttribute(Qt::WA_StyledBackground);

    m_search = new QLineEdit(this);
    m_search->setObjectName(QStringLiteral("topicSearch"));
    m_search->setPlaceholderText(tr("Search topics"));
    m_search->setAccessibleName(tr("Search topics"));
    m_search->setFixedHeight(32);
    talq::searchclear::attach(m_search, PainterTheme(m_theme));
    m_search->installEventFilter(this);

    m_new = new QPushButton(mode == Mode::Popup ? tr("New") : QStringLiteral("\uE710"), this);       // Add
    m_new->setToolTip(tr("New topic"));
    m_new->setAccessibleName(tr("New topic"));
    m_pin = new QPushButton(mode == Mode::Popup ? tr("Keep open") : QStringLiteral("\uE77A"), this);  // Unpin
    m_pin->setToolTip(mode == Mode::Popup ? tr("Show the topics of this chat beside the messages")
                                          : tr("Show the topics of this chat as a bar"));
    m_pin->setAccessibleName(m_pin->toolTip());
    for (QPushButton *b : {m_new, m_pin}) {
        b->setCursor(Qt::PointingHandCursor);
        b->setFocusPolicy(Qt::NoFocus);
        if (mode == Mode::Popup) b->setFixedHeight(32);
        else                     b->setFixedSize(30, 32);
    }

    auto *top = new QHBoxLayout;
    top->setContentsMargins(10, 10, 10, 8);
    top->setSpacing(6);
    top->addWidget(m_search, 1);
    top->addWidget(m_new);
    top->addWidget(m_pin);

    m_list = new ThreadsPainter(this);

    auto *lay = new QVBoxLayout(this);
    const int edge = mode == Mode::Popup ? 1 : 0;   // the pop-up's border
    lay->setContentsMargins(edge, edge, edge, edge);
    lay->setSpacing(0);
    lay->addLayout(top);
    lay->addWidget(m_list, 1);

    connect(m_search, &QLineEdit::textChanged, m_list, &ThreadsPainter::setFilterText);
    connect(m_new, &QPushButton::clicked, this, [this]() {
        if (m_mode == Mode::Popup) hide();
        emit newTopicRequested();
    });
    connect(m_pin, &QPushButton::clicked, this, [this]() {
        if (m_mode == Mode::Popup) hide();
        emit keepOpenRequested(m_mode == Mode::Popup);
    });
    connect(m_list, &ThreadsPainter::threadClicked, this, [this](int id, const QString &title) {
        if (m_mode == Mode::Popup) hide();
        else                       m_search->clear();
        emit topicChosen(id, title);
        if (m_mode == Mode::Column) emit searchLeft();
    });
    connect(m_list, &ThreadsPainter::menuRequested, this, [this](int id, const QString &title, const QPoint &at) {
        // The pop-up goes first: the menu's own dialogs could not be reached behind it.
        QWidget *owner = this;
        if (m_mode == Mode::Popup) {
            owner = parentWidget();
            hide();
        }
        talq::showTopicMenu(owner, m_model, id, title, m_threadsCapable, at,
                            [this]() { emit subscribedTopicsRequested(); });
    });
    restyle();
}

void TopicListPanel::setModel(ThreadListModel *model)
{
    m_model = model;
    m_list->setModel(model);
    if (model)
        connect(model, &ThreadListModel::tokenChanged, this, [this]() {
            m_search->clear();
            if (m_mode == Mode::Popup) hide();
        });
}

void TopicListPanel::setTheme(PainterTheme::Theme t)
{
    m_theme = t;
    m_list->setTheme(t);
    talq::searchclear::retint(m_search, PainterTheme(t));
    restyle();
}

void TopicListPanel::setSelectedThreadId(int id) { m_list->setSelectedThreadId(id); }
void TopicListPanel::setCountMuted(bool on) { m_list->setCountMuted(on); }

void TopicListPanel::focusSearch()
{
    m_search->setFocus(Qt::ShortcutFocusReason);
    m_search->selectAll();
}

void TopicListPanel::popupUnder(const QRect &anchor, const QRect &bounds)
{
    if (isVisible() || QDateTime::currentMSecsSinceEpoch() - m_hiddenAtMs < 200) return;
    m_search->clear();
    m_list->clearMark();
    const int w = qMin(380, bounds.width() - 16);
    const int wanted = 52 + qMax(2, m_list->rowCount()) * ThreadsPainter::RowHeight + 2;
    const int top = anchor.bottom() + 6;
    const int h = qBound(160, wanted, qMax(160, qMin(560, bounds.bottom() - 8 - top)));
    const int x = qBound(bounds.left() + 8, anchor.right() - w + 1, qMax(bounds.left() + 8, bounds.right() - 8 - w));
    setGeometry(x, top, w, h);
    m_list->setHoldOrder(true);
    show();
    focusSearch();
}

void TopicListPanel::hideEvent(QHideEvent *e)
{
    QWidget::hideEvent(e);
    if (m_mode != Mode::Popup) return;
    m_hiddenAtMs = QDateTime::currentMSecsSinceEpoch();
    m_list->setHoldOrder(false);
}

bool TopicListPanel::eventFilter(QObject *watched, QEvent *e)
{
    if (watched == m_search && e->type() == QEvent::KeyPress) {
        switch (static_cast<QKeyEvent *>(e)->key()) {
        case Qt::Key_Down:   m_list->moveMark(1);  return true;
        case Qt::Key_Up:     m_list->moveMark(-1); return true;
        case Qt::Key_Return:
        case Qt::Key_Enter:  m_list->openMarked(); return true;
        case Qt::Key_Escape:
            if (!m_search->text().isEmpty()) break;   // SearchFieldClear empties it
            if (m_mode == Mode::Popup) { hide(); return true; }
            m_list->clearMark();
            emit searchLeft();
            return true;
        default: break;
        }
    }
    return QWidget::eventFilter(watched, e);
}

void TopicListPanel::restyle()
{
    const PainterTheme t(m_theme);
    const auto hx = [](const QColor &c) { return c.name(QColor::HexRgb); };
    setStyleSheet(QStringLiteral("QWidget#topicListPanel { background: %1; border: %2; }")
        .arg(hx(t.bgSecondary), m_mode == Mode::Popup ? QStringLiteral("1px solid ") + hx(t.divider)
                                                    : QStringLiteral("none")));
    m_search->setStyleSheet(QStringLiteral(
        "QLineEdit { background: %1; color: %2; border: 1px solid %3; border-radius: 8px; padding: 0 10px;"
        "  font-size: 13px; }"
        "QLineEdit:focus { border-color: %4; }")
        .arg(hx(t.bgSurface), hx(t.textPrimary), hx(t.divider), hx(t.accent)));
    const QString words = QStringLiteral(
        "QPushButton { background: %1; color: %2; border: none; border-radius: 8px; padding: 0 12px;"
        "  font-size: 12px; font-weight: 600; }"
        "QPushButton:hover { background: %3; }")
        .arg(hx(t.bgHover), hx(t.textPrimary), hx(t.bgSelected));
    const QString icons = QStringLiteral(
        "QPushButton { background: transparent; color: %1; border: none; border-radius: 8px; font-size: 14px;"
        "  font-family: 'Segoe Fluent Icons','Segoe MDL2 Assets','Segoe UI Symbol'; }"
        "QPushButton:hover { background: %2; color: %3; }")
        .arg(hx(t.textSecondary), hx(t.bgSelected), hx(t.textPrimary));
    for (QPushButton *b : {m_new, m_pin})
        b->setStyleSheet(m_mode == Mode::Popup ? words : icons);
}
