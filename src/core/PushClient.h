#pragma once

#include <QObject>
#include <QWebSocket>
#include <QTimer>
#include "core/ApiClient.h"

/**
 * WebSocket client for Nextcloud Notify Push.
 *
 * Connects to wss://server/push/ws, authenticates with a pre-auth token,
 * and receives real-time push events (new messages, notifications).
 * On receiving a "notify_notification" event, emits pushReceived() so the
 * app can refresh the conversation list.
 */
class PushClient : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool connected READ isConnected NOTIFY connectedChanged)

public:
    explicit PushClient(ApiClient *api, QObject *parent = nullptr);

    void start();
    void stop();
    bool isConnected() const { return m_connected; }

    // Whether the SERVER offers notify_push at all. Empty until the endpoint
    // has been worked out, which is what distinguishes "this deployment has no
    // push service" from "push is configured and refusing to connect".
    bool isConfigured() const { return !m_pushEndpoint.isEmpty(); }

signals:
    void connectedChanged();
    void pushReceived(const QString &type);  // "notify_notification", "notify_file", etc.

private:
    void authenticate();
    void onConnected();
    void onDisconnected();
    void onTextMessageReceived(const QString &message);
    void reconnect();
    // The way in to the server changed (#185): the socket rides the entry the app
    // has left, so it connects again through the new one.
    void onActiveEntryChanged();

    ApiClient *m_api;
    QWebSocket m_ws;
    QTimer m_reconnectTimer;
    // Application-level keepalive. notify_push sends nothing while idle, so a
    // sleeping laptop or an idle NAT/proxy can silently drop the TCP socket
    // without Qt ever firing disconnected() — the socket goes "zombie" and we
    // stop receiving push events (no conversation-list refresh) until a manual
    // restart. A periodic ping forces traffic so the dead connection surfaces
    // as an error → disconnected() → reconnect(). Mirrors SignalingClient.
    QTimer m_keepAliveTimer;
    QString m_pushEndpoint;
    bool m_connected = false;
    bool m_authenticated = false;
    bool m_stopped = false;
    int m_reconnectDelay = 2000;
    static constexpr int MAX_RECONNECT_DELAY = 60000;
};
