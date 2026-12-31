#include "core/TopicTitle.h"
#include "SidebarPainter.h"
#include "models/ConversationListModel.h"
#include "core/ApiClient.h"
#include "core/AvatarFetchPolicy.h"
#include "core/SignalingClient.h"
#include "core/ShiftStatusService.h"
#include "painter/ShiftColor.h"
#include "core/ConversationKind.h"
#include "core/Talk25Rooms.h"
#include "core/TooltipText.h"
#include "EmojiTextRenderer.h"
#include "VectorIcons.h"
#include <QStyleHints>
#include <QGuiApplication>
#include <QApplication>
#include <QCursor>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QPainter>
#include <QPainterPath>
#include <QPaintEvent>
#include <QPointer>
#include <QTimer>
#include <QWheelEvent>
#include <QMouseEvent>
#include <QHoverEvent>
#include <QHelpEvent>
#include <QToolTip>
#include <QNetworkReply>
#include <QFontMetrics>
#include <QtMath>
#include <QDateTime>
#include <algorithm>
#include <optional>

namespace {

// A dragged conversation travels as THIS type and no other. Not text/plain and
// above all not text/uri-list: ChatPainter's file-drop handler accepts any URL
// mime, so a URL-shaped payload could be dropped onto the open chat and
// uploaded. Foreign drops (files, text) are ignored by the sidebar for the same
// reason in reverse -- it has no use for them.
constexpr const char *kConversationMime = SidebarPainter::kConversationMime;

// While a drag hovers this close to the top or bottom edge the list scrolls
// toward that edge, faster the nearer the edge (talq::dragAutoScrollStep).
constexpr int kDragScrollZone = 36;        // px
constexpr int kDragScrollMaxStep = 14;     // px per tick at the very edge
constexpr int kDragScrollTickMs = 30;

} // namespace

// ═══════════════════════════════════════════════════════
// Constructor
// ═══════════════════════════════════════════════════════

SidebarPainter::SidebarPainter(QWidget *parent)
    : QWidget(parent)
    , m_theme(m_darkMode, 1.0)
{
    setAttribute(Qt::WA_Hover);
    setMouseTracking(true);
    // Only for dragging a conversation onto a folder; dragEnterEvent refuses
    // everything else (and everything at all unless folders are in force).
    setAcceptDrops(true);
    m_dragScrollTimer = new QTimer(this);
    m_dragScrollTimer->setInterval(kDragScrollTickMs);
    connect(m_dragScrollTimer, &QTimer::timeout, this, &SidebarPainter::onDragScrollTick);
}

qint64 SidebarPainter::avatarCacheBytes() const
{
    qint64 total = 0;
    for (auto it = m_avatarCache.cbegin(); it != m_avatarCache.cend(); ++it)
        total += it.value().sizeInBytes();
    return total;
}

// ═══════════════════════════════════════════════════════
// Properties
// ═══════════════════════════════════════════════════════

void SidebarPainter::setModel(ConversationListModel *mdl)
{
    if (mdl == m_model) return;

    if (m_model) {
        disconnect(m_model, nullptr, this, nullptr);
    }

    m_model = mdl;

    if (m_model) {
        connect(m_model, &QAbstractItemModel::dataChanged, this, &SidebarPainter::onDataChanged);
        connect(m_model, &QAbstractItemModel::modelReset, this, &SidebarPainter::onModelReset);
        connect(m_model, &QAbstractItemModel::rowsInserted, this, &SidebarPainter::onRowsInserted);
        connect(m_model, &QAbstractItemModel::rowsRemoved, this, &SidebarPainter::onRowsRemoved);
    }

    rebuildLayouts();
}

void SidebarPainter::setOwnSlot(const QString &slot)
{
    if (slot == m_ownSlot) return;
    // Its rows were here already, as another account's: they stay until its list is on screen itself.
    QVector<ConversationLayout> rows;
    for (const ConversationLayout &cl : std::as_const(m_layouts)) {
        if (cl.account < 0 || m_others[cl.account].slot != slot) continue;
        rows.append(cl);
        rows.last().token = cl.room;
    }
    if (!rows.isEmpty()) m_keptRows.insert(slot, rows);
    m_ownSlot = slot;
    m_avatarPending.clear();     // asked as the account before; an answer finds its marker gone
    update();
}

void SidebarPainter::forgetAccount(const QString &slot)
{
    const QString of = slot + QLatin1Char('|');
    m_keptRows.remove(slot);
    const auto drop = [&of](auto &hash) { hash.removeIf([&of](const auto &it) { return it.key().startsWith(of); }); };
    drop(m_avatarCache);
    drop(m_avatarPending);
    drop(m_avatarFetchedMs);
    update();
}

void SidebarPainter::setAccounts(bool together, const QString &ownName, const QColor &ownHue,
                                 const QVector<OtherAccount> &others)
{
    bool same = together == m_together && ownName == m_ownName && ownHue == m_ownHue && others.size() == m_others.size();
    for (int i = 0; same && i < others.size(); ++i) {
        same = others[i].slot == m_others[i].slot && others[i].name == m_others[i].name && others[i].hue == m_others[i].hue
            && others[i].chats == m_others[i].chats && others[i].api == m_others[i].api;
    }
    if (same) return;
    const bool was = this->together();
    for (const OtherAccount &o : std::as_const(m_others))
        if (o.chats) disconnect(o.chats, nullptr, this, nullptr);
    m_together = together;
    m_ownName = ownName;
    m_ownHue = ownHue;
    m_others = others;
    if (this->together()) {
        for (const OtherAccount &o : std::as_const(m_others)) {
            if (!o.chats) continue;
            connect(o.chats, &QAbstractItemModel::dataChanged, this, &SidebarPainter::onDataChanged);
            connect(o.chats, &QAbstractItemModel::modelReset, this, &SidebarPainter::onModelReset);
            connect(o.chats, &QAbstractItemModel::rowsInserted, this, &SidebarPainter::onRowsInserted);
            connect(o.chats, &QAbstractItemModel::rowsRemoved, this, &SidebarPainter::onRowsRemoved);
        }
    } else {
        m_keptRows.clear();
        if (!was) return;        // the list is as it was
        m_scrollY = 0;
    }
    rebuildLayouts();
}

void SidebarPainter::keepRows()
{
    if (!together()) return;
    QVector<ConversationLayout> rows;
    for (const ConversationLayout &cl : std::as_const(m_layouts))
        if (cl.account < 0) rows.append(cl);
    m_keptRows.insert(m_ownSlot, rows);
}

void SidebarPainter::setApi(ApiClient *api)
{
    if (api == m_api) return;
    m_api = api;
}

void SidebarPainter::setShiftStatus(ShiftStatusService *shiftStatus)
{
    if (shiftStatus == m_shiftStatus) return;
    if (m_shiftStatus) disconnect(m_shiftStatus, nullptr, this, nullptr);
    m_shiftStatus = shiftStatus;
    update();
    // Repaint when a batch lands, so markers appear without waiting for the
    // next model refresh.
    if (m_shiftStatus) {
        connect(m_shiftStatus, &ShiftStatusService::statusesChanged,
                this, qOverload<>(&QWidget::update));
    }
}

void SidebarPainter::setSignaling(SignalingClient *signaling)
{
    if (signaling == m_signaling) return;
    m_signaling = signaling;
    // Repaint when peer client info arrives so the TalQ badge appears
    // without waiting for the next model update.
    if (m_signaling) {
        connect(m_signaling, &SignalingClient::peerClientInfoChanged,
                this, [this]() { update(); });
    }
}

void SidebarPainter::setDarkMode(bool dark)
{
    if (m_darkMode == dark) return;
    m_darkMode = dark;
    m_theme = PainterTheme(m_darkMode, 1.0);
    update();
}

void SidebarPainter::setTheme(PainterTheme::Theme t)
{
    if (m_themeId == t) return;
    m_themeId = t;
    m_theme = PainterTheme(t, 1.0);
    update();
}

void SidebarPainter::setSelectedIndex(int idx)
{
    if (m_selectedIndex == idx) return;
    m_selectedIndex = idx;
    m_selectedToken = (idx >= 0 && idx < m_layouts.size()) ? m_layouts[idx].token : QString();
    refreshFilterForSelection();
    update();
    emit selectedIndexChanged();
}

void SidebarPainter::setSqueezed(bool sq)
{
    if (m_squeezed == sq) return;
    // The same rows at the same places, headers included: the list changes between the two under the
    // pointer (it opens when the mouse comes to it), and nothing may move away from there.
    m_squeezed = sq;
    if (!m_topics.isEmpty()) rebuildLayouts();   // the topics under the open chat stand only in the whole list
    update();
}

void SidebarPainter::setFilterText(const QString &text)
{
    if (m_filterText == text) return;
    m_filterText = text;
    if (text.trimmed().size() < 2) {   // too short to search: drop the last results now
        m_people.clear();
        m_peopleNotice.clear();
        m_hoveredPerson = -1;
    }
    rebuildLayouts();
    if (text.isEmpty()) followSelected();    // a chat found in another folder was opened
}

void SidebarPainter::setSortMode(int mode)
{
    if (m_sortMode == mode) return;
    m_sortMode = mode;
    rebuildLayouts();
}

void SidebarPainter::refreshFilterForSelection()
{
    if (m_filterMode == FilterAll && m_tagFilterId.isEmpty()) return;
    QTimer::singleShot(QGuiApplication::styleHints()->mouseDoubleClickInterval(), this, [this]() { rebuildLayouts(); });
}

void SidebarPainter::setFilterMode(int mode)
{
    if (m_filterMode == mode) return;
    m_filterMode = mode;
    rebuildLayouts();
}

void SidebarPainter::setTagFilter(const QString &tagId)
{
    if (m_tagFilterId == tagId) return;
    m_tagFilterId = tagId;
    rebuildLayouts();
}

QString SidebarPainter::tagFilterName() const
{
    return m_tagFilterName;
}

void SidebarPainter::setTagFilterName(const QString &name)
{
    // Display-only: the empty-state message names the tag the user picked
    // rather than showing its numeric id, which would mean nothing to them.
    if (m_tagFilterName == name) return;
    m_tagFilterName = name;
    update();
}

// ═══════════════════════════════════════════════════════
// Model signal handlers
// ═══════════════════════════════════════════════════════

void SidebarPainter::onDataChanged(const QModelIndex &, const QModelIndex &)
{
    rebuildLayouts();
}

void SidebarPainter::onModelReset()
{
    rebuildLayouts();
}

void SidebarPainter::onRowsInserted(const QModelIndex &, int, int)
{
    rebuildLayouts();
}

void SidebarPainter::onRowsRemoved(const QModelIndex &, int, int)
{
    rebuildLayouts();
}

// ═══════════════════════════════════════════════════════
// Layout
// ═══════════════════════════════════════════════════════

ConversationLayout SidebarPainter::readRow(const ConversationListModel *model, int row)
{
    const QModelIndex idx = model->index(row);
    ConversationLayout cl;
    cl.token = model->data(idx, ConversationListModel::TokenRole).toString();
    cl.displayName = model->data(idx, ConversationListModel::DisplayNameRole).toString();
    cl.lastMessage = model->data(idx, ConversationListModel::LastMessageRole).toString();
    cl.lastAuthor = model->data(idx, ConversationListModel::LastAuthorRole).toString();
    cl.userStatus = model->data(idx, ConversationListModel::UserStatusRole).toString();
    cl.userStatusMessage = model->data(idx, ConversationListModel::UserStatusMessageRole).toString();
    cl.userStatusIcon    = model->data(idx, ConversationListModel::UserStatusIconRole).toString();
    cl.participantUserId = model->data(idx, ConversationListModel::ActorIdRole).toString();
    cl.conversationType = model->data(idx, ConversationListModel::TypeRole).toInt();
    cl.unreadCount = model->data(idx, ConversationListModel::UnreadCountRole).toInt();
    cl.unreadMention = model->data(idx, ConversationListModel::UnreadMentionRole).toBool();
    cl.unreadMentionDirect = model->data(idx, ConversationListModel::UnreadMentionDirectRole).toBool();
    cl.mutedCount = model->data(idx, ConversationListModel::MutedUnreadRole).toInt();
    cl.isArchived = model->data(idx, ConversationListModel::ArchivedRole).toBool();
    cl.isFavorite = model->data(idx, ConversationListModel::FavoriteRole).toBool();
    cl.lastActivity = model->data(idx, ConversationListModel::LastActivityRole).toLongLong();
    cl.notificationLevel = model->data(idx, ConversationListModel::NotificationLevelRole).toInt();
    cl.tagIds = model->data(idx, ConversationListModel::TagIdsRole).toStringList();
    cl.attributes = model->data(idx, ConversationListModel::AttributesRole).toInt();
    cl.hasCall = model->data(idx, ConversationListModel::HasCallRole).toBool();

    cl.timeString = PainterTheme::formatRelativeTime(cl.lastActivity);
    cl.previewText = PainterTheme::formatPreviewText(cl.lastAuthor, cl.lastMessage);

    return cl;
}

