// SPDX-FileCopyrightText: 2026 fuddlesworth
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "Capture.h"
#include "OverlayInputs.h"
#include "../scripting/OverlaySpec.h"

#include <AfterglowProto/Remote.h>

#include <QHash>
#include <QList>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QSet>
#include <QThreadPool>
#include <QStringList>
#include <QVariantMap>

#include <atomic>
#include <cstdint>
#include <memory>
#include <functional>
#include <optional>

namespace AfterglowVt {
enum class StatusState : std::uint8_t;
}

namespace Afterglow {

class Pane;
class ProjectStore;
class SettingsStore;
class TerminalWindow;
struct SessionLink;

/// One pane as the control interface and scripts see it.
struct PaneInfo
{
    quint32 id = 0;
    quint32 window = 0;
    int tab = 0;
    QString title;
    QString workingDirectory;
    QString command; ///< running now (OSC 133), empty at the prompt
    int cols = 0;
    int rows = 0;
    bool focused = false; ///< the focused pane of the active window
    /// Where the shell runs when not here as you ("root", "deploy@prod-1").
    QString context;
    quint32 tabId = 0; ///< stable within this process, unlike the tab's position (tab)
};

/// What afterglow lets other programs (the control socket) and scripts (Luau) do: one
/// layer, so both see the same model and the same rules. Operations return
/// an error message, empty on success.
class Control : public QObject
{
    Q_OBJECT

public:
    enum class TextScope { Screen, Scrollback, Selection, LastOutput };
    using WindowFactory = std::function<TerminalWindow*(const QString& workingDirectory, const QStringList& command, bool empty)>;
    /// Starts a script command ("<script id>.<command>") with no arguments and
    /// no client, from @p source (ev.source). Returns an error, or empty.
    using ScriptCommandRunner = std::function<QString(const QString& command, quint32 pane, const QString& source)>;

    /// Opens a window that shows mux session @p session of @p host (empty:
    /// this computer): empty, else why not.
    using SessionWindowOpener = std::function<QString(const QString& session, const QString& host)>;
    /// Opens a window that shows mux session @p session of this computer,
    /// on @p link, the connection that answered its attach call
    /// (attachSession): empty, else why not.
    using SessionLinkShower = std::function<QString(const QString& session, SessionLink&& link)>;
    /// The end of openProject(): its error, or empty and its result.
    using ProjectOpened = std::function<void(const QString& error, const QVariantMap& result)>;

    Control(SettingsStore& settings, WindowFactory newWindow, QObject* parent = nullptr);
    /// Drops the calls to the mux daemon that did not start, and has those
    /// that run end the sessions that they start.
    ~Control() override;
    /// For a drag of panes out of a session's window: they go to a new
    /// session, which a new window shows.
    void setSessionWindowOpener(SessionWindowOpener opener) { m_openSessionWindow = std::move(opener); }
    /// For a project that opens into a session, whose attach waited for the
    /// daemon off the GUI thread.
    void setSessionLinkShower(SessionLinkShower shower) { m_showSessionLink = std::move(shower); }

    /// Follows a window's panes; every window registers on creation.
    void attachWindow(TerminalWindow* window);
    void setScriptCommandRunner(ScriptCommandRunner runner) { m_scriptCommands = std::move(runner); }

    QList<PaneInfo> panes() const;
    std::optional<PaneInfo> paneInfo(quint32 id) const;
    bool hasPane(quint32 id) const { return find(id); }
    /// Sets what @p pane answers to `aglow run`'s query for its ssh
    /// session's socket (RemoteSockets). False when there is no such pane.
    bool setRemoteSocket(quint32 pane, const AfterglowProto::Remote::Answer& answer,
                         const std::optional<AfterglowProto::Remote::Answer>& overlay);
    /// The focused pane of the active window, else of the window that was
    /// active last: `afterglow ctl` run from another program's window.
    std::optional<quint32> focusedPane() const;
    /// Windows and tabs, including each window's active tab and pane.
    QVariantMap state() const;
    static QVariantMap paneMap(const PaneInfo& pane);
    static bool isStructuralAction(const QString& action);
    /// The name of a program status state (OSC 7501): idle, working, done, blocked or error.
    static QString statusStateName(AfterglowVt::StatusState state);

