#include "ImageViewerDialog.h"

#include "ImageClipboard.h"
#include "core/ApiClient.h"
#include "core/AvatarFetchPolicy.h"
#include "core/AvatarPaths.h"
#include "painter/PainterTheme.h"

#include <QApplication>
#include <QBuffer>
#include <QImageReader>
#include <QNetworkReply>
#include <QClipboard>
#include <QCloseEvent>
#include <QContextMenuEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QGraphicsPixmapItem>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QResizeEvent>
#include <QScreen>
#include <QSettings>
#include <QShortcut>
#include <QShowEvent>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>

namespace {
// A media viewer keeps a deliberately dark backdrop (DESIGN.md sanctions a dark
// media surface), so chrome must stay legible on that dark scrim regardless of
// the app theme. We drive every text/scrim/hover colour from PainterTheme, but
// for the always-dark backdrop we resolve a warm-DARK theme: the user's active
// theme unless it's the light Paper one, in which case we fall back to the warm
// Vivid default so text doesn't render dark-on-dark.
PainterTheme viewerChromeTheme()
{
    QSettings s;
    s.beginGroup(QStringLiteral("Theme"));
    PainterTheme::Theme t = PainterTheme::themeFromId(
        s.value(QStringLiteral("theme"),
                PainterTheme::themeId(PainterTheme::Theme::Vivid)).toString(),
        PainterTheme::Theme::Vivid);
    s.endGroup();
    if (t == PainterTheme::Theme::Paper)
        t = PainterTheme::Theme::Vivid;
    return PainterTheme(t, 1.0);
}

// A picture's bytes as an image. A group without a custom picture is served as an SVG of
// 22x22 by its own measure; a vector image is rasterised at a size worth looking at
// (AvatarPaths.h), a bitmap is read as it is, with its EXIF orientation applied.
QImage decodePicture(const QByteArray &bytes)
{
    QByteArray copy = bytes;
    QBuffer buf(&copy);
    if (!buf.open(QIODevice::ReadOnly))
        return {};
    QImageReader reader(&buf);
    reader.setAutoTransform(true);
    const QByteArray fmt = reader.format();
    if (fmt == "svg" || fmt == "svgz")
        reader.setScaledSize(talq::avatarpaths::rasterSizeForVector(reader.size()));
    return reader.read();
}
} // namespace

