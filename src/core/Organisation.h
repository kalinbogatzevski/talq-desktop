#pragma once
// Organisation mode: the organisation this app is used with, applied from an invite code.
// Kept per Windows profile: the keys derived from the code in Credential Manager (never
// the code itself), and the verified envelope, state and any held update under <AppData>/org/.
// Brand files come from the public host or from <server>/talq/brands/v1/ on the
// organisation's own server; only a file that decrypts and verifies is used.

#include <QObject>
#include <QPixmap>
#include <QPointer>
#include <QStringList>
#include <optional>

#include "core/org/BrandFile.h"
#include "core/org/OrgKeys.h"

class QNetworkAccessManager;
class QNetworkReply;
class QTimer;

class Organisation : public QObject
{
    Q_OBJECT

public:
    explicit Organisation(QNetworkAccessManager *nam, QObject *parent = nullptr);
    ~Organisation() override;

    static Organisation *instance();

    // Re-verifies what is stored. No key derivation, so it can run before the splash.
    void loadAtStart();

    bool isActive() const { return m_active.has_value(); }
    const talq::org::BrandPayload *payload() const { return m_active ? &m_active->brand.payload : nullptr; }
    QString displayName() const;   // the organisation's name, or "TalQ"
    QString appTitle() const;      // "<name> TalQ" (or the name when it already says TalQ), else "TalQ"
    QPixmap logo() const;          // the organisation's logo, or the TalQ logo
    QString server() const;        // the organisation's fixed server, "" when none
    QString welcome() const;

    // Code entry: ends with candidateReady() or lookUpFailed(); nothing applies before useCandidate().
    void lookUp(const QString &typedCode, const QString &mirrorServer = QString());
    void cancelLookUp();
    bool isLookingUp() const { return m_lookUpBusy; }
    const talq::org::BrandPayload *candidate() const { return m_candidate ? &m_candidate->brand.payload : nullptr; }
    QPixmap candidateLogo() const;
    bool useCandidate();
    void clear();                  // "Use without an organisation"

    void refreshIfDue();

    // Applies the organisation a branded install left in its handoff record (read only).
    void adoptFromHandoff();

signals:
    void changed();
    void candidateReady();
    void lookUpFailed(const QString &message);

private:
    struct Held { talq::org::OpenedBrand brand; talq::org::DerivedKeys keys; QString sourceUrl; QString etag; };
    enum class Outcome { Ok, NotFound, NotModified, NoConnection, Bad };

    QStringList sourcesFor(const talq::org::DerivedKeys &keys, const QString &mirrorServer) const;
    void fetchAll(const talq::org::DerivedKeys &keys, const QStringList &urls, const QString &etagFor,
                  const QString &etag, bool forRefresh);
    void finishLookUp(Outcome outcome);
    void finishRefresh(Outcome outcome, std::optional<Held> fresh);
    bool store(const Held &held);
    void scheduleNextRefresh();
    QString orgDir() const;
    static QPixmap pixmapOf(const QByteArray &png);

    QNetworkAccessManager *m_nam;
    std::optional<Held> m_active;
    std::optional<Held> m_candidate;
    QPixmap m_activeLogo;
    QString m_lookUpMirror;
    bool m_lookUpBusy = false;
    bool m_refreshBusy = false;
    bool m_autoUse = false;        // the look-up came from the handoff record: use it without asking
    quint64 m_gen = 0;             // supersedes a cancelled or repeated look-up
    QTimer *m_refreshTimer = nullptr;
    qint64 m_nextRefreshAtMs = 0;
    static Organisation *s_instance;
};

namespace talq {
inline QString appDisplayName()
{
    Organisation *o = Organisation::instance();
    return o ? o->appTitle() : QStringLiteral("TalQ");
}
} // namespace talq
