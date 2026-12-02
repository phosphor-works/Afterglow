// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later
#include "Control.h"
#include "../PaneLaunch.h"
#include "../ProjectStore.h"
#include "../TerminalWindow.h"
#include "../config/Settings.h"
#include "../mux/MuxClient.h"
#include "../mux/MuxSessions.h"

#include "MuxProtocol.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>

#include <algorithm>
#include <unistd.h>

namespace Afterglow {
ProjectStore Control::projects() const
{
    return ProjectStore(ProjectStore::directoryBeside(m_settings.path()));
}
QStringList Control::projectNames() const
{
    return projects().names();
}
QString Control::saveProject(quint32 id, const QString& name, bool overwrite, QVariantMap& result)
{
    TerminalWindow* window = nullptr;
    if (!find(id, &window))
        return QStringLiteral("no pane %1").arg(id);
    // The commands that a project cannot keep save as the shell: the caller
    // hears which.
    QStringList warnings;
    const auto error = projects().save(name, window->projectLayout(&warnings), overwrite);
    if (!error.isEmpty())
        return error;
    window->setProjectName(name);
    result = {{QStringLiteral("name"), name}, {QStringLiteral("window_id"), window->id()}};
    if (!warnings.isEmpty())
        result.insert(QStringLiteral("warnings"), warnings);
    return {};
}
void Control::openProject(const QString& name, bool newInstance, const QString& mode, ProjectOpened done)
{
    QVariantMap result;
    const auto answer = [&](const QString& error) {
        done(error, error.isEmpty() ? result : QVariantMap{});
    };
    if (!ProjectStore::validName(name))
        return answer(QStringLiteral("invalid project name"));
    if (!mode.isEmpty() && mode != QLatin1String("session") && mode != QLatin1String("window"))
        return answer(QStringLiteral("a project opens into a session or a window"));
    // A window of the project that opens no more: it goes, and is no
    // window of the project.
    const auto usable = [](const QPointer<TerminalWindow>& window) {
        return window && !window->closing() && window->focusedPane();
    };
    // A window of the project comes to the front, of the kind that it
    // opens into when @p session says one.
    const auto reuse = [&](std::optional<bool> session) {
        if (newInstance)
            return false;
        for (const auto& window : m_windows) {
            if (!usable(window) || window->projectName() != name)
                continue;
            // A window of a session of another host saved no session: it is
            // a window of the project, as the file says.
            const bool shows = window->showsSession() && window->sessionHost().isEmpty();
            if (session && shows != *session)
                continue;
            focus(window->focusedPane()->id());
            result = {{QStringLiteral("name"), name},
                      {QStringLiteral("window_id"), window->id()},
                      {QStringLiteral("reused"), true}};
            if (shows)
                result.insert(QStringLiteral("session"), window->sessionName());
            return true;
        }
        return false;
    };
    QJsonObject document;
    if (const auto error = projects().read(name, document); !error.isEmpty()) {
        // A window keeps the name of a project whose file has gone, which
        // Switch project lists as running: it still comes to the front.
        if (mode.isEmpty() && reuse(std::nullopt))
            return answer({});
        return answer(error);
    }
    // A project whose name names no session opens into a window, unless
    // asked for a session, which then says why not.
    const bool session = mode.isEmpty()
        ? ProjectStore::opensSession(document) && AfterglowMux::validSessionName(name.toStdString())
        : mode == QLatin1String("session");
    if (reuse(session))
        return answer({});
    if (session)
        return openProjectSession(name, document, newInstance, std::move(done));
    auto* window = m_newWindow ? m_newWindow({}, {}, true) : nullptr;
    if (!window)
        return answer(QStringLiteral("cannot open a window"));
    window->setProjectName(name);
    result = window->restoreProject(document);
    // A window that restored nothing stays hidden and keeps afterglow running.
    if (const QString error = result.value(QStringLiteral("error")).toString(); !error.isEmpty()) {
        window->deleteLater();
        return answer(error);
    }
    result.insert(QStringLiteral("name"), name);
    const auto warnings = result.value(QStringLiteral("warnings")).toStringList();
    if (!warnings.isEmpty() && window->focusedPane())
        notify(window->focusedPane()->id(), QStringLiteral("Project opened with warnings"),
               warnings.join(QLatin1Char('\n')));
    answer({});
}

TerminalWindow* Control::sessionWindow(const QString& session) const
{
    for (const auto& window : m_windows) {
        // One that closes shows the session no more.
        if (!window || window->closing())
            continue;
        for (Pane* pane : window->panes()) {
            if (pane->showsSession(session))
                return window;
        }
    }
    return nullptr;
}

void Control::openProjectSession(const QString& name, const QJsonObject& document, bool newInstance, ProjectOpened done)
{
    if (!AfterglowMux::validSessionName(name.toStdString())) {
        return done(QStringLiteral("project %1 cannot name a session: the name of a session must be %2")
                        .arg(name, QLatin1String(AfterglowMux::SessionNameRule)),
                    {});
    }
    if (!m_showSessionLink)
        return done(QStringLiteral("cannot open a window"), {});
    // One open of the project's session at a time: another one waits for it,
    // and then opens the project again, which finds its window. `--new`
    // starts a session of its own.
    if (!newInstance) {
        if (const auto opening = m_projectOpens.find(name); opening != m_projectOpens.end()) {
            opening->append([this, name, done = std::move(done)]() mutable {
                openProject(name, false, QStringLiteral("session"), std::move(done));
            });
            return;
        }
        m_projectOpens.insert(name, {});
    }
    // A window here that shows a session of the name: it comes to the front,
    // or it still shows a session that ended before it heard it.
    const bool shown = sessionWindow(name);
    // The name of the session, unless such a window, or another open, has
    // it: then the daemon names it.
    const bool named = !shown && !m_namingSessions.contains(name);
    if (named)
        m_namingSessions.insert(name);
    const auto finish = [this, name, newInstance, named, done = std::move(done)](const QString& error,
                                                                                 const QVariantMap& result) {
        if (named)
            m_namingSessions.remove(name);
        done(error, error.isEmpty() ? result : QVariantMap{});
        if (newInstance)
            return;
        for (const auto& next : m_projectOpens.take(name))
            next();
    };
    // A new session: its first pane is the project's first, and the daemon
    // starts the others in it too, before a window shows it, which then
    // lays them out. The launches come from this thread's settings, once:
    // the restore takes them with their warnings, and looks for no program
    // again.
    const Settings& settings = m_settings.settings();
    // The commands are looked for as a window's pane looks for them.
    const QStringList searchPath = launchSearchPath(settings);
    QList<ProjectStore::Launch> launches;
    QStringList warnings;
    for (const QJsonObject& leaf : ProjectStore::panes(document))
        launches.append(ProjectStore::launchOf(leaf, warnings, searchPath));
    // A project with no pane: what launchOf gives for none, as the window's.
    QStringList none;
    const ProjectStore::Launch first =
        launches.isEmpty() ? ProjectStore::launchOf({}, none, searchPath) : launches.first();
    AfterglowMux::SessionOptions options = localSessionOptions(settings, first.cwd, first.command, {});
    std::vector<AfterglowMux::Launch> others;
    for (qsizetype i = 1; i < launches.size(); ++i)
        others.push_back(localLaunch(settings, launches[i].cwd, launches[i].command));
    // No window measured the panes: the size of a new window, which then
    // resizes them. localSessionOptions measured it, with the fonts.
    const AfterglowMux::PaneSize size = options.size;
    const std::size_t eventQueue = settings.mux.eventQueue;
    const std::size_t history = settings.mux.windowRows(settings.terminal.maxScrollback);
    // What the calls read from the process: the GUI thread changes its
    // environment (an activation token).
    const LocalDaemon daemon = localDaemon(settings);
    struct Started
    {
        bool runs = false;
        QString session;
        QString error;
        /// The daemon's IDs of the project's panes, in their order: the
        /// session's first pane, then those that it started for the others.
        std::vector<std::uint32_t> panes;
        /// The attach that the window takes.
        std::shared_ptr<SessionLink> link;
    };
    const QString unstarted = offThread<Started>(
        [name, newInstance, named, shown, daemon, others = std::move(others), size, eventQueue, history,
         closing = m_closing, options = std::move(options)]() mutable {
            Started started;
            AfterglowMux::Route route;
            route.sockets = daemon.sockets;
            const auto attach = [&](const QString& session) {
                // A session that another Afterglow shows stays there.
                if (auto link = attachSession(session, false, &started.error, route, eventQueue, history))
                    started.link = std::make_shared<SessionLink>(std::move(*link));
            };
            started.runs = localSessionRuns(daemon, name);
            if (closing->load())
                return started;
            if (!newInstance && started.runs) {
                if (!shown)
                    attach(name);
                return started;
            }
            // Another instance gets the daemon's next name, and so does a
            // project whose name another session has.
            options.name = started.runs || !named ? std::string() : name.toStdString();
            std::uint32_t first = 0;
            started.session = newLocalSession(daemon, options, &started.error, &first);
            if (started.session.isEmpty())
                return started;
            if (auto ids = startLocalPanes(daemon, started.session, others, size, *closing, &started.error)) {
                started.panes.push_back(first);
                started.panes.insert(started.panes.end(), ids->begin(), ids->end());
                attach(started.session);
            }
            // Afterglow quits: no window lays the session out. One that quits
            // after this look drops the answer, and the session runs on.
            if (closing->load())
                killLocalSession(daemon, started.session);
            return started;
        },
        [this, name, document, newInstance, daemon, finish, launches, warnings](Started started) {
            const auto opened = [this, name](TerminalWindow* window, const QString& session, bool reused,
                                             QVariantMap result) {
                window->setProjectName(name);
                // Its session keeps running when it closes, for the next open.
                window->keepSessionForProject();
                if (window->focusedPane())
                    focus(window->focusedPane()->id());
                result.insert(QStringLiteral("name"), name);
                result.insert(QStringLiteral("window_id"), window->id());
                result.insert(QStringLiteral("session"), session);
                result.insert(QStringLiteral("reused"), reused);
                return result;
            };
            // The session of the project runs: its window shows it, or a new one does.
            if (!newInstance && started.runs) {
                TerminalWindow* window = sessionWindow(name);
                // reused: a window here showed the session already. A new
                // window that shows the session that ran is no reuse.
                const bool reused = window != nullptr;
                if (!window && started.link) {
                    if (const QString error = m_showSessionLink(name, std::move(*started.link)); !error.isEmpty())
                        return finish(error, {});
                    window = sessionWindow(name);
                } else if (!window && started.error.isEmpty() && m_openSessionWindow) {
                    // The window that showed it closed meanwhile, which is
                    // rare: a new one attaches, off the GUI thread too.
                    m_openSessionWindow(
                        name, {}, [self = QPointer<Control>(this), name, finish, opened](const QString& error) {
                            // Afterglow quits: the caller hears nothing.
                            if (!self)
                                return;
                            if (!error.isEmpty())
                                return finish(error, {});
                            TerminalWindow* shown = self->sessionWindow(name);
                            if (!shown)
                                return finish(QStringLiteral("no window shows session %1").arg(name), {});
                            finish({}, opened(shown, name, false, {}));
                        });
                    return;
                }
                if (!window) {
                    return finish(started.error.isEmpty() ? QStringLiteral("no window shows session %1").arg(name)
                                                          : started.error,
                                  {});
                }
                return finish({}, opened(window, name, reused, {}));
            }
            // An empty error is success to finish: an error frame of the
            // daemon can come without a message.
            const QString failure =
                started.error.isEmpty() ? QStringLiteral("the mux daemon gave no reason") : started.error;
            if (started.session.isEmpty())
                return finish(failure, {});
            const QString session = started.session;
            // A session that no window lays out is ended, and the error says
            // so when it cannot be.
            const auto fail = [this, daemon, session, finish](const QString& why) {
                const QString unkilled = offThread<bool>(
                    [daemon, session] {
                        return killLocalSession(daemon, session);
                    },
                    [why, session, finish](bool killed) {
                        finish(killed ? why : QStringLiteral("%1, and session %2 still runs").arg(why, session), {});
                    });
                if (!unkilled.isEmpty())
                    finish(QStringLiteral("%1, and session %2 still runs").arg(why, session), {});
            };
            if (!started.link)
                return fail(failure);
            if (const QString why = m_showSessionLink(session, std::move(*started.link)); !why.isEmpty())
                return fail(why);
            TerminalWindow* window = sessionWindow(session);
            if (!window)
                return fail(QStringLiteral("no window shows session %1").arg(session));
            // The project's panes in their order, by the daemon's IDs: none
            // for a pane whose program ended before the window opened.
            QList<Pane*> panes;
            for (const std::uint32_t id : started.panes)
                panes.append(id ? window->sessionPane(id) : nullptr);
            const QVariantMap restored = window->restoreProject(document, panes, launches, warnings);
            // Its end closes the window.
            if (const QString why = restored.value(QStringLiteral("error")).toString(); !why.isEmpty())
                return fail(why);
            const QStringList warnings = restored.value(QStringLiteral("warnings")).toStringList();
            const QVariantMap result = opened(window, session, false, restored);
            if (!warnings.isEmpty() && window->focusedPane())
                notify(window->focusedPane()->id(), QStringLiteral("Project opened with warnings"),
                       warnings.join(QLatin1Char('\n')));
            finish({}, result);
        });
    if (!unstarted.isEmpty())
        finish(unstarted, {});
}

QString Control::openDirectory(const QString& requested, const QString& layout, QVariantMap& result)
{
    QString path = requested;
    if (path == QLatin1String("~") || path.startsWith(QLatin1String("~/")))
        path = QDir::homePath() + path.mid(1);
    // Not QDir::isAbsolutePath: it takes ":dir" for a Qt resource.
    if (!path.startsWith(QLatin1Char('/')) || path.contains(QChar::Null) || path.size() > 4096)
        return QStringLiteral("project directory must be absolute or start with ~/");
    path = QFileInfo(path).canonicalFilePath();
    if (path.isEmpty() || !QFileInfo(path).isDir() || ::access(QFile::encodeName(path).constData(), X_OK) != 0)
        return QStringLiteral("project directory is unavailable");
    for (const auto& window : m_windows) {
        if (!window || window->projectDirectory() != path || !window->focusedPane())
            continue;
        focus(window->focusedPane()->id());
        result = {{QStringLiteral("window_id"), window->id()},
                  {QStringLiteral("pane_id"), window->focusedPane()->id()},
                  {QStringLiteral("cwd"), path},
                  {QStringLiteral("reused"), true}};
        return {};
    }
    QJsonObject document;
    if (!layout.isEmpty()) {
        if (const auto error = projects().read(layout, document); !error.isEmpty())
            return error;
        std::function<QJsonObject(QJsonObject)> relocate = [&](QJsonObject node) {
            if (node.contains(QStringLiteral("pane"))) {
                auto pane = node.value(QStringLiteral("pane")).toObject();
                pane.insert(QStringLiteral("cwd"), path);
                node.insert(QStringLiteral("pane"), pane);
            } else
                for (const auto& key : {QStringLiteral("first"), QStringLiteral("second")})
                    node.insert(key, relocate(node.value(key).toObject()));
            return node;
        };
        QJsonArray tabs;
        for (const auto& value : document.value(QStringLiteral("tabs")).toArray()) {
            auto tab = value.toObject();
            tab.insert(QStringLiteral("tree"), relocate(tab.value(QStringLiteral("tree")).toObject()));
            tabs.append(tab);
        }
        document.insert(QStringLiteral("tabs"), tabs);
    }
    auto* window = m_newWindow ? m_newWindow(path, {}, !layout.isEmpty()) : nullptr;
    if (!window)
        return QStringLiteral("cannot open a window");
    window->setProjectDirectory(path);
    if (layout.isEmpty())
        result = {{QStringLiteral("window_id"), window->id()}, {QStringLiteral("reused"), false}};
    else
        result = window->restoreProject(document);
    if (const QString error = result.value(QStringLiteral("error")).toString(); !error.isEmpty()) {
        window->deleteLater();
        result.clear();
        return error;
    }
    result.insert(QStringLiteral("cwd"), path);
    if (window->focusedPane()) {
        result.insert(QStringLiteral("pane_id"), window->focusedPane()->id());
        focus(window->focusedPane()->id());
        const auto warnings = result.value(QStringLiteral("warnings")).toStringList();
        if (!warnings.isEmpty())
            notify(window->focusedPane()->id(), QStringLiteral("Project opened with warnings"),
                   warnings.join(QLatin1Char('\n')));
    }
    return {};
}

void Control::projectDialog(Pane* pane, bool save)
{
    TerminalWindow* window = nullptr;
    if (!pane || !find(pane->id(), &window))
        return;
    const QPointer<Pane> guard(pane);
    const auto report = [this, guard](const QString& error) {
        if (guard && !error.isEmpty())
            notify(guard->id(), QStringLiteral("Project"), error);
    };
    const auto owner = QStringLiteral("@projects");
    if (save) {
        QVariantMap model{{QStringLiteral("kind"), QStringLiteral("prompt")},
                          {QStringLiteral("title"), QStringLiteral("Save window as project")},
                          {QStringLiteral("description"),
                           QStringLiteral("Letters, digits, underscores or hyphens. Saves tabs, splits, directories "
                                          "and explicit launch commands.")},
                          {QStringLiteral("text"), window->projectName()}};
        report(
            window->showScriptDialog(owner, pane, model, [this, guard, report, owner](QString error, QVariantMap data) {
                if (!guard || !error.isEmpty())
                    return;
                const auto name = data.value(QStringLiteral("text")).toString();
                if (!ProjectStore::validName(name)) {
                    report(QStringLiteral("Use 1–64 letters, digits, underscores or hyphens for the project name"));
                    return;
                }
                const auto write = [this, guard, name, report](bool overwrite) {
                    if (!guard)
                        return;
                    QVariantMap result;
                    const auto error = saveProject(guard->id(), name, overwrite, result);
                    if (!error.isEmpty())
                        report(error);
                    else
                        notify(guard->id(), QStringLiteral("Project saved"), name);
                };
                if (!projectNames().contains(name)) {
                    write(false);
                    return;
                }
                TerminalWindow* current = nullptr;
                if (!find(guard->id(), &current))
                    return;
                QVariantList items{QVariantMap{{QStringLiteral("id"), QStringLiteral("cancel")},
                                               {QStringLiteral("title"), QStringLiteral("Cancel")}},
                                   QVariantMap{{QStringLiteral("id"), QStringLiteral("replace")},
                                               {QStringLiteral("title"), QStringLiteral("Replace saved project")}}};
                report(current->showScriptDialog(
                    owner, guard,
                    {{QStringLiteral("kind"), QStringLiteral("select")},
                     {QStringLiteral("title"), QStringLiteral("Replace %1?").arg(name)},
                     {QStringLiteral("items"), items}},
                    [write](QString error, QVariantMap data) {
                        if (error.isEmpty() && data.value(QStringLiteral("id")) == QLatin1String("replace"))
                            write(true);
                    }));
            }));
    } else {
        QVariantList items;
        auto names = projectNames();
        for (const auto& w : m_windows)
            if (w && !w->projectName().isEmpty() && !names.contains(w->projectName()))
                names << w->projectName();
        names.sort();
        for (const auto& name : names) {
            bool live = false;
            for (const auto& w : m_windows)
                if (w && w->projectName() == name && w->focusedPane())
                    live = true;
            items << QVariantMap{
                {QStringLiteral("id"), name},
                {QStringLiteral("title"),
                 name + (live ? QStringLiteral(" (running)") : QStringLiteral(" (launch saved commands)"))}};
        }
        if (items.isEmpty()) {
            report(QStringLiteral("No saved projects. Use Save Project first."));
            return;
        }
        report(window->showScriptDialog(owner, pane,
                                        {{QStringLiteral("kind"), QStringLiteral("select")},
                                         {QStringLiteral("title"), QStringLiteral("Switch project")},
                                         {QStringLiteral("items"), items}},
                                        [this, guard, report](QString error, QVariantMap data) {
                                            if (!guard || !error.isEmpty())
                                                return;
                                            openProject(data.value(QStringLiteral("id")).toString(), false, {},
                                                        [report](const QString& error, const QVariantMap&) {
                                                            report(error);
                                                        });
                                        }));
    }
}
void Control::sessionDialog(Pane* pane)
{
    TerminalWindow* window = nullptr;
    if (!pane || !find(pane->id(), &window))
        return;
    const QPointer<Pane> guard(pane);
    const auto listed = [this, guard](const QString& error, const std::vector<AfterglowMux::SessionInfo>& sessions) {
        if (!guard)
            return;
        if (!error.isEmpty()) {
            notify(guard->id(), QStringLiteral("Switch session"), error);
            return;
        }
        chooseSession(guard, sessions);
    };
    // The daemon of the session that the window shows, on its host. A
    // window outside a session asks the daemon of this computer, and starts
    // none.
    if (MuxClient* session = window->shownSession()) {
        if (const QString refused = session->sessionsLater(listed); !refused.isEmpty())
            listed(refused, {});
        return;
    }
    struct Listed
    {
        QString error;
        std::vector<AfterglowMux::SessionInfo> sessions;
    };
    const LocalDaemon daemon = localDaemon(m_settings.settings());
    const QString refused = offThread<Listed>(
        [daemon] {
            Listed listed;
            std::string error;
            AfterglowMux::Reached reached = AfterglowMux::connectAny(daemon.sockets, &error);
            if (!reached.connection)
                return listed; // no daemon runs: no sessions
            if (auto sessions = daemonSessions(*reached.connection, &error))
                listed.sessions = std::move(*sessions);
            else
                listed.error = QString::fromStdString(error);
            return listed;
        },
        [listed](Listed result) {
            listed(result.error, result.sessions);
        });
    if (!refused.isEmpty())
        listed(refused, {});
}

void Control::chooseSession(Pane* pane, const std::vector<AfterglowMux::SessionInfo>& sessions)
{
    TerminalWindow* window = nullptr;
    if (!find(pane->id(), &window))
        return;
    const QString current = window->sessionName();
    const QString host = window->sessionHost();
    std::vector<AfterglowMux::SessionInfo> others;
    for (const AfterglowMux::SessionInfo& info : sessions)
        if (QString::fromStdString(info.name) != current)
            others.push_back(info);
    std::sort(others.begin(), others.end(), [](const auto& a, const auto& b) {
        return a.name < b.name;
    });
    const QPointer<Pane> guard(pane);
    const auto report = [this, guard](const QString& error) {
        if (guard && !error.isEmpty())
            notify(guard->id(), QStringLiteral("Switch session"), error);
    };
    if (others.empty()) {
        report(current.isEmpty() ? QStringLiteral("No mux sessions. Start one with afterglow mux new.")
                                 : QStringLiteral("No other mux sessions. Start one with afterglow mux new."));
        return;
    }
    QVariantList items;
    for (const AfterglowMux::SessionInfo& info : others) {
        // The names are valid session names: plain text.
        const QString name = QString::fromStdString(info.name);
        QString state = info.attached ? QStringLiteral("attached") : QStringLiteral("detached");
        state += info.panes == 1 ? QStringLiteral(", 1 pane") : QStringLiteral(", %1 panes").arg(info.panes);
        if (info.agent)
            state += QStringLiteral(", agent");
        items << QVariantMap{{QStringLiteral("id"), name},
                             {QStringLiteral("title"), QStringLiteral("%1 (%2)").arg(name, state)}};
    }
    const auto chosen = [this, guard, current, host, report](QString error, QVariantMap data) {
        if (!guard || !error.isEmpty())
            return;
        if (!m_openSessionWindow)
            return report(QStringLiteral("cannot open a window"));
        const QString name = data.value(QStringLiteral("id")).toString();
        // The chosen session's window comes first: should it not show, the
        // window of the pane keeps its own session.
        m_openSessionWindow(name, host, [this, guard, current, host, report](const QString& error) {
            if (!error.isEmpty())
                return report(error);
            TerminalWindow* window = nullptr;
            if (!current.isEmpty() && guard && find(guard->id(), &window) && window->sessionName() == current
                && window->sessionHost() == host)
                window->detachSession();
        });
    };
    report(window->showScriptDialog(QStringLiteral("@sessions"), pane,
                                    {{QStringLiteral("kind"), QStringLiteral("select")},
                                     {QStringLiteral("title"), QStringLiteral("Switch session")},
                                     {QStringLiteral("items"), items}},
                                    chosen));
}

void Control::ensureMuxWatch()
{
    if (m_muxWatch && m_muxWatch->state() != QLocalSocket::UnconnectedState)
        return;
    const AfterglowProto::MuxSockets sockets = AfterglowProto::muxSockets();
    QString path;
    for (const AfterglowProto::MuxSocket& candidate : sockets.candidates) {
        if (QFileInfo::exists(QString::fromStdString(candidate.path))) {
            path = QString::fromStdString(candidate.path);
            break;
        }
    }
    if (path.isEmpty())
        return;
    auto* sock = new QLocalSocket(this);
    m_muxWatch = sock;
    m_muxWatchBuf.clear();
    connect(sock, &QLocalSocket::connected, this, [sock] {
        sock->write("{\"type\":\"subscribe\",\"id\":1,\"target\":\"mux\",\"signal\":\"sessionsChanged\"}\n");
    });
    connect(sock, &QLocalSocket::readyRead, this, [this, sock] {
        m_muxWatchBuf.append(sock->readAll());
        if (m_muxWatchBuf.size() > (2 << 20)) {
            sock->close();
            return;
        }
        while (true) {
            const qsizetype nl = m_muxWatchBuf.indexOf('\n');
            if (nl < 0)
                break;
            const QByteArray line = m_muxWatchBuf.left(nl);
            m_muxWatchBuf.remove(0, nl + 1);
            const QJsonDocument doc = QJsonDocument::fromJson(line);
            if (!doc.isObject())
                continue;
            const QJsonObject obj = doc.object();
            if (obj.value(QStringLiteral("type")).toString() != QLatin1String("event"))
                continue;
            const QJsonArray args = obj.value(QStringLiteral("args")).toArray();
            if (args.isEmpty() || !args[0].isArray())
                continue;
            QVariantList sessions;
            for (const QJsonValue& v : args[0].toArray()) {
                const QJsonObject s = v.toObject();
                QStringList jobs;
                for (const QJsonValue& j : s.value(QStringLiteral("jobs")).toArray())
                    jobs << j.toString();
                sessions.append(QVariantMap{
                    {QStringLiteral("name"), s.value(QStringLiteral("name")).toString()},
                    {QStringLiteral("attached"), s.value(QStringLiteral("attached")).toBool()},
                    {QStringLiteral("panes"), s.value(QStringLiteral("panes")).toInt()},
                    {QStringLiteral("jobs"), jobs},
                    {QStringLiteral("agent"), s.value(QStringLiteral("agent")).toBool()},
                    {QStringLiteral("bound"), s.value(QStringLiteral("bound")).toInt()},
                    {QStringLiteral("blocked"), s.value(QStringLiteral("blocked")).toInt()},
                    {QStringLiteral("working"), s.value(QStringLiteral("working")).toInt()},
                    {QStringLiteral("done"), s.value(QStringLiteral("done")).toInt()},
                    {QStringLiteral("error"), s.value(QStringLiteral("error")).toInt()},
                    {QStringLiteral("attention_text"), s.value(QStringLiteral("attentionText")).toString()},
                });
            }
            Q_EMIT muxSessionsChanged(sessions);
        }
    });
    connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
    connect(sock, &QLocalSocket::errorOccurred, sock, &QObject::deleteLater);
    sock->connectToServer(path);
}

void Control::listMuxSessions(MuxReply done)
{
    const LocalDaemon daemon = localDaemon(m_settings.settings());
    struct Listed
    {
        QString error;
        std::vector<AfterglowMux::SessionInfo> sessions;
    };
    const QString unstarted = offThread<Listed>(
        [daemon] {
            Listed out;
            std::string error;
            auto reached = AfterglowMux::connectAny(daemon.sockets, &error);
            if (!reached.connection) {
                if (!error.empty())
                    out.error = QString::fromStdString(error);
                return out;
            }
            const auto list = daemonSessions(*reached.connection, &error);
            if (!list) {
                out.error = QString::fromStdString(error);
                return out;
            }
            out.sessions = std::move(*list);
            return out;
        },
        [self = QPointer<Control>(this), done](Listed listed) {
            if (!listed.error.isEmpty())
                return done(listed.error, {});
            QVariantList sessions;
            for (const AfterglowMux::SessionInfo& s : listed.sessions) {
                QStringList jobs;
                for (const std::string& j : s.jobs)
                    jobs << QString::fromStdString(j);
                sessions.append(QVariantMap{
                    {QStringLiteral("name"), QString::fromStdString(s.name)},
                    {QStringLiteral("attached"), s.attached},
                    {QStringLiteral("panes"), s.panes},
                    {QStringLiteral("jobs"), jobs},
                    {QStringLiteral("agent"), s.agent},
                    {QStringLiteral("bound"), s.bound},
                    {QStringLiteral("blocked"), s.blocked},
                    {QStringLiteral("working"), s.working},
                    {QStringLiteral("done"), s.done},
                    {QStringLiteral("error"), s.error},
                    {QStringLiteral("attention_text"), QString::fromStdString(s.attentionText)},
                });
            }
            if (self && !sessions.isEmpty())
                self->ensureMuxWatch();
            done({}, {{QStringLiteral("sessions"), sessions}});
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}

void Control::newMuxSession(const QString& name, const QString& cwd, const QStringList& command, bool agent,
                            bool detach, MuxReply done)
{
    if (!name.isEmpty() && !AfterglowMux::validSessionName(name.toStdString())) {
        return done(QStringLiteral("session name must be %1").arg(QLatin1String(AfterglowMux::SessionNameRule)), {});
    }
    QString dir = cwd;
    if (const QString error = localDirectory(dir); !error.isEmpty())
        return done(error, {});
    if (dir.isEmpty())
        dir = QDir::homePath();
    const Settings current = m_settings.settings();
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
        [self = QPointer<Control>(this), detach, done](Created created) {
            if (!created.error.isEmpty())
                return done(created.error, {});
            QVariantMap data{{QStringLiteral("name"), created.name}, {QStringLiteral("pane_id"), created.pane}};
            if (detach || !self)
                return done({}, data);
            self->attachMuxSession(created.name,
                                   [data, done](const QString& error, const QVariantMap& attached) mutable {
                                       if (!error.isEmpty())
                                           return done(error, {});
                                       for (auto it = attached.constBegin(); it != attached.constEnd(); ++it)
                                           data.insert(it.key(), it.value());
                                       done({}, data);
                                   });
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}

void Control::attachMuxSession(const QString& name, MuxReply done)
{
    if (!AfterglowMux::validSessionName(name.toStdString())) {
        return done(QStringLiteral("session name must be %1").arg(QLatin1String(AfterglowMux::SessionNameRule)), {});
    }
    if (TerminalWindow* existing = sessionWindow(name)) {
        if (existing->focusedPane())
            focus(existing->focusedPane()->id());
        return done({},
                    {{QStringLiteral("name"), name},
                     {QStringLiteral("window_id"), existing->id()},
                     {QStringLiteral("reused"), true}});
    }
    if (!m_openSessionWindow)
        return done(QStringLiteral("this process cannot open session windows"), {});
    m_openSessionWindow(name, {}, [self = QPointer<Control>(this), name, done](const QString& error) {
        if (!self)
            return;
        if (!error.isEmpty())
            return done(error, {});
        TerminalWindow* shown = self->sessionWindow(name);
        if (!shown)
            return done(QStringLiteral("no window shows session %1").arg(name), {});
        if (shown->focusedPane())
            self->focus(shown->focusedPane()->id());
        done({},
             {{QStringLiteral("name"), name},
              {QStringLiteral("window_id"), shown->id()},
              {QStringLiteral("reused"), false}});
    });
}

void Control::detachMuxSession(const QString& name, MuxReply done)
{
    if (!AfterglowMux::validSessionName(name.toStdString())) {
        return done(QStringLiteral("session name must be %1").arg(QLatin1String(AfterglowMux::SessionNameRule)), {});
    }
    const LocalDaemon daemon = localDaemon(m_settings.settings());
    const QString unstarted = offThread<QString>(
        [daemon, name = name.toStdString()] {
            std::string error;
            auto reached = AfterglowMux::connectAny(daemon.sockets, &error);
            if (!reached.connection)
                return error.empty() ? QStringLiteral("no mux daemon is running") : QString::fromStdString(error);
            AfterglowProto::IpcConnection::Error callErr;
            if (!reached.connection->call(AfterglowMux::Target, AfterglowMux::Fn::Detach,
                                          AfterglowProto::Json::Array{name}, AfterglowMux::CallTimeoutMs, &callErr)) {
                return QString::fromStdString(callFailure(callErr, AfterglowMux::Fn::Detach));
            }
            return QString{};
        },
        [name, done](QString error) {
            if (!error.isEmpty())
                return done(error, {});
            done({}, {{QStringLiteral("name"), name}});
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}

void Control::killMuxSession(const QString& name, MuxReply done)
{
    if (!AfterglowMux::validSessionName(name.toStdString())) {
        return done(QStringLiteral("session name must be %1").arg(QLatin1String(AfterglowMux::SessionNameRule)), {});
    }
    const LocalDaemon daemon = localDaemon(m_settings.settings());
    const QString unstarted = offThread<bool>(
        [daemon, name] {
            return killLocalSession(daemon, name);
        },
        [name, done](bool killed) {
            if (!killed)
                return done(QStringLiteral("cannot end session %1").arg(name), {});
            done({}, {{QStringLiteral("name"), name}});
        });
    if (!unstarted.isEmpty())
        done(unstarted, {});
}
} // namespace Afterglow
