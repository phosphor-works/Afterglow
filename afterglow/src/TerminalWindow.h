// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include "PaneLaunchOptions.h"

#include "OverviewNavigation.h"
#include "Pane.h"
#include "PaneOverlay.h"
#include "ProjectStore.h"
#include "SplitTree.h"
#include "ShownText.h"
#include "animation/FrameClock.h"
#include "animation/MomentumScroll.h"
#include "animation/PaneMotion.h"
#include "app/Services.h"
#include "config/Settings.h"
#include "control/Capture.h"
#include "desktop/PathLinks.h"
#include "shaders/ShaderControls.h"

#include <AfterglowRender/GridRenderer.h>
#include <AfterglowVt/Input.h>

#include <QClipboard>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QWindow>

#include <algorithm>
#include <array>
#include <functional>
#include <memory>
#include <QHash>
#include <chrono>
#include <optional>
#include <unordered_map>
#include <vector>

namespace AfterglowMux {
struct Launch;
struct Layout;
struct LayoutTab;
struct PaneSize;
}

namespace AfterglowRender {
class GpuDevice;
}

class QDialog;
class QDropEvent;

namespace Afterglow {

class MuxClient;

struct WindowOptions
{
    QString workingDirectory;
    /// Program and arguments for the first pane; empty runs the shell.
    QStringList command;
    /// The quick terminal: a layer surface along the top of the screen.
    bool quick = false;
    /// @p workingDirectory was asked for (afterglow -d); otherwise it is only
    /// where the request came from, and the workingDirectory setting decides.
    bool directoryGiven = false;
    /// A fixed window title, instead of the programs' (afterglow --title).
    QString title;
    /// Keep the first pane open after its program exits (afterglow --hold).
    bool hold = false;
    bool empty = false; ///< Internal: receive live panes or a restored project before showing.
    QVariantMap environment = {};
    /// A mux session that the window shows (afterglow mux attach, a project
    /// that opens into a session, or panes that break out of one): its tabs
    /// and splits, in place of programs of its own. Each new tab and split of
    /// the window is a pane of the session.
    std::shared_ptr<MuxClient> session = {};
};

class ChromeController;
class ChromeLayer;
class DockArea;
class Pane;
class ScriptHost;
class ShaderLibrary;
struct ScriptCommand;

/// How a popup overlay looks with @p settings: the popup border colour for
/// its border line (when @p border) with Window.popupCorners, the text
/// colour for @p title (UTF-8) in Terminal.bidi's order, and Colors.popupDim
/// over the pane around it.
AfterglowRender::WindowRenderer::Pane::Overlay::Popup popupLook(const Settings& settings, bool border,
                                                                const std::string& title);

/// A top-level terminal window: a split tree of panes drawn in one render
/// pass on the shared GpuDevice.
class TerminalWindow : public QWindow
{
    Q_OBJECT

public:
    TerminalWindow(Services& services, const WindowOptions& options);
    ~TerminalWindow() override;

    static QList<TerminalWindow*> windows();
    QAccessibleInterface* accessibleRoot() const override;
    QAccessibleInterface* accessibleChrome() const;
    QAccessibleInterface* accessibleChromeFocus() const;
    /// A prompt, a menu, the palette or the search field takes the keys.
    bool chromeHasKeyboard() const;
    QRect accessiblePaneRect(Pane*) const;
    QRect accessibleCellRect(Pane*, AfterglowVt::SelectionPoint) const;
    /// The cell of @p pane under @p global (global logical pixels), if any.
    std::optional<AfterglowVt::SelectionPoint> accessibleCellAt(Pane*, const QPoint& global) const;
    /// The scripts' docks that show, and where (global logical pixels).
    QList<const DockArea*> accessibleDocks() const;
    QRect accessibleDockRect(const DockArea*) const;
    /// Where item @p index of @p dock shows (global logical pixels).
    QRect accessibleDockItemRect(const DockArea*, std::size_t index) const;
    /// Whether an assistive technology may act on the window now: as for
    /// keys, not while a prompt, the palette or a mode holds the keyboard.
    bool acceptsAccessibleActions() const;
    /// Item @p index of a dock that shows sends its script the click a left
    /// press on it sends, unless the chrome covers the item.
    void pressDockItem(const DockArea*, std::size_t index);
    /// Shows @p pane (its window, its tab) and gives it the focus, then
    /// runs @p action there, as its keys would. False when the window does
    /// not accept accessible actions now or the action did nothing.
    bool runAccessibleAction(Pane* pane, Action action);
    /// Shows @p pane and opens the context menu at its cursor.
    void openPaneMenu(Pane* pane);
    /// The keys that run @p action, as the command palette shows them.
    QStringList actionShortcuts(Action action) const;
    /// Switches to @p pane's tab, focuses it and raises the window.
    void revealPane(Pane* pane);
    /// The pane beside @p pane on @p direction in its tab, as the focus
    /// actions find it: null at the edge. It lays the tab out first: a pane
    /// that a split just made has its place only from the next layout.
    Pane* neighborOf(const Pane* pane, SplitTree::Neighbor direction);
    /// neighborOf() on each side, indexed by SplitTree::Neighbor, after
    /// one layout.
    std::array<Pane*, 4> neighborsOf(const Pane* pane);
    /// Moves a split edge of @p pane by @p cells toward @p direction
    /// (SplitTree::resizePane), in its tab. False when no edge can move
    /// that way: then nothing changes. Else the tab shows, without a zoom.
    bool resizePane(Pane* pane, SplitTree::Neighbor direction, int cells);
    /// Scrolls @p pane (its overlay while one runs) as `afterglow ctl
    /// scroll` asks: @p unit lines, pages, top, bottom or prompt, with
    /// @p amount positive down. The reason when it cannot, else empty.
    QString scrollFromControl(Pane* pane, const QString& unit, qint64 amount);
    /// The user's title of the tab of @p pane: empty follows the focused pane.
    void setTabTitle(Pane* pane, const QString& title);
    /// The user's title of the window, which the title of the focused pane
    /// does not replace: empty follows the focused pane again.
    void setFixedTitle(const QString& title);
    QString fixedTitle() const
    {
        return m_fixedTitle;
    }
    /// Gives the focus back to @p pane after a launch that took it, in its
    /// tab, which shows.
    void keepFocus(Pane* pane);
    /// Window.backgroundOpacity, or what `afterglow ctl set-opacity` chose
    /// for this window until the setting changes.
    double backgroundOpacity() const;
    void setOpacityOverride(double opacity);
    /// The font size of this window in points, as font_bigger and
    /// font_smaller change it: @p points itself, or added to the window's
    /// size with @p relative. The other windows keep theirs, and
    /// resetFontSize() gives the window the size of all windows again.
    void setFontSize(double points, bool relative);
    /// font_reset: the window takes the size of all windows again.
    void resetFontSize();
    /// The size of all windows, as font_bigger_all and font_smaller_all
    /// change it: @p points itself, which every window takes, or added to
    /// the size of each window with @p relative. A new window takes the
    /// new size of all windows. The device's font is the size of all.
    void setFontSizeOfAll(double points, bool relative);
    /// font_reset_all: Font.size for every window.
    void resetFontSizeOfAll();
    /// The font size of this window in points.
    float fontPoints() const;
    /// The window has a font size of its own (setFontSize()).
    bool hasOwnFontSize() const;
    /// `afterglow ctl window`: @p state fullscreen, maximized, normal or
    /// empty, then a size of @p cols x @p rows cells for one pane when both
    /// are above 0. The reason when it cannot, else empty.
    QString setWindowState(const QString& state, int cols, int rows);

    // For the control interface and scripts.
    quint32 id() const noexcept
    {
        return m_id;
    }
    /// Developer diagnostics; collection is off unless explicitly enabled.
    void setGpuTimingEnabled(bool enabled)
    {
        m_renderer->setGpuTimingEnabled(enabled);
    }
    double completedGpuSeconds() const
    {
        return m_renderer->completedGpuSeconds();
    }
    std::uint64_t submittedFrames() const
    {
        return m_renderer->submittedFrames();
    }
    /// The layout waits to go to the daemon of the window's session
    /// (scheduleSessionLayout). For the tests.
    bool sessionLayoutPending() const
    {
        return m_sessionLayoutTimer.isActive();
    }
    /// Changes each time the renderer makes the texture that window docks
    /// fade in. For the tests.
    std::uint64_t dockFadeGeneration() const
    {
        return m_renderer->dockFadeGeneration();
    }
    /// The size of the frames that the renderer draws, in device pixels:
    /// the size of a window screenshot. For the tests.
    QSize framePixels() const
    {
        return m_renderer->pixelSize();
    }
    /// @p pane moves to its place (a split, a resize). For the tests.
    bool paneMoving(const Pane* pane) const
    {
        const auto motion = m_motion.find(pane);
        return motion != m_motion.end() && motion->second->rect.isAnimating();
    }
    /// The target of the link under the pointer: a URL, or a path's
    /// file:// URL. Empty when no link is highlighted. For the tests.
    QString hoveredLink() const
    {
        return m_hover.url;
    }