ImageViewerDialog::ImageViewerDialog(ApiClient *api, ImageClipboard *clipboard, QWidget *parent)
    : QWidget(parent, Qt::Window), m_api(api), m_clipboard(clipboard)
{
    setWindowTitle(tr("Image viewer"));

    const PainterTheme th = viewerChromeTheme();
    const QString ink = th.textPrimary.name(QColor::HexRgb);
    // Translucent "rgba(r,g,b,a)" from a theme colour — for warm scrims/hovers
    // that sit over the image, replacing the old #000/#fff-alpha literals.
    auto rgba = [](const QColor &c, double a) {
        return QStringLiteral("rgba(%1,%2,%3,%4)")
            .arg(c.red()).arg(c.green()).arg(c.blue()).arg(a, 0, 'g', 3);
    };
    // Dark media backdrop is intentional; use the darkest warm ground token
    // (never #000) so the window chrome stays on-theme and warm, not cold black.
    const QString backdrop = th.bgSidebar.name(QColor::HexRgb);
    setStyleSheet(QStringLiteral("QWidget { background: %1; color: %2; }")
                      .arg(backdrop, ink));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *titleRow = new QWidget(this);
    titleRow->setStyleSheet(QStringLiteral("background: %1;").arg(rgba(th.bgSidebar, 0.6)));
    auto *titleRowLayout = new QHBoxLayout(titleRow);
    titleRowLayout->setContentsMargins(12, 6, 6, 6);
    titleRowLayout->setSpacing(6);

    m_titleBar = new QLabel(titleRow);
    // PLAIN text: the title is a file name or a person's / room's display name, which any
    // member of a room can set. A QLabel defaults to AutoText and renders anything that
    // looks like markup (an <img>, a link) as rich text.
    m_titleBar->setTextFormat(Qt::PlainText);
    m_titleBar->setStyleSheet("font-size: 13px; background: transparent;");
    m_titleBar->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    titleRowLayout->addWidget(m_titleBar, 1);

    m_menuBtn = new QPushButton(QStringLiteral("\u22EF"), titleRow); // ⋯
    m_menuBtn->setFlat(true);
    m_menuBtn->setFixedSize(28, 24);
    m_menuBtn->setCursor(Qt::PointingHandCursor);
    m_menuBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; color: %1; font-size: 16px; border: none; }"
        "QPushButton:hover { background: %2; border-radius: 4px; }"
    ).arg(ink, rgba(th.textPrimary, 0.08)));
    titleRowLayout->addWidget(m_menuBtn);

    // A close button of its own. The native title bar has one, but only while the frame is on
    // screen; a viewer is dismissed from its own corner. "×" (U+00D7) is in every font.
    m_closeBtn = new QPushButton(QStringLiteral("×"), titleRow);
    m_closeBtn->setObjectName(QStringLiteral("viewerCloseButton"));
    m_closeBtn->setFlat(true);
    m_closeBtn->setFixedSize(28, 24);
    m_closeBtn->setCursor(Qt::PointingHandCursor);
    m_closeBtn->setToolTip(tr("Close (Esc)"));
    m_closeBtn->setAccessibleName(tr("Close"));
    m_closeBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: transparent; color: %1; font-size: 20px; border: none; }"
        "QPushButton:hover { background: %2; border-radius: 4px; }"
    ).arg(ink, rgba(th.textPrimary, 0.08)));
    connect(m_closeBtn, &QPushButton::clicked, this, &QWidget::close);
    titleRowLayout->addWidget(m_closeBtn);

    root->addWidget(titleRow);

    m_scene = new QGraphicsScene(this);
    m_view  = new QGraphicsView(m_scene, this);
    m_view->setFrameShape(QFrame::NoFrame);
    m_view->setBackgroundBrush(Qt::black);
    m_view->setDragMode(QGraphicsView::ScrollHandDrag);
    m_view->setTransformationAnchor(QGraphicsView::AnchorUnderMouse);
    m_view->setRenderHint(QPainter::SmoothPixmapTransform);
    m_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_view->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    root->addWidget(m_view, 1);

    m_view->viewport()->installEventFilter(this);

    // Centered confirmation pill. Parented to the dialog so it floats above
    // the QGraphicsView regardless of where the user has scrolled/zoomed.
    m_toast = new QLabel(this);
    m_toast->setStyleSheet(QStringLiteral(
        "background: %1;"
        "color: %2;"
        "font-size: 14px;"
        "padding: 10px 18px;"
        "border-radius: 18px;"
    ).arg(rgba(th.bgSidebar, 0.78), ink));
    m_toast->setAlignment(Qt::AlignCenter);
    m_toast->setAttribute(Qt::WA_TransparentForMouseEvents);  // never steals clicks
    m_toast->hide();

    m_toastHideTimer = new QTimer(this);
    m_toastHideTimer->setSingleShot(true);
    m_toastHideTimer->setInterval(1400);
    connect(m_toastHideTimer, &QTimer::timeout, this, [this]() {
        if (m_toast) m_toast->hide();
    });

    connect(m_menuBtn, &QPushButton::clicked, this, [this]() {
        QMenu menu(this);
        menu.addAction(tr("Copy image"), QKeySequence(QKeySequence::Copy),
                       this, &ImageViewerDialog::copyImage);
        menu.addAction(tr("Save as\u2026"), QKeySequence(QKeySequence::Save),
                       this, &ImageViewerDialog::saveAs);
        QPoint p = m_menuBtn->mapToGlobal(QPoint(0, m_menuBtn->height()));
        menu.exec(p);
    });

    // Album navigation (setAlbum): an arrow at each side of the picture, and the
    // Left/Right keys. The arrows never take focus, so the keys keep stepping
    // after a click on one; the keys are shortcuts of this window, so they work
    // whichever child has focus, and are switched on only in an album.
    auto makeNav = [&](const QString &glyph, const QString &tip) {
        auto *b = new QPushButton(glyph, this);
        b->setFlat(true);
        b->setFixedSize(44, 64);
        b->setCursor(Qt::PointingHandCursor);
        b->setFocusPolicy(Qt::NoFocus);
        b->setToolTip(tip);
        b->setAccessibleName(tip);
        b->setStyleSheet(QStringLiteral(
            "QPushButton { background: %1; color: %2; font-size: 28px; border: none; border-radius: 8px; }"
            "QPushButton:hover { background: %3; }"
        ).arg(rgba(th.bgSidebar, 0.55), ink, rgba(th.bgSidebar, 0.85)));
        b->hide();
        return b;
    };
    m_prevBtn = makeNav(QStringLiteral("\u2039"), tr("Previous picture (Left arrow)"));
    m_nextBtn = makeNav(QStringLiteral("\u203A"), tr("Next picture (Right arrow)"));
    connect(m_prevBtn, &QPushButton::clicked, this, [this]() { stepAlbum(-1); });
    connect(m_nextBtn, &QPushButton::clicked, this, [this]() { stepAlbum(1); });
    m_prevKey = new QShortcut(QKeySequence(Qt::Key_Left), this);
    m_nextKey = new QShortcut(QKeySequence(Qt::Key_Right), this);
    m_prevKey->setEnabled(false);
    m_nextKey->setEnabled(false);
    connect(m_prevKey, &QShortcut::activated, this, [this]() { stepAlbum(-1); });
    connect(m_nextKey, &QShortcut::activated, this, [this]() { stepAlbum(1); });

    restoreSavedGeometry();
}