void SidebarPainter::rebuildLayouts()
{
    // Preserve selection across rebuilds: save the selected token
    QString prevSelectedToken = m_selectedToken;
    if (prevSelectedToken.isEmpty() && m_selectedIndex >= 0 && m_selectedIndex < m_layouts.size())
        prevSelectedToken = m_layouts[m_selectedIndex].token;

    m_layouts.clear();
    m_rows.clear();
    m_matching.clear();
    m_listEmpty = true;
    // Conversation indices that survive the text/mode/tag filters, in display
    // order. buildVisibleRows() turns this into m_rows — flat, or split into
    // tag or folder sections when grouping is on.
    QVector<int> matching;

    if (!m_model) {
        update();
        return;
    }

    int count = m_model->rowCount();
    m_layouts.reserve(count);

    for (int i = 0; i < count; ++i)
        m_layouts.append(readRow(m_model, i));       // a row's place here is its place in the model
    if (together() && !m_model->loadedOnce()) {
        for (ConversationLayout cl : m_keptRows.value(m_ownSlot)) {
            cl.account = ConversationLayout::kComing;
            m_layouts.append(cl);
        }
    }
    // After them those of the other accounts; the sorting below mixes them.
    for (int a = 0; together() && a < m_others.size(); ++a) {
        const OtherAccount &o = m_others[a];
        const auto add = [this, a, &o](ConversationLayout cl) {
            cl.account = a;
            if (cl.room.isEmpty()) cl.room = cl.token;
            cl.token = QLatin1Char('@') + o.slot + QLatin1Char('/') + cl.room;
            m_layouts.append(cl);
        };
        if (o.chats && o.chats->loadedOnce()) {
            m_keptRows.remove(o.slot);
            for (int i = 0, n = o.chats->rowCount(); i < n; ++i)
                add(readRow(o.chats, i));
        } else {
            const QVector<ConversationLayout> kept = m_keptRows.value(o.slot);
            for (const ConversationLayout &cl : kept)
                add(cl);
        }
    }

    // Build visible indices (text filter + filter mode)
    for (int i = 0; i < m_layouts.size(); ++i) {
        const ConversationLayout &cl = m_layouts[i];

        if (!m_filterText.isEmpty() &&
            !cl.displayName.contains(m_filterText, Qt::CaseInsensitive))
            continue;

        // Archived rooms are hidden from EVERY mode except the archived one.
        // Filtering them out here rather than per-case is deliberate: an
        // archived room must not reappear just because it is unread, a
        // favourite, or a group. That is the whole point of archiving it.
        // The open chat is never hidden by a view or a tag (owner, 2026-12-21); a search shows only what matches.
        if (!prevSelectedToken.isEmpty() && cl.token == prevSelectedToken) {
            matching.append(i);
            continue;
        }

        if (cl.isArchived != (m_filterMode == FilterArchived))
            continue;

        bool modeOk = true;
        switch (m_filterMode) {
        // Any unread badge on the row, the grey (muted) count too: news in a muted chat is still
        // unread, only quieter (owner, 2026-12-06). "Unread first" keeps the coloured number.
        case FilterUnread:    modeOk = cl.unreadCount > 0 || cl.mutedCount > 0; break;
        case FilterFavorites: modeOk = cl.isFavorite;               break;
        case FilterDirect:    modeOk = cl.conversationType == 1;    break;  // OneToOne
        case FilterGroups:    modeOk = cl.conversationType == 2
                                    || cl.conversationType == 3;    break;  // Group / Public
        case FilterArchived:  modeOk = true;                        break;  // already filtered above
        case FilterAll:
        default:              modeOk = true;                        break;
        }
        if (!modeOk)
            continue;

        // Talk 24 tag filter, applied on top of the built-in mode filter so
        // the two compose (e.g. "unread" AND tagged "Work"). The two "!"-
        // prefixed pseudo-tags mirror the server's special tag types:
        // favourites, and "Other" = carries no tags at all.
        if (!m_tagFilterId.isEmpty()) {
            bool tagOk;
            if (m_tagFilterId == QLatin1String("!favorites"))
                tagOk = cl.isFavorite;
            else if (m_tagFilterId == QLatin1String("!other"))
                tagOk = cl.tagIds.isEmpty();
            else
                tagOk = cl.account < 0 && cl.tagIds.contains(m_tagFilterId);   // a tag is one account's
            if (!tagOk)
                continue;
        }

        matching.append(i);
    }

    // Sort visible indices. Favorites are always grouped first (except when
    // already filtering to favorites), then the chosen sort key applies.
    const QVector<ConversationLayout> &L = m_layouts;
    // When grouping by tag is on, the Favourites SECTION does the favourites-
    // first job; keeping the flat favourites-float as well would pull
    // favourites to the top of every other section too. Folders have no such
    // section, so with folders the float stays on: each folder is a stable
    // slice of this sorted list, which puts a favourite at the top of ITS
    // folder (and keeps it floating in the flat list when there are no folders).
    const bool groupFavs = (m_filterMode != FilterFavorites) && (m_groupMode != GroupTags || together());
    const int sortMode = m_sortMode;
    // One chat can be in two accounts, with the same time: then the accounts decide, always in the same order, so a
    // row stays where it is when its account comes on screen.
    const auto later = [this](const ConversationLayout &x, const ConversationLayout &y) {
        if (x.lastActivity != y.lastActivity) return x.lastActivity > y.lastActivity;
        const auto slot = [this](const ConversationLayout &c) { return c.account < 0 ? m_ownSlot : m_others[c.account].slot; };
        return x.account != y.account && slot(x) < slot(y);
    };
    std::stable_sort(matching.begin(), matching.end(),
                     [&L, groupFavs, sortMode, later](int a, int b) {
        const ConversationLayout &x = L[a];
        const ConversationLayout &y = L[b];
        if (groupFavs && x.isFavorite != y.isFavorite)
            return x.isFavorite;            // favorites first
        switch (sortMode) {
        case SortName:
            return x.displayName.localeAwareCompare(y.displayName) < 0;
        case SortUnread: {
            const bool xu = x.unreadCount > 0;
            const bool yu = y.unreadCount > 0;
            if (xu != yu) return xu;        // unread first
            if (xu && x.unreadCount != y.unreadCount)
                return x.unreadCount > y.unreadCount;
            return later(x, y);
        }
        case SortRecent:
        default:
            return later(x, y);
        }
    });

    buildVisibleRows(matching);
    m_matching = matching;
    if (foldersBranchActive()) {
        countForStrip();
        emit folderCountsChanged();
    }

    // Restore selection: find the new index for the previously selected token
    if (!prevSelectedToken.isEmpty()) {
        m_selectedIndex = -1;
        for (int i = 0; i < m_layouts.size(); ++i) {
            if (m_layouts[i].token == prevSelectedToken) {
                m_selectedIndex = i;
                break;
            }
        }
        m_selectedToken = prevSelectedToken;
    }

    clampScroll();
    // m_hoveredRow is an index into the rows just rebuilt. In folder mode the
    // rows change under a still pointer (a header toggled, a chat filed, the
    // 30 s refresh), so re-derive it rather than leave the highlight on
    // whatever now has that index.
    if (m_groupMode == GroupFolders)
        refreshHover();
    update();
}

void SidebarPainter::setTopics(const QString &token, const QVector<SidebarTopic> &topics, int openId, bool canStart)
{
    QVector<SidebarTopic> all = topics;
    if (!all.isEmpty() && canStart) all.append({ -1, tr("New topic"), 0, false, false, false });
    if (token == m_topicsToken && openId == m_openTopic && all.size() == m_topics.size()) {
        bool same = true;
        for (int i = 0; i < all.size() && same; ++i)
            same = all[i].id == m_topics[i].id && all[i].title == m_topics[i].title && all[i].unread == m_topics[i].unread
                && all[i].mention == m_topics[i].mention && all[i].muted == m_topics[i].muted;
        if (same) return;
    }
    m_topicsToken = token;
    m_topics = all;
    m_openTopic = openId;
    rebuildLayouts();
}

// Under the open chat's row, as many rows as it has topics; nowhere while the list is icons.
void SidebarPainter::insertTopicRows()
{
    if (m_topics.isEmpty() || m_squeezed || m_topicsToken.isEmpty() || m_topicsToken != m_selectedToken
        || m_topicsFolded.contains(m_topicsToken)) return;
    for (size_t i = 0; i < m_rows.size(); ++i) {
        if (m_rows[i].isHeader() || m_rows[i].isTopic() || m_layouts[m_rows[i].layoutIndex].token != m_topicsToken) continue;
        std::vector<talq::SidebarRow> under;
        for (int t = 0; t < m_topics.size(); ++t) {
            talq::SidebarRow r;
            r.topic = t;
            r.folderIndex = m_rows[i].folderIndex;
            r.tagIndex = m_rows[i].tagIndex;
            under.push_back(r);
        }
        m_rows.insert(m_rows.begin() + i + 1, under.begin(), under.end());
        break;   // under its first place only (a chat may stand in two tag sections)
    }
    talq::assignRowGeometry(m_rows, RowHeight, HeaderHeight, TopicRowHeight);
}

void SidebarPainter::paintTopicRow(QPainter *p, const talq::SidebarRow &row, int visibleIdx)
{
    const SidebarTopic &t = m_topics[row.topic];
    const qreal top = row.y - m_scrollY;
    const qreal h = row.height;
    const bool open = t.id >= 0 && t.id == m_openTopic;
    const bool hovered = visibleIdx == m_hoveredRow;
    if (open || hovered) p->fillRect(QRectF(0, top, width(), h), open ? m_theme.accentSoft : m_theme.bgHover);
    if (open) {
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.accent);
        p->drawRoundedRect(QRectF(0, top + h * 0.25, SelectionBarWidth, h * 0.5), 2, 2);
    }
    // Under the middle of the chat's picture: a thin line joins its topics to it.
    const qreal stem = PainterTheme::spacingLarge + AvatarSize / 2.0;
    p->fillRect(QRectF(stem, top, 1, h), m_theme.divider);
    const qreal markLeft = stem + 12;

    QFont markFont;
    markFont.setPixelSize(m_theme.fontSizeNormal);
    QString mark, name = t.title;
    QColor markInk = m_theme.textMuted;
    if (t.id == -1) {
        mark = QStringLiteral("+");
        markInk = m_theme.accentText;
    } else if (t.id == 0) {
        mark = QStringLiteral("\u2605");
    } else {
        const talq::TopicTitle tt = talq::splitTopicTitle(t.title);
        mark = tt.icon.isEmpty() ? QStringLiteral("#") : tt.icon;
        name = tt.name;
    }
    p->setFont(markFont);
    p->setPen(markInk);
    p->drawText(QRectF(markLeft, top, 20, h), Qt::AlignCenter, mark);

    const qreal textLeft = markLeft + 26;
    qreal textRight = width() - PainterTheme::spacingNormal;
    if (t.unread > 0) {
        const QRectF badge(textRight - 40, top, 40, h);
        if (t.muted && !t.directMention) paintMutedBadge(p, t.unread, badge);
        else                             paintUnreadBadge(p, t.unread, t.mention, t.directMention, badge);
        textRight -= unreadBadgeWidth(t.unread) + PainterTheme::spacingSmall;
    }
    QFont nameFont;
    nameFont.setPixelSize(m_theme.fontSizeSmall);
    if (t.unread > 0 && !t.muted) nameFont.setWeight(QFont::DemiBold);
    p->setFont(nameFont);
    p->setPen(t.id == -1 ? m_theme.accentText : t.muted ? m_theme.textMuted : open ? m_theme.textPrimary : m_theme.textSecondary);
    p->drawText(QRectF(textLeft, top, textRight - textLeft, h), Qt::AlignVCenter | Qt::AlignLeft,
                QFontMetrics(nameFont).elidedText(name, Qt::ElideRight, int(textRight - textLeft)));
}

void SidebarPainter::buildVisibleRows(const QVector<int> &matching)
{
    buildChatRows(matching);
    insertTopicRows();
}

void SidebarPainter::buildChatRows(const QVector<int> &matching)
{
    m_rows.clear();
    m_tagSectionCounts.clear();
    m_folderRollups.clear();
    m_otherRollup = talq::FolderRollup();
    const int rowH = RowHeight;

    // Folders have their own branch, tested FIRST: the tag branch below is
    // skipped on a server with no tags (pre-Talk-24) or with tag grouping off,
    // and folders are local, so they must work there too.
    if (foldersBranchActive()) {
        buildFolderRows(matching, rowH);
        return;
    }

    // Grouping is off, or no tags: emit the flat list. This is byte-for-byte the 0.64 layout, and
    // sidebar-row-layout-test pins that the geometry still matches the old
    // `visibleIdx * rowH` arithmetic exactly. (Folder mode with no folder
    // lands here too: groupByTag() is false, so it is the flat list.)
    if (!groupByTag() || m_tags.isEmpty() || together()) {
        m_rows.reserve(matching.size());
        for (int idx : matching) {
            talq::SidebarRow r;
            r.layoutIndex = idx;
            m_rows.push_back(r);
        }
        talq::assignRowGeometry(m_rows, rowH, HeaderHeight);
        m_listEmpty = m_rows.empty();
        return;
    }

    // Grouped. A conversation appears under EVERY section it belongs to, which
    // is how a favourite that is also tagged "Work" shows in both — matching
    // how favourites have always behaved here (pinned above, still listed).
    // Sections with no conversations are omitted entirely rather than rendered
    // empty; "Other" in particular is empty exactly when everything is tagged.
    for (int t = 0; t < m_tags.size(); ++t) {
        const SidebarTag &tag = m_tags[t];

        QVector<int> members;
        for (int idx : matching) {
            const ConversationLayout &cl = m_layouts[idx];
            bool in;
            if (tag.id == QLatin1String("!favorites"))
                in = cl.isFavorite;
            else if (tag.id == QLatin1String("!other"))
                in = cl.tagIds.isEmpty();
            else
                in = cl.tagIds.contains(tag.id);
            if (in)
                members.append(idx);
        }
        if (members.isEmpty())
            continue;
        m_tagSectionCounts.insert(tag.id, members.size());

        talq::SidebarRow h;
        h.layoutIndex = -1;
        h.tagIndex = t;
        m_rows.push_back(h);

        // A collapsed section keeps its header (that is how you re-open it)
        // but contributes no conversation rows.
        if (tag.collapsed)
            continue;
        for (int idx : members) {
            talq::SidebarRow r;
            r.layoutIndex = idx;
            r.tagIndex = t;
            m_rows.push_back(r);
        }
    }

    talq::assignRowGeometry(m_rows, rowH, HeaderHeight);
    m_listEmpty = m_rows.empty();
}

bool SidebarPainter::folderDisplayedClosed(int folderIndex) const
{
    if (!m_filterText.isEmpty())
        return false;       // a search shows every folder open (D5)
    if (folderIndex == talq::kFolderOther)
        return m_otherCollapsed;
    return folderIndex >= 0 && folderIndex < m_folders.size()
        && m_folders[folderIndex].collapsed;
}