    /// Every pane, tab by tab.
    QList<Pane*> panes() const;
    int tabIndexOf(const Pane* pane) const
    {
        return tabOf(pane);
    }
    quint32 tabIdOf(const Pane* pane) const;
    struct TabInfo
    {
        quint32 id;
        int index;
        quint32 activePane;
        QString title;
        bool syncInput = false; ///< Tab::syncInput
        QString color; ///< Tab::color
    };
    QList<TabInfo> tabs() const;
    quint32 activeTabId() const;
    Pane* focusedPane() const
    {
        return m_focused;
    }
    /// Splits @p pane using @p options (empty command: the shell); returns the new pane.
    Pane* splitPane(Pane* pane, SplitTree::Direction direction, const PaneLaunchOptions& options, QString* error);
    /// The error of a split that has no room for another pane, as a notice
    /// shows it: afterglow ctl and scripts give their own text for it.
    static QString noRoomForPane()
    {
        return tr("There is not enough room for another pane.");
    }
    /// Opens a tab using @p options; returns its pane. With @p from, the tab
    /// opens beside that pane's tab and inherits its directory; otherwise
    /// beside the current tab, from the focused pane. Without @p focus the
    /// current tab stays (afterglow ctl launch --no-focus).
    Pane* openTab(const PaneLaunchOptions& options, QString* error, Pane* from = nullptr, bool focus = true);
    /// Why splitPane and openTab refuse @p options, else empty: a session of
    /// another host takes no cwd and no env, which name this computer's
    /// paths and values. Its new panes start where the pane that they open
    /// from is, there.
    QString remoteLaunchError(const PaneLaunchOptions& options) const;
    void requestClosePane(Pane* pane)
    {
        closePane(pane);
    }
    /// Runs a keybind action as if it were pressed in @p pane. The tab
    /// actions of a pane in another tab (close, rename, move, detach, and a
    /// new tab beside it) act on that tab without showing it, as its tab menu
    /// does. False, and nothing done, while a prompt, a menu, the palette,
    /// the search or a script dialog has the keyboard.
    bool runAction(Pane* pane, Action action);
    using ScriptReply = std::function<void(QString, QVariantMap)>;
    QString showScriptDialog(const QString& owner, Pane*, const QVariantMap&, ScriptReply);
    QString setScriptAppearance(const QString& owner, Pane*, const QVariantMap&);
    /// A script's dock or undock effect, for this window. With scope "pane",
    /// for the docks at the edges of @p pane, which must be in this window.
    QString setScriptDock(const QString& owner, const QVariantMap& effect, Pane* pane = nullptr);
    /// The tab menu of @p pane's tab, for a script: at the dock click that
    /// came before it, else at the pointer, else at the window's top left
    /// corner. Refused while a prompt, a script dialog or the palette is
    /// open: the menu would answer for the prompt.
    QString openScriptTabMenu(Pane* pane);
    /// A script's menu (afterglow.menu), drawn by the context menu, at the
    /// dock click that came before it, else at the pointer, or at @p pane's
    /// cursor. Refused as openScriptTabMenu is. @p reply gets the chosen
    /// item's id and title, or an error when the menu closes without one.
    QString openScriptMenu(const QString& owner, Pane* pane, const QVariantMap& effect, ScriptReply reply);
    /// Moves @p pane's tab to @p index, without showing it.
    QString moveTabOf(Pane* pane, int index);
    /// The cells that fit in the window: a top or bottom dock is as wide.
    QSize gridSize() const;
    void clearScriptOwner(const QString& owner);
    /// Releases the shader packs that command run @p run of @p owner pushed.
    void endScriptRun(const QString& owner, quint64 run);
    /// Cancels the owner's dialog, and the owner's overlays that a run waits
    /// for, when their request IDs start with @p prefix.
    void closeRunWaits(const QString& owner, const QString& prefix);
    QString scriptShader(const QString& owner, Pane*, const QVariantMap&, QVariantMap&);
    /// Gives the renderer what @p panes run after the configured chains, as
    /// m_shaderControls holds it, and updates what those packs read. Pane 0
    /// gives it the window graphs of scripts.
    void applyPaneShaders(const QList<quint32>& panes);
    /// A script render graph of this window: on a pane or of the window.
    bool holdsScriptGraph(std::uint64_t graph) const
    {
        return m_shaderControls.holdsGraph(graph);
    }
    /// What script render graph @p graph did since the last call, for
    /// on_graph_frame (ScriptHost::Callbacks::graphFrame).
    QVariantMap scriptGraphFrame(std::uint64_t graph);
    /// The batches of graph_frame writes that wait for @p graph here.
    std::vector<AfterglowRender::PostChain::GraphWriteBatch> scriptGraphWritesWaiting(std::uint64_t graph) const;
    void dropScriptGraphWrites(std::uint64_t graph, std::uint64_t serial);
    /// The canvas of a script render graph of @p pane now, in pixels: the
    /// pane, or the whole window for a window graph.
    QSize scriptGraphCanvas(Pane* pane, bool window) const;
    /// Why @p graph does not fit Shaders.graphMemory on @p canvas, with the
    /// memory of @p before (the program that it replaces) counted as free,
    /// or empty.
    QString graphMemoryProblem(const AfterglowRender::GraphProgram& graph, const AfterglowRender::GraphProgram* before,
                               QSize canvas) const;
    /// Ends the script render graphs whose pushes went from m_shaderControls
    /// (ShaderControls::takeEndedGraphs()): their state goes from the
    /// renderer, and the script host hears that they ended for @p reason.
    void endScriptGraphs(const QString& reason);
    /// Tells the script host what the renderer did to the script render
    /// graphs in the last frame: a reset, a stop or a start for memory, and a
    /// suspension or an end for GPU time.
    void reportScriptGraphs();
    /// A script's key mode: the window's keys go to the script's on_key until
    /// it ends the mode, fails or unloads. One script at a time.
    QString startScriptKeyMode(const QString& owner, Pane* pane, const QString& label);
    /// Ends @p owner's key mode. With a @p reason, the mode ends for another
    /// cause than the script's own end_key_mode, which scriptKeyModeEnded
    /// tells it: "end_key", "error" or "replaced".
    void endScriptKeyMode(const QString& owner, const QString& reason = {});
    /// Scripts drive the pane overview: "open", "close" (back to where it
    /// was) or "choose" (the highlighted pane). "open" is refused while a
    /// script other than @p owner holds a key mode, with @p code "busy".
    QString scriptOverview(const QString& owner, Pane* pane, const QString& operation, QVariantMap& result,
                           QString* code = nullptr);
    /// Moves the overview's highlight to @p target. With no target, it moves
    /// as the arrow key of @p direction does ("left", "right", "up" or
    /// "down"), or with no direction, by @p step cards in order.
    QString scriptOverviewMove(Pane* pane, Pane* target, int step, const QString& direction, QVariantMap& result);
    /// The overview for scripts: open, highlighted and its cards, by pane ID.
    QVariantMap overviewState() const;
    /// Runs @p spec over @p pane (an overlay): it shows in the pane's place,
    /// or as a popup over a part of it with the pane showing around it, with
    /// the pane's tab and the focus, until the program exits. Refused
    /// while the pane has one, a script dialog is open in this window,
    /// another owner's key mode holds the keyboard, or a prompt, a menu or
    /// the command palette is open. An open search closes.
    /// @p code tells the refusal apart: busy, no_pane or spawn_failed.
    /// @p reply gets the result, or "cancelled" when the overlay closes first.
    QString openOverlay(const QString& owner, const QString& request, Pane* pane, const OverlaySpec& spec,
                        OverlayReply reply, QString& code);
    /// Cancels @p owner's overlays whose request IDs start with @p prefix.
    void closeOverlays(const QString& owner, const QString& prefix, const QString& message);
    /// How far the overlay of @p pane has faded in, 0 to 1, and whether the
    /// fade still runs. For the tests.
    std::pair<qreal, bool> overlayFade(const Pane* pane) const;
    /// The pane whose link is under the pointer and underlined, or null. For
    /// the tests.
    const Pane* linkHoverPane() const
    {
        return m_hover.pane;
    }
    /// Draws a frame and reads it back as the window shows it, cut to
    /// @p scope around @p pane: shader packs, an overlay over the pane and
    /// the chrome over it are in the image. A translucent background stays
    /// translucent, without what is behind the window. @p reply gets
    /// not_shown at once when the window is not on screen, and for the pane
    /// and tab scopes when the pane is in a tab in the background. In the
    /// frame, those two scopes are not_shown while the overview shows, and
    /// for a pane that closed, left the tab or whose tab went to the
    /// background; the pane scope also for a pane that a zoom hides or that
    /// has no area. They wait for the end of a tab switch, and the pane
    /// scope for the end of a move of the pane (a split, a resize), with no
    /// readback while they wait. A window that leaves the screen or closes
    /// first gives not_shown. A frame that cannot be read gives failed, and
    /// so does no frame for CaptureTimeoutMs (each frame of a wait restarts it).
    void captureFrame(Pane* pane, CaptureScope scope, CaptureReply reply);
    /// Plays effect @p effect over the pane in Shaders.paneEffects.
    QString pulsePane(Pane* pane, int effect, int durationMs, int color);
    /// Where a pane split from, and the edge it shares with that pane
    /// (1 left, 2 top, 3 right, 4 bottom); zeros otherwise.
    struct PaneOrigin
    {
        quint32 from = 0;
        int edge = 0;
    };
    PaneOrigin paneOrigin(const Pane* pane) const
    {
        return m_paneOrigin.value(pane);
    }

