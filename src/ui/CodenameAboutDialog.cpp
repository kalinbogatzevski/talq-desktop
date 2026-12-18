#include "ui/CodenameAboutDialog.h"

#include "core/Organisation.h"
#include "core/Version.h"
#include "painter/PainterTheme.h"
#include "ui/CodenameBlurb.h"
#include "ui/SplashArt.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QPainter>
#include <QTimer>
#include <QDialogButtonBox>
#include <QFrame>
#include <QLabel>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QVBoxLayout>

#include <cmath>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

// Where the links go. Public pages only: the project's own repository and sites.
constexpr const char *kSourceUrl  = "https://github.com/kalinbogatzevski/talq-desktop";
constexpr const char *kCreditsUrl = "https://github.com/kalinbogatzevski/talq-desktop/blob/main/THIRD-PARTY-NOTICES.md";
constexpr const char *kLicenceUrl = "https://github.com/kalinbogatzevski/talq-desktop/blob/main/LICENSE";
constexpr const char *kChangesUrl = "https://github.com/kalinbogatzevski/talq-desktop/releases";
constexpr const char *kIspcqUrl   = "https://ispcq.com";
constexpr const char *kUniverseUrl = "https://universe.ispcq.com";

// The story reads best at about 65 characters a line.
constexpr int kTextWidth = 460;

QString css(const QColor &c) { return c.name(QColor::HexRgb); }

// The splash with snow falling over it and a few stars twinkling: a quiet moment, not a show.
// Positions come from the time elapsed, so a late repaint lands right and nothing piles up.
// It moves only while the window is shown, and stands still when Windows' "Animation effects"
// are off.
class SplashView : public QWidget
{
public:
    SplashView(const QPixmap &art, QWidget *parent)
        : QWidget(parent), m_art(art)
    {
        setFixedSize(talq::kSplashW, talq::kSplashH);
        bool animate = true;
#ifdef Q_OS_WIN
        BOOL on = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0))
            animate = on != FALSE;
#endif
        if (animate) {
            m_tick.setInterval(33);
            connect(&m_tick, &QTimer::timeout, this, qOverload<>(&QWidget::update));
        }
        m_clock.start();
    }

protected:
    void showEvent(QShowEvent *) override { if (m_tick.interval() > 0) m_tick.start(); }
    void hideEvent(QHideEvent *) override { m_tick.stop(); }

    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.drawPixmap(0, 0, m_art);
        if (!m_tick.isActive())
            return;
        const double t = m_clock.elapsed() / 1000.0;
        const double w = width(), h = height();
        p.setPen(Qt::NoPen);
        // Snow: each flake has its own speed, size and sway, from a fixed pseudo-random seed.
        for (int i = 0; i < kFlakes; ++i) {
            const double r1 = frac(std::sin(i * 12.9898) * 43758.5453);
            const double r2 = frac(std::sin(i * 78.233) * 12345.678);
            const double speed = 10.0 + r2 * 22.0;                  // px a second
            const double size = 0.8 + r1 * 1.8;
            const double y = std::fmod(r2 * h + t * speed, h + 8.0) - 4.0;
            const double x = std::fmod(r1 * w + 9.0 * std::sin(t * (0.4 + r1) + i), w);
            p.setBrush(QColor(255, 255, 255, int(110 + 110 * r1)));
            p.drawEllipse(QPointF(x < 0 ? x + w : x, y), size, size);
        }
        // Stars: a few points near the edges that brighten and fade, away from the logo.
        for (int i = 0; i < kStars; ++i) {
            const double r1 = frac(std::sin(i * 3.17 + 1.0) * 9171.3);
            const double r2 = frac(std::sin(i * 5.71 + 2.0) * 4513.9);
            const double x = (i % 2 ? 0.82 + 0.16 * r1 : 0.02 + 0.16 * r1) * w;
            const double y = (0.05 + 0.9 * r2) * h;
            const double glow = 0.5 + 0.5 * std::sin(t * (1.1 + r1) + i * 1.7);
            p.setBrush(QColor(255, 214, 140, int(40 + 180 * glow)));
            const double s = 0.8 + 1.4 * glow;
            p.drawEllipse(QPointF(x, y), s, s);
        }
    }

private:
    static double frac(double v) { return v - std::floor(v); }
    static constexpr int kFlakes = 46;
    static constexpr int kStars = 10;
    QPixmap m_art;
    QTimer m_tick;
    QElapsedTimer m_clock;
};

} // namespace

QString codenameStory(const QString &blurb)
{
    // Every blurb starts 'Codename "<name>" — ' (CodenameBlurb.h); the window shows the name
    // as its own heading, so the lead would only repeat it.
    static const QRegularExpression lead(QStringLiteral("^\\s*Codename\\s+\"[^\"]*\"\\s*[\\x{2014}\\-:]+\\s*"));
    QString story = blurb;
    story.remove(lead);
    return story.trimmed();
}