void SidebarPainter::buildFolderRows(const QVector<int> &matching, int rowH)
{
    // Nothing matched: the "No conversations ..." panel is what paints, and it
    // covers the whole list. The rows must be empty too, or empty-folder headers
    // would sit under it unseen yet still answer a click (toggle and persist a
    // folder nobody can see), a right-click (a Rename / Delete menu for it) and
    // the wheel. m_rows was cleared by buildVisibleRows(). The price: a folder
    // made while nothing matches stays unseen until a conversation does.
    if (matching.isEmpty()) {
        m_listEmpty = true;
        return;
    }

    const bool searching = !m_filterText.isEmpty();
    // "A filter is active" for the empty-folder rule is exactly what
    // rebuildLayouts() filters on besides the always-on archived rule: a text
    // search, a filter mode other than All, a tag filter.
    const bool filterActive = searching || m_filterMode != FilterAll
                              || !m_tagFilterId.isEmpty();

    // Partition the already filtered AND sorted list, stably: each folder (and
    // Other) gets its slice in the order `matching` already has, so favourites
    // float inside their folder and every sort mode applies per folder. One
    // O(1) hash lookup per conversation; nothing here touches disk.
    const int nFolders = m_folders.size();
    QVector<QVector<int>> members(nFolders);
    QVector<int> other;
    m_folderRollups.resize(nFolders);
    for (int idx : matching) {
        const ConversationLayout &cl = m_layouts[idx];
        const int f = m_tokenToFolderIndex.value(cl.token, -1);
        const bool inFolder = f >= 0 && f < nFolders;
        (inFolder ? members[f] : other).append(idx);
        // The roll-up counts the members that survive the filters (the rows an
        // open folder would show), and archived rooms excluded, because `matching`
        // already left them out. A muted room is in the roll-up with the numbers its
        // own row shows: its unread in the grey count unless "Count muted chats" is
        // on (ConversationListModel::countedUnreadOf), so the folder's two sums
        // always match its rows.
        talq::addToRollup(inFolder ? m_folderRollups[f] : m_otherRollup,
                          cl.unreadCount, cl.unreadMention, cl.unreadMentionDirect,
                          cl.mutedCount);
    }

    if (m_folderStrip) {
        // The folders are beside the list: the chats of the shown one, flat. A search looks everywhere.
        const QString shown = shownFolder();
        const bool everything = searching || shown == QLatin1String(kAllChats);
        const int section = shown.isEmpty() ? talq::kFolderOther : folderIndexOfId(shown);
        for (int idx : everything ? matching : section == talq::kFolderOther ? other : members[section]) {
            talq::SidebarRow r;
            r.layoutIndex = idx;
            if (!everything) r.folderIndex = section;   // a drop on a row of it changes nothing
            m_rows.push_back(r);
        }
        talq::assignRowGeometry(m_rows, rowH, HeaderHeight);
        m_listEmpty = m_rows.empty();
        return;
    }

    // The folder index is stamped on the header AND on every row under it, so
    // a drop on either resolves to the same folder. tagIndex stays -1: nothing
    // that reads it may mistake this for a tag section.
    const auto emitSection = [this](int section, const QVector<int> &mem, bool closed) {
        talq::SidebarRow h;
        h.layoutIndex = -1;
        h.folderIndex = section;
        m_rows.push_back(h);
        if (closed)
            return;         // a closed folder keeps its header and shows no rows
        for (int idx : mem) {
            talq::SidebarRow r;
            r.layoutIndex = idx;
            r.folderIndex = section;
            m_rows.push_back(r);
        }
    };

    m_rows.reserve(matching.size() + nFolders + 1);
    for (int f = 0; f < nFolders; ++f) {
        // An empty folder is shown (it is a drop target, and it is how you see
        // a folder you just made) -- unless something is filtering, when a
        // folder with no matching member is omitted, as an empty tag section is.
        // (Not when nothing matches at all: see the early return above.)
        if (members[f].isEmpty() && filterActive)
            continue;
        emitSection(f, members[f], folderDisplayedClosed(f));
    }
    // Other: only when it has a member, whatever the filters say.
    if (!other.isEmpty())
        emitSection(talq::kFolderOther, other, folderDisplayedClosed(talq::kFolderOther));

    talq::assignRowGeometry(m_rows, rowH, HeaderHeight);
    // Something matched, so it is in a folder or in Other and has a section.
    m_listEmpty = m_rows.empty();
}

void SidebarPainter::setTags(const QVector<SidebarTag> &tags)
{
    m_tags = tags;
    if (groupByTag())
        rebuildLayouts();
}

void SidebarPainter::setGroupMode(GroupMode mode)
{
    if (m_groupMode == mode) return;
    const GroupMode previous = m_groupMode;
    m_groupMode = mode;
    rebuildLayouts();
    // Folder headers appeared or went, so the hovered index from the previous
    // mode points at some other row. None <-> Tags is left exactly as it was.
    if (previous == GroupFolders || mode == GroupFolders)
        refreshHover();
}

void SidebarPainter::setGroupByTag(bool on)
{
    // The old bool said "is TAG grouping on?"; keep that meaning exactly, so a
    // caller that says "off" while folders are the mode changes nothing.
    if (groupByTag() == on) return;
    setGroupMode(on ? GroupTags : GroupNone);
}

void SidebarPainter::setFolders(const QVector<talq::Folder> &folders, bool otherCollapsed,
                                const QHash<QString, QString> &tokenToFolderId)
{
    // MainWindow pushes the whole state after EVERY store change, including the
    // echo of a toggle this widget just reported. Skipping an identical push
    // spares a second full rebuildLayouts() (it re-reads every role of every
    // room) and keeps the hover highlight from being recomputed twice.
    bool same = otherCollapsed == m_otherCollapsed
             && folders.size() == m_folders.size()
             && tokenToFolderId == m_tokenToFolderId;
    for (int i = 0; same && i < folders.size(); ++i) {
        same = folders[i].id == m_folders[i].id
            && folders[i].name == m_folders[i].name
            && folders[i].collapsed == m_folders[i].collapsed;
    }
    if (same)
        return;

    m_folders = folders;
    m_otherCollapsed = otherCollapsed;
    m_tokenToFolderId = tokenToFolderId;

    // Resolve folder ids to indices ONCE here, so the row build is a single
    // token lookup per conversation. A duplicate id keeps its first index; an
    // assignment to an id that is not in the list is simply left out, which
    // makes that conversation unfiled (Other) -- never an error.
    QHash<QString, int> indexById;
    indexById.reserve(m_folders.size());
    for (int i = 0; i < m_folders.size(); ++i) {
        if (!indexById.contains(m_folders[i].id))
            indexById.insert(m_folders[i].id, i);
    }
    m_tokenToFolderIndex.clear();
    m_tokenToFolderIndex.reserve(m_tokenToFolderId.size());
    for (auto it = m_tokenToFolderId.cbegin(); it != m_tokenToFolderId.cend(); ++it) {
        const int idx = indexById.value(it.value(), -1);
        if (idx >= 0)
            m_tokenToFolderIndex.insert(it.key(), idx);
    }

    // Only folder grouping reads any of this; in the other modes there is
    // nothing to redraw.
    if (m_groupMode == GroupFolders)
        rebuildLayouts();
}

int SidebarPainter::sectionOfToken(const QString &token) const
{
    return m_tokenToFolderIndex.value(token, talq::kFolderOther);
}

QString SidebarPainter::folderIdOfSection(int section) const
{
    if (section >= 0 && section < m_folders.size())
        return m_folders[section].id;
    return QString();       // Other (or out of range): the "no folder" id
}

bool SidebarPainter::sectionIsValid(int section) const
{
    return section == talq::kFolderOther || (section >= 0 && section < m_folders.size());
}

int SidebarPainter::layoutIndexOfToken(const QString &token) const
{
    if (token.isEmpty())
        return -1;
    for (int i = 0; i < m_layouts.size(); ++i) {
        if (m_layouts[i].token == token)
            return i;
    }
    return -1;
}

void SidebarPainter::setSectionCollapsed(int section, bool collapsed)
{
    // The id is copied BEFORE the emit: a slot may answer by pushing a fresh
    // folder list into setFolders(), which replaces m_folders and would leave a
    // reference into it dangling while the slot still reads its argument.
    QString id;
    if (section == talq::kFolderOther) {
        if (m_otherCollapsed == collapsed) return;
        m_otherCollapsed = collapsed;
    } else if (section >= 0 && section < m_folders.size()) {
        if (m_folders[section].collapsed == collapsed) return;
        m_folders[section].collapsed = collapsed;
        id = m_folders[section].id;
    } else {
        return;
    }
    emit folderToggled(id, collapsed);   // NEVER tagSectionToggled: that PUTs to the server
    rebuildLayouts();
}

void SidebarPainter::refreshHover()
{
    // While a drag runs the pointer belongs to the drag, and a hover fill on top
    // of the drop highlight would only muddy it (the 30 s refresh can rebuild
    // the rows in the middle of a drag).
    if (m_dragInProgress || !underMouse()) {
        m_hoveredRow = -1;
        m_hoveredPerson = -1;
        return;
    }
    const qreal y = mapFromGlobal(QCursor::pos()).y();
    m_hoveredRow = rowAtY(y);
    m_hoveredPerson = personAtY(y);
}

int SidebarPainter::folderIndexOfId(const QString &id) const
{
    for (int i = 0; i < m_folders.size(); ++i)
        if (m_folders[i].id == id) return i;
    return -1;
}

QString SidebarPainter::shownFolder() const
{
    return m_shownFolder.isEmpty() || folderIndexOfId(m_shownFolder) >= 0 ? m_shownFolder : QString::fromLatin1(kAllChats);
}

void SidebarPainter::setFolderStrip(bool on)
{
    if (m_folderStrip == on) return;
    m_folderStrip = on;
    rebuildLayouts();
    followSelected();
}

void SidebarPainter::countForStrip()
{
    m_allRollup = m_stripOther = talq::FolderRollup();
    m_stripRollups = QVector<talq::FolderRollup>(m_folders.size());
    for (const ConversationLayout &cl : std::as_const(m_layouts)) {
        if (cl.isArchived) continue;
        const int f = m_tokenToFolderIndex.value(cl.token, -1);
        for (talq::FolderRollup *r : { &m_allRollup, f >= 0 && f < m_stripRollups.size() ? &m_stripRollups[f] : &m_stripOther })
            talq::addToRollup(*r, cl.unreadCount, cl.unreadMention, cl.unreadMentionDirect, cl.mutedCount);
    }
}

// The open chat is always to be seen when the list becomes icons or a search ends. Not at other times: the user
// may look through another folder meanwhile.
void SidebarPainter::followSelected()
{
    if (m_folderStrip && m_filterText.isEmpty() && !m_selectedToken.isEmpty()) revealToken(m_selectedToken);
}

void SidebarPainter::setShownFolder(const QString &folderId)
{
    if (m_shownFolder == folderId) return;
    m_shownFolder = folderId;
    if (!m_folderStrip) return;
    m_scrollY = 0;
    rebuildLayouts();
}

void SidebarPainter::revealToken(const QString &token)
{
    if (!foldersBranchActive())
        return;     // flat or tag-grouped: nothing to open, and no scroll-into-view was ever asked for
    const int layoutIdx = layoutIndexOfToken(token);
    // Unknown token, or one the filters hide: opening a folder would show nothing.
    if (layoutIdx < 0 || !m_matching.contains(layoutIdx))
        return;

    // Selecting a chat that sits in a closed folder must not leave the
    // selection invisible. (While a search is on the folder is already shown
    // open, so folderDisplayedClosed() is false and nothing is toggled.)
    const int section = sectionOfToken(token);
    if (m_folderStrip) {
        const QString in = folderIdOfSection(section), shown = shownFolder();
        if (m_filterText.isEmpty() && shown != QLatin1String(kAllChats) && shown != in) {
            setShownFolder(in);
            emit shownFolderChanged();
        }
    } else if (folderDisplayedClosed(section)) {
        setSectionCollapsed(section, false);
    }

    // Re-find the row by layout index: setSectionCollapsed() rebuilt m_rows.
    for (const talq::SidebarRow &r : m_rows) {
        if (r.layoutIndex != layoutIdx)
            continue;
        m_scrollY = talq::scrollToReveal(m_scrollY, r.y, r.y + r.height, height());
        clampScroll();
        update();
        return;
    }
}

namespace {
constexpr qreal kScrollHitWidth = 12;   // the grab strip at the right edge
}

QRectF SidebarPainter::scrollThumbRect() const
{
    const qreal contentH = contentHeight();
    const qreal viewH = height();
    if (contentH <= viewH)
        return QRectF();
    const qreal thumbH = qMax(20.0, (viewH / contentH) * viewH);
    const qreal thumbY = (m_scrollY / (contentH - viewH)) * (viewH - thumbH);
    const qreal w = (m_scrollDragging || m_scrollHover) ? 6 : 4;
    return QRectF(width() - w - 1, thumbY, w, thumbH);
}

bool SidebarPainter::scrollbarHit(const QPointF &pos) const
{
    return pos.x() >= width() - kScrollHitWidth && contentHeight() > height();
}

void SidebarPainter::clampScroll()
{
    qreal contentH = contentHeight();
    qreal maxScroll = qMax(0.0, contentH - height());
    m_scrollY = qBound(0.0, m_scrollY, maxScroll);
}

int SidebarPainter::rowAtY(qreal viewportY) const
{
    // No longer `canvasY / rowH`: with section headers the rows are two
    // different heights, and the division would silently return a wrong row.
    return talq::rowAtY(m_rows, viewportY + m_scrollY);
}

// ═══════════════════════════════════════════════════════
// Geometry
// ═══════════════════════════════════════════════════════

void SidebarPainter::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    clampScroll();
    update();
}

