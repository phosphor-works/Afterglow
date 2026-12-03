// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "SessionEnd.h"

#include <QCoreApplication>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVariant>
#include <QLoggingCategory>

#include <utility>

Q_LOGGING_CATEGORY(lcSessionEnd, "afterglow.restore", QtInfoMsg)

namespace Afterglow {

namespace {

const QString Portal = QStringLiteral("org.freedesktop.portal.Desktop");
const QString PortalPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString Inhibit = QStringLiteral("org.freedesktop.portal.Inhibit");
const QString Request = QStringLiteral("org.freedesktop.portal.Request");
const QString Session = QStringLiteral("org.freedesktop.portal.Session");

/// The session states of StateChanged ("session-state"), version 3.
enum : uint {
    Running = 1,
    QueryEnd = 2,
    Ending = 3,
};
/// Inhibit's flag of a logout.
constexpr uint InhibitLogout = 1;

} // namespace

SessionEndWatch::SessionEndWatch(QDBusConnection bus, QObject* parent)
    : QObject(parent)
    , m_bus(std::move(bus))
{
}

SessionEndWatch::~SessionEndWatch()
{
    saved();
    if (monitoring())
        m_bus.call(QDBusMessage::createMethodCall(Portal, m_session, Session, QStringLiteral("Close")), QDBus::NoBlock);
}

QString SessionEndWatch::requestPath(const QString& token) const
{
    // The sender part is the unique name without its ':', with '_' for '.'.
    QString sender = m_bus.baseService().mid(1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    return PortalPath + QStringLiteral("/request/") + sender + QLatin1Char('/') + token;
}

void SessionEndWatch::fail(const QString& why)
{
    if (std::exchange(m_failed, true))
        return;
    m_session.clear();
    qCInfo(lcSessionEnd) << "no session monitor:" << why;
    Q_EMIT monitorFailed(why);
}

void SessionEndWatch::start()
{
    if (!m_bus.isConnected())
        return fail(QStringLiteral("no session bus"));
    const QString pid = QString::number(QCoreApplication::applicationPid());
    const QString token = QStringLiteral("afterglow_monitor_") + pid + QLatin1Char('_') + QString::number(++m_tokens);
    // The Response first: the portal can send it before the call returns.
    m_bus.connect(Portal, requestPath(token), Request, QStringLiteral("Response"), this,
                  SLOT(created(uint, QVariantMap)));
    QDBusMessage call = QDBusMessage::createMethodCall(Portal, PortalPath, Inhibit, QStringLiteral("CreateMonitor"));
    call << QString()
         << QVariantMap{{QStringLiteral("handle_token"), token},
                        {QStringLiteral("session_handle_token"), QStringLiteral("afterglow_") + pid}};
    auto* watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher* done) {
        done->deleteLater();
        const QDBusPendingReply<QDBusObjectPath> reply = *done;
        if (reply.isError())
            fail(QStringLiteral("the Inhibit portal refused a monitor: %1").arg(reply.error().message()));
    });
}

void SessionEndWatch::created(uint response, const QVariantMap& results)
{
    if (m_failed || monitoring())
        return;
    if (response != 0)
        return fail(QStringLiteral("the Inhibit portal ended the monitor's request (%1)").arg(response));
    // A string, not an object path: the portal sends it so (see its spec).
    m_session = results.value(QStringLiteral("session_handle")).toString();
    if (m_session.isEmpty())
        return fail(QStringLiteral("the Inhibit portal gave no session"));
    m_bus.connect(Portal, PortalPath, Inhibit, QStringLiteral("StateChanged"), this,
                  SLOT(stateChanged(QDBusObjectPath, QVariantMap)));
    m_bus.connect(Portal, m_session, Session, QStringLiteral("Closed"), this, SLOT(sessionClosed()));
    // QtDBus sends the match rules of these signals without waiting for the
    // bus: a StateChanged that the portal sends before the bus has them is
    // lost. The bus answers its calls in order, so its answer to the next
    // call says that the rules are in.
    auto* watcher =
        new QDBusPendingCallWatcher(m_bus.asyncCall(QDBusMessage::createMethodCall(
                                        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
                                        QStringLiteral("org.freedesktop.DBus"), QStringLiteral("GetId"))),
                                    this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher* done) {
        done->deleteLater();
        if (!m_failed && monitoring())
            Q_EMIT monitorReady();
    });
}

void SessionEndWatch::sessionClosed()
{
    fail(QStringLiteral("the Inhibit portal closed the monitor"));
}

void SessionEndWatch::stateChanged(const QDBusObjectPath& session, const QVariantMap& state)
{
    if (!monitoring() || session.path() != m_session)
        return;
    // A portal older than version 3 sends no session state.
    const uint current = state.value(QStringLiteral("session-state"), 0u).toUInt();
    if (current == QueryEnd && !m_ending) {
        m_ending = true;
        // The inhibit first, then the answer: the session waits for the save,
        // and the portal hears within its second.
        const QString token = QStringLiteral("afterglow_inhibit_") + QString::number(QCoreApplication::applicationPid())
            + QLatin1Char('_') + QString::number(++m_tokens);
        m_inhibit = requestPath(token);
        QDBusMessage inhibit = QDBusMessage::createMethodCall(Portal, PortalPath, Inhibit, QStringLiteral("Inhibit"));
        inhibit << QString() << InhibitLogout
                << QVariantMap{{QStringLiteral("handle_token"), token},
                               {QStringLiteral("reason"), tr("Afterglow saves its windows")}};
        m_bus.asyncCall(inhibit);
        QDBusMessage answer =
            QDBusMessage::createMethodCall(Portal, PortalPath, Inhibit, QStringLiteral("QueryEndResponse"));
        answer << QVariant::fromValue(QDBusObjectPath(m_session));
        m_bus.asyncCall(answer);
        Q_EMIT sessionEnding();
    } else if (current == Running && m_ending) {
        m_ending = false;
        saved();
        Q_EMIT endCancelled();
    }
}

void SessionEndWatch::saved()
{
    if (m_inhibit.isEmpty())
        return;
    m_bus.call(QDBusMessage::createMethodCall(Portal, std::exchange(m_inhibit, {}), Request, QStringLiteral("Close")),
               QDBus::NoBlock);
}

} // namespace Afterglow
