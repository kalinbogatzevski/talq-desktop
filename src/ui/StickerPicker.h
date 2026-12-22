#pragma once

#include <QWidget>

class QLabel;
class QScrollArea;
class QTimer;
class StickerPreview;

// The stickers to send: one tab per set, and those used last. A click sends; the mouse resting on one shows it large.
class StickerPicker : public QWidget
{
    Q_OBJECT
public:
    explicit StickerPicker(QWidget *parent = nullptr);
    void refresh();                              // before each showing: the used ones, new sets

signals:
    void picked(const QString &key);
    void browse();                               // the + after the sets

protected:
    void paintEvent(QPaintEvent *) override;
    void hideEvent(QHideEvent *) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void showSet(const QString &id);             // "" = used last
    void showLarge();

    QScrollArea *m_tabScroll;
    QLabel *m_name;
    QScrollArea *m_scroll;
    QString m_current;
    bool m_chosen = false;                       // a tab was shown before: it is shown again
    QTimer *m_rest;                              // the mouse is resting
    QString m_over;                              // on this sticker
    StickerPreview *m_large = nullptr;
};
