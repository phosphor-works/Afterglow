// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QObject>
#include <QString>
#include <QVariantMap>

class QDBusMessage;

namespace Afterglow {

/// Hears the end of the desktop session through the session monitor of the
/// Inhibit portal (org.freedesktop.portal.Inhibit.CreateMonitor), for
/// Window.restoreAfterLogout. At "query end" (a logout, a restart or a
/// shutdown that the user asked for), it takes an inhibit of the logout,
/// answers the portal at once, as the portal asks within a second, and
/// emits sessionEnding(). Once the owner saved, saved() lets the logout go
/// on. When the session runs again after a query end, the user cancelled:
/// endCancelled().
class SessionEndWatch : public QObject
{
    Q_OBJECT

public:
    /// The portal of @p bus: the session bus, or a test's own.
    explicit SessionEndWatch(QDBusConnection bus, QObject* parent = nullptr);
    /// Closes the monitor, and lets go of an inhibit that still holds.
    ~SessionEndWatch() override;

    /// Asks the portal for a monitor: monitorReady() or monitorFailed()
    /// follows.
    void start();
    /// The portal made a monitor, and it has not closed.
    bool monitoring() const
    {
        return !m_session.isEmpty();
    }
    /// After sessionEnding(): the save is done, and the inhibit goes.
    void saved();

Q_SIGNALS:
    void monitorReady();
    /// No portal, no Inhibit of version 3, a refusal, or a monitor that the
    /// portal closed: @p why says which.
    void monitorFailed(const QString& why);
    void sessionEnding();
    void endCancelled();

private Q_SLOTS:
    void created(uint response, const QVariantMap& results);
    void stateChanged(const QDBusObjectPath& session, const QVariantMap& state);
    void sessionClosed();

private:
    /// The path of the Request of a call with @p token: the portal makes it
    /// from this connection's unique name, so its Response can be heard
    /// before the call.
    QString requestPath(const QString& token) const;
    void fail(const QString& why);

    QDBusConnection m_bus;
    QString m_session; ///< the monitor's session handle, empty for none
    QString m_inhibit; ///< the Request of the inhibit while the save runs
    bool m_ending = false; ///< a query end came, and no running after it yet
    bool m_failed = false;
    unsigned m_tokens = 0;
};

} // namespace Afterglow