bool SidebarPainter::event(QEvent *e)
{
    if (e->type() == QEvent::ToolTip) {
        auto *he = static_cast<QHelpEvent *>(e);
        const int person = personAtY(he->pos().y());
        if (person >= 0) {
            QToolTip::showText(he->globalPos(), talq::plainTooltipHtml(
                tr("Start a chat with %1").arg(m_people[person].displayName)), this);
            return true;
        }
        int row = rowAtY(he->pos().y());
        if (row >= 0 && row < static_cast<int>(m_rows.size())
            && !m_rows[row].isHeader() && !m_rows[row].isTopic()) {
            const ConversationLayout &cl = m_layouts[m_rows[row].layoutIndex];
            // Only a name that is cut. As icons the list opens under the mouse, with the names.
            if (!m_squeezed && cl.nameElided && cl.nameRect.contains(he->pos())) {
                // The name comes from the server and a tooltip is rich text.
                QToolTip::showText(he->globalPos(), talq::plainTooltipHtml(cl.displayName), this);
                return true;
            }
        }
        QToolTip::hideText();
        return true;
    }
    if (e->type() == QEvent::HoverMove) {
        auto *he = static_cast<QHoverEvent *>(e);
        // Replicate hoverMoveEvent
        const bool onBar = scrollbarHit(he->position());
        int row = onBar ? -1 : rowAtY(he->position().y());
        const int person = onBar ? -1 : personAtY(he->position().y());
        if (row != m_hoveredRow || person != m_hoveredPerson || onBar != m_scrollHover) {
            m_hoveredRow = row;
            m_hoveredPerson = person;
            m_scrollHover = onBar;
            update();
        }
        return true;
    }
    if (e->type() == QEvent::HoverLeave) {
        if (m_hoveredRow != -1 || m_hoveredPerson != -1 || m_scrollHover) {
            m_hoveredRow = -1;
            m_hoveredPerson = -1;
            m_scrollHover = false;
            update();
        }
        return true;
    }
    return QWidget::event(e);
}

// ═══════════════════════════════════════════════════════
// Input handling
// ═══════════════════════════════════════════════════════

void SidebarPainter::wheelEvent(QWheelEvent *event)
{
    qreal delta = event->angleDelta().y();
    qreal scroll = -delta / 120.0 * 40.0;
    m_scrollY += scroll;
    clampScroll();
    update();
    event->accept();
}

void SidebarPainter::clearPressState()
{
    m_pressRow = -1;
    m_pressPersonId.clear();
    m_pressButton = Qt::NoButton;
    m_pressToken.clear();
}

void SidebarPainter::mousePressEvent(QMouseEvent *event)
{
    // Remember where and on what the button went down. The release still does
    // the hit-test that decides a click, but a drag has to know its origin: by
    // the time the pointer has moved far enough to start one it is over some
    // other row. The token (not the row index) is kept, because a model
    // refresh can re-lay the rows between press and move.
    m_swallowRelease = false;   // a stale flag must never eat a later click
    m_lastReleaseWasHeader = false;
    m_lastReleaseWasPerson = false;
    // The scrollbar strip: grab the thumb (a press on the track jumps there first),
    // never a conversation to drag.
    if (event->button() == Qt::LeftButton && scrollbarHit(event->position())) {
        clearPressState();
        const QRectF thumb = scrollThumbRect();
        const qreal y = event->position().y();
        if (y < thumb.top() || y > thumb.bottom()) {
            const qreal travel = height() - thumb.height();
            if (travel > 0)
                m_scrollY = (y - thumb.height() / 2) / travel * (contentHeight() - height());
            clampScroll();
        }
        m_scrollDragging = true;
        m_scrollDragStartY = y;
        m_scrollDragStartScroll = m_scrollY;
        update();
        event->accept();
        return;
    }
    m_pressPos = event->position().toPoint();
    m_pressRow = rowAtY(event->position().y());
    // By user id, not row: a search reply can replace the people before the release.
    const int pressedPerson = personAtY(event->position().y());
    m_pressPersonId = pressedPerson >= 0 ? m_people[pressedPerson].userId : QString();
    m_pressButton = event->button();
    m_pressToken.clear();
    if (event->button() == Qt::LeftButton && m_pressRow >= 0
        && m_pressRow < static_cast<int>(m_rows.size())
        && !m_rows[m_pressRow].isHeader() && !m_rows[m_pressRow].isTopic())
        m_pressToken = m_layouts[m_rows[m_pressRow].layoutIndex].token;
    event->accept(); // claim the event so release fires
}

void SidebarPainter::mouseMoveEvent(QMouseEvent *event)
{
    if (m_scrollDragging) {
        const qreal travel = height() - scrollThumbRect().height();
        if (travel > 0) {
            m_scrollY = m_scrollDragStartScroll
                + (event->position().y() - m_scrollDragStartY) * (contentHeight() - height()) / travel;
            clampScroll();
            update();
        }
        event->accept();
        return;
    }
    // Mouse tracking is on, so this also sees plain hovering (no button); that
    // is handled by the HoverMove branch of event() and must still reach the
    // base class exactly as before.
    if (!(event->buttons() & Qt::LeftButton) || m_pressButton != Qt::LeftButton
        || m_pressToken.isEmpty() || !dragPossible()) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    if ((event->position().toPoint() - m_pressPos).manhattanLength()
        < QApplication::startDragDistance()) {
        event->accept();
        return;
    }
    event->accept();
    // By value: startDrag() clears the press state (and so m_pressToken) before
    // it is done with the token.
    const QString token = m_pressToken;
    startDrag(token);
}

void SidebarPainter::startDrag(const QString &token)
{
    // exec() runs its own event loop and no release is delivered back to this
    // widget afterwards, so the press state must be cleared BEFORE it, and the
    // "swallow the next release" flag raised after it (some platforms do send
    // one, and it must not open a chat).
    clearPressState();
    m_hoveredRow = -1;      // hover events stop for the whole drag
    update();

    auto *mime = new QMimeData;
    mime->setData(QLatin1String(kConversationMime), token.toUtf8());
    auto *drag = new QDrag(this);
    drag->setMimeData(mime);

    QPointer<SidebarPainter> self(this);
    m_dragInProgress = true;
    drag->exec(Qt::MoveAction);
    if (!self)
        return;
    m_dragInProgress = false;
    endDragFeedback();
    m_swallowRelease = true;
    refreshHover();
    update();
}