// The window the user last left photos in, or 80% of the screen the first time.
void ImageViewerDialog::restoreSavedGeometry()
{
    QSettings s;
    QRect g = s.value(QStringLiteral("imageViewer/geometry")).toRect();
    if (g.isValid()) setGeometry(g);
    else if (screen()) {
        QSize sz = screen()->availableSize() * 0.8;
        resize(sz);
    } else {
        resize(1000, 700);
    }
    // Hidden (the constructor): nothing to do, showEvent() looks again once the window exists.
    // Visible (a picture window going back to photo size): show() on a window that is already
    // up sends no showEvent, so this is the only place that keeps the title bar in reach.
    keepFrameOnScreen();
}

// The photo window as the user left it. A maximized or full-screen window's geometry() is the
// client area of the MAXIMIZED window, whose top sits one caption below the top of the work
// area: restored later as an ordinary window that puts the frame above the screen (a user's
// saved Rect(2880 23 1920 1009) was exactly that). The normal, restored geometry is saved.
void ImageViewerDialog::rememberPhotoGeometry()
{
    const QRect g = (isMaximized() || isFullScreen()) ? normalGeometry() : geometry();
    if (g.isValid())
        QSettings().setValue(QStringLiteral("imageViewer/geometry"), g);
}

// A picture of a person or a group is a few hundred pixels. Fitted into the photo-sized
// window it would be enlarged four times and look like mush, so a viewer that was not
// open yet is sized to the picture at about double size, within the screen.
void ImageViewerDialog::sizeForPicture(const QSize &imageSize)
{
    if (!m_pictureFresh)
        return;
    m_pictureFresh = false;
    resizeForPicture(imageSize);
}

// The size itself, kept inside the screen: by the time the picture arrives the window is
// already on screen at its old position, and a window that is larger than it was must not
// end up half past the edge.
void ImageViewerDialog::resizeForPicture(const QSize &imageSize)
{
    QRect avail(0, 0, 1600, 1000);
    if (const QScreen *s = screen() ? screen() : QGuiApplication::primaryScreen())
        avail = s->availableGeometry();
    const int titleH = m_titleBar && m_titleBar->parentWidget()
        ? m_titleBar->parentWidget()->sizeHint().height() : 36;
    const int w = qBound(480, imageSize.width() * 2,  int(avail.width()  * 0.8));
    const int h = qBound(480, imageSize.height() * 2, int(avail.height() * 0.8)) + titleH;
    // resize() keeps the client area's corner where it is; the frame is then brought inside
    // the screen. (This used to build a rectangle from pos(), the FRAME's corner, hand it to
    // setGeometry(), which takes the CLIENT area, and clamp the client area to the top of the
    // screen: a window that started less than a title bar below the top edge lost its title
    // bar above the screen, and with it the close button.) Not shown yet: showEvent() does it.
    resize(w, h);
    keepFrameOnScreen();
}

