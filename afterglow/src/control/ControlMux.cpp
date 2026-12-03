// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Control: the sessions of the mux daemon of this computer for scripts
// (afterglow.mux_sessions, mux_new, mux_attach, mux_detach and mux_kill), and
// the subscription to their list that on_mux_changed hears.

#include "Control.h"

#include "../Pane.h"
#include "../TerminalWindow.h"
#include "../config/Settings.h"
#include "../mcp/DaemonLink.h"
#include "../mux/MuxSessions.h"

#include "MuxProtocol.h"

#include <AfterglowProto/Fd.h>

#include <QDir>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonDocument>
#include <QLoggingCategory>

#include <string>
#include <utility>

Q_DECLARE_LOGGING_CATEGORY(lcMux)

namespace Afterglow {

namespace {

namespace Json = AfterglowProto::Json;

/// The refusal of a session name that the daemon would refuse, else empty.
QString badSessionName(const QString& name)
{
    if (AfterglowMux::validSessionName(name.toStdString()))
        return {};
    return QStringLiteral("session name must be %1").arg(QLatin1String(AfterglowMux::SessionNameRule));
}

/// Calls @p fn of the mux target with @p args on the daemon of this
/// computer, which it does not start: empty, else the error, in the
/// daemon's words when it refused the call. @p code: the daemon's code of
/// the refusal, empty for another failure.
QString localMuxCall(const LocalDaemon& daemon, const char* fn, Json::Array args, std::string* code = nullptr)
{
    std::string error;
    AfterglowMux::Reached reached = AfterglowMux::connectAny(daemon.sockets, &error);
    if (!reached.connection)
        return error.empty() ? QStringLiteral("no mux daemon runs") : QString::fromStdString(error);
    AfterglowProto::IpcConnection::Error callError;
    if (reached.connection->call(AfterglowMux::Target, fn, std::move(args), AfterglowMux::CallTimeoutMs, &callError))
        return {};
    if (code)
        *code = callError.code;
    return QString::fromStdString(callFailure(callError, fn));
}

} // namespace

QVariantMap Control::muxSessionMap(const AfterglowMux::SessionInfo& session)
{
    QStringList jobs;
    for (const std::string& job : session.jobs)
        jobs << QString::fromStdString(job);
    return {
        {QStringLiteral("name"), QString::fromStdString(session.name)},
        {QStringLiteral("attached"), session.attached},
        {QStringLiteral("panes"), session.panes},
        {QStringLiteral("jobs"), jobs},
        {QStringLiteral("agent"), session.agent},
        {QStringLiteral("bound"), session.bound},
        {QStringLiteral("blocked"), session.blocked},
        {QStringLiteral("working"), session.working},
        {QStringLiteral("done"), session.done},
        {QStringLiteral("error"), session.error},
        {QStringLiteral("attention_text"), QString::fromStdString(session.attentionText)},
    };
}

void Control::listMuxSessions(MuxReply done)
{
    const LocalDaemon daemon = localDaemon(m_settings.settings());
    struct Listed
    {
        QString error;
        std::vector<AfterglowMux::SessionInfo> sessions;
        bool reached = false;
    };
    const QString unstarted = offThread<Listed>(
        [daemon] {
            Listed out;
            std::string error;
            auto reached = AfterglowMux::connectAny(daemon.sockets, &error);
            // No daemon runs: no sessions.
            if (!reached.connection) {
                out.error = QString::fromStdString(error);
                return out;
            }
            out.reached = true;
            if (auto list = daemonSessions(*reached.connection, &error))
                out.sessions = std::move(*list);
            else
                out.error = QString::fromStdString(error);
            return out;
        },
        [this, sockets = daemon.sockets, done](Listed listed) {
            if (!listed.error.isEmpty())
                return done(listed.error, {});
            QVariantList sessions;
            for (const AfterglowMux::SessionInfo& session : listed.sessions)
                sessions.append(muxSessionMap(session));
            if (listed.reached)
                refreshMuxWatch(sockets);
            done({}, {{QStringLiteral("sessions"), sessions}});
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}

void Control::newMuxSession(const QString& name, const QString& cwd, const QStringList& command, bool agent,
                            bool detach, MuxReply done)
{
    if (!name.isEmpty()) {
        if (const QString refused = badSessionName(name); !refused.isEmpty())
            return done(refused, {});
    }
    QString dir = cwd;
    if (const QString error = localDirectory(dir); !error.isEmpty())
        return done(error, {});
    if (dir.isEmpty())
        dir = QDir::homePath();
    const Settings& current = m_settings.settings();
    const LocalDaemon daemon = localDaemon(current);
    AfterglowMux::SessionOptions options = localSessionOptions(current, dir, command, name);
    options.agent = agent;
    struct Created
    {
        QString error;
        QString name;
        std::uint32_t pane = 0;
    };
    const QString unstarted = offThread<Created>(
        [daemon, options = std::move(options)] {
            Created out;
            out.name = newLocalSession(daemon, options, &out.error, &out.pane);
            return out;
        },
        [this, daemon, detach, done](Created created) {
            if (created.name.isEmpty())
                return done(created.error.isEmpty() ? QStringLiteral("the mux daemon gave no reason") : created.error,
                            {});
            refreshMuxWatch(daemon.sockets);
            // session_pane: the daemon's ID of the first pane, which
            // `afterglow ctl --session` takes. pane_id is a window's.
            QVariantMap data{{QStringLiteral("name"), created.name}, {QStringLiteral("session_pane"), created.pane}};
            if (detach)
                return done({}, data);
            const QString session = created.name;
            const std::uint32_t first = created.pane;
            showMuxSession(
                session,
                [this, daemon, session, first, data, done](const QString& error, TerminalWindow* window,
                                                           bool reused) mutable {
                    if (error.isEmpty()) {
                        data.insert(QStringLiteral("window_id"), window->id());
                        data.insert(QStringLiteral("reused"), reused);
                        if (Pane* pane = first ? window->sessionPane(first) : nullptr)
                            data.insert(QStringLiteral("pane_id"), pane->id());
                        return done({}, data);
                    }
                    // A session that no window shows is no session that the
                    // script asked for: it ends, and the error names it when it
                    // still runs.
                    const QString unkilled = offThread<QString>(
                        [daemon, session] {
                            std::string code;
                            const QString killError = localMuxCall(daemon, AfterglowMux::Fn::KillSession,
                                                                   Json::Array{session.toStdString()}, &code);
                            // It ended before, as one whose program exits at once does.
                            return code == AfterglowMux::Error::NoSuchSession ? QString() : killError;
                        },
                        [error, session, done](const QString& killError) {
                            done(killError.isEmpty() ? error
                                                     : QStringLiteral("%1, and session %2 still runs: %3")
                                                           .arg(error, session, killError),
                                 {});
                        });
                    if (!unkilled.isEmpty())
                        done(QStringLiteral("%1, and session %2 still runs: %3").arg(error, session, unkilled), {});
                });
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}

void Control::showMuxSession(const QString& name, MuxShown done)
{
    if (TerminalWindow* existing = sessionWindow(name)) {
        if (existing->focusedPane())
            focus(existing->focusedPane()->id());
        return done({}, existing, true);
    }
    if (!m_openSessionWindow)
        return done(QStringLiteral("this process cannot open session windows"), nullptr, false);
    // A second show of the session while the first opens its window joins
    // that open (the opener's): the window that it opens is no new one for
    // the second.
    const bool joined = m_muxShowing.contains(name);
    if (!joined)
        m_muxShowing.insert(name);
    m_openSessionWindow(name, {}, [self = QPointer<Control>(this), name, joined, done](const QString& error) {
        // Afterglow quits: the caller hears nothing.
        if (!self)
            return;
        if (!joined)
            self->m_muxShowing.remove(name);
        if (!error.isEmpty())
            return done(error, nullptr, false);
        TerminalWindow* shown = self->sessionWindow(name);
        if (!shown)
            return done(QStringLiteral("no window shows session %1").arg(name), nullptr, false);
        if (shown->focusedPane())
            self->focus(shown->focusedPane()->id());
        done({}, shown, joined);
    });
}

void Control::attachMuxSession(const QString& name, MuxReply done)
{
    if (const QString refused = badSessionName(name); !refused.isEmpty())
        return done(refused, {});
    // The sockets that the window's attach looks up now: the settings can
    // change while it waits for the daemon.
    showMuxSession(name,
                   [this, sockets = localDaemon(m_settings.settings()).sockets, name,
                    done](const QString& error, TerminalWindow* window, bool reused) {
                       if (!error.isEmpty())
                           return done(error, {});
                       // A window that showed the session already made no
                       // call to a daemon.
                       if (!reused)
                           refreshMuxWatch(sockets);
                       done({},
                            {{QStringLiteral("name"), name},
                             {QStringLiteral("window_id"), window->id()},
                             {QStringLiteral("reused"), reused}});
                   });
}

void Control::detachMuxSession(const QString& name, MuxReply done)
{
    if (const QString refused = badSessionName(name); !refused.isEmpty())
        return done(refused, {});
    const LocalDaemon daemon = localDaemon(m_settings.settings());
    const QString unstarted = offThread<QString>(
        [daemon, name = name.toStdString()] {
            return localMuxCall(daemon, AfterglowMux::Fn::Detach, Json::Array{name});
        },
        [this, sockets = daemon.sockets, name, done](const QString& error) {
            if (!error.isEmpty())
                return done(error, {});
            refreshMuxWatch(sockets);
            done({}, {{QStringLiteral("name"), name}});
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}

void Control::renameMuxSession(const QString& name, const QString& newName, MuxReply done)
{
    for (const QString& checked : {name, newName})
        if (const QString refused = badSessionName(checked); !refused.isEmpty())
            return done(refused, {});
    const LocalDaemon daemon = localDaemon(m_settings.settings());
    const QString unstarted = offThread<QString>(
        [daemon, name = name.toStdString(), newName = newName.toStdString()] {
            return localMuxCall(daemon, AfterglowMux::Fn::RenameSession, Json::Array{name, newName});
        },
        [this, sockets = daemon.sockets, newName, done](const QString& error) {
            if (!error.isEmpty())
                return done(error, {});
            refreshMuxWatch(sockets);
            done({}, {{QStringLiteral("name"), newName}});
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}

void Control::killMuxSession(const QString& name, MuxReply done)
{
    if (const QString refused = badSessionName(name); !refused.isEmpty())
        return done(refused, {});
    const LocalDaemon daemon = localDaemon(m_settings.settings());
    const QString unstarted = offThread<QString>(
        [daemon, name = name.toStdString()] {
            return localMuxCall(daemon, AfterglowMux::Fn::KillSession, Json::Array{name});
        },
        [this, sockets = daemon.sockets, name, done](const QString& error) {
            if (!error.isEmpty())
                return done(error, {});
            refreshMuxWatch(sockets);
            done({}, {{QStringLiteral("name"), name}});
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}

bool Control::showsMuxSession(const QString& name) const
{
    return sessionWindow(name) || m_muxShowing.contains(name);
}

void Control::watchMuxSessions(bool wanted)
{
    if (!wanted) {
        m_muxWatchWanted = false;
        // Its answer, and the connect that runs, find it unwanted.
        if (m_muxLink) {
            disconnect(m_muxLink, nullptr, this, nullptr);
            m_muxLink->deleteLater();
        }
        m_muxLink = nullptr;
        if (m_muxSocketWatch) {
            disconnect(m_muxSocketWatch, nullptr, this, nullptr);
            m_muxSocketWatch->deleteLater();
        }
        m_muxSocketWatch = nullptr;
        m_muxWatchRetry.stop();
        m_muxWatchFailures = 0;
        m_muxSessions.clear();
        return;
    }
    m_muxWatchWanted = true;
    refreshMuxWatch(localDaemon(m_settings.settings()).sockets);
}

void Control::refreshMuxWatch(const AfterglowProto::MuxSockets& sockets)
{
    if (!m_muxWatchWanted)
        return;
    // The sockets of the newest call that reached a daemon: a later lookup
    // could find others (a test that looks up its own daemon, and ends).
    m_muxWatchSockets = sockets;
    m_muxWatchFailures = 0;
    followMuxSockets();
    connectMuxWatch();
}

bool Control::muxSocketThere() const
{
    for (const AfterglowProto::MuxSocket& socket : m_muxWatchSockets.candidates) {
        if (QFileInfo::exists(QString::fromStdString(socket.path)))
            return true;
    }
    return false;
}

void Control::followMuxSockets()
{
    if (!m_muxWatchWanted)
        return;
    // The directory of each socket, once a daemon made it, else the
    // directory above it: a daemon that starts makes its socket there.
    QStringList paths;
    for (const AfterglowProto::MuxSocket& socket : m_muxWatchSockets.candidates) {
        const QString directory = QString::fromStdString(socket.directory);
        if (QFileInfo(directory).isDir())
            paths << directory;
        else if (const QString above = QFileInfo(directory).path(); QFileInfo(above).isDir())
            paths << above;
    }
    if (!m_muxSocketWatch) {
        m_muxSocketWatch = new QFileSystemWatcher(this);
        connect(m_muxSocketWatch, &QFileSystemWatcher::directoryChanged, this, [this] {
            if (!m_muxWatchWanted)
                return;
            followMuxSockets();
            // Other programs change the directory above the sockets too:
            // only a socket that is there gets a connect.
            if (!muxSocketThere())
                return;
            m_muxWatchFailures = 0;
            connectMuxWatch();
        });
    }
    const QStringList watched = m_muxSocketWatch->directories();
    for (const QString& path : watched) {
        if (!paths.contains(path))
            m_muxSocketWatch->removePath(path);
    }
    for (const QString& path : std::as_const(paths)) {
        if (!watched.contains(path))
            m_muxSocketWatch->addPath(path);
    }
}

void Control::connectMuxWatch()
{
    if (!m_muxWatchWanted || (m_muxLink && m_muxLink->isOpen()))
        return;
    // One connect at a time. A daemon that came while it ran gets another
    // one after it.
    if (m_muxWatchConnecting) {
        m_muxWatchAgain = true;
        return;
    }
    m_muxWatchConnecting = true;
    m_muxWatchAgain = false;
    m_muxWatchRetry.stop();
    struct Connected
    {
        AfterglowProto::UniqueFd fd;
        /// Empty when no daemon listens.
        QString error;
    };
    // The version call of connectAny() checks the daemon's protocol, which
    // the list of sessions follows. It starts no daemon. It has the waits
    // of every other client: a daemon that starts can be slow to answer.
    const QString unstarted = offThread<Connected>(
        [sockets = m_muxWatchSockets] {
            Connected out;
            std::string error;
            AfterglowMux::Reached reached = AfterglowMux::connectAny(sockets, &error);
            if (!reached.connection) {
                out.error = QString::fromStdString(error);
                return out;
            }
            AfterglowProto::IpcConnection::Error releaseError;
            out.fd = AfterglowProto::UniqueFd(reached.connection->release(&releaseError));
            if (!out.fd.valid())
                out.error = releaseError.message.empty() ? QStringLiteral("the mux daemon sent more than its answer")
                                                         : QString::fromStdString(releaseError.message);
            return out;
        },
        [this](Connected connected) {
            m_muxWatchConnecting = false;
            if (!m_muxWatchWanted || (m_muxLink && m_muxLink->isOpen()))
                return;
            if (!connected.fd.valid()) {
                if (std::exchange(m_muxWatchAgain, false))
                    return connectMuxWatch();
                if (!connected.error.isEmpty()) {
                    qCWarning(lcMux) << "cannot watch the sessions of the mux daemon:" << connected.error;
                    retryMuxWatch();
                } else if (muxSocketThere()) {
                    // A socket that refused the connect: a daemon that made
                    // it and does not listen yet, which changes no directory
                    // when it starts to, or the socket of one that ended.
                    retryMuxWatch();
                }
                return;
            }
            subscribeMuxWatch(connected.fd.release());
        });
    if (!unstarted.isEmpty()) {
        m_muxWatchConnecting = false;
        qCWarning(lcMux) << "cannot watch the sessions of the mux daemon:" << unstarted;
        retryMuxWatch();
    }
}

void Control::retryMuxWatch()
{
    if (m_muxWatchFailures >= MuxWatchRetries) {
        qCWarning(lcMux) << "the watch of the mux sessions tries again only when the socket of the daemon changes";
        return;
    }
    m_muxWatchRetry.start(MuxWatchRetryMs << m_muxWatchFailures++);
}

void Control::subscribeMuxWatch(int fd)
{
    // A link that failed, whose end did not come yet, goes.
    if (m_muxLink)
        m_muxLink->deleteLater();
    auto* link = new DaemonLink(fd, this);
    m_muxLink = link;
    m_muxLinkListed = false;
    m_muxLinkAge.start();
    connect(link, &DaemonLink::controlEvent, this, [this, link](const QString&, const QJsonArray& args) {
        if (link != m_muxLink)
            return;
        std::string error;
        const auto json = args.size() == 1
            ? Json::parse(QJsonDocument(args).toJson(QJsonDocument::Compact).toStdString(), &error)
            : std::nullopt;
        auto list = json ? sessionList(json->toArray()[0], &error) : std::nullopt;
        if (!list) {
            qCWarning(lcMux) << "the mux daemon sent a list of sessions that does not read:"
                             << QString::fromStdString(error);
            return endMuxWatch(link);
        }
        m_muxLinkListed = true;
        QVariantList sessions;
        for (const AfterglowMux::SessionInfo& session : *list)
            sessions.append(muxSessionMap(session));
        setMuxSessions(std::move(sessions));
    });
    connect(link, &DaemonLink::closed, this, [this, link] {
        endMuxWatch(link, true);
    });
    connect(link, &DaemonLink::subscriptionEnded, this, [this, link] {
        endMuxWatch(link);
    });
    link->subscribe(QLatin1String(AfterglowMux::Target), QLatin1String(AfterglowMux::Signal::SessionsChanged),
                    [this, link](const QJsonValue&, const DaemonLink::Error* error) {
                        if (!error)
                            return;
                        qCWarning(lcMux) << "the mux daemon refused the watch of its sessions:" << error->code
                                         << error->message;
                        endMuxWatch(link);
                    });
}

void Control::endMuxWatch(DaemonLink* link, bool closed)
{
    link->deleteLater();
    if (link != m_muxLink)
        return;
    m_muxLink = nullptr;
    // Only a link that gave a list and lived past the longest wait of the
    // retries worked: a daemon that lists and then closes at once counts
    // a failure each time, so its loop stops after MuxWatchRetries.
    if (m_muxLinkListed && m_muxLinkAge.elapsed() >= MuxWatchLivedMs)
        m_muxWatchFailures = 0;
    // No daemon, no sessions: the scripts hear it. A daemon that starts
    // again makes its socket, and the watch follows it (followMuxSockets()).
    setMuxSessions({});
    followMuxSockets();
    if (!closed)
        return;
    // A daemon that started again before this one's end came made its
    // socket while the watch was still open: no change of the directory
    // comes for it now. A link that never gave a list failed. Both connect
    // again through the retries.
    if (!m_muxLinkListed || muxSocketThere())
        retryMuxWatch();
}

void Control::setMuxSessions(QVariantList sessions)
{
    if (sessions == m_muxSessions)
        return;
    m_muxSessions = std::move(sessions);
    Q_EMIT muxSessionsChanged(m_muxSessions);
}

} // namespace Afterglow
