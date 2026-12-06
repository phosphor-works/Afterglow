// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "GraphStrikes.h"
#include "ScriptPackage.h"
#include "ScriptPermissions.h"

#include <AfterglowRender/GraphCompiler.h>
#include <AfterglowRender/GraphProgram.h>

#include <PhosphorFsLoader/IScanStrategy.h>

#include <QChronoTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QVariantMap>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace PhosphorScripting {
class LuauEngine;
class LuauWatchdog;
} // namespace PhosphorScripting

namespace PhosphorFsLoader {
class WatchedDirectorySet;
}

namespace PhosphorPackages {
struct AppProfile;
}

namespace Afterglow {

class ScriptTasks;
struct ScriptGraphSpec;

/// Luau scripts that react to terminal events and add commands. Each script
/// runs in its own sandboxed engine with a heap cap and a time limit per
/// call. Handlers do not touch the terminal: they return effects, which the
/// host checks and rate limits. It keeps state, sleeps, logs, commands and
/// their runs itself, gives timers, processes and file reads to its tasks, and hands
/// the rest to @ref Callbacks::applyOwned or @ref Callbacks::apply.
///
/// The search path lists directories lowest priority first; a script with
/// the same id in a later directory, a package beside a file with the same
/// id, or a file whose name sorts later in the same directory replaces the
/// other one. Files ending in .d.luau are type definitions and are skipped.
/// Edits reload on the fly.
class ScriptHost : public QObject, private PhosphorFsLoader::IScanStrategy
{
    Q_OBJECT

public:
    struct EffectResult
    {
        QString error; ///< empty on success
        QVariantMap data;
        QString code; ///< stable error category, empty on success
        bool deferred = false; ///< completion is delivered asynchronously
    };

    /// A graph_frame whose writes wait for the next step of its graph.
    struct GraphWriteBatch
    {
        std::uint64_t serial = 0; ///< the order of the graph_frame effects of the host
        std::uint64_t bytes = 0;
    };

    struct Callbacks
    {
        /// The pane as scripts see it, empty if there is no such pane.
        std::function<QVariantMap(quint32 pane)> paneInfo;
        /// A detached snapshot of terminal metadata, without terminal text.
        std::function<QVariantMap()> state;
        /// Resolves generic actions to the same budget class as direct effects.
        std::function<bool(const QString& action)> structuralAction;
        /// Carries out a checked effect, preserving created object identities.
        std::function<EffectResult(const QVariantMap& effect)> apply;
        /// Owned UI/override operations, and effects whose result can come
        /// later. Completion is used only when deferred=true.
        std::function<EffectResult(const QString& owner, const QVariantMap&, std::function<void(EffectResult)>)>
            applyOwned;
        std::function<void(const QString& owner)> cleanup;
        /// A handler of the owner failed: whatever it holds must not trap the user.
        std::function<void(const QString& owner)> failed;
        /// Closes the dialogs and the overlays that the owner opened with
        /// request IDs that start with @p prefix: the effects that an ended
        /// run waited for.
        std::function<void(const QString& owner, const QString& prefix)> closeRunWaits;
        /// Command run @p run of the owner ended: what it held until its end
        /// (the shader packs that it pushed) goes.
        std::function<void(const QString& owner, quint64 run)> runEnded;
        /// Afterglow's own notice: on @p pane, or a desktop notification that
        /// belongs to no pane when it is 0 or has closed.
        std::function<void(quint32 pane, const QString& title, const QString& body)> notice;
        /// Whether the pane exists, without building its record. Without
        /// it, the host asks paneInfo.
        std::function<bool(quint32 pane)> paneExists;
        /// Whether a window shows mux session @p name, or opens to show it:
        /// mux_attach of such a session opens no window, and is not
        /// structural. Without it, mux_attach always is.
        std::function<bool(const QString& name)> muxSessionShown;
        /// Called with true when a running script handles on_mux_changed,
        /// and with false when none does any more: only then is the list of
        /// the mux daemon's sessions watched.
        std::function<void(bool wanted)> watchMuxSessions;
        /// The list of sessions as on_mux_changed gave it last, while the
        /// watch is on. A script that loads then gets it once.
        std::function<QVariantList()> muxSessions;
        /// What render graph @p graph did since the last call, for
        /// on_graph_frame: ran (bool), frame, time, canvas ({width,
        /// height}) and readback (the bytes of each buffer by name). Empty
        /// when no window holds the graph.
        std::function<QVariantMap(std::uint64_t graph)> graphFrame;
        /// The batches of graph_frame writes that wait for render graph
        /// @p graph, the oldest first.
        std::function<std::vector<GraphWriteBatch>(std::uint64_t graph)> graphWritesWaiting;
        /// Drops the waiting batch @p serial of render graph @p graph.
        std::function<void(std::uint64_t graph, std::uint64_t serial)> dropGraphWrites;
    };

