#pragma once

// The home page: what is on screen while no chat is open. A painted night, a small house, and a line of light
// that comes to it through five planets. The sky on the left holds the greeting and the chats that wait; each
// planet is one thing TalQ stands on (the server, calls, notifications, video, the desk phone or the version).
// A planet that shines is well, one that has gone dark with an amber ring is not, and a click on it says what
// that means and the technical facts behind it.
//
// The scene only draws and reports clicks: MainWindow hands it everything (setPlanets, setWaiting, ...).
// Its colours are the painting's own, the same in every theme: it is always night there.

#include <QHash>
#include <QImage>
#include <QPixmap>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QVector>
#include <QWidget>
#include <functional>

class QFrame;
class QVariantAnimation;

namespace talq {

class SceneButton;

class HomeScene : public QWidget
{
public:
    // In the order they hang on the line, from the left.
    enum Planet { Fifth, Calls, Server, Notifications, Video, PlanetCount };
    enum class State { Well, Trouble, Off, Connecting };   // Off: not in use, and nobody has to do anything
    struct PlanetInfo {
        QString name;
        QString word;      // under the name: "Connected"
        QString meaning;   // what that means for the user, one sentence
        State state = State::Well;
        QVector<QPair<QString, QString>> facts;
        QString help;      // in the details, while it is in trouble
        QString action;    // a button in the details; empty = none
        bool operator==(const PlanetInfo &) const = default;
    };
    struct Waiting {
        QString token, title, preview, time;
        int count = 0;
        bool mention = false;
        bool group = false;   // a rounded square, as everywhere
    };

    explicit HomeScene(QWidget *parent = nullptr);

    void setPlanets(const QVector<PlanetInfo> &planets);   // PlanetCount of them
    // `chats` newest first; `trouble` empty = everything works.
    void setWaiting(const QVector<Waiting> &chats, bool known);
    void setGreeting(const QString &name);
    void setIdentity(const QPixmap &logo, const QString &name, const QString &release);
    void setPicture(const QString &token, const QImage &image);
    void forgetPictures();
    void pictureFailed(const QString &token);     // asked for again after a while

    std::function<void(const QString &token)> onOpenChat;
    std::function<void()> onShowUnread;           // "and 4 more"
    std::function<void(int planet)> onPlanetAction;
    std::function<void()> onAbout;                // the release line
    std::function<void()> onWhatsNew;
    std::function<void()> onFeedback;
    std::function<void()> onStar;
    std::function<void()> onShown;                // on screen again (also with its window): bring it up to date
    std::function<void(const QString &token)> onPictureNeeded;

protected:
    bool event(QEvent *) override;
    void paintEvent(QPaintEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *) override;
    void hideEvent(QHideEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void keyPressEvent(QKeyEvent *) override;

private:
    QPointF at(double x, double y) const;         // a point of the painting, here
    void arrange();
    void renderBackdrop(bool smooth);
    void sendLight();                             // a light runs along the line to the house
    void openDetails(int planet);
    void closeDetails();
    double lineBottom(double x) const;            // where the line crosses x, or the scene's bottom
    void drawPlanet(QPainter &p, int i, bool lit);
    void drawWaiting(QPainter &p, const QRect &r, int i, bool over);
    QString sentence() const;
    QString greeting() const;
    QString lead() const;
    void placeDetails();
    void tell();                                  // the painted words, for a screen reader

    QPixmap m_painting, m_backdrop;
    QPointF m_backdropAt;                         // m_origin when it was painted
    double m_scale = 1;
    QPointF m_origin;
    QTimer m_smooth;

    QVector<PlanetInfo> m_planets;
    QVector<Waiting> m_waiting;
    bool m_waitingKnown = false;
    int m_waitingTotal = -1;
    QString m_name, m_orgName, m_release;
    QPixmap m_logoSource, m_logo;
    QHash<QString, QPixmap> m_pictures;
    QSet<QString> m_asked;

    QVector<SceneButton *> m_planetButtons, m_rowButtons;
    SceneButton *m_more = nullptr, *m_releaseButton = nullptr, *m_newsButton = nullptr,
                *m_feedbackButton = nullptr, *m_starButton = nullptr;
    QRect m_greetingRect, m_leadRect, m_logoRect, m_sentenceRect;
    int m_rows = 0;
    bool m_head = true;                           // the logo has room
    bool m_named = true;                          // the planets' words have room
    bool m_low = false;                           // the chats stand at the foot, under the line of light
    QRect m_ground;                               // see-through, behind the waiting chats and the line over them
    QRectF m_words[PlanetCount];                  // where each planet's two lines stand
    QPointer<QFrame> m_details;
    int m_detailsOf = -1;

    QVector<QPointF> m_line;                      // the line of light, in the painting's pixels
    QVariantAnimation *m_light = nullptr;
    double m_lightAt = -1;
};

} // namespace talq