void SidebarPainter::mouseDoubleClickEvent(QMouseEvent *event)
{
    // QWidget's default turns a double-click into a second mousePressEvent, and
    // that press's release would run the click branch again: a section header
    // would open and shut in one double-click (and a TAG header would also send
    // two PUT /tags/{id}/collapsed, net no change). Swallow it, for folder and
    // tag headers alike. Decided by what the FIRST click did, not by where this
    // one landed: that click may have closed a section and scrolled a
    // different row under the pointer.
    if (m_lastReleaseWasHeader || m_lastReleaseWasPerson) {
        m_lastReleaseWasHeader = false;
        m_lastReleaseWasPerson = false;
        clearPressState();
        m_swallowRelease = true;
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void SidebarPainter::mouseReleaseEvent(QMouseEvent *event)
{
    if (m_scrollDragging) {
        m_scrollDragging = false;
        clearPressState();
        m_swallowRelease = false;
        update();
        event->accept();
        return;
    }
    // The press state is consumed by its release, whatever the release does.
    const int pressRow = m_pressRow;
    const QString pressPersonId = m_pressPersonId;
    const bool swallow = m_swallowRelease;
    m_swallowRelease = false;
    m_lastReleaseWasHeader = false;
    m_lastReleaseWasPerson = false;
    clearPressState();
    if (swallow) {          // the tail of a drag, or the 2nd click of a double-click
        event->accept();
        return;
    }

    // A person in the "Start a new chat" section: press and release on the same one.
    const int person = personAtY(event->position().y());
    if (person >= 0) {
        // Its double-click must not reach the list that replaces the people.
        m_lastReleaseWasPerson = true;
        if (event->button() == Qt::LeftButton && m_people[person].userId == pressPersonId)
            emit personClicked(m_people[person].userId);
        event->accept();
        return;
    }

    int row = rowAtY(event->position().y());
    if (row < 0 || row >= static_cast<int>(m_rows.size())) {
        event->accept();
        return;
    }
    if (m_rows[row].isTopic()) {
        // Copies: what a click starts (a menu, a dialog) may outlive the rows, which change with every new message.
        const int id = m_topics[m_rows[row].topic].id;
        const QString title = m_topics[m_rows[row].topic].title;
        if (pressRow == row && event->button() == Qt::LeftButton) {
            if (id == -1) emit newTopicRequested();
            else          emit topicClicked(id, title);
        } else if (pressRow == row && event->button() == Qt::RightButton && id >= 0) {
            const QPointF global = mapToGlobal(event->position());
            emit topicMenuRequested(id, title, global.x(), global.y());
        }
        event->accept();
        return;
    }

    // A folder header. Checked BEFORE the tag branch below, which assumes every
    // header is a tag: it would index m_tags with tagIndex (-1 here) and
    // silently do nothing, and the tag toggle's server PUT must never see a
    // folder. A click needs the press AND the release on this same header --
    // toggling is a layout change, so a press that wandered off must not fire.
    if (m_rows[row].isFolderHeader()) {
        m_lastReleaseWasHeader = true;     // see mouseDoubleClickEvent
        if (row == pressRow) {
            const int section = m_rows[row].folderIndex;
            if (event->button() == Qt::LeftButton) {
                // While a search is on every folder is displayed open, so a
                // click would flip state the user cannot see: ignore it (D5).
                if (m_filterText.isEmpty()) {
                    const bool closed = section == talq::kFolderOther
                        ? m_otherCollapsed
                        : (section >= 0 && section < m_folders.size() && m_folders[section].collapsed);
                    setSectionCollapsed(section, !closed);
                }
            } else if (event->button() == Qt::RightButton && section >= 0
                       && section < m_folders.size()) {
                // Real folders only; Other has no menu. Copied out before the
                // emit for the same reason as in setSectionCollapsed().
                const QString id = m_folders[section].id;
                const QPointF global = mapToGlobal(event->position());
                emit folderContextMenuRequested(id, global.x(), global.y());
            }
        }
        event->accept();
        return;
    }

    // A tag section header: left-click toggles the section. The new state is
    // applied optimistically AND reported so MainWindow can persist it
    // server-side — collapsed state is per-user server state, not local UI
    // state, so it must survive a restart and follow the user to other
    // devices. Right-click on a header does nothing (there is no per-section
    // context menu), rather than opening a conversation's menu.
    if (m_rows[row].isHeader()) {
        m_lastReleaseWasHeader = true;     // see mouseDoubleClickEvent
        if (event->button() == Qt::LeftButton) {
            const int t = m_rows[row].tagIndex;
            if (t >= 0 && t < m_tags.size()) {
                m_tags[t].collapsed = !m_tags[t].collapsed;
                emit tagSectionToggled(m_tags[t].id, m_tags[t].collapsed);
                rebuildLayouts();
            }
        }
        event->accept();
        return;
    }

    int modelIdx = m_rows[row].layoutIndex;
    const auto &cl = m_layouts[modelIdx];

    // The fold arrow of the open chat's topics.
    if (event->button() == Qt::LeftButton && pressRow == row && topicsFoldable(cl.token)
        && event->position().x() >= width() - PainterTheme::spacingNormal - kFoldArrow) {
        if (!m_topicsFolded.remove(cl.token)) m_topicsFolded.insert(cl.token);
        rebuildLayouts();
        event->accept();
        return;
    }

    if (cl.account != -1) {              // another account's: what is done with it is done over there
        if (cl.account >= 0) {
            const QString slot = m_others[cl.account].slot, room = cl.room;     // copies: the answer rebuilds the rows
            if (event->button() == Qt::RightButton)     emit otherChatMenuRequested(slot, room, event->globalPosition().toPoint());
            else if (event->button() == Qt::LeftButton) emit otherChatClicked(slot, room);
        }
        event->accept();
        return;
    }

    if (event->button() == Qt::RightButton) {
        // Map to global for context menu
        QPointF global = mapToGlobal(event->position());
        emit contextMenuRequested(modelIdx, cl.notificationLevel, global.x(), global.y());
    } else if (event->button() == Qt::LeftButton) {
        m_selectedIndex = modelIdx;
        // The topics of the chat left stay where they are until those of this one come (setTopics): nothing moves
        // from under the pointer, for a second click either.
        m_selectedToken = cl.token;
        refreshFilterForSelection();
        emit selectedIndexChanged();
        emit conversationClicked(cl.token, cl.displayName, cl.participantUserId,
                                 cl.conversationType, cl.userStatus,
                                 cl.userStatusMessage, cl.userStatusIcon);
        update();
    }

    event->accept();
}

// hoverMoveEvent/hoverLeaveEvent handled in event() override

// ═══════════════════════════════════════════════════════
// Drag and drop (conversation row -> folder)
// ═══════════════════════════════════════════════════════

int SidebarPainter::updateDropTarget(const QPoint &pos, const QString &token)
{
    // A folder header, or any row inside that folder, is that folder; the Other
    // header or a row in Other is "take it out of its folder".
    int section = talq::folderSectionOfRow(m_rows, rowAtY(pos.y()));
    if (!sectionIsValid(section))
        section = -1;
    // The highlight promises "a drop here files it here", so it is shown only
    // for a section that would change something. The RETURN value is a different
    // question -- "is the pointer over a place a drop can land?" -- and is what
    // dragMoveEvent answers the platform with: a drop on the chat's own folder
    // is accepted and then ignored by dropEvent, because an answer tied to the
    // highlight can go stale (the autoscroll tick below moves another folder
    // under a still pointer and no dragMove arrives to correct it).
    const int wash = talq::dropChangesFolder(section, sectionOfToken(token)) ? section : -1;
    if (wash != m_dropSection) {
        m_dropSection = wash;
        update();
    }
    return section;
}

void SidebarPainter::updateAutoScroll()
{
    const double step = talq::dragAutoScrollStep(m_dragPos.y(), height(),
                                                 kDragScrollZone, kDragScrollMaxStep);
    if (step != 0 && !m_dragScrollTimer->isActive())
        m_dragScrollTimer->start();
    else if (step == 0)
        m_dragScrollTimer->stop();
}

void SidebarPainter::onDragScrollTick()
{
    const double step = talq::dragAutoScrollStep(m_dragPos.y(), height(),
                                                 kDragScrollZone, kDragScrollMaxStep);
    if (step == 0) {
        m_dragScrollTimer->stop();
        return;
    }
    m_scrollY += step;
    clampScroll();
    // The content moved under a pointer that did not, and no dragMove arrives
    // for a still pointer: re-resolve the target ourselves.
    updateDropTarget(m_dragPos, m_dragToken);
    update();
}

void SidebarPainter::endDragFeedback()
{
    m_dragScrollTimer->stop();
    m_dragToken.clear();
    if (m_dropSection != -1) {
        m_dropSection = -1;
        update();
    }
}

void SidebarPainter::dragEnterEvent(QDragEnterEvent *event)
{
    // Our own mime type only, and only while folders are in force. Anything else
    // (a file, text, a URL) is refused here rather than half-handled.
    if (!dragPossible() || !event->mimeData()->hasFormat(QLatin1String(kConversationMime))) {
        event->ignore();
        return;
    }
    const QString token = QString::fromUtf8(
        event->mimeData()->data(QLatin1String(kConversationMime)));
    if (layoutIndexOfToken(token) < 0) {    // a room this list does not know
        event->ignore();
        return;
    }
    m_dragToken = token;
    m_dragPos = event->position().toPoint();
    // Accepted for the widget as a whole; dragMoveEvent accepts or refuses per
    // position (a place a drop can land, or not). The folder the chat is already
    // in is accepted too and only goes without the highlight.
    event->acceptProposedAction();
    updateDropTarget(m_dragPos, m_dragToken);
    updateAutoScroll();
}

void SidebarPainter::dragMoveEvent(QDragMoveEvent *event)
{
    if (m_dragToken.isEmpty()) {
        event->ignore();
        return;
    }
    m_dragPos = event->position().toPoint();
    // Over any section, the chat's own folder included: the platform keeps the
    // LAST answer given here, and on Windows a release after an "ignore" is
    // delivered as a drag-leave, not a drop. See updateDropTarget().
    if (updateDropTarget(m_dragPos, m_dragToken) != -1)
        event->acceptProposedAction();
    else
        event->ignore();
    updateAutoScroll();
}

void SidebarPainter::dragLeaveEvent(QDragLeaveEvent *event)
{
    endDragFeedback();
    event->accept();
}

void SidebarPainter::dropEvent(QDropEvent *event)
{
    const QString token = event->mimeData()->hasFormat(QLatin1String(kConversationMime))
        ? QString::fromUtf8(event->mimeData()->data(QLatin1String(kConversationMime)))
        : QString();
    const QPoint pos = event->position().toPoint();
    endDragFeedback();

    // Re-validate everything at the moment of the drop: the 30 s refresh may
    // have re-laid the rows, or dropped the room, since the drag began.
    const int section = talq::folderSectionOfRow(m_rows, rowAtY(pos.y()));
    if (!dragPossible() || layoutIndexOfToken(token) < 0 || !sectionIsValid(section)
        || !talq::dropChangesFolder(section, sectionOfToken(token))) {
        event->ignore();
        return;
    }
    const QString folderId = folderIdOfSection(section);   // empty = unfile
    event->acceptProposedAction();
    emit conversationDropped(token, folderId);
}

// ═══════════════════════════════════════════════════════
// PAINT
// ═══════════════════════════════════════════════════════

void SidebarPainter::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    p.fillRect(QRectF(0, 0, width(), height()), m_theme.bgSidebar);

    // m_listEmpty is m_rows.empty() in every mode (folder mode leaves the rows
    // empty too when nothing matched), so the panel below never covers a header
    // or a row that a click could still reach.
    if (m_listEmpty && m_squeezed) {
        // Squeezed is a narrow icon-only strip with no
        // room for a sentence — rows never show text there either. Stay a
        // bare panel rather than clip a message into an unreadable fragment.
        return;
    }

    if (m_listEmpty && !peopleShown()) {
        // Name the reason the panel is bare — a text search finding nothing
        // reads differently from a filter (Unread/Favorites/Direct/Groups)
        // hiding everything, which reads differently from a genuinely empty
        // conversation list. Idiom copied from ThreadsPainter::paintEmptyState.
        QString msg;
        if (m_filterText.isEmpty() && m_filterMode == FilterAll && m_folderStrip && foldersBranchActive()
            && shownFolder() != QLatin1String(kAllChats)) {
            msg = tr("No chats in this folder yet");
        } else if (!m_filterText.isEmpty()) {
            msg = tr("No conversations match \"%1\"").arg(m_filterText);
        } else if (!m_tagFilterId.isEmpty()) {
            // A tag filter hiding everything reads differently again — and
            // naming the tag is the difference between "this is broken" and
            // "nothing is tagged that way yet".
            msg = m_tagFilterName.isEmpty()
                      ? tr("Nothing tagged here yet")
                      : tr("Nothing tagged “%1” yet").arg(m_tagFilterName);
        } else {
            switch (m_filterMode) {
            case FilterUnread:    msg = tr("No unread conversations"); break;
            case FilterFavorites: msg = tr("No favorites yet"); break;
            case FilterDirect:    msg = tr("No direct messages"); break;
            case FilterGroups:    msg = tr("No groups"); break;
            case FilterAll:
            default:
                msg = m_model && !m_model->loadedOnce() ? tr("Loading…") : tr("No conversations yet");
                break;
            }
        }
        p.setPen(m_theme.textSecondary);
        QFont f = m_theme.bodyFont();
        p.setFont(f);
        // msg can embed m_filterText, which is unbounded user input (the
        // other branches are all fixed strings) — elide it against the
        // available width so a long search doesn't clip mid-glyph.
        qreal maxTextWidth = width() - 2 * PainterTheme::spacingLarge;
        QString elided = QFontMetrics(f).elidedText(msg, Qt::ElideRight,
                                                      static_cast<int>(maxTextWidth));
        p.drawText(QRectF(0, 0, width(), height()), Qt::AlignCenter, elided);
        return;
    }

    qreal vpTop = m_scrollY;
    qreal vpBottom = m_scrollY + height();

    for (int vi = 0; vi < static_cast<int>(m_rows.size()); ++vi) {
        const talq::SidebarRow &row = m_rows[vi];
        qreal rowTop = row.y;
        qreal rowBottom = rowTop + row.height;

        if (rowBottom < vpTop || rowTop > vpBottom)
            continue;

        if (row.isTopic()) {
            paintTopicRow(&p, row, vi);
            continue;
        }
        if (row.isHeader()) {
            if (row.isFolderHeader())
                paintFolderHeader(&p, row, vi);
            else
                paintSectionHeader(&p, row);
            continue;
        }

        // A drag is over this row's folder: wash the whole section so the
        // target reads even when its header has scrolled out of view. Painted
        // first, so a selected or hovered row's own fill still wins.
        if (m_dropSection != -1 && row.folderIndex == m_dropSection)
            p.fillRect(QRectF(0, rowTop - m_scrollY, width(), row.height), m_theme.bgHover);

        const auto &cl = m_layouts[row.layoutIndex];
        if (m_squeezed)
            paintRowSqueezed(&p, cl, vi);
        else
            paintRowNormal(&p, cl, vi);
    }

    if (peopleShown())
        paintPeople(&p);
    paintScrollbar(&p);
}

// ═══════════════════════════════════════════════════════
// Normal row painting (expanded sidebar)
// ═══════════════════════════════════════════════════════

void SidebarPainter::paintRowNormal(QPainter *p, const ConversationLayout &cl, int visibleIdx)
{
    int rowH = RowHeight;
    qreal rowTop = m_rows[visibleIdx].y - m_scrollY;
    qreal w = width();
    int modelIdx = m_rows[visibleIdx].layoutIndex;

    // ── Background (selection / hover) ──
    bool selected = (modelIdx == m_selectedIndex);
    bool hovered = (visibleIdx == m_hoveredRow);

    paintRowGround(p, rowTop, selected, hovered);

    // ── Layout constants ──
    qreal padLeft = PainterTheme::spacingLarge;
    qreal padRight = PainterTheme::spacingNormal;
    qreal padTop = PainterTheme::spacingSmall;
    qreal avatarY = rowTop + (rowH - AvatarSize) / 2.0;
    qreal textLeft = padLeft + AvatarSize + PainterTheme::spacingNormal;
    qreal textRight = w - padRight;
    // The open chat with its topics under it: an arrow at its end folds them away, and back.
    if (topicsFoldable(cl.token)) {
        textRight -= kFoldArrow;
        QFont glyphs;
        glyphs.setFamilies({ QStringLiteral("Segoe Fluent Icons"), QStringLiteral("Segoe MDL2 Assets") });
        glyphs.setPixelSize(12);
        p->setFont(glyphs);
        p->setPen(m_theme.textSecondary);
        p->drawText(QRectF(w - padRight - kFoldArrow + 4, rowTop, kFoldArrow, RowHeight), Qt::AlignCenter,
                    m_topicsFolded.contains(cl.token) ? QStringLiteral("\uE70D") : QStringLiteral("\uE70E"));   // down, up
    }

    // ── Avatar ──
    QRectF avatarRect(padLeft, avatarY, AvatarSize, AvatarSize);
    paintAvatarMarked(p, cl, avatarRect);

    // ── Top row: [fav dot] Name ............ Time ──
    QFont nameFont;
    nameFont.setPixelSize(m_theme.fontSizeNormal);
    if (cl.unreadCount > 0)
        nameFont.setWeight(QFont::DemiBold);
    p->setFont(nameFont);

    QFont timeFont;
    timeFont.setPixelSize(m_theme.fontSizeTiny);
    QFontMetrics timeFM(timeFont);
    qreal timeW = timeFM.horizontalAdvance(cl.timeString);

    qreal nameY = rowTop + padTop;
    qreal nameLeft = textLeft;
    qreal nameRight = textRight - timeW - PainterTheme::spacingSmall;

    // Talk 25 room kind, in words: "Channel", "Announcement", "Classified", or
    // "Preserved" for an ordinary room its owner has locked against deletion.
    // Drawn in the "Muted" label's font and colour (textMuted at the tiny size,
    // already contrast-checked on this row), between the name and the time, and
    // measured here so the name elides around it. Empty for every other room.
    QString kindLabel;
    switch (talq::roomKind(cl.attributes)) {
    case talq::RoomKind::Classified:   kindLabel = tr("Classified");   break;
    case talq::RoomKind::Announcement: kindLabel = tr("Announcement"); break;
    case talq::RoomKind::Channel:      kindLabel = tr("Channel");      break;
    case talq::RoomKind::Plain:
        if (talq::isPreservedRoom(cl.attributes)) kindLabel = tr("Preserved");
        break;
    }
    qreal kindW = 0;
    if (!kindLabel.isEmpty()) {
        kindW = timeFM.horizontalAdvance(kindLabel);
        nameRight -= kindW + PainterTheme::spacingSmall;
    }

    // With the chats of several accounts together, whose this one is: a small tag right after the name.
    qreal tagW = 0;
    if (together()) {
        tagW = qMin<qreal>(timeFM.horizontalAdvance(accountNameOf(cl)) + 12, 92);
        nameRight -= tagW + PainterTheme::spacingSmall;
    }

    // A call is running in this chat: a green handset left of the time (and of
    // the room kind), on the top row, where it cannot meet the unread, muted or
    // mention counts of the row below. Reserved here so the name elides around it.
    constexpr qreal kCallMark = 13;
    if (cl.hasCall)
        nameRight -= kCallMark + PainterTheme::spacingSmall;

    // Favorite dot — affinity, not a "needs you" signal. One-Signal Rule:
    // it must NOT use the teal accent (which competes with unread/active).
    if (cl.isFavorite) {
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.amber);   // warm "starred"
        qreal dotY2 = nameY + (m_theme.fontSizeNormal - FavDotSize) / 2.0 + 3;
        p->drawEllipse(QRectF(nameLeft, dotY2, FavDotSize, FavDotSize));
        nameLeft += FavDotSize + PainterTheme::spacingSmall;
    }

    // Display name (elided)
    QFontMetrics nameFM(nameFont);
    QString elidedName = nameFM.elidedText(cl.displayName, Qt::ElideRight,
                                            static_cast<int>(nameRight - nameLeft));
    const QRectF nameDrawRect(nameLeft, nameY, nameRight - nameLeft, m_theme.fontSizeNormal + 6);
    cl.nameRect = nameDrawRect;
    cl.nameElided = (elidedName != cl.displayName);
    p->setPen(m_theme.textPrimary);
    p->setFont(nameFont);
    p->drawText(nameDrawRect, Qt::AlignLeft | Qt::AlignVCenter, elidedName);

    if (tagW > 0) {
        const qreal h = m_theme.fontSizeTiny + 6;
        paintAccountTag(p, cl, QRectF(nameLeft + nameFM.horizontalAdvance(elidedName) + PainterTheme::spacingSmall,
                                      nameDrawRect.center().y() - h / 2, tagW, h), timeFont);
    }

    if (!kindLabel.isEmpty()) {
        p->setPen(selected ? m_theme.textSecondary : m_theme.textMuted);
        p->setFont(timeFont);
        p->drawText(QRectF(textRight - timeW - PainterTheme::spacingSmall - kindW, nameY,
                           kindW, m_theme.fontSizeNormal + 6),
                    Qt::AlignRight | Qt::AlignVCenter, kindLabel);
    }

    if (cl.hasCall) {
        // A graphic, not text: success stands 4.8:1 or more off every row ground
        // (bgSidebar, bgHover, bgSelected) in all four themes.
        const qreal markRight = textRight - timeW - PainterTheme::spacingSmall
                              - (kindLabel.isEmpty() ? 0 : kindW + PainterTheme::spacingSmall);
        VectorIcons::draw(*p, QStringLiteral("call"),
                          QRectF(markRight - kCallMark,
                                 nameY + (m_theme.fontSizeNormal + 6 - kCallMark) / 2.0,
                                 kCallMark, kCallMark),
                          m_theme.success);
    }

    // Timestamp
    // accentText, not accent: this is an 11px timestamp, and the fill-tuned
    // accent scores 2.85:1 on the selected row in the light theme.
    // Not in the accent: the bold name and the count say it already. The quieter ink is too weak on the tint.
    QColor timeColor = cl.unreadCount > 0 || selected ? m_theme.textSecondary : m_theme.textTime;
    p->setPen(timeColor);
    p->setFont(timeFont);
    p->drawText(QRectF(textRight - timeW, nameY, timeW, m_theme.fontSizeNormal + 6),
                Qt::AlignRight | Qt::AlignVCenter, cl.timeString);

    // ── Bottom row: Preview ............ [badge] [muted] ──
    qreal bottomY = nameY + m_theme.fontSizeNormal + 6 + 3;

    // Defined once so the measured and drawn strings stay identical.
    const QString mutedLabel = tr("Muted");

    // Compute right-side width: [unread] [muted unread] [Muted]. The grey count is the
    // part of the server's unread number that was muted (a chat on Never, or messages in
    // its topics on Never); the coloured one is the rest, and only that one calls for you.
    qreal rightStuffW = 0;
    const qreal unreadW = cl.unreadCount > 0 ? unreadBadgeWidth(cl.unreadCount) : 0;
    const qreal mutedCountW = cl.mutedCount > 0 ? unreadBadgeWidth(cl.mutedCount) : 0;
    if (unreadW > 0)
        rightStuffW += unreadW + PainterTheme::spacingSmall;
    if (mutedCountW > 0)
        rightStuffW += mutedCountW + PainterTheme::spacingSmall;
    // Single-sourced: measured once here (both to reserve layout width and,
    // below, to size the actual draw rect) so a longer translation can never
    // clip against a width computed from a different font/string pairing.
    QFont mutedFont;
    mutedFont.setPixelSize(m_theme.fontSizeTiny);
    qreal mutedLabelW = 0;
    if (cl.notificationLevel == 3) {
        QFontMetrics mfm(mutedFont);
        mutedLabelW = mfm.horizontalAdvance(mutedLabel);
        rightStuffW += mutedLabelW + PainterTheme::spacingSmall;
    }

    // Preview text — textSecondary gives readable contrast against the warm
    // sidebar bg; textMuted is reserved for disabled-looking states.
    QFont previewFont;
    previewFont.setPixelSize(m_theme.fontSizeSmall);
    qreal previewRight = textRight - rightStuffW;
    p->setPen(m_theme.textSecondary);
    p->setFont(previewFont);
    EmojiTextRenderer::drawElided(p,
        QRectF(textLeft, bottomY, previewRight - textLeft, m_theme.fontSizeSmall + 4),
        cl.previewText,
        Qt::ElideRight);

    // Placed from the right edge: the Muted label, the grey count, the coloured count.
    // (The label and the coloured badge used to share the right edge and overlapped
    // where a muted chat was counted.)
    qreal right = textRight;

    // Muted label — full-alpha textMuted (the dedicated de-emphasized token,
    // not a 60%-tinted textSecondary — was ~2.5:1 on Paper, effectively
    // invisible), drawn into the width measured above rather than a
    // hardcoded 30px rect that clipped longer translations.
    if (cl.notificationLevel == 3) {
        p->setPen(selected ? m_theme.textSecondary : m_theme.textMuted);
        p->setFont(mutedFont);
        p->drawText(QRectF(right - mutedLabelW, bottomY, mutedLabelW, m_theme.fontSizeSmall + 4),
                    Qt::AlignRight | Qt::AlignVCenter, mutedLabel);
        right -= mutedLabelW + PainterTheme::spacingSmall;
    }

    if (mutedCountW > 0) {
        paintMutedBadge(p, cl.mutedCount, QRectF(right - mutedCountW, bottomY - 1, mutedCountW, BadgeHeight));
        right -= mutedCountW + PainterTheme::spacingSmall;
    }

    if (unreadW > 0)
        paintUnreadBadge(p, cl.unreadCount, cl.unreadMention, cl.unreadMentionDirect,
                         QRectF(right - unreadW, bottomY - 1, unreadW, BadgeHeight));
}

