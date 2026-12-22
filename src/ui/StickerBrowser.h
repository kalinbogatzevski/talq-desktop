#pragma once

#include <QDialog>

class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;

// All stickers in one window: the sets at the left (one's own, the server's, the public collection), every sticker of the
// chosen set at the right, a search over them, and a large look at one before it is sent.
class StickerBrowser : public QDialog
{
    Q_OBJECT
public:
    explicit StickerBrowser(QWidget *parent = nullptr);
    void start();                                // shows it, and asks for new sets

signals:
    void picked(const QString &key);

public slots:
    void reject() override;                      // Esc: first the large sticker, then the window
    void leave();                                // shuts it, whatever it shows

protected:
    void resizeEvent(QResizeEvent *) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void rebuild();
    void rebuildList();
    void rebuildStickers();
    void look(const QString &key);               // large; "" = back

    QLineEdit *m_search;
    QScrollArea *m_list, *m_stickers;
    QLabel *m_title, *m_by;
    QPushButton *m_action;
    QWidget *m_veil = nullptr;
    QString m_current;                           // the set's id
    int m_columns = 0;
};