// setGeometry() and resize() work on the client area, but the native title bar (caption
// with minimise / maximise / close) sits above it, in the frame. Move the whole FRAME back
// inside the usable area of the screen it is on, shrinking the window if it is bigger than
// the area, so the close button can always be reached. A saved position from a monitor that
// is gone, or from a taller screen, is handled the same way.
void ImageViewerDialog::keepFrameOnScreen()
{
    if (!isVisible() || isMaximized() || isFullScreen())
        return;
    const QScreen *s = QGuiApplication::screenAt(frameGeometry().center());
    if (!s) s = screen();
    if (!s) s = QGuiApplication::primaryScreen();
    if (!s)
        return;
    const QRect avail = s->availableGeometry();
    QRect fr = frameGeometry();
    if (fr.width() > avail.width() || fr.height() > avail.height()) {
        const QSize chrome = fr.size() - size();
        resize(qMax(1, qMin(fr.width(),  avail.width())  - chrome.width()),
               qMax(1, qMin(fr.height(), avail.height()) - chrome.height()));
        fr = frameGeometry();
    }
    const QPoint p(qBound(avail.left(), fr.left(), avail.right()  - fr.width()  + 1),
                   qBound(avail.top(),  fr.top(),  avail.bottom() - fr.height() + 1));
    if (p != fr.topLeft())
        move(p);             // move() takes the frame's corner
}

void ImageViewerDialog::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    // The frame is only known once the native window exists, and a platform that places the
    // window itself does so around this event: look again once the event loop is back.
    QTimer::singleShot(0, this, [this]() { keepFrameOnScreen(); });
}

void ImageViewerDialog::applyPixmap(const QImage &img)
{
    m_currentImage = img;
    m_scene->clear();
    m_item = m_scene->addPixmap(QPixmap::fromImage(img));
    m_scene->setSceneRect(m_item->boundingRect());
    fitToWindow();
    m_at100 = false;
}

void ImageViewerDialog::fitToWindow()
{
    if (!m_item) return;
    m_view->resetTransform();
    m_view->fitInView(m_item, Qt::KeepAspectRatio);
}

void ImageViewerDialog::actualSize()
{
    if (!m_item) return;
    m_view->resetTransform();
}

void ImageViewerDialog::zoomByStep(bool zoomIn)
{
    const qreal s = zoomIn ? 1.15 : (1.0 / 1.15);
    m_view->scale(s, s);
}

void ImageViewerDialog::setImage(int fileId, const QString &fileName, const QString &mime,
                                 const QImage &placeholder)
{
    clearAlbum();   // one picture: nothing to step through
    loadImage(fileId, fileName, mime, placeholder);
}

void ImageViewerDialog::setAlbum(const QVector<talq::album::MediaItem> &items, int startPos,
                                 const std::function<QImage(int)> &placeholderFor)
{
    if (items.isEmpty())
        return;
    m_album = items;
    m_placeholderFor = placeholderFor;
    // A position, not a file id: the same file can be in one album twice.
    showAlbumItem(qBound(0, startPos, int(items.size()) - 1));
}

void ImageViewerDialog::showAlbumItem(int pos)
{
    if (pos < 0 || pos >= m_album.size())
        return;
    m_albumPos = pos;
    const talq::album::MediaItem item = m_album.at(pos);
    const QImage placeholder = m_placeholderFor ? m_placeholderFor(item.fileId) : QImage();
    // With no thumbnail to show, the picture stepped away from would stay up under
    // this one's name until the full size arrives.
    if (placeholder.isNull()) {
        m_scene->clear();
        m_item = nullptr;
        m_currentImage = QImage();
    }
    updateAlbumNav();
    loadImage(item.fileId, item.fileName, item.mime, placeholder);
}

// No wrap-around: the ends of the album are where it ends.
void ImageViewerDialog::stepAlbum(int delta)
{
    if (m_album.size() < 2 || m_albumPos < 0)
        return;
    const int pos = m_albumPos + delta;
    if (pos >= 0 && pos < m_album.size())
        showAlbumItem(pos);
}

void ImageViewerDialog::clearAlbum()
{
    m_album.clear();
    m_albumPos = -1;
    m_placeholderFor = nullptr;
    updateAlbumNav();
}

void ImageViewerDialog::updateAlbumNav()
{
    const bool on = m_album.size() > 1 && m_albumPos >= 0;
    // Left/Right step only in an album: on a single picture they still pan it when zoomed in.
    if (m_prevKey) m_prevKey->setEnabled(on);
    if (m_nextKey) m_nextKey->setEnabled(on);
    if (m_prevBtn) m_prevBtn->setVisible(on && m_albumPos > 0);
    if (m_nextBtn) m_nextBtn->setVisible(on && m_albumPos < m_album.size() - 1);
    positionAlbumNav();
}