// ═══════════════════════════════════════════════════════
// Squeezed row painting (avatar-only sidebar)
// ═══════════════════════════════════════════════════════

// The open chat: the accent's tint, as the chosen folder and the open topic have it, and the line at the left that
// only the open chat has. The same as icons, where the picture leaves little of the row to see.
void SidebarPainter::paintRowGround(QPainter *p, qreal rowTop, bool selected, bool hovered)
{
    if (!selected && !hovered) return;
    p->fillRect(QRectF(0, rowTop, width(), RowHeight), selected ? m_theme.accentSoft : m_theme.bgHover);
    if (!selected) return;
    p->setPen(Qt::NoPen);
    p->setBrush(m_theme.accent);
    p->drawRoundedRect(QRectF(0, rowTop + RowHeight * 0.25, SelectionBarWidth, RowHeight * 0.5), 2, 2);
}

void SidebarPainter::paintAccountTag(QPainter *p, const ConversationLayout &cl, const QRectF &rect, const QFont &font)
{
    const QColor hue = accountHueOf(cl);
    QColor line = hue, fill = hue;
    line.setAlphaF(0.45);
    fill.setAlphaF(0.12);
    p->setPen(QPen(line, 1));
    p->setBrush(fill);
    p->drawRoundedRect(rect.adjusted(0.5, 0.5, -0.5, -0.5), 4, 4);
    p->setFont(font);
    p->setPen(PainterTheme::readableOn(hue, m_theme.bgSidebar));
    p->drawText(rect, Qt::AlignCenter, QFontMetrics(font).elidedText(accountNameOf(cl), Qt::ElideRight, int(rect.width()) - 10));
}

// The picture with the person's shift (bottom left) and presence (bottom right).
void SidebarPainter::paintAvatarMarked(QPainter *p, const ConversationLayout &cl, const QRectF &avatarRect)
{
    // ── Shift status ──
    // Every known state is marked, on-shift included. An earlier draft marked
    // only the exceptions, on the theory that badging the normal case is
    // noise -- but that made "on shift" and "we have no idea" look identical
    // in the list, which is the one question this feature exists to answer.
    //
    // It cannot be a corner badge shaped like the presence dot: the dot owns
    // bottom-right, the TalQ "Q" pill owns top-right, and `online` and
    // `success` are literally the same green in every theme. So this takes
    // the one free corner, bottom-LEFT, and is a rounded SQUARE -- position
    // and shape carry the distinction, not hue.
    //
    // Green here alongside a green presence dot is deliberate rather than
    // accidental: two greens means "at work AND reachable", which is exactly
    // the state you are scanning the list for.
    talq::ShiftState shiftState = talq::ShiftState::Unknown;
    if (m_shiftStatus && cl.account < 0 && cl.conversationType == 1 && !cl.participantUserId.isEmpty())
        shiftState = m_shiftStatus->stateFor(cl.participantUserId);

    // Off-shift also dims the avatar. The marker says which state it is; the
    // dimming is what makes a row recede when you are scanning for someone to
    // ask right now.
    const bool dimForOffShift = (shiftState == talq::ShiftState::OffShift
                                || shiftState == talq::ShiftState::OutOfOffice);   // not working either
    if (dimForOffShift)
        p->setOpacity(0.55);
    paintAvatar(p, cl, avatarRect);
    if (dimForOffShift)
        p->setOpacity(1.0);

    if (talq::shiftStateIsDrawable(shiftState)) {
        // One mapping for every surface (painter/ShiftColor.h); out of office is the light blue.
        const QColor shiftColor = shiftStateColor(m_theme, shiftState);
        const qreal s = StatusDotSize;
        const qreal x = avatarRect.left() - 1;
        const qreal y = avatarRect.bottom() - s + 1;
        // Ring it in the sidebar background, same as the presence dot, so it
        // reads against any avatar image behind it.
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.bgSidebar);
        p->drawRoundedRect(QRectF(x - 1.5, y - 1.5, s + 3, s + 3), 3.5, 3.5);
        p->setBrush(shiftColor);
        p->drawRoundedRect(QRectF(x, y, s, s), 2.5, 2.5);
    }

    // ── Status dot (1:1 conversations only, colored by presence) ──
    if (cl.conversationType == 1) {
        QColor dotColor;
        if (cl.userStatus == QStringLiteral("online")) dotColor = m_theme.online;
        else if (cl.userStatus == QStringLiteral("away")) dotColor = m_theme.amber;       // warm secondary
        else if (cl.userStatus == QStringLiteral("dnd")) dotColor = m_theme.danger;      // warm clay, not fire-engine
        // "busy" (Nextcloud 30+: a calendar meeting or a call) is a do-not-
        // interrupt state too. With no dot it read exactly like Offline.
        else if (cl.userStatus == QStringLiteral("busy")) dotColor = m_theme.danger;
        if (dotColor.isValid()) {
            qreal dotSize = StatusDotSize;
            qreal dotX = avatarRect.right() - dotSize + 1;
            qreal dotY = avatarRect.bottom() - dotSize + 1;
            // Border ring
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.bgSidebar);
            p->drawEllipse(QRectF(dotX - 1.5, dotY - 1.5, dotSize + 3, dotSize + 3));
            // Colored dot
            p->setBrush(dotColor);
            p->drawEllipse(QRectF(dotX, dotY, dotSize, dotSize));
        }
    }
}

void SidebarPainter::paintRowSqueezed(QPainter *p, const ConversationLayout &cl, int visibleIdx)
{
    int rowH = RowHeight;
    qreal rowTop = m_rows[visibleIdx].y - m_scrollY;
    qreal w = width();
    int modelIdx = m_rows[visibleIdx].layoutIndex;

    // Selection highlight
    bool selected = (modelIdx == m_selectedIndex);
    bool hovered = (visibleIdx == m_hoveredRow);
    paintRowGround(p, rowTop, selected, hovered);

    // Where the whole row has it (paintRowNormal), so it stays put when the words come and go.
    QRectF avatarRect(PainterTheme::spacingLarge, rowTop + (rowH - AvatarSize) / 2.0, AvatarSize, AvatarSize);
    paintAvatarMarked(p, cl, avatarRect);

    // Another account's chat among the icons: a small square of its colour, bottom left (the shift's place, which
    // only the chats on screen have).
    if (cl.account >= 0) {
        const QRectF box(avatarRect.left() - 1, avatarRect.bottom() - StatusDotSize + 1, StatusDotSize, StatusDotSize);
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.bgSidebar);
        p->drawRoundedRect(box.adjusted(-1.5, -1.5, 1.5, 1.5), 3.5, 3.5);
        p->setBrush(accountHueOf(cl));
        p->drawRoundedRect(box, 2.5, 2.5);
    }

    // A call is running in this chat: a green disc with a handset on the
    // avatar's top-left, the corner the unread count (top-right) leaves free.
    // Ringed in the sidebar ground, as the presence dot is, so it reads on any
    // picture; the handset's ink is scored against the disc.
    if (cl.hasCall) {
        constexpr qreal kMark = 14;
        const QRectF disc(avatarRect.left() - 1, avatarRect.top() - 1, kMark, kMark);
        p->setPen(Qt::NoPen);
        p->setBrush(m_theme.bgSidebar);
        p->drawEllipse(disc.adjusted(-1.5, -1.5, 1.5, 1.5));
        p->setBrush(m_theme.success);
        p->drawEllipse(disc);
        VectorIcons::draw(*p, QStringLiteral("call"), disc.adjusted(2.5, 2.5, -2.5, -2.5),
                          m_theme.inkOn(m_theme.success));
    }

    // Unread badge overlay (top-right of avatar). One slot: the coloured count, or the
    // grey one when all that is unread was muted.
    const bool onlyMuted = cl.unreadCount <= 0 && cl.mutedCount > 0;
    if (cl.unreadCount > 0 || onlyMuted) {
        const int count = onlyMuted ? cl.mutedCount : cl.unreadCount;
        QString countStr = count > 99
            ? QStringLiteral("99+") : QString::number(count);
        QFont badgeFont;
        badgeFont.setPixelSize(BadgeFontSize);
        badgeFont.setWeight(QFont::DemiBold);
        const qreal badgeW = unreadBadgeWidth(count);
        qreal badgeX = avatarRect.right() + 5 - badgeW;
        qreal badgeY = avatarRect.top() - BadgeHeight / 2.0 + 2;

        // Three levels rather than two. `unreadMention` is set by an @all
        // just as much as by a direct @you, so before 0.65.3 a room-wide
        // announcement raised the same alarm-red badge as someone actually
        // asking you something -- which trains people to ignore the red one.
        //   accent = plain unread   amber = @all   danger = @you
        // Servers without `direct-mention-flag` never set the direct bit, so
        // every mention stays amber there rather than being wrongly promoted.
        QColor bgColor = onlyMuted               ? m_theme.mutedBadge
                       : cl.unreadMentionDirect ? m_theme.danger
                       : cl.unreadMention       ? m_theme.amber
                                                : m_theme.accent;
        // Ringed in its ground, so it reads on any picture.
        p->setPen(Qt::NoPen);
        p->setBrush(selected ? m_theme.accentSoft : hovered ? m_theme.bgHover : m_theme.bgSidebar);
        p->drawRoundedRect(QRectF(badgeX, badgeY, badgeW, BadgeHeight).adjusted(-1.5, -1.5, 1.5, 1.5),
                           BadgeHeight / 2.0 + 1.5, BadgeHeight / 2.0 + 1.5);
        p->setBrush(bgColor);
        p->drawRoundedRect(QRectF(badgeX, badgeY, badgeW, BadgeHeight),
                           BadgeHeight / 2.0, BadgeHeight / 2.0);

        // Score the ink against the ACTUAL fill: this badge is accent for a
        // plain unread but danger for a mention, and controlInk is calibrated
        // for accent alone. Same idiom already used for author-colour fills.
        p->setPen(m_theme.inkOn(bgColor));
        p->setFont(badgeFont);
        p->drawText(QRectF(badgeX, badgeY, badgeW, BadgeHeight),
                    Qt::AlignCenter, countStr);
    }
}

// ═══════════════════════════════════════════════════════
// Avatar painting
// ═══════════════════════════════════════════════════════

void SidebarPainter::paintPicture(QPainter *p, const QString &token, const QString &name, const QString &userId, int convType,
                                  const QRectF &rect)
{
    ConversationLayout cl;
    cl.token = token;
    cl.displayName = name;
    cl.participantUserId = userId;
    cl.conversationType = convType;
    paintAvatar(p, cl, rect);
}