    QString openDirectory(const QString& cwd, const QString& layout, QVariantMap& result);
    void setScriptDiagnostics(std::function<QVariantList()> read) { m_scriptDiagnostics = std::move(read); }
    QVariantList scriptDiagnostics() const { return m_scriptDiagnostics ? m_scriptDiagnostics() : QVariantList{}; }
    QStringList projectNames() const;
    QString saveProject(quint32 pane, const QString& name, bool overwrite, QVariantMap& result);
    /// Who owns the overlays and the inputs of @p client of session @p name
    /// of @p host (empty: this computer): the client numbers are each
    /// daemon's. Without @p client, the start of the owners of the session.
    static QString sessionClientOwner(const QString& host, const QString& name, std::optional<qint64> client = std::nullopt)
    {
        const QString prefix = QStringLiteral("session:%1:%2:").arg(host, name);
        return client ? prefix + QString::number(*client) : prefix;
    }
    /// The overlays and their inputs of the clients of sessions that the mux
    /// daemon passes to the windows of this process (`afterglow ctl
    /// --session NAME overlay`), as the control socket keeps them for its
    /// own clients: @p owner is the client's (SessionControl).
    QString addSessionOverlayInput(const QString& owner, const QString& name, const QString& chunk, bool eof)
    {
        return m_sessionInputs.add(owner, name, chunk, eof);
    }
    QString takeSessionOverlayInput(const QString& owner, QVariantMap& options) { return m_sessionInputs.resolve(owner, options); }
    void sessionOverlayOpened(const QString& owner) { m_sessionOverlayOwners.insert(owner); }
    /// The client @p owner of a session went: its overlays close with
    /// @p message, and its inputs go.
    void endSessionClient(const QString& owner, const QString& message);
    /// The same for every client of a session: Control.enabled went off.
    void endSessionClients(const QString& message);
    /// Starts one of the screenshots for clients of sessions, from the call
    /// to the answer: false while MaxSessionScreenshots are under way, as
    /// the control socket limits its own.
    bool startSessionScreenshot() { return m_sessionScreenshots < MaxSessionScreenshots && ++m_sessionScreenshots; }
    void endSessionScreenshot() { --m_sessionScreenshots; }
    static constexpr int MaxSessionScreenshots = 4;
    /// Encodes @p image as a PNG off the GUI thread, then gives its base64 to
    /// @p done on this thread: empty when the PNG could not be written.
    void encodePng(QImage image, std::function<void(const QString& base64)> done);
    /// Whether process @p process runs in pane @p pane, or in its overlay with
    /// @p overlay: the program leads the terminal session of the process, or
    /// of the nearest process above it (a shell in an editor's terminal has
    /// a session of its own). By the processes, not by an AFTERGLOW_PANE_ID
    /// that a process of another terminal can carry.
    bool runsIn(quint32 pane, qint64 process, bool overlay) const;
    /// Opens project @p name: into a mux session with @p mode "session", into
    /// a window with "window", and as the project says with an empty mode.
    /// @p done gets the outcome once, before this returns, or later for a
    /// session: the calls to the mux daemon, which can start it, run off the
    /// GUI thread.
    void openProject(const QString& name, bool newInstance, const QString& mode, ProjectOpened done);
    QString movePane(quint32 pane, quint32 target, const QString& placement, QVariantMap& result);
    QString detachTab(quint32 pane, QVariantMap& result);
    QString sendText(quint32 pane, const QString& text);
    /// Honours Control.allowReadText.
    QString readText(quint32 pane, TextScope scope, QString& out);
    /// Bounded script query, subject to Scripts.allowReadText. With
    /// @p clientRun, for a command run whose output goes to a client
    /// (`aglow run`, a socket call), also to Control.allowReadText: the
    /// text would leave afterglow as control text does.
    QString readTextBounded(quint32 pane, const QString& scope, int limit, QVariantMap& result, bool clientRun);
    QString semanticRegions(quint32 pane, QVariantMap& result, bool clientRun);
    QString readRegion(quint32 pane, const QString& region, int limit, QVariantMap& result, bool clientRun);
    QString split(quint32 pane, const QString& direction, const QStringList& command, const QVariantMap& options, quint32& created);
    QString newTab(quint32 pane, const QString& workingDirectory, const QStringList& command, quint32& created);
    QString newTab(quint32 pane, const QString& workingDirectory, const QStringList& command, const QVariantMap& options, quint32& created);
    QString newWindow(const QString& workingDirectory, const QStringList& command, quint32& created);
    QString newWindow(const QString& workingDirectory, const QStringList& command, const QVariantMap& options, quint32& created);
    QString focus(quint32 pane);
    QString close(quint32 pane);
    QString setTitle(quint32 pane, const QString& title);
    /// Sets shader signal @p channel (0-7, uSignal in shaders) on the pane.
    QString signal(quint32 pane, int channel, double value);
    static constexpr int MaxSignalPanes = 128;
    /// Validates the complete batch before updating the anchor's pane/tab/window.
    QString signalsBatch(quint32 pane, const QString& scope, const QVariantList& values, QVariantList& updated);
    QString notify(quint32 pane, const QString& title, const QString& body);
    /// A script's notice (the end of a command run without a client) on
    /// @p pane, or for the window when it is 0 or has closed. It counts
    /// against Notifications.rateLimit: the pane's, or without a pane one
    /// limit for all the notices without a pane.
    void notice(quint32 pane, const QString& title, const QString& body);
    /// From now on notice() shows nothing: the application quits, and what
    /// quitting ends is no news.
    void endNotices() { m_noticesEnded = true; }
    /// Refuses text longer than MaxCopyLength UTF-16 units.
    QString copy(const QString& text);
    static constexpr qsizetype MaxCopyLength = 1 << 22;
    /// http, https and mailto only: a script cannot be asked first. Fails
    /// when the desktop refuses the request; success does not mean that a
    /// program opened the URL, which Qt cannot tell.
    QString openUrl(const QString& url);
    /// A keybind action by its config name (split_right, new_tab...), or a
    /// script command as "script:<script id>.<command>", which starts with no
    /// arguments and returns before the run ends. A keybind action
    /// shows the pane's tab first, except the tab actions that act on that
    /// tab where it is (TerminalWindow::runAction). A script command, as
    /// for `aglow run`, takes @p pane 0 for the focused pane, and runs
    /// with no pane when none has the focus.
    QString runAction(quint32 pane, const QString& action);
    /// runAction for a script: the actions that read pane text need
    /// Scripts.allowReadText, and script commands are refused.
    QString runScriptAction(quint32 pane, const QString& action);
    /// copy, paste, select_all and show_last_output move pane text to the
    /// clipboard, into another pane or into a file, with no user step between.
    static bool readsPaneText(const QString& action);