    /// Where a command run's output goes. A run with no client (the palette,
    /// a key, the menu, `afterglow ctl action`) has no finished function: its
    /// stdout is dropped, and its stderr and a non-zero status show as a
    /// notification.
    struct CommandSink
    {
        /// Takes @p text for stdout or stderr, and calls @p sent once: with
        /// true once the text has gone to the client, which can be later (a
        /// client that reads slowly holds it back), or with false when the
        /// text is dropped (the client went, or cancelled). Returns false
        /// when the client has gone, or when the text cannot wait for a slow
        /// client (CommandSocket's cap on output that waits): the run is
        /// cancelled. The sink tells the client why itself.
        using Write = std::function<bool(const QString& text, std::function<void(bool delivered)> sent)>;
        Write output;
        Write error;
        std::function<void(int status)> finished;
        /// Whether text for stderr (@p error) or stdout goes to a client: a
        /// run with no client drops its stdout and keeps its stderr.
        bool toClient(bool error) const
        {
            return finished && (error ? this->error : output);
        }
    };

    struct CommandRequest
    {
        QString script;
        QString command;
        QStringList args;
        QString cwd; ///< empty: the pane's directory
        quint32 pane = 0;
        /// The client's stdin, for a command with stdin. CommandSocket
        /// refuses more than Scripts.commandStdinLimit: this is never cut.
        std::optional<QString> input;
        QString source; ///< shell, palette, key, menu, control or remote
        /// For source "remote": the host of the ssh session, ev.remote.host.
        /// Only a command that declares remote runs from there.
        QString remoteHost;
    };

    /// Scripts.command* and Control.allowRemoteReadText: see their
    /// descriptions in Settings.cpp. The defaults are those of Settings,
    /// which ConfigTest checks.
    struct CommandLimits
    {
        int timeoutMs = 600000;
        qint64 inputBytes = 1024 * 1024;
        int runs = 16;
        qint64 outputBytes = 16 * 1024 * 1024;
        /// A remote run may read pane text, and other handlers may write
        /// to it: its client is any process of the remote host.
        bool remoteReadText = false;
    };