void SidebarPainter::paintAvatar(QPainter *p, const ConversationLayout &cl, const QRectF &rect)
{
    // Note to self (type 6) — special bookmark icon
    if (cl.conversationType == 6) {
        const QColor fill = PainterTheme::authorColor(QStringLiteral("note-to-self"));  // in-palette, not gray
        p->setPen(Qt::NoPen);
        p->setBrush(fill);
        p->drawEllipse(rect);
        QFont iconFont;
        iconFont.setPixelSize(static_cast<int>(rect.width() * 0.5));
        p->setPen(m_theme.inkOn(fill));   // No-Gray: ink scored against the actual fill
        p->setFont(iconFont);
        p->drawText(rect, Qt::AlignCenter, QStringLiteral("\U0001F516"));  // 🔖
        return;
    }

    int size = static_cast<int>(rect.width());
    QImage img = fetchAvatar(cl.participantUserId, cl.account < 0 ? cl.token : cl.room, cl.conversationType, size,
                             qMax(-1, cl.account));

    if (!img.isNull()) {
        p->drawImage(rect, img);
    } else {
        // Fallback: colored disc with initial -- a rounded square for a group,
        // so the placeholder reads the same as the picture that replaces it.
        QColor bgColor = PainterTheme::authorColor(
            cl.participantUserId.isEmpty() ? cl.displayName : cl.participantUserId);
        p->setPen(Qt::NoPen);
        p->setBrush(bgColor);
        if (talq::isGroupConversation(cl.conversationType))
            p->drawRoundedRect(rect, size / 4, size / 4);
        else
            p->drawEllipse(rect);

        // Initial letter
        QChar initial = cl.displayName.isEmpty() ? QChar('?') : cl.displayName.at(0).toUpper();
        QFont initFont;
        initFont.setPixelSize(size / 2);
        initFont.setWeight(QFont::DemiBold);
        p->setPen(m_theme.inkOn(bgColor));   // No-Gray: ink scored against the actual fill
        p->setFont(initFont);
        p->drawText(rect, Qt::AlignCenter, QString(initial));
    }

    // TalQ marker: small "Q" pill on the top-right of the avatar when
    // this conversation's primary participant is known to be using TalQ.
    // Only meaningful for 1-on-1 chats (conversationType == 1).
    if (m_signaling && cl.account < 0 && cl.conversationType == 1 && !cl.participantUserId.isEmpty()) {
        const QString info = m_signaling->peerClientInfo(cl.participantUserId);
        if (info.startsWith("TalQ")) {
            const qreal badgeSize = qMax(qreal(12), rect.width() * 0.35);
            // Top-right corner: the presence status dot occupies bottom-right.
            QRectF badge(rect.right() - badgeSize, rect.top(),
                         badgeSize, badgeSize);
            // Identity marker, not a "needs you" signal — must NOT use the
            // teal One-Signal accent nor the old foreign cobalt. In-palette
            // violet keeps it distinct and warm.
            p->setPen(QPen(m_theme.bgSidebar, qMax(1.0, badgeSize * 0.08)));
            p->setBrush(PainterTheme::topicColor(4));   // in-palette violet, per-theme
            p->drawEllipse(badge);

            QFont qFont;
            qFont.setPixelSize(int(badgeSize * 0.7));
            qFont.setWeight(QFont::Bold);
            // Same contrast bug slice D fixed for authorColor fills, via a
            // different palette: topicColor(4) is #9b7cd4, the SAME hex as
            // s_authorPalette[4], and controlInk measures ~3.31:1 against it
            // on Paper -- an AA fail. Score against the actual fill instead.
            p->setPen(m_theme.inkOn(PainterTheme::topicColor(4)));
            p->setFont(qFont);
            p->drawText(badge, Qt::AlignCenter, QStringLiteral("Q"));
        }
    }
}

// ═══════════════════════════════════════════════════════
// Unread badge
// ═══════════════════════════════════════════════════════

// The one place a badge width is worked out: both row paths, paintUnreadBadge()
// and the folder header call it, so a header can reserve exactly what
// paintUnreadBadge() will draw before it elides the folder name.
qreal SidebarPainter::unreadBadgeWidth(int count)
{
    const QString countStr = count > 99 ? QStringLiteral("99+") : QString::number(count);
    QFont badgeFont;
    badgeFont.setPixelSize(BadgeFontSize);
    badgeFont.setWeight(QFont::DemiBold);
    const qreal textW = QFontMetrics(badgeFont).horizontalAdvance(countStr);
    return qMax(BadgeHeight * 1.0, textW + 10.0);
}

void SidebarPainter::paintUnreadBadge(QPainter *p, int count, bool mention, bool directMention,
                                      const QRectF &badgeArea)
{
    // Three levels, matching the full-row path: direct @you = clay (danger),
    // @all = amber, plain unread = teal. Before 0.65.3 an @all raised the same
    // alarm colour as a direct mention, which is how a red badge stops meaning
    // anything. Servers without `direct-mention-flag` never set the direct
    // bit, so mentions stay amber there rather than being wrongly promoted.
    const QColor bgColor = directMention ? m_theme.danger
                         : mention       ? m_theme.amber
                                         : m_theme.unreadBadge;
    paintCountPill(p, count, bgColor, badgeArea);
}

// The muted part of an unread number: the same pill in grey, never a mention colour.
void SidebarPainter::paintMutedBadge(QPainter *p, int count, const QRectF &badgeArea)
{
    paintCountPill(p, count, m_theme.mutedBadge, badgeArea);
}

// One count pill, right-aligned and vertically centred in badgeArea, its ink scored
// against its own fill (inkOn): accent, amber, danger and the grey all differ.
void SidebarPainter::paintCountPill(QPainter *p, int count, const QColor &fill, const QRectF &badgeArea)
{
    const QString countStr = count > 99 ? QStringLiteral("99+") : QString::number(count);
    QFont badgeFont;
    badgeFont.setPixelSize(BadgeFontSize);
    badgeFont.setWeight(QFont::DemiBold);
    const qreal badgeW = unreadBadgeWidth(count);
    const qreal badgeX = badgeArea.right() - badgeW;
    const qreal badgeY = badgeArea.top() + (badgeArea.height() - BadgeHeight) / 2.0;

    p->setPen(Qt::NoPen);
    p->setBrush(fill);
    p->drawRoundedRect(QRectF(badgeX, badgeY, badgeW, BadgeHeight),
                       BadgeHeight / 2.0, BadgeHeight / 2.0);

    p->setPen(m_theme.inkOn(fill));
    p->setFont(badgeFont);
    p->drawText(QRectF(badgeX, badgeY, badgeW, BadgeHeight), Qt::AlignCenter, countStr);
}

// ═══════════════════════════════════════════════════════
// Scrollbar
// ═══════════════════════════════════════════════════════

// ═══════════════════════════════════════════════════════
// "Start a new chat" section (people without a chat, search only)
// ═══════════════════════════════════════════════════════

namespace {
constexpr int kPeopleGap = 10;        // space above the section (holds the hairline)
constexpr int kNoMatchHeight = 40;    // the "no chats match" line when only people match
}

void SidebarPainter::setPeople(const QVector<Person> &people)
{
    m_people = people;
    m_peopleNotice.clear();
    m_hoveredPerson = -1;
    clampScroll();
    update();
}

void SidebarPainter::setPeopleNotice(const QString &text)
{
    m_people.clear();
    m_peopleNotice = text;
    m_hoveredPerson = -1;
    clampScroll();
    update();
}

bool SidebarPainter::peopleShown() const
{
    return !m_squeezed && !m_filterText.isEmpty()
        && (!m_people.isEmpty() || !m_peopleNotice.isEmpty());
}

qreal SidebarPainter::rowsHeight() const
{
    if (m_rows.empty())
        return peopleShown() ? kNoMatchHeight : 0;
    return talq::totalHeight(m_rows);
}

qreal SidebarPainter::contentHeight() const
{
    if (!peopleShown())
        return talq::totalHeight(m_rows);
    const int lines = m_people.isEmpty() ? 1 : int(m_people.size());
    return rowsHeight() + kPeopleGap + HeaderHeight + lines * RowHeight + PainterTheme::spacingSmall;
}

int SidebarPainter::personAtY(qreal viewportY) const
{
    if (!peopleShown() || m_people.isEmpty())
        return -1;
    const qreal y = viewportY + m_scrollY - (rowsHeight() + kPeopleGap + HeaderHeight);
    if (y < 0)
        return -1;
    const int i = int(y / RowHeight);
    return i < m_people.size() ? i : -1;
}

void SidebarPainter::paintPersonAvatar(QPainter *p, const Person &person, const QRectF &rect)
{
    const int size = int(rect.width());
    const QImage img = fetchAvatar(person.userId, QString(), 1, size);
    if (!img.isNull()) {
        p->drawImage(rect, img);
        return;
    }
    const QColor bg = PainterTheme::authorColor(person.userId);
    p->setPen(Qt::NoPen);
    p->setBrush(bg);
    p->drawEllipse(rect);
    QFont f;
    f.setPixelSize(size / 2);
    f.setWeight(QFont::DemiBold);
    p->setPen(m_theme.inkOn(bg));
    p->setFont(f);
    const QChar initial = person.displayName.isEmpty() ? QChar('?') : person.displayName.at(0).toUpper();
    p->drawText(rect, Qt::AlignCenter, QString(initial));
}

void SidebarPainter::paintPeople(QPainter *p)
{
    const qreal w = width();
    const qreal padX = PainterTheme::spacingLarge;
    p->save();

    QFont smallFont = m_theme.bodyFont();
    smallFont.setPixelSize(m_theme.fontSizeSmall);
    const QFontMetrics smallFM(smallFont);

    // No chat matched: say so on one line, above the people.
    if (m_rows.empty()) {
        p->setFont(smallFont);
        p->setPen(m_theme.textSecondary);
        p->drawText(QRectF(padX, -m_scrollY, w - 2 * padX, kNoMatchHeight),
                    Qt::AlignLeft | Qt::AlignVCenter,
                    smallFM.elidedText(tr("No chats match \"%1\"").arg(m_filterText),
                                       Qt::ElideRight, int(w - 2 * padX)));
    }

    qreal top = rowsHeight() + kPeopleGap - m_scrollY;
    // A hairline: what follows are people, not chats.
    p->setPen(QPen(m_theme.divider, 1));
    p->drawLine(QPointF(padX, top - kPeopleGap / 2.0), QPointF(w - padX, top - kPeopleGap / 2.0));

    // Eyebrow header, as on the tag and folder sections.
    p->setFont(headerLabelFont());
    p->setPen(m_theme.textSecondary);
    p->drawText(QRectF(padX, top, w - 2 * padX, HeaderHeight), Qt::AlignLeft | Qt::AlignVCenter,
                tr("Start a new chat"));
    top += HeaderHeight;

    if (m_people.isEmpty()) {
        p->setFont(smallFont);
        p->setPen(m_theme.danger);
        p->drawText(QRectF(padX, top, w - 2 * padX, RowHeight), Qt::AlignLeft | Qt::AlignVCenter,
                    smallFM.elidedText(m_peopleNotice, Qt::ElideRight, int(w - 2 * padX)));
        p->restore();
        return;
    }

    QFont nameFont;
    nameFont.setPixelSize(m_theme.fontSizeNormal);
    const QFontMetrics nameFM(nameFont);
    QFont pillFont;
    pillFont.setPixelSize(m_theme.fontSizeSmall);
    pillFont.setWeight(QFont::DemiBold);
    const QString pillText = tr("Chat");
    const qreal pillW = QFontMetrics(pillFont).horizontalAdvance(pillText) + 20;
    const qreal pillH = m_theme.fontSizeSmall + 10;
    const qreal textLeft = padX + AvatarSize + PainterTheme::spacingNormal;
    const qreal textRight = w - PainterTheme::spacingNormal;
    const qreal nameH = m_theme.fontSizeNormal + 6;
    const qreal subH = m_theme.fontSizeSmall + 4;
    const qreal blockH = nameH + 3 + subH;
    // From the pointer now: scrolling and a rebuild move the section under a still pointer.
    const int hoveredIdx = (!m_dragInProgress && underMouse())
        ? personAtY(mapFromGlobal(QCursor::pos()).y()) : -1;

    for (int i = 0; i < m_people.size(); ++i) {
        const Person &person = m_people[i];
        const qreal rowTop = top + i * RowHeight;
        if (rowTop + RowHeight < 0 || rowTop > height())
            continue;
        const bool hovered = (i == hoveredIdx);
        if (hovered)
            p->fillRect(QRectF(0, rowTop, w, RowHeight), m_theme.bgHover);

        paintPersonAvatar(p, person, QRectF(padX, rowTop + (RowHeight - AvatarSize) / 2.0,
                                            AvatarSize, AvatarSize));

        // On hover, say what a click does.
        qreal right = textRight;
        if (hovered) {
            const QRectF pill(textRight - pillW, rowTop + (RowHeight - pillH) / 2.0, pillW, pillH);
            p->setPen(Qt::NoPen);
            p->setBrush(m_theme.accentSoft);
            p->drawRoundedRect(pill, pillH / 2, pillH / 2);
            p->setPen(m_theme.accentSoftInk);
            p->setFont(pillFont);
            p->drawText(pill, Qt::AlignCenter, pillText);
            right = pill.left() - PainterTheme::spacingSmall;
        }

        const qreal nameY = rowTop + (RowHeight - blockH) / 2.0;
        const int textW = int(qMax(0.0, right - textLeft));
        p->setFont(nameFont);
        p->setPen(m_theme.textPrimary);
        p->drawText(QRectF(textLeft, nameY, textW, nameH), Qt::AlignLeft | Qt::AlignVCenter,
                    nameFM.elidedText(person.displayName, Qt::ElideRight, textW));
        const QString sub = person.userId == person.displayName
            ? tr("No chat yet") : tr("No chat yet · %1").arg(person.userId);
        p->setFont(smallFont);
        p->setPen(m_theme.textSecondary);
        p->drawText(QRectF(textLeft, nameY + nameH + 3, textW, subH), Qt::AlignLeft | Qt::AlignVCenter,
                    smallFM.elidedText(sub, Qt::ElideRight, textW));
    }
    p->restore();
}

QFont SidebarPainter::headerLabelFont() const
{
    // Shrunk in PIXELS: bodyFont() is pixel-sized, and pointSizeF() is -1 for
    // such a font, so the old setPointSizeF(pointSizeF() * 0.82) was rejected
    // ("QFont::setPointSizeF: Point size <= 0", on every paint) and the tag
    // label was never shrunk.
    QFont f = m_theme.bodyFont();
    f.setPixelSize(qMax(9, qRound(m_theme.fontSizeNormal * 0.82)));
    f.setWeight(QFont::DemiBold);
    f.setCapitalization(QFont::AllUppercase);
    f.setLetterSpacing(QFont::AbsoluteSpacing, 0.6);
    return f;
}