// An arrow at each side of the picture, half way down.
void ImageViewerDialog::positionAlbumNav()
{
    if (!m_prevBtn || !m_nextBtn || !m_view)
        return;
    const QRect v = m_view->geometry();
    const int y = v.top() + (v.height() - m_prevBtn->height()) / 2;
    m_prevBtn->move(v.left() + 12, y);
    m_nextBtn->move(v.left() + v.width() - 12 - m_nextBtn->width(), y);
    m_prevBtn->raise();
    m_nextBtn->raise();
}

QString ImageViewerDialog::titleText() const
{
    if (m_album.size() > 1 && m_albumPos >= 0)
        return m_currentFileName + QStringLiteral("   \u00B7   ")
            + tr("%1 of %2").arg(m_albumPos + 1).arg(m_album.size());
    return m_currentFileName;
}

void ImageViewerDialog::loadImage(int fileId, const QString &fileName, const QString &mime,
                                  const QImage &placeholder)
{
    // A photo replaces a picture: drop any picture still on its way, and take the
    // photo-sized window back (a picture's own window size is never saved).
    ++m_pictureSeq;
    if (m_showingPicture) {
        m_showingPicture = false;
        restoreSavedGeometry();
    }
    m_currentFileId = fileId;
    m_currentFileName = fileName;
    m_currentMime = mime;
    // Name the OS window (taskbar / alt-tab) after the file, not a generic
    // "Image viewer", and bring it to the front — clicking an image while
    // the viewer is already open (e.g. behind the call window) must surface
    // it, not leave it stranded under another window.
    setWindowTitle(fileName.isEmpty() ? tr("Image viewer") : fileName);
    raise();
    activateWindow();
    if (!placeholder.isNull()) applyPixmap(placeholder);

    if (m_api) {
        // Size the fetch to the available screen so we don't pull 4K for a
        // viewer that might only be 1080px wide.
        int maxDim = 2048;
        if (auto *s = screen())
            maxDim = qMax(s->availableSize().width(), s->availableSize().height());
        // Loading feedback: the full-res fetch can take a while on slow
        // links, during which only the upscaled thumbnail shows. Make that
        // explicit instead of looking like a "stuck on thumbnail" bug.
        m_titleBar->setText(titleText() + QStringLiteral("   ·   ") + tr("Loading full image…"));
        m_api->fetchFileImage(fileId, maxDim, this,
            [this, fileId](const QImage &img, const QString &err) {
            if (fileId != m_currentFileId) return; // user navigated away
            if (!img.isNull()) {
                applyPixmap(img);
                m_titleBar->setText(titleText());
            } else {
                m_titleBar->setText(titleText() + QStringLiteral("   ·   ")
                    + (err.isEmpty() ? tr("Couldn't load full image") : err));
            }
        });
    } else {
        m_titleBar->setText(titleText());
    }
}