    /// The time limits of a call are in ms of the CPU time of the thread that
    /// runs it (WatchdogClock::ThreadCpu), not of wall time.
    static constexpr int EventTimeoutMs = 20;
    /// Each part of a command handler, a package's on_load and migrate.
    static constexpr int CommandCallTimeoutMs = 100;
    static constexpr int MaxFailures = 5; ///< in a row, before a script is disabled
    static constexpr int MaxEffectsPerSecond = 20;
    /// dock effects, which have a budget of their own: a dock that follows
    /// the pointer or a clock must not use up the budget of the rest.
    static constexpr int MaxDockEffectsPerSecond = 60;
    /// Effects that create, close or move panes, tabs and windows (Kinds[]
    /// marks them), and the generic actions that do.
    static constexpr int MaxStructuralPer10s = 3;
    static constexpr int MaxEffectsPerCall = 64;
    static constexpr int MaxCommandArgs = 256;
    static constexpr int MaxCommandArgLength = 4096; ///< UTF-16 units of one argument
    static constexpr int MaxCommandCwdLength = 4096; ///< UTF-16 units of a run's directory
    /// The exit status of a run that ran out of time.
    static constexpr int CommandTimedOut = 124;
    /// Results, queued or each second, disable a script past these: a
    /// handler that answers each result with a new request loops without
    /// end. A script that requests every effect its budgets let it apply,
    /// in one pass of the event loop, must stay under them. The output of
    /// a run with a client that went out to it is not counted each second:
    /// the run's output limit and time limit bound it, and a command prints
    /// line by line. Output that no client takes is counted.
    static constexpr int MaxPendingResults = 128;
    static constexpr int MaxResultsPerSecond = 128;
    static_assert(MaxPendingResults > MaxEffectsPerSecond + MaxDockEffectsPerSecond);
    static_assert(MaxResultsPerSecond > MaxEffectsPerSecond + MaxDockEffectsPerSecond);
    /// Handler calls for one script each second, once for events and once
    /// for its timers and watchers: a title storm must not stop its timers.
    /// Keys, pointer clicks on docks, dock hovers, dock layouts, the start,
    /// end and cancel of a dock drag, on_load and the events of
    /// waitingEvent() are not counted: dropping one would lose a state that
    /// no later call tells again. Wheel turns, drag moves and accessibility
    /// presses on docks count.
    static constexpr int MaxCallbacksPerSecond = 64;
    /// Scripts.cpuBudget: CPU time of the handlers of one script in each second, in ms.
    static constexpr int DefaultCpuBudgetMs = 250;
    /// Seconds in a row in which a script used its whole CPU budget, before
    /// it is disabled. A second counts when it comes less than
    /// CpuOverrunGapMs after the one before.
    static constexpr int MaxCpuOverruns = 5;
    static constexpr int CpuOverrunGapMs = 3000;
    /// Calls that wait for CPU time before the script is disabled. The
    /// "CPU time" section of docs/SCRIPTING.md lists the calls that wait.
    static constexpr int MaxDelayedCalls = 256;
    static constexpr int MaxSleeping = 16;
    static constexpr int MaxSleepMs = 600000;
    static constexpr int MaxLogCharacters = 2048;
    static constexpr qint64 MaxScriptBytes = 1024 * 1024; ///< a single-file script
    /// The highest max_bytes of read_text and read_region, which Control also takes.
    static constexpr int MaxReadTextBytes = 1024 * 1024;
    /// The refusal of a max_bytes that is not a whole number from 1 to
    /// MaxReadTextBytes, in the same words wherever it is checked.
    static QString maxBytesError()
    {
        return QStringLiteral("max_bytes must be a whole number from 1 to %1").arg(MaxReadTextBytes);
    }
    /// The version of the terminal snapshot in ev.terminal, not of package state.
    static constexpr int SnapshotVersion = 1;
    static constexpr std::size_t MemoryCapBytes = 16u * 1024 * 1024;
    /// The kinds of effects that the host knows. A test checks each against
    /// the permission map (ScriptPermissions).
    static QStringList effectKinds();

    explicit ScriptHost(Callbacks callbacks, QObject* parent = nullptr);
    ~ScriptHost() override;

    /// afterglow/scripts in the system data directories, then
    /// ~/.local/share/phosphor-works/afterglow/scripts, then ~/.config/phosphor-works/afterglow/scripts.
    static QStringList defaultSearchPaths();
    /// The package library: afterglow/packages in the system data
    /// directories, then ~/.local/share/phosphor-works/afterglow/packages
    /// (PhosphorPaths::appPackagesSubdir). Its packages load only when
    /// setPackageStates() turns them on.
    static QStringList defaultLibraryPaths();
    void setStateDirectory(const QString& directory);
    void setSearchPaths(const QStringList& dirs);
    QStringList searchPaths() const
    {
        return m_searchPaths;
    }
    /// The directories of the package library, lowest priority first. A
    /// script or package of a search path wins an id clash with one of them.
    void setLibraryPaths(const QStringList& dirs);
    /// The directories of the installed packages: the store, its links and
    /// the lock file (packageProfile() by default). Each scan reads the lock
    /// file again.
    void setPackageProfile(const PhosphorPackages::AppProfile& profile);
    const PhosphorPackages::AppProfile& packageProfile() const;
    QStringList libraryPaths() const
    {
        return m_libraryPaths;
    }
    /// Scripts.packages: for each script or package ID, whether it is on. A
    /// package of the library loads only when it is on. A script or package
    /// of a search path loads unless it is off. @p approved is
    /// Scripts.packages.<id>.permissions: a package of the library loads only
    /// when it lists every permission that the package declares. A change
    /// scans again.
    void setPackageStates(const QHash<QString, bool>& states, const QHash<QString, QStringList>& approved = {});
    void setEnabled(bool enabled);
    bool isEnabled() const
    {
        return m_enabled;
    }
    /// Rescans the search path now instead of waiting for a file change.
    /// A test hook: the application relies on the file watches.
    void reload();