void SidebarPainter::paintRailHeader(QPainter *p, const talq::SidebarRow &row, bool closed,
                                     const talq::FolderRollup &unread)
{
    const qreal top = row.y - m_scrollY;
    const qreal w = qMin<qreal>(width(), 2 * PainterTheme::spacingLarge + AvatarSize);   // centred on the pictures
    const bool counted = closed && talq::rollupShowsBadge(unread);
    if (counted || (closed && talq::rollupShowsMuted(unread))) {
        const int n = counted ? unread.unread : unread.muted;
        const qreal badgeW = unreadBadgeWidth(n);
        const QRectF at((w - badgeW) / 2.0, top, badgeW, row.height);
        if (counted) paintUnreadBadge(p, n, unread.mention, unread.directMention, at);
        else         paintMutedBadge(p, n, at);
        return;
    }
    // No words over the pictures: a short line says that another group begins, its name is in the whole list.
    p->fillRect(QRectF(w / 2.0 - 10, top + row.height / 2.0, 20, 1), m_theme.divider);
}

void SidebarPainter::paintSectionHeader(QPainter *p, const talq::SidebarRow &row)
{
    if (row.tagIndex < 0 || row.tagIndex >= m_tags.size())
        return;
    const SidebarTag &tag = m_tags[row.tagIndex];
    if (m_squeezed) {
        paintRailHeader(p, row, false, {});
        return;
    }

    const qreal top = row.y - m_scrollY;
    const qreal w = width();
    const int padX = PainterTheme::spacingLarge;

    // No fill: the header reads as a label over the sidebar, not as a
    // selectable row. Painting a band here would make it look clickable in the
    // same way a conversation is, and the two do very different things.
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);

    // Disclosure triangle, rotated by state. Drawn rather than glyphed so it
    // matches at any DPI and needs no font that carries the character.
    const qreal cx = padX + 4;
    const qreal cy = top + row.height / 2.0;
    QPainterPath tri;
    if (tag.collapsed) {
        tri.moveTo(cx - 2.5, cy - 4);
        tri.lineTo(cx + 3.5, cy);
        tri.lineTo(cx - 2.5, cy + 4);
    } else {
        tri.moveTo(cx - 4, cy - 2.5);
        tri.lineTo(cx + 4, cy - 2.5);
        tri.lineTo(cx, cy + 3.5);
    }
    tri.closeSubpath();
    p->fillPath(tri, m_theme.textSecondary);

    // Eyebrow treatment, matching the app's section-label convention.
    const QFont f = headerLabelFont();
    p->setFont(f);
    p->setPen(m_theme.textSecondary);

    const qreal textX = cx + 12;
    const QFontMetrics fm(f);
    // Reserve room for the count so a long tag name elides against the count
    // rather than painting through it.
    const QString count = QString::number(m_tagSectionCounts.value(tag.id, 0));
    const qreal countW = fm.horizontalAdvance(count) + 8;
    const qreal availW = w - textX - padX - countW;
    const QString name = fm.elidedText(tag.name, Qt::ElideRight,
                                       static_cast<int>(qMax(0.0, availW)));
    p->drawText(QRectF(textX, top, availW, row.height),
                Qt::AlignVCenter | Qt::AlignLeft, name);

    // Count on the right. Its value is the section's TOTAL, so a collapsed
    // section still says how much is hidden under it.
    p->drawText(QRectF(w - padX - countW, top, countW, row.height),
                Qt::AlignVCenter | Qt::AlignRight, count);

    p->restore();
}

void SidebarPainter::paintFolderHeader(QPainter *p, const talq::SidebarRow &row, int visibleIdx)
{
    const int fi = row.folderIndex;
    const bool isOther = (fi == talq::kFolderOther);
    // Never paint a header whose folder is gone (the rows are rebuilt together
    // with the folder list, so this is a guard, not an expected path).
    if (!isOther && (fi < 0 || fi >= m_folders.size()))
        return;

    const qreal top = row.y - m_scrollY;
    const qreal w = width();
    const int padX = PainterTheme::spacingLarge;
    const bool closed = folderDisplayedClosed(fi);
    const talq::FolderRollup ru = isOther ? m_otherRollup : m_folderRollups.value(fi);

    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);

    // Unlike a tag header, a folder header IS clickable and a drop target, so it
    // gets a fill: the drop target wins over hover. Existing tokens only.
    const QRectF band(0, top, w, row.height);
    if (m_dropSection == fi) {
        p->fillRect(band, m_theme.bgSelected);
        // accentText, not accent: it is the token the conformance sweep scores
        // against bgSelected, so the outline is guaranteed to read there.
        p->setPen(QPen(m_theme.accentText, 1.5));
        p->setBrush(Qt::NoBrush);
        p->drawRoundedRect(band.adjusted(4, 1.5, -4, -1.5),
                           PainterTheme::radiusSmall, PainterTheme::radiusSmall);
    } else if (visibleIdx == m_hoveredRow) {
        p->fillRect(band, m_theme.bgHover);
    }

    if (m_squeezed) {
        paintRailHeader(p, row, closed, ru);
        p->restore();
        return;
    }

    // Disclosure triangle: a painted path, not a glyph (same recipe as the tag
    // header). Points right when closed, down when open.
    const qreal cx = padX + 4;
    const qreal cy = top + row.height / 2.0;
    QPainterPath tri;
    if (closed) {
        tri.moveTo(cx - 2.5, cy - 4);
        tri.lineTo(cx + 3.5, cy);
        tri.lineTo(cx - 2.5, cy + 4);
    } else {
        tri.moveTo(cx - 4, cy - 2.5);
        tri.lineTo(cx + 4, cy - 2.5);
        tri.lineTo(cx, cy + 3.5);
    }
    tri.closeSubpath();
    p->fillPath(tri, m_theme.textSecondary);

    // Eyebrow label, the same font as the tag header's.
    const QFont f = headerLabelFont();
    p->setFont(f);
    p->setPen(m_theme.textSecondary);

    const qreal textX = cx + 12;
    const QFontMetrics fm(f);
    // No number of chats: it stood where the unread numbers stand and read like one.
    const qreal countW = 0;
    // A CLOSED folder with anything unread shows the sum so nothing hides in it.
    // The badge and the count are placed from the right edge first and the name
    // elided against what is left (talq::folderHeaderSpans), never the reverse.
    // Beside the badge, grey: the muted part of the members' unread (muted chats,
    // topics on Never), alone when that is all there is.
    const bool showBadge = closed && talq::rollupShowsBadge(ru);
    const bool showMuted = closed && talq::rollupShowsMuted(ru);
    const qreal unreadW = showBadge ? unreadBadgeWidth(ru.unread) : 0;
    const qreal mutedW = showMuted ? unreadBadgeWidth(ru.muted) : 0;
    const qreal badgeW = unreadW + mutedW
                       + (showBadge && showMuted ? PainterTheme::spacingSmall : 0);
    const talq::FolderHeaderSpans sp = talq::folderHeaderSpans(
        w, textX, padX, countW, badgeW, PainterTheme::spacingSmall);

    const QString name = fm.elidedText(isOther ? tr("Other") : m_folders[fi].name,
                                       Qt::ElideRight, static_cast<int>(sp.nameW));
    p->drawText(QRectF(textX, top, sp.nameW, row.height),
                Qt::AlignVCenter | Qt::AlignLeft, name);

    if (showBadge) {
        // Three-level colour (direct @you / @all / plain) comes from the very
        // same paintUnreadBadge the rows use; it right-aligns in this area.
        paintUnreadBadge(p, ru.unread, ru.mention, ru.directMention,
                         QRectF(sp.badgeX, top, unreadW, row.height));
    }
    if (showMuted)
        paintMutedBadge(p, ru.muted, QRectF(sp.badgeX + badgeW - mutedW, top, mutedW, row.height));

    p->restore();
}

void SidebarPainter::paintScrollbar(QPainter *p)
{
    const QRectF thumb = scrollThumbRect();
    if (thumb.isNull())
        return; // no scrollbar needed

    p->setPen(Qt::NoPen);
    QColor thumbColor = m_theme.textMuted;
    thumbColor.setAlphaF((m_scrollDragging || m_scrollHover) ? 0.55f : 0.3f);
    p->setBrush(thumbColor);
    p->drawRoundedRect(thumb, thumb.width() / 2, thumb.width() / 2);
}

// ═══════════════════════════════════════════════════════
// Avatar image loading
// ═══════════════════════════════════════════════════════

QString SidebarPainter::avatarCacheKey(const QString &userId, const QString &token, int convType, int account) const
{
    const QString of = (account < 0 ? m_ownSlot : m_others[account].slot) + QLatin1Char('|');
    // For 1:1 chats, use the userId. For groups, use the token (room avatar).
    if (talq::avatarfetch::isPersonPicture(convType, userId))
        return of + QStringLiteral("user:") + userId;
    return of + QStringLiteral("room:") + token;
}

SidebarPainter::HeldAvatar SidebarPainter::cachedAvatarFor(const QString &userId,
                                                           const QString &token,
                                                           int convType) const
{
    const QString key = avatarCacheKey(userId, token, convType);
    return HeldAvatar{m_avatarCache.value(key), m_avatarFetchedMs.value(key, 0)};
}

// Avatar cache freshness. No HTTP cache exists, so the server always returns the
// current avatar; re-fetch once the cached copy is due. The rules (the TTLs, the
// download's timeout, when an "in flight" marker stops being believed, what a failed
// refresh may do to a picture we hold) live in core/AvatarFetchPolicy.h, shared with
// the header and the chat bubbles so the three cannot drift apart.
QImage SidebarPainter::fetchAvatar(const QString &userId, const QString &token, int convType, int size, int account)
{
    QString key = avatarCacheKey(userId, token, convType, account);
    auto it = m_avatarCache.find(key);
    if (it != m_avatarCache.end()) {
        const QImage &cached = it.value();
        // Re-fetch in the background once the cached entry is stale so a
        // changed avatar appears without a restart; a failed (null) entry
        // retries on the shorter error backoff instead of staying blank.
        if (talq::avatarfetch::due(cached.isNull(), m_avatarFetchedMs.value(key, 0),
                                   QDateTime::currentMSecsSinceEpoch()))
            requestAvatar(userId, token, convType, size, account);
        // Return cached, but re-scale if size differs
        if (cached.isNull()) return cached;
        if (cached.width() == size) return cached;
        return cached.scaled(size, size, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }

    requestAvatar(userId, token, convType, size, account);
    return QImage();
}

void SidebarPainter::requestAvatar(const QString &userId, const QString &token, int convType, int size, int account)
{
    ApiClient *const api = account < 0 ? m_api : m_others[account].api.data();
    QString key = avatarCacheKey(userId, token, convType, account);
    const qint64 started = QDateTime::currentMSecsSinceEpoch();
    // A download in flight is not doubled -- but the marker is believed for a minute
    // only. One that never finishes used to block every later refresh of this picture
    // until TalQ was restarted.
    const auto pending = m_avatarPending.constFind(key);
    if (!talq::avatarfetch::mayStart(pending != m_avatarPending.constEnd(),
                                     pending != m_avatarPending.constEnd() ? pending.value() : 0,
                                     started))
        return;
    // Between two accounts there is nobody to ask as; the failure would be remembered for a minute.
    if (!api || !api->isAuthenticated())
        return;

    m_avatarPending.insert(key, started);

    // Build URL: user avatar for 1:1, room avatar for groups
    QString url;
    if (talq::avatarfetch::isPersonPicture(convType, userId)) {
        url = QStringLiteral("/index.php/avatar/") + userId + QStringLiteral("/64");
    } else {
        // Cache-buster: a hardcoded ?v=1 never changes, so any HTTP cache in the
        // path (reverse proxy / Nextcloud) keeps serving the OLD room avatar even
        // after it's changed. Stamp a fresh value so each fetch bypasses caches and
        // returns the CURRENT avatar (paired with invalidateAvatars() on roomChanged).
        url = QStringLiteral("/ocs/v2.php/apps/spreed/api/v1/room/") + token
              + QStringLiteral("/avatar?v=")
              + QString::number(QDateTime::currentSecsSinceEpoch());
    }

    // With a transfer timeout: a stalled download errors out instead of hanging.
    QNetworkReply *reply = api->getAbsoluteUrl(url, talq::avatarfetch::kTransferTimeoutMs);

    connect(reply, &QNetworkReply::finished, this, [this, reply, key, size, started, convType]() {
        reply->deleteLater();
        // Only the download that owns the marker releases it: one that outlived the
        // give-up window and finishes late must not release a NEWER download's marker.
        // One without a marker, or with a newer one's, is of no use any more (forgetAvatars).
        if (m_avatarPending.value(key, -1) != started)
            return;
        m_avatarPending.remove(key);
        const qint64 done = QDateTime::currentMSecsSinceEpoch();

        // A failed refresh (a timeout is a normal outcome now, so is an offline blip)
        // never blanks a picture we already hold; it is just asked for again soon.
        // With nothing to keep, a null entry marks the failure; the TTL/backoff in
        // fetchAvatar drives the retry either way.
        const auto failed = [this, key, done]() {
            const auto held = m_avatarCache.constFind(key);
            const bool hadImage = held != m_avatarCache.constEnd() && !held.value().isNull();
            m_avatarFetchedMs[key] = talq::avatarfetch::failedStampMs(hadImage, done);
            if (!hadImage)
                m_avatarCache[key] = QImage();
        };

        if (reply->error() != QNetworkReply::NoError) {
            failed();
            return;
        }

        QByteArray data = reply->readAll();
        QImage img;
        if (!img.loadFromData(data)) {
            failed();
            return;
        }

        m_avatarFetchedMs[key] = done;
        // The cache holds PRE-MASKED pixels, so the shape is chosen here, from
        // the conversation type captured when the request was made. size/4 is
        // proportional on purpose: fetchAvatar() rescales this image when the
        // rail squeezes (44 -> 40), and a fixed radius would not scale with it.
        m_avatarCache[key] = talq::isGroupConversation(convType)
            ? PainterTheme::cropToRoundedSquare(img, size, size / 4)
            : PainterTheme::cropToCircle(img, size);
        qInfo().nospace() << "SidebarPainter: avatar fetched key=" << key
                          << " bytes=" << data.size();
        update(); // repaint with loaded avatar
        emit pictureLoaded();
    });
}