void ImageViewerDialog::showPicture(const QString &title, const QString &path)
{
    clearAlbum();   // a person's or a group's picture is never part of an album
    const int seq = ++m_pictureSeq;
    const bool wasHidden = !isVisible();
    // A second request while the first is still loading must not take the "may still be
    // sized for a picture" state away: only a window that was NOT on screen sets it.
    if (wasHidden)
        m_pictureFresh = true;
    // The user may have resized the window for a photo; leaving photo mode would otherwise
    // lose that, because a picture's own window is never saved.
    if (!wasHidden && !m_showingPicture)
        rememberPhotoGeometry();
    m_showingPicture = true;
    // Until the picture's real size is known, open at a picture-sized window rather than the
    // photo-sized one (80% of the screen, black, with a caption in the corner).
    if (wasHidden)
        resizeForPicture(QSize(320, 320));
    // No file behind it: Copy and Save use what is on screen, which is all there is.
    m_currentFileId = 0;
    m_currentFileName = talq::avatarpaths::fileNameFor(title);
    m_currentMime.clear();
    m_scene->clear();
    m_item = nullptr;
    m_currentImage = QImage();
    setWindowTitle(title.isEmpty() ? tr("Picture") : title);
    raise();
    activateWindow();

    if (!m_api || path.isEmpty()) {
        m_titleBar->setText(title + QStringLiteral("   ·   ") + tr("Couldn't load the picture"));
        return;
    }
    m_titleBar->setText(title + QStringLiteral("   ·   ") + tr("Loading…"));

    // With a timeout: a stalled download errors out instead of leaving "Loading…" for ever.
    QNetworkReply *reply = m_api->getAbsoluteUrl(path, talq::avatarfetch::kTransferTimeoutMs);
    // The reply belongs to the long-lived network manager: without this it would survive the
    // viewer (closed with the info dialog it is a child of), buffer its whole body and never
    // be deleted. This deletes it when it finishes and aborts it if the viewer dies first.
    ApiClient::bindReplyLifetime(reply, this);
    connect(reply, &QNetworkReply::finished, this, [this, reply, seq, title]() {
        reply->deleteLater();
        if (seq != m_pictureSeq)
            return;                         // another picture, a photo, or a close came first
        QImage img;
        if (reply->error() == QNetworkReply::NoError)
            img = decodePicture(reply->readAll());
        if (!img.isNull()) {
            sizeForPicture(img.size());
            applyPixmap(img);
            m_titleBar->setText(title);
        } else {
            m_titleBar->setText(title + QStringLiteral("   ·   ") + tr("Couldn't load the picture"));
        }
    });
}

void ImageViewerDialog::copyImage()
{
    // The ORIGINAL, through the same route as the chat's "Copy image". What is
    // on screen is /core/preview's re-render capped to the screen, and until
    // that arrives the chat's thumbnail (at most 800x600) enlarged to fit; Copy
    // used to take whichever of the two the viewer held, at its own size.
    if (m_clipboard && m_currentFileId > 0) {
        showToast(tr("Copying image…"));
        const QPointer<ImageViewerDialog> self(this);
        const int fileId = m_currentFileId;
        m_clipboard->copy(fileId, m_currentMime, [self, fileId](bool ok) {
            if (!self) return;
            const QString text = ok ? tr("Image copied") : tr("Couldn't copy the image");
            // Copy-then-Esc is the natural way to go and paste, and the copy is
            // still running then: the result belongs wherever the user now is.
            if (self->isVisible() && self->m_currentFileId == fileId)
                self->showToast(text);
            else
                emit self->copyAnnouncement(text);
        });
        return;
    }

    // No fileId: nothing to fetch, so the on-screen render is genuinely all
    // there is. Copy it rather than refusing.
    if (m_currentImage.isNull()) return;
    QApplication::clipboard()->setImage(m_currentImage);
    showToast(tr("Copied to clipboard"));
}

void ImageViewerDialog::showToast(const QString &text)
{
    if (!m_toast) return;
    m_toast->setText(text);
    m_toast->adjustSize();
    positionToast();
    m_toast->show();
    m_toast->raise();
    if (m_toastHideTimer) m_toastHideTimer->start();
}

void ImageViewerDialog::positionToast()
{
    if (!m_toast) return;
    const QSize hint = m_toast->sizeHint();
    // Bottom-centered: feels native (matches OS-level toast positioning)
    // and stays out of the title-bar / menu region.
    const int x = (width() - hint.width()) / 2;
    const int y = height() - hint.height() - 40;
    m_toast->setGeometry(x, y, hint.width(), hint.height());
}

void ImageViewerDialog::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    if (m_toast && m_toast->isVisible()) positionToast();
    positionAlbumNav();
}

void ImageViewerDialog::contextMenuEvent(QContextMenuEvent *event)
{
    // Right-click anywhere over the viewer pops the same menu as the ⋯
    // button — that's the discoverability path most users reach for first.
    QMenu menu(this);
    menu.addAction(tr("Copy image"), QKeySequence(QKeySequence::Copy),
                   this, &ImageViewerDialog::copyImage);
    menu.addAction(tr("Save as…"), QKeySequence(QKeySequence::Save),
                   this, &ImageViewerDialog::saveAs);
    menu.exec(event->globalPos());
}

