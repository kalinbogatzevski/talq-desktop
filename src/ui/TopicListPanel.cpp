#include "TopicListPanel.h"

#include "core/TopicTitle.h"
#include "painter/ThreadsPainter.h"
#include "ui/ElidedLabel.h"
#include "ui/HoverTip.h"
#include "ui/SearchFieldClear.h"
#include "ui/TopicMenu.h"

#include <QDateTime>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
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
    talq::searchclear::attachMagnifier(m_search);
    m_search->installEventFilter(this);

    m_new = new QPushButton(mode == Mode::Popup ? tr("New") : QStringLiteral("\uE710"), this);       // Add
    m_new->setToolTip(tr("New topic"));
    m_new->setAccessibleName(tr("New topic"));
    m_pin = new QPushButton(mode == Mode::Popup ? tr("Keep open") : QStringLiteral("\uE712"), this);  // More
    m_pin->setToolTip(mode == Mode::Popup ? tr("Show the topics of this chat beside the messages")
                                          : tr("More"));
    m_pin->setAccessibleName(m_pin->toolTip());
    for (QPushButton *b : {m_new, m_pin}) {
        b->setCursor(Qt::PointingHandCursor);
        new talq::HoverTip(b);
        b->setFocusPolicy(Qt::NoFocus);
        if (mode == Mode::Popup) b->setFixedHeight(32);
        else                     b->setFixedSize(30, 32);
    }

    auto *top = new QHBoxLayout;
    top->setSpacing(mode == Mode::Popup ? 6 : 4);
    auto *find = top;
    if (mode == Mode::Column) {
        // Two rows, as high as those above the chats.
        m_title = new talq::ElidedLabel(this);
        m_title->setText(tr("Topics"));
        m_chat = new talq::ElidedLabel(this);
        auto *names = new QVBoxLayout;
        names->setContentsMargins(0, 0, 0, 0);
        names->setSpacing(1);
        names->addStretch(1);
        names->addWidget(m_title);
        names->addWidget(m_chat);
        names->addStretch(1);
        top->setContentsMargins(14, 0, 10, 0);
        top->addLayout(names, 1);
        find = new QHBoxLayout;
        find->setContentsMargins(10, 6, 10, 6);
    } else {
        top->setContentsMargins(10, 11, 10, 11);
    }
    find->addWidget(m_search, 1);
    top->addWidget(m_new);
    top->addWidget(m_pin);

    m_list = new ThreadsPainter(this);

    auto *lay = new QVBoxLayout(this);
    const int edge = mode == Mode::Popup ? 1 : 0;   // the pop-up's border
    lay->setContentsMargins(edge, edge, edge, edge);
    lay->setSpacing(0);
    if (mode == Mode::Column) {
        auto *bar = new QWidget(this);
        bar->setFixedHeight(54);
        bar->setLayout(top);
        lay->addWidget(bar);
        lay->addLayout(find);
    } else {
        lay->addLayout(top);
    }
    lay->addWidget(m_list, 1);

    connect(m_search, &QLineEdit::textChanged, m_list, &ThreadsPainter::setFilterText);
    connect(m_new, &QPushButton::clicked, this, [this]() {
        if (m_mode == Mode::Popup) hide();
        emit newTopicRequested();
    });
    connect(m_pin, &QPushButton::clicked, this, [this]() {
        if (m_mode == Mode::Popup) {
            hide();
            emit keepOpenRequested(true);
            return;
        }
        QMenu menu(this);
        QAction *tabs = menu.addAction(tr("Show as tabs above the messages"));
        QAction *list = menu.addAction(tr("Show under the chat in the chat list"));
        QAction *picked = menu.exec(m_pin->mapToGlobal(QPoint(0, m_pin->height() + 2)));
        if (picked == tabs) emit keepOpenRequested(false);
        else if (picked == list) emit listViewRequested();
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

void TopicListPanel::setChatName(const QString &name)
{
    if (!m_chat) return;
    m_chat->setText(name);
    m_title->setAccessibleName(tr("Topics of %1").arg(name));
}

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
    const int wanted = 54 + qMax(2, m_list->rowCount()) * ThreadsPainter::RowHeight + 2;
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
    m_search->setStyleSheet(talq::searchclear::sidebarPillStyleSheet(t, t.bgSurface));
    talq::searchclear::retint(m_search, t);
    if (m_title) {
        m_title->setStyleSheet(QStringLiteral("color:%1;font-size:15px;font-weight:600;").arg(hx(t.textPrimary)));
        m_chat->setStyleSheet(QStringLiteral("color:%1;font-size:11px;").arg(hx(t.textSecondary)));
    }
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