    /// The file of render graph strikes (GraphStrikes::defaultPath()). The
    /// first scan reads it: a strike from an earlier run applies from the
    /// start. Set it before scripts are enabled.
    void setGraphStrikesFile(const QString& path);
    /// Script @p script owns render graph @p graph: a lost device gives the
    /// script a strike when the graph ran then (strikeGraphs()). The graph
    /// effects record each graph that they make, and forget it when it ends.
    void setGraphOwner(std::uint64_t graph, const QString& script);
    void forgetGraphOwner(std::uint64_t graph);
    /// The GPU device was lost while @p graphs ran: their scripts get a
    /// strike. A graph with no owner here gives none.
    void strikeGraphs(const std::vector<std::uint64_t>& graphs);
    /// Gives each loaded script of @p ids a strike, with the hash of its
    /// source now.
    void strikeScripts(const QStringList& ids);
    /// Why script @p id cannot make render graphs: its strike, for the
    /// source that it has now. Empty with no strike.
    QString graphStrike(const QString& id) const;
    /// Removes every strike (afterglow ctl scripts --clear-strikes). @p cleared
    /// gets the IDs that had one. Returns the error of the file.
    QString clearGraphStrikes(QStringList* cleared = nullptr);

    /// Render graphs that one script holds at most, compiling or running.
    static constexpr int MaxGraphsPerScript = 16;
    /// The limits of graph_frame (docs/SCRIPTING.md, "Data each frame").
    /// At a limit the effect does nothing, and the diagnostics or the log
    /// tell, as it gives no result.
    static constexpr int MaxGraphFramesPerSecond = 120; ///< for each script
    static constexpr qint64 MaxGraphFrameBytes = 1024 * 1024; ///< in one graph_frame
    static constexpr qint64 MaxGraphBytesPerSecond = 8 * 1024 * 1024; ///< for each script
    /// The writes that wait for their graphs to run, for each script. Past
    /// it, the oldest whole graph_frame of the script goes.
    static constexpr qint64 MaxGraphWaitingBytes = 8 * 1024 * 1024;
    static constexpr int MaxGraphFrameUniforms = 48; ///< in one graph_frame
    /// What the GPU device gives to the render graphs of scripts: graph_caps
    /// reports it, and the graph effect checks specs against its limits.
    struct GraphDevice
    {
        AfterglowRender::GraphCaps caps;
        QString backend; ///< the QRhi backend, such as "Vulkan"
        std::uint64_t memoryLimit = 0; ///< Shaders.graphMemory, in bytes
        std::uint64_t memoryFree = 0; ///< what the graphs of every window leave of it
    };
    /// Where the graph effect reads the device. Without it, the limits of
    /// the API (GraphCaps{}) apply and graph_caps reports no backend.
    void setGraphDevice(std::function<GraphDevice()> device)
    {
        m_graphDevice = std::move(device);
    }
    /// The directories where #include <name> of a script graph resolves
    /// after the terminal contract: the shared/ folders of the pack locations.
    void setGraphIncludeDirs(std::function<QStringList()> dirs)
    {
        m_graphIncludeDirs = std::move(dirs);
    }
    /// The time that one script graph may take to compile on the worker
    /// (Scripts.graphCompileTime).
    void setGraphCompileTimeLimit(std::chrono::milliseconds limit);
    /// For tests: the compile of each script graph, on the worker
    /// (GraphCompiler::Compile). Set it before the first graph.
    void setGraphCompileForTest(AfterglowRender::GraphCompiler::Compile compile)
    {
        m_graphCompile = std::move(compile);
        m_graphCompiler.reset();
    }
    /// Render graph @p graph changed @p state (running, suspended, reset or
    /// ended) for @p reason: the window tells. The graph's script gets
    /// on_graph_state from a later pass of the event loop. An ended graph
    /// has no owner from now on.
    void graphChanged(std::uint64_t graph, const QString& state, const QString& reason);
    /// The ID of the script that holds render graph @p graph, compiling or
    /// running. Empty for none. A test hook.
    QString graphScript(std::uint64_t graph) const;
    /// Calls on_graph_frame for render graph @p graph now, as its
    /// frame_rate timer does, with the same drops. A test hook.
    void graphFrameTick(std::uint64_t graph);