    using ScriptReply = std::function<void(QString, QVariantMap)>;
    QString scriptDialog(const QString& owner, quint32 pane, const QVariantMap& effect, ScriptReply reply);
    QString scriptAppearance(const QString& owner, quint32 pane, const QVariantMap& effect);
    /// A dock effect, in the window of @p pane. An undock acts there too when
    /// that window has the area; else, as when @p pane has moved or closed, in
    /// the window of the newest such area whose last dock named @p pane. With
    /// scope "pane", the effect acts on @p pane's own areas, which keep no
    /// record: a closed pane is an error.
    QString scriptDock(const QString& owner, quint32 pane, const QVariantMap& effect);
    /// Opens the tab menu of @p pane's tab (afterglow.tab_menu). Scripts
    /// only: no control socket call or ctl command opens it.
    QString tabMenu(quint32 pane);
    /// Moves @p pane's tab to @p index in its window, without showing it
    /// (afterglow.move_tab). An index outside 0 to count - 1 fails. Scripts
    /// only: the control socket and ctl move a tab one place with the move_tab_left and
    /// move_tab_right actions.
    QString moveTab(quint32 pane, int index);
    void clearScriptOwner(const QString& owner);
    /// Cancels the owner's dialogs, and the overlays it waits for, whose
    /// request IDs start with @p prefix.
    void closeRunWaits(const QString& owner, const QString& prefix);
    /// Runs @p spec over @p pane for @p owner (a script, or a control
    /// client), with the script's @p request ID. @p code tells a refusal
    /// apart: no_pane, busy or spawn_failed.
    QString overlay(const QString& owner, const QString& request, quint32 pane, const OverlaySpec& spec, OverlayReply reply,
                    QString& code);
    /// Reads back the next frame of @p pane's window, as it shows on screen,
    /// cut to @p scope. It needs Control.allowReadText (see captureRefusal()).
    /// A refusal returns its error at once, with @p code denied or no_pane.
    /// Else @p reply gets the image, or not_shown or failed.
    QString capture(quint32 pane, CaptureScope scope, CaptureReply reply, QString& code);
    /// Why a screenshot is refused now, with @p code denied, or empty. A
    /// picture shows more than getText reads (an overlay over the pane, the
    /// chrome, a paste preview), and it takes the same permission.
    QString captureRefusal(QString& code) const;
    /// Cancels every overlay of @p owner (a control client that has gone).
    void closeOverlays(const QString& owner, const QString& message);
    QString scriptKeyMode(const QString& owner, quint32 pane, const QString& label);
    void endScriptKeyMode(const QString& owner);
    /// The overview for @p owner's script: see TerminalWindow::scriptOverview.
    QString overview(const QString& owner, quint32 pane, const QString& operation, QVariantMap& result);
    QString overviewMove(quint32 pane, quint32 target, int step, QVariantMap& result);
    QString pulse(quint32 pane, int effect, int durationMs, int color);
    /// Where a pane split from: {"split_from": pane ID, "edge": 1-4}, empty when it did not.
    QVariantMap paneOrigin(quint32 pane) const;
    QString scriptShader(const QString& owner, quint32 pane, const QVariantMap& effect, QVariantMap& result);