void ImageViewerDialog::saveAs()
{
    if (m_currentImage.isNull()) return;

    QString defaultName = m_currentFileName.isEmpty()
        ? QStringLiteral("image.png") : m_currentFileName;
    if (QFileInfo(defaultName).suffix().isEmpty())
        defaultName += QStringLiteral(".png");

    // The filter follows the file's OWN type. It used to be a fixed
    // "Images (*.png *.jpg *.jpeg *.bmp)", which quietly proposed saving a
    // .gif, .webp, .heic or .svg under an extension it is not -- and since
    // QImage::save picks its writer from the extension, agreeing to that
    // silently transcoded the picture.
    const QString suffix = QFileInfo(defaultName).suffix().toLower();
    const QString filter = suffix.isEmpty()
        ? tr("All files (*)")
        : tr("%1 file (*.%2);;All files (*)").arg(suffix.toUpper(), suffix);

    QString path = QFileDialog::getSaveFileName(
        this, tr("Save image"), defaultName, filter);
    if (path.isEmpty()) return;

    // Ask for the ORIGINAL bytes when we know which file this is. What is on
    // screen is a server-side preview render capped to the screen's largest
    // edge (see setImage -> fetchFileImage), so saving it wrote a downscaled
    // re-encode of a photo the user believed they were saving intact.
    if (m_currentFileId > 0) {
        emit saveOriginalRequested(m_currentFileId, m_currentFileName, path);
        return;
    }

    // No fileId: nothing to fetch, so the on-screen render is genuinely all
    // there is. Save it rather than refusing.
    if (!m_currentImage.save(path)) {
        QMessageBox::warning(this, tr("Save failed"),
            tr("Could not save image to:\n%1").arg(path));
    }
}

void ImageViewerDialog::keyPressEvent(QKeyEvent *event)
{
    if (event->modifiers() & Qt::ControlModifier) {
        switch (event->key()) {
        // A held Ctrl+C repeats ~30 times a second, and each copy fetches the
        // whole original; one press is one copy.
        case Qt::Key_C: if (!event->isAutoRepeat()) copyImage(); return;
        case Qt::Key_S: saveAs();    return;
        default: break;
        }
    }
    switch (event->key()) {
    case Qt::Key_Escape: close(); return;
    case Qt::Key_Plus:
    case Qt::Key_Equal:  zoomByStep(true);  return;
    case Qt::Key_Minus:  zoomByStep(false); return;
    case Qt::Key_0:      fitToWindow(); m_at100 = false; return;
    case Qt::Key_1:      actualSize(); m_at100 = true;   return;
    }
    QWidget::keyPressEvent(event);
}

void ImageViewerDialog::mouseMoveEvent(QMouseEvent *event)
{
    // Reveal the title bar on movement, then auto-hide it after a short idle so
    // it doesn't sit over the image. The hide timer is created lazily and kept
    // as a named child (no extra header member) and restarted on every move.
    m_titleBar->show();
    auto *hideTimer = findChild<QTimer *>(QStringLiteral("titleBarHideTimer"),
                                          Qt::FindDirectChildrenOnly);
    if (!hideTimer) {
        hideTimer = new QTimer(this);
        hideTimer->setObjectName(QStringLiteral("titleBarHideTimer"));
        hideTimer->setSingleShot(true);
        hideTimer->setInterval(2000);
        connect(hideTimer, &QTimer::timeout, this, [this]() {
            if (m_titleBar) m_titleBar->hide();
        });
    }
    hideTimer->start();
    QWidget::mouseMoveEvent(event);
}

void ImageViewerDialog::closeEvent(QCloseEvent *event)
{
    ++m_pictureSeq;                         // a picture still on its way is no longer wanted
    // A picture's window is sized for the picture; the geometry saved here is the
    // one the user chose for photos.
    if (!m_showingPicture)
        rememberPhotoGeometry();
    // Closing only hid the dialog, so the last full-resolution image (capped
    // to the largest screen edge — tens of MB on a 4K display) and the scene
    // pixmap stayed resident until the next image replaced them.
    m_scene->clear();
    m_item = nullptr;
    m_currentImage = QImage();
    QWidget::closeEvent(event);
}

bool ImageViewerDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_view->viewport()) {
        if (event->type() == QEvent::Wheel) {
            auto *w = static_cast<QWheelEvent*>(event);
            if (w->modifiers() & Qt::ControlModifier) {
                zoomByStep(w->angleDelta().y() > 0);
                return true;
            }
        } else if (event->type() == QEvent::MouseButtonDblClick) {
            if (m_at100) { fitToWindow(); m_at100 = false; }
            else         { actualSize();  m_at100 = true;  }
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}