    /// The loaded scripts' ids. A test hook; users see diagnostics().
    QStringList scriptIds() const;
    QVariantList diagnostics() const;
    /// Whether a script stopped running after repeated failures. A test hook.
    bool isDisabled(const QString& id) const;
    /// The commands of the running scripts: by script, and in a script
    /// the manifest's by name, then those of set_commands by name.
    QList<ScriptCommand> commands() const;
    void setCommandLimits(const CommandLimits& limits)
    {
        m_limits = limits;
    }
    const CommandLimits& commandLimits() const
    {
        return m_limits;
    }
    /// The key bindings that scripts get in ev.keybinds, in on_load and
    /// on_config_changed. Keys are in QKeySequence::PortableText.
    struct KeybindSnapshot
    {
        QString leader; ///< Keybinds.leader, empty when it is unset or does not work
        /// The chords of each script command, by "<script id>.<command>":
        /// its single keys, then its sequences and key table chords.
        QHash<QString, QStringList> scripts;
    };
    /// Whether an event of @p handler states news that no later call of it
    /// tells again: past the callback limit or the CPU budget, its call
    /// waits instead of being dropped. on_config_changed, on_mux_changed
    /// and on_overview_changed. on_key_mode_ended goes to one script
    /// through dispatchTo(), which does not count it.
    static bool waitingEvent(const QString& handler);

    /// Scripts.cpuBudget, in ms of handler CPU time in each second.
    void setCpuBudget(int ms)
    {
        m_cpuBudgetMs = ms;
    }
    /// For tests: stops the clock of the budget windows (callbacks, CPU
    /// time, effects, results) and moves it on by @p ms. From the first
    /// call, the windows move only with this call, so that a test does not
    /// depend on how fast the machine runs it.
    void advanceClockForTest(qint64 ms)
    {
        m_stoppedClock = clockMs() + ms;
    }
    /// Scripts.config: an object of options for each script or package ID.
    /// Each option replaces the one of the same name in the package's
    /// config (a shallow merge) in ev.config.
    void setScriptConfigs(const QVariantMap& configs)
    {
        m_scriptConfigs = configs;
    }
    /// The key bindings that ev.keybinds gives.
    void setKeybinds(const KeybindSnapshot& keybinds)
    {
        m_keybinds = keybinds;
    }
    /// Scripts.allowAgentSessions: whether mux_new can start an agent session.
    void setAllowAgentSessions(bool allowed)
    {
        m_allowAgentSessions = allowed;
    }
    /// The shader directories of loaded packages, by package ID.
    QMap<QString, QString> packageShaders() const
    {
        return m_packageShaders;
    }
    /// Shader settings loaded packages suggest: {package, key, ref}.
    QVariantList packageSuggestions() const;