CodenameAboutDialog::CodenameAboutDialog(const PainterTheme &theme, QWidget *parent)
    : QDialog(parent)
{
    const QString name = QString::fromLatin1(talq::codename());
    setWindowTitle(tr("About %1").arg(talq::appDisplayName()));
    setAttribute(Qt::WA_DeleteOnClose);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(28, 24, 28, 18);
    root->setSpacing(0);
    // As tall as its content: the story wraps, and a window sized before that overlapped the parts.
    root->setSizeConstraint(QLayout::SetFixedSize);

    // The splash picture, as at start-up, drawn for this screen's pixel ratio.
    {
        Organisation *org = Organisation::instance();
        const QPixmap logo = org ? org->logo() : QPixmap(QStringLiteral(":/logo.png"));
        const qreal dpr = qMax(1.0, devicePixelRatioF());
        auto *art = new SplashView(talq::splashArt(logo, QStringLiteral("v") + QApplication::applicationVersion(), dpr), this);
        art->setAccessibleName(tr("%1 version %2").arg(talq::appDisplayName(), QApplication::applicationVersion()));
        root->addWidget(art, 0, Qt::AlignHCenter);
    }
    root->addSpacing(22);

    if (!name.isEmpty()) {
        // The name, large, in the release's warm amber (as the pill that opened this).
        auto *title = new QLabel(name, this);
        QFont tf = title->font();
        tf.setPixelSize(26);
        tf.setWeight(QFont::DemiBold);
        title->setFont(tf);
        title->setStyleSheet(QStringLiteral("color:%1;").arg(css(theme.amber)));
        title->setAlignment(Qt::AlignHCenter);
        root->addWidget(title);
        root->addSpacing(4);

        auto *sub = new QLabel(tr("The codename of this release"), this);
        sub->setStyleSheet(QStringLiteral("color:%1;font-size:12px;letter-spacing:1px;").arg(css(theme.textMuted)));
        sub->setAlignment(Qt::AlignHCenter);
        root->addWidget(sub);
        root->addSpacing(16);

        // The story: plain text, wrapped at a reading width, with air between the lines.
        auto *story = new QLabel(this);
        story->setTextFormat(Qt::RichText);
        story->setWordWrap(true);
        story->setFixedWidth(kTextWidth);
        story->setTextInteractionFlags(Qt::TextSelectableByMouse);
        story->setText(QStringLiteral("<p style=\"line-height:150%;\">%1</p>")
                           .arg(codenameStory(codenameBlurb(name)).toHtmlEscaped()));
        story->setStyleSheet(QStringLiteral("color:%1;font-size:14px;").arg(css(theme.textPrimary)));
        root->addWidget(story, 0, Qt::AlignHCenter);
        root->addSpacing(20);
    }

    auto *rule = new QFrame(this);
    rule->setFrameShape(QFrame::HLine);
    rule->setFixedHeight(1);
    rule->setStyleSheet(QStringLiteral("background:%1;border:none;").arg(css(theme.divider)));
    root->addWidget(rule);
    root->addSpacing(12);

    // Links, in two short rows: this app, then the family it belongs to.
    auto link = [&](const char *url, const QString &text) {
        return QStringLiteral("<a href=\"%1\" style=\"color:%2;text-decoration:none;\">%3</a>")
            .arg(QString::fromLatin1(url), css(theme.accent), text.toHtmlEscaped());
    };
    const QString dot = QStringLiteral("&nbsp;&nbsp;·&nbsp;&nbsp;");
    auto addRow = [&](const QStringList &items) {
        auto *row = new QLabel(items.join(dot), this);
        row->setTextFormat(Qt::RichText);
        row->setOpenExternalLinks(true);
        row->setTextInteractionFlags(Qt::TextBrowserInteraction);
        row->setAlignment(Qt::AlignHCenter);
        row->setStyleSheet(QStringLiteral("color:%1;font-size:13px;").arg(css(theme.textMuted)));
        root->addWidget(row);
    };
    addRow({link(kSourceUrl, tr("Open source on GitHub")), link(kChangesUrl, tr("What's new")),
            link(kCreditsUrl, tr("Credits")), link(kLicenceUrl, tr("Licence"))});
    root->addSpacing(14);
    // The family this app belongs to. The ISPCQ Universe shows each product as a world of its
    // own, so this one says which world the reader is standing on.
    {
        auto *world = new QLabel(this);
        world->setTextFormat(Qt::RichText);
        world->setOpenExternalLinks(true);
        world->setTextInteractionFlags(Qt::TextBrowserInteraction);
        world->setAlignment(Qt::AlignHCenter);
        world->setStyleSheet(QStringLiteral("color:%1;font-size:13px;letter-spacing:1px;").arg(css(theme.amber)));
        world->setText(QStringLiteral("\u2726&nbsp;&nbsp;") + tr("%1 is one of the worlds of the %2")
                           .arg(talq::appDisplayName().toHtmlEscaped(), link(kUniverseUrl, tr("ISPCQ Universe")))
                       + QStringLiteral("&nbsp;&nbsp;\u2726"));
        root->addWidget(world);
    }
    root->addSpacing(6);
    addRow({link(kIspcqUrl, QStringLiteral("ispcq.com"))});
    root->addSpacing(16);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    buttons->button(QDialogButtonBox::Close)->setProperty("variant", "default");
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    root->addWidget(buttons);

}