    /// The window as a project document. A pane whose command a project
    /// cannot keep (ProjectStore::keepsCommand) saves as the shell, with a
    /// line in @p warnings.
    QJsonObject projectLayout(QStringList* warnings = nullptr) const;
    /// Lays out @p document in this empty window. With @p started, the window
    /// of a new session that shows only those panes, which the session
    /// started for the project's panes, in their order
    /// (ProjectStore::panes): the window starts none. The window of a
    /// session takes a project only so. @p launches, when given, are the
    /// launches of the panes in that order, which the caller made already
    /// (ProjectStore::launchOf) with @p launchWarnings: the window does not
    /// look for the programs again.
    QVariantMap restoreProject(const QJsonObject& document, const QList<Pane*>& started = {},
                               const QList<ProjectStore::Launch>& launches = {},
                               const QStringList& launchWarnings = {});
    /// The text that a restore after a logout gives a pane of a project, and
    /// the note under it.
    struct RestoredText
    {
        QByteArray state;
        QString note;
    };
    /// The texts of the panes of the next restoreProject(), by the "id" of
    /// each pane in the project: null for none. Window.restoreAfterLogout
    /// sets them around the call.
    void setRestoredTexts(const QHash<QString, RestoredText>* texts)
    {
        m_restoredTexts = texts;
    }
    QString projectDirectory() const
    {
        return m_projectDirectory;
    }
    void setProjectDirectory(const QString& path)
    {
        m_projectDirectory = path;
    }
    QString projectName() const
    {
        return m_projectName;
    }
    void setProjectName(const QString& name)
    {
        m_projectName = name;
    }
    /// Without @p beside, the pane goes to a new tab: after the tab of
    /// @p after when it is given, else at the end, as the daemon places a
    /// tab with a target.
    QString movePaneTo(Pane* pane, TerminalWindow* destination, Pane* beside, SplitTree::Direction direction,
                       Pane* after = nullptr);
    QString detachTabTo(Pane* pane, TerminalWindow* destination);
    /// The window shows a mux session: all of its panes are the session's.
    /// Whether the input of the tab of @p pane goes to all of its panes
    /// (Action::ToggleSyncInput).
    bool syncsInput(const Pane* pane) const;
    bool showsSession() const
    {
        return m_session != nullptr;
    }
    /// The link to the session that the window shows, else null.
    MuxClient* shownSession() const
    {
        return m_session.get();
    }
    /// The name of the session that the window shows, empty for none.
    QString sessionName() const;
    /// Gives the session that the window shows the name @p name: a refusal
    /// at once, else empty, and @p done gets the daemon's words for a
    /// failure, or empty, later on the GUI thread, once.
    QString renameSession(const QString& name, std::function<void(const QString& error)> done);
    /// Detaches the session that the window shows: the window closes, and
    /// the session runs on. A failure shows as a notice.
    void detachSession();
    /// The window shows an agent session (MuxClient::agent).
    bool showsAgentSession() const;
    /// The ssh destination of the daemon of that session, empty for this
    /// computer.
    QString sessionHost() const;
    /// The window closed, and waits for its delete: it shows its session
    /// until then, but must not show again, nor be the window that a new
    /// attach reveals. Its delete releases the session as
    /// windowCloseRelease says.
    bool closing() const
    {
        return m_closing;
    }
    /// With @p keep, the session keeps running when the window closes,
    /// whatever Mux.onClose says: Afterglow quits. Without,
    /// windowCloseRelease decides again: the quit did not happen.
    void keepSessionOnClose(bool keep = true);
    /// The window shows the session that a project opened into, a --new
    /// instance too (Control::openProjectSession): the session keeps running
    /// when the window closes, for the next open of the project, whatever
    /// Mux.onClose says. A save under a project name does not set it.
    void keepSessionForProject()
    {
        m_projectSession = true;
    }
    /// What a window kept for the panes that broke out of its session, for
    /// the window that shows them next (adoptBreakOut).
    struct BreakOut;
    /// The end of breakOutOfSession(): the name of the new session, which a
    /// new window then shows, and what this window kept for the panes
    /// (null when this window closed meanwhile); or an error.
    using BrokeOut =
        std::function<void(const QString& error, const QString& session, std::shared_ptr<const BreakOut> kept)>;
    /// Moves @p pane, or its whole tab with @p wholeTab, out of the session
    /// to a new session of the daemon, where its programs run on, and closes
    /// it here: a drag, a key, the menu, a script or afterglow ctl moves it
    /// to a new window. The daemon's call runs off the GUI thread: a refusal
    /// at once, else empty, and @p done gets the outcome later, once. Until
    /// then the panes stay here and take input, and no other break out
    /// takes them. A pane that closes meanwhile does not go: its program
    /// ends, or runs on in the new session when the daemon moved it first.
    QString breakOutOfSession(Pane* pane, bool wholeTab, BrokeOut done);
    /// Moves @p pane, with its program running, into the session of
    /// @p destination, the window of another session of the same mux daemon:
    /// on @p side of @p beside, or without a side in a tab after the tab of
    /// @p beside (MuxClient::joinLater). As breakOutOfSession(): a refusal at
    /// once, else empty, and @p done gets the outcome later, once, with the
    /// name of the session that holds the pane now. The daemon tells
    /// @p destination to place the pane. When the pane was the last of this
    /// window's session, that session ends, and this window closes.
    QString joinSession(Pane* pane, TerminalWindow* destination, Pane* beside, std::optional<SplitTree::Direction> side,
                        BrokeOut done);
    /// The panes of this window that show what broke out of another
    /// window's session get what that window kept for them: their split
    /// titles, notify on finish, clipboard grants, the looks that scripts
    /// gave them, their pointer shapes and the keys held over them.
    void adoptBreakOut(const std::shared_ptr<const BreakOut>& kept);
    /// Shows pane @p id of the session, which the daemon started for
    /// `afterglow ctl split` or `new-tab`, or for startSessionPane, or which
    /// moved in from another session: on @p side of @p beside, with
    /// @p fraction of the split, else in a tab after its tab. A split without
    /// room becomes a tab. For a session of this computer, it keeps
    /// @p command, which a project saves. @p launched: its program started
    /// for this placement, as Pane::showSession takes it. Then the window
    /// sends its layout. Null when the window is closing, or shows the pane
    /// already.
    Pane* placeSessionPane(std::uint32_t id, Pane* beside, std::optional<SplitTree::Direction> side,
                           const QStringList& command, double fraction = 0.5, bool launched = false);
    /// The end of startSessionPane(): the new pane, or null and why not.
    using SessionPaneStarted = std::function<void(Pane* pane, const QString& error)>;
    /// splitPane() of @p from on @p side, or without a side openTab() beside
    /// it, in the window of a mux session, with the daemon's call off the
    /// GUI thread, which goes on meanwhile (a script's split or new tab): a
    /// refusal at once, else empty, and @p done gets the outcome later,
    /// once, also when this window closes first. The window places the pane
    /// as placeSessionPane() does: when @p from closed meanwhile, or a split
    /// lost its room, in a tab.
    QString startSessionPane(Pane* from, std::optional<SplitTree::Direction> side, const PaneLaunchOptions& options,
                             SessionPaneStarted done);
    /// The session pane of this window that shows pane @p id of the daemon.
    Pane* sessionPane(std::uint32_t id) const;
    bool swapPane(Pane* pane, SplitTree::Neighbor direction);
    bool rotatePanes(bool clockwise);
    /// The pane overview: every tab's panes as live cards, drawn by Shaders.overview.
    bool openOverview();
    /// Whether the overview can open with @p pane highlighted, apart from
    /// it being open already.
    bool overviewOpensOn(const Pane* pane) const;
    /// Lists the shader settings loaded script packages suggest and writes
    /// the chosen one to the config file.
    bool usePackageShaders();
    bool overviewOpen() const
    {
        return m_overview.open;
    }
    /// The highlighted pane, while the overview is open.
    Pane* overviewHighlight() const
    {
        return m_overview.open ? m_overview.highlighted.data() : nullptr;
    }
    /// The overview is open or still easing open or shut: its cards cover
    /// the panes, and the window docks with hide_in_overview take no input
    /// and fade by overviewAmount().
    bool overviewShowing() const;
    /// How far the overview has eased open: 0 shut, 1 open. A spring can
    /// overshoot.
    double overviewAmount() const
    {
        return m_overview.amount.value();
    }
    /// A tab switch is animating (Shaders.tabTransition).
    bool tabSwitching() const
    {
        return m_tabTransition.progress.isAnimating();
    }
    /// The overview deck's position and where it heads, in cards.
    std::pair<qreal, qreal> overviewPosition() const
    {
        return {m_overview.position.value(), m_overview.positionTarget};
    }
    /// Slides the quick terminal in or out (quick windows only).
    void toggleQuick();
    /// Whether the quick terminal shows or slides in (quick windows only).
    bool quickShown() const
    {
        return m_quickShown;
    }

Q_SIGNALS:
    /// The tab list, the current tab or a tab title changed.
    void tabsChanged();
    /// The new-window action, for the application to fulfil.
    void newWindowRequested(const QString& workingDirectory);
    void paneCreated(Pane* pane);
    void paneClosing(quint32 pane, quint32 tab, quint32 window);
    void paneMoved(Pane* pane);
    void transferRequested(Pane* pane, bool wholeTab);
    /// A tab dragged onto this window, to attach as one of its tabs.
    void tabDropRequested(quint32 pane);
    void projectRequested(Pane* pane, bool save);
    /// Switch Session from @p pane: Control asks for the session.
    void sessionSwitchRequested(Pane* pane);
    void focusedPaneChanged(Pane* pane);
    /// A key for the script that holds the key mode.
    void scriptKey(const QString& owner, quint32 pane, const QVariantMap& key);
    /// An event of a script's dock for its owner's @p handler: on_dock_click,
    /// on_dock_hover, on_dock_wheel, on_dock_drag or on_dock_layout. @p pane
    /// is a pane dock's pane, or the window's focused pane for a window
    /// dock. @p limited: the call counts toward the callback limit.
    void scriptDockEvent(const QString& owner, const QString& handler, quint32 pane, const QVariantMap& event,
                         bool limited);
    /// The current tab changed; @p direction is 1 toward the right.
    void tabSwitched(quint32 fromTab, quint32 toTab, int direction);
    /// The pane overview opened or closed in this window.
    void overviewChanged(quint32 windowId, const QVariantMap& overview);
    /// @p owner's key mode in this window ended for another cause than its
    /// own end_key_mode: "end_key" (end_script_key_mode), "error",
    /// "overview" (the overview that it drove closed), "replaced" (its mode
    /// in another window) or "window_closed".
    void scriptKeyModeEnded(const QString& owner, quint32 windowId, const QString& reason);

protected:
    bool event(QEvent* e) override;
    void exposeEvent(QExposeEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;
    void keyPressEvent(QKeyEvent* e) override;
    void keyReleaseEvent(QKeyEvent* e) override;
    void mousePressEvent(QMouseEvent* e) override;
    /// With Mouse.clickMovesCursor, at a shell prompt that shell
    /// integration marked, moves the shell's cursor to a click on its
    /// command line.
    void moveCursorToClick(Pane* pane, const QPointF& pos);
    void mouseReleaseEvent(QMouseEvent* e) override;
    void mouseMoveEvent(QMouseEvent* e) override;
    void wheelEvent(QWheelEvent* e) override;
    void touchEvent(QTouchEvent* e) override;
    void focusInEvent(QFocusEvent* e) override;
    void focusOutEvent(QFocusEvent* e) override;

private:
    /// Shows the window if it is hidden or minimized, raises it and asks for
    /// the keyboard. A quick terminal slides in.
    void bringToFront();
    struct Tab;
    /// Creates a pane and starts its shell sized for @p area (pane rect, pixels).
    /// With @p fallback, a program that fails to start leaves a held pane
    /// with a plain sh, never null. In a session's window the daemon starts
    /// the program (createSessionLaunchPane): no fallback, and null with
    /// @p failure when the daemon refuses. A project that opens into a
    /// session has its panes started by the daemon before the window shows,
    /// so restoreProject asks createPane for none there.
    Pane* createPane(const QString& workingDirectory, const QRect& area, const QStringList& command = {},
                     QString* failure = nullptr, const QVariantMap& environment = {}, bool fallback = false);
    /// A pane that shows pane @p id of @p session: no program of its own.
    /// @p launched as Pane::showSession takes it.
    Pane* createSessionPane(const std::shared_ptr<MuxClient>& session, std::uint32_t id, bool launched = false);
    /// createPane in a window that shows a session. The pane that the daemon
    /// started for placeSessionPane shows as it is. Else a closing window
    /// refuses, and the daemon starts the program. In a session of this
    /// computer, it starts with this window's settings, the session's
    /// environment and what the launch changes in it. In a session of
    /// another host, it starts with @p command alone (the host's login
    /// shell for none), in @p workingDirectory there (newPaneDirectory).
    Pane* createSessionLaunchPane(const QString& workingDirectory, const QRect& area, const QStringList& command,
                                  QString* failure, const QVariantMap& environment);
    /// What the daemon of the window's session starts for a new pane, as
    /// createSessionLaunchPane says.
    AfterglowMux::Launch sessionLaunch(const QString& workingDirectory, const QStringList& command,
                                       const QVariantMap& environment) const;
    /// The cells of @p area, and their pixels, for a new pane's program.
    AfterglowMux::PaneSize paneSize(const QRect& area) const;
    /// The refusal of a window of a session that is closing.
    QString closingRefusal() const;
    /// Why breakOutOfSession refuses @p pane, or its tab with @p wholeTab,
    /// before it asks the daemon: they are all the panes of the session, or
    /// all but those that are leaving it, one of them is leaving already, or
    /// the window is closing. Empty when they may go, and in a window that
    /// shows no session.
    QString breakOutError(const Pane* pane, bool wholeTab) const;
    /// The second half of breakOutOfSession(), once the daemon moved the
    /// panes of @p moved: what this window kept for those that are still
    /// here, which then close here as panes that left. @p wholeTab: they
    /// were a tab, which closes as one when it still holds only them.
    std::shared_ptr<const BreakOut> finishBreakOut(const QList<QPointer<Pane>>& moved, bool wholeTab);
    /// Why a pane or a tab of this window cannot move to @p destination, else
    /// empty: a session's window takes no pane of a window without a session,
    /// and its panes go only to the window of another session of the same
    /// daemon (joinSession).
    QString sessionMoveError(const TerminalWindow* destination) const;
    /// Says what closing @p closing ends of the session (setSessionRelease):
    /// when they are all the window's panes, the window's close
    /// (windowCloseRelease), after the layout goes to the daemon for the
    /// next window; else their own programs. Panes that break out of the
    /// session keep the release that they have.
    void setClosingRelease(const QList<Pane*>& closing);
    /// What closing session panes ends when the window closes with them:
    /// the session with Mux.onClose kill, else nothing; nothing for the
    /// session that a project opened into (keepSessionForProject), for an
    /// agent's session (showsAgentSession), which ends with its agent, and
    /// when Afterglow quits (keepSessionOnClose). The close of the last
    /// pane or tab is the window's close.
    MuxRelease windowCloseRelease() const;
    /// The tabs and splits of the window, with the titles of its panes, and
    /// their commands for a session of this computer, for the daemon of its
    /// session.
    AfterglowMux::Layout sessionLayout() const;
    /// The tree, focus, zoom and title of @p tab, whose focus is @p focused.
    AfterglowMux::LayoutTab sessionTab(const Tab& tab, const Pane* focused) const;
    /// Sends the layout soon: a drag of a divider sends its ratio once in a
    /// while, not each frame.
    void scheduleSessionLayout();
    /// Sends the layout now, before a close takes its tabs.
    void sendSessionLayout();
    /// Puts @p first in a new tab at @p at (-1: beside the current one),
    /// which shows unless @p focus is false.
    Pane* addTab(Pane* first, int at, bool focus = true);
    void bindPane(Pane* pane);
    /// Connects the overlay that runs over @p host (bindPane does it).
    void bindOverlay(Pane* host);
    /// The overlay over @p host ended: it goes off screen with a fade, and
    /// the host takes the input again. A host that closes (@p hostCloses)
    /// gets neither: closePane shows the overlay's last frame.
    void overlayEnded(Pane* host, PaneOverlay* overlay, bool hostCloses = false);
    /// Closes what the terminal of an ended or departing overlay
    /// (@p program) had here: its prompts, copy mode, link hover, click
    /// count, search, and, when its host has the focus, the search bar,
    /// Unicode input and the composition.
    void dropOverlayUi(Pane* program);
    /// The pane whose program gets @p pane's input: its overlay's while one
    /// runs over it.
    static Pane* inputPane(Pane* pane);
    /// The programs that get a copy of the input typed into @p target: those
    /// of the other panes of its tab while the tab has Tab::syncInput, else
    /// none.
    QList<Pane*> syncedPanes(Pane* target) const;
    /// Sends @p bytes, input typed into @p target, to syncedPanes() too.
    void mirrorInput(Pane* target, std::string_view bytes);
    /// Sends @p text, a paste into @p target, to syncedPanes() too, encoded
    /// for the modes of each.
    void mirrorPaste(Pane* target, const QByteArray& text);
    /// The pane whose program the pointer at @p pos (logical) reaches over
    /// @p pane: inputPane(), or none where a popup leaves the pane showing.
    /// A click there focuses the pane, reaches no program and leaves the
    /// popup open.
    Pane* pointerTarget(Pane* pane, const QPointF& pos) const;
    /// The pane in the tab for @p pane: the host of an overlay's pane, else
    /// @p pane itself.
    static Pane* hostOf(Pane* pane)
    {
        return pane && pane->overlayHost() ? pane->overlayHost() : pane;
    }
    /// @p pane still takes the input it got before: it is in a tab, or the
    /// overlay that still runs over a pane in a tab.
    bool takesInput(const Pane* pane) const
    {
        if (pane && pane->overlayHost())
            return inputPane(pane->overlayHost()) == pane && tabOf(pane->overlayHost()) >= 0;
        return pane && tabOf(pane) >= 0;
    }
    /// The title that shows for @p pane (window, tab, and the split label
    /// under a full-pane overlay): its overlay's while that has one, else
    /// its own. A popup's split label keeps the pane's own title.
    static QString shownTitle(const Pane* pane);
    /// Tells @p pane's own program that it got or lost the focus, when it
    /// asked to hear it (mode 1004). Not its overlay's: callers choose.
    static void reportFocus(Pane* pane, bool focused);
    /// The panes in the tabs and the panes of the overlays over them: every
    /// terminal of this window that a program runs in.
    QList<Pane*> terminalPanes() const;
    void releasePaneUi(Pane* pane);
    /// Closes the prompts and modes that belong to @p pane, which is going
    /// away: its clipboard and paste prompts, title prompt, menu, URL mode,
    /// selection drag, held press inside its selection, reported mouse
    /// buttons, a drag on or the pointer over its docks, and a close
    /// confirmation about it alone. Prompts about other panes stay.
    void dropPanePrompts(Pane* pane);
    /// Ends the clipboard prompt without the chrome: its request gets the
    /// denial when its pane's session keeps running.
    void dropClipboardPrompt();
    /// Cancels the title prompt and closes the tab menu when they belong to
    /// tab @p tabId, which is going away: they would have nothing to act on.
    void dropTabPrompts(quint32 tabId);
    /// Gives @p pane, out of its tab already, to @p destination with what
    /// this window kept for it.
    void reparentPane(Pane* pane, TerminalWindow* destination);
    /// A dialog of @p pane is about to show over the quick terminal. A
    /// layer surface is no parent for it: it would open under the quick
    /// terminal and block its keys. The quick terminal slides out instead
    /// (settleQuickDialogs).
    void quickDialogOpened(Pane* pane, QDialog* dialog);
    /// Forgets the quick terminal's dialogs that closed, or whose pane closed
    /// or went to another window. A dialog that came since the last look slides the quick
    /// terminal out. Once none is left, it slides in again when it slid out
    /// for them, unless a dialog went with its pane to another window.
    void settleQuickDialogs();
    /// After a swap or rotation: shows every pane again when the tab was
    /// zoomed (@p wasZoomed), or lets the panes ease to their new places.
    void settleRearrangement(bool wasZoomed);
    /// Takes tab @p index out of this window and returns it, with its panes.
    std::unique_ptr<Tab> removeTabShell(int index);
    /// Shows the current tab after panes or tabs arrived or left. The tab
    /// that was current before (@p previousTab, by id, at @p previousIndex)
    /// counts as left when another one shows now.
    void finishTransfer(quint32 previousTab = 0, int previousIndex = -1);
    Pane* splitFocused(SplitTree::Direction direction, const QStringList& command = {},
                       const PaneLaunchOptions& options = {}, QString* error = nullptr);
    /// Opens a tab at @p at (beside the current tab when negative), which
    /// shows unless @p focus is false.
    Pane* newTab(const QString& workingDirectory, const QStringList& command = {}, const QVariantMap& environment = {},
                 QString* error = nullptr, int at = -1, bool focus = true);
    /// The tabs and splits of the session that the window shows, as the
    /// daemon sent them, each pane a session pane.
    void restoreSession();
    /// Opens a shell tab beside @p from's tab, in its directory (beside the
    /// current tab with none), without showing @p from's tab first: one tab
    /// switch. A failure is a notice.
    void openShellTab(Pane* from);
    void switchTab(int index);
    void closeTab(int index);
    /// Closes tabs from the tab bar, menus and keys: asks first where a program runs.
    void requestCloseTabs(const QList<int>& indices);
    /// Runs @p close, first asking when confirmClose is on and a program
    /// runs in one of @p panes. @p what names what closes: "this tab".
    void confirmClose(const QList<Pane*>& panes, const QString& what, std::function<void()> close);
    /// confirmClose with the @p jobs that closingJobs gave for @p panes.
    void confirmClose(const QStringList& jobs, const QList<Pane*>& panes, const QString& what,
                      std::function<void()> close);
    /// The jobs that confirmClose names for @p panes, as it shows them (an
    /// overlay's program too); empty when confirmClose is off or none runs.
    /// When the whole window of a session closes and the session runs on
    /// (windowCloseRelease: Mux.onClose detach, a quit, the session that a
    /// project opened into, an agent's session), only the overlays' programs
    /// end.
    QStringList closingJobs(const QList<Pane*>& panes) const;
    /// Where a new tab, split or window starts, given the directory it
    /// would inherit (the workingDirectory setting).
    QString startDirectory(const QString& inherited) const;
    /// Where a new tab or split that opens from @p from starts, when the
    /// launch names no directory: startDirectory of what it inherits. In a
    /// session of another host, the directory of the program of @p from
    /// there, which its daemon tells. Empty for the pane that the daemon
    /// started already (m_placingPane), which needs none.
    QString newPaneDirectory(const Pane* from) const;
    /// The directory that a new tab, split or window takes from @p from: its
    /// workingDirectory unless Window.workingDirectory names a directory of
    /// its own (fixedStartDirectory), else empty, so that no session pane
    /// waits for the daemon for nothing. Empty for a pane of a session of
    /// another host, whose directory is not on this computer: a split or a
    /// tab there asks newPaneDirectory instead.
    QString inheritedDirectory(const Pane* from) const;
    /// The directory that Window.workingDirectory names: home, or a path that
    /// is a directory. None for inherit, and for a path that is not a
    /// directory, which inherits too (with a warning when @p warn).
    std::optional<QString> fixedStartDirectory(bool warn) const;
    QString focusedDirectory() const;
    /// Moves the tab at @p from to @p to; the current tab stays current.
    void moveTab(int from, int to);
    void detachTab(int index);
    /// Starts the system drag of tab @p index when it leaves the window; a
    /// drop on another window attaches it there, and one elsewhere opens a
    /// new window.
    void startTabDrag(int index, const QPointF& grab, const QSize& size);
    /// Takes or refuses a drag of a tab, as a target window.
    bool tabDrop(QDropEvent* drop, QEvent::Type type);
    void renameTab(int index);
    /// Asks for a new name of the session that the window shows.
    void askSessionName();
    /// The session got another name in place of @p previous.
    void sessionRenamed(const QString& previous);
    /// The menu of the tab at @p index, at @p pos (logical pixels).
    void openTabMenu(int index, const QPointF& pos);
    /// Asks for the color of the tab at @p index, from @p pane's place.
    bool chooseTabColor(int index, Pane* pane);
    /// Gives the tab with Tab::id @p tabId the tab color @p name (empty for none).
    void setTabColor(quint32 tabId, const QString& name);
    /// The color of the tab color @p name in the current palette; invalid
    /// for none.
    QColor tabColor(const QString& name) const;
    /// The items of the menu of the tab at @p index: the tab bar's menu, and
    /// the Tab submenu of the context menu for the current tab.
    QVariantList tabMenuItems(int index) const;
    void runTabMenuItem(int id);
    /// Closes every tab but the one at @p index, after the question of
    /// Terminal.confirmClose. False when it is the only tab.
    bool closeOtherTabs(int index);
    /// Closes every pane of the tab of @p pane but @p pane, after the same
    /// question. False when it is the only pane of its tab.
    bool closeOtherPanes(Pane* pane);
    int tabOf(const Pane* pane) const;
    /// Height of the tab bar in pixels with @p tabCount tabs (the current
    /// count when negative); 0 when hidden by its configured policy or
    /// replaced by a script's tab_bar dock.
    int tabBarHeight(int tabCount = -1) const;
    /// The same, whether or not a tab_bar dock replaces the bar.
    int policyTabBarHeight(int tabCount) const;
    /// The window in pixels, before the renderer has a size too.
    QSize windowPixels() const;
    /// Where the content shown at window logical point @p logical sits in
    /// the layout, in pixels: through the pointer maps (pPointerMap) of the
    /// window chain, as the last frames drew them. Without maps, @p logical
    /// in pixels. The panes, their dividers and the panes' docks are found
    /// here; the chrome and the window's docks, drawn over the chains, at
    /// @p logical. Touches no GPU state.
    QPointF windowContentPixel(const QPointF& logical) const;
    /// The same, then through the pane chain of @p pane's host: where its
    /// cells, its docks and a popup over it are found. The pane chain's maps
    /// are at the rectangle that frames draw the pane at, which a split's
    /// motion eases. The cells, the docks and the popups are at the layout,
    /// as without maps: while a split eases, a hit is in between for a pack
    /// that moves the content.
    QPointF paneContentPixel(Pane* pane, const QPointF& logical) const;
    /// The pixel of windowContentPixel() that holds the point: where a
    /// divider is found.
    QPoint dividerPixel(const QPointF& logical) const;
    /// The pane whose content shows at @p logical: none outside the window,
    /// and none where no pane shows (between panes, over the tab bar's band).
    /// A window chain's map that sends the point out of the window finds
    /// the pane at that edge.
    Pane* paneShownAt(const QPointF& logical) const;
    /// The window below the tab bar, in pixels, with @p tabCount tabs (the
    /// current count when negative): what the docks and panes share.
    QRect windowArea(int tabCount = -1) const;
    /// Where the current tab's panes are laid out, in pixels, with
    /// @p tabCount tabs (the current count when negative).
    QRect paneArea(int tabCount = -1) const;
    /// The tree of @p pane's tab, laid out as it shows or would show, else null.
    SplitTree* laidOutTree(const Pane* pane);
    /// The window's size in pixels for a grid of @p cols x @p rows cells in
    /// one pane, with its padding and the docks around it (@p pane's and the
    /// window's) below the tab bar of @p tabCount tabs (the current count
    /// when negative). A tab_bar dock that fits at that size takes the
    /// place of the bar.
    QSize windowSizeFor(int cols, int rows, int tabCount, const Pane* pane) const;
    /// What the window's docks and @p pane's take beside the grid, in
    /// pixels, each at its size.
    QSize dockRoom(const Pane* pane) const;
    void resizeToPixels(const QSize& pixels);
    /// The smallest pane that splits, resizes and divider drags leave, in pixels.
    QSize minimumPaneSize() const;
    /// The width of a divider between panes, in pixels: one logical pixel.
    int dividerPixels() const;
    /// @p pane is drawn this frame: visible in the current tab, a card of
    /// the overview, or in the tab a tab switch is leaving.
    bool paneDrawn(const Pane* pane) const;
    /// @p pane (or the host of an overlay) has a place in the current tab's
    /// layout: not in another tab, not hidden by a zoom, laid out.
    bool paneLaidOut(const Pane* pane) const;
    void closePane(Pane* pane);
    /// Closes the panes that lost the window's session (Pane::leftSession)
    /// at once: the whole window when every pane did.
    void closeLostSessionPanes();
    void setFocusedPane(Pane* pane);
    void scheduleRender();
    void renderNow();
    void relayout();
    /// The panes' rectangles are from another window size, scale, font or
    /// padding than now, or from before a split or a tab switch.
    bool layoutStale() const;
    /// Lays the panes out now when a dock moved or the layout is stale, as
    /// the next frame would: for a caller that measures them before it.
    void ensureLayout();
    void setPaneZoom(Pane* pane);
    bool handleShortcut(QKeyEvent* e);
    void updateKeyMode();
    bool copyModeKey(QKeyEvent* e);
    /// Hands the key to the script holding the key mode, if one does.
    /// @p shortcut is set when a binding of the user's took it instead
    /// (cancel_overlay), so that its repeats are swallowed as a shortcut's.
    bool scriptKeyModeKey(QKeyEvent* e, bool& shortcut);
    void stopCopyMode();
    QPointer<Pane> m_copyPane;
    struct ScriptDialog
    {
        QString owner;
        QPointer<Pane> pane;
        ScriptReply reply;
        QString request;
    };
    std::optional<ScriptDialog> m_scriptDialog;
    void finishScriptDialog(bool accepted, const QString& value);
    /// The open script menu: its rows have the ids ScriptMenuBase + i, where
    /// items[i] is the { id, title } that the script gets.
    struct ScriptMenu
    {
        QString owner;
        ScriptReply reply;
        QString request;
        QVariantList items;
    };
    std::optional<ScriptMenu> m_scriptMenu;
    /// Answers the open script menu with its row @p row (a menu id), or
    /// with "cancelled" for -1.
    void finishScriptMenu(int row);
    struct ScriptAppearance
    {
        QString owner;
        QPointer<Pane> pane;
        QVariantMap values;
        QString status, tab;
        quint64 order = 0;
    };
    std::vector<ScriptAppearance> m_scriptAppearance;
    quint64 m_scriptAppearanceOrder = 0;
    /// Scripts' docked areas at the window's edges.
    std::vector<std::unique_ptr<DockArea>> m_docks;
    /// The buttons pressed on a dock: their releases, and the moves while
    /// only they are held, are the dock's too.
    Qt::MouseButtons m_dockButtons;
    /// What is left of @p area once each dock that fits takes its edge;
    /// with @p rects, where each dock goes (empty when it does not fit);
    /// with @p tabBarPlaced, whether a tab_bar dock fits.
    QRect layoutDocks(QRect area, std::vector<QRect>* rects, bool* tabBarPlaced = nullptr) const;
    /// Places the docks for the window's size: returns the panes' area.
    QRect placeDocks();
    /// The panes' terminal options, for the docks too.
    void setDockOptions(const AfterglowVt::TerminalOptions& options);
    /// The dock at window logical point @p logical: a window's dock there,
    /// or a dock of the pane that shows there (paneShownAt()), where the
    /// pane's maps send the point.
    DockArea* dockAt(const QPointF& logical) const;
    /// The pixel of @p dock at @p logical, which its items and cells are
    /// found at: through the maps for a pane's dock (dockAt()).
    QPoint dockPixelOf(const DockArea& dock, const QPointF& logical) const;
    /// A plain left press at @p logical grabs a divider whose grab reaches
    /// into a pane's dock there, not the dock.
    bool dividerTakesDock(const QPointF& logical) const;
    /// The pane whose content shows at window logical point @p logical
    /// (paneShownAt()): not one whose dock is there.
    Pane* paneUnder(const QPointF& logical) const;
    /// How far from a divider a press still grabs it, pixels.
    int dividerTolerance() const;
    /// The framebuffer pixel that holds window logical point @p logical.
    QPoint dockPixel(const QPointF& logical) const;
    /// The cell of @p dock at @p pixel, also past its edges.
    QPoint dockCell(const DockArea& dock, const QPoint& pixel) const;
    /// A press on a dock: sends its item's click. False when no dock is there.
    bool pressDock(QMouseEvent* e);
    /// @p limited: the click counts toward the script's callback limit.
    /// @p at, window logical pixels, is where a tab menu opens after it.
    void emitDockClick(const DockArea& dock, const QString& item, const QString& button, bool limited,
                       const QPointF& at);
    void emitDockEvent(const DockArea& dock, const QString& handler, QVariantMap event, bool limited);
    /// The wheel over a dock: whole steps go to its script.
    void wheelDock(DockArea& dock, const QPoint& pixel, QWheelEvent* e);
    /// A dock by owner, id and pane (0 for the window's), or null when it
    /// is not in this window.
    DockArea* findDock(const QString& owner, const QString& id, quint32 pane) const;
    /// The first dock of the current tab's panes that shows, while no
    /// overview draws them as cards, for which @p match is true.
    template<typename Match>
    DockArea* firstShownPaneDock(Match&& match) const;
    /// The dock item under the pointer, by owner and id: a dock can go
    /// while the pointer is over it.
    struct DockHover
    {
        QString owner, dock, item;
        quint32 pane = 0; ///< the pane whose dock it is, or 0
        bool operator==(const DockHover&) const = default;
    };
    DockHover m_dockHover;
    /// Tells the scripts when the item under the pointer changes.
    void updateDockHover();
    /// The pointer left the hovered item: its script hears of it.
    void leaveDockHover();
    /// The docks of @p pane (of every pane and the window when null) go or
    /// stop showing here: their drag ends with "cancel", and their hovered
    /// item hears that the pointer left it.
    void dropDockPointer(const Pane* pane);
    /// Wheel travel over m_wheelDock that is not yet a whole step.
    QPoint m_dockWheel;
    DockHover m_wheelDock;
    /// A left-button drag that began on a dock item. It starts once the
    /// pointer has gone the drag distance from the press.
    struct DockDrag
    {
        QString owner, dock, item;
        quint32 pane = 0;
        QPointF from; ///< the press, window logical pixels
        bool started = false;
        /// What the last event told: the item and the cell under the pointer.
        QString over;
        QPoint cell;
    };
    std::optional<DockDrag> m_dockDrag;
    /// The pointer at @p pos while a dock drag is held: starts the drag,
    /// or tells its script of a new item or cell under the pointer.
    void moveDockDrag(const QPointF& pos);
    /// Ends the dock drag. A drag that started tells its script: "end" for
    /// a release at @p pos, "cancel" when the drag was cut off.
    void endDockDrag(bool released, const QPointF& pos = {});
    /// Where the last dock click was, window logical pixels: a tab menu
    /// that a script opens for it opens there. A new pointer gesture or the
    /// menu takes it.
    std::optional<QPointF> m_dockClickAt;
    /// Tells each dock's script where it shows, when that changed.
    void reportDockLayouts();
    void reportDockLayout(DockArea& dock);
    /// Whether @p dock is one of this window's and shows.
    bool showsDock(const DockArea* dock) const;
    /// A window dock with hide_in_overview while the overview shows, until
    /// its close has eased out: no pointer or assistive technology reaches
    /// it, and it fades with the overview (renderNow). It keeps its place,
    /// so the panes keep their size.
    bool hiddenByOverview(const DockArea& dock) const;
    /// Where the overview's cards show, in px: the window below the tab bar,
    /// less the window docks that stay over the overview.
    QRect overviewArea() const;
    /// overviewArea() less the strip of the chrome's bottom badges: where an
    /// overview pack draws its cards (terminal_panes.glsl's overviewArea()).
    QRect overviewCardArea() const;
    /// Tells the chrome where the overview's cards show (overviewArea()).
    void updateOverviewArea();
    /// Framebuffer pixels to global logical ones.
    QRect globalRect(const QRect& pixels) const;
    /// Removes @p owner's docks.
    void eraseDocks(const QString& owner);
    /// A dock came, went or moved: the next frame lays out the panes and
    /// the chrome again (finishDockMoves), once for every change before it.
    bool m_docksMoved = false;
    void finishDockMoves();
    /// A tab_bar dock shows, in place of the tab bar.
    bool tabBarReplaced() const;
    QVariantMap scriptOverrides(Pane* pane) const;
    void cancelKeyMode();
    KeyModes::State m_keyMode;
    QTimer m_keyModeTimer;
    QElapsedTimer m_keyModeClock;
    /// Presses the window took, by physical key, so their releases stay
    /// here too. True when a shortcut took it: its auto-repeats run the
    /// shortcut again, but for a script command and the actions of
    /// onceWhileHeld (handleShortcut), which run once for each press. A
    /// mode or the chrome took the others, and their auto-repeats go
    /// nowhere once the mode has closed.
    QHash<quint32, bool> m_consumedKeys;
    /// A press that reached a pane's program, with what its release needs.
    struct SentKey
    {
        QPointer<Pane> pane;
        int key = 0;
        QString text;
        quint32 nativeScanCode = 0;
        /// The terminal's name of the key at its press, which its release
        /// keeps when Keybinds.remapModifiers changes in between.
        AfterglowVt::Key terminalKey = AfterglowVt::Key::Text;
        std::uint64_t order = 0; ///< later presses have higher numbers
    };
    /// Presses that reached a pane's program, by physical key: the release
    /// goes to that pane whatever has the keyboard by then.
    QHash<quint32, SentKey> m_sentKeys;
    std::uint64_t m_sentKeyOrder = 0;
    /// Sends the release of every key in m_sentKeys to its pane now, and
    /// takes the keys: a drag takes the keyboard (QDrag::exec), and another
    /// window that takes the focus gets their releases.
    void releaseSentKeys();
    /// A mode holds the keyboard: the overview, URL mode, Unicode input,
    /// copy mode or a script's key mode. Input-method text does not reach
    /// the pane meanwhile.
    bool keyboardModeActive() const;
    /// Tells the input method to query the window again, after the keyboard
    /// owner or the terminal's text changed.
    void refreshInputMethod(Qt::InputMethodQueries queries = Qt::ImQueryAll);
    /// Tells the input method when a mode starts or stops holding the keyboard.
    void syncInputMethodEnabled();
    bool m_modeHeldKeyboard = false; ///< keyboardModeActive() as the input method last heard
    bool m_inputMethodDirty = false; ///< the focused pane's input pane's text changed since the last query
    /// The pane and its textGeneration() that last marked the input method's
    /// text dirty: a frame of an animated image does not.
    QPointer<Pane> m_inputMethodPane;
    std::uint64_t m_inputMethodText = 0;
    bool performAction(Action action);
    /// Choose Theme: the themes in a select dialog over @p pane. The chosen
    /// one goes to Colors.theme in the config file, which every window
    /// reloads. A failure is a notice.
    bool chooseTheme(Pane* pane);
    /// Packages…: the packages that ScriptHost finds, each on or off, in
    /// a chooser. A choice turns the package off, or on after a question
    /// that lists its permissions, in Scripts.packages of the config file.
    bool managePackages(Pane* pane);
    /// Opens a command output of @p pane in Terminal.pager, in a new tab: the
    /// last output, or output region @p region. A failure is a notice.
    /// Always true: the key or click is handled.
    /// Copy Command Output, Select Command Output or Show Command Output in
    /// Pager (@p item, a menu id) of @p output in @p pane.
    void actOnOutput(Pane* pane, std::uint64_t output, int item);
    bool showOutputInPager(Pane* pane, std::optional<std::uint64_t> region);
    void updateChrome();
    /// The command palette's list: every action but the palette itself and
    /// the end of a script key mode, then the script commands that have a
    /// palette title. Cancel Overlay shows only over an overlay, and Move
    /// Pane to Window and Detach Tab only when breakOutError lets them go.
    void updatePaletteActions();
    /// Starts a script command from the palette, a key or the menu, with no
    /// arguments. @p token by value: the list it comes from can change
    /// while the run starts.
    void runScriptCommand(QString token, Pane* pane, const QString& source);
    /// The script commands with a palette title, which the palette and the
    /// context menu list.
    QList<ScriptCommand> listedScriptCommands() const;
    /// The command that @p token ("<script>.<name>") names, if a script has it.
    std::optional<ScriptCommand> scriptCommand(const QString& token) const;
    /// The keys that run script command @p command, as the palette shows them.
    QStringList scriptCommandShortcuts(const QString& command) const;
    /// runAction for the window's own menu, which closed before its item
    /// runs: no refusal for an open prompt.
    bool actOnPane(Pane* pane, Action action);
    /// A prompt, a menu or a script dialog waits for its answer. The
    /// palette and the search are not prompts.
    bool chromePromptOpen() const;
    bool chromeVisible() const;
    /// Routes a pointer event to the chrome when it is over it (or the chrome
    /// holds a press). Returns true if the chrome took it.
    bool routePointerToChrome(QEvent* e, const QPointF& pos, bool press, bool release);
    void runSearch(const QString& query, int direction);
    /// Finds the link under the pointer while the link modifier is held and
    /// underlines it. True when the link changed, which sets the pointer's
    /// shape. @p modifiers are an input event's, without one the keyboard's.
    bool updateLinkHover(std::optional<Qt::KeyboardModifiers> modifiers = std::nullopt);
    /// The pointer for where it is: a link hand, the program's shape, or the default.
    void applyPointerShape();
    /// Shows @p pane for an assistive technology's action and lays its tab
    /// out. False when the pane is not this window's or the window does not
    /// accept accessible actions now.
    bool revealForAccessibility(Pane* pane);
    /// The chrome held the keyboard when it last changed: when it lets go,
    /// assistive technology hears that the focused pane has the focus again.
    bool m_chromeHeldKeyboard = false;
    bool m_accessibleExposed = false; ///< isExposed() as assistive technology last heard
    /// The cursor cell in window coordinates, for the input method's popup.
    QRectF inputMethodCursorRect() const;
    /// @p pane's cursor cell, window logical pixels.
    QRectF cursorCellRect(Pane* pane) const;
    QRectF m_reportedImeRect;
    void ringBell(Pane* pane);
    /// Plays Terminal.bellSound, at most once in Terminal.bellSoundInterval.
    void playBellSound();
    /// Starts the visual bell's flash over @p pane.
    void flashPane(Pane* pane);
    /// A key or input-method text went to the focused pane: the cursor
    /// stops blinking for a moment and the pointer may hide.
    void noteTyping();

    // Program status (OSC 7501)
    struct StatusView
    {
        QList<PaneStatusRecord> records; ///< cached, so drawing never locks the pane
        quint64 acknowledged = 0; ///< done and error records up to this serial were seen
        QHash<QString, int> lastStates; ///< id -> state, to notice changes worth a notification
        QElapsedTimer lastNotification; ///< steady, so a clock change cannot silence it
    };
    std::unordered_map<const Pane*, StatusView> m_statusViews;
    void paneStatusChanged(Pane* pane);
    /// The focused pane of an active window has been seen: its done and
    /// error records stop showing.
    void acknowledgeStatus();
    /// The most pressing record of @p pane: { state, progress, text }, or
    /// an empty map when nothing is worth showing.
    QVariantMap statusSummary(const Pane* pane) const;
    /// Taskbar progress and urgency across all windows.
    static void publishLauncherStatus();

    // Animation
    PaneMotion& motion(const Pane* pane);
    /// Scrolls a pane's view by @p rows (positive is back in history),
    /// eased when @p animate and scroll animation is on. Returns whether its
    /// place in the history changed: not at the top or bottom of it.
    bool scrollPane(Pane* pane, double rows, bool animate = true);
    /// More rows than any history: a scroll by it goes to the top or the bottom.
    static constexpr double ScrollToEnd = double(1L << 30);
    /// The rows of a page scroll of @p pane: all but one, which stays in view.
    static double pageRows(const Pane* pane)
    {
        return std::max(1, pane->rows() - 1);
    }
    /// Whether @p pane's view scrolls in history: not on the alternate
    /// screen of a full-screen program, which has none.
    static bool scrollsHistory(Pane* pane);
    /// Moves @p pane's view up to |@p count| prompts up (negative) or down,
    /// as far as there are; returns the jumps made.
    qint64 jumpPrompts(Pane* pane, qint64 count);
    /// Takes a move of @p pane's view by the terminal (output, typing) into
    /// @p m: the easing follows it.
    void followViewport(Pane* pane, PaneMotion& m);
    /// Shows the rows of @p m's scroll position in @p pane, sets its pixel
    /// shift and refreshes the snapshot. False while the pane holds its frame.
    bool applyScroll(Pane* pane, PaneMotion& m);
    /// Ends @p pane's scroll easing at its target now, with the snapshot of
    /// that place, for a mode that reads the rows as drawn.
    void settleScroll(Pane* pane);
    /// Advances a pane's motion and returns how to draw it; refreshes its
    /// snapshot. Sets @p animating when something is still moving.
    void preparePane(Pane* pane, const QRect& layoutRect, AfterglowRender::FrameBuilder::PaneParams& params,
                     bool& holding, bool& animating);
    void applySettings(const Settings& previous);
    /// The search highlight colours (Colors.searchMatch and the rest) for @p pane.
    void applySearchColors(Pane* pane);
    void applyShaders();
    void applyWindowEffects();
    void setUpQuickTerminal();
    /// Moves the quick terminal @p offset pixels out from its screen edge: 0
    /// shows all of it, and a negative offset puts that many pixel rows of it
    /// off screen.
    void setQuickOffset(int offset);
    /// The offset of the slide's frame now, with one pixel row on screen at least.
    int slideOffset() const;
    QMetaObject::Connection m_quickScreenWatch; ///< the quick terminal's screen changing size
    /// Encodes @p e for @p pane (the focused pane's input pane when null) and
    /// sends it. A release takes @p pressedAs, the terminal's name of the key
    /// at its press.
    void sendKey(QKeyEvent* e, Pane* pane = nullptr, std::optional<AfterglowVt::Key> pressedAs = std::nullopt);
    void paste(QClipboard::Mode mode);
    /// Pastes @p text into @p target, with the size limit and the question
    /// before an unsafe paste (Terminal.confirmUnsafePaste).
    void pasteText(Pane* target, const QByteArray& text);

    // Clipboard protocol (OSC 5522)
    void clipboardRequest(Pane* pane, const AfterglowVt::ClipboardRequest& request);
    void answerClipboardRead(Pane* pane, const AfterglowVt::ClipboardRequest& request,
                             std::string_view oneTimePassword = {});
    /// Who asks in a clipboard prompt, in words the program cannot disguise
    /// (@p name, else the pane's title), and where the pane is when it is
    /// not the one the user looks at.
    QString clipboardAsker(Pane* pane, const QString& name = {}) const;
    /// A program of @p pane asks to send or receive files with the file
    /// transfer protocol (OSC 5113, transfer @p token): the user answers.
    void askFileTransfer(Pane* pane, const QString& token, bool writing, const QStringList& paths, int total,
                         bool othersRefused);
    /// A program in @p pane wants to save a file (Pane::downloadRequested,
    /// question @p serial): Terminal.downloads decides, or the user does,
    /// before its data comes.
    void askDownload(Pane* pane, const QString& name, qint64 size, quint64 serial);
    /// A program asks for files (it2ul): a question, a file picker, then the
    /// archive, made off the GUI thread, as the pane's input.
    void askUpload(Pane* pane);
    // The dialogs of a question follow the pane to the window that it moves
    // to, and outlive this one: what they call after it is static.
    /// Makes the archive of @p paths, at most @p limit bytes, and answers
    /// @p pane with it.
    static void sendUpload(Pane* pane, const QStringList& paths, std::size_t limit);
    /// The file picker of Save As for download question @p serial of
    /// @p pane, in @p directory with @p name: the chosen path answers it,
    /// and a close without one refuses it.
    static void saveDownloadAs(Pane* pane, const QString& directory, const QString& name, quint64 serial);
    /// Save Scrollback: the file picker of a file for the text of @p pane's
    /// history and screen, which the pane writes there once chosen.
    static void saveScrollbackAs(Pane* pane);
    /// Writes the text of @p pane's history and screen to @p path, and
    /// tells of a failure, or of a text that its limit cut.
    static void writeScrollback(Pane* pane, const QString& path);
    /// A program's clipboard write (OSC 52 or 5522), as Terminal.clipboardWrite says.
    void clipboardWrite(Pane* pane, const AfterglowVt::ClipboardRequest& request);
    void writeClipboard(Pane* pane, const AfterglowVt::ClipboardRequest& request);
    /// Pastes as OSC 5522 when the program asked for paste events.
    bool sendPasteEvent(QClipboard::Mode mode);
    struct ClipboardGrant
    {
        bool oneTime = false;
        /// What the password allows: reads, writes, or both after two
        /// prompts, as kitty keeps them apart. A paste's grant only reads.
        bool reads = false;
        bool writes = false;
        /// A paste's grant reads only the buffer that was pasted.
        std::optional<bool> primary;
        /// A paste's grant expires: the program reads right after the paste.
        std::optional<std::chrono::steady_clock::time_point> expires;
    };
    /// Per pane: the passwords that the user allowed always, for reads or
    /// for writes of the clipboard, and the one-time passwords of pastes.
    std::unordered_map<const Pane*, QHash<QByteArray, ClipboardGrant>> m_clipboardGrants;
    struct PendingClipboardRead
    {
        QPointer<Pane> pane;
        AfterglowVt::ClipboardRequest request;
        bool write = false; ///< a write that Terminal.clipboardWrite "ask" holds
    };
    std::optional<PendingClipboardRead> m_pendingClipboardRead;
    void updateTitle();
    /// Mux.agentLabel for a window that shows an agent session, else empty.
    QString agentLabel() const;
    /// The badge of an agent session at the start of the tab bar
    /// (ChromeController::agentMarker), from Mux.agentLabel and
    /// Mux.agentColor, and the prefix of the title: none for a window that
    /// shows no agent session.
    void updateAgentMarker();
    void restartBlink();
    enum class ProblemSource {
        Config,
        Shaders
    };
    /// Shows what the config file (or the shader library) could not use as
    /// a notice, once for each new list, or @p again after a reload the user
    /// asked for.
    static void reportProblems(ProblemSource source, const QStringList& problems, bool again = false);

    QRect contentRect(const QRect& paneRect) const;
    /// The grid of @p pane drawn at @p paneRect: what its docks leave, less
    /// the padding.
    QRect contentRect(const Pane* pane, const QRect& paneRect) const;
    /// What @p pane's docks that show leave of @p paneRect, with them at the
    /// sizes that the last layout gave them, or what is left of @p paneRect. With @p rects, where each of
    /// them goes (empty when it does not show), in the order of docks().
    QRect paneDockArea(const Pane* pane, const QRect& paneRect, std::vector<QRect>* rects = nullptr) const;
    /// Lays out @p pane's docks in its layout rectangle @p paneRect, and
    /// tells their scripts. Returns what they leave.
    QRect placePaneDocks(Pane* pane, const QRect& paneRect);
    /// Lays out @p pane at @p paneRect: its docks, then its grid and its
    /// shell's size. An empty @p paneRect (a zoom hides the pane) hides its
    /// docks and keeps the size.
    void layoutPane(Pane* pane, const QRect& paneRect);
    /// layoutPane for a pane in a tab that does not show, in its tab's last
    /// layout.
    void layoutBackgroundPane(Pane* pane);
    /// @p pane's docks, drawn at @p shown, into @p out.
    void addPaneDocks(Pane* pane, const QRect& shown, std::vector<AfterglowRender::WindowRenderer::Pane::Dock>& out);
    /// placePaneDocks for each pane of tab @p tab, as its tree lays it out.
    void placeTabDocks(int tab);
    /// The pane docks' rectangles of placePaneDocks and addPaneDocks, kept
    /// from frame to frame.
    std::vector<QRect> m_paneDockRects;
    /// The scroll shift of @p pane's last frame (PaneMotion::scrollShift).
    float drawnScrollShift(const Pane* pane) const;
    /// Where window position @p pos (logical) is on @p pane's grid as the
    /// last frame drew it, in pixels from the grid's top left corner:
    /// through the pointer maps (paneContentPixel()).
    QPointF gridPixel(Pane* pane, const QPointF& pos) const;
    /// The same for @p pixel, a layout pixel of the window: no map.
    QPointF gridPixelAt(Pane* pane, const QPointF& pixel) const;
    /// @p pos is over @p pane's cells, not around them (the padding, or
    /// what a pack shows around a pane), where cellAt() clamps.
    bool overCells(Pane* pane, const QPointF& pos) const;
    /// The grid pixel that holds @p pos, clamped to the grid: for reports
    /// in pixels, as cellAt() for reports in cells.
    QPoint cellPixel(Pane* pane, const QPointF& pos) const;
    /// Cell under a window position, as the last frame drew the cells,
    /// clamped to the pane's grid.
    QPoint cellAt(Pane* pane, const QPointF& pos) const;
    /// The cell at grid pixel @p px (gridPixel()), clamped to the grid.
    QPoint cellOf(Pane* pane, const QPointF& px) const;
    /// Cell row under @p pos without clamping; negative above, >= rows below.
    int rawRowAt(Pane* pane, const QPointF& pos) const;
    void updateSelectionDrag();
    /// Starts a selection at @p pos of @p pane, as a press there does.
    void beginSelection(Pane* pane, const QPointF& pos, AfterglowVt::SelectionMode mode);
    /// Drags the selected text of @p pane out (QDrag, text/plain), and returns
    /// when the drop ends. False, with no drag, when the selection has no text.
    bool dragSelectionText(Pane* pane);
    void copySelection(bool toClipboard);
    /// Copy as HTML (copy_html): the selection as HTML with its colours, and
    /// as text. False without a selection.
    bool copySelectionAsHtml();
    /// Copies @p pane's new selection where Terminal.copyOnSelect says.
    void copyOnSelect(Pane* pane);
    bool sendMouse(Pane* pane, const QPointF& pos, int button, int action, Qt::KeyboardModifiers mods);
    /// Follows the pane whose cells are under the pointer at @p pos (none
    /// for a position outside the window, or over a dock or the chrome),
    /// and reports kitty's mouse leave to the one that it leaves. The
    /// callers leave it alone while a button is held: the pane that got the
    /// press keeps the pointer.
    void updatePointerPane(const QPointF& pos, Qt::KeyboardModifiers mods);
    /// The pointer is on no pane's cells now (it left the window, or its
    /// pane leaves the window): updatePointerPane() with the modifiers held.
    void leavePointerPane();

    AfterglowRender::GpuDevice& m_device;
    SettingsStore& m_settings;
    ShaderLibrary& m_shaders;
    ShaderControls m_shaderControls;
    QVariantMap m_sceneSample;
    qint64 m_sceneSampleMs = -1000;
    ScriptHost& m_scripts;
    AudioController& m_audio;
    /// Which chains read audio. An event chain counts only while it shows.
    struct AudioUse
    {
        bool alwaysOn = false; ///< layers, panes, window
        bool overview = false;
        bool tabTransition = false;
        bool paneEffects = false;
        bool overlayTransition = false;
        bool pushed = false; ///< a pack that a script pushed on a pane
    } m_audioUse;
    bool m_audioCapturing = false; ///< a chain that shows now reads audio
    /// Starts or stops audio capture for the chains that show now.
    void updateAudioCapture();
    bool m_readsMouse = false; ///< a chain reads the pointer: it moving is a frame
    bool m_configReadsMouse = false; ///< a configured chain reads the pointer
    QStringList m_paletteCommands; ///< the token of the command that palette id ScriptCommandBase + i runs
    ChromeController* m_controller = nullptr;
    std::unique_ptr<ChromeLayer> m_chrome;
    bool m_chromeGrab = false;
    std::unique_ptr<AfterglowRender::WindowRenderer> m_renderer;
    struct Tab
    {
        Tab()
        {
            static quint32 next = 1;
            id = next++;
        }
        quint32 id = 0; ///< process-lifetime identity, independent of tab position
        std::unique_ptr<SplitTree> splits;
        QPointer<Pane> focused;
        QString title; ///< set by the user; empty follows the focused pane
        /// What the user types into a pane of the tab goes to every pane of
        /// it (Action::ToggleSyncInput), as tmux's synchronize-panes.
        bool syncInput = false;
        /// Tab Color (Action::ChooseTabColor): one of TabColors, empty for none.
        QString color;
    };
    /// What the tab bar, scripts and control clients show for @p tab, whose shown pane
    /// is @p focused: the user's title or the pane's, with script suffixes.
    QString tabTitle(const Tab& tab, const Pane* focused) const;
    QString m_projectName;
    QString m_projectDirectory;
    std::vector<std::unique_ptr<Tab>> m_tabs;
    int m_currentTab = 0;
    // The current tab's tree and focused pane (focus is saved back on switch).
    SplitTree* m_splits = nullptr;
    QPointer<Pane> m_focused;
    const quint32 m_id;
    QSize m_layoutSize;
    double m_layoutDpr = 0;
    std::uint64_t m_layoutFontEpoch = 0;
    float m_layoutFontPoints = 0; ///< WindowRenderer::fontPoints() of the last layout
    QPoint m_lastMouseCell{-1, -1};
    QPointer<Pane> m_lastMousePane; ///< the pane m_lastMouseCell is in
    bool m_windowFocused = false;
    /// Some pane drew a translucent background (a cell colour or a script's
    /// opacity). It stays set, so content cannot rebuild the swapchain over and over.
    bool m_contentTranslucent = false;

    std::unique_ptr<FrameClock> m_clock;
    bool m_quick = false;
    bool m_effectsApplied = false;
    bool m_quickShown = false;
    int m_quickHeight = 0;
    /// The dialogs of the quick terminal's panes that are open (keepDialogOverPane),
    /// with the pane each one asks for.
    std::vector<std::pair<QPointer<QDialog>, QPointer<Pane>>> m_quickDialogs;
    bool m_quickOutForDialogs = false; ///< the quick terminal slid out for m_quickDialogs
    bool m_quickDialogAdded = false; ///< a dialog came to m_quickDialogs since settleQuickDialogs looked
    PhosphorAnimation::AnimatedValue<qreal> m_slide;
    std::unordered_map<const Pane*, std::unique_ptr<PaneMotion>> m_motion;
    /// A screenshot that waits for its frame (captureFrame).
    struct PendingCapture
    {
        CaptureScope scope = CaptureScope::Pane;
        QPointer<Pane> target;
        CaptureReply reply;
        std::uint64_t ticket = 0; ///< the renderer's, once the frame is asked for
        QDeadlineTimer deadline; ///< for the next frame
    };
    /// A bound on a failure, not a value to tune: a frame takes milliseconds,
    /// and a window that cannot draw (its surface is lost, the compositor
    /// sends it no frames) gives an error after this.
    static constexpr int CaptureTimeoutMs = 2000;
    std::vector<std::shared_ptr<PendingCapture>> m_pendingCaptures;
    /// Fires at the first deadline of m_pendingCaptures.
    QTimer m_captureTimer;
    /// Before a frame: asks the renderer to read it back for the captures
    /// that wait no more, and restarts the deadline of those that wait.
    void prepareCaptures();
    /// @p capture waits for the end of a tab switch, or of a move of its pane.
    bool captureWaits(const PendingCapture& capture) const;
    /// Cuts @p image, the frame drawn for @p capture.
    void captureDrawn(const std::shared_ptr<PendingCapture>& capture, const QImage& image);
    /// Gives @p capture its answer and forgets it.
    void finishCapture(std::shared_ptr<PendingCapture> capture, const QString& error, const QString& code,
                       const QImage& image = {});
    /// Answers every pending capture with @p error (not_shown).
    void abortCaptures(const QString& error);
    /// Answers the captures whose deadline has passed with failed.
    void expireCaptures();
    /// Starts m_captureTimer for the first deadline, or stops it.
    void armCaptureTimer();
    /// Where a pane just created by a split grows from.
    std::unordered_map<const Pane*, QRectF> m_growFrom;
    /// Rows each pane's history has taken in, at the last frame: a view
    /// that moved by as many rows was kept on its text, not scrolled.
    std::unordered_map<const Pane*, std::uint64_t> m_historyRows;

    QTimer m_blinkTimer;
    QTimer m_textBlinkTimer; ///< SGR 5 blinking, running only while some shows
    QTimer m_holdRetry; ///< a frame again when a pane's held frame times out
    qint64 m_holdWait = 0; ///< this frame: the milliseconds until the first held frame times out
    bool m_textBlinkOn = true;
    /// Tells each pane whether it can be seen (paneSeen) for mode 2033
    /// reports: a session pane through the daemon (setSessionVisible), as its
    /// replica never answers its program. Pane::setSeen hears it too, and
    /// the tab that a switch leaves while the window shows: their animated
    /// images run only then.
    void updatePaneVisibility();
    /// Whether the user can see @p pane: the window shows, and the pane is
    /// drawn in the current tab, or while the overview shows, on one of
    /// @p cards (overviewCards). The one rule of mode 2033 and of a
    /// notification for an unseen pane.
    bool paneSeen(const Pane* pane, const std::vector<Pane*>& cards) const;
    /// The panes that the overview draws as cards, none while it is closed.
    std::vector<Pane*> overviewCards() const;
    bool m_blinkOn = true;
    double m_wheelAccumulator = 0;
    QPointer<Pane> m_wheelPane; ///< the pane m_wheelAccumulator belongs to
    /// Scrolls @p pixels of a finger scroll (logical, as a touchpad reports
    /// them) in @p pane, as kitty reads a high-resolution scroll: its history
    /// by the pixels, or a wheel report to its program or an arrow key on
    /// the alternate screen for each row of distance. Mouse.touchScrollMultiplier
    /// scales the distance (only its sign for a program that reads the
    /// mouse). Returns whether the view moved or the program got something:
    /// not at the top or bottom of the history.
    bool scrollPixels(Pane* pane, double pixels, const QPointF& at, Qt::KeyboardModifiers modifiers);
    /// Wheel steps (120 units each) to @p pane: its program's wheel reports,
    /// or @p lines arrow keys on the alternate screen or rows of its history
    /// for each step.
    void scrollNotches(Pane* pane, double notches, const QPointF& at, Qt::KeyboardModifiers modifiers, int lines);
    /// The coast after a finger scroll (Mouse.momentumScroll). Each frame
    /// moves it to the frame's time (advanceMomentum), for as long as a wheel
    /// at m_momentumAt would reach m_momentumPane, on the screen (main or
    /// alternate) where the coast began, in a window that has the focus.
    MomentumScroll m_momentum;
    QPointer<Pane> m_momentumPane; ///< the pane of the gesture, and of its coast
    QPointF m_momentumAt;
    Qt::KeyboardModifiers m_momentumModifiers;
    bool m_momentumAltScreen = false;
    void advanceMomentum(bool& animating);
    void stopMomentum();
    /// Ends the coast of @p pane, whose view moves for another reason.
    void stopMomentumOf(const Pane* pane);
    /// One finger on a touchscreen, as kitty reads it: a tap clicks, a move
    /// scrolls (through the finger scroll path, so it coasts), and a finger
    /// held still for Mouse.touchSelectHold and then moved selects. Over the
    /// chrome, a dock or a divider, the finger is a mouse with its button
    /// held, as it was when Qt made mouse events of it.
    struct TouchGesture
    {
        enum class State {
            Idle,
            Pending,
            Scrolling,
            Selecting,
            Pointer,
            Ignored
        };
        State state = State::Idle;
        int id = -1;
        QPointF start;
        QPointF last;
        double downAt = 0;
        double pixelRest = 0; ///< below one pixel, for the next wheel event
    };
    TouchGesture m_touch;
    void touchScroll(const QPointF& at, double dy, Qt::ScrollPhase phase, Qt::KeyboardModifiers modifiers);
    /// A mouse event of the touch @p e, at @p at, with the left button.
    void touchMouse(const QTouchEvent* e, QEvent::Type type, const QPointF& at, Qt::MouseButton button,
                    Qt::MouseButtons held);
    /// Ends the gesture of m_touch: a button it holds goes up, and a scroll
    /// stops without a coast.
    void cancelTouch(const QTouchEvent* e);
    /// The chrome hears that no pointer is over it: its hover ends.
    void leaveChrome();
    Qt::MouseButtons m_reportedButtons;
    QPointer<Pane> m_reportedPane; ///< the pane whose program got the reported press
    QPointer<Pane> m_pointerPane; ///< the pane whose cells are under the pointer (updatePointerPane())
    QPoint m_pointerPanePixel; ///< the last position in its grid, in pixels
    Qt::MouseButtons m_overviewButtons; ///< the overview took their presses: it takes their releases

    // Links under the pointer (while the link modifier is held). Outside
    // the window, as before the pointer first enters it, it is (-1, -1).
    QPointF m_pointer{-1, -1};
    /// WindowRenderer::pointerMapSerial() when the pointer was last looked at.
    std::uint64_t m_pointerMapSerial = 0;
    /// A link on one row: an OSC 8 hyperlink run or a URL in the text.
    struct UrlSpan
    {
        int colStart = 0;
        int colEnd = -1; ///< inclusive
        std::uint32_t link = 0; ///< snapshot link index, 0 for detected text
        QString url;
    };
    static std::vector<UrlSpan> findUrls(const AfterglowRender::PaneSnapshot& snap, int row);
    /// A path in the text of one row, outside every span of @p urls.
    struct PathSpan
    {
        int colStart = 0;
        int colEnd = -1; ///< inclusive
        PathLinks::Location location; ///< as the text has it
    };
    static std::vector<PathSpan> findPaths(const AfterglowRender::PaneSnapshot& snap, int row,
                                           const std::vector<UrlSpan>& urls);

    // URL mode: every link on screen gets a label to type.
    struct UrlHint
    {
        QString label;
        QString url;
        int row = 0;
        int col = 0;
        QString action = {};
        QStringList command = {};
    };
    struct UrlMode
    {
        bool active = false;
        bool copy = false;
        QPointer<Pane> pane;
        std::vector<UrlHint> hints;
        QString typed;
        std::uint64_t generation = 0;
        /// Labels found on a held frame (DEC 2026, a prompt redraw), older
        /// than the terminal: the next frame taken closes them.
        bool held = false;
    } m_urlMode;
    std::shared_ptr<std::atomic<bool>> m_hintCancel;
    void startHints();
    void activateHints(std::vector<UrlHint> hints, bool copy);
    void startUrlMode(bool copy);
    void stopUrlMode();
    void showUrlHints();
    void urlModeKey(QKeyEvent* e);

    struct Overview
    {
        bool open = false;
        QPointer<Pane> highlighted;
        /// The pane that the highlight last left, since the overview opened:
        /// a pack fades the highlight from it (highlightOrigin()).
        QPointer<Pane> movedFrom;
        QPointer<Pane> original; ///< focused when the overview opened
        /// Each tab's zoomed pane when the overview opened: the overview
        /// shows every pane, and closing zooms these tabs again.
        std::vector<QPointer<Pane>> zoomed;
        PhosphorAnimation::AnimatedValue<qreal> amount; ///< 0 flat, 1 open
        PhosphorAnimation::AnimatedValue<qreal> position; ///< the highlight, counting on past the last card
        qreal positionTarget = 0; ///< where it heads: equals the highlighted index modulo the cards
        std::optional<std::chrono::steady_clock::time_point> changedAt;
        std::optional<std::chrono::steady_clock::time_point> movedAt;
        /// The seeds of the open or close and of the highlight's move: new
        /// for a motion that starts at rest, kept by one that goes on from a
        /// motion that still runs (uPaneSeeds.xy).
        float changeSeed = 0;
        float moveSeed = 0;
        bool wasShowing = false; ///< showing at the last frame
    } m_overview;
    /// A curve resolved from its setting once per spec.
    struct CurveCache
    {
        QString spec;
        std::shared_ptr<const PhosphorAnimation::Curve> curve;
    };
    CurveCache m_overviewCurve;
    CurveCache m_splitCurve;
    CurveCache m_cursorCurve;
    CurveCache m_scrollCurve;
    CurveCache m_bellCurve;
    CurveCache m_quickCurve;
    /// @p fallback is the setting's default, used when @p spec is not a curve.
    PhosphorAnimation::MotionSpec<qreal> motionSpec(const QString& spec, int durationMs, CurveCache& cache,
                                                    const char* setting, const QString& fallback = {});
    /// Another tab's panes for the renderer, prepared as visible panes are;
    /// only those in @p only when it is given.
    AfterglowRender::WindowRenderer::OverviewTab prepareOtherTab(int tab, const std::vector<Pane*>* only,
                                                                 std::uint8_t backgroundAlpha, bool& holding,
                                                                 bool& animating);
    // A tab switch (Shaders.tabTransition): the tab being left keeps drawing
    // until the new one has arrived.
    struct TabTransition
    {
        quint32 from = 0; ///< the tab being left, by id
        float direction = 1;
        PhosphorAnimation::AnimatedValue<qreal> progress;
        std::optional<std::chrono::steady_clock::time_point> startedAt;
        float seed = 0; ///< new for each switch: each one starts from the tab being left
    } m_tabTransition;
    CurveCache m_tabCurve;
    bool m_tabTransitionAvailable = false; ///< Shaders.tabTransition compiled
    /// Shaders.overlayTransition compiled: without it an overlay switches at once.
    bool m_overlayTransitionAvailable = false;
    /// Starts the fade of @p host's overlay toward @p target (1 in, 0 out),
    /// from where a fade under way is; none without the transition.
    void startOverlayFade(Pane* host, qreal target);
    void startTabTransition(int from, int to);
    /// The seed of an event that starts a motion (iLegSeed's rule): a motion
    /// that @p continues one that still runs keeps that one's @p seed, and any
    /// other draws a new one.
    static void keepOrDrawSeed(float& seed, bool continues);
    // Panes opening and closing (Shaders.paneEffects).
    struct PaneOpening
    {
        std::chrono::steady_clock::time_point at;
        int edge = 0; ///< 1 left, 2 top, 3 right, 4 bottom
        float seed = 0;
    };
    QHash<const Pane*, PaneOpening> m_paneOpening;
    struct ClosingPane
    {
        std::shared_ptr<AfterglowRender::PaneSnapshot> snapshot; ///< its last frame
        QRect rect;
        QPoint contentOrigin;
        /// Its docks' last frames, and where they were drawn.
        std::vector<std::pair<std::shared_ptr<AfterglowRender::PaneSnapshot>, QRect>> docks;
        std::chrono::steady_clock::time_point at;
        quint32 tab = 0; ///< the tab it closed in, by id
        std::uint8_t backgroundAlpha = 255; ///< with the pane's script override
        float seed = 0;
        std::array<AfterglowRender::FrameBuilder::PaneParams::Signal, 8> signals{};
        AfterglowRender::ShaderParameterMap shaderParameters;
    };
    std::optional<ClosingPane> m_closingPane;
    struct PaneContext
    {
        int kind = 0; ///< 0 here, 1 remote, 2 elevated, 3 a container
        std::chrono::steady_clock::time_point at; ///< when it last changed
        int previous = 0; ///< the kind before that change
        float seed = 0; ///< the seed of that change; 0 before the first
    };
    QHash<const Pane*, PaneContext> m_paneContext;
    QHash<const Pane*, PaneOrigin> m_paneOrigin;
    struct PanePulse
    {
        std::chrono::steady_clock::time_point at;
        int durationMs = 0;
        int effect = 0;
        int color = 0;
        float seed = 0;
    };
    QHash<const Pane*, PanePulse> m_panePulse;
    struct ScriptKeyMode
    {
        QString owner;
        QString label;
        QPointer<Pane> pane;
        /// Started while the overview was open: it drives the overview, and
        /// closing the overview (a click, a script) ends it.
        bool withOverview = false;
    };
    std::optional<ScriptKeyMode> m_scriptKeyMode;
    /// While event() hands on a key event that Keybinds.remapModifiers made
    /// again: the event as it came, for the ways out of a script key mode.
    const QKeyEvent* m_physicalKeyEvent = nullptr;
    bool m_anyPaneAway = false; ///< this frame: some visible pane is not here
    bool m_paneEffectsAvailable = false; ///< Shaders.paneEffects compiled
    bool paneEffectsAllowed() const;
    /// How far an opening or a close that started at @p at has run, 0 to 1.
    float paneEffectProgress(std::chrono::steady_clock::time_point at) const;
    /// The same for a context change, which has its own duration.
    float contextChangeProgress(std::chrono::steady_clock::time_point at) const;
    /// Hands opening and closing panes to the renderer.
    void advancePaneEffects(bool& animating);
    bool m_paneEffectsShowing = false; ///< the last frame ran the pane effects chain
    /// Fills @p params with @p pane's context and pulse, for any pane drawn
    /// (the current tab, overview cards, the tab being left).
    void applyPaneEffectState(Pane* pane, AfterglowRender::FrameBuilder::PaneParams& params, bool& animating);
    /// The overlay over @p pane as it shows now, into @p wp: its grid fading
    /// in, or the last frame of one that ended fading out.
    void prepareOverlay(Pane* pane, const QRect& layoutRect, AfterglowRender::WindowRenderer::Pane& wp, bool& holding,
                        bool& animating);
    /// An overlay's fade, by its host: in after it opens, out after it ends.
    struct OverlayFade
    {
        PhosphorAnimation::AnimatedValue<qreal> progress;
        /// New for a fade that starts at rest, kept by one that turns a fade
        /// that still runs (uOverlayTransition.y).
        float seed = 0;
        /// The last frame of an overlay that ended, while it fades out, and
        /// where it was when it was a popup.
        std::shared_ptr<AfterglowRender::PaneSnapshot> last;
        std::optional<OverlaySpec::Placement> lastPopup;
        std::string lastTitle; ///< UTF-8, as the border shows it
        /// prepareOverlay advanced it in the frame that is being built.
        bool advanced = false;
    };
    /// A popup's grid at @p placement in its host's grid, drawn at @p origin
    /// (the host's cell 0,0), with @p title (UTF-8) in its border, into
    /// @p shown.
    void preparePopup(const OverlaySpec::Placement& placement, const std::string& title, QPoint origin,
                      AfterglowRender::WindowRenderer::Pane::Overlay& shown) const;
    std::unordered_map<const Pane*, OverlayFade> m_overlayFades;
    CurveCache m_overlayCurve;
    /// The unfocused dim (when @p dim) and the dividers of a pane drawn at
    /// @p shown, as the window draws them for the current tab: colour
    /// rectangles for the renderer, not a PaneOverlay.
    void addPaneShading(std::vector<std::pair<QRect, std::uint32_t>>& shading, const QRect& shown, bool dim,
                        const QVariantMap& overrides) const;
    /// Advances the tab switch and hands it to the renderer.
    void advanceTabTransition(std::uint8_t backgroundAlpha, bool& holding, bool& animating);
    bool m_overviewAvailable = false; ///< Shaders.overview compiled
    /// The overview pack draws each tab as a picture of its layout
    /// (ShaderProgram::overviewByDirection()): the arrow keys go by direction.
    bool m_overviewByDirection = false;
    double m_overviewWheel = 0; ///< wheel travel (120 for a step) not yet a whole step
    /// The overview's cards: while it shows, every tab's panes in tab order,
    /// then layout order; otherwise the current tab's.
    std::vector<Pane*> overviewPanes() const;
    /// Where each of overviewPanes() is in its tab, for the arrow keys of an
    /// overview that goes by direction.
    std::vector<OverviewCard> overviewLayout() const;
    /// The card under @p pos (window logical pixels) when a fresh answer from
    /// the overview pack (pOverviewCard) has arrived for that point; empty
    /// when none is fresh (not picked yet, or the deck moved since).
    std::optional<int> overviewCardUnder(const QPointF& pos) const;
    /// Marks the cached overview card pick stale and, when the pointer is in
    /// the window, asks the pack for a fresh one without moving the highlight.
    void invalidateOverviewPick();
    /// Asks the overview pack for the card under the pointer: @p moveHighlight
    /// is true for pointer movement (hover) and false for refreshes while cards
    /// move under a resting pointer.
    void requestOverviewCardPick(bool moveHighlight, bool force = false);
    /// Takes the pick that arrived, updates the pointer shape, and moves the
    /// highlight when the pick was triggered by pointer movement.
    void pollOverviewCardPick();
    /// Moves the highlight under the pointer of the overview.
    void hoverOverview(const QPointF& pos);
    /// The last card that the overview pack found at a point, in device pixels.
    struct OverviewPick
    {
        QPointF point;
        int card = -1;
    };
    std::optional<OverviewPick> m_overviewPick;
    /// True when m_overviewPick reflects the deck's current layout and frame.
    bool m_overviewPickFresh = false;
    /// The point (device pixels) and serial of the last requested pick.
    std::optional<QPointF> m_overviewPickPoint;
    std::uint64_t m_overviewPickSerial = 0;
    /// Serial of the latest pick applied to m_overviewPick.
    std::uint64_t m_overviewAppliedSerial = 0;
    /// True when pointer movement asked for a pick whose arrival should move
    /// the highlight; false for refreshes under a resting pointer.
    bool m_overviewHoverPending = false;
    /// Earliest pick serial allowed to move the highlight for the current
    /// hover sequence (raised after keyboard/wheel navigation).
    std::uint64_t m_overviewHoverSinceSerial = 0;
    /// A press that came where no fresh pick existed (a tap, or a press while
    /// cards are moving): the card there is chosen when its exact pick arrives.
    std::optional<QPointF> m_overviewChooseAt;
    std::uint64_t m_overviewChooseSerial = 0;
    /// Whether the previous frame had the overview animating, so one settled
    /// refresh pick runs as soon as motion ends.
    bool m_overviewWasMoving = false;
    /// The panes of the overview on the previous frame, to detect additions or
    /// removals that move the cards under a resting pointer.
    std::vector<Pane*> m_overviewLastPanes;
    /// Applies the pane's script overrides (backgroundOpacity, cursorBlink)
    /// over the window's @p backgroundAlpha, and returns all of them.
    QVariantMap applyScriptOverrides(Pane* pane, AfterglowRender::FrameBuilder::PaneParams& params,
                                     std::uint8_t backgroundAlpha) const;
    void layoutOtherTabs();
    /// Focuses @p chosen and closes; nullptr cancels back to the original pane.
    void closeOverview(Pane* chosen);
    /// Zooms the tabs that were zoomed when the overview opened again, a
    /// tab that holds @p target on the target.
    void restoreOverviewZooms(Pane* target);
    /// Highlights card @p index, the short way round, or in @p direction (1
    /// forward, -1 back) when it is given.
    void moveOverview(int index, int direction = 0);
    /// Moves the highlight as the arrow key of @p direction does: to the
    /// card in that direction when the pack draws the tabs' layouts
    /// (m_overviewByDirection), otherwise to the next or the previous card,
    /// or to the first card of the next or the previous tab.
    void moveOverviewToward(SplitTree::Neighbor direction);
    /// The overview stopped showing (its close eased out): the window docks
    /// that it hid show again.
    void overviewHidden();
    /// Tells assistive technology of the window docks that hide in the
    /// overview, which went or came.
    void overviewDocksChanged();
    /// The cards were @p before and changed order (a tab moved): the deck
    /// counts its position in the new order, so the card in front stays.
    void rebaseOverview(const std::vector<Pane*>& before);
    void overviewKey(QKeyEvent* e);
    PhosphorAnimation::MotionSpec<qreal> overviewSpec();
    /// Advances the overview's motion. Closes it when its panes went away.
    /// Sets @p animating while it moves.
    void advanceOverview(bool& animating);

    // Unicode input: a codepoint typed in hex.
    std::optional<QString> m_unicodeInput;
    void showUnicodeInput();
    /// Ends Unicode input, when it is open, without inserting anything.
    void stopUnicodeInput();
    void unicodeInputKey(QKeyEvent* e);

    struct LinkHover
    {
        QPointer<Pane> pane;
        std::uint32_t link = 0; ///< snapshot link index (OSC 8)
        int row = -1; ///< a detected URL's or path's cells
        int colStart = 0;
        int colEnd = -1;
        QString url; ///< for a path, its file:// URL
        /// The version of the snapshot it was found in: output or a scroll
        /// since moves the text under it (refreshLinkHover).
        std::uint64_t version = 0;
        /// A path's absolute location; its path is empty for a URL.
        PathLinks::Location file;
        bool directory = false;
        QString workingDirectory; ///< the pane's, for Links.openFilesWith
    } m_hover;
    /// Finds the link under the pointer again when @p pane's snapshot is
    /// not the one m_hover was found in. After the pane's refreshSnapshot.
    void refreshLinkHover(Pane* pane);
    /// The link under @p pos in @p pane, if any: an OSC 8 link, a URL in the
    /// text, or a path in the text that a check found, only over its cells
    /// (overCells()). A path that has no check yet starts one, and the hover
    /// updates when it ends.
    LinkHover linkAt(Pane* pane, const QPointF& pos) const;
    /// The link at @p cell of @p pane, if any, as linkAt() finds it.
    LinkHover linkAtCell(Pane* pane, const QPoint& cell) const;
    /// The path in the text under @p pos in @p pane, resolved and not yet
    /// checked, with its cells, only over its cells. None when there is none,
    /// when Links.detectPaths is off, or when the pane's files are on another
    /// machine (Pane::localPathDirectory).
    std::optional<LinkHover> pathAt(Pane* pane, const QPointF& pos) const;
    /// pathAt() of @p cell of @p pane.
    std::optional<LinkHover> pathAtCell(Pane* pane, const QPoint& cell) const;
    /// Opens the path under @p pos in @p pane once a check finds it. False
    /// when there is no path there, or one that is known to be missing.
    bool openPathWhenFound(Pane* pane, const QPointF& pos);
    /// Opens @p link: a path with Links.openFilesWith, else as a URL.
    void openHoveredLink(const LinkHover& link);
    /// Opens the file or directory @p file (absolute) with Links.openFilesWith,
    /// or as its file:// URL.
    void openPath(const PathLinks::Location& file, bool directory, const QString& workingDirectory);
    /// Runs @p open for @p target when its scheme is in Links.schemes, else
    /// after the user agrees.
    void confirmOpen(const QUrl& target, std::function<void()> open);
    PathLinks::Checker* m_pathChecker = nullptr;
    /// The right-click menu, at @p pos (logical pixels), with @p link, the
    /// link it opens and copies, if any.
    void openContextMenu(const QPointF& pos, const LinkHover& link);
    /// Whether the check item of @p action is on for @p pane, as the menu
    /// and the palette show it; nothing for an action that is not a check item.
    std::optional<bool> actionChecked(Action action, const Pane* pane) const;
    /// Opens @p url with Links.openWith, or the desktop's handler.
    void openLink(const QString& url);
    /// Opens Links.searchUrl for the selected text of @p pane.
    void searchWeb(Pane* pane);
    /// The link modifier (Links.modifier) is in @p modifiers, or none is
    /// needed. Without @p modifiers, the keyboard's as Keybinds.remapModifiers
    /// makes them.
    bool linkModifierHeld(std::optional<Qt::KeyboardModifiers> modifiers = std::nullopt) const;
    /// The modifiers after the key of @p e, a key event that this window
    /// handles now, remapped or as it came (modifiersAfter()).
    Qt::KeyboardModifiers modifiersAfterKey(const QKeyEvent* e) const;
    LinkHover m_menuLink; ///< the link the menu was opened on
    /// The directory of the pane of the menu for Open File Manager Here, as the menu found it.
    QString m_menuDirectory;
    /// The command output where the menu opened, for its Command Output items.
    std::optional<std::uint64_t> m_menuOutput;
    /// Where the right button went down, while it is down.
    std::optional<QPointF> m_rightPressAt;
    /// The open menu opened while the right button was down: its release
    /// after a drag chooses the item under it.
    bool m_menuFromPress = false;
    QStringList m_menuCommands; ///< the token of the command that menu id MenuScriptBase + i runs
    /// The pane the context menu was opened on: its items act on it, even
    /// when the focus moved while the menu was open.
    QPointer<Pane> m_menuPane;
    /// Tab::id of the tab the last menu was opened on: the tab of a tab
    /// menu, the current tab of a pane menu (its Tab submenu), 0 for none. A
    /// dismissed menu leaves it set, which is harmless: closing a closed menu
    /// does nothing. An id, not an address: a tab created after a move can
    /// reuse a freed one.
    quint32 m_menuTab = 0;
    /// What the open title prompt renames: a pane, or (pane null) the tab
    /// with this Tab::id (0: none).
    QPointer<Pane> m_titlePane;
    quint32 m_titleTab = 0;
    bool m_titleSession = false; ///< the title prompt asks for the session's name
    quint32 m_lastTab = 0; ///< Tab::id of the tab shown before the current one, for Action::LastTab
    bool m_titleWindow = false; ///< the title prompt asks for the window's title
    /// Panes that notify when their next command finishes.
    QSet<const Pane*> m_notifyOnFinish;
    QByteArray m_pendingPaste;
    QPointer<Pane> m_pendingPastePane;
    QString m_fixedTitle; ///< afterglow --title
    /// The next pane that createPane starts stays open after its program
    /// exits: afterglow --hold for the first pane, each pane of a restored
    /// project that asks for it, and PaneLaunchOptions::hold
    /// (setNextPaneLaunch).
    bool m_holdNextPane = false;
    /// The standard input of the next pane that createPane starts:
    /// PaneLaunchOptions::input (setNextPaneLaunch).
    std::optional<std::string> m_inputNextPane;
    /// What the next pane that this window starts gets before its program
    /// starts, which may exit at once: PaneLaunchOptions::hold and input.
    /// A launch clears it after, as it may fail first.
    void setNextPaneLaunch(bool hold, std::optional<std::string> input);
    const QHash<QString, RestoredText>* m_restoredTexts = nullptr;
    /// What createPane gives the next pane before its program starts.
    std::optional<RestoredText> m_textNextPane;
    /// The opacity that `afterglow ctl set-opacity` chose for this window,
    /// until Window.backgroundOpacity changes (backgroundOpacity()).
    std::optional<double> m_opacityOverride;
    /// The size in pixels that setWindowState gives with the normal state,
    /// once the compositor makes the window normal.
    std::optional<QSize> m_sizeWhenNormal;
    std::function<void()> m_pendingConfirm; ///< what a confirm prompt goes ahead with
    QList<QPointer<Pane>> m_pendingConfirmPanes; ///< the panes the confirm prompt is about
    bool m_closeConfirmed = false; ///< the window may close without asking
    /// The mux session that the window shows, else null (WindowOptions::session).
    std::shared_ptr<MuxClient> m_session;
    QTimer m_sessionLayoutTimer;
    /// The session panes that moved since the last layout went (paneMoved),
    /// each once.
    std::vector<std::uint32_t> m_movedSessionPanes;
    /// tabsChanged tells only of a program's title, which the session's
    /// layout does not hold.
    bool m_programTitleChange = false;
    /// Panes close because they went to another session: their programs
    /// run on (breakOutOfSession).
    bool m_breakingOut = false;
    /// The panes whose break out waits for the daemon's answer
    /// (breakOutOfSession): no other break out takes them.
    QList<QPointer<Pane>> m_leavingPanes;
    /// The pane that the daemon started, or that moved in, which the next
    /// createPane shows (placeSessionPane).
    struct PlacingPane
    {
        std::uint32_t id = 0;
        /// Its program started for the placement (Pane::showSession).
        bool launched = false;
    };
    std::optional<PlacingPane> m_placingPane;
    /// The next createPane starts a program that a project does not save,
    /// and that the daemon of a session does not keep: the pager of a
    /// command's output (showOutputInPager), which reads a file that goes
    /// with it. In a session, the name of the pager, which runs under
    /// /bin/sh, as the pane's job.
    std::optional<QString> m_unsavedLaunch;
    /// The window's close ends nothing of its session: Afterglow quits
    /// (keepSessionOnClose).
    bool m_keepSession = false;
    /// A project opened into the session: the window's close ends nothing
    /// of it (keepSessionForProject).
    bool m_projectSession = false;
    bool m_closing = false; ///< closing()
    bool m_pointerHidden = false; ///< hidden while typing
    QElapsedTimer m_lastBellSound;
    std::optional<SplitTree::Divider> m_dividerDrag;

    // Selection dragging.
    QPointer<Pane> m_selectionPane;
    /// A press inside the selection (Mouse.dragSelection), held back: a move
    /// drags the text out, a release clicks where the press was.
    QPointer<Pane> m_textDragPane;
    QPointF m_textDragFrom;
    /// The pane whose selection a drag carries while it runs: no drop there.
    QPointer<Pane> m_textDragSource;
    bool m_textDragging = false; ///< dragSelectionText() is in QDrag::exec()
    /// The selection's press moved to another cell: its release is no click,
    /// even when output cleared the selection meanwhile.
    bool m_selectionDragged = false;
    QPointF m_dragPos;
    QTimer m_autoScroll;
    int m_clickCount = 0;
    QElapsedTimer m_lastClick;
    QPoint m_lastClickCell{-1, -1};
    QPointF m_lastClickAt; ///< where the last press was, for a series of clicks
    QPointer<Pane> m_lastClickPane; ///< the pane m_lastClickCell is in
};

} // namespace Afterglow