    /// Starts a run of a command. Returns its handle, or 0 with @p error
    /// set; @p unknown says that there is no such script or command. The run
    /// can end, and @p sink finish, before this returns.
    quint64 startCommand(const CommandRequest& request, CommandSink sink, QString* error, bool* unknown = nullptr);
    /// Starts @p token ("<script id>.<command>") with no arguments and no
    /// client, as the palette, a key, the menu and `afterglow ctl action` do.
    /// Returns an error, or empty.
    QString runCommand(const QString& token, quint32 pane, const QString& source);
    /// Ends a run with @p status, and stops what its handler waits for. A
    /// handle that has ended already is ignored.
    void cancelCommand(quint64 run, int status, const QString& message = {});
    /// Calls @p handler (on_command_finished...) in every script that has it.
    /// The event's "pane" is filled in from @p pane.
    void dispatch(const QString& handler, quint32 pane, QVariantMap event = {});
    /// Calls @p handler in the script instance @p owner only (on_key). With
    /// @p limited, the call counts toward the callback limit like any event.
    void dispatchTo(const QString& owner, const QString& handler, quint32 pane, QVariantMap event = {},
                    bool limited = false);

Q_SIGNALS:
    void commandsChanged();
    /// Loaded packages' shader directories changed (packageShaders()).
    void packageShadersChanged(const QMap<QString, QString>& directories);
    /// After every effect, with the error if it was refused or failed. Tests
    /// observe effects through it.
    void effectApplied(const QString& script, const QVariantMap& effect, const QString& error);

private:
    struct Script;
    using ScriptPtr = std::shared_ptr<Script>;