    /// Expands a leading ~ of @p cwd. An error when it is not empty and
    /// names no existing absolute directory then: the rule of new-tab, split
    /// and the overlay call of the control socket.
    static QString localDirectory(QString& cwd);
    static QString scopeName(TextScope scope);
    static std::optional<TextScope> scopeFromName(const QString& name);
    /// The capture scope that @p name (pane, tab or window) names.
    static std::optional<CaptureScope> captureScopeFromName(const QString& name);

Q_SIGNALS:
    void paneCreated(quint32 pane);
    void paneMoved(quint32 pane);
    void paneClosed(quint32 pane);
    void paneClosedDetailed(quint32 pane, quint32 tab, quint32 window);
    void titleChanged(quint32 pane, const QString& title);
    void bell(quint32 pane);
    void commandStarted(quint32 pane, const QString& command);
    void commandFinished(quint32 pane, const QString& command, int exitCode, qint64 durationMs);
    /// Program status (OSC 7501): the pane's newest status record.
    void statusChanged(quint32 pane, const QString& state, const QString& text);
    void focusChanged(quint32 pane);
    /// A program set an iTerm2 user variable (OSC 1337 SetUserVar).
    void userVarChanged(quint32 pane, const QString& name, const QString& value);
    /// Where the pane's shell runs changed (OSC 3008, RemoteHost).
    void contextChanged(quint32 pane, const QString& context);
    /// A key for the script holding a window's key mode.
    void scriptKey(const QString& owner, quint32 pane, const QVariantMap& key);
    /// An event of a script's dock for the owner's @p handler; @p pane is a
    /// pane dock's pane, or the window's focused pane for a window dock.
    /// @p limited: the call counts toward the script's callback limit.
    void scriptDockEvent(const QString& owner, const QString& handler, quint32 pane, const QVariantMap& event, bool limited);
    /// A window's current tab changed; @p pane is the new tab's focused pane.
    void tabSwitched(quint32 pane, quint32 fromTab, quint32 toTab, int direction);

private:
    /// The window that shows mux session @p session of this computer, or nullptr.
    TerminalWindow* sessionWindow(const QString& session) const;
    /// openProject() into a mux session named @p name: its window, or a new
    /// window of the session that runs, or a new session.
    void openProjectSession(const QString& name, const QJsonObject& document, bool newInstance, ProjectOpened done);
    /// Runs @p work on a thread of m_background, then @p then with its
    /// result on this object's thread.
    template<typename Result>
    void offThread(std::function<Result()> work, std::function<void(Result)> then);
    ProjectStore projects() const;
    void projectDialog(Pane* pane, bool save);
    void attachPane(Pane* pane);
    Pane* find(quint32 id, TerminalWindow** window = nullptr) const;
    static PaneInfo describe(TerminalWindow* window, Pane* pane);
    /// Shows a window made by m_newWindow as Window.startMode asks.
    void showNew(TerminalWindow* window) const;
    /// Moves @p pane of @p source, or its tab with @p tab, out of the session
    /// that @p source shows, to a new session in a new window, which takes
    /// what @p source kept for the panes. @p result describes the pane in
    /// the new window, which has another ID.
    QString breakOut(TerminalWindow* source, Pane* pane, bool tab, QVariantMap& result);

