#pragma once

#include <QWidget>

class QAbstractButton;
class QLabel;
class QScrollArea;

// The stickers to send: one tab per set, and those used last. A click sends.
class StickerPicker : public QWidget
{
    Q_OBJECT
public:
    explicit StickerPicker(QWidget *parent = nullptr);
    void refresh();                              // before each showing: the used ones, new sets

signals:
    void picked(const QString &key);

protected:
    void paintEvent(QPaintEvent *) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void showSet(const QString &id);             // "" = used last, "+" = sets to add
    void showOffers();

    QScrollArea *m_tabScroll;
    QAbstractButton *m_add;
    QLabel *m_name;
    QScrollArea *m_scroll;
    QString m_current;
    bool m_chosen = false;                       // a tab was shown before: it is shown again
};