    /// @p grant: what the script may do, which afterglow.host reports.
    ScriptPtr load(const QString& path, const QByteArray& source, const PermissionGrant& grant,
                   const ScriptPackage* package = nullptr) const;
    /// The call that runs now, which its effects belong to.
    struct CallContext
    {
        const Script* script = nullptr;
        quint64 run = 0; ///< the command run whose handler it is, 0 for none
        bool ended = false; ///< that run had ended before the call
        bool done = false; ///< the run's handler has returned
        /// The flows that the call registered: (flowsBefore, flowsAfter].
        qint64 flowsBefore = 0, flowsAfter = 0;
    };
    /// Runs a handler. @p run is the command run whose handler it is, 0 for none.
    void call(const ScriptPtr& script, const QString& function, const QVariantList& args, int timeoutMs,
              quint32 eventPane, quint64 run = 0);
    void applyResult(const ScriptPtr& script, const QVariant& result, quint32 eventPane);
    void applyEffect(const ScriptPtr& script, const QVariantMap& effect, quint32 eventPane);
    /// The graph effect after its checks: compiles @p spec on the worker,
    /// then gives the program to the window. The result comes then.
    /// @p remote: a handler of a remote run made it (readbacks need
    /// Control.allowRemoteReadText).
    EffectResult startGraph(const ScriptPtr& script, ScriptGraphSpec spec, quint32 pane, quint64 run, bool remote,
                            const QString& request, quint32 eventPane);
    /// The graph_update effect after its checks: compiles @p spec on the
    /// worker, then the window puts it in the place of live graph @p graph.
    EffectResult updateGraph(const ScriptPtr& script, std::uint64_t graph, ScriptGraphSpec spec, const QString& request,
                             quint32 eventPane);
    /// The graph_frame effect after its checks: the limits of the script,
    /// then the window takes the values and the writes.
    EffectResult applyGraphFrame(const ScriptPtr& script, std::uint64_t graph, const QVariantMap& uniforms,
                                 const QVariantList& writes, qint64 bytes);
    /// The spec that a graph runs from now: its frame_rate timer and what
    /// graph_frame checks against.
    void acceptGraphSpec(std::uint64_t graph, const ScriptGraphSpec& spec);
    GraphDevice graphDevice() const;
    AfterglowRender::GraphCompiler& graphCompiler();
    QVariantMap state() const;
    QVariantMap effectiveConfig(const Script& script) const;
    /// ev.keybinds of script @p scriptId: the leader, and its commands' chords by command name.
    QVariantMap keybindsEvent(const QString& scriptId) const;
    /// Tells watchMuxSessions whether a running script handles on_mux_changed, when that changed.
    void updateMuxWatch();
    /// @p counted: whether it counts toward MaxResultsPerSecond.
    void queueResult(const ScriptPtr& script, const QString& request, const QString& kind, const EffectResult& result,
                     quint32 eventPane, int timeoutMs, bool counted = true);
    /// Where a deferred effect's completion goes: counted, then queued as its result.
    /// @p logged: whether a failure also reaches the log, as one of the window's
    /// effects does. A task's failure (an exec that exits non-zero) is a result
    /// that scripts expect, and only counts.
    std::function<void(EffectResult)> completion(const ScriptPtr& script, const QString& request, const QString& kind,
                                                 quint32 eventPane, bool logged);
    bool withinBudget(Script& script, const QString& kind, bool structural);
    /// Counts a handler call against the script's callback budget: the one
    /// for events, or for @p task the one for its timers and watchers. An
    /// event of a script that used its CPU budget is refused. A timer's or a
    /// watcher's call is not: it waits in defer.
    bool admitCallback(Script& script, bool task = false);
    /// The script's handler CPU time in the last second, in ns.
    qint64 cpuUsed(Script& script) const;
    bool cpuRoom(Script& script) const
    {
        return cpuUsed(script) < qint64(m_cpuBudgetMs) * 1000000;
    }
    /// Runs @p work now, or once the script is within its CPU budget again,
    /// after the calls that wait before it.
    /// @p work learns whether it waited: its event's snapshot is old then.
    void defer(const ScriptPtr& script, std::function<void(bool waited)> work);
    void drainDelayed(const ScriptPtr& script);
    /// When a call waits for CPU time: counts a second that used the whole
    /// budget, and disables a script that does so too many seconds in a row.
    void noteCpu(const ScriptPtr& script);
    /// The clock of the budget windows, in ms: m_clock, or the clock that
    /// advanceClockForTest() stopped.
    qint64 clockMs() const
    {
        return m_stoppedClock ? *m_stoppedClock : m_clock.elapsed();
    }
    /// Whether the pane exists, cheaply when the window can tell.
    bool paneExists(quint32 pane) const;
    /// The event's pane: its record, or only its id once it has closed.
    QVariantMap eventPane(quint32 pane) const;
    /// Stops a script at run time and withdraws what it contributes.
    /// @p reason ends its runs.
    void disable(const ScriptPtr& script, const QString& reason);
    void announceCommands(const QList<ScriptCommand>& before);
    /// Ends the run @p handle of @p script. @p message goes to its stderr.
    /// @p waiting: its handler may still wait. What it waits for then
    /// stops, and it resumes once with "cancelled", in a later pass of the
    /// event loop: the run can end inside an effect of a handler.
    void finishRun(const ScriptPtr& script, quint64 handle, int status, const QString& message, bool waiting);
    /// Writes to a run's stdout or stderr, within Scripts.commandOutputLimit.
    /// The result is deferred when @p sent will report it: once the text
    /// has gone, or was dropped.
    EffectResult writeRun(const ScriptPtr& script, quint64 handle, const QString& text, bool error,
                          std::function<void(bool delivered)> sent);
    /// Stops the sleeps of @p script whose request IDs start with @p prefix.
    void stopSleeps(Script& script, const QString& prefix);
    /// An ended run's handler that still runs: it resumed with "cancelled".
    bool endedRun(const Script& script, quint64 run) const;
    void publishPackageShaders();
    /// Creates or drops the directory set to match m_enabled.
    void applyEnabled();
    /// Loads the scripts in @p directories, which are ordered lowest priority
    /// first, and returns the files and package folders to watch. The scan
    /// visits candidates highest priority first: the first to claim an id keeps it.
    QStringList performScan(const QStringList& directories) override;
    void retire(const ScriptPtr& script);
    /// @p taskKey: the ScriptTasks key of a timer or a watcher, whose calls
    /// do not queue behind each other for CPU time, and which claims its task.
    void emitOwned(const ScriptPtr&, const QString& handler, QVariantMap event, quint32 pane, quint64 taskKey = 0);