    SettingsStore& m_settings;
    WindowFactory m_newWindow;
    SessionWindowOpener m_openSessionWindow;
    SessionLinkShower m_showSessionLink;
    /// Moves @p pane of @p source, or its tab with @p tab, out of the session
    /// that @p source shows, to a new session in a new window.
    QString breakOut(TerminalWindow* source, Pane* pane, bool tab, QVariantMap& result);
    ScriptCommandRunner m_scriptCommands;
    std::function<QVariantList()> m_scriptDiagnostics;
    bool m_noticesEnded = false;
    QList<QPointer<TerminalWindow>> m_windows;
    QPointer<TerminalWindow> m_lastActive;
    QHash<quint32, QPair<quint32, quint32>> m_closingPanes;
    QHash<quint32, QPair<QString, QString>> m_status; ///< the state and text last sent for each pane
    QHash<quint32, QString> m_context; ///< the context last sent for each pane
    /// A script's area in a window, and the pane it last docked it through:
    /// window docks belong to windows, and a pane can move or close. Pane
    /// docks go with their pane and have no record.
    struct DockRecord
    {
        QString owner;
        QString id;
        QPointer<TerminalWindow> window;
        quint32 pane = 0;
    };
    QList<DockRecord> m_docks;
    /// The projects whose session opens (openProjectSession), each with the
    /// opens of it that wait for that one to end.
    QHash<QString, QList<std::function<void()>>> m_projectOpens;
    /// The session names that opens ask the daemon for, until it answers.
    QSet<QString> m_namingSessions;
    /// The inputs of the overlays of clients of sessions, by their owners.
    OverlayInputs m_sessionInputs;
    /// The clients of sessions that opened an overlay.
    QSet<QString> m_sessionOverlayOwners;
    int m_sessionScreenshots = 0;
    /// Set as this object goes: a session that a call to the daemon starts
    /// then has no window to lay it out.
    std::shared_ptr<std::atomic<bool>> m_closing = std::make_shared<std::atomic<bool>>(false);
    /// The work that runs off the GUI thread: the calls to the mux daemon of
    /// this computer, and the PNGs of screenshots for sessions. Last: it
    /// waits for its work as it goes, while the rest of this object is still
    /// there.
    QThreadPool m_background;
};

template<typename Result>
void Control::offThread(std::function<Result()> work, std::function<void(Result)> then)
{
    // The answer is posted to this object: an object that went first drops
    // it, and m_background waits for the work before then.
    m_background.start([this, work = std::move(work), then = std::move(then)]() mutable {
        Result result = work();
        QMetaObject::invokeMethod(
            this, [then = std::move(then), result = std::move(result)]() mutable { then(std::move(result)); }, Qt::QueuedConnection);
    });
}

} // namespace Afterglow
