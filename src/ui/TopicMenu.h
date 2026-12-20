#pragma once

// The right-click menu of a topic, one for every place that lists topics (the bar's chips and the
// topic list). A real topic: notifications, rename, hide, delete. General: the topics you follow
// anywhere, and the hidden ones back.

#include "models/ThreadListModel.h"

#include <QAction>
#include <QCoreApplication>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <functional>

namespace talq {

inline void showTopicMenu(QWidget *parent, ThreadListModel *model, int threadId, const QString &title,
                          bool threadsCapable, const QPoint &globalPos,
                          const std::function<void()> &followedTopics)
{
    if (!model) return;
    const auto tr = [](const char *text, int n = -1) {
        return QCoreApplication::translate("TopicTabBar", text, nullptr, n);
    };
    QPointer<ThreadListModel> guard(model);
    QPointer<QWidget> owner(parent);
    QMenu menu(parent);

    if (threadId <= 0) {
        QAction *followed = threadsCapable ? menu.addAction(tr("Topics you follow…")) : nullptr;
        const int n = model->hiddenTopicCount();
        QAction *unhide = n > 0 ? menu.addAction((n == 1 ? tr("Show 1 hidden topic") : tr("Show %1 hidden topics").arg(n))) : nullptr;
        if (!followed && !unhide) return;
        QAction *chosen = menu.exec(globalPos);
        if (chosen && chosen == followed)               followedTopics();
        else if (chosen && chosen == unhide && guard)   guard->unhideAllTopics();
        return;
    }

    // Per-topic notifications. Muting ONE topic is the thing that keeps a busy conversation
    // readable -- muting the whole room is too blunt, and following everything is why people stop
    // reading. Needs `threads`; on an older server the submenu is simply absent.
    QMenu *notif = nullptr;
    QAction *rename = nullptr;
    if (threadsCapable) {
        notif = menu.addMenu(tr("Notifications"));
        const int cur = model->notificationLevelForThread(threadId);
        const struct { int v; const char *label; } levels[] = {
            {0, QT_TRANSLATE_NOOP("TopicTabBar", "Default")},
            {1, QT_TRANSLATE_NOOP("TopicTabBar", "All messages")},
            {2, QT_TRANSLATE_NOOP("TopicTabBar", "Mentions only")},
            {3, QT_TRANSLATE_NOOP("TopicTabBar", "Never")},
        };
        for (const auto &l : levels) {
            QAction *a = notif->addAction(tr(l.label));
            a->setCheckable(true);
            a->setChecked(cur == l.v);
            a->setData(l.v);
        }
        menu.addSeparator();
        rename = menu.addAction(tr("Rename topic…"));
    }
    QAction *hide = menu.addAction(tr("Hide topic"));
    QAction *del  = menu.addAction(tr("Delete topic"));

    QAction *chosen = menu.exec(globalPos);
    if (!chosen || !guard || !owner) return;
    if (notif && chosen->parent() == notif) {
        guard->setThreadNotificationLevel(threadId, chosen->data().toInt());
    } else if (chosen == rename) {
        QInputDialog ask(owner->window());
        ask.setWindowTitle(tr("Rename topic"));
        ask.setLabelText(tr("New name, for everyone in this chat. Start it with an emoji to give the topic an icon."));
        ask.setTextValue(title);
        ask.setOkButtonText(tr("Rename"));
        // The app sheet's own button looks; a bare dialog button has none.
        const auto buttons = ask.findChildren<QPushButton *>();
        for (QPushButton *b : buttons)
            b->setProperty("variant", b->text() == ask.okButtonText() ? "primary" : "default");
        const bool ok = ask.exec() == QDialog::Accepted;
        const QString wanted = ask.textValue().trimmed();
        if (ok && guard && !wanted.isEmpty() && wanted != title)
            guard->renameTopic(threadId, wanted);
    } else if (chosen == hide) {
        guard->hideTopic(threadId);
    } else if (chosen == del) {
        QMessageBox box(QMessageBox::Warning, tr("Delete topic"),
            tr("Delete the topic “%1”?\n\nNextcloud Talk has no "
               "topic-delete, so this removes the topic's messages where "
               "the server allows — your own (within the edit window) and "
               "others' only if you moderate this conversation. Anything "
               "it can't delete is left, and the topic is then hidden from "
               "your view. This can't be undone.").arg(title),
            QMessageBox::Yes | QMessageBox::No, owner);
        box.setTextFormat(Qt::PlainText);
        box.setDefaultButton(QMessageBox::No);
        if (box.exec() == QMessageBox::Yes && guard)
            guard->deleteTopic(threadId);
    }
}

} // namespace talq