    Callbacks m_callbacks;
    std::unique_ptr<ScriptTasks> m_tasks;
    std::shared_ptr<PhosphorScripting::LuauWatchdog> m_watchdog;
    QByteArray m_prelude;
    QStringList m_searchPaths;
    QStringList m_libraryPaths;
    /// Never null: packageProfile() until a test sets its own.
    std::unique_ptr<PhosphorPackages::AppProfile> m_packageProfile;
    QHash<QString, bool> m_packageStates;
    QHash<QString, QStringList> m_approved;
    /// What the last scan did not load because of Scripts.packages: the
    /// library packages that are not on (path -> id), and the scripts of the
    /// search paths that are off (path -> id).
    QMap<QString, QString> m_available;
    QMap<QString, QString> m_turnedOff;
    /// The library packages that are on, whose permissions the user has not
    /// all approved (path -> the permissions to approve).
    QMap<QString, QStringList> m_needsApproval;
    QString m_stateDirectory;
    GraphStrikes m_graphStrikes;
    bool m_graphStrikesLoaded = false;
    QHash<std::uint64_t, QString> m_graphOwners;
    /// The render graphs of the scripts that run, by ID: compiling, or in a
    /// pane once the window took them (live).
    struct Graph
    {
        QString owner; ///< the script instance (Script::owner)
        quint32 pane = 0;
        quint64 run = 0; ///< the command run whose end ends it, 0 for none
        bool live = false;
        /// Where it runs: a graph_update keeps it there.
        QString chain;
        bool windowBackground = false;
        /// A handler of a remote run made or updated it: its readbacks go to
        /// on_graph_frame only with Control.allowRemoteReadText.
        bool remote = false;
        /// The buffers of the newest accepted spec, which graph_frame
        /// checks writes against.
        AfterglowRender::GraphSpec accepted;
        /// Calls on_graph_frame at the frame_rate of the newest accepted spec.
        std::unique_ptr<QChronoTimer> timer;
        qint64 lastFrameMs = -1; ///< the clock (clockMs()) at the last on_graph_frame
        /// The flows that the last on_graph_frame registered: (since, upto].
        /// While one waits, the next call is dropped.
        qint64 flowsSince = 0, flowsUpto = 0;
    };
    std::map<std::uint64_t, Graph> m_graphs;
    std::function<GraphDevice()> m_graphDevice;
    std::function<QStringList()> m_graphIncludeDirs;
    std::chrono::milliseconds m_graphCompileLimit = AfterglowRender::GraphCompiler::DefaultTimeLimit;
    AfterglowRender::GraphCompiler::Compile m_graphCompile;
    /// Made at the first graph. Its results come through this object's event loop.
    std::unique_ptr<AfterglowRender::GraphCompiler> m_graphCompiler;
    /// Reads the strike file at the first scan, and drops the strikes of
    /// loaded scripts whose source changed.
    void pruneGraphStrikes();
    mutable QMap<QString, QString> m_loadErrors;
    /// What the last scan learned about a source it did not keep: why it
    /// failed, or which id it has when another script took that id. A rescan
    /// does not run the same source again.
    struct Memo
    {
        QByteArray stamp;
        QString id;
        QString error;
        bool state = false; ///< the error came from the stored state, whose file is watched
    };
    QHash<QString, Memo> m_memos;
    /// Packages that changed while the last scan read them, and that it read
    /// again at once: the next change waits for the watch.
    QSet<QString> m_rereads;
    QMap<QString, QString> m_superseded; ///< path -> the path of the script that took its id
    mutable QSet<QString> m_stateFailures; ///< packages that failed on their stored state
    bool m_enabled = false;
    bool m_scanning = false;
    std::vector<ScriptPtr> m_scripts;
    QMap<QString, QString> m_packageShaders;
    QElapsedTimer m_clock;
    std::optional<qint64> m_stoppedClock; ///< advanceClockForTest()
    CommandLimits m_limits;
    int m_cpuBudgetMs = DefaultCpuBudgetMs;
    QVariantMap m_scriptConfigs;
    KeybindSnapshot m_keybinds;
    bool m_allowAgentSessions = false;
    bool m_muxWatched = false; ///< what watchMuxSessions was told last
    quint64 m_nextRun = 0;
    QHash<quint64, std::weak_ptr<Script>> m_runScripts; ///< the script of each live run
    CallContext m_call;
    std::uint64_t m_graphWriteSerial = 0; ///< the last GraphWriteBatch::serial
    // Last, so a pending rescan cannot run into a partly destroyed host.
    std::unique_ptr<PhosphorFsLoader::WatchedDirectorySet> m_directories; ///< while enabled
};

} // namespace Afterglow
