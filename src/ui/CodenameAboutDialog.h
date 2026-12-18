#pragma once
#include <QDialog>

class PainterTheme;

// "About this release": the start-up splash picture, the release's codename with the story
// behind it set out to be read, and links to the credits, the source, the licence and the
// project's sites. Opened from the codename pill on the home screen.
class CodenameAboutDialog : public QDialog
{
    Q_OBJECT
public:
    CodenameAboutDialog(const PainterTheme &theme, QWidget *parent = nullptr);
};

// The codename blurb without its "Codename "X" — " lead: the story alone (whole when the
// lead is not there).
QString codenameStory(const QString &blurb);
