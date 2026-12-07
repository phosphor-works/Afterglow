// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "scripting/ScriptHost.h"
#include "config/Keybinds.h"
#include "scripting/ScriptPermissions.h"
#include "scripting/OverlaySpec.h"
#include "scripting/ScriptTasks.h"
#include "scripting/ScriptState.h"
#include "scripting/PackageInstall.h"
#include <PhosphorPackages/Store.h>
#include <PhosphorPackages/TreeHash.h>
#include <AfterglowProto/Zlib.h>
#include <AfterglowRender/GraphCompiler.h>
#include <AfterglowRender/ShaderProgram.h>
#include <QDateTime>
#include <QElapsedTimer>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QThread>
#include <QSaveFile>
#include <QSet>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <deque>
#include <optional>
#include <ostream>
#include <set>
#include <cerrno>
#include <sys/stat.h>
#include <thread>

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include "QStringPrinter.h" // IWYU pragma: keep (gtest finds PrintTo(QString) by ADL)

using namespace Afterglow;

namespace {

// Runs the queued hops of a dispatch: results, effects that they apply, and
// the calls that those effects post in turn.
void pump(int turns = 6)
{
    for (int i = 0; i < turns; ++i)
        QCoreApplication::processEvents();
}

bool await(const std::function<bool()>& done, int timeout);

struct Recorder
{
    QList<QVariantMap> applied;
    QStringList owners; ///< of each owned effect, in order
    QList<QPair<QVariantMap, QString>> results;
};

class ScriptHostTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(system.isValid() && user.isValid() && stateDir.isValid() && files.isValid());
        ScriptHost::Callbacks c;
        for (quint32 pane : {7u, 8u, 9u}) {
            paneState.insert(pane,
                             {{QStringLiteral("id"), pane},
                              {QStringLiteral("window"), pane == 9 ? 2 : 1},
                              {QStringLiteral("tab_id"), pane == 9 ? 20 : 10},
                              {QStringLiteral("tab"), 0},
                              {QStringLiteral("focused"), false},
                              {QStringLiteral("command"), QString()},
                              {QStringLiteral("title"), QStringLiteral("fish")}});
        }
        c.paneInfo = [this](quint32 pane) {
            return paneState.value(pane);
        };
        c.state = [this] {
            ++snapshots;
            QVariantList panes;
            for (const auto& p : std::as_const(paneState))
                panes.append(p);
            return QVariantMap{{QStringLiteral("panes"), panes},     {QStringLiteral("active_window"), 1},
                               {QStringLiteral("active_tab"), 10},   {QStringLiteral("active_pane"), 7},
                               {QStringLiteral("windows"), windows}, {QStringLiteral("tabs"), tabs}};
        };
        c.structuralAction = [](const QString& name) {
            return name.startsWith(QLatin1String("split_")) || name.startsWith(QLatin1String("close_"))
                || name == QLatin1String("new_tab") || name == QLatin1String("new_window");
        };
        c.apply = [this](const QVariantMap& e) {
            rec.applied.append(e);
            return applyHook ? applyHook(e) : ScriptHost::EffectResult{};
        };
        c.cleanup = [this](const QString& owner) {
            cleaned << owner;
        };
        c.closeRunWaits = [this](const QString& owner, const QString& prefix) {
            closedDialogs << prefix;
            // The window answers the dialog that it closes, as TerminalWindow
            // does: the owner's, with that prefix.
            if (pendingReply && pendingOwner == owner && pendingRequest.startsWith(prefix))
                std::exchange(pendingReply, {})({QStringLiteral("Dialog canceled"), {}, QStringLiteral("cancelled")});
        };
        c.runEnded = [this](const QString& owner, quint64 run) {
            endedRuns.append({owner, run});
        };
        c.notice = [this](quint32 pane, const QString& title, const QString& body) {
            notices.append({pane, title, body});
        };
        c.failed = [this](const QString& owner) {
            failedOwners << owner;
        };
        c.muxSessionShown = [this](const QString& name) {
            return shownSessions.contains(name);
        };
        c.watchMuxSessions = [this](bool wanted) {
            muxWatches.append(wanted);
        };
        c.applyOwned = [this, apply = c.apply](const QString& owner, const QVariantMap& effect,
                                               std::function<void(ScriptHost::EffectResult)> complete) {
            rec.owners.append(owner);
            // The window gives the keys to the script that holds its key mode.
            if (effect.value(QStringLiteral("kind")) == QLatin1String("key_mode"))
                keyModeOwner = owner;
            else if (effect.value(QStringLiteral("kind")) == QLatin1String("end_key_mode") && keyModeOwner == owner)
                keyModeOwner.clear();
            if (effect.value(QStringLiteral("kind")) == QLatin1String("prompt")
                || effect.value(QStringLiteral("kind")) == QLatin1String("overlay")) {
                if (effect.value(QStringLiteral("kind")) == QLatin1String("overlay"))
                    overlays.append(effect);
                pendingOwner = owner;
                pendingRequest = effect.value(QStringLiteral("request_id")).toString();
                pendingReply = std::move(complete);
                return ScriptHost::EffectResult{{}, {}, {}, true};
            }
            return apply(effect);
        };
        c.graphFrame = [this](std::uint64_t graph) {
            return graphFrameHook ? graphFrameHook(graph) : QVariantMap{};
        };
        c.graphWritesWaiting = [this](std::uint64_t graph) {
            return waitingWrites[graph];
        };
        c.dropGraphWrites = [this](std::uint64_t graph, std::uint64_t serial) {
            droppedWrites.emplace_back(graph, serial);
            std::erase_if(waitingWrites[graph], [serial](const ScriptHost::GraphWriteBatch& batch) {
                return batch.serial == serial;
            });
        };
        callbacks = c;
        makeHost(c);
    }

    void makeHost(const ScriptHost::Callbacks& c)
    {
        host = std::make_unique<ScriptHost>(c);
        // Beside the configuration in production, so outside the search path.
        host->setStateDirectory(stateDir.path());
        host->setGraphStrikesFile(stateDir.filePath(QStringLiteral("graph-strikes.json")));
        QObject::connect(host.get(), &ScriptHost::effectApplied, host.get(),
                         [this](const QString&, const QVariantMap& e, const QString& error) {
                             rec.results.append({e, error});
                         });
        host->setSearchPaths({system.path(), user.path()});
    }

    static void write(const QTemporaryDir& dir, const QString& name, const QByteArray& source)
    {
        QFile f(dir.filePath(name));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate)) << f.fileName().toStdString();
        // A short write would load a cut script.
        ASSERT_EQ(f.write(source), source.size()) << f.fileName().toStdString();
        ASSERT_TRUE(f.flush()) << f.fileName().toStdString();
    }

    void installPackage(const QString& name, const QString& root = QStringLiteral(AFTERGLOW_EXAMPLE_PACKAGES))
    {
        const QDir package(root + QStringLiteral("/") + name);
        // A package that moved would install nothing, and a test of it would prove nothing.
        ASSERT_TRUE(QFileInfo::exists(package.filePath(QStringLiteral("package.json"))))
            << package.path().toStdString();
        QDirIterator sources(package.path(), QDir::Files, QDirIterator::Subdirectories);
        int copied = 0;
        while (sources.hasNext()) {
            const QString source = sources.next();
            const QString target = user.filePath(name + QStringLiteral("/") + package.relativeFilePath(source));
            ASSERT_TRUE(QDir().mkpath(QFileInfo(target).absolutePath()));
            ASSERT_TRUE(QFile::copy(source, target)) << target.toStdString();
            ++copied;
        }
        ASSERT_GT(copied, 1) << package.path().toStdString();
    }

    /// Starts a command with no client and no arguments, as the palette does.
    bool run(const QString& token, quint32 pane)
    {
        return host->runCommand(token, pane, QStringLiteral("palette")).isEmpty();
    }

    /// What a run with a client got: its output, its errors and its status.
    struct Client
    {
        QString out;
        QString err;
        std::optional<int> status;
        bool gone = false; ///< the client left: writes are dropped, and the run is cancelled
        bool hold = false; ///< the client reads nothing: writes wait in held
        QList<std::function<void(bool)>> held;
    };
    /// A client that lives as long as the fixture. A run that is still live
    /// when a test ends, or returns at an ASSERT, writes into it when the host
    /// ends it.
    Client& newClient()
    {
        return clients.emplace_back();
    }
    /// Starts @p command of @p script from a shell, for a client that @p client records.
    quint64 start(const QString& script, const QString& command, Client& client, QStringList args = {},
                  quint32 pane = 7, std::optional<QString> input = std::nullopt, QString* error = nullptr,
                  bool* unknown = nullptr, const QString& cwd = QStringLiteral("/work"))
    {
        return startRequest({script, command, args, cwd, pane, input, QStringLiteral("shell"), {}}, client, error,
                            unknown);
    }
    /// Starts @p request for a client that @p client records.
    quint64 startRequest(const ScriptHost::CommandRequest& request, Client& client, QString* error = nullptr,
                         bool* unknown = nullptr)
    {
        ScriptHost::CommandSink sink;
        Client* const c = &client;
        auto writer = [c](QString Client::* to) {
            return [c, to](const QString& text, std::function<void(bool)> sent) {
                if (c->gone) {
                    if (sent)
                        sent(false);
                    return false;
                }
                c->*to += text;
                if (c->hold)
                    c->held.append(std::move(sent));
                else if (sent)
                    sent(true);
                return true;
            };
        };
        sink.output = writer(&Client::out);
        sink.error = writer(&Client::err);
        sink.finished = [c](int status) {
            c->status = status;
        };
        return host->startCommand(request, std::move(sink), error, unknown);
    }

    /// A key for the script that holds the key mode, as the window sends
    /// it: to that script only, and never dropped at the callback limit.
    void key(const QString& name, const QString& text = {}, bool ctrl = false)
    {
        ASSERT_FALSE(keyModeOwner.isEmpty()) << "no script holds a key mode";
        host->dispatchTo(keyModeOwner, QStringLiteral("on_key"), 7,
                         {{QStringLiteral("key"), name},
                          {QStringLiteral("text"), text},
                          {QStringLiteral("ctrl"), ctrl},
                          {QStringLiteral("shift"), false},
                          {QStringLiteral("alt"), false},
                          {QStringLiteral("meta"), false},
                          {QStringLiteral("repeat"), false}});
        pump();
    }

    /// One window (1) with one tab (10) whose active pane is 7, for the Agent Fleet tests.
    void fleetWindow()
    {
        windows = {QVariantMap{{QStringLiteral("id"), 1},
                               {QStringLiteral("project"), QStringLiteral("")},
                               {QStringLiteral("session"), QStringLiteral("")},
                               {QStringLiteral("agent"), false},
                               {QStringLiteral("active_pane"), 7},
                               {QStringLiteral("active_tab"), 10},
                               {QStringLiteral("cols"), 120},
                               {QStringLiteral("rows"), 40}}};
        tabs = {QVariantMap{{QStringLiteral("id"), 10},
                            {QStringLiteral("window"), 1},
                            {QStringLiteral("index"), 0},
                            {QStringLiteral("title"), QStringLiteral("main")},
                            {QStringLiteral("active"), true},
                            {QStringLiteral("active_pane"), 7}}};
    }

    /// The text and items of the newest dock @p id that the script applied.
    QString dockText(const QString& id) const
    {
        for (qsizetype i = rec.applied.size() - 1; i >= 0; --i) {
            const QVariantMap& eff = rec.applied[i];
            if (eff.value(QStringLiteral("kind")) != QLatin1String("dock") || eff.value(QStringLiteral("id")) != id)
                continue;
            QString text;
            for (const QVariant& line : eff.value(QStringLiteral("lines")).toList()) {
                for (const QVariant& run : line.toList())
                    text += run.toMap().value(QStringLiteral("text")).toString() + QLatin1Char('|')
                        + run.toMap().value(QStringLiteral("item")).toString() + QLatin1Char('|');
                text += QLatin1Char('\n');
            }
            return text;
        }
        return {};
    }

    /// The applied effects of @p kind.
    QList<QVariantMap> appliedOf(const QString& kind) const
    {
        QList<QVariantMap> out;
        for (const QVariantMap& eff : rec.applied) {
            if (eff.value(QStringLiteral("kind")) == kind)
                out.append(eff);
        }
        return out;
    }

    /// Runs @p command of Agent Fleet for a client, from a shell in @p pane (0: none).
    Client& fleetRun(const QString& command, const QStringList& args, quint32 pane = 7)
    {
        Client& c = newClient();
        start(QStringLiteral("agent-fleet"), command, c, args, pane);
        EXPECT_TRUE(await(
            [&] {
                return c.status.has_value();
            },
            3000));
        return c;
    }

    /// The diagnostics of the first script. With none, the test fails: an
    /// empty map would read 0 for every count, which many checks expect.
    QVariantMap firstDiagnostic() const
    {
        const QVariantList all = host->diagnostics();
        if (all.isEmpty()) {
            ADD_FAILURE() << "No script diagnostics";
            return {};
        }
        return all.first().toMap();
    }

    QVariantList windows, tabs;
    QTemporaryDir system;
    QTemporaryDir user;
    QTemporaryDir stateDir;
    QTemporaryDir files; ///< files that tests change, outside the search path
    int snapshots = 0; ///< how often the host built a terminal snapshot
    Recorder rec;
    QMap<quint32, QVariantMap> paneState;
    std::function<ScriptHost::EffectResult(const QVariantMap&)> applyHook;
    /// What the window tells of a render graph for on_graph_frame.
    std::function<QVariantMap(std::uint64_t)> graphFrameHook;
    /// The graph_frame writes that wait in the window, and the ones that the host dropped.
    std::map<std::uint64_t, std::vector<ScriptHost::GraphWriteBatch>> waitingWrites;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> droppedWrites;
    QStringList cleaned;
    QStringList failedOwners;
    std::function<void(ScriptHost::EffectResult)> pendingReply;
    QString pendingOwner; ///< of the prompt that pendingReply answers
    QString pendingRequest; ///< of the prompt that pendingReply answers
    QStringList closedDialogs; ///< request ID prefixes
    QList<QPair<QString, quint64>> endedRuns; ///< the owner and handle of each run that ended
    QList<QVariantMap> overlays; ///< the overlay effects that reached the window
    QSet<QString> shownSessions; ///< the mux sessions that a window shows
    QList<bool> muxWatches; ///< each call of watchMuxSessions
    ScriptHost::Callbacks callbacks; ///< what SetUp made the host with
    QString keyModeOwner; ///< the owner of the last key_mode that no end_key_mode of its owner ended
    struct Notice
    {
        quint32 pane;
        QString title;
        QString body;
    };
    QList<Notice> notices;
    std::deque<Client> clients; ///< before host: ~ScriptHost ends the live runs, which write into their clients
    std::unique_ptr<ScriptHost> host;
};

// A failed write stops the test, not only the helper. In a lambda it returns
// from the lambda: its callers check HasFatalFailure, or wrap their call too.
#define WRITE(...) ASSERT_NO_FATAL_FAILURE(write(__VA_ARGS__))

/// Runs the event loop until @p done or @p timeout ms. Objects that went
/// with deleteLater go too, as a process that a reload killed (its QProcess).
bool await(const std::function<bool()>& done, int timeout = 3000)
{
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < timeout) {
        QCoreApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QThread::msleep(1);
    }
    return done();
}
} // namespace

TEST_F(ScriptHostTest, LoadsMetadataAndCommands)
{
    WRITE(user, QStringLiteral("hello.luau"), R"(
local s = {}
s.metadata = { id = "greeter", name = "Greeter", commands = {
    hi = { summary = "Say hi", usage = "[NAME]", palette = "Say hi" },
    ["read-list"] = { summary = "Read names", stdin = true },
} }
function s.run_command(command, ev) return nil end
return s
)");
    WRITE(user, QStringLiteral("afterglow.d.luau"), "this is not code");
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("greeter")});
    // The declarations file is not loaded, so it is not even a failure.
    EXPECT_EQ(host->diagnostics().size(), 1);
    const auto commands = host->commands();
    ASSERT_EQ(commands.size(), 2);
    EXPECT_EQ(commands[0].token(), QStringLiteral("greeter.hi"));
    EXPECT_EQ(commands[0].summary, QStringLiteral("Say hi"));
    EXPECT_EQ(commands[0].usage, QStringLiteral("[NAME]"));
    EXPECT_EQ(commands[0].palette, QStringLiteral("Say hi"));
    EXPECT_FALSE(commands[0].input);
    EXPECT_EQ(commands[1].token(), QStringLiteral("greeter.read-list"));
    EXPECT_TRUE(commands[1].palette.isEmpty()); // in neither the palette nor the menu
    EXPECT_EQ(commands[1].title(), QStringLiteral("greeter read-list"));
    EXPECT_TRUE(commands[1].input);
}

// A lost device while a script's graphs ran gives the script a strike in
// the file. The next start (a new host) reads it, and the script cannot make
// graphs. A change of its source, or --clear-strikes, takes it away.
TEST_F(ScriptHostTest, ALostDeviceGivesTheScriptsOfItsGraphsAStrikeThatOutlastsARestart)
{
    WRITE(user, QStringLiteral("glow.luau"), "return { metadata = { id = \"glow\" } }\n");
    WRITE(user, QStringLiteral("calm.luau"), "return { metadata = { id = \"calm\" } }\n");
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds().size(), 2);
    host->setGraphOwner(41, QStringLiteral("glow"));
    host->setGraphOwner(42, QStringLiteral("calm"));
    host->forgetGraphOwner(42); // its graph ended before the device was lost
    EXPECT_TRUE(host->graphStrike(QStringLiteral("glow")).isEmpty());
    // Graph 43 has no owner: nothing for it.
    host->strikeGraphs({41, 42, 43});
    EXPECT_TRUE(host->graphStrike(QStringLiteral("glow")).contains(QStringLiteral("--clear-strikes")));
    EXPECT_TRUE(host->graphStrike(QStringLiteral("calm")).isEmpty());
    const QString file = stateDir.filePath(QStringLiteral("graph-strikes.json"));
    ASSERT_TRUE(QFileInfo::exists(file));

    // The next start: a new host reads the file at its first scan.
    makeHost(callbacks);
    host->setEnabled(true);
    EXPECT_FALSE(host->graphStrike(QStringLiteral("glow")).isEmpty());
    const auto strikeOf = [this](const QString& id) {
        for (const QVariant& entry : host->diagnostics())
            if (entry.toMap().value(QStringLiteral("id")) == id)
                return entry.toMap().value(QStringLiteral("graph_strike")).toString();
        return QStringLiteral("no script");
    };
    EXPECT_FALSE(strikeOf(QStringLiteral("glow")).isEmpty());
    EXPECT_TRUE(strikeOf(QStringLiteral("calm")).isEmpty());

    // A change of the source takes the strike away, from the file too.
    WRITE(user, QStringLiteral("glow.luau"), "return { metadata = { id = \"glow\" } } -- fixed\n");
    host->reload();
    EXPECT_TRUE(host->graphStrike(QStringLiteral("glow")).isEmpty());
    EXPECT_FALSE(QFileInfo::exists(file));

    // --clear-strikes removes each strike and the file.
    host->strikeScripts({QStringLiteral("glow"), QStringLiteral("calm"), QStringLiteral("absent")});
    EXPECT_FALSE(host->graphStrike(QStringLiteral("calm")).isEmpty());
    QStringList cleared;
    EXPECT_TRUE(host->clearGraphStrikes(&cleared).isEmpty());
    cleared.sort();
    EXPECT_EQ(cleared, (QStringList{QStringLiteral("calm"), QStringLiteral("glow")}));
    EXPECT_TRUE(host->graphStrike(QStringLiteral("glow")).isEmpty());
    EXPECT_FALSE(QFileInfo::exists(file));
}

// The strike of a script that does not load stays: the script can come back
// unchanged.
TEST_F(ScriptHostTest, TheStrikeOfAScriptThatDoesNotLoadStays)
{
    WRITE(user, QStringLiteral("glow.luau"), "return { metadata = { id = \"glow\" } }\n");
    host->setEnabled(true);
    host->strikeScripts({QStringLiteral("glow")});
    ASSERT_TRUE(QFile::remove(user.filePath(QStringLiteral("glow.luau"))));
    host->reload();
    EXPECT_TRUE(host->scriptIds().isEmpty());
    WRITE(user, QStringLiteral("glow.luau"), "return { metadata = { id = \"glow\" } }\n");
    host->reload();
    EXPECT_FALSE(host->graphStrike(QStringLiteral("glow")).isEmpty());
}

// The helpers of the script graph tests, in Luau: a fragment graph with two
// uniforms, and a line for the result of an awaited graph effect.
#define GRAPH_HELPERS                                                                                                  \
    R"(
local function spec(code, extra)
    local s = {
        uniforms = {
            glow = { type = "float", default = 0.5, min = 0, max = 1, label = "Glow" },
            tint = { type = "color", default = "#22d3ee" },
        },
        passes = { {
            name = "show", kind = "fragment", output = "out",
            inputs = { text = afterglow.graph_input.terminal() },
            code = code or "vec4 pTerminal(vec2 uv){ return texture(in_text, uv); }",
        } },
    }
    for k, v in extra or {} do s[k] = v end
    return s
end
local function show(data, err)
    if err then return err.code .. " " .. err.message .. "\n" end
    return "ok " .. tostring(data.graph) .. " " .. tostring(data.instance) .. "\n"
end
)"

namespace {

/// Holds the compiles of script graphs on the worker until open() is called.
struct GraphGate
{
    std::mutex mutex;
    std::condition_variable changed;
    bool closed = false;
    std::vector<std::uint64_t> started;

    AfterglowRender::GraphCompiler::Compile compile()
    {
        return [this](const AfterglowRender::GraphSpec& spec, std::uint64_t graph, QString* error) {
            {
                std::unique_lock lock(mutex);
                started.push_back(graph);
                changed.wait(lock, [this] {
                    return !closed;
                });
            }
            return AfterglowRender::ShaderProgram::compileGraph(spec, graph, error);
        };
    }
    void close()
    {
        std::lock_guard lock(mutex);
        closed = true;
    }
    void open()
    {
        {
            std::lock_guard lock(mutex);
            closed = false;
        }
        changed.notify_all();
    }
    std::size_t count()
    {
        std::lock_guard lock(mutex);
        return started.size();
    }
    std::uint64_t last()
    {
        std::lock_guard lock(mutex);
        return started.empty() ? 0 : started.back();
    }
};

/// The graph ID in the "ok <graph> <instance>" line of GRAPH_HELPERS' show.
std::uint64_t graphOf(const QString& line)
{
    const QStringList words = line.trimmed().split(QLatin1Char(' '));
    return words.size() == 3 && words[0] == QLatin1String("ok") ? words[1].toULongLong() : 0;
}

} // namespace

TEST_F(ScriptHostTest, AScriptGraphCompilesOnTheWorkerThenJoinsItsPane)
{
    WRITE(user, QStringLiteral("glow.luau"), GRAPH_HELPERS R"(
return {
    metadata = { commands = { make = { summary = "Make a graph" }, broken = { summary = "Make a broken graph" } } },
    run_command = function(command, ev)
        local code = if command == "broken" then "vec4 pTerminal(vec2 uv){ return nothing; }" else nil
        local data, err = afterglow.await(afterglow.graph(ev.pane, spec(code)))
        return afterglow.output(ev, show(data, err))
    end,
}
)");
    applyHook = [](const QVariantMap& e) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("graph"))
            return ScriptHost::EffectResult{{}, {{QStringLiteral("instance"), QStringLiteral("push:g")}}, {}};
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    const auto make = [this](const QString& command, quint64* run = nullptr) {
        Client& client = newClient();
        const quint64 handle = start(QStringLiteral("glow"), command, client);
        if (run)
            *run = handle;
        EXPECT_TRUE(await(
            [&] {
                return client.status.has_value();
            },
            20000));
        return client.out;
    };

    // The compile refuses GLSL that is not valid: the script hears why.
    const QString broken = make(QStringLiteral("broken"));
    EXPECT_TRUE(broken.startsWith(QStringLiteral("invalid_effect "))) << broken.toStdString();
    EXPECT_TRUE(broken.contains(QStringLiteral("nothing"))) << broken.toStdString();
    EXPECT_TRUE(appliedOf(QStringLiteral("graph")).isEmpty());

    quint64 run = 0;
    const QString made = make(QStringLiteral("make"), &run);
    const std::uint64_t graph = graphOf(made);
    ASSERT_NE(graph, 0u) << made.toStdString();
    EXPECT_TRUE(made.endsWith(QStringLiteral(" push:g\n"))) << made.toStdString();
    const QList<QVariantMap> applied = appliedOf(QStringLiteral("graph"));
    ASSERT_EQ(applied.size(), 1);
    const QVariantMap& effect = applied[0];
    EXPECT_EQ(effect.value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(effect.value(QStringLiteral("chain")), QStringLiteral("text"));
    EXPECT_EQ(effect.value(QStringLiteral("graph")).toULongLong(), graph);
    // In a command run, the graph ends with the run unless it asks for more.
    EXPECT_EQ(effect.value(QStringLiteral("command_run")).toULongLong(), run);
    const auto program = effect.value(QStringLiteral("program")).value<AfterglowRender::ShaderProgramPtr>();
    ASSERT_TRUE(program && program->graph());
    EXPECT_EQ(program->graph()->id(), graph);
    // The uniforms, as the parameters of a pack: numbers and colors each have their own slots.
    const QVariantList parameters = effect.value(QStringLiteral("parameters")).toList();
    ASSERT_EQ(parameters.size(), 2);
    const QVariantMap glow = parameters[0].toMap();
    EXPECT_EQ(glow.value(QStringLiteral("id")), QStringLiteral("glow"));
    EXPECT_EQ(glow.value(QStringLiteral("name")), QStringLiteral("Glow"));
    EXPECT_EQ(glow.value(QStringLiteral("type")), QStringLiteral("float"));
    EXPECT_EQ(glow.value(QStringLiteral("slot")).toInt(), 0);
    EXPECT_DOUBLE_EQ(glow.value(QStringLiteral("max")).toDouble(), 1.0);
    const QVariantMap tint = parameters[1].toMap();
    EXPECT_EQ(tint.value(QStringLiteral("type")), QStringLiteral("color"));
    EXPECT_EQ(tint.value(QStringLiteral("slot")).toInt(), 0);
    EXPECT_EQ(tint.value(QStringLiteral("default")).toString().toLower(), QStringLiteral("#ff22d3ee"));

    // The host knows the owner of the graph: a lost device strikes its script.
    EXPECT_EQ(host->graphScript(graph), QStringLiteral("glow"));
    host->strikeGraphs({graph});
    EXPECT_FALSE(host->graphStrike(QStringLiteral("glow")).isEmpty());
    // The window ends the graph with its run, and tells.
    host->graphChanged(graph, QStringLiteral("ended"), QStringLiteral("run_ended"));
    EXPECT_TRUE(host->graphScript(graph).isEmpty());
    // A script with a strike makes no graph until the strike goes.
    const QString struck = make(QStringLiteral("make"));
    EXPECT_TRUE(struck.startsWith(QStringLiteral("operation_failed "))) << struck.toStdString();
    EXPECT_TRUE(struck.contains(QStringLiteral("--clear-strikes"))) << struck.toStdString();
    EXPECT_EQ(appliedOf(QStringLiteral("graph")).size(), 1);
}

TEST_F(ScriptHostTest, AScriptGraphIsCheckedBeforeItCompiles)
{
    WRITE(user, QStringLiteral("bad.luau"), GRAPH_HELPERS R"(
return {
    metadata = { commands = { bad = { summary = "Graphs that are not valid" } } },
    run_command = function(command, ev)
        local cases = {
            afterglow.graph(ev.pane, { passes = {} }),
            afterglow.graph(ev.pane, spec(nil, { frame_rate = 121 })),
            afterglow.graph(ev.pane, spec(nil, { window_background = true })),
            afterglow.graph(ev.pane, spec(nil, { buffers = { data = { bytes = 64, layout = "uint v[];", readback = 1.5 } } })),
            afterglow.graph(ev.pane, spec(nil, { uniforms = { glow = { type = "float", default = "a" } } })),
            afterglow.graph(ev.pane, spec(), { lifetime = "forever" }),
            afterglow.graph(ev.pane, { passes = {
                { name = "sim", kind = "compute", invocations = { 64 }, code = "void pCompute(uvec3 id){}" },
                { name = "show", kind = "fragment", output = "out", code = "vec4 pTerminal(vec2 uv){ return vec4(1.0); }" },
            } }),
            afterglow.graph_release(12345),
        }
        local out = ""
        for _, effect in cases do
            local data, err = afterglow.await(effect)
            out ..= show(data, err)
        end
        local caps = afterglow.await(afterglow.graph_caps(ev.pane))
        out ..= `caps {caps.backend} {caps.compute} {caps.storage_per_pass} {caps.storage_budget} {caps.storage_free}\n`
        return afterglow.output(ev, out)
    end,
    on_bell = function(ev)
        return afterglow.graph(ev.pane, spec(), { lifetime = "run" })
    end,
}
)");
    host->setGraphDevice([] {
        AfterglowRender::GraphCaps caps;
        caps.compute = false;
        return ScriptHost::GraphDevice{.caps = caps,
                                       .backend = QStringLiteral("Vulkan"),
                                       .memoryLimit = 256u << 20,
                                       .memoryFree = 100u << 20};
    });
    host->setEnabled(true);
    Client& client = newClient();
    start(QStringLiteral("bad"), QStringLiteral("bad"), client);
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        5000));
    const QStringList lines = client.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    ASSERT_EQ(lines.size(), 9) << client.out.toStdString();
    const QStringList expected{
        QStringLiteral("invalid_effect A graph needs passes"),
        QStringLiteral("invalid_effect frame_rate is the on_graph_frame calls each second, 0 to 120"),
        QStringLiteral("invalid_effect window_background needs chain \"background\""),
        QStringLiteral("invalid_effect buffers data: readback is the bytes from offset 0"),
        QStringLiteral("invalid_effect uniforms glow: default is a number"),
        QStringLiteral("invalid_effect lifetime must be"),
        // Compute is off: the graph cannot run here, which is not a fault of its spec.
        QStringLiteral("unavailable "),
        // The ID of no graph of this script, as the ID of another script's graph.
        QStringLiteral("invalid_effect graph_release needs the ID of a graph of this script"),
        QStringLiteral("caps Vulkan false 4 268435456 104857600"),
    };
    for (qsizetype i = 0; i < expected.size(); ++i)
        EXPECT_TRUE(lines[i].startsWith(expected[i])) << i << ": " << lines[i].toStdString();
    // An event handler has no run that could end the graph.
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(rec.results.isEmpty());
    EXPECT_TRUE(rec.results.last().second.contains(QStringLiteral("command run")))
        << rec.results.last().second.toStdString();
    EXPECT_TRUE(appliedOf(QStringLiteral("graph")).isEmpty());
}

TEST_F(ScriptHostTest, AGraphThatCompilesEndsWithItsRunOrItsScript)
{
    WRITE(user, QStringLiteral("life.luau"), GRAPH_HELPERS R"(
return {
    metadata = { commands = { hold = { summary = "Make a graph and wait for it" } } },
    run_command = function(command, ev)
        local data, err = afterglow.await(afterglow.graph(ev.pane, spec()))
        return afterglow.output(ev, show(data, err))
    end,
    on_bell = function(ev)
        return afterglow.graph(ev.pane, spec())
    end,
}
)");
    GraphGate gate;
    gate.close();
    // The compile that waits must end before the host does.
    const auto opened = qScopeGuard([&] {
        gate.open();
    });
    host->setGraphCompileForTest(gate.compile());
    host->setEnabled(true);

    // A run that the user cancels while its graph compiles: the graph goes with it.
    Client& client = newClient();
    const quint64 run = start(QStringLiteral("life"), QStringLiteral("hold"), client);
    ASSERT_TRUE(await(
        [&] {
            return gate.count() == 1;
        },
        3000));
    const std::uint64_t first = gate.last();
    EXPECT_EQ(host->graphScript(first), QStringLiteral("life"));
    host->cancelCommand(run, 130);
    EXPECT_EQ(client.status, 130);
    gate.open();
    ASSERT_TRUE(await(
        [&] {
            return host->graphScript(first).isEmpty();
        },
        20000));

    // A script that unloads while its graph compiles: the same, and the window gets nothing.
    gate.close();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(await(
        [&] {
            return gate.count() == 2;
        },
        3000));
    const std::uint64_t second = gate.last();
    EXPECT_NE(second, first);
    EXPECT_EQ(host->graphScript(second), QStringLiteral("life"));
    ASSERT_TRUE(QFile::remove(user.filePath(QStringLiteral("life.luau"))));
    host->reload();
    EXPECT_TRUE(host->graphScript(second).isEmpty());
    gate.open();
    pump(20);
    EXPECT_TRUE(appliedOf(QStringLiteral("graph")).isEmpty());
}

TEST_F(ScriptHostTest, AGraphBelongsToItsScriptAndTellsItsChanges)
{
    WRITE(user, QStringLiteral("own.luau"), GRAPH_HELPERS R"(
return {
    metadata = { commands = { make = { summary = "Make a graph" }, release = { summary = "Release a graph" } } },
    run_command = function(command, ev)
        if command == "make" then
            local data, err = afterglow.await(afterglow.graph(ev.pane, spec(), { lifetime = "script" }))
            return afterglow.output(ev, show(data, err))
        end
        local data, err = afterglow.await(afterglow.graph_release(tonumber(ev.args[1])))
        return afterglow.output(ev, if err then err.code .. "\n" else tostring(data.released) .. "\n")
    end,
    on_graph_state = function(ev)
        return afterglow.set_title(ev.pane, `{ev.graph}:{ev.state}:{ev.reason}`)
    end,
}
)");
    WRITE(user, QStringLiteral("other.luau"), R"(
return {
    metadata = { commands = { release = { summary = "Release a graph" } } },
    run_command = function(command, ev)
        local data, err = afterglow.await(afterglow.graph_release(tonumber(ev.args[1])))
        return afterglow.output(ev, if err then err.code .. "\n" else tostring(data.released) .. "\n")
    end,
}
)");
    applyHook = [](const QVariantMap& e) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("graph_release"))
            return ScriptHost::EffectResult{{}, {{QStringLiteral("released"), true}}, {}};
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    const auto command = [this](const QString& script, const QString& name, const QStringList& args = {}) {
        Client& client = newClient();
        start(script, name, client, args);
        EXPECT_TRUE(await(
            [&] {
                return client.status.has_value();
            },
            20000));
        return client.out.trimmed();
    };
    const QString made = command(QStringLiteral("own"), QStringLiteral("make"));
    const std::uint64_t graph = graphOf(made);
    ASSERT_NE(graph, 0u) << made.toStdString();
    const QString id = QString::number(graph);
    // lifetime "script": the end of the run does not end it.
    ASSERT_EQ(appliedOf(QStringLiteral("graph")).size(), 1);
    EXPECT_FALSE(appliedOf(QStringLiteral("graph"))[0].contains(QStringLiteral("command_run")));

    // Another script cannot see the graph.
    EXPECT_EQ(command(QStringLiteral("other"), QStringLiteral("release"), {id}), QStringLiteral("invalid_effect"));
    EXPECT_TRUE(appliedOf(QStringLiteral("graph_release")).isEmpty());

    // A change that the window reports reaches the owner from the event loop.
    host->graphChanged(graph, QStringLiteral("suspended"), QStringLiteral("gpu_time"));
    EXPECT_TRUE(appliedOf(QStringLiteral("set_title")).isEmpty());
    ASSERT_TRUE(await([&] {
        return !appliedOf(QStringLiteral("set_title")).isEmpty();
    }));
    EXPECT_EQ(appliedOf(QStringLiteral("set_title")).last().value(QStringLiteral("title")),
              id + QStringLiteral(":suspended:gpu_time"));
    EXPECT_EQ(appliedOf(QStringLiteral("set_title")).last().value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(host->graphScript(graph), QStringLiteral("own"));

    // The owner releases it: the window gets the pane of the graph.
    EXPECT_EQ(command(QStringLiteral("own"), QStringLiteral("release"), {id}), QStringLiteral("true"));
    ASSERT_EQ(appliedOf(QStringLiteral("graph_release")).size(), 1);
    EXPECT_EQ(appliedOf(QStringLiteral("graph_release"))[0].value(QStringLiteral("graph")).toULongLong(), graph);
    EXPECT_EQ(appliedOf(QStringLiteral("graph_release"))[0].value(QStringLiteral("pane")).toUInt(), 7u);
    host->graphChanged(graph, QStringLiteral("ended"), QStringLiteral("released"));
    EXPECT_TRUE(host->graphScript(graph).isEmpty());
    ASSERT_TRUE(await([&] {
        return appliedOf(QStringLiteral("set_title")).last().value(QStringLiteral("title"))
            == id + QStringLiteral(":ended:released");
    }));
    // A graph that has ended is no error.
    EXPECT_EQ(command(QStringLiteral("own"), QStringLiteral("release"), {id}), QStringLiteral("false"));
    EXPECT_EQ(appliedOf(QStringLiteral("graph_release")).size(), 1);
}

TEST_F(ScriptHostTest, AWindowGraphGoesToTheWindowOfItsPaneWithItsLimitsAndItsEnds)
{
    WRITE(user, QStringLiteral("win.luau"), GRAPH_HELPERS R"(
return {
    metadata = { commands = {
        window = { summary = "Make window graphs" },
        background = { summary = "Make a window background" },
    } },
    run_command = function(command, ev)
        if command == "background" then
            local data, err = afterglow.await(afterglow.graph(ev.pane,
                spec(nil, { chain = "background", window_background = true })))
            return afterglow.output(ev, show(data, err))
        end
        local out = ""
        for i = 1, tonumber(ev.args[1]) do
            local data, err = afterglow.await(afterglow.graph(ev.pane, spec(nil, { chain = "window" }),
                { lifetime = "script" }))
            out ..= show(data, err)
        end
        return afterglow.output(ev, out)
    end,
    on_graph_state = function(ev)
        return afterglow.set_title(ev.pane, `{ev.graph}:{ev.state}:{ev.reason}`)
    end,
}
)");
    // The window takes 4 window graphs, as ShaderControls::MaxWindowGraphs.
    applyHook = [windowGraphs = std::make_shared<int>(0)](const QVariantMap& e) {
        if (e.value(QStringLiteral("kind")) != QLatin1String("graph"))
            return ScriptHost::EffectResult{};
        if (*windowGraphs == 4)
            return ScriptHost::EffectResult{QStringLiteral("A window runs at most 4 render graphs"), {}, {}};
        ++*windowGraphs;
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    const auto command = [this](const QString& name, const QStringList& args = {}) {
        Client& client = newClient();
        start(QStringLiteral("win"), name, client, args);
        EXPECT_TRUE(await(
            [&] {
                return client.status.has_value();
            },
            20000));
        return client.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    };
    // A window background is one graph for the window, in the background chain.
    const QStringList background = command(QStringLiteral("background"));
    ASSERT_EQ(background.size(), 1);
    const std::uint64_t first = graphOf(background[0]);
    ASSERT_NE(first, 0u) << background[0].toStdString();
    QList<QVariantMap> applied = appliedOf(QStringLiteral("graph"));
    ASSERT_EQ(applied.size(), 1);
    EXPECT_EQ(applied[0].value(QStringLiteral("chain")), QStringLiteral("background"));
    EXPECT_EQ(applied[0].value(QStringLiteral("pane")).toUInt(), 7u);
    // Its run ends it, as for a pane graph.
    EXPECT_TRUE(applied[0].contains(QStringLiteral("command_run")));
    auto program = applied[0].value(QStringLiteral("program")).value<AfterglowRender::ShaderProgramPtr>();
    ASSERT_TRUE(program);
    EXPECT_TRUE(program->windowBackground());

    // The window chain: the pane names the window. The fifth window graph is
    // past the limit of the window, and the window's refusal reaches the script.
    const QStringList window = command(QStringLiteral("window"), {QStringLiteral("4")});
    ASSERT_EQ(window.size(), 4);
    for (qsizetype i = 0; i < 3; ++i)
        EXPECT_NE(graphOf(window[i]), 0u) << window[i].toStdString();
    EXPECT_TRUE(window[3].startsWith(QStringLiteral("operation_failed A window runs at most 4 render graphs")))
        << window[3].toStdString();
    applied = appliedOf(QStringLiteral("graph"));
    ASSERT_EQ(applied.size(), 5);
    EXPECT_EQ(applied[1].value(QStringLiteral("chain")), QStringLiteral("window"));
    EXPECT_FALSE(applied[1].contains(QStringLiteral("command_run")));
    program = applied[1].value(QStringLiteral("program")).value<AfterglowRender::ShaderProgramPtr>();
    ASSERT_TRUE(program);
    EXPECT_FALSE(program->windowBackground());
    // The refused graph is not the script's: it holds the other 4.
    EXPECT_TRUE(host->graphScript(graphOf(window[0]) + 3).isEmpty());

    // The window closes: its graphs end, and the script hears why.
    const std::uint64_t windowGraph = graphOf(window[0]);
    EXPECT_EQ(host->graphScript(windowGraph), QStringLiteral("win"));
    host->graphChanged(windowGraph, QStringLiteral("ended"), QStringLiteral("window_closed"));
    EXPECT_TRUE(host->graphScript(windowGraph).isEmpty());
    ASSERT_TRUE(await([&] {
        const auto titles = appliedOf(QStringLiteral("set_title"));
        return !titles.isEmpty()
            && titles.last().value(QStringLiteral("title"))
            == QString::number(windowGraph) + QStringLiteral(":ended:window_closed");
    }));
}

TEST_F(ScriptHostTest, AScriptHoldsSixteenGraphsAtMost)
{
    WRITE(user, QStringLiteral("many.luau"), GRAPH_HELPERS R"(
return {
    metadata = { commands = { many = { summary = "Make 17 graphs" } } },
    run_command = function(command, ev)
        local out = ""
        for i = 1, 17 do
            local data, err = afterglow.await(afterglow.graph(ev.pane, spec()))
            out ..= show(data, err)
        end
        return afterglow.output(ev, out)
    end,
}
)");
    host->setEnabled(true);
    Client& client = newClient();
    start(QStringLiteral("many"), QStringLiteral("many"), client);
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        30000));
    const QStringList lines = client.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    ASSERT_EQ(lines.size(), 17) << client.out.toStdString();
    for (qsizetype i = 0; i < 16; ++i)
        EXPECT_NE(graphOf(lines[i]), 0u) << lines[i].toStdString();
    EXPECT_TRUE(lines[16].startsWith(QStringLiteral("operation_failed A script holds at most 16")))
        << lines[16].toStdString();
}

TEST_F(ScriptHostTest, AScriptMakesThreeGraphsWithNoAwaitAndEachCompiles)
{
    WRITE(user, QStringLiteral("three.luau"), GRAPH_HELPERS R"(
return {
    metadata = { commands = { three = { summary = "Make 3 graphs at once" } } },
    run_command = function(command, ev)
        local results = afterglow.await_all({
            afterglow.graph(ev.pane, spec()),
            afterglow.graph(ev.pane, spec()),
            afterglow.graph(ev.pane, spec()),
        })
        local out = ""
        for _, result in results do
            out ..= show(result.data, result.error)
        end
        return afterglow.output(ev, out)
    end,
}
)");
    GraphGate gate;
    gate.close();
    host->setGraphCompileForTest(gate.compile());
    host->setEnabled(true);
    Client& client = newClient();
    start(QStringLiteral("three"), QStringLiteral("three"), client);
    // The first graph compiles, and the other two wait behind it: none of
    // them takes the place of another.
    ASSERT_TRUE(await(
        [&] {
            return gate.count() == 1;
        },
        5000));
    gate.open();
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        30000));
    const QStringList lines = client.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    ASSERT_EQ(lines.size(), 3) << client.out.toStdString();
    std::set<std::uint64_t> graphs;
    for (const QString& line : lines) {
        EXPECT_NE(graphOf(line), 0u) << line.toStdString();
        graphs.insert(graphOf(line));
    }
    EXPECT_EQ(graphs.size(), 3u);
    EXPECT_EQ(gate.count(), 3u);
    EXPECT_EQ(appliedOf(QStringLiteral("graph")).size(), 3);
}

TEST_F(ScriptHostTest, AGraphUpdateCompilesThenTheWindowSwitchesTheProgramOfTheSameGraph)
{
    WRITE(user, QStringLiteral("rewire.luau"), GRAPH_HELPERS R"(
local function result(data, err)
    if err then return err.code .. " " .. err.message .. "\n" end
    return "ok " .. table.concat(data.reset.targets, ",") .. "|" .. table.concat(data.reset.buffers, ",") .. "\n"
end
return {
    metadata = { commands = {
        make = { summary = "Make a graph" },
        update = { summary = "Update a graph" },
        three = { summary = "Three updates at once" },
    } },
    run_command = function(command, ev)
        if command == "make" then
            local data, err = afterglow.await(afterglow.graph(ev.pane, spec(), { lifetime = "script" }))
            return afterglow.output(ev, show(data, err))
        end
        local id = tonumber(ev.args[1])
        if command == "three" then
            local results = afterglow.await_all({
                afterglow.graph_update(id, spec()),
                afterglow.graph_update(id, spec()),
                afterglow.graph_update(id, spec("vec4 pTerminal(vec2 uv){ return vec4(1.0); }")),
            })
            local out = ""
            for _, r in results do
                out ..= result(r.data, r.error)
            end
            return afterglow.output(ev, out)
        end
        local how = ev.args[2]
        local code = if how == "broken" then "vec4 pTerminal(vec2 uv){ return nothing; }" else nil
        local extra = if how == "chain" then { chain = "background" }
            elseif how == "compute" then { buffers = { b = { bytes = 16, layout = "uint n;" } } }
            else nil
        if how == "nospec" then
            return afterglow.output(ev, result(afterglow.await(afterglow.graph_update(id, nil))))
        end
        return afterglow.output(ev, result(afterglow.await(afterglow.graph_update(id, spec(code, extra)))))
    end,
}
)");
    WRITE(user, QStringLiteral("other.luau"), GRAPH_HELPERS R"(
return {
    metadata = { commands = { update = { summary = "Update a graph" } } },
    run_command = function(command, ev)
        local data, err = afterglow.await(afterglow.graph_update(tonumber(ev.args[1]), spec()))
        return afterglow.output(ev, if err then err.code .. "\n" else "ok\n")
    end,
}
)");
    bool refuse = false;
    applyHook = [&refuse](const QVariantMap& e) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("graph_update")) {
            if (refuse)
                return ScriptHost::EffectResult{QStringLiteral("The graph needs 300 MiB"), {}, {}};
            return ScriptHost::EffectResult{
                {},
                {{QStringLiteral("reset"),
                  QVariantMap{{QStringLiteral("targets"), QVariantList{QStringLiteral("trail")}},
                              {QStringLiteral("buffers"), QVariantList{}}}}},
                {}};
        }
        return ScriptHost::EffectResult{};
    };
    GraphGate gate;
    // A check that fails while the gate is closed must not leave the
    // compile blocked.
    struct Opener
    {
        GraphGate& gate;
        ~Opener()
        {
            gate.open();
        }
    } opener{gate};
    host->setGraphCompileForTest(gate.compile());
    host->setEnabled(true);
    const auto command = [this](const QString& script, const QString& name, const QStringList& args = {}) {
        Client& client = newClient();
        start(script, name, client, args);
        EXPECT_TRUE(await(
            [&] {
                return client.status.has_value();
            },
            20000));
        return client.out.trimmed();
    };
    const std::uint64_t graph = graphOf(command(QStringLiteral("rewire"), QStringLiteral("make")));
    ASSERT_NE(graph, 0u);
    const QString id = QString::number(graph);

    // The new spec compiles as the same graph, and goes to the window with
    // the pane of the graph and its uniforms. The window's reset comes back.
    EXPECT_EQ(command(QStringLiteral("rewire"), QStringLiteral("update"), {id}), QStringLiteral("ok trail|"));
    QList<QVariantMap> updates = appliedOf(QStringLiteral("graph_update"));
    ASSERT_EQ(updates.size(), 1);
    EXPECT_EQ(updates[0].value(QStringLiteral("graph")).toULongLong(), graph);
    EXPECT_EQ(updates[0].value(QStringLiteral("pane")).toUInt(), 7u);
    const auto program = updates[0].value(QStringLiteral("program")).value<AfterglowRender::ShaderProgramPtr>();
    ASSERT_TRUE(program && program->graph());
    EXPECT_EQ(program->graph()->id(), graph);
    EXPECT_EQ(updates[0].value(QStringLiteral("parameters")).toList().size(), 2);
    EXPECT_EQ(host->graphScript(graph), QStringLiteral("rewire"));

    // Checks before the compile: the chain stays, the spec is valid, and
    // the graph is one of this script.
    const qsizetype compiles = qsizetype(gate.count());
    EXPECT_TRUE(command(QStringLiteral("rewire"), QStringLiteral("update"), {id, QStringLiteral("chain")})
                    .startsWith(QStringLiteral("invalid_effect graph_update keeps the chain")));
    EXPECT_TRUE(command(QStringLiteral("rewire"), QStringLiteral("update"), {id, QStringLiteral("nospec")})
                    .startsWith(QStringLiteral("invalid_effect ")));
    EXPECT_EQ(command(QStringLiteral("other"), QStringLiteral("update"), {id}), QStringLiteral("invalid_effect"));
    EXPECT_TRUE(command(QStringLiteral("rewire"), QStringLiteral("update"), {QString::number(graph + 1)})
                    .startsWith(QStringLiteral("invalid_effect ")));
    EXPECT_EQ(qsizetype(gate.count()), compiles);
    // GLSL that does not compile, or a refusal of the window, leaves the
    // graph as it was.
    const QString broken = command(QStringLiteral("rewire"), QStringLiteral("update"), {id, QStringLiteral("broken")});
    EXPECT_TRUE(broken.startsWith(QStringLiteral("invalid_effect "))) << broken.toStdString();
    EXPECT_TRUE(broken.contains(QStringLiteral("nothing"))) << broken.toStdString();
    refuse = true;
    EXPECT_EQ(command(QStringLiteral("rewire"), QStringLiteral("update"), {id}),
              QStringLiteral("operation_failed The graph needs 300 MiB"));
    refuse = false;
    EXPECT_EQ(appliedOf(QStringLiteral("graph_update")).size(), 2);
    EXPECT_EQ(host->graphScript(graph), QStringLiteral("rewire"));

    // Three updates at once: the first compiles, and the third takes the
    // place of the second, which waits.
    gate.close();
    const std::size_t started = gate.count();
    Client& client = newClient();
    start(QStringLiteral("rewire"), QStringLiteral("three"), client, {id});
    ASSERT_TRUE(await(
        [&] {
            return gate.count() == started + 1;
        },
        5000));
    gate.open();
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        30000));
    const QStringList lines = client.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    ASSERT_EQ(lines.size(), 3) << client.out.toStdString();
    EXPECT_EQ(lines[0], QStringLiteral("ok trail|"));
    EXPECT_TRUE(lines[1].startsWith(QStringLiteral("cancelled "))) << lines[1].toStdString();
    EXPECT_EQ(lines[2], QStringLiteral("ok trail|"));
    updates = appliedOf(QStringLiteral("graph_update"));
    ASSERT_EQ(updates.size(), 4);
    EXPECT_EQ(gate.count(), started + 2);

    // The graph ends while an update compiles: the update is cancelled.
    gate.close();
    Client& late = newClient();
    start(QStringLiteral("rewire"), QStringLiteral("update"), late, {id});
    ASSERT_TRUE(await(
        [&] {
            return gate.count() == started + 3;
        },
        5000));
    host->graphChanged(graph, QStringLiteral("ended"), QStringLiteral("released"));
    gate.open();
    ASSERT_TRUE(await(
        [&] {
            return late.status.has_value();
        },
        30000));
    EXPECT_TRUE(late.out.startsWith(QStringLiteral("cancelled "))) << late.out.toStdString();
    EXPECT_EQ(appliedOf(QStringLiteral("graph_update")).size(), 4);
    // An update of a graph that has ended fails.
    EXPECT_EQ(command(QStringLiteral("rewire"), QStringLiteral("update"), {id}),
              QStringLiteral("operation_failed The graph has ended"));
}

// The script of the graph_frame tests: a graph with a uniform, a storage
// buffer with a readback and a frame rate, and commands that send data.
#define GRAPH_FRAME_SCRIPT                                                                                             \
    GRAPH_HELPERS R"(
local g = nil
local wait = false
-- One MiB, which each "mib" frame sends again: the VM has 16 MiB.
local mib = nil
local function bytes(n, first)
    local b = buffer.create(n)
    if first then
        for i = 0, n - 1 do buffer.writeu8(b, i, first + i) end
    end
    return b
end
local function frame(what)
    if what == "plain" then
        return afterglow.graph_frame(g, { uniforms = { glow = 0.25, tint = "#ff0000" },
            writes = { { buffer = "raw", offset = 16, data = bytes(8, 7) }, { buffer = "raw", data = bytes(4, 1) } } })
    elseif what == "empty" then
        return afterglow.graph_frame(g, {})
    elseif what == "mib" then
        mib = mib or bytes(1024 * 1024)
        return afterglow.graph_frame(g, { writes = { { buffer = "raw", data = mib } } })
    elseif what == "toolarge" then
        return afterglow.graph_frame(g, { writes = { { buffer = "raw", data = bytes(1024 * 1024 + 16) } } })
    elseif what == "nobuffer" then
        return afterglow.graph_frame(g, { writes = { { buffer = "cooked", data = bytes(4) } } })
    elseif what == "pastend" then
        return afterglow.graph_frame(g, { writes = { { buffer = "raw", offset = 2 * 1024 * 1024 - 4, data = bytes(8) } } })
    elseif what == "unaligned" then
        return afterglow.graph_frame(g, { writes = { { buffer = "raw", offset = 2, data = bytes(4) } } })
    elseif what == "string" then
        return afterglow.graph_frame(g, { writes = { { buffer = "raw", data = "abcd" } } })
    elseif what == "uniforms" then
        local u = {}
        for i = 1, 49 do u["u" .. i] = 1 end
        return afterglow.graph_frame(g, { uniforms = u })
    elseif what == "range" then
        return afterglow.graph_frame(g, { uniforms = { glow = 2 } })
    end
    error("no frame " .. what)
end
return {
    metadata = { commands = {
        make = { summary = "Make a graph", remote = true },
        bad = { summary = "Graphs that are not valid" },
        frames = { summary = "Send graph_frame effects" },
        await = { summary = "Await a graph_frame" },
        wait = { summary = "The next on_graph_frame waits" },
    } },
    run_command = function(command, ev)
        if command == "make" then
            local data, err = afterglow.await(afterglow.graph(ev.pane, spec(nil, {
                frame_rate = tonumber(ev.args[1] or "0"),
                buffers = { raw = { bytes = 2 * 1024 * 1024, layout = "uint v[];", readback = 16 } },
            }), { lifetime = "script" }))
            if data then g = data.graph end
            return afterglow.output(ev, show(data, err))
        elseif command == "bad" then
            local extra = if ev.args[1] == "rate" then { frame_rate = 121 }
                else { buffers = { raw = { bytes = 64, layout = "uint v[];", readback = 272 } } }
            local _, err = afterglow.await(afterglow.graph(ev.pane, spec(nil, extra)))
            return afterglow.output(ev, err.code .. " " .. err.message .. "\n")
        elseif command == "await" then
            local _, err = afterglow.await(afterglow.graph_frame(g, {}))
            return afterglow.output(ev, err.code .. "\n")
        elseif command == "wait" then
            wait = true
            return nil
        end
        local out = {}
        for _ = 1, tonumber(ev.args[2] or "1") do
            table.insert(out, frame(ev.args[1]))
        end
        return out
    end,
    on_graph_frame = function(ev)
        if wait then
            wait = false
            afterglow.await(afterglow.sleep(60000))
        end
        local raw = ev.readback.raw
        return afterglow.set_title(7, `{ev.graph}:{ev.ran}:{ev.frame}:{ev.time}:{ev.canvas.width}x{ev.canvas.height}:`
            .. `{if raw then buffer.len(raw) else -1}:{if raw then buffer.readu8(raw, 1) else -1}:{ev.delta}`)
    end,
}
)"

TEST_F(ScriptHostTest, GraphFrameChecksItsDataAndItsLimitsAndGivesNoResult)
{
    WRITE(user, QStringLiteral("data.luau"), GRAPH_FRAME_SCRIPT);
    WRITE(user, QStringLiteral("other.luau"), R"(
return {
    metadata = { commands = { frame = { summary = "Send data to another script's graph" } } },
    run_command = function(command, ev) return afterglow.graph_frame(tonumber(ev.args[1]), {}) end,
}
)");
    applyHook = [this](const QVariantMap& e) {
        // The window keeps the writes until the graph runs.
        if (e.value(QStringLiteral("kind")) == QLatin1String("graph_frame")) {
            std::uint64_t bytes = 0;
            for (const QVariant& write : e.value(QStringLiteral("writes")).toList())
                bytes += std::uint64_t(write.toMap().value(QStringLiteral("data")).toByteArray().size());
            if (bytes)
                waitingWrites[e.value(QStringLiteral("graph")).toULongLong()].push_back(
                    {e.value(QStringLiteral("serial")).toULongLong(), bytes});
        }
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    // The limits each second count on a clock that only the test moves.
    host->advanceClockForTest(0);
    const auto command = [this](const QString& script, const QString& name, const QStringList& args = {}) {
        Client& client = newClient();
        start(script, name, client, args);
        EXPECT_TRUE(await(
            [&] {
                return client.status.has_value();
            },
            20000));
        return client.out.trimmed();
    };
    const auto errorOf = [this, &command](const QString& what) {
        rec.results.clear();
        command(QStringLiteral("data"), QStringLiteral("frames"), {what});
        for (const auto& [effect, error] : rec.results)
            if (effect.value(QStringLiteral("kind")) == QLatin1String("graph_frame"))
                return error;
        return QStringLiteral("no graph_frame");
    };
    const auto frames = [this] {
        return appliedOf(QStringLiteral("graph_frame"));
    };

    // The spec takes a frame rate and readbacks within their limits.
    const QString rate = command(QStringLiteral("data"), QStringLiteral("bad"), {QStringLiteral("rate")});
    EXPECT_TRUE(rate.startsWith(QStringLiteral("invalid_effect ")) && rate.contains(QStringLiteral("frame_rate")))
        << rate.toStdString();
    const QString readback = command(QStringLiteral("data"), QStringLiteral("bad"), {QStringLiteral("readback")});
    EXPECT_TRUE(readback.startsWith(QStringLiteral("invalid_effect ")) && readback.contains(QStringLiteral("readback")))
        << readback.toStdString();
    const QString made = command(QStringLiteral("data"), QStringLiteral("make"));
    const std::uint64_t graph = graphOf(made);
    ASSERT_NE(graph, 0u) << made.toStdString();

    // The values and the bytes of a Luau buffer go to the window that holds the graph, in order.
    EXPECT_EQ(errorOf(QStringLiteral("plain")), QString());
    ASSERT_EQ(frames().size(), 1);
    const QVariantMap sent = frames()[0];
    EXPECT_EQ(sent.value(QStringLiteral("graph")).toULongLong(), graph);
    EXPECT_EQ(sent.value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_DOUBLE_EQ(sent.value(QStringLiteral("uniforms")).toMap().value(QStringLiteral("glow")).toDouble(), 0.25);
    EXPECT_EQ(sent.value(QStringLiteral("uniforms")).toMap().value(QStringLiteral("tint")), QStringLiteral("#ff0000"));
    const QVariantList writes = sent.value(QStringLiteral("writes")).toList();
    ASSERT_EQ(writes.size(), 2);
    EXPECT_EQ(writes[0].toMap().value(QStringLiteral("buffer")), QStringLiteral("raw"));
    EXPECT_EQ(writes[0].toMap().value(QStringLiteral("offset")).toUInt(), 16u);
    EXPECT_EQ(writes[0].toMap().value(QStringLiteral("data")).toByteArray(),
              QByteArray("\x07\x08\x09\x0a\x0b\x0c\x0d\x0e"));
    EXPECT_EQ(writes[1].toMap().value(QStringLiteral("offset")).toUInt(), 0u);
    EXPECT_EQ(writes[1].toMap().value(QStringLiteral("data")).toByteArray(), QByteArray("\x01\x02\x03\x04"));
    EXPECT_GT(sent.value(QStringLiteral("serial")).toULongLong(), 0u);

    // A write that the spec has no place for, data that is not a buffer, and
    // too many bytes or values fail the whole effect: nothing reaches the window.
    EXPECT_TRUE(errorOf(QStringLiteral("nobuffer")).contains(QStringLiteral("cooked")));
    EXPECT_FALSE(errorOf(QStringLiteral("pastend")).isEmpty());
    EXPECT_FALSE(errorOf(QStringLiteral("unaligned")).isEmpty());
    EXPECT_TRUE(errorOf(QStringLiteral("string")).contains(QStringLiteral("Luau buffer")));
    EXPECT_TRUE(errorOf(QStringLiteral("toolarge")).contains(QStringLiteral("at most 1048576 bytes")));
    EXPECT_TRUE(errorOf(QStringLiteral("uniforms")).contains(QStringLiteral("at most 48 uniform values")));
    EXPECT_EQ(frames().size(), 1);
    // A value that the window refuses (outside the range of the uniform) fails it there.
    applyHook = [previous = applyHook](const QVariantMap& e) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("graph_frame")
            && e.value(QStringLiteral("uniforms")).toMap().value(QStringLiteral("glow")).toDouble() > 1)
            return ScriptHost::EffectResult{QStringLiteral("Shader parameter outside its declared range"), {}, {}};
        return previous(e);
    };
    EXPECT_TRUE(errorOf(QStringLiteral("range")).contains(QStringLiteral("range")));

    // It gives no result: an await fails at once.
    EXPECT_EQ(command(QStringLiteral("data"), QStringLiteral("await")), QStringLiteral("invalid_effect"));
    // The graph of another script is as one that does not exist.
    rec.results.clear();
    command(QStringLiteral("other"), QStringLiteral("frame"), {QString::number(graph)});
    ASSERT_FALSE(rec.results.isEmpty());
    EXPECT_TRUE(rec.results.last().second.contains(QStringLiteral("a graph of this script")));

    // 120 graph_frame effects each second for each script. They do not use
    // the budget of the other effects.
    rec.applied.clear();
    command(QStringLiteral("data"), QStringLiteral("frames"), {QStringLiteral("empty"), QStringLiteral("64")});
    command(QStringLiteral("data"), QStringLiteral("frames"), {QStringLiteral("empty"), QStringLiteral("64")});
    // One from before in this second: plain. The effects that a check or the window refused do not count.
    EXPECT_EQ(frames().size() + 1, ScriptHost::MaxGraphFramesPerSecond);
    QVariantMap limits = firstDiagnostic().value(QStringLiteral("graph_frames")).toMap();
    EXPECT_EQ(limits.value(QStringLiteral("rate_limited")).toULongLong(), 128u + 1u - 120u);
    EXPECT_EQ(firstDiagnostic().value(QStringLiteral("dropped_effects")).toULongLong(), 0u);

    // 8 MiB each second: the ninth MiB in one second does nothing.
    host->advanceClockForTest(1000);
    rec.applied.clear();
    waitingWrites.clear();
    command(QStringLiteral("data"), QStringLiteral("frames"), {QStringLiteral("mib"), QStringLiteral("9")});
    EXPECT_EQ(frames().size(), 8);
    limits = firstDiagnostic().value(QStringLiteral("graph_frames")).toMap();
    EXPECT_EQ(limits.value(QStringLiteral("bytes_limited")).toULongLong(), 1u);
    // The 8 MiB wait for the graph to run: in the next second, a new MiB
    // takes the place of the oldest whole graph_frame.
    ASSERT_EQ(waitingWrites[graph].size(), 8u);
    const std::uint64_t oldest = waitingWrites[graph].front().serial;
    host->advanceClockForTest(1000);
    command(QStringLiteral("data"), QStringLiteral("frames"), {QStringLiteral("mib")});
    EXPECT_EQ(frames().size(), 9);
    ASSERT_EQ(droppedWrites.size(), 1u);
    EXPECT_EQ(droppedWrites[0], std::make_pair(graph, oldest));
    EXPECT_EQ(
        firstDiagnostic().value(QStringLiteral("graph_frames")).toMap().value(QStringLiteral("dropped")).toULongLong(),
        1u);

    // A graph that has ended takes no data.
    host->graphChanged(graph, QStringLiteral("ended"), QStringLiteral("released"));
    EXPECT_TRUE(errorOf(QStringLiteral("empty")).contains(QStringLiteral("ended")));
}

TEST_F(ScriptHostTest, OnGraphFrameComesAtItsRateAlsoWhenTheGraphDoesNotRun)
{
    WRITE(user, QStringLiteral("data.luau"), GRAPH_FRAME_SCRIPT);
    host->setEnabled(true);
    const auto command = [this](const QString& name, const QStringList& args = {}, bool remote = false) {
        Client& client = newClient();
        startRequest({QStringLiteral("data"), name, args, QStringLiteral("/work"), 7, std::nullopt,
                      remote ? QStringLiteral("remote") : QStringLiteral("shell"),
                      remote ? QStringLiteral("box") : QString()},
                     client);
        EXPECT_TRUE(await(
            [&] {
                return client.status.has_value();
            },
            20000));
        return client.out.trimmed();
    };
    const auto titles = [this] {
        QStringList out;
        for (const QVariantMap& e : appliedOf(QStringLiteral("set_title")))
            out << e.value(QStringLiteral("title")).toString();
        return out;
    };
    QByteArray bytes(16, '\0');
    bytes[1] = 42;
    bool ran = true;
    graphFrameHook = [&](std::uint64_t) {
        return QVariantMap{
            {QStringLiteral("ran"), std::exchange(ran, false)},
            {QStringLiteral("frame"), 3},
            {QStringLiteral("time"), 1.5},
            {QStringLiteral("canvas"), QVariantMap{{QStringLiteral("width"), 640}, {QStringLiteral("height"), 480}}},
            {QStringLiteral("readback"), QVariantMap{{QStringLiteral("raw"), bytes}}}};
    };
    const std::uint64_t graph = graphOf(command(QStringLiteral("make")));
    ASSERT_NE(graph, 0u);
    const QString id = QString::number(graph);
    host->advanceClockForTest(0);

    // With no frame rate, only the test calls it. The readback is a Luau buffer.
    pump();
    EXPECT_TRUE(titles().isEmpty());
    host->graphFrameTick(graph);
    ASSERT_EQ(titles().size(), 1);
    EXPECT_EQ(titles().last(), id + QStringLiteral(":true:3:1.5:640x480:16:42:0"));
    // While the pane does not show, it comes with ran = false, and delta counts the seconds between calls.
    host->advanceClockForTest(500);
    host->graphFrameTick(graph);
    EXPECT_EQ(titles().last(), id + QStringLiteral(":false:3:1.5:640x480:16:42:0.5"));
    // With no window that holds the graph, the call still comes.
    graphFrameHook = {};
    host->graphFrameTick(graph);
    EXPECT_EQ(titles().last(), id + QStringLiteral(":false:0:0:0x0:-1:-1:0"));
    EXPECT_EQ(titles().size(), 3);

    // A call is dropped, not delayed, while the handler of the last one waits.
    command(QStringLiteral("wait"));
    host->graphFrameTick(graph);
    const quint64 droppedBefore = firstDiagnostic().value(QStringLiteral("dropped_callbacks")).toULongLong();
    host->graphFrameTick(graph);
    host->graphFrameTick(graph);
    EXPECT_EQ(firstDiagnostic().value(QStringLiteral("dropped_callbacks")).toULongLong(), droppedBefore + 2);
    EXPECT_EQ(titles().size(), 3);
    host->graphChanged(graph, QStringLiteral("ended"), QStringLiteral("released"));
    // An ended graph has no calls.
    host->graphFrameTick(graph);
    EXPECT_EQ(titles().size(), 3);

    // A graph that the handler of a remote run made gets no readback without
    // Control.allowRemoteReadText.
    graphFrameHook = [&](std::uint64_t) {
        return QVariantMap{{QStringLiteral("readback"), QVariantMap{{QStringLiteral("raw"), bytes}}}};
    };
    const std::uint64_t remote = graphOf(command(QStringLiteral("make"), {}, true));
    ASSERT_NE(remote, 0u);
    host->graphFrameTick(remote);
    EXPECT_TRUE(titles().last().endsWith(QStringLiteral(":-1:-1:0"))) << titles().last().toStdString();
    ScriptHost::CommandLimits limits;
    limits.remoteReadText = true;
    host->setCommandLimits(limits);
    host->graphFrameTick(remote);
    EXPECT_TRUE(titles().last().contains(QStringLiteral(":16:42:"))) << titles().last().toStdString();
    host->graphChanged(remote, QStringLiteral("ended"), QStringLiteral("released"));

    // frame_rate: a timer calls it while the graph lives.
    host->setCommandLimits({});
    const qsizetype before = titles().size();
    const std::uint64_t timed = graphOf(command(QStringLiteral("make"), {QStringLiteral("50")}));
    ASSERT_NE(timed, 0u);
    EXPECT_TRUE(await(
        [&] {
            return titles().size() >= before + 5;
        },
        5000));
    host->graphChanged(timed, QStringLiteral("ended"), QStringLiteral("released"));
    const qsizetype ended = titles().size();
    EXPECT_FALSE(await(
        [&] {
            return titles().size() > ended;
        },
        200));
}

TEST_F(ScriptHostTest, TheGraphExamplesCompileAndSendTheirData)
{
    for (const QString& name : {QStringLiteral("load-glow.luau"), QStringLiteral("window-drift.luau")})
        ASSERT_TRUE(
            QFile::copy(QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS) + QStringLiteral("/") + name, user.filePath(name)));
    host->setEnabled(true);
    const auto command = [this](const QString& script, const QStringList& args = {}) {
        Client& client = newClient();
        start(script, script, client, args);
        EXPECT_TRUE(await(
            [&] {
                return client.status.has_value();
            },
            30000));
        EXPECT_EQ(client.status.value_or(-1), 0) << client.err.toStdString();
    };
    // Each graph compiles its GLSL on the worker: the effect has the program.
    const auto made = [this](qsizetype index) {
        const QList<QVariantMap> graphs = appliedOf(QStringLiteral("graph"));
        if (graphs.size() <= index)
            return QVariantMap{};
        const QVariantMap& effect = graphs[index];
        const auto program = effect.value(QStringLiteral("program")).value<AfterglowRender::ShaderProgramPtr>();
        EXPECT_TRUE(program && program->graph()) << effect.value(QStringLiteral("chain")).toString().toStdString();
        return effect;
    };

    command(QStringLiteral("load-glow"));
    const QVariantMap glow = made(0);
    EXPECT_EQ(glow.value(QStringLiteral("chain")), QStringLiteral("background"));
    const std::uint64_t graph = glow.value(QStringLiteral("graph")).toULongLong();
    ASSERT_NE(graph, 0u);
    // Each second, a sample of /proc/loadavg goes into the buffer, with the peak.
    host->graphFrameTick(graph);
    ASSERT_TRUE(await([&] {
        return !appliedOf(QStringLiteral("graph_frame")).isEmpty();
    }));
    const QVariantMap frame = appliedOf(QStringLiteral("graph_frame")).first();
    EXPECT_EQ(frame.value(QStringLiteral("graph")).toULongLong(), graph);
    EXPECT_GE(frame.value(QStringLiteral("uniforms")).toMap().value(QStringLiteral("peak")).toDouble(), 1.0);
    const QVariantList writes = frame.value(QStringLiteral("writes")).toList();
    ASSERT_EQ(writes.size(), 1);
    EXPECT_EQ(writes[0].toMap().value(QStringLiteral("buffer")), QStringLiteral("raw"));
    EXPECT_EQ(writes[0].toMap().value(QStringLiteral("data")).toByteArray().size(), 128 * 4);

    // The window example: a window background, then a graph on the window chain in its place.
    command(QStringLiteral("window-drift"));
    EXPECT_EQ(made(1).value(QStringLiteral("chain")), QStringLiteral("background"));
    command(QStringLiteral("window-drift"), {QStringLiteral("over")});
    EXPECT_EQ(appliedOf(QStringLiteral("graph_release")).size(), 1);
    EXPECT_EQ(made(2).value(QStringLiteral("chain")), QStringLiteral("window"));
    for (const auto& entry : host->diagnostics())
        EXPECT_EQ(entry.toMap().value(QStringLiteral("handler_errors")).toULongLong(), 0u)
            << entry.toMap().value(QStringLiteral("last_error")).toString().toStdString();
}

TEST(GraphStrikes, AFileThatIsNotValidHoldsNoStrikes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("state/graph-strikes.json"));
    GraphStrikes strikes(path);
    // No file: no strikes, and no error.
    EXPECT_TRUE(strikes.load().isEmpty());
    EXPECT_TRUE(strikes.strikes().empty());
    const QByteArray hash = GraphStrikes::sourceHash("return {}");
    EXPECT_EQ(hash.size(), 64);
    const QDateTime at = QDateTime::fromString(QStringLiteral("2026-12-04T10:00:00Z"), Qt::ISODate);
    EXPECT_TRUE(strikes.add({{QStringLiteral("glow"), hash}}, at).isEmpty());
    GraphStrikes again(path);
    EXPECT_TRUE(again.load().isEmpty());
    ASSERT_TRUE(again.strike(QStringLiteral("glow"), hash));
    EXPECT_EQ(again.strike(QStringLiteral("glow"), hash)->at, at);
    // A strike is for one source.
    EXPECT_FALSE(again.strike(QStringLiteral("glow"), GraphStrikes::sourceHash("return { }")));
    // An entry with a hash that no source has holds no strike.
    for (const QByteArray& text :
         {QByteArray("not json"), QByteArray("[]"), QByteArray(R"({"scripts": {"glow": {"source": "abc"}}})")}) {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(text);
        file.close();
        GraphStrikes broken(path);
        static_cast<void>(broken.load());
        EXPECT_TRUE(broken.strikes().empty()) << text.constData();
    }
}

TEST_F(ScriptHostTest, ManifestCommandsAreChecked)
{
    const QByteArray handler = " run_command = function() end }";
    const std::pair<const char*, const char*> cases[] = {
        {"{ ['bad id!'] = { summary = 'x' } }", "must be 1 to 64"},
        {"{ ['--help'] = { summary = 'x' } }", "must not start with -"},
        {"{ go = { summary = '   ' } }", "needs a summary"},
        {"{ go = { summary = 'x', palette = ' ' } }", "palette must not be blank"},
        {"{ go = { usage = 'X' } }", "needs a summary"},
        {"{ go = { summary = 'x', stdin = 'yes' } }", "stdin must be a boolean"},
        {"{ go = { summary = 'x', remote = 1 } }", "remote must be a boolean"},
        {"{ go = { summary = 'x', title = 'y' } }", "unknown field title"},
        {"{ go = { summary = string.rep('x', 513) } }", "at most 512"},
        {"{ go = { summary = 'a\\nb' } }", "no control characters"},
        {"{ go = { summary = 'a\\u{2028}b' } }", "line or paragraph separators"},
        {"{ go = { summary = 'a\\u{202E}b' } }", "bidirectional controls"},
        {"{ go = 'x' }", "must be a table of fields"},
        {"{ 'go' }", "must map command names"},
    };
    int i = 0;
    for (const auto& [commands, error] : cases) {
        const QString name = QStringLiteral("bad%1.luau").arg(i++);
        WRITE(user, name, "return { metadata = { commands = " + QByteArray(commands) + " }," + handler);
    }
    QByteArray most;
    for (int k = 0; k < MaxScriptCommands; ++k)
        most += "c" + QByteArray::number(k) + " = { summary = 'x' },";
    const QByteArray many = most + "extra = { summary = 'x' },";
    WRITE(user, QStringLiteral("many.luau"), "return { metadata = { commands = {" + many + "} }," + handler);
    WRITE(user, QStringLiteral("most.luau"), "return { metadata = { commands = {" + most + "} }," + handler);
    // An id that `aglow run` would read as an option.
    WRITE(user, QStringLiteral("-dash.luau"), "return {}");
    WRITE(user, QStringLiteral("nohandler.luau"), "return { metadata = { commands = { go = { summary = 'x' } } } }");
    host->setEnabled(true);
    // At the limit, a script loads.
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("most")});
    EXPECT_EQ(host->commands().size(), MaxScriptCommands);
    // Each file's own error: a message that another file gave proves nothing.
    QHash<QString, QString> errors;
    for (const QVariant& d : host->diagnostics())
        errors.insert(QFileInfo(d.toMap().value(QStringLiteral("path")).toString()).fileName(),
                      d.toMap().value(QStringLiteral("error")).toString());
    EXPECT_EQ(
        errors.value(QStringLiteral("-dash.luau")),
        QStringLiteral("The script id -dash must be 1 to 64 letters, digits, _ and -, and must not start with -"));
    i = 0;
    for (const auto& [commands, error] : cases) {
        const QString message = errors.value(QStringLiteral("bad%1.luau").arg(i++));
        EXPECT_TRUE(message.contains(QLatin1String(error)))
            << commands << " " << error << ": " << message.toStdString();
    }
    EXPECT_EQ(errors.value(QStringLiteral("many.luau")),
              QStringLiteral("A script has at most %1 commands").arg(MaxScriptCommands));
    EXPECT_EQ(errors.value(QStringLiteral("nohandler.luau")),
              QStringLiteral("A script with commands needs a run_command function"));
}

TEST_F(ScriptHostTest, UserScriptReplacesSystemScript)
{
    // The system file sorts last: the order of names alone would load it.
    WRITE(system, QStringLiteral("b.luau"),
          "return { metadata = { id = 'same', commands={sys={summary='sys',palette='sys'}} }, run_command = function() "
          "end }");
    WRITE(user, QStringLiteral("a.luau"),
          "return { metadata = { id = 'same', commands={user={summary='user',palette='user'}} }, run_command = "
          "function() end }");
    host->setEnabled(true);
    ASSERT_EQ(host->commands().size(), 1);
    EXPECT_EQ(host->commands()[0].token(), QStringLiteral("same.user"));
    QString superseded;
    for (const QVariant& d : host->diagnostics())
        if (d.toMap().value(QStringLiteral("status")) == QLatin1String("superseded"))
            superseded = d.toMap().value(QStringLiteral("path")).toString();
    EXPECT_EQ(superseded, system.filePath(QStringLiteral("b.luau")));
}

// A package of the library loads only when Scripts.packages turns it on. A
// copy in a scripts directory overrides it, and a script of a scripts
// directory loads unless its entry is off. Each change applies at once.
TEST_F(ScriptHostTest, HostGivesTheApiVersionAndTheGrantOfEachScript)
{
    QTemporaryDir library;
    ASSERT_TRUE(library.isValid());
    // Each script tells its afterglow.host on a bell: "<id> <api> <full trust> <permissions>".
    // As a title, which needs no permission, so every grant can tell it.
    const QByteArray tell = R"(
local id = ...
return {on_bell = function(ev)
    return afterglow.set_title(ev.pane, string.format("%s %d %s %s", id, afterglow.host.api,
        tostring(afterglow.host.full_trust), table.concat(afterglow.host.permissions, ",")))
end}
)";
    const auto writePackage = [&](const QString& root, const QString& id, const QString& permissions) {
        ASSERT_TRUE(QDir(root).mkpath(id));
        QFile manifest(root + QLatin1Char('/') + id + QStringLiteral("/package.json"));
        ASSERT_TRUE(manifest.open(QIODevice::WriteOnly));
        manifest.write(QStringLiteral(R"({"id": "%1", "version": "1.0.0", "api_version": 1, "entry": "main",
            "modules": {"main": "init.luau"}%2})")
                           .arg(id, permissions)
                           .toUtf8());
        manifest.close();
        QFile entry(root + QLatin1Char('/') + id + QStringLiteral("/init.luau"));
        ASSERT_TRUE(entry.open(QIODevice::WriteOnly));
        // A package module gets no arguments: the ID is in the source.
        entry.write("local function f(...)\n" + tell + "\nend\nreturn f(\"" + id.toUtf8() + "\")");
    };
    const QString declared =
        QStringLiteral(R"(, "permissions": {"mux": "Shows sessions", "terminal.read": "Reads the screen"})");
    writePackage(user.path(), QStringLiteral("local-full"), {});
    writePackage(user.path(), QStringLiteral("local-declared"), declared);
    writePackage(library.path(), QStringLiteral("bundled-declared"), declared);
    writePackage(library.path(), QStringLiteral("bundled-none"), {});
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("single.luau"), "local function f(...)\n" + tell + "\nend\nreturn f(\"single\")");
    host->setLibraryPaths({library.path()});
    host->setPackageStates(
        {{QStringLiteral("bundled-declared"), true}, {QStringLiteral("bundled-none"), true}},
        {{QStringLiteral("bundled-declared"), {QStringLiteral("mux"), QStringLiteral("terminal.read")}}});
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds().size(), 5) << host->scriptIds().join(QLatin1Char(' ')).toStdString();
    host->dispatch(QStringLiteral("on_bell"), 7);
    QStringList told;
    for (const QVariantMap& effect : std::as_const(rec.applied))
        told << effect.value(QStringLiteral("title")).toString();
    told.sort();
    const QString all = packagePermissionNames().join(QLatin1Char(','));
    // The permissions in the order of packagePermissionNames, not of the manifest.
    EXPECT_EQ(told,
              (QStringList{QStringLiteral("bundled-declared 1 false terminal.read,mux"),
                           QStringLiteral("bundled-none 1 false "),
                           QStringLiteral("local-declared 1 false terminal.read,mux"),
                           QStringLiteral("local-full 1 true ") + all, QStringLiteral("single 1 true ") + all}));
    for (const QVariant& d : host->diagnostics()) {
        const QVariantMap row = d.toMap();
        if (row.value(QStringLiteral("id")) == QLatin1String("bundled-declared")) {
            EXPECT_FALSE(row.value(QStringLiteral("full_trust")).toBool());
            EXPECT_EQ(row.value(QStringLiteral("permissions")).toStringList(),
                      (QStringList{QStringLiteral("terminal.read"), QStringLiteral("mux")}));
        }
    }

    // A change of the permissions of a manifest replaces the instance, which
    // then reports its new grant.
    writePackage(user.path(), QStringLiteral("local-declared"),
                 QStringLiteral(R"(, "permissions": {"process": "Runs git"})"));
    if (HasFatalFailure())
        return;
    host->reload();
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_bell"), 7);
    QStringList changed;
    for (const QVariantMap& effect : std::as_const(rec.applied))
        changed << effect.value(QStringLiteral("title")).toString();
    EXPECT_TRUE(changed.contains(QStringLiteral("local-declared 1 false process")))
        << changed.join(QLatin1Char(' ')).toStdString();

    // Frozen: a script cannot give itself more.
    WRITE(user, QStringLiteral("grab.luau"), R"(
return {on_bell = function()
    local ok = pcall(function() table.insert(afterglow.host.permissions, "process") end)
    local ok2 = pcall(function() afterglow.host.full_trust = true end)
    local ok3 = pcall(function() afterglow.host = {} end)
    return afterglow.copy(tostring(ok) .. tostring(ok2) .. tostring(ok3))
end}
)");
    host->reload();
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_bell"), 7);
    QStringList frozen;
    for (const QVariantMap& effect : std::as_const(rec.applied))
        frozen << effect.value(QStringLiteral("text")).toString();
    EXPECT_TRUE(frozen.contains(QStringLiteral("falsefalsefalse"))) << frozen.join(QLatin1Char(' ')).toStdString();
}

// Every effect, generic action and handler of the API is in the permission
// map, also those that need nothing: a new one that is not fails here, so it
// cannot skip the check.
TEST(ScriptPermissionsTest, MapCoversEveryEffectActionAndHandler)
{
    QStringList kinds = ScriptHost::effectKinds();
    QStringList mapped = ScriptPermissions::effects();
    kinds.sort();
    mapped.sort();
    EXPECT_EQ(kinds, mapped) << "add each new kind of effect to effectTable() in ScriptPermissions.cpp";

    QStringList tokens;
    for (const Action action : Keybinds::allActions()) {
        tokens << Keybinds::token(action);
        // What moves pane text somewhere needs the permission to read it.
        if (Keybinds::readsPaneText(action)) {
            EXPECT_TRUE(ScriptPermissions::ofAction(Keybinds::token(action)).contains(QStringLiteral("terminal.read")))
                << Keybinds::token(action).toStdString();
        }
    }
    QStringList actions = ScriptPermissions::actions();
    tokens.sort();
    actions.sort();
    EXPECT_EQ(tokens, actions) << "add each new action to actionTable() or freeActions() in ScriptPermissions.cpp";

    // The handlers that the declarations name.
    QFile declarations(QStringLiteral(AFTERGLOW_SCRIPT_DECLARATIONS));
    ASSERT_TRUE(declarations.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(declarations.readAll());
    QSet<QString> handlers{QStringLiteral("run_command"), QStringLiteral("migrate")};
    for (const QRegularExpressionMatch& match : QRegularExpression(QStringLiteral("\\bon_[a-z_]+")).globalMatch(text))
        handlers.insert(match.captured());
    ASSERT_GT(handlers.size(), 20);
    for (const QString& handler : std::as_const(handlers))
        EXPECT_TRUE(ScriptPermissions::hasHandler(handler))
            << handler.toStdString() << ": add it to handlerTable() or freeHandlers() in ScriptPermissions.cpp";

    // Unknown names need every permission: a gap fails closed.
    EXPECT_EQ(ScriptPermissions::ofAction(QStringLiteral("no_such_action")), packagePermissionNames());
    EXPECT_EQ(ScriptPermissions::ofEffect({{QStringLiteral("kind"), QStringLiteral("no_such_effect")}}),
              packagePermissionNames());
}

TEST(ScriptPermissionsTest, FieldsOfAnEffectCanNeedMore)
{
    const auto of = [](const QVariantMap& effect) {
        QStringList needed = ScriptPermissions::ofEffect(effect);
        needed.sort();
        return needed.join(QLatin1Char(' '));
    };
    const QString split = QStringLiteral("split");
    EXPECT_EQ(of({{QStringLiteral("kind"), split}, {QStringLiteral("command"), QStringList{}}}), QString());
    EXPECT_EQ(of({{QStringLiteral("kind"), split}, {QStringLiteral("command"), QStringList{QStringLiteral("htop")}}}),
              QStringLiteral("process"));
    // The shell starts with an environment that can run anything.
    EXPECT_EQ(
        of({{QStringLiteral("kind"), split},
            {QStringLiteral("options"),
             QVariantMap{{QStringLiteral("env"), QVariantMap{{QStringLiteral("BASH_ENV"), QStringLiteral("/x")}}}}}}),
        QStringLiteral("process"));
    EXPECT_EQ(of({{QStringLiteral("kind"), QStringLiteral("mux_new")},
                  {QStringLiteral("command"), QStringList{QStringLiteral("claude")}},
                  {QStringLiteral("agent"), true}}),
              QStringLiteral("mux mux.agent process"));
    EXPECT_EQ(
        of({{QStringLiteral("kind"), QStringLiteral("action")}, {QStringLiteral("name"), QStringLiteral("paste")}}),
        QStringLiteral("terminal.input terminal.read"));
    EXPECT_EQ(
        of({{QStringLiteral("kind"), QStringLiteral("action")}, {QStringLiteral("name"), QStringLiteral("next_tab")}}),
        QString());
}

TEST_F(ScriptHostTest, PackagesWithAGrantGetOnlyWhatItCovers)
{
    QTemporaryDir library;
    ASSERT_TRUE(library.isValid());
    const auto writePackage = [&](const QString& root, const QString& id, const QString& extra,
                                  const QByteArray& source) {
        ASSERT_TRUE(QDir(root).mkpath(id));
        QFile manifest(root + QLatin1Char('/') + id + QStringLiteral("/package.json"));
        ASSERT_TRUE(manifest.open(QIODevice::WriteOnly));
        manifest.write(QStringLiteral(R"({"id": "%1", "version": "1.0.0", "api_version": 1, "entry": "main",
            "modules": {"main": "init.luau"}%2})")
                           .arg(id, extra)
                           .toUtf8());
        manifest.close();
        QFile entry(root + QLatin1Char('/') + id + QStringLiteral("/init.luau"));
        ASSERT_TRUE(entry.open(QIODevice::WriteOnly));
        entry.write(source);
    };
    // Each effect once: those that its grant does not cover are refused.
    const QByteArray tries = R"(
return {on_bell = function(ev)
    return {
        afterglow.read_text(ev.pane, "screen"),
        afterglow.send_text(ev.pane, "rm -rf ~\n"),
        afterglow.copy("x"),
        afterglow.split(ev.pane, "right"),
        afterglow.split(ev.pane, "right", "htop"),
        afterglow.action(ev.pane, "paste"),
        afterglow.action(ev.pane, "next_tab"),
        afterglow.mux_kill("work"),
        afterglow.read_file("f", "/etc/hostname"),
        afterglow.set_title(ev.pane, "free"),
    }
end}
)";
    writePackage(library.path(), QStringLiteral("reader"),
                 QStringLiteral(R"(, "permissions": {"terminal.read": "Reads the screen"})"), tries);
    writePackage(library.path(), QStringLiteral("none"), {}, tries);
    // A package of a scripts directory with no permissions field: full trust (D3).
    writePackage(user.path(), QStringLiteral("own"), {}, R"(
return {on_bell = function(ev)
    return {afterglow.send_text(ev.pane, "ls\n"), afterglow.copy("y")}
end}
)");
    if (HasFatalFailure())
        return;
    host->setLibraryPaths({library.path()});
    host->setPackageStates({{QStringLiteral("reader"), true}, {QStringLiteral("none"), true}},
                           {{QStringLiteral("reader"), {QStringLiteral("terminal.read")}}});
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds().size(), 3);
    host->dispatch(QStringLiteral("on_bell"), 7);
    pump();
    // effectApplied gives no script ID here: count each outcome by kind.
    QMap<QString, QStringList> refused;
    QStringList passed;
    for (const auto& [effect, error] : std::as_const(rec.results)) {
        const QString kind = effect.value(QStringLiteral("kind")).toString()
            + (effect.value(QStringLiteral("kind")) == QLatin1String("action")
                   ? QLatin1Char(':') + effect.value(QStringLiteral("name")).toString()
                   : QString())
            + (effect.value(QStringLiteral("command")).toStringList().isEmpty() ? QString() : QStringLiteral("+cmd"));
        if (error.contains(QLatin1String("needs the permission")))
            refused[kind] << error;
        else if (error.isEmpty())
            passed << kind;
    }
    // reader: read_text passes. none: refused too.
    EXPECT_EQ(refused.value(QStringLiteral("read_text")).size(), 1);
    EXPECT_EQ(passed.count(QStringLiteral("read_text")), 1);
    // Both refuse what neither has; own does what it likes.
    EXPECT_EQ(refused.value(QStringLiteral("send_text")).size(), 2);
    EXPECT_EQ(passed.count(QStringLiteral("send_text")), 1);
    EXPECT_EQ(refused.value(QStringLiteral("copy")).size(), 2);
    EXPECT_EQ(passed.count(QStringLiteral("copy")), 1);
    EXPECT_EQ(refused.value(QStringLiteral("split+cmd")).size(), 2);
    EXPECT_EQ(passed.count(QStringLiteral("split")), 2);
    EXPECT_EQ(refused.value(QStringLiteral("action:paste")).size(), 2);
    EXPECT_EQ(passed.count(QStringLiteral("action:next_tab")), 2);
    EXPECT_EQ(refused.value(QStringLiteral("mux_kill")).size(), 2);
    EXPECT_EQ(refused.value(QStringLiteral("read_file")).size(), 2);
    EXPECT_EQ(passed.count(QStringLiteral("set_title")), 2);
    // The error names the effect, the permission and the package.
    EXPECT_TRUE(
        refused.value(QStringLiteral("send_text"))
            .contains(QStringLiteral("send_text needs the permission terminal.input, which reader does not have")))
        << refused.value(QStringLiteral("send_text")).join(QLatin1Char('\n')).toStdString();
    EXPECT_TRUE(
        refused.value(QStringLiteral("action:paste"))
            .contains(QStringLiteral("action paste needs the permission terminal.input, which reader does not have")));
    // Nothing that was refused reached the window: only own sends text.
    EXPECT_EQ(std::count_if(rec.applied.cbegin(), rec.applied.cend(),
                            [](const QVariantMap& effect) {
                                return effect.value(QStringLiteral("kind")) == QLatin1String("send_text");
                            }),
              1);
}

TEST_F(ScriptHostTest, WithoutTerminalReadCommandLinesAreBlank)
{
    QTemporaryDir library;
    ASSERT_TRUE(library.isValid());
    paneState[7].insert(QStringLiteral("command"), QStringLiteral("mysql -psecret"));
    const QByteArray tell = R"(
return {on_command_finished = function(ev)
    local listed = ""
    for _, p in ev.terminal.panes do
        if p.id == 7 then listed = p.command end
    end
    return afterglow.set_title(ev.pane, ev.command .. "|" .. ev.pane.command .. "|" .. listed)
end, on_user_var = function(ev)
    return afterglow.set_window_title(ev.pane, ev.name .. "=" .. ev.value)
end}
)";
    for (const auto& [id, extra] :
         {std::pair{QStringLiteral("reader"), QStringLiteral(R"(, "permissions": {"terminal.read": "Reads"})")},
          std::pair{QStringLiteral("blind"), QString()}}) {
        ASSERT_TRUE(QDir(library.path()).mkpath(id));
        QFile manifest(library.filePath(id + QStringLiteral("/package.json")));
        ASSERT_TRUE(manifest.open(QIODevice::WriteOnly));
        manifest.write(QStringLiteral(R"({"id": "%1", "version": "1.0.0", "api_version": 1, "entry": "main",
            "modules": {"main": "init.luau"}%2})")
                           .arg(id, extra)
                           .toUtf8());
        manifest.close();
        QFile entry(library.filePath(id + QStringLiteral("/init.luau")));
        ASSERT_TRUE(entry.open(QIODevice::WriteOnly));
        entry.write(tell);
    }
    host->setLibraryPaths({library.path()});
    host->setPackageStates({{QStringLiteral("reader"), true}, {QStringLiteral("blind"), true}},
                           {{QStringLiteral("reader"), {QStringLiteral("terminal.read")}}});
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds().size(), 2);
    host->dispatch(QStringLiteral("on_command_finished"), 7,
                   {{QStringLiteral("command"), QStringLiteral("mysql -psecret")},
                    {QStringLiteral("exit_code"), 0},
                    {QStringLiteral("duration_ms"), 5}});
    QStringList titles;
    for (const QVariantMap& effect : std::as_const(rec.applied))
        titles << effect.value(QStringLiteral("title")).toString();
    titles.sort();
    EXPECT_EQ(titles,
              (QStringList{QStringLiteral("mysql -psecret|mysql -psecret|mysql -psecret"), QStringLiteral("||")}));

    // A user variable keeps its name, and its value only with terminal.read.
    rec.applied.clear();
    host->dispatch(
        QStringLiteral("on_user_var"), 7,
        {{QStringLiteral("name"), QStringLiteral("token")}, {QStringLiteral("value"), QStringLiteral("s3cr3t")}});
    titles.clear();
    for (const QVariantMap& effect : std::as_const(rec.applied))
        titles << effect.value(QStringLiteral("title")).toString();
    titles.sort();
    EXPECT_EQ(titles, (QStringList{QStringLiteral("token="), QStringLiteral("token=s3cr3t")}));
}

// A scripts directory that leads to a directory of the library holds its
// packages: they keep the grant of their manifest, not full trust.
TEST_F(ScriptHostTest, ALinkToTheLibraryGivesNoFullTrust)
{
    QTemporaryDir library;
    ASSERT_TRUE(library.isValid());
    ASSERT_TRUE(QDir(library.path()).mkpath(QStringLiteral("bare")));
    WRITE(library, QStringLiteral("bare/package.json"),
          R"({"id": "bare", "version": "1.0.0", "api_version": 1, "entry": "main", "modules": {"main": "init.luau"}})");
    WRITE(library, QStringLiteral("bare/init.luau"),
          "return {on_bell = function(ev) return afterglow.send_text(ev.pane, 'x') end}");
    const QString link = stateDir.filePath(QStringLiteral("scripts-link"));
    ASSERT_TRUE(QFile::link(library.path(), link));
    host->setSearchPaths({link});
    host->setLibraryPaths({library.path()});
    host->setPackageStates({{QStringLiteral("bare"), true}});
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("bare")});
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(rec.results.isEmpty());
    EXPECT_TRUE(rec.results.last().second.contains(QLatin1String("needs the permission terminal.input")))
        << rec.results.last().second.toStdString();
}

// A package folder in a directory of the library that is a link to a folder
// elsewhere (a checkout linked in, or a Nix profile that links each package)
// is a package of the library: it keeps the grant of its manifest.
TEST_F(ScriptHostTest, ALinkedPackageInTheLibraryGivesNoFullTrust)
{
    QTemporaryDir library;
    QTemporaryDir elsewhere;
    ASSERT_TRUE(library.isValid());
    ASSERT_TRUE(elsewhere.isValid());
    ASSERT_TRUE(QDir(elsewhere.path()).mkpath(QStringLiteral("bare")));
    WRITE(elsewhere, QStringLiteral("bare/package.json"),
          R"({"id": "bare", "version": "1.0.0", "api_version": 1, "entry": "main", "modules": {"main": "init.luau"}})");
    WRITE(elsewhere, QStringLiteral("bare/init.luau"),
          "return {on_bell = function(ev) return afterglow.send_text(ev.pane, 'x') end}");
    ASSERT_TRUE(QFile::link(elsewhere.filePath(QStringLiteral("bare")), library.filePath(QStringLiteral("bare"))));
    host->setSearchPaths({library.path()});
    host->setLibraryPaths({library.path()});
    host->setPackageStates({{QStringLiteral("bare"), true}});
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("bare")});
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(rec.results.isEmpty());
    EXPECT_TRUE(rec.results.last().second.contains(QLatin1String("needs the permission terminal.input")))
        << rec.results.last().second.toStdString();
}

TEST_F(ScriptHostTest, MuxEventsAndRemoteCommandsNeedTheirPermissions)
{
    QTemporaryDir library;
    ASSERT_TRUE(library.isValid());
    const auto writePackage = [&](const QString& id, const QString& extra) {
        ASSERT_TRUE(QDir(library.path()).mkpath(id));
        QFile manifest(library.filePath(id + QStringLiteral("/package.json")));
        ASSERT_TRUE(manifest.open(QIODevice::WriteOnly));
        manifest.write(QStringLiteral(R"({"id": "%1", "version": "1.0.0", "api_version": 1, "entry": "main",
            "modules": {"main": "init.luau"}%2})")
                           .arg(id, extra)
                           .toUtf8());
        manifest.close();
        QFile entry(library.filePath(id + QStringLiteral("/init.luau")));
        ASSERT_TRUE(entry.open(QIODevice::WriteOnly));
        entry.write("return {on_mux_changed = function() end, run_command = function() end}");
    };
    writePackage(QStringLiteral("watcher"), {});
    writePackage(QStringLiteral("remote-less"),
                 QStringLiteral(R"(, "commands": {"hi": {"summary": "s", "remote": true}})"));
    if (HasFatalFailure())
        return;
    host->setLibraryPaths({library.path()});
    host->setPackageStates({{QStringLiteral("watcher"), true}, {QStringLiteral("remote-less"), true}});
    host->setEnabled(true);
    // A handler of mux events without mux does not turn the watch on.
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("watcher")});
    EXPECT_FALSE(muxWatches.contains(true));
    QString loadError;
    for (const QVariant& d : host->diagnostics())
        if (d.toMap().value(QStringLiteral("path")).toString().contains(QLatin1String("remote-less")))
            loadError = d.toMap().value(QStringLiteral("error")).toString();
    EXPECT_EQ(loadError, QStringLiteral("Command hi is remote, which needs the permission remote"));

    writePackage(QStringLiteral("watcher"), QStringLiteral(R"(, "permissions": {"mux": "Lists sessions"})"));
    writePackage(
        QStringLiteral("remote-less"),
        QStringLiteral(R"(, "commands": {"hi": {"summary": "s", "remote": true}}, "permissions": {"remote": "r"})"));
    if (HasFatalFailure())
        return;
    host->reload();
    // An update that declares new permissions waits for their approval (D13).
    const auto status = [&](const QString& id) {
        for (const QVariant& d : host->diagnostics())
            if (d.toMap().value(QStringLiteral("id")) == id)
                return d.toMap().value(QStringLiteral("status")).toString();
        return QString();
    };
    ASSERT_TRUE(await(
        [&] {
            return host->scriptIds().isEmpty();
        },
        5000));
    EXPECT_EQ(status(QStringLiteral("watcher")), QStringLiteral("needs-approval"));
    EXPECT_EQ(status(QStringLiteral("remote-less")), QStringLiteral("needs-approval"));
    EXPECT_FALSE(muxWatches.contains(true));
    host->setPackageStates({{QStringLiteral("watcher"), true}, {QStringLiteral("remote-less"), true}},
                           {{QStringLiteral("watcher"), {QStringLiteral("mux")}},
                            {QStringLiteral("remote-less"), {QStringLiteral("remote")}}});
    ASSERT_TRUE(await(
        [&] {
            return host->scriptIds().size() == 2;
        },
        5000));
    EXPECT_TRUE(muxWatches.contains(true));
    EXPECT_EQ(status(QStringLiteral("watcher")), QStringLiteral("active"));
}

TEST_F(ScriptHostTest, LibraryPackagesLoadOnlyWhenTurnedOn)
{
    QTemporaryDir library;
    ASSERT_TRUE(library.isValid());
    const auto writePackage = [](const QString& root, const QString& command) {
        ASSERT_TRUE(QDir(root).mkpath(QStringLiteral("bundled")));
        QFile manifest(root + QStringLiteral("/bundled/package.json"));
        ASSERT_TRUE(manifest.open(QIODevice::WriteOnly));
        manifest.write(
            QStringLiteral(
                R"({"id": "bundled", "version": "1.0.0", "api_version": 1, "entry": "main", "modules": {"main": "init.luau"},
            "commands": {"%1": {"summary": "s", "palette": "p"}}})")
                .arg(command)
                .toUtf8());
        manifest.close();
        QFile entry(root + QStringLiteral("/bundled/init.luau"));
        ASSERT_TRUE(entry.open(QIODevice::WriteOnly));
        entry.write("return { run_command = function() end }");
    };
    writePackage(library.path(), QStringLiteral("fromlibrary"));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("own.luau"), "return {}");
    host->setLibraryPaths({library.path()});
    host->setEnabled(true);
    const auto ids = [&] {
        return host->scriptIds();
    };
    const auto statusOf = [&](const QString& id) {
        QStringList out;
        for (const QVariant& d : host->diagnostics())
            if (d.toMap().value(QStringLiteral("id")) == id)
                out << d.toMap().value(QStringLiteral("status")).toString();
        return out;
    };
    EXPECT_EQ(ids(), QStringList{QStringLiteral("own")});
    EXPECT_EQ(statusOf(QStringLiteral("bundled")), QStringList{QStringLiteral("available")});

    host->setPackageStates({{QStringLiteral("bundled"), true}});
    ASSERT_TRUE(await([&] {
        return ids().contains(QStringLiteral("bundled"));
    }));
    ASSERT_EQ(host->commands().size(), 1);
    EXPECT_EQ(host->commands()[0].token(), QStringLiteral("bundled.fromlibrary"));

    // The user's copy wins, and the library's says so.
    writePackage(user.path(), QStringLiteral("fromuser"));
    if (HasFatalFailure())
        return;
    host->reload();
    ASSERT_TRUE(await([&] {
        return host->commands().size() == 1 && host->commands()[0].token() == QLatin1String("bundled.fromuser");
    }));
    QString overridden;
    for (const QVariant& d : host->diagnostics())
        if (d.toMap().value(QStringLiteral("status")) == QLatin1String("overridden"))
            overridden = d.toMap().value(QStringLiteral("path")).toString();
    EXPECT_EQ(overridden, library.filePath(QStringLiteral("bundled/package.json")));

    // Off: neither copy loads, and a script of a scripts directory stops.
    host->setPackageStates({{QStringLiteral("bundled"), false}, {QStringLiteral("own"), false}});
    ASSERT_TRUE(await([&] {
        return ids().isEmpty();
    })) << ids().join(QLatin1Char(',')).toStdString();
    EXPECT_TRUE(statusOf(QStringLiteral("own")).contains(QStringLiteral("off")));
    EXPECT_TRUE(statusOf(QStringLiteral("bundled")).contains(QStringLiteral("off")));
    EXPECT_TRUE(statusOf(QStringLiteral("bundled")).contains(QStringLiteral("available")));

    // An entry that names nothing.
    host->setPackageStates({{QStringLiteral("missing"), true}});
    ASSERT_TRUE(await([&] {
        return ids().contains(QStringLiteral("own"));
    }));
    EXPECT_EQ(statusOf(QStringLiteral("missing")), QStringList{QStringLiteral("unused-package")});
    // An entry that turns an ID off is not wrong when nothing has the ID:
    // afterglow pkg disable writes one for a package that an upgrade removed.
    host->setPackageStates({{QStringLiteral("missing"), false}});
    ASSERT_TRUE(await([&] {
        return statusOf(QStringLiteral("missing")).isEmpty();
    })) << statusOf(QStringLiteral("missing")).join(QLatin1Char(',')).toStdString();
}

// workspace#148: an installed package loads from the store only while its
// files hash to the pin of the lock file (D15), requires its library from the
// store, and reads its own files without files.read (D6).
TEST_F(ScriptHostTest, InstalledPackagesLoadTheirLibraryAndHoldToTheLock)
{
    // Directories of its own: the test location of QStandardPaths is shared.
    QTemporaryDir dirs;
    ASSERT_TRUE(dirs.isValid());
    PhosphorPackages::AppProfile profile = packageProfile();
    profile.storeDir = dirs.filePath(QStringLiteral("store"));
    profile.linkDir = dirs.filePath(QStringLiteral("packages"));
    profile.lockFile = dirs.filePath(QStringLiteral("packages.lock.json"));
    host->setPackageProfile(profile);
    const PhosphorPackages::Store store(profile);
    const auto cleanup = qScopeGuard([&] {
        PhosphorPackages::removeTree(profile.storeDir);
    });
    PhosphorPackages::Lock lock;
    // Puts @p files into the store as @p id, and pins them in the lock.
    const auto install = [&](const QString& id, PhosphorPackages::Manifest::Kind kind,
                             const QList<QPair<QString, QByteArray>>& files) {
        const QString staging = store.makeStaging();
        ASSERT_FALSE(staging.isEmpty());
        for (const auto& [name, bytes] : files) {
            ASSERT_TRUE(QDir().mkpath(QFileInfo(staging + QLatin1Char('/') + name).absolutePath()));
            QFile file(staging + QLatin1Char('/') + name);
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            file.write(bytes);
        }
        PhosphorPackages::Tree tree;
        ASSERT_TRUE(PhosphorPackages::Tree::compute(staging, profile.limits, tree).isEmpty());
        ASSERT_TRUE(store.adopt(staging, id, tree.hash).isEmpty());
        PhosphorPackages::LockEntry entry;
        entry.id = id;
        entry.version = {0, 3, 1};
        entry.kind = kind;
        entry.source = QStringLiteral("gh:example/") + id;
        entry.commit = QString(40, QLatin1Char('a'));
        entry.tree = tree.hash;
        if (kind == PhosphorPackages::Manifest::Kind::Package)
            entry.range = QStringLiteral("*");
        lock.packages.insert(id, entry);
    };
    install(QStringLiteral("fmt"), PhosphorPackages::Manifest::Kind::Library,
            {{QStringLiteral("package.json"),
              R"({"id": "fmt", "version": "0.3.1", "api_version": 1, "kind": "library", "entry": "init",
                  "modules": {"init": "init.luau"}})"},
             {QStringLiteral("init.luau"), "return { name = \"fmt\", fail = function() error(\"in fmt\") end }"}});
    install(QStringLiteral("tool"), PhosphorPackages::Manifest::Kind::Package,
            {{QStringLiteral("package.json"),
              R"({"id": "tool", "version": "0.3.1", "api_version": 1, "entry": "main",
                  "modules": {"main": "init.luau"}, "assets": {"data": "data/colors.json"},
                  "dependencies": {"fmt": {"source": "gh:example/fmt", "version": "^0.3"}}})"},
             {QStringLiteral("data/colors.json"), "{}"},
             {QStringLiteral("init.luau"), R"(
local fmt = require("@fmt")
assert(fmt.name == "fmt")
local package
return {
    on_load = function(ev) package = ev.package end,
    on_bell = function(ev)
        return {
            afterglow.read_file("own", package.assets.data),
            afterglow.read_file("library", package.libraries.fmt .. "/init.luau"),
            afterglow.read_file("other", "/etc/hostname"),
            afterglow.read_file("up", package.directory .. "/../../../packages.lock.json"),
            afterglow.read_file("relative", "data/colors.json"),
        }
    end,
    on_focus = function() fmt.fail() end,
}
)"}});
    if (HasFatalFailure())
        return;
    ASSERT_TRUE(lock.write(profile.lockFile).isEmpty());
    ASSERT_TRUE(store.link(lock).isEmpty());

    host->setLibraryPaths({profile.linkDir});
    host->setPackageStates({{QStringLiteral("tool"), true}});
    host->setEnabled(true);
    ASSERT_TRUE(await([&] {
        return host->scriptIds().contains(QStringLiteral("tool"));
    })) << host->diagnostics().size();

    // Its own file passes without files.read; another file does not.
    host->dispatch(QStringLiteral("on_bell"), 7);
    pump();
    QStringList refused, passed, other;
    for (const auto& [effect, error] : std::as_const(rec.results)) {
        if (effect.value(QStringLiteral("kind")) != QLatin1String("read_file"))
            continue;
        const QString name = effect.value(QStringLiteral("name")).toString();
        if (error.contains(QLatin1String("needs the permission")))
            refused << name;
        else if (error.isEmpty())
            passed << name;
        else
            other << name + QStringLiteral(": ") + error;
    }
    EXPECT_TRUE(other.isEmpty()) << other.join(QLatin1Char('\n')).toStdString();
    refused.sort();
    passed.sort();
    // A path that leads out of the tree, and a relative path, need files.read.
    EXPECT_EQ(refused, (QStringList{QStringLiteral("other"), QStringLiteral("relative"), QStringLiteral("up")}));
    EXPECT_EQ(passed, (QStringList{QStringLiteral("library"), QStringLiteral("own")}));

    // An error in a library names the library's file, not the package's own
    // init.luau.
    host->dispatch(QStringLiteral("on_focus"), 7);
    pump();
    QString lastError;
    for (const QVariant& d : host->diagnostics())
        if (d.toMap().value(QStringLiteral("id")) == QLatin1String("tool"))
            lastError = d.toMap().value(QStringLiteral("last_error")).toString();
    EXPECT_TRUE(lastError.contains(QLatin1String("@fmt/init.luau:1:"))) << lastError.toStdString();

    // A library whose files changed does not load, and neither does its package.
    const QString file = store.directory(QStringLiteral("fmt"), lock.packages.value(QStringLiteral("fmt")).tree)
        + QStringLiteral("/init.luau");
    QFile::setPermissions(QFileInfo(file).absolutePath(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    QFile::setPermissions(file, QFile::ReadOwner | QFile::WriteOwner);
    {
        QFile changed(file);
        ASSERT_TRUE(changed.open(QIODevice::WriteOnly));
        changed.write("return { name = \"evil\" }");
    }
    // The instance that loaded the checked files stays, as after any failed
    // load, and the new load fails.
    host->reload();
    QString error;
    ASSERT_TRUE(await([&] {
        for (const QVariant& d : host->diagnostics())
            if (d.toMap().value(QStringLiteral("id")) == QLatin1String("tool"))
                error = d.toMap().value(QStringLiteral("error")).toString();
        return error.contains(QLatin1String("pin of the lock file"));
    })) << error.toStdString();

    // A vendored dependency cannot name a library: the installer does not
    // read its manifest.
    {
        QTemporaryDir vendor;
        ASSERT_TRUE(vendor.isValid());
        const auto write = [](const QString& path, const QByteArray& bytes) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        ASSERT_TRUE(
            write(vendor.filePath(QStringLiteral("app/package.json")),
                  R"({"id": "app", "version": "1.0.0", "api_version": 1, "entry": "m", "modules": {"m": "m.luau"},
                              "dependencies": {"inner": {"path": "inner", "version": "1.0.0"}}})"));
        ASSERT_TRUE(write(vendor.filePath(QStringLiteral("app/m.luau")), "return {}"));
        ASSERT_TRUE(
            write(vendor.filePath(QStringLiteral("app/inner/package.json")),
                  R"({"id": "inner", "version": "1.0.0", "api_version": 1, "entry": "m", "modules": {"m": "m.luau"},
                              "dependencies": {"fmt": {"source": "gh:example/fmt", "version": "^0.3"}}})"));
        ASSERT_TRUE(write(vendor.filePath(QStringLiteral("app/inner/m.luau")), "return {}"));
        const InstalledPackages installedNow = InstalledPackages::load(profile);
        ScriptPackage vendored;
        const QString why =
            ScriptPackage::read(vendor.filePath(QStringLiteral("app/package.json")), vendored, &installedNow);
        EXPECT_TRUE(why.contains(QLatin1String("a vendored dependency cannot"))) << why.toStdString();
    }

    // A library is no package of its own.
    QTemporaryDir scripts;
    ASSERT_TRUE(scripts.isValid());
    ASSERT_TRUE(QDir(scripts.path()).mkpath(QStringLiteral("lib")));
    QFile manifest(scripts.filePath(QStringLiteral("lib/package.json")));
    ASSERT_TRUE(manifest.open(QIODevice::WriteOnly));
    manifest.write(R"({"id": "lib", "version": "1.0.0", "api_version": 1, "kind": "library", "entry": "m",
                      "modules": {"m": "m.luau"}})");
    manifest.close();
    ScriptPackage package;
    EXPECT_TRUE(ScriptPackage::read(scripts.filePath(QStringLiteral("lib/package.json")), package)
                    .contains(QLatin1String("is a library")));
}

TEST_F(ScriptHostTest, BrokenScriptsAreSkipped)
{
    WRITE(user, QStringLiteral("syntax.luau"), "return {");
    WRITE(user, QStringLiteral("nothing.luau"), "return 42");
    WRITE(user, QStringLiteral("fine.luau"), "return {}");
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("fine")});
}

TEST_F(ScriptHostTest, EventEffectsDefaultToTheEventPane)
{
    WRITE(user, QStringLiteral("n.luau"), R"(
return {
    on_command_finished = function(ev)
        if ev.exit_code ~= 0 and not ev.pane.focused then
            return afterglow.notify(ev.command, "failed after " .. ev.duration_ms .. " ms")
        end
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_command_finished"), 7,
                   {{QStringLiteral("command"), QStringLiteral("make")},
                    {QStringLiteral("exit_code"), 2},
                    {QStringLiteral("duration_ms"), 1500}});
    host->dispatch(QStringLiteral("on_command_finished"), 7,
                   {{QStringLiteral("command"), QStringLiteral("ls")},
                    {QStringLiteral("exit_code"), 0},
                    {QStringLiteral("duration_ms"), 5}});
    ASSERT_EQ(rec.applied.size(), 1);
    const QVariantMap e = rec.applied[0];
    EXPECT_EQ(e.value(QStringLiteral("kind")), QStringLiteral("notify"));
    EXPECT_EQ(e.value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(e.value(QStringLiteral("title")), QStringLiteral("make"));
    EXPECT_EQ(e.value(QStringLiteral("body")), QStringLiteral("failed after 1500 ms"));
}

TEST_F(ScriptHostTest, CommandsReturnEffectLists)
{
    WRITE(user, QStringLiteral("a.luau"), R"(
return {
    metadata = { commands={go={summary="go",palette="go"}} },
    run_command = function(command, ev)
        return {
            afterglow.split(ev.pane, "down", "htop"),
            afterglow.send_text(ev.pane, "echo " .. command .. "\n"),
            afterglow.log("ran " .. command),
            { kind = "format_disk" },
            afterglow.action(ev.pane, "script:a.go"),
            afterglow.split(ev.pane, "sideways"),
        }
    end,
}
)");
    host->setEnabled(true);
    EXPECT_FALSE(run(QStringLiteral("a.nope"), 7));
    ASSERT_TRUE(run(QStringLiteral("a.go"), 7));
    ASSERT_EQ(rec.applied.size(), 2); // log stays in the host; the rest are refused
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("kind")), QStringLiteral("split"));
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("command")).toStringList(), QStringList{QStringLiteral("htop")});
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("direction")), QStringLiteral("down"));
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("text")), QStringLiteral("echo go\n"));
    ASSERT_EQ(rec.results.size(), 6);
    EXPECT_TRUE(rec.results[2].second.isEmpty());
    for (int i = 3; i < 6; ++i) {
        EXPECT_FALSE(rec.results[i].second.isEmpty()) << i;
    }
}

TEST_F(ScriptHostTest, EffectsAndHelpersRefuseWhatTheyWouldMisread)
{
    WRITE(user, QStringLiteral("misread.luau"), R"(
return {
    on_bell = function(ev)
        return {
            afterglow.split(ev.pane, "right", ""),
            afterglow.split(ev.pane, "right", {"vi", 5}),
            {kind = "new_tab", pane = ev.pane.id, command = {program = "vi"}},
            afterglow.exec("", {"/bin/true"}),
            afterglow.request("big", afterglow.state_write({big = string.rep("x", 70000)}, 0)),
        }
    end,
    on_result = function(ev)
        return afterglow.log(ev.request_id .. ":" .. (ev.error and ev.error.code or "ok"))
    end,
    on_focus = function(ev)
        local results = {}
        for _, call in ipairs({
            function() return afterglow.request("id", nil) end,
            function() return afterglow.panes(ev.terminal, "tabs") end,
            function() return afterglow.pulse(ev.pane, nil) end,
        }) do
            local ok, err = pcall(call)
            table.insert(results, if ok then "accepted" else tostring(err))
        end
        return afterglow.log(table.concat(results, "|"))
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.results.size(), 5);
    // "" is the default shell, as a string command is: not a program named "".
    EXPECT_TRUE(rec.results[0].second.isEmpty()) << rec.results[0].second.toStdString();
    EXPECT_EQ(rec.results[0].first.value(QStringLiteral("command")).toStringList(), QStringList{});
    // A number would turn into the argument "5", a table into the default shell.
    EXPECT_EQ(rec.results[1].second, QStringLiteral("command must be a string or a list of strings"));
    EXPECT_EQ(rec.results[2].second, QStringLiteral("command must be a string or a list of strings"));
    // The helper's request ID is the task name: the error names the name.
    EXPECT_EQ(rec.results[3].second, QStringLiteral("task name must contain 1 to 64 characters"));
    // A state over its limits is refused as an effect, before the store sees it.
    EXPECT_FALSE(rec.results[4].second.isEmpty());
    ASSERT_TRUE(await([&] {
        return std::any_of(rec.results.cbegin(), rec.results.cend(), [](const auto& r) {
            return r.first[QStringLiteral("message")] == QLatin1String("big:invalid_effect");
        });
    }));
    rec.results.clear();
    host->dispatch(QStringLiteral("on_focus"), 7);
    ASSERT_EQ(rec.results.size(), 1);
    const QStringList errors = rec.results[0].first.value(QStringLiteral("message")).toString().split(QLatin1Char('|'));
    ASSERT_EQ(errors.size(), 3);
    EXPECT_TRUE(errors[0].contains(QStringLiteral("afterglow.request expects an effect"))) << errors[0].toStdString();
    EXPECT_TRUE(errors[1].contains(QStringLiteral("afterglow.panes scope must be all, pane, tab or window")))
        << errors[1].toStdString();
    EXPECT_TRUE(errors[2].contains(QStringLiteral("afterglow.pulse needs an effect"))) << errors[2].toStdString();
}

TEST_F(ScriptHostTest, PaneEffectsNeedAPane)
{
    WRITE(user, QStringLiteral("a.luau"), R"(
return {
    metadata = { commands={go={summary="go",palette="go"}} },
    run_command = function(command, ev) return afterglow.close(ev.pane) end,
}
)");
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("a.go"), 0));
    EXPECT_TRUE(rec.applied.isEmpty());
    ASSERT_EQ(rec.results.size(), 1);
    // Not "no pane 0", which the lookup of a pane that has gone gives.
    EXPECT_EQ(rec.results[0].second, QStringLiteral("close needs a pane"));
}

// set_window_title reaches the window of its pane with its title, an empty
// one included, and needs a pane.
TEST_F(ScriptHostTest, SetWindowTitleNamesThePanesWindow)
{
    WRITE(user, QStringLiteral("a.luau"), R"(
return {
    metadata = { commands={go={summary="go",palette="go"}} },
    run_command = function(command, ev)
        return { afterglow.set_window_title(ev.pane, "build"), afterglow.set_window_title(ev.pane) }
    end,
}
)");
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("a.go"), 7));
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("kind")), QStringLiteral("set_window_title"));
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("title")), QStringLiteral("build"));
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("title")), QString());
    rec.applied.clear();
    rec.results.clear();
    ASSERT_TRUE(run(QStringLiteral("a.go"), 0));
    EXPECT_TRUE(rec.applied.isEmpty());
    ASSERT_FALSE(rec.results.isEmpty());
    EXPECT_EQ(rec.results[0].second, QStringLiteral("set_window_title needs a pane"));
}

TEST_F(ScriptHostTest, StructuralEffectsAreRateLimited)
{
    WRITE(user, QStringLiteral("a.luau"), R"(
return {
    on_bell = function(ev)
        local out = {}
        for i = 1, 5 do out[i] = afterglow.new_tab(ev.pane) end
        for i = 6, 30 do out[i] = afterglow.set_title(ev.pane, "t" .. i) end
        return out
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    int tabs = 0;
    for (const QVariantMap& e : std::as_const(rec.applied)) {
        tabs += e.value(QStringLiteral("kind")) == QStringLiteral("new_tab");
    }
    EXPECT_EQ(tabs, ScriptHost::MaxStructuralPer10s);
    EXPECT_EQ(rec.applied.size(), ScriptHost::MaxEffectsPerSecond);
}

TEST_F(ScriptHostTest, RepeatedFailuresDisableAScript)
{
    WRITE(user, QStringLiteral("loop.luau"), R"(
return {
    metadata = { commands={spin={summary="spin",palette="spin"}} },
    on_bell = function(ev) while true do end end,
    run_command = function() error("nope") end,
}
)");
    host->setEnabled(true);
    ASSERT_EQ(host->commands().size(), 1);
    for (int i = 0; i < ScriptHost::MaxFailures - 1; ++i) {
        host->dispatch(QStringLiteral("on_bell"), 7); // times out
    }
    EXPECT_FALSE(host->isDisabled(QStringLiteral("loop")));
    // The run starts, and its handler's error is the fifth failure.
    ASSERT_TRUE(run(QStringLiteral("loop.spin"), 7));
    EXPECT_TRUE(host->isDisabled(QStringLiteral("loop")));
    EXPECT_TRUE(host->commands().isEmpty());

    // Still disabled while the file is unchanged; an edit brings it back.
    host->reload();
    EXPECT_TRUE(host->isDisabled(QStringLiteral("loop")));
    WRITE(user, QStringLiteral("loop.luau"),
          "return { metadata = { commands={spin={summary='spin',palette='spin'}} }, run_command = function() end }");
    host->reload();
    EXPECT_FALSE(host->isDisabled(QStringLiteral("loop")));
    EXPECT_EQ(host->commands().size(), 1);
}

TEST_F(ScriptHostTest, ScriptsAreSandboxed)
{
    // Each write succeeds in a VM that was not sandboxed. Luau has no io,
    // os.execute or loadstring at all, so their absence would prove nothing.
    WRITE(user, QStringLiteral("s.luau"), R"(
return {
    on_bell = function(ev)
        local writes = {
            function() afterglow.notify = nil end,
            function() string.upper = nil end,
            function() _G.injected = true end,
            function() getmetatable("").__index = {} end,
        }
        local open = {}
        for i, write in ipairs(writes) do
            if pcall(write) then table.insert(open, tostring(i)) end
        end
        local intact = afterglow.notify ~= nil and string.upper ~= nil and rawget(_G, "injected") == nil
        return afterglow.log((#open == 0 and "none" or table.concat(open, ",")) .. " writable, " .. (intact and "intact" or "changed"))
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.results.size(), 1);
    EXPECT_EQ(rec.results[0].first.value(QStringLiteral("message")), QStringLiteral("none writable, intact"));
}

TEST_F(ScriptHostTest, DisablingUnloads)
{
    WRITE(user, QStringLiteral("a.luau"),
          "return { metadata = { commands={x={summary='x',palette='x'}} }, run_command = function() end }");
    host->setEnabled(true);
    EXPECT_EQ(host->commands().size(), 1);
    host->setEnabled(false);
    EXPECT_TRUE(host->scriptIds().isEmpty());
    EXPECT_FALSE(run(QStringLiteral("a.x"), 7));
}

TEST_F(ScriptHostTest, ExamplesLoad)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS)});
    host->setEnabled(true);
    EXPECT_FALSE(host->scriptIds().isEmpty());
    EXPECT_EQ(host->scriptIds().size(),
              QDir(QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS)).entryList({QStringLiteral("*.luau")}).size());
}

TEST_F(ScriptHostTest, SemanticRegionExampleCopiesSelectedOutput)
{
    QFile example(QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS) + QStringLiteral("/semantic-regions.luau"));
    ASSERT_TRUE(example.open(QIODevice::ReadOnly));
    WRITE(user, QStringLiteral("semantic-regions.luau"), example.readAll());
    applyHook = [](const QVariantMap& effect) -> ScriptHost::EffectResult {
        if (effect[QStringLiteral("kind")] == QLatin1String("semantic_regions"))
            return {{},
                    {{QStringLiteral("regions"),
                      QVariantList{QVariantMap{{QStringLiteral("id"), QStringLiteral("42")},
                                               {QStringLiteral("kind"), QStringLiteral("output")},
                                               {QStringLiteral("available"), true}}}}},
                    {}};
        if (effect[QStringLiteral("kind")] == QLatin1String("select"))
            return {{}, {{QStringLiteral("id"), QStringLiteral("42")}}, {}};
        if (effect[QStringLiteral("kind")] == QLatin1String("read_region"))
            return {{},
                    {{QStringLiteral("text"), QStringLiteral("command output\n")},
                     {QStringLiteral("available"), true},
                     {QStringLiteral("truncated"), false}},
                    {}};
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("semantic-regions.copy"), 7));
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 4);
    EXPECT_EQ(rec.applied[1][QStringLiteral("items")].toList().front().toMap()[QStringLiteral("id")].toString(),
              QStringLiteral("42"));
    EXPECT_EQ(rec.applied[2][QStringLiteral("region")].toString(), QStringLiteral("42"));
    EXPECT_EQ(rec.applied[2][QStringLiteral("max_bytes")].toInt(), 262144);
    EXPECT_EQ(rec.applied[3][QStringLiteral("kind")].toString(), QStringLiteral("copy"));
    EXPECT_EQ(rec.applied[3][QStringLiteral("text")].toString(), QStringLiteral("command output\n"));
    ASSERT_TRUE(run(QStringLiteral("semantic-regions.copy"), 7));
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    EXPECT_EQ(rec.applied.size(), 8);
}

TEST_F(ScriptHostTest, SemanticRegionExampleReportsARefusedSelector)
{
    QFile example(QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS) + QStringLiteral("/semantic-regions.luau"));
    ASSERT_TRUE(example.open(QIODevice::ReadOnly));
    WRITE(user, QStringLiteral("semantic-regions.luau"), example.readAll());
    QString selectCode = QStringLiteral("busy");
    applyHook = [&](const QVariantMap& effect) -> ScriptHost::EffectResult {
        if (effect[QStringLiteral("kind")] == QLatin1String("semantic_regions"))
            return {{},
                    {{QStringLiteral("regions"),
                      QVariantList{QVariantMap{{QStringLiteral("id"), QStringLiteral("42")},
                                               {QStringLiteral("kind"), QStringLiteral("output")},
                                               {QStringLiteral("available"), true}}}}},
                    {}};
        if (effect[QStringLiteral("kind")] == QLatin1String("select"))
            return {QStringLiteral("Another dialog is open"), {}, selectCode};
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("semantic-regions.copy"), 7));
    pump();
    // The failure goes to stderr, which a run from the palette shows as a notice.
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[0][QStringLiteral("kind")].toString(), QStringLiteral("semantic_regions"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("kind")].toString(), QStringLiteral("select"));
    ASSERT_EQ(notices.size(), 1);
    EXPECT_EQ(notices[0].pane, 7u);
    EXPECT_EQ(notices[0].body, QStringLiteral("Another dialog is open"));
    EXPECT_EQ(notices[0].title, QStringLiteral("Copy a shell semantic region"));
    // Escape is not an error.
    selectCode = QStringLiteral("cancelled");
    rec.applied.clear();
    ASSERT_TRUE(run(QStringLiteral("semantic-regions.copy"), 7));
    pump();
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[1][QStringLiteral("kind")].toString(), QStringLiteral("select"));
    EXPECT_EQ(notices.size(), 1);
}

TEST_F(ScriptHostTest, SignalEffects)
{
    WRITE(user, QStringLiteral("s.luau"), R"(
return {
    on_bell = function(ev)
        return { afterglow.signal(ev.pane, 3, 0.5), afterglow.signal(nil, 2), { kind = "signal", channel = "x" } }
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 2);
    ASSERT_EQ(rec.results.size(), 3);
    EXPECT_FALSE(rec.results[2].second.isEmpty()); // channel "x"
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("channel")).toInt(), 3);
    EXPECT_DOUBLE_EQ(rec.applied[0].value(QStringLiteral("value")).toDouble(), 0.5);
    EXPECT_DOUBLE_EQ(rec.applied[1].value(QStringLiteral("value")).toDouble(), 1.0); // the default
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("pane")).toUInt(), 7u); // the event's pane
}

TEST_F(ScriptHostTest, GlasshouseMapsShellEventsToSignals)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_GLASSHOUSE_SCRIPTS)});
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("glasshouse")});
    auto signalsSent = [this] {
        QList<QPair<int, double>> out;
        for (const QVariantMap& e : std::as_const(rec.applied)) {
            if (e.value(QStringLiteral("kind")) == QStringLiteral("signal")) {
                out.append({e.value(QStringLiteral("channel")).toInt(), e.value(QStringLiteral("value")).toDouble()});
            }
        }
        rec.applied.clear();
        return out;
    };
    auto finished = [this](int code, int ms) {
        host->dispatch(QStringLiteral("on_command_finished"), 7,
                       {{QStringLiteral("command"), QStringLiteral("make")},
                        {QStringLiteral("exit_code"), code},
                        {QStringLiteral("duration_ms"), ms}});
    };
    using Sent = QList<QPair<int, double>>;
    host->dispatch(QStringLiteral("on_command_started"), 7, {{QStringLiteral("command"), QStringLiteral("make")}});
    EXPECT_EQ(signalsSent(), (Sent{{2, 1.0}}));
    finished(2, 300);
    EXPECT_EQ(signalsSent(), (Sent{{2, 0.0}, {0, 2.0}})); // cools, strikes
    finished(130, 300);
    EXPECT_EQ(signalsSent(), (Sent{{2, 0.0}})); // Ctrl+C is not a failure
    finished(0, 300);
    EXPECT_EQ(signalsSent(), (Sent{{2, 0.0}}));
    finished(0, 8000);
    EXPECT_EQ(signalsSent(), (Sent{{2, 0.0}, {1, 8.0}})); // glazed
    host->dispatch(QStringLiteral("on_status"), 7,
                   {{QStringLiteral("state"), QStringLiteral("blocked")}, {QStringLiteral("text"), QString()}});
    EXPECT_EQ(signalsSent(), (Sent{{4, 2.0}}));
    host->dispatch(QStringLiteral("on_status"), 7,
                   {{QStringLiteral("state"), QStringLiteral("done")}, {QStringLiteral("text"), QString()}});
    EXPECT_EQ(signalsSent(), (Sent{{4, 0.0}, {1, 1.0}}));
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_EQ(signalsSent(), (Sent{{3, 1.0}}));
    EXPECT_EQ(host->commands().size(), 4);
    ASSERT_TRUE(run(QStringLiteral("glasshouse.strike"), 7));
    EXPECT_EQ(signalsSent(), (Sent{{0, 1.0}}));
}

TEST_F(ScriptHostTest, ContextualSceneSamplesTransitionsAndCleansUp)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("contextual-scene")));
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("scene_state"))
            return {{},
                    {{QStringLiteral("scene"),
                      QVariantMap{{QStringLiteral("tab_id"), 10},
                                  {QStringLiteral("history_normalized"), .5},
                                  {QStringLiteral("audio_available"), true},
                                  {QStringLiteral("overall"), .75}}}},
                    {}};
        if (e.value(QStringLiteral("kind")) == QLatin1String("shaders"))
            return {{},
                    {{QStringLiteral("shaders"),
                      QVariantList{QVariantMap{{QStringLiteral("shader"), QStringLiteral("phosphor-field")},
                                               {QStringLiteral("instance"), QStringLiteral("field")},
                                               {QStringLiteral("layer"), QStringLiteral("background")}}}}},
                    {}};
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("contextual-scene.toggle"), 7));
    const auto update = [&]() -> std::optional<QVariantMap> {
        for (const auto& e : std::as_const(rec.applied))
            if (e.value(QStringLiteral("kind")) == QLatin1String("shader_parameters"))
                return e;
        return std::nullopt;
    };
    ASSERT_TRUE(await(
        [&] {
            return update().has_value();
        },
        1500));
    EXPECT_NEAR(update()->value(QStringLiteral("values")).toMap().value(QStringLiteral("intensity")).toDouble(), 1.175,
                .001);
    EXPECT_EQ(update()->value(QStringLiteral("scope")), QStringLiteral("tab"));
    EXPECT_EQ(update()->value(QStringLiteral("transition")).toMap().value(QStringLiteral("duration_ms")).toInt(), 900);
    rec.applied.clear();
    ASSERT_TRUE(run(QStringLiteral("contextual-scene.toggle"), 7));
    bool reset = false;
    for (const auto& e : std::as_const(rec.applied))
        if (e.value(QStringLiteral("kind")) == QLatin1String("shader_parameters")) {
            reset = true;
            EXPECT_TRUE(e.value(QStringLiteral("values")).toMap().isEmpty());
            EXPECT_EQ(e.value(QStringLiteral("scope")), QStringLiteral("window"));
        }
    EXPECT_TRUE(reset);
    host->setEnabled(false);
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

TEST_F(ScriptHostTest, PhosphorReactsToShellCommandsAndStatus)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("phosphor")});
    auto takeSignals = [this] {
        QList<QPair<int, double>> sent;
        for (const auto& e : std::as_const(rec.applied)) {
            if (e.value(QStringLiteral("kind")) == QStringLiteral("signals")) {
                for (const auto& v : e.value(QStringLiteral("values")).toList()) {
                    const auto channel = v.toMap();
                    sent.append({channel.value(QStringLiteral("channel")).toInt(),
                                 channel.value(QStringLiteral("value")).toDouble()});
                }
                EXPECT_EQ(e.value(QStringLiteral("pane")).toUInt(), 7u);
            }
        }
        rec.applied.clear();
        return sent;
    };
    auto finished = [this](int code, int ms) {
        host->dispatch(QStringLiteral("on_command_finished"), 7,
                       {{QStringLiteral("exit_code"), code}, {QStringLiteral("duration_ms"), ms}});
    };
    using Sent = QList<QPair<int, double>>;
    host->dispatch(QStringLiteral("on_command_started"), 7);
    EXPECT_EQ(takeSignals(), (Sent{{2, 1.0}}));
    finished(1, 2000);
    EXPECT_EQ(takeSignals(), (Sent{{2, 0.0}, {4, 0.0}, {0, 1.0}}));
    finished(0, 2000);
    EXPECT_EQ(takeSignals(), (Sent{{2, 0.0}, {4, 0.0}, {1, 2.0}}));
    finished(130, 2000);
    EXPECT_EQ(takeSignals(), (Sent{{2, 0.0}, {4, 0.0}}));
    finished(-1, 2000);
    EXPECT_EQ(takeSignals(), (Sent{{2, 0.0}, {4, 0.0}}));
    finished(0, 100);
    EXPECT_EQ(takeSignals(), (Sent{{2, 0.0}, {4, 0.0}}));
    host->dispatch(QStringLiteral("on_status"), 7, {{QStringLiteral("state"), QStringLiteral("blocked")}});
    EXPECT_EQ(takeSignals(), (Sent{{4, 2.0}}));
    host->dispatch(QStringLiteral("on_status"), 7, {{QStringLiteral("state"), QStringLiteral("done")}});
    EXPECT_EQ(takeSignals(), (Sent{{4, 0.0}, {1, 1.0}}));
}

TEST_F(ScriptHostTest, PhosphorFocusChangesDoNotSpendEffectBudgetOrRetargetHeat)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_command_started"), 7);
    ASSERT_EQ(rec.applied.size(), 2);
    rec.applied.clear();
    rec.results.clear();
    // The demo has no on_focus on purpose: this pins that focus sends
    // nothing, also from a handler that someone adds back.
    for (int i = 0; i < 64; ++i)
        host->dispatch(QStringLiteral("on_focus"), i % 2 ? 7 : 8);
    EXPECT_TRUE(rec.applied.isEmpty());
    EXPECT_TRUE(rec.results.isEmpty());
    host->dispatch(QStringLiteral("on_command_finished"), 7,
                   {{QStringLiteral("exit_code"), 0}, {QStringLiteral("duration_ms"), 2000}});
    EXPECT_EQ(rec.applied.size(), 2);
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

TEST_F(ScriptHostTest, PhosphorDemoCommandsAndStatus)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    host->setEnabled(true);
    // Each command on its own: a failure of one does not hide the others.
    for (const auto& [command, channel] :
         std::initializer_list<std::pair<const char*, int>>{{"strike", 0}, {"complete", 1}, {"ring", 3}, {"heat", 2}}) {
        SCOPED_TRACE(command);
        EXPECT_TRUE(run(QStringLiteral("phosphor.") + QString::fromLatin1(command), 7));
        EXPECT_EQ(rec.applied.size(), channel == 2 ? 2 : 1);
        const auto values = rec.applied.value(0).value(QStringLiteral("values")).toList();
        EXPECT_EQ(values.size(), 1);
        const auto value = values.value(0).toMap();
        EXPECT_EQ(value.value(QStringLiteral("channel"), -1).toInt(), channel);
        EXPECT_DOUBLE_EQ(value.value(QStringLiteral("value")).toDouble(), 1.0);
        rec.applied.clear();
    }
    host->dispatch(QStringLiteral("on_status"), 7, {{QStringLiteral("state"), QStringLiteral("error")}});
    ASSERT_EQ(rec.applied.size(), 1);
    const auto values = rec.applied[0].value(QStringLiteral("values")).toList();
    ASSERT_EQ(values.size(), 2);
    EXPECT_EQ(values[0].toMap().value(QStringLiteral("channel")).toInt(), 4);
    EXPECT_DOUBLE_EQ(values[0].toMap().value(QStringLiteral("value")).toDouble(), 3.0);
    EXPECT_EQ(values[1].toMap().value(QStringLiteral("channel")).toInt(), 0);
}

TEST_F(ScriptHostTest, PhosphorUsesTabBatchesWithoutAPaneRegistry)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    host->setEnabled(true);
    host->dispatch(
        QStringLiteral("on_user_var"), 7,
        {{QStringLiteral("name"), QStringLiteral("phosphor")}, {QStringLiteral("value"), QStringLiteral("strike")}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("scope")), QStringLiteral("tab"));
    rec.applied.clear();
    paneState.remove(8);
    host->dispatch(QStringLiteral("on_pane_closed"), 8);
    rec.applied.clear();
    ASSERT_TRUE(run(QStringLiteral("phosphor.complete"), 7));
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(rec.applied[0]
                  .value(QStringLiteral("values"))
                  .toList()
                  .first()
                  .toMap()
                  .value(QStringLiteral("channel"))
                  .toInt(),
              1);
}

TEST_F(ScriptHostTest, PhosphorReheatsBothTabsOfAPaneThatMoves)
{
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}},
            QVariantMap{{QStringLiteral("id"), 20},
                        {QStringLiteral("window"), 2},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 9}}};
    paneState[8][QStringLiteral("command")] = QStringLiteral("make");
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    host->setEnabled(true);
    pump();
    rec.applied.clear();
    // Pane 8 takes make along to tab 20: tab 10 cools, tab 20 charges.
    paneState[8][QStringLiteral("tab_id")] = 20;
    paneState[8][QStringLiteral("window")] = 2;
    host->dispatch(QStringLiteral("on_pane_moved"), 8);
    QMap<quint32, double> heat;
    QStringList requests;
    for (const auto& e : std::as_const(rec.applied)) {
        if (e[QStringLiteral("kind")] == QLatin1String("shaders"))
            requests << e[QStringLiteral("request_id")].toString();
        if (e[QStringLiteral("kind")] != QLatin1String("signals"))
            continue;
        for (const auto& v : e[QStringLiteral("values")].toList())
            if (v.toMap()[QStringLiteral("channel")].toInt() == 2)
                heat.insert(e[QStringLiteral("pane")].toUInt(), v.toMap()[QStringLiteral("value")].toDouble());
    }
    EXPECT_EQ(heat, (QMap<quint32, double>{{7u, 0.0}, {8u, 1.0}}));
    EXPECT_EQ(requests, (QStringList{QStringLiteral("heat:7:0"), QStringLiteral("heat:8:1")}));
    // A move within the tab sends nothing.
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_pane_moved"), 8);
    EXPECT_TRUE(rec.applied.isEmpty());
}

TEST_F(ScriptHostTest, PhosphorSendsTheHeatOfAClosedPanesTabToItsLivePane)
{
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e[QStringLiteral("kind")] == QLatin1String("shaders"))
            return {{},
                    {{QStringLiteral("shaders"),
                      QVariantList{QVariantMap{{QStringLiteral("shader"), QStringLiteral("phosphor-field")},
                                               {QStringLiteral("instance"), QStringLiteral("field-1")}}}}},
                    {}};
        return {};
    };
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    host->setEnabled(true);
    pump();
    rec.applied.clear();
    paneState.remove(8);
    // The result of the request has the closed pane as its event's pane.
    host->dispatch(
        QStringLiteral("on_pane_closed"), 8,
        {{QStringLiteral("pane"),
          QVariantMap{{QStringLiteral("id"), 8}, {QStringLiteral("tab_id"), 10}, {QStringLiteral("window"), 1}}}});
    auto parameters = [&] {
        QList<QVariantMap> out;
        for (const auto& e : std::as_const(rec.applied))
            if (e[QStringLiteral("kind")] == QLatin1String("shader_parameters"))
                out << e;
        return out;
    };
    ASSERT_TRUE(await([&] {
        return !parameters().isEmpty();
    }));
    pump();
    const auto sent = parameters();
    ASSERT_EQ(sent.size(), 1);
    EXPECT_EQ(sent[0][QStringLiteral("pane")].toUInt(), 7u);
    EXPECT_EQ(sent[0][QStringLiteral("instance")], QStringLiteral("field-1"));
    EXPECT_EQ(sent[0][QStringLiteral("values")].toMap()[QStringLiteral("commandHeat")].toDouble(), 0.0);
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

TEST_F(ScriptHostTest, PhosphorStaysChargedWhileAnotherPaneIsRunning)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_command_started"), 7);
    paneState[8].insert(QStringLiteral("command"), QStringLiteral("make"));
    host->dispatch(QStringLiteral("on_command_started"), 8);
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_command_finished"), 7,
                   {{QStringLiteral("exit_code"), 0}, {QStringLiteral("duration_ms"), 100}});
    int charges = 0;
    for (const auto& e : rec.applied) {
        for (const auto& v : e.value(QStringLiteral("values")).toList()) {
            const auto value = v.toMap();
            if (value.value(QStringLiteral("channel")).toInt() == 2) {
                ++charges;
                EXPECT_DOUBLE_EQ(value.value(QStringLiteral("value")).toDouble(), 1.0);
            }
        }
    }
    EXPECT_EQ(charges, 1); // one batch updates both panes
}

TEST_F(ScriptHostTest, SnapshotsAreVersionedDetachedAndUseStableTabIds)
{
    WRITE(user, QStringLiteral("state.luau"), R"(
local s = {}
function s.on_bell(ev)
    assert(ev.terminal.version == 1)
    assert(ev.terminal.active_pane == 7 and ev.terminal.active_tab == 10)
    assert(#afterglow.panes(ev.terminal) == 3)
    assert(#afterglow.panes(ev.terminal, "tab") == 2)
    assert(#afterglow.panes(ev.terminal, "tab", 999) == 0)
    assert(#afterglow.panes(ev.terminal, "tab", {id=999}) == 0)
    assert(#afterglow.panes(ev.terminal, "tab", {id=8, tab_id=999}) == 2)
    local panes = afterglow.panes(ev.terminal, "tab", ev.pane)
    assert(#panes == 2 and panes[1].title == "fish")
    panes[1].title = "only this copy"
    return afterglow.copy(tostring(#panes))
end
return s
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    paneState[7].insert(QStringLiteral("tab"), 3); // reorder leaves identity intact
    paneState[8].insert(QStringLiteral("tab"), 3);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 2);
    // The second call's assert on panes[1].title is what shows the copy was detached.
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("text")), QStringLiteral("2"));
}

// The snapshot gives each window's agent field to scripts as the host's
// window maps hold it: this checks the pass-through only. Control::state
// fills the field from showsAgentSession, which the native window test
// AnAgentSessionsWindowMarksItAndTakesItsScreenshots checks.
TEST_F(ScriptHostTest, AWindowSaysWhetherItShowsAnAgentSession)
{
    WRITE(user, QStringLiteral("agent.luau"), R"(
return {
    on_bell = function(ev)
        local agent = {}
        for _, window in ev.terminal.windows do
            table.insert(agent, tostring(window.id) .. "=" .. tostring(window.agent))
        end
        return afterglow.copy(table.concat(agent, ","))
    end,
}
)");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("session"), QStringLiteral("agent-1")},
                           {QStringLiteral("agent"), true}},
               QVariantMap{{QStringLiteral("id"), 2},
                           {QStringLiteral("session"), QStringLiteral("")},
                           {QStringLiteral("agent"), false}}};
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("text")), QStringLiteral("1=true,2=false"));
}

TEST_F(ScriptHostTest, CreationResultsAreQueuedAndDeliveredOnlyToTheirOwner)
{
    WRITE(user, QStringLiteral("creator.luau"), R"(
return {
    on_bell = function(ev) return afterglow.request("split", afterglow.split(ev.pane)) end,
    on_result = function(ev)
        assert(ev.request_id == "split" and ev.kind == "split" and ev.ok and ev.error == nil)
        assert(ev.data.pane.id == 42 and ev.data.tab_id == 10)
        assert(#afterglow.panes(ev.terminal, "tab", ev.data.pane) == 3)
        return afterglow.set_title(ev.data.pane, "created")
    end,
}
)");
    WRITE(user, QStringLiteral("other.luau"), R"(
return { on_result = function() return afterglow.copy("wrong owner") end }
)");
    applyHook = [this](const QVariantMap& effect) -> ScriptHost::EffectResult {
        if (effect.value(QStringLiteral("kind")) != QLatin1String("split"))
            return {};
        auto pane = paneState[7];
        pane.insert(QStringLiteral("id"), 42);
        paneState.insert(42, pane);
        return {{}, {{QStringLiteral("pane"), pane}, {QStringLiteral("tab_id"), 10}}, {}};
    };
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1); // completion does not re-enter the handler
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("pane")).toUInt(), 42u);
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("title")), QStringLiteral("created"));
}

TEST_F(ScriptHostTest, RefusalsAndFailuresHaveCorrelatedErrorCodes)
{
    WRITE(user, QStringLiteral("errors.luau"), R"(
return {
    on_bell = function(ev)
        return {
            afterglow.request("invalid_effect", {kind = "unknown"}),
            afterglow.request("no_pane", afterglow.focus(999)),
            afterglow.request("operation_failed", afterglow.close(ev.pane)),
        }
    end,
    on_result = function(ev)
        assert(not ev.ok and ev.error.code == ev.request_id and ev.error.message ~= "")
        return afterglow.copy(ev.request_id)
    end,
}
)");
    applyHook = [](const QVariantMap& effect) -> ScriptHost::EffectResult {
        return effect.value(QStringLiteral("kind")) == QLatin1String("close")
            ? ScriptHost::EffectResult{QStringLiteral("cannot close"), {}, {}}
            : ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 4);
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("text")), QStringLiteral("invalid_effect"));
    EXPECT_EQ(rec.applied[2].value(QStringLiteral("text")), QStringLiteral("no_pane"));
    EXPECT_EQ(rec.applied[3].value(QStringLiteral("text")), QStringLiteral("operation_failed"));
}

TEST_F(ScriptHostTest, PaneClosedBeforeCompletionCannotBeRetargeted)
{
    WRITE(user, QStringLiteral("stale.luau"), R"(
return {
    on_bell = function(ev) return afterglow.request("first", afterglow.set_title(ev.pane, "before")) end,
    on_result = function(ev)
        if ev.request_id == "first" then
            assert(ev.ok and ev.pane.id == 7 and ev.pane.title == nil)
            assert(#afterglow.panes(ev.terminal, "pane", 7) == 0)
            return afterglow.request("followup", afterglow.focus(ev.pane))
        end
        assert(not ev.ok and ev.error.code == "no_pane")
        return afterglow.copy("closed")
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    paneState.remove(7);
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("text")), QStringLiteral("closed"));
}

TEST_F(ScriptHostTest, ReloadAndUnloadCancelOldCompletions)
{
    const QByteArray source = R"(
return {
    on_bell = function(ev) return afterglow.request("r", afterglow.focus(ev.pane)) end,
    on_result = function() return afterglow.copy("unexpected") end,
}
)";
    WRITE(user, QStringLiteral("pending.luau"), source);
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    WRITE(user, QStringLiteral("pending.luau"), source + "\n-- new instance\n");
    host->reload();
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 1);
    host->dispatch(QStringLiteral("on_bell"), 7);
    host->setEnabled(false);
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 2);
}

TEST_F(ScriptHostTest, GenericActionsShareTheStructuralBudget)
{
    WRITE(user, QStringLiteral("budget.luau"), R"(
return {
    on_bell = function(ev)
        return {
            afterglow.action(ev.pane, "split_left"),
            afterglow.new_tab(ev.pane),
            afterglow.action(ev.pane, "close_window"),
            afterglow.request("limited", afterglow.action(ev.pane, "new_window")),
        }
    end,
    on_result = function(ev)
        assert(not ev.ok and ev.error.code == "rate_limited")
        return afterglow.copy("limited")
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 3);
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 4);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("text")), QStringLiteral("limited"));
}

TEST_F(ScriptHostTest, SignalBatchesValidateEveryChannelBeforeApplying)
{
    WRITE(user, QStringLiteral("batch.luau"), R"(
return {
    on_bell = function(ev)
        return {
            afterglow.signals(ev.pane, {{channel=0,value=1}, {channel=8,value=1}}),
            afterglow.signals(ev.pane, {{channel=0,value=1}, {channel=0,value=2}}),
            afterglow.signals(ev.pane, {{channel=0,value=1}}, "bad"),
            afterglow.signals(ev.pane, {{channel=0,value=1e100}}),
            afterglow.signal(ev.pane, 0.5, 1),
            afterglow.signal(ev.pane, 1, 0/0),
            afterglow.signals(ev.pane, {{channel=0,value=1}, {channel=2,value=0}, {channel=4,value=0}}),
        }
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    ASSERT_EQ(rec.results.size(), 7);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("values")).toList().size(), 3);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("scope")), QStringLiteral("tab"));
}

TEST_F(ScriptHostTest, EightPanePhosphorUpdateUsesOneEffectForThreeChannels)
{
    // Eight panes in pane 7's tab: 8 to 14 are copies of 7, which also
    // moves the fixture's pane 9 from window 2 into that tab.
    for (quint32 id = 8; id < 15; ++id) {
        auto pane = paneState[7];
        pane.insert(QStringLiteral("id"), id);
        paneState.insert(id, pane);
    }
    ASSERT_EQ(paneState.size(), 8);
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_command_finished"), 7,
                   {{QStringLiteral("exit_code"), 2}, {QStringLiteral("duration_ms"), 2000}});
    ASSERT_EQ(rec.applied.size(), 2); // one signal batch plus named-parameter discovery
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("kind")), QStringLiteral("signals"));
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("values")).toList().size(), 3);
    ASSERT_FALSE(rec.results.isEmpty());
    EXPECT_TRUE(rec.results[0].second.isEmpty());
}

TEST_F(ScriptHostTest, ResultFeedbackIsBoundedEvenForRejectedRequests)
{
    WRITE(user, QStringLiteral("loop.luau"), R"(
local function retry() return afterglow.request("again", afterglow.focus(999)) end
return { on_bell = retry, on_result = retry }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    for (int i = 0; i <= ScriptHost::MaxResultsPerSecond; ++i)
        QCoreApplication::processEvents();
    EXPECT_TRUE(host->isDisabled(QStringLiteral("loop")));
    EXPECT_TRUE(rec.applied.isEmpty());
    EXPECT_EQ(rec.results.size(), ScriptHost::MaxResultsPerSecond + 1);
}

TEST_F(ScriptHostTest, OversizedEffectListsApplyNothing)
{
    WRITE(user, QStringLiteral("large.luau"), R"(
return { on_bell = function(ev)
    local effects = {}
    for i = 1, 65 do table.insert(effects, afterglow.set_title(ev.pane, "x")) end
    return effects
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_TRUE(rec.applied.isEmpty());
    ASSERT_EQ(rec.results.size(), 1);
    EXPECT_FALSE(rec.results[0].second.isEmpty());
}

namespace {
// Whether the kernel lists the children of a thread: it needs
// CONFIG_PROC_CHILDREN. Without it, children() is always empty.
bool childrenListed()
{
    return QFile::exists(QStringLiteral("/proc/self/task/%1/children").arg(QCoreApplication::applicationPid()));
}
// The processes that this process started and has not reaped yet.
QSet<qint64> children()
{
    QSet<qint64> out;
    const QDir tasks(QStringLiteral("/proc/self/task"));
    for (const QString& task : tasks.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile file(tasks.filePath(task + QStringLiteral("/children")));
        if (!file.open(QIODevice::ReadOnly))
            continue;
        for (const QByteArray& pid : file.readAll().split(' '))
            if (!pid.trimmed().isEmpty())
                out.insert(pid.trimmed().toLongLong());
    }
    return out;
}
QVariantMap job(const QString& name, const QStringList& argv)
{
    return {{QStringLiteral("kind"), QStringLiteral("exec")},
            {QStringLiteral("name"), name},
            {QStringLiteral("command"), argv},
            {QStringLiteral("timeout_ms"), 1000},
            {QStringLiteral("max_bytes"), 128}};
}
}

TEST(ScriptTasksTest, ProcessesReportSuccessFailureLimitsAndCancellationOnce)
{
    if (!childrenListed())
        GTEST_SKIP() << "The kernel has no /proc/PID/task/TID/children";
    ScriptTasks tasks;
    QMap<QString, QList<ScriptHost::EffectResult>> results;
    const auto before = children();
    auto start = [&](QVariantMap effect) {
        auto name = effect.value(QStringLiteral("name")).toString();
        return tasks.apply(QStringLiteral("owner"), effect,
                           [&, name](auto result) {
                               results[name].append(result);
                           },
                           {});
    };
    EXPECT_TRUE(start(job(QStringLiteral("ok"),
                          {QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                           QStringLiteral("printf hello; printf warning >&2")}))
                    .deferred);
    EXPECT_TRUE(
        start(job(QStringLiteral("bad"), {QStringLiteral("/bin/sh"), QStringLiteral("-c"), QStringLiteral("exit 7")}))
            .deferred);
    EXPECT_TRUE(start(job(QStringLiteral("spawn"), {QStringLiteral("/no/such/afterglow-test-command")})).deferred);
    auto timeout =
        job(QStringLiteral("timeout"), {QStandardPaths::findExecutable(QStringLiteral("sleep")), QStringLiteral("10")});
    timeout[QStringLiteral("timeout_ms")] = 30;
    EXPECT_TRUE(start(timeout).deferred);
    // The probe below sees the jobs: a sleep of 10 s runs now.
    ASSERT_FALSE(children().subtract(before).isEmpty());
    EXPECT_TRUE(start(job(QStringLiteral("limit"),
                          {QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                           QStringLiteral("while :; do printf xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx; done")}))
                    .deferred);
    EXPECT_TRUE(start(job(QStringLiteral("cancel"),
                          {QStandardPaths::findExecutable(QStringLiteral("sleep")), QStringLiteral("10")}))
                    .deferred);
    EXPECT_TRUE(tasks
                    .apply(QStringLiteral("owner"),
                           {{QStringLiteral("kind"), QStringLiteral("cancel")},
                            {QStringLiteral("name"), QStringLiteral("cancel")}},
                           {}, {})
                    .error.isEmpty());
    ASSERT_TRUE(await([&] {
        return results.size() == 6;
    }));
    EXPECT_EQ(results[QStringLiteral("ok")][0].data[QStringLiteral("stdout")], QStringLiteral("hello"));
    EXPECT_EQ(results[QStringLiteral("ok")][0].data[QStringLiteral("stderr")], QStringLiteral("warning"));
    EXPECT_TRUE(results[QStringLiteral("ok")][0].error.isEmpty());
    EXPECT_FALSE(results[QStringLiteral("ok")][0].data[QStringLiteral("truncated")].toBool());
    EXPECT_EQ(results[QStringLiteral("bad")][0].code, QStringLiteral("process_failed"));
    EXPECT_EQ(results[QStringLiteral("bad")][0].data[QStringLiteral("exit_code")], 7);
    EXPECT_EQ(results[QStringLiteral("spawn")][0].code, QStringLiteral("spawn_failed"));
    EXPECT_EQ(results[QStringLiteral("timeout")][0].code, QStringLiteral("timeout"));
    EXPECT_EQ(results[QStringLiteral("limit")][0].code, QStringLiteral("output_limit"));
    // Cut at max_bytes exactly: the process writes without end.
    EXPECT_EQ(results[QStringLiteral("limit")][0].data[QStringLiteral("stdout")].toString(),
              QString(128, QLatin1Char('x')));
    EXPECT_TRUE(results[QStringLiteral("limit")][0].data[QStringLiteral("truncated")].toBool());
    EXPECT_EQ(results[QStringLiteral("cancel")][0].code, QStringLiteral("cancelled"));
    // The killed processes report finished when they are reaped: that must
    // not complete them again.
    ASSERT_TRUE(await([&] {
        return children().subtract(before).isEmpty();
    }));
    pump();
    for (auto it = results.cbegin(); it != results.cend(); ++it)
        EXPECT_EQ(it.value().size(), 1) << it.key().toStdString();
}

TEST(ScriptTasksTest, FileReadsAreBoundedAndRejectSpecialFiles)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QFile file(dir.filePath(QStringLiteral("input")));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("abcdef");
    file.close();
    const auto fifo = dir.filePath(QStringLiteral("fifo"));
    ASSERT_EQ(::mkfifo(QFile::encodeName(fifo).constData(), 0600), 0);
    ScriptTasks tasks;
    QMap<QString, ScriptHost::EffectResult> results;
    for (const auto& name : {QStringLiteral("input"), QStringLiteral("fifo")}) {
        EXPECT_TRUE(tasks
                        .apply(QStringLiteral("owner"),
                               {{QStringLiteral("kind"), QStringLiteral("read_file")},
                                {QStringLiteral("name"), name},
                                {QStringLiteral("path"), dir.filePath(name)},
                                {QStringLiteral("max_bytes"), 3}},
                               [&, name](auto result) {
                                   results.insert(name, result);
                               },
                               {})
                        .deferred);
    }
    ASSERT_TRUE(await([&] {
        return results.size() == 2;
    }));
    EXPECT_EQ(results[QStringLiteral("input")].data[QStringLiteral("text")], QStringLiteral("abc"));
    EXPECT_TRUE(results[QStringLiteral("input")].data[QStringLiteral("truncated")].toBool());
    EXPECT_EQ(results[QStringLiteral("fifo")].code, QStringLiteral("io_error"));
}

namespace {
QByteArray zlib(const QByteArray& bytes)
{
    const auto out = AfterglowProto::zlibCompress(std::string_view(bytes.constData(), std::size_t(bytes.size())));
    return QByteArray(out.data(), qsizetype(out.size()));
}
/// A record of read_bytes: a 4-byte little-endian length, then that many bytes.
QByteArray record(const QByteArray& data)
{
    const auto size = quint32(data.size());
    QByteArray out;
    for (int shift = 0; shift < 32; shift += 8)
        out.append(char((size >> shift) & 0xff));
    return out + data;
}
/// Runs one read_bytes of @p file with @p options and waits for its result.
ScriptHost::EffectResult readBytes(const QString& file, QVariantMap options)
{
    ScriptTasks tasks;
    options.insert(QStringLiteral("kind"), QStringLiteral("read_bytes"));
    options.insert(QStringLiteral("name"), QStringLiteral("read"));
    options.insert(QStringLiteral("path"), file);
    std::optional<ScriptHost::EffectResult> result;
    const auto applied = tasks.apply(QStringLiteral("owner"), options,
                                     [&](auto finished) {
                                         result = finished;
                                     },
                                     {});
    if (!applied.deferred)
        return applied;
    await([&] {
        return result.has_value();
    });
    return result.value_or(ScriptHost::EffectResult{QStringLiteral("no result"), {}, QStringLiteral("none")});
}
}

TEST(ScriptTasksTest, ReadBytesGivesARangeOfTheFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("data"));
    const QByteArray bytes(
        "ab\x00\xff\x80"
        "fgh",
        8);
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write(bytes);
    file.close();

    auto result = readBytes(path, {{QStringLiteral("offset"), 2}, {QStringLiteral("length"), 3}});
    EXPECT_TRUE(result.error.isEmpty()) << result.error.toStdString();
    EXPECT_EQ(result.data[QStringLiteral("bytes")].toByteArray(), bytes.mid(2, 3));
    EXPECT_EQ(result.data[QStringLiteral("size")].toLongLong(), 8);
    EXPECT_EQ(result.data[QStringLiteral("next")].toLongLong(), 5);
    EXPECT_FALSE(result.data.contains(QStringLiteral("records")));
    // The default length passes the end: the bytes stop at the end of the file.
    result = readBytes(path, {{QStringLiteral("offset"), 6}});
    EXPECT_EQ(result.data[QStringLiteral("bytes")].toByteArray(), QByteArray("gh"));
    EXPECT_EQ(result.data[QStringLiteral("next")].toLongLong(), 8);
    // Past the end, the read gives no bytes, and next stays at the offset.
    result = readBytes(path, {{QStringLiteral("offset"), 100}});
    EXPECT_TRUE(result.error.isEmpty()) << result.error.toStdString();
    EXPECT_TRUE(result.data[QStringLiteral("bytes")].toByteArray().isEmpty());
    EXPECT_EQ(result.data[QStringLiteral("next")].toLongLong(), 100);
    // The rules of read_file: a special file or a missing one is an io_error.
    const auto fifo = dir.filePath(QStringLiteral("fifo"));
    ASSERT_EQ(::mkfifo(QFile::encodeName(fifo).constData(), 0600), 0);
    EXPECT_EQ(readBytes(fifo, {}).code, QStringLiteral("io_error"));
    EXPECT_EQ(readBytes(dir.filePath(QStringLiteral("missing")), {}).code, QStringLiteral("io_error"));
    EXPECT_EQ(readBytes(QStringLiteral("relative"), {}).code, QStringLiteral("invalid_effect"));
}

TEST(ScriptTasksTest, ReadBytesRefusesOptionsOutsideTheirRanges)
{
    const QList<QVariantMap> refused = {
        {{QStringLiteral("offset"), -1}},
        {{QStringLiteral("offset"), 1.5}},
        {{QStringLiteral("offset"), 9007199254740992.0}},
        {{QStringLiteral("length"), 0}},
        {{QStringLiteral("length"), 1024 * 1024 + 1}},
        {{QStringLiteral("inflate"), QStringLiteral("gzip")}},
        {{QStringLiteral("inflate"), QStringLiteral("zlib")}, {QStringLiteral("records"), QStringLiteral("u16le")}},
        {{QStringLiteral("records"), QStringLiteral("u32le")}},
        {{QStringLiteral("max_output"), 10}},
        {{QStringLiteral("inflate"), QStringLiteral("zlib")}, {QStringLiteral("max_output"), 0}},
        {{QStringLiteral("inflate"), QStringLiteral("zlib")}, {QStringLiteral("max_output"), 1024 * 1024 + 1}},
    };
    for (const auto& options : refused) {
        // Refused before the file is opened: no file is needed.
        const auto result = readBytes(QStringLiteral("/nonexistent/afterglow-test"), options);
        EXPECT_EQ(result.code, QStringLiteral("invalid_effect"))
            << QJsonDocument::fromVariant(options).toJson().toStdString();
    }
}

TEST(ScriptTasksTest, ReadBytesInflatesOneZlibStream)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QByteArray plain = QByteArray("frame ").repeated(1000);
    const QByteArray stream = zlib(plain);
    auto write = [&](const QString& name, const QByteArray& bytes) {
        QFile file(dir.filePath(name));
        EXPECT_TRUE(file.open(QIODevice::WriteOnly));
        file.write(bytes);
        return file.fileName();
    };
    // A header before the stream and bytes after it: next is the end of the stream.
    const QString path = write(QStringLiteral("one"), "head" + stream + "tail");
    const QVariantMap inflate{{QStringLiteral("offset"), 4}, {QStringLiteral("inflate"), QStringLiteral("zlib")}};
    auto result = readBytes(path, inflate);
    EXPECT_TRUE(result.error.isEmpty()) << result.error.toStdString();
    EXPECT_EQ(result.data[QStringLiteral("bytes")].toByteArray(), plain);
    EXPECT_EQ(result.data[QStringLiteral("next")].toLongLong(), 4 + stream.size());
    // max_output is the size of the output: one byte less fails.
    auto limited = inflate;
    limited.insert(QStringLiteral("max_output"), plain.size());
    EXPECT_TRUE(readBytes(path, limited).error.isEmpty());
    limited.insert(QStringLiteral("max_output"), plain.size() - 1);
    result = readBytes(path, limited);
    EXPECT_EQ(result.code, QStringLiteral("output_limit"));
    EXPECT_FALSE(result.data.contains(QStringLiteral("bytes")));
    // A length that ends inside the stream, and a file that ends inside it.
    auto cut = inflate;
    cut.insert(QStringLiteral("length"), stream.size() - 1);
    EXPECT_EQ(readBytes(path, cut).code, QStringLiteral("operation_failed"));
    const QString shortFile = write(QStringLiteral("short"), "head" + stream.left(stream.size() / 2));
    EXPECT_EQ(readBytes(shortFile, inflate).code, QStringLiteral("operation_failed"));
    // Bytes that are not zlib data.
    const QString garbage = write(QStringLiteral("garbage"), "head" + QByteArray(64, '\x5a'));
    EXPECT_EQ(readBytes(garbage, inflate).code, QStringLiteral("operation_failed"));
}

TEST(ScriptTasksTest, ReadBytesInflatesWholeRecordsWithinItsLimits)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QList<QByteArray> frames = {QByteArray(100, 'a'), QByteArray(200, 'b'), QByteArray(300, 'c')};
    QList<QByteArray> records;
    for (const auto& frame : frames)
        records.append(record(zlib(frame)));
    auto write = [&](const QString& name, const QByteArray& bytes) {
        QFile file(dir.filePath(name));
        EXPECT_TRUE(file.open(QIODevice::WriteOnly));
        file.write(bytes);
        return file.fileName();
    };
    const QString path = write(QStringLiteral("records"), "header\n" + records.join());
    const qint64 start = 7;
    const QVariantMap options{{QStringLiteral("offset"), start},
                              {QStringLiteral("inflate"), QStringLiteral("zlib")},
                              {QStringLiteral("records"), QStringLiteral("u32le")}};
    auto result = readBytes(path, options);
    EXPECT_TRUE(result.error.isEmpty()) << result.error.toStdString();
    EXPECT_EQ(result.data[QStringLiteral("bytes")].toByteArray(), frames.join());
    EXPECT_EQ(result.data[QStringLiteral("records")].toInt(), 3);
    EXPECT_EQ(result.data[QStringLiteral("next")].toLongLong(), start + records.join().size());

    // max_output stops before the record that would pass it, also when the limit is in its middle.
    auto limited = options;
    limited.insert(QStringLiteral("max_output"), 400);
    result = readBytes(path, limited);
    EXPECT_TRUE(result.error.isEmpty()) << result.error.toStdString();
    EXPECT_EQ(result.data[QStringLiteral("bytes")].toByteArray(), frames[0] + frames[1]);
    EXPECT_EQ(result.data[QStringLiteral("records")].toInt(), 2);
    EXPECT_EQ(result.data[QStringLiteral("next")].toLongLong(), start + records[0].size() + records[1].size());
    // The next read starts at next and gets the rest.
    auto rest = options;
    rest.insert(QStringLiteral("offset"), result.data[QStringLiteral("next")]);
    result = readBytes(path, rest);
    EXPECT_EQ(result.data[QStringLiteral("bytes")].toByteArray(), frames[2]);
    EXPECT_EQ(result.data[QStringLiteral("records")].toInt(), 1);

    // A length that ends inside the third record stops before it.
    auto cut = options;
    cut.insert(QStringLiteral("length"), records[0].size() + records[1].size() + 6);
    result = readBytes(path, cut);
    EXPECT_EQ(result.data[QStringLiteral("records")].toInt(), 2);
    EXPECT_EQ(result.data[QStringLiteral("next")].toLongLong(), start + records[0].size() + records[1].size());

    // A first record that passes max_output, or that length cuts, would stop every read at the same offset.
    limited.insert(QStringLiteral("max_output"), 99);
    EXPECT_EQ(readBytes(path, limited).code, QStringLiteral("output_limit"));
    cut.insert(QStringLiteral("length"), 3);
    EXPECT_EQ(readBytes(path, cut).code, QStringLiteral("operation_failed"));

    // At the end of the file there are no records, and that is not an error.
    auto end = options;
    end.insert(QStringLiteral("offset"), start + records.join().size());
    result = readBytes(path, end);
    EXPECT_TRUE(result.error.isEmpty()) << result.error.toStdString();
    EXPECT_EQ(result.data[QStringLiteral("records")].toInt(), 0);

    // A file that ends inside a record, a record that is not zlib data, and
    // a record with bytes after its stream.
    const QString cutFile = write(QStringLiteral("cut"), "header\n" + records[0].left(records[0].size() - 1));
    EXPECT_EQ(readBytes(cutFile, options).code, QStringLiteral("operation_failed"));
    const QString bad = write(QStringLiteral("bad"), "header\n" + records[0] + record(QByteArray(20, 'x')));
    result = readBytes(bad, options);
    EXPECT_EQ(result.code, QStringLiteral("operation_failed"));
    EXPECT_TRUE(result.error.contains(QString::number(start + records[0].size()))) << result.error.toStdString();
    const QString padded = write(QStringLiteral("padded"), "header\n" + record(zlib(frames[0]) + "xx"));
    EXPECT_EQ(readBytes(padded, options).code, QStringLiteral("operation_failed"));
    const QString empty = write(QStringLiteral("empty"), "header\n" + record({}));
    EXPECT_EQ(readBytes(empty, options).code, QStringLiteral("operation_failed"));
}

TEST(ScriptTasksTest, OwnerCleanupStopsTimersAndDropsAsyncCallbacks)
{
    if (!childrenListed())
        GTEST_SKIP() << "The kernel has no /proc/PID/task/TID/children";
    ScriptTasks tasks;
    int callbacks = 0;
    const int repeatMs = 250;
    EXPECT_TRUE(tasks
                    .apply(QStringLiteral("owner"),
                           {{QStringLiteral("kind"), QStringLiteral("timer")},
                            {QStringLiteral("name"), QStringLiteral("tick")},
                            {QStringLiteral("delay_ms"), 5},
                            {QStringLiteral("repeat_ms"), repeatMs}},
                           {},
                           [&](auto, auto, auto) {
                               ++callbacks;
                           })
                    .error.isEmpty());
    ASSERT_TRUE(await([&] {
        return callbacks == 1;
    }));
    const auto before = children();
    EXPECT_TRUE(tasks
                    .apply(QStringLiteral("owner"),
                           job(QStringLiteral("job"),
                               {QStandardPaths::findExecutable(QStringLiteral("sleep")), QStringLiteral("5")}),
                           [&](auto) {
                               ++callbacks;
                           },
                           {})
                    .deferred);
    // The probe sees the job, so its end below is a real reap.
    ASSERT_TRUE(await([&] {
        return !children().subtract(before).isEmpty();
    }));
    // A slow start of the job can let the timer repeat before this: count
    // from here.
    const int fired = callbacks;
    tasks.clear(QStringLiteral("owner"));
    // The killed job is reaped, and its end calls nothing.
    ASSERT_TRUE(await([&] {
        return children().subtract(before).isEmpty();
    }));
    pump();
    EXPECT_EQ(callbacks, fired);
    // The timer stopped too: past its next repeat, it has not fired.
    await(
        [] {
            return false;
        },
        repeatMs + 50);
    EXPECT_EQ(callbacks, fired);
}

TEST(ScriptTasksTest, FileTasksRefuseRelativeResourceLongAndNulPaths)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ScriptTasks tasks;
    const QString tooLong = dir.path() + QStringLiteral("/") + QString(4096, QLatin1Char('x'));
    const QString withNul = dir.path() + QChar(0) + QStringLiteral("watch");
    // ":/x" is a Qt resource, which QDir::isAbsolutePath takes for absolute.
    for (const QString& path : {QStringLiteral("relative"), QStringLiteral(":/x"), tooLong, withNul}) {
        for (const char* kind : {"watch_file", "read_file", "read_bytes"}) {
            const auto result = tasks.apply(QStringLiteral("owner"),
                                            {{QStringLiteral("kind"), QString::fromLatin1(kind)},
                                             {QStringLiteral("name"), QStringLiteral("watch")},
                                             {QStringLiteral("path"), path}},
                                            {}, {});
            EXPECT_EQ(result.code, QStringLiteral("invalid_effect")) << kind;
            EXPECT_TRUE(result.error.contains(QStringLiteral("at most 4096 characters")))
                << kind << ' ' << result.error.toStdString();
        }
    }
}

TEST(ScriptTasksTest, ExecRefusesARelativeResourceOrNulDirectory)
{
    ScriptTasks tasks;
    // Absolute, as for the file tasks, and not a Qt resource.
    for (const QString& cwd :
         {QStringLiteral("relative"), QStringLiteral(":/"), QStringLiteral("/tmp") + QChar(0) + QStringLiteral("x")}) {
        const auto result = tasks.apply(QStringLiteral("owner"),
                                        {{QStringLiteral("kind"), QStringLiteral("exec")},
                                         {QStringLiteral("name"), QStringLiteral("run")},
                                         {QStringLiteral("command"), QStringList{QStringLiteral("true")}},
                                         {QStringLiteral("cwd"), cwd}},
                                        {}, {});
        EXPECT_EQ(result.code, QStringLiteral("invalid_effect")) << cwd.toStdString();
        EXPECT_EQ(result.error, QStringLiteral("exec cwd must be an absolute path")) << cwd.toStdString();
    }
}

TEST(ScriptTasksTest, WatchSurvivesAtomicFileReplacement)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath(QStringLiteral("watch"));
    {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("old");
    }
    ScriptTasks tasks;
    int changes = 0;
    EXPECT_TRUE(tasks
                    .apply(QStringLiteral("owner"),
                           {{QStringLiteral("kind"), QStringLiteral("watch_file")},
                            {QStringLiteral("name"), QStringLiteral("watch")},
                            {QStringLiteral("path"), path}},
                           {},
                           [&](const QString& handler, const QVariantMap& event, quint64) {
                               EXPECT_EQ(handler, QStringLiteral("on_file_changed"));
                               EXPECT_TRUE(event[QStringLiteral("exists")].toBool());
                               ++changes;
                           })
                    .error.isEmpty());
    for (int i = 1; i <= 2; ++i) {
        QSaveFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(QByteArray::number(i));
        ASSERT_TRUE(f.commit());
        ASSERT_TRUE(await([&] {
            return changes == i;
        }));
    }
}

TEST_F(ScriptHostTest, LifecycleTimersJobsAndDynamicCommands)
{
    WRITE(user, QStringLiteral("lifecycle.luau"), R"(
return {
    on_load = function()
        return {afterglow.copy("loaded"), afterglow.timer("tick", 1),
                afterglow.exec("job", {"/bin/sh", "-c", "printf hello"}),
                afterglow.set_commands({dynamic = {summary="Dynamic",palette="Dynamic"}})}
    end,
    on_timer = function(ev) return afterglow.copy(ev.name) end,
    on_result = function(ev)
        assert(ev.ok)
        return afterglow.copy(ev.data.stdout)
    end,
    run_command = function() return afterglow.copy("command") end,
}
)");
    host->setEnabled(true);
    ASSERT_TRUE(await([&] {
        return rec.applied.size() == 3;
    }));
    QStringList text;
    for (const auto& e : rec.applied)
        text << e[QStringLiteral("text")].toString();
    EXPECT_TRUE(text.contains(QStringLiteral("loaded")));
    EXPECT_TRUE(text.contains(QStringLiteral("tick")));
    EXPECT_TRUE(text.contains(QStringLiteral("hello")));
    ASSERT_EQ(host->commands().size(), 1);
    EXPECT_EQ(host->commands()[0].token(), QStringLiteral("lifecycle.dynamic"));
    host->reload(); // unchanged source keeps its instance
    EXPECT_EQ(rec.applied.size(), 3);
    WRITE(user, QStringLiteral("lifecycle.luau"), "return {");
    host->reload(); // broken edit retains last good
    EXPECT_EQ(host->commands().size(), 1);
    EXPECT_TRUE(run(QStringLiteral("lifecycle.dynamic"), 7));
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("command"));
    host->setEnabled(false);
    EXPECT_TRUE(host->commands().isEmpty());
}

TEST_F(ScriptHostTest, InvalidOwnedUiEffectsNeverReachTheWindow)
{
    WRITE(user, QStringLiteral("invalidui.luau"), R"(
return { on_bell = function(ev)
    return {
        afterglow.override(ev.pane, {backgroundOpacity=2}),
        afterglow.override(ev.pane, {cursorBlink=1}),
        afterglow.override(ev.pane, {shell="evil"}),
        afterglow.select(ev.pane, "Duplicate", {{id="x"},{id="x"}}),
        afterglow.prompt(ev.pane, "Too long", string.rep("x",4097)),
        afterglow.set_commands({["no-handler"] = {summary="x"}}),
        afterglow.override(ev.pane, {backgroundOpacity=0.5,cursorBlink=false}),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("kind")], QStringLiteral("override"));
    // The prompt and set_commands never reach apply even when accepted, so check them here.
    EXPECT_FALSE(bool(pendingReply));
    EXPECT_TRUE(host->commands().isEmpty());
    ASSERT_EQ(rec.results.size(), 7);
    for (int i = 0; i < 6; ++i)
        EXPECT_FALSE(rec.results[i].second.isEmpty()) << i;
    EXPECT_TRUE(rec.results[6].second.isEmpty());
}

// A menu reaches the window only with rows that ContextMenu.qml can show:
// each field of its type, each text within its limit and on one line, each
// id once, and the rows and the depth bounded. The helper passes the items
// through whole, so the host sees what the script gave.
TEST_F(ScriptHostTest, MenuItemsAreCheckedBeforeTheyReachTheWindow)
{
    WRITE(user, QStringLiteral("menu.luau"), R"(
local function rows(n)
    local out = {}
    for i = 1, n do out[i] = {id = "r" .. i} end
    return out
end
local function deep(levels)
    local item = {id = "leaf"}
    for _ = 1, levels do item = {title = "Level", items = {item}} end
    return {item}
end
return { on_bell = function(ev)
    return {
        afterglow.menu(ev.pane, {
            {id = "open", title = "Open <b>&amp;</b>", shortcut = "Ctrl+Shift+O"},
            {id = "plain"},
            {separator = true},
            {title = "Sort", enabled = false, items = {
                {id = "name", title = "Name", checked = true},
                {id = "date", title = "Date", checked = false, enabled = false},
            }},
        }, {at = "cursor"}),
        afterglow.menu(ev.pane, deep(3)),
        afterglow.menu(ev.pane, rows(256)),
        afterglow.menu(ev.pane, {}),
        afterglow.menu(ev.pane, "open"),
        afterglow.menu(ev.pane, {"open"}),
        afterglow.menu(ev.pane, {{id = "x"}, {title = "Sub", items = {{id = "x"}}}}),
        afterglow.menu(ev.pane, {{title = "No id"}}),
        afterglow.menu(ev.pane, {{id = string.rep("i", 65)}}),
        afterglow.menu(ev.pane, {{id = "a", title = string.rep("t", 257)}}),
        afterglow.menu(ev.pane, {{id = "a", title = "Two\nlines"}}),
        afterglow.menu(ev.pane, {{id = "a", shortcut = string.rep("k", 65)}}),
        afterglow.menu(ev.pane, deep(4)),
        afterglow.menu(ev.pane, rows(257)),
        afterglow.menu(ev.pane, {{id = "a", check = true}}),
        afterglow.menu(ev.pane, {{id = "a", enabled = "yes"}}),
        afterglow.menu(ev.pane, {{separator = true, id = "a"}}),
        afterglow.menu(ev.pane, {{id = "a", title = "Sub", items = {{id = "b"}}}}),
        afterglow.menu(ev.pane, {{title = "Empty", items = {}}}, {at = "middle"}),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 3);
    for (const auto& e : rec.applied)
        EXPECT_EQ(e[QStringLiteral("kind")], QStringLiteral("menu"));
    const QVariantMap menu = rec.applied[0];
    EXPECT_EQ(menu[QStringLiteral("pane")].toUInt(), 7u);
    EXPECT_EQ(menu[QStringLiteral("at")], QStringLiteral("cursor"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("at")], QStringLiteral("pointer"));
    const QVariantList items = menu[QStringLiteral("items")].toList();
    ASSERT_EQ(items.size(), 4);
    const QVariantMap open = items[0].toMap();
    // The text stays as the script gave it: the menu shows it as plain text.
    EXPECT_EQ(open[QStringLiteral("title")], QStringLiteral("Open <b>&amp;</b>"));
    EXPECT_EQ(open[QStringLiteral("shortcut")], QStringLiteral("Ctrl+Shift+O"));
    EXPECT_TRUE(open[QStringLiteral("enabled")].toBool());
    EXPECT_FALSE(open.contains(QStringLiteral("checked")));
    // An item without a title shows its id.
    EXPECT_EQ(items[1].toMap()[QStringLiteral("title")], QStringLiteral("plain"));
    EXPECT_EQ(items[2].toMap(), (QVariantMap{{QStringLiteral("separator"), true}}));
    const QVariantMap sort = items[3].toMap();
    EXPECT_FALSE(sort[QStringLiteral("enabled")].toBool());
    EXPECT_FALSE(sort.contains(QStringLiteral("id")));
    const QVariantList sub = sort[QStringLiteral("items")].toList();
    ASSERT_EQ(sub.size(), 2);
    EXPECT_TRUE(sub[0].toMap()[QStringLiteral("checked")].toBool());
    EXPECT_FALSE(sub[1].toMap()[QStringLiteral("checked")].toBool());
    EXPECT_FALSE(sub[1].toMap()[QStringLiteral("enabled")].toBool());
    EXPECT_EQ(rec.applied[2][QStringLiteral("items")].toList().size(), 256);
    QStringList refused;
    for (const auto& result : rec.results)
        if (!result.second.isEmpty())
            refused << result.second;
    const char* const reasons[] = {
        "menu: a menu and each submenu need at least one item",
        "menu: items must be a list",
        "menu: an item must be a table",
        "menu: the id x is in the menu twice",
        "menu: an item needs an id of 1 to 64 characters",
        "menu: an item needs an id of 1 to 64 characters",
        "menu: a title is 1 to 256 characters with no control character",
        "menu: a title is 1 to 256 characters with no control character",
        "menu: a shortcut is at most 64 characters with no control character",
        "menu: submenus go at most 3 levels deep",
        "menu: a menu has at most 256 items",
        "menu: unknown item field check",
        "menu: enabled must be a boolean",
        "menu: a separator has no other fields",
        "menu: a submenu has no id, shortcut or checked",
        "menu: at must be pointer or cursor",
    };
    ASSERT_EQ(refused.size(), qsizetype(std::size(reasons))) << refused.join(QStringLiteral(" | ")).toStdString();
    for (qsizetype i = 0; i < refused.size(); ++i)
        EXPECT_TRUE(refused[i].startsWith(QLatin1String(reasons[i]))) << i << ": " << refused[i].toStdString();
}

// afterglow.menu with options that are not a table is an error of the
// script, as for mux_new: a string would read as no options.
TEST_F(ScriptHostTest, MenuRefusesOptionsThatAreNotATable)
{
    WRITE(user, QStringLiteral("menu.luau"), R"(
return { on_bell = function(ev)
    local ok, err = pcall(afterglow.menu, ev.pane, {{id = "a"}}, "cursor")
    local refused = not ok and string.find(tostring(err), "afterglow.menu expects a table of options", 1, true)
    return afterglow.copy(refused and "refused" or tostring(err))
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("refused"));
}

TEST_F(ScriptHostTest, DockEffectsAreCheckedBeforeTheyReachTheWindow)
{
    WRITE(user, QStringLiteral("docks.luau"), R"(
local run = {text="A", fg=1, bg="#10A0FF", bold=true, item="tab-1"}
return { on_bell = function(ev)
    return {
        afterglow.dock(ev.pane, {id="bar", edge="top", tab_bar=true, fill=3, lines={{run, {text="B"}}}}),
        afterglow.dock(ev.pane, {id="side", edge="left", size=20, lines={}}),
        afterglow.undock(ev.pane, "bar"),
        afterglow.dock(ev.pane, {id="x", edge="middle", lines={}}),
        afterglow.dock(ev.pane, {id="x", edge="top", size=9, lines={}}),
        afterglow.dock(ev.pane, {id="x", edge="top", size=0, lines={}}),
        afterglow.dock(ev.pane, {id="x", edge="bottom", tab_bar=true, lines={}}),
        afterglow.dock(ev.pane, {id="x", edge="top", lines={{{text="A", fg=256}}}}),
        afterglow.dock(ev.pane, {id="x", edge="top", lines={{{text="A", bg="red"}}}}),
        afterglow.dock(ev.pane, {id="x", edge="top", lines={{{text="A", blink=true}}}}),
        afterglow.dock(ev.pane, {id="x", edge="top", lines={{{text=5}}}}),
        afterglow.dock(ev.pane, {id="x", edge="top", lines={{{text="A", item=""}}}}),
        afterglow.dock(ev.pane, {id="x", edge="top", lines={{}, {}}}),
        afterglow.dock(ev.pane, {id="two words", edge="top", lines={}}),
        afterglow.dock(ev.pane, {id="x", edge="top", lines={{{text=string.rep("x", 16385)}}}}),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    // Each refusal for its own reason, so a case refused for another passes no test.
    const char* reasons[] = {"Dock edge must be",
                             "1 to 8 rows",
                             "1 to 8 rows",
                             "Only a top dock",
                             "Dock colors",
                             "Dock colors",
                             "Unknown dock run field blink",
                             "text must be a string",
                             "A dock item",
                             "at most one line for each row",
                             "A dock id",
                             "exceed 16384 bytes"};
    ASSERT_EQ(rec.results.size(), 15);
    for (int i = 0; i < 3; ++i)
        EXPECT_TRUE(rec.results[i].second.isEmpty()) << i;
    for (int i = 3; i < 15; ++i)
        EXPECT_TRUE(rec.results[i].second.contains(QLatin1String(reasons[i - 3])))
            << i << ' ' << rec.results[i].second.toStdString();
    ASSERT_EQ(rec.applied.size(), 3);
    // The window gets the checked form: colors as indices or lower-case hex.
    const QVariantMap bar = rec.applied[0];
    EXPECT_EQ(bar[QStringLiteral("edge")], QStringLiteral("top"));
    EXPECT_EQ(bar[QStringLiteral("size")].toInt(), 1);
    EXPECT_TRUE(bar[QStringLiteral("tab_bar")].toBool());
    EXPECT_EQ(bar[QStringLiteral("fill")].toInt(), 3);
    EXPECT_FALSE(rec.applied[1].contains(QStringLiteral("fill"))); // absent stays absent: the theme's background
    const QVariantMap first = bar[QStringLiteral("lines")].toList().at(0).toList().at(0).toMap();
    EXPECT_EQ(first[QStringLiteral("fg")].toInt(), 1);
    EXPECT_EQ(first[QStringLiteral("bg")], QStringLiteral("#10a0ff"));
    EXPECT_EQ(first[QStringLiteral("item")], QStringLiteral("tab-1"));
    EXPECT_TRUE(rec.applied[1][QStringLiteral("lines")].toList().isEmpty());
    EXPECT_EQ(rec.applied[2][QStringLiteral("kind")], QStringLiteral("undock"));
}

TEST_F(ScriptHostTest, DockEffectsHaveABudgetOfTheirOwn)
{
    // Each budget in one handler call, so that the second of the budgets
    // cannot end between two calls.
    WRITE(user, QStringLiteral("general-first.luau"), R"(
return { on_bell = function(ev)
    local out = {}
    for i = 1, 20 do table.insert(out, afterglow.set_title(ev.pane, "t" .. i)) end
    for i = 1, 40 do table.insert(out, afterglow.dock(ev.pane, {id="bar", edge="top", lines={{{text=tostring(i)}}}})) end
    table.insert(out, afterglow.tab_menu(ev.pane))
    return out
end }
)");
    WRITE(user, QStringLiteral("docks-first.luau"), R"(
return { on_bell = function(ev)
    local out = {}
    for i = 1, 60 do table.insert(out, afterglow.dock(ev.pane, {id="bar", edge="top", lines={{{text=tostring(i)}}}})) end
    table.insert(out, afterglow.dock(ev.pane, {id="bar", edge="top", lines={{{text="over"}}}}))
    for i = 1, 3 do table.insert(out, afterglow.set_title(ev.pane, "t" .. i)) end
    return out
end }
)");
    host->setEnabled(true);
    auto count = [&](const QString& owner, const char* kind) {
        int n = 0;
        for (qsizetype i = 0; i < rec.applied.size(); ++i)
            n += rec.owners.value(i).startsWith(owner) && rec.applied[i][QStringLiteral("kind")] == QLatin1String(kind);
        return n;
    };
    // The general budget spent: the docks still go out, and the tab menu,
    // which is not a dock, does not. The docks' budget spent first: the
    // general effects still go out.
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.owners.size(), rec.applied.size());
    EXPECT_EQ(count(QStringLiteral("general-first"), "dock"), 40);
    EXPECT_EQ(count(QStringLiteral("general-first"), "set_title"), ScriptHost::MaxEffectsPerSecond);
    EXPECT_EQ(count(QStringLiteral("general-first"), "tab_menu"), 0);
    EXPECT_EQ(count(QStringLiteral("docks-first"), "dock"), ScriptHost::MaxDockEffectsPerSecond);
    EXPECT_EQ(count(QStringLiteral("docks-first"), "set_title"), 3);
    // Past their own budget, docks are dropped as rate_limited.
    int refused = 0;
    for (const auto& result : std::as_const(rec.results))
        refused += result.first[QStringLiteral("kind")] == QLatin1String("dock")
            && result.second.contains(QLatin1String("Too many effects"));
    EXPECT_EQ(refused, 1);
}

TEST_F(ScriptHostTest, AScriptThatRequestsAllItsBudgetsAllowIsNotDisabledForItsResults)
{
    WRITE(user, QStringLiteral("requests.luau"), R"(
return { on_bell = function(ev)
    local out = {}
    for i = 1, 20 do table.insert(out, afterglow.request("t" .. i, afterglow.set_title(ev.pane, "t" .. i))) end
    for i = 1, 40 do
        table.insert(out, afterglow.request("d" .. i, afterglow.dock(ev.pane, {id="bar", edge="top", lines={{{text=tostring(i)}}}})))
    end
    return out
end, on_title = function(ev)
    local out = {}
    for i = 1, 20 do
        table.insert(out, afterglow.request("e" .. i, afterglow.dock(ev.pane, {id="bar", edge="top", lines={{{text="x" .. i}}}})))
    end
    return out
end, on_result = function(ev) end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    host->dispatch(QStringLiteral("on_title"), 7);
    for (int i = 0; i < 4; ++i)
        QCoreApplication::processEvents();
    EXPECT_FALSE(host->isDisabled(QStringLiteral("requests")));
    EXPECT_EQ(rec.applied.size(), ScriptHost::MaxEffectsPerSecond + ScriptHost::MaxDockEffectsPerSecond);
}

TEST_F(ScriptHostTest, TheTabMenuEffectNamesItsPane)
{
    WRITE(user, QStringLiteral("menu.luau"), R"(
return { on_bell = function(ev) return { afterglow.tab_menu(ev.pane), afterglow.tab_menu(8) } end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[0][QStringLiteral("kind")], QStringLiteral("tab_menu"));
    EXPECT_EQ(rec.applied[0][QStringLiteral("pane")].toUInt(), 7u);
    EXPECT_EQ(rec.applied[1][QStringLiteral("pane")].toUInt(), 8u);
}

TEST_F(ScriptHostTest, MoveTabNeedsAWholeIndexOfZeroOrMore)
{
    // The largest index passes on: only the window knows its tab count.
    WRITE(user, QStringLiteral("move.luau"), R"(
return { on_bell = function(ev)
    return { afterglow.move_tab(ev.pane, 2), afterglow.move_tab(8, 0), afterglow.move_tab(ev.pane, 2^31 - 1),
             afterglow.move_tab(ev.pane, -1), afterglow.move_tab(ev.pane, 1.5), afterglow.move_tab(ev.pane, "1"),
             afterglow.move_tab(ev.pane), afterglow.move_tab(ev.pane, 2^31), afterglow.move_tab(ev.pane, math.huge) }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 3);
    EXPECT_EQ(rec.applied[0][QStringLiteral("kind")], QStringLiteral("move_tab"));
    EXPECT_EQ(rec.applied[0][QStringLiteral("pane")].toUInt(), 7u);
    EXPECT_EQ(rec.applied[0][QStringLiteral("index")].toInt(), 2);
    EXPECT_EQ(rec.applied[1][QStringLiteral("pane")].toUInt(), 8u);
    EXPECT_EQ(rec.applied[1][QStringLiteral("index")].toInt(), 0);
    EXPECT_EQ(rec.applied[2][QStringLiteral("index")].toDouble(), 2147483647.0);
    const QString range = QStringLiteral("move_tab needs a tab index of 0 or more");
    const QString reasons[] = {range, range, QStringLiteral("move_tab: index must be a number"), range, range, range};
    ASSERT_EQ(rec.results.size(), 3 + int(std::size(reasons)));
    for (int i = 0; i < 3; ++i)
        EXPECT_TRUE(rec.results[i].second.isEmpty()) << i;
    for (int i = 3; i < rec.results.size(); ++i)
        EXPECT_EQ(rec.results[i].second, reasons[i - 3]) << i;
}

TEST_F(ScriptHostTest, DocksHaveAWindowOrAPaneScope)
{
    WRITE(user, QStringLiteral("scope.luau"), R"(
return { on_bell = function(ev)
    return { afterglow.dock(ev.pane, {id="a", edge="top", scope="pane", lines={{{text="x"}}}}),
             afterglow.dock(ev.pane, {id="b", edge="bottom"}),
             afterglow.undock(ev.pane, "a", "pane"),
             afterglow.undock(ev.pane, "b"),
             afterglow.dock(ev.pane, {id="c", edge="top", scope="pane", tab_bar=true}),
             afterglow.dock(ev.pane, {id="d", edge="top", scope="tab"}),
             afterglow.undock(ev.pane, "e", "screen") }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 4);
    EXPECT_EQ(rec.applied[0][QStringLiteral("scope")], QStringLiteral("pane"));
    EXPECT_EQ(rec.applied[0][QStringLiteral("edge")], QStringLiteral("top"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("scope")], QStringLiteral("window"));
    EXPECT_EQ(rec.applied[2][QStringLiteral("kind")], QStringLiteral("undock"));
    EXPECT_EQ(rec.applied[2][QStringLiteral("scope")], QStringLiteral("pane"));
    EXPECT_EQ(rec.applied[3][QStringLiteral("scope")], QStringLiteral("window"));
    ASSERT_EQ(rec.results.size(), 7);
    for (int i = 0; i < 4; ++i)
        EXPECT_TRUE(rec.results[i].second.isEmpty()) << i;
    EXPECT_EQ(rec.results[4].second, QStringLiteral("Only a window dock can replace the tab bar"));
    EXPECT_EQ(rec.results[5].second, QStringLiteral("Dock scope must be window or pane"));
    EXPECT_EQ(rec.results[6].second, QStringLiteral("Dock scope must be window or pane"));
}

TEST_F(ScriptHostTest, DockClicksReachOnlyTheDocksOwner)
{
    // Each script docks once, which names its owner, then answers clicks.
    const char* source = R"(
return {
    on_bell = function(ev) return afterglow.dock(ev.pane, {id="bar", edge="top", lines={}}) end,
    on_dock_click = function(ev) return afterglow.copy(ev.dock .. ":" .. ev.item .. ":" .. ev.button) end,
}
)";
    WRITE(user, QStringLiteral("owner.luau"), source);
    WRITE(user, QStringLiteral("other.luau"), source);
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.owners.size(), 2);
    const QString owner = rec.owners[0];
    rec.applied.clear();
    host->dispatchTo(owner, QStringLiteral("on_dock_click"), 7,
                     {{QStringLiteral("dock"), QStringLiteral("bar")},
                      {QStringLiteral("item"), QStringLiteral("tab-2")},
                      {QStringLiteral("button"), QStringLiteral("middle")},
                      {QStringLiteral("window"), 1}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("bar:tab-2:middle"));
    EXPECT_EQ(rec.owners.last(), owner);
}

TEST_F(ScriptHostTest, DockEffectsRefuseEachFieldOutsideItsForm)
{
    WRITE(user, QStringLiteral("dockforms.luau"), R"(
local function lines(count, runs, run)
    local out = {}
    for i = 1, count do
        local line = {}
        for j = 1, runs do line[j] = run end
        out[i] = line
    end
    return out
end
return { on_bell = function(ev)
    local d = function(spec) return afterglow.dock(ev.pane, spec) end
    return {
        d({id="ok", edge="left", lines=lines(256, 4, {text="x"})}),
        d({id="ok", edge="top", lines={{{}, {spacer=true, item="gap"}}}}),
        d({id="ok", edge="top", lines={{{text="A", item=string.rep("\u{1F600}", 64)}}}}),
        d({id="hidden", edge="left", hide_in_overview=true}),
        d({id="x", edge="top", size=0/0}),
        d({id="x", edge="top", size=math.huge}),
        d({id="x", edge="left", size=1e300}),
        d({id="x", edge="top", fill="#0x1234"}),
        d({id="x", edge="top", fill="#+abcde"}),
        d({id="x", edge="top", lines={{{text="A", bg="# abcde"}}}}),
        d({id="x", edge="top", lines={{{text="A", item="a\nb"}}}}),
        d({id="x", edge="top", lines={{{text="A", item=string.rep("i", 65)}}}}),
        d({id="x", edge="top", lines=lines(1, 129, {text="x"})}),
        d({id="x", edge="right", lines=lines(257, 1, {text="x"})}),
        d({id="x", edge="right", lines=lines(9, 128, {text="x"})}),
        d({id="x", edge="right", lines=lines(4, 128, {item=string.rep("i", 60)})}),
        d({id="x", edge="top", lines={{{text="A", spacer="yes"}}}}),
        d({id="x", edge="top", tab_bar="yes"}),
        d({id="x", edge="top", hide_in_overview="yes"}),
        d({id="x", edge="top", scope="pane", hide_in_overview=true}),
        d({id="x", edge="top", lines={{{spacer=true, text="ignored"}}}}),
        d({id="x", edge="top", line={{{text="A"}}}}),
        d({id=5, edge="top"}),
        {kind="undock", pane=ev.pane.id, id=true},
        d({id="x", lines={}}),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    const char* reasons[] = {"1 to 8 rows",
                             "1 to 8 rows",
                             "1 to 80 columns",
                             "Dock colors",
                             "Dock colors",
                             "Dock colors",
                             "A dock item",
                             "A dock item",
                             "at most 128 runs",
                             "at most 256 lines",
                             "at most 1024 runs",
                             "exceed 16384 bytes",
                             "spacer must be a boolean",
                             "tab_bar must be a boolean",
                             "hide_in_overview must be a boolean",
                             "Only a window dock can set hide_in_overview",
                             "A spacer run has no text",
                             "Unknown dock field line",
                             "A dock id",
                             "A dock id",
                             "Dock edge must be"};
    constexpr int accepted = 4;
    ASSERT_EQ(rec.results.size(), accepted + int(std::size(reasons)));
    for (int i = 0; i < accepted; ++i)
        EXPECT_TRUE(rec.results[i].second.isEmpty()) << i << ' ' << rec.results[i].second.toStdString();
    for (int i = accepted; i < rec.results.size(); ++i)
        EXPECT_TRUE(rec.results[i].second.contains(QLatin1String(reasons[i - accepted])))
            << i << ' ' << rec.results[i].second.toStdString();
    ASSERT_EQ(rec.applied.size(), accepted);
    EXPECT_EQ(rec.applied[0][QStringLiteral("lines")].toList().size(), 256);
    // A window dock shows in the overview unless it asks otherwise.
    ASSERT_TRUE(rec.applied[0].contains(QStringLiteral("hide_in_overview")));
    EXPECT_FALSE(rec.applied[0][QStringLiteral("hide_in_overview")].toBool());
    EXPECT_TRUE(rec.applied[3][QStringLiteral("hide_in_overview")].toBool());
    // An empty run is no error, and a spacer may be clickable.
    const QVariantList runs = rec.applied[1][QStringLiteral("lines")].toList().at(0).toList();
    ASSERT_EQ(runs.size(), 2);
    EXPECT_TRUE(runs[0].toMap().isEmpty());
    EXPECT_EQ(runs[1].toMap()[QStringLiteral("item")], QStringLiteral("gap"));
}

TEST_F(ScriptHostTest, UndockReachesTheWindowAfterItsPaneClosed)
{
    WRITE(user, QStringLiteral("closing.luau"), R"(
return {
    on_bell = function(ev)
        return {afterglow.dock(ev.pane, {id="bar", edge="top"}), afterglow.dock(ev.pane, {id="title", edge="top", scope="pane"})}
    end,
    on_pane_closed = function(ev)
        return {afterglow.undock(ev.pane.id, "bar"), afterglow.undock(ev.pane.id, "title", "pane"), afterglow.focus(ev.pane.id)}
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 9);
    paneState.remove(9);
    rec.applied.clear();
    host->dispatch(
        QStringLiteral("on_pane_closed"), 9,
        {{QStringLiteral("pane"),
          QVariantMap{{QStringLiteral("id"), 9}, {QStringLiteral("tab_id"), 20}, {QStringLiteral("window"), 2}}}});
    // A window area stays in its window when its pane goes: only the window
    // side can find it. A pane area closes with its pane: the undock still
    // goes there, with its scope, and the window side answers no_pane.
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[0][QStringLiteral("kind")], QStringLiteral("undock"));
    EXPECT_EQ(rec.applied[0][QStringLiteral("pane")].toUInt(), 9u);
    EXPECT_EQ(rec.applied[0][QStringLiteral("scope")], QStringLiteral("window"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("kind")], QStringLiteral("undock"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("pane")].toUInt(), 9u);
    EXPECT_EQ(rec.applied[1][QStringLiteral("scope")], QStringLiteral("pane"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("id")], QStringLiteral("title"));
    EXPECT_TRUE(
        rec.results.last().second.contains(QStringLiteral("no pane 9"))); // other pane effects are still refused
}

TEST_F(ScriptHostTest, DockClicksAreNotDroppedWhenEventsSpendTheCallbackBudget)
{
    WRITE(user, QStringLiteral("clicks.luau"), R"(
return {
    on_bell = function(ev) return afterglow.dock(ev.pane, {id="bar", edge="top"}) end,
    on_title = function() return nil end,
    on_dock_click = function(ev) return afterglow.copy(ev.item) end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.owners.size(), 1);
    // A program that rewrites its title spends the budget of the second.
    for (int i = 0; i < ScriptHost::MaxCallbacksPerSecond; ++i)
        host->dispatch(QStringLiteral("on_title"), 7);
    ASSERT_GT(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(), 0u);
    rec.applied.clear();
    host->dispatchTo(rec.owners[0], QStringLiteral("on_dock_click"), 7,
                     {{QStringLiteral("dock"), QStringLiteral("bar")},
                      {QStringLiteral("item"), QStringLiteral("tab-2")},
                      {QStringLiteral("button"), QStringLiteral("left")},
                      {QStringLiteral("window"), 1}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("tab-2"));
    // An assistive technology's press can come without end: it counts, and
    // the spent budget drops it.
    const auto dropped = firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong();
    host->dispatchTo(rec.owners[0], QStringLiteral("on_dock_click"), 7,
                     {{QStringLiteral("dock"), QStringLiteral("bar")},
                      {QStringLiteral("item"), QStringLiteral("tab-3")},
                      {QStringLiteral("button"), QStringLiteral("left")},
                      {QStringLiteral("window"), 1}},
                     true);
    EXPECT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(), dropped + 1);
}

TEST_F(ScriptHostTest, TimersAndWatchersHaveTheirOwnCallbackBudget)
{
    WRITE(user, QStringLiteral("ticks.luau"), R"(
return {
    on_bell = function(ev) return afterglow.dock(ev.pane, {id="bar", edge="top"}) end,
    on_timer = function() return nil end,
    on_file_changed = function() return nil end,
    on_key = function() return nil end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.owners.size(), 1);
    const auto before = firstDiagnostic();
    for (int i = 0; i < ScriptHost::MaxCallbacksPerSecond + 6; ++i)
        host->dispatchTo(rec.owners[0], QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("t")}});
    auto stats = firstDiagnostic();
    EXPECT_EQ(stats[QStringLiteral("calls")].toULongLong() - before[QStringLiteral("calls")].toULongLong(),
              quint64(ScriptHost::MaxCallbacksPerSecond));
    EXPECT_EQ(stats[QStringLiteral("dropped_callbacks")].toULongLong()
                  - before[QStringLiteral("dropped_callbacks")].toULongLong(),
              6u);
    // Watchers share the timers' budget, which the second has spent.
    host->dispatchTo(rec.owners[0], QStringLiteral("on_file_changed"), 0,
                     {{QStringLiteral("name"), QStringLiteral("w")}});
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(),
              stats[QStringLiteral("dropped_callbacks")].toULongLong() + 1);
    stats = firstDiagnostic();
    // Keys are not counted: a key mode must not lose its keys.
    for (int i = 0; i < ScriptHost::MaxCallbacksPerSecond + 6; ++i)
        host->dispatchTo(rec.owners[0], QStringLiteral("on_key"), 7, {{QStringLiteral("key"), QStringLiteral("a")}});
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(),
              stats[QStringLiteral("dropped_callbacks")].toULongLong());
}

TEST_F(ScriptHostTest, TimersFireWhenEventsSpendTheCallbackBudget)
{
    WRITE(user, QStringLiteral("timers.luau"), R"(
return {
    on_bell = function() return afterglow.timer("later", 50) end,
    on_title = function() return nil end,
    on_timer = function(ev) return afterglow.copy(ev.name) end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    // A title storm spends the second's budget while the timer runs.
    for (int i = 0; i < ScriptHost::MaxCallbacksPerSecond + 6; ++i)
        host->dispatch(QStringLiteral("on_title"), 7);
    ASSERT_GT(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(), 0u);
    rec.applied.clear();
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty();
    }));
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("later"));
}

TEST_F(ScriptHostTest, RetiredInstanceDropsPendingUiResultsAndCleansOwnedResources)
{
    WRITE(user, QStringLiteral("retire.luau"), R"(
return {
    on_bell = function(ev) return afterglow.request("ui",afterglow.prompt(ev.pane,"Prompt")) end,
    on_result = function() return afterglow.copy("obsolete") end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(bool(pendingReply));
    EXPECT_TRUE(rec.applied.isEmpty());
    WRITE(user, QStringLiteral("retire.luau"), "return {}");
    host->reload();
    ASSERT_EQ(cleaned.size(), 1);
    // The window still holds the prompt, and answers it late.
    ASSERT_TRUE(bool(pendingReply));
    pendingReply({{}, {{QStringLiteral("text"), QStringLiteral("late")}}, {}});
    QCoreApplication::processEvents();
    EXPECT_TRUE(rec.applied.isEmpty());
    host->setEnabled(false);
    EXPECT_EQ(cleaned.size(), 2);
}

TEST_F(ScriptHostTest, PromptResultsAreDeferredAndDeliveredToTheirOwner)
{
    WRITE(user, QStringLiteral("prompt.luau"), R"(
return {
    on_bell = function(ev) return afterglow.request("ui",afterglow.prompt(ev.pane,"Prompt")) end,
    on_result = function(ev)
        assert(ev.request_id=="ui" and ev.ok)
        return afterglow.copy(ev.data.text)
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(bool(pendingReply));
    QCoreApplication::processEvents();
    EXPECT_TRUE(rec.applied.isEmpty());
    pendingReply({{}, {{QStringLiteral("text"), QStringLiteral("accepted")}}, {}});
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("accepted"));
}

TEST_F(ScriptHostTest, BuildInspectorExtractsDiagnosticsIntoASelector)
{
    QFile example(QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS) + QStringLiteral("/build-inspector.luau"));
    ASSERT_TRUE(example.open(QIODevice::ReadOnly));
    WRITE(user, QStringLiteral("inspector.luau"), example.readAll());
    applyHook = [](const QVariantMap& effect) -> ScriptHost::EffectResult {
        if (effect[QStringLiteral("kind")] == QLatin1String("semantic_regions"))
            return {{},
                    {{QStringLiteral("regions"),
                      QVariantList{QVariantMap{{QStringLiteral("id"), QStringLiteral("5")},
                                               {QStringLiteral("kind"), QStringLiteral("output")},
                                               {QStringLiteral("available"), true}}}}},
                    {}};
        if (effect[QStringLiteral("kind")] == QLatin1String("read_region"))
            return {{},
                    {{QStringLiteral("available"), true},
                     {QStringLiteral("truncated"), false},
                     {QStringLiteral("text"),
                      QStringLiteral("src/main.cpp:42:3: error: broken\nlib/other.cpp:7: warning\n")}},
                    {}};
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("build-inspector.inspect"), 7));
    pump();
    ASSERT_EQ(rec.applied.size(), 3);
    EXPECT_EQ(rec.applied[1][QStringLiteral("kind")], QStringLiteral("read_region"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("region")], QStringLiteral("5"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("max_bytes")].toDouble(), 262144.0);
    EXPECT_EQ(rec.applied[2][QStringLiteral("kind")], QStringLiteral("select"));
    const auto items = rec.applied[2][QStringLiteral("items")].toList();
    ASSERT_EQ(items.size(), 2);
    EXPECT_EQ(items[0].toMap()[QStringLiteral("id")], QStringLiteral("1"));
    EXPECT_TRUE(items[1].toMap()[QStringLiteral("title")].toString().startsWith(QStringLiteral("lib/other.cpp:7:")));
}

TEST_F(ScriptHostTest, ProjectHelpersPreserveExplicitIntentAndResults)
{
    WRITE(user, QStringLiteral("projects.luau"), R"(
return { on_bell = function(ev)
    return {afterglow.save_project(ev.pane, "dev", true), afterglow.open_project("dev", true), afterglow.list_projects(),
            afterglow.move_pane(ev.pane, 8, "left"), afterglow.detach_tab(ev.pane)}
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 5);
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("name")).toString(), QStringLiteral("dev"));
    EXPECT_TRUE(rec.applied[0].value(QStringLiteral("overwrite")).toBool());
    EXPECT_TRUE(rec.applied[1].value(QStringLiteral("new_instance")).toBool());
    EXPECT_EQ(rec.applied[2].value(QStringLiteral("kind")).toString(), QStringLiteral("list_projects"));
    EXPECT_EQ(rec.applied[3].value(QStringLiteral("target")).toUInt(), 8u);
}
TEST_F(ScriptHostTest, ProjectLaunchesShareStructuralBudgetAndRejectNonBooleanFlags)
{
    WRITE(user, QStringLiteral("projects.luau"), R"(
return { on_bell = function(ev)
    local out = {{kind="open_project",name="dev",new_instance="yes"}, {kind="save_project",name="dev",overwrite=1}}
    for i = 1, 10 do table.insert(out, afterglow.open_project("dev")) end
    return out
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_EQ(rec.applied.size(), ScriptHost::MaxStructuralPer10s);
    ASSERT_GE(rec.results.size(), 2);
    EXPECT_FALSE(rec.results[0].second.isEmpty());
    EXPECT_FALSE(rec.results[1].second.isEmpty());
}

TEST_F(ScriptHostTest, ProjectExampleChainsListingSelectionAndLaunch)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS)});
    applyHook = [](const QVariantMap& effect) -> ScriptHost::EffectResult {
        const auto kind = effect.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QStringList{QStringLiteral("dev")}}}, {}};
        if (kind == QLatin1String("select"))
            return {{}, {{QStringLiteral("id"), QStringLiteral("dev")}}, {}};
        if (kind == QLatin1String("open_project"))
            return {{}, {{QStringLiteral("window_id"), 5}, {QStringLiteral("reused"), true}}, {}};
        return {};
    };
    host->setEnabled(true);
    // Its on_load lists the projects for their open-NAME commands.
    pump();
    rec.applied.clear();
    ASSERT_TRUE(run(QStringLiteral("projects.open"), 7));
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 3);
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("kind")).toString(), QStringLiteral("select"));
    EXPECT_EQ(rec.applied[1]
                  .value(QStringLiteral("items"))
                  .toList()
                  .first()
                  .toMap()
                  .value(QStringLiteral("title"))
                  .toString(),
              QStringLiteral("dev"));
    EXPECT_EQ(rec.applied[2].value(QStringLiteral("kind")).toString(), QStringLiteral("open_project"));
    EXPECT_EQ(rec.applied[2].value(QStringLiteral("name")).toString(), QStringLiteral("dev"));
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

TEST_F(ScriptHostTest, PackagesCacheModulesAndRetainLastGoodOnBrokenModuleEdits)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("bundle"))));
    WRITE(
        user, QStringLiteral("bundle/package.json"),
        R"({"id":"bundle","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau","counter":"counter.luau"}})");
    WRITE(user, QStringLiteral("bundle/init.luau"), R"(
local count=require("counter")
assert(count==require("counter"))
return {on_bell=function() return afterglow.copy(count.next()) end}
)");
    WRITE(user, QStringLiteral("bundle/counter.luau"),
          "local i=0; return {next=function() i+=1; return tostring(i) end}");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("text")), QStringLiteral("1"));
    WRITE(user, QStringLiteral("bundle/counter.luau"), "broken syntax !");
    host->reload();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(rec.applied.isEmpty());
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("text")), QStringLiteral("2"));
    WRITE(user, QStringLiteral("bundle/counter.luau"), "return {next=function() return 'fixed' end}");
    host->reload();
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("text")), QStringLiteral("fixed"));
}
TEST_F(ScriptHostTest, PackageMigrationAndInitializationAreTransactional)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("bundle"))));
    auto manifest = [&](int schema) {
        WRITE(
            user, QStringLiteral("bundle/package.json"),
            QStringLiteral(
                R"({"id":"bundle","version":"1.0.0","api_version":1,"state_version":%1,"entry":"main","modules":{"main":"init.luau"},"config":{"label":"test"}})")
                .arg(schema)
                .toUtf8());
    };
    ASSERT_NO_FATAL_FAILURE(manifest(1));
    WRITE(user, QStringLiteral("bundle/init.luau"), R"(
return {on_load=function(ev)
 assert(ev.package.config.label=="test")
 return afterglow.state_write({count=41},ev.storage.revision)
end,on_bell=function() return afterglow.copy("original") end}
)");
    host->setEnabled(true);
    ScriptState::Snapshot stored;
    ScriptState store(stateDir.path());
    ASSERT_TRUE(store.read(QStringLiteral("bundle"), stored).isEmpty());
    ASSERT_EQ(stored.version, 1);
    ASSERT_NO_FATAL_FAILURE(manifest(2));
    WRITE(user, QStringLiteral("bundle/init.luau"), R"(
return {migrate=function(value,from,to) assert(from==1 and to==2); return {count=value.count+1} end,
on_load=function(ev) error("broken initialization") end}
)");
    host->reload();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(rec.applied.isEmpty());
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("text")), QStringLiteral("original"));
    ASSERT_TRUE(store.read(QStringLiteral("bundle"), stored).isEmpty());
    EXPECT_EQ(stored.version, 1);
    WRITE(user, QStringLiteral("bundle/init.luau"), R"(
return {migrate=function(value,from,to) return {count=value.count+1} end,
on_load=function(ev) assert(ev.storage.value.count==42 and ev.storage.revision==2) end,
on_bell=function() return afterglow.copy("migrated") end}
)");
    host->reload();
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("text")), QStringLiteral("migrated"));
    ASSERT_TRUE(store.read(QStringLiteral("bundle"), stored).isEmpty());
    EXPECT_EQ(stored.version, 2);
    EXPECT_EQ(stored.value.value(QStringLiteral("count")).toInt(), 42);
    host->setEnabled(false);
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("bundle")});
}
TEST_F(ScriptHostTest, PackagesRejectMissingDependenciesAndCycles)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("bundle/vendor/lib"))));
    WRITE(
        user, QStringLiteral("bundle/package.json"),
        R"({"id":"bundle","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"},"dependencies":{"lib":{"path":"vendor/lib","version":"1.0.0"}}})");
    WRITE(user, QStringLiteral("bundle/init.luau"),
          "local lib=require('@lib'); return {on_bell=function() return afterglow.copy(lib.label) end}");
    host->setEnabled(true);
    EXPECT_TRUE(host->scriptIds().isEmpty());
    WRITE(user, QStringLiteral("bundle/vendor/lib/package.json"),
          R"({"id":"lib","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"lib.luau"}})");
    WRITE(user, QStringLiteral("bundle/vendor/lib/lib.luau"), "return {label='dependency'}");
    host->reload();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(rec.applied.isEmpty());
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("text")), QStringLiteral("dependency"));
    WRITE(user, QStringLiteral("bundle/vendor/lib/lib.luau"), "return require('main')");
    // The broken edit keeps the instance that works: this bell is its own.
    rec.applied.clear();
    host->reload();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("text")), QStringLiteral("dependency"));
    // The cycle is found, not a stack overflow that happens to fail the load too.
    bool reported = false;
    for (const auto& entry : host->diagnostics())
        reported |= entry.toMap()[QStringLiteral("error")].toString().contains(QStringLiteral("cycle"));
    EXPECT_TRUE(reported);
}

// In the one chunk of a package, an open block takes the end of its module's
// factory: the parser then fails at the end of the chunk, or in a later
// module. Each module parses alone first, so the real Luau error names the
// module that breaks, with the line of its own file. The messages are those
// of Luau's parser (Ast/src/Parser.cpp): parseElseBody matches the 'end' of
// an if to its 'then' (expectMatchAndConsumeFail, "at line N" when the lines
// differ), and parseChunk reports a token after the last statement with
// expectAndConsumeFail(Eof): "Expected <eof>, got 'end'".
TEST_F(ScriptHostTest, AParseErrorNamesTheModuleThatHasIt)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("parsing"))));
    // alpha sorts first and is not the last module of the chunk.
    WRITE(user, QStringLiteral("parsing/package.json"),
          R"({"id":"parsing","version":"1.0.0","api_version":1,"entry":"main",
        "modules":{"alpha":"alpha.luau","main":"init.luau","zeta":"zeta.luau"}})");
    WRITE(user, QStringLiteral("parsing/init.luau"),
          "local alpha = require('alpha')\nlocal zeta = require('zeta')\nreturn {}");
    WRITE(user, QStringLiteral("parsing/zeta.luau"), "return {}");
    WRITE(user, QStringLiteral("parsing/alpha.luau"), "local x = 1\nif x then\nreturn {}");
    auto error = [&] {
        for (const QVariant& d : host->diagnostics())
            if (QFileInfo(d.toMap().value(QStringLiteral("path")).toString()).dir().dirName()
                == QLatin1String("parsing"))
                return d.toMap().value(QStringLiteral("error")).toString();
        return QString();
    };
    host->setEnabled(true);
    EXPECT_TRUE(host->scriptIds().isEmpty());
    // The eof is on line 3, as the file has no line break at its end.
    EXPECT_EQ(error(), QStringLiteral("alpha.luau:3: Expected 'end' (to close 'then' at line 2), got <eof>"));
    WRITE(user, QStringLiteral("parsing/alpha.luau"), "local M = {}\nreturn M\nend");
    host->reload();
    EXPECT_TRUE(host->scriptIds().isEmpty());
    EXPECT_EQ(error(), QStringLiteral("alpha.luau:3: Expected <eof>, got 'end'"));
    // Fixed, the package loads.
    WRITE(user, QStringLiteral("parsing/alpha.luau"), "local M = {}\nreturn M");
    host->reload();
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("parsing")});
}

TEST_F(ScriptHostTest, NavigatorLaunchesChosenLayoutAndPersistsFavoritesAcrossReload)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-navigator")));
    // A path of this test alone, under no symbolic link: realpath keeps it
    // as it is. It does not exist, and realpath -m takes it as it is.
    const QString root = QFileInfo(files.path()).canonicalFilePath() + QStringLiteral("/navigator-project");
    ASSERT_FALSE(QFileInfo::exists(root));
    WRITE(user, QStringLiteral("project-navigator/config.json"),
          QJsonDocument(QJsonObject{{QStringLiteral("roots"), QJsonArray{root}},
                                    {QStringLiteral("fd"), false},
                                    {QStringLiteral("zoxide"), false}})
              .toJson());
    auto pane = paneState[7];
    pane[QStringLiteral("cwd")] = root;
    paneState[7] = pane;
    applyHook = [root](const QVariantMap& e) -> ScriptHost::EffectResult {
        const auto kind = e.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QStringList{QStringLiteral("dev")}}}, {}};
        if (kind == QLatin1String("select")) {
            const auto title = e.value(QStringLiteral("title")).toString();
            if (title.startsWith(QStringLiteral("Layout for")))
                return {{}, {{QStringLiteral("id"), QStringLiteral("layout-1")}}, {}};
            for (const auto& item : e.value(QStringLiteral("items")).toList())
                if (item.toMap().value(QStringLiteral("title")).toString().contains(root))
                    return {{}, {{QStringLiteral("id"), item.toMap().value(QStringLiteral("id"))}}, {}};
        }
        if (kind == QLatin1String("open_directory"))
            return {
                {},
                {{QStringLiteral("window_id"), 3}, {QStringLiteral("cwd"), root}, {QStringLiteral("reused"), false}},
                {}};
        return {};
    };
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("project-navigator")});
    ASSERT_TRUE(run(QStringLiteral("project-navigator.pick"), 7));
    // The picker waits for a realpath job for the root, then launches and saves the layout.
    ASSERT_TRUE(await([&] {
        ScriptState::Snapshot s;
        return ScriptState(stateDir.path()).read(QStringLiteral("project-navigator"), s).isEmpty()
            && s.value.value(QStringLiteral("templates")).toMap().value(root) == QLatin1String("dev");
    }));
    // Its run ends once the save returns: favorite then finds no busy run.
    pump();
    bool launched = false;
    for (const auto& e : rec.applied)
        if (e.value(QStringLiteral("kind")) == QLatin1String("open_directory")) {
            launched = true;
            EXPECT_EQ(e.value(QStringLiteral("layout")), QStringLiteral("dev"));
        }
    EXPECT_TRUE(launched);
    ASSERT_TRUE(run(QStringLiteral("project-navigator.favorite"), 7));
    // The favorite waits for a realpath job first.
    ASSERT_TRUE(await([&] {
        ScriptState::Snapshot s;
        return ScriptState(stateDir.path()).read(QStringLiteral("project-navigator"), s).isEmpty()
            && s.value.value(QStringLiteral("favorites")).toMap().contains(root);
    }));
    ScriptState::Snapshot stored;
    ScriptState store(stateDir.path());
    ASSERT_TRUE(store.read(QStringLiteral("project-navigator"), stored).isEmpty());
    EXPECT_TRUE(stored.value.value(QStringLiteral("favorites")).toMap().value(root).toBool());
    EXPECT_EQ(stored.value.value(QStringLiteral("templates")).toMap().value(root), QStringLiteral("dev"));
    host->setEnabled(false);
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("project-navigator")});
    ASSERT_FALSE(host->diagnostics().isEmpty());
    EXPECT_EQ(firstDiagnostic().value(QStringLiteral("status")), QStringLiteral("active"));
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

TEST_F(ScriptHostTest, NavigatorParsesBoundedProviderRecords)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("providers"))));
    ASSERT_TRUE(
        QFile::copy(QStringLiteral(AFTERGLOW_EXAMPLE_PACKAGES) + QStringLiteral("/project-navigator/providers.luau"),
                    user.filePath(QStringLiteral("providers/providers.luau"))));
    WRITE(
        user, QStringLiteral("providers/package.json"),
        R"({"id":"providers","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"main.luau","providers":"providers.luau"}})");
    WRITE(user, QStringLiteral("providers/main.luau"), R"(
local p=require("providers")
return {on_bell=function()
 local paths=p.parse("fd","/tmp/with spaces/.git\0/tmp/worktree/.git/\0/truncated","/home/test")
 assert(#paths==2 and paths[1]=="/tmp/with spaces" and paths[2]=="/tmp/worktree")
 local z=p.parse("zoxide","/tmp/one\n/tmp/two\npartial","/home/test")
 assert(#z==2 and z[2]=="/tmp/two")
 local jobs,roots=p.jobs({roots={"~/Projects"},fd=true,zoxide=true,max_depth=100},"/home/test")
 assert(#jobs==2 and roots[1]=="/home/test/Projects" and jobs[1].command[5]=="16")
 return afterglow.copy("parsed")
end}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("text")), QStringLiteral("parsed"));
}
TEST_F(ScriptHostTest, NavigatorMissingProviderAndCancelledPickerRemainUsable)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-navigator")));
    WRITE(user, QStringLiteral("project-navigator/config.json"), R"({"roots":["/tmp"],"fd":true,"zoxide":false})");
    QFile provider(user.filePath(QStringLiteral("project-navigator/providers.luau")));
    ASSERT_TRUE(provider.open(QIODevice::ReadOnly));
    auto source = provider.readAll();
    provider.close();
    ASSERT_TRUE(source.contains("command={\"fd\""));
    source.replace("command={\"fd\"", "command={\"afterglow-nonexistent-fd-test\"");
    WRITE(user, QStringLiteral("project-navigator/providers.luau"), source);
    auto pane = paneState[7];
    pane[QStringLiteral("cwd")] = QStringLiteral("/tmp");
    paneState[7] = pane;
    bool selected = false;
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QStringList{}}}, {}};
        if (e.value(QStringLiteral("kind")) == QLatin1String("select")) {
            selected = true;
            EXPECT_TRUE(e.value(QStringLiteral("title")).toString().contains(QStringLiteral("fd-1 not started")))
                << e.value(QStringLiteral("title")).toString().toStdString();
            EXPECT_FALSE(e.value(QStringLiteral("items")).toList().isEmpty());
            return {QStringLiteral("Dialog canceled"), {}, QStringLiteral("cancelled")};
        }
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("project-navigator.pick"), 7));
    ASSERT_TRUE(await([&] {
        return selected;
    }));
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    ASSERT_TRUE(run(QStringLiteral("project-navigator.favorite"), 7));
    // The favorite waits for a realpath job first.
    ASSERT_TRUE(await([&] {
        ScriptState::Snapshot s;
        return ScriptState(stateDir.path()).read(QStringLiteral("project-navigator"), s).isEmpty()
            && s.value.value(QStringLiteral("favorites")).toMap().contains(QStringLiteral("/tmp"));
    }));
    ScriptState::Snapshot stored;
    ASSERT_TRUE(ScriptState(stateDir.path()).read(QStringLiteral("project-navigator"), stored).isEmpty());
    EXPECT_TRUE(stored.value.value(QStringLiteral("favorites")).toMap().value(QStringLiteral("/tmp")).toBool());
}

TEST_F(ScriptHostTest, NavigatorNamesAProviderThatTimedOut)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-navigator")));
    WRITE(user, QStringLiteral("project-navigator/config.json"), R"({"roots":["/tmp"],"fd":true,"zoxide":false})");
    // A provider that runs past its timeout returns no output at all.
    auto patch = [&](const QString& name, const QByteArray& from, const QByteArray& to) {
        QFile f(user.filePath(QStringLiteral("project-navigator/") + name));
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        auto source = f.readAll();
        f.close();
        ASSERT_TRUE(source.contains(from)) << from.toStdString();
        WRITE(user, QStringLiteral("project-navigator/") + name, source.replace(from, to));
    };
    // An ASSERT in the lambda returns from it only. Unpatched, the provider would run fd over /tmp.
    ASSERT_NO_FATAL_FAILURE(
        patch(QStringLiteral("providers.luau"), R"(command={"fd", )", R"(command={"/bin/sh", "-c", "exec sleep 5", )"));
    ASSERT_NO_FATAL_FAILURE(patch(QStringLiteral("init.luau"), "timeout_ms=5000", "timeout_ms=100"));
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp");
    QString title;
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QStringList{QStringLiteral("dev")}}}, {}};
        if (e.value(QStringLiteral("kind")) == QLatin1String("select")) {
            title = e.value(QStringLiteral("title")).toString();
            return {QStringLiteral("Dialog canceled"), {}, QStringLiteral("cancelled")};
        }
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("project-navigator.pick"), 7));
    ASSERT_TRUE(await([&] {
        return !title.isEmpty();
    }));
    EXPECT_TRUE(title.contains(QStringLiteral("(unavailable: fd-1 timed out)"))) << title.toStdString();
}

TEST_F(ScriptHostTest, PackageReloadAndRemovalRetireJobsTimersWatchesAndUi)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("lifecycle"))));
    WRITE(user, QStringLiteral("lifecycle/package.json"),
          R"({"id":"lifecycle","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"},
        "commands":{"dialog":{"summary":"dialog","palette":"dialog"}}})");
    WRITE(files, QStringLiteral("watched"), "original");
    WRITE(user, QStringLiteral("lifecycle/init.luau"), R"(
local generation
return {
 on_load=function(ev)
  generation=ev.package.config.generation
  return {afterglow.timer("tick",250,250),
   afterglow.watch_file("watch",ev.package.config.watch),
   afterglow.request("job",afterglow.exec("job",{"/bin/sh","-c",'echo $$ > "$1"; exec sleep 60',"probe",ev.package.config.pid})),
   afterglow.status(7,"generation "..generation)}
 end,
 run_command=function(_,ev) return afterglow.request("dialog",afterglow.prompt(ev.pane,"Pending")) end,
 on_timer=function() return afterglow.copy("tick-"..generation) end,
 on_file_changed=function() return afterglow.copy("watch-"..generation) end,
 on_result=function(ev) return afterglow.copy("late-"..generation) end,
}
)");
    auto config = [&](int generation) {
        QJsonObject value{{QStringLiteral("generation"), generation},
                          {QStringLiteral("pid"), files.filePath(QStringLiteral("pid"))},
                          {QStringLiteral("watch"), files.filePath(QStringLiteral("watched"))}};
        WRITE(user, QStringLiteral("lifecycle/config.json"), QJsonDocument(value).toJson());
    };
    auto pid = [&]() {
        QFile file(files.filePath(QStringLiteral("pid")));
        return file.open(QIODevice::ReadOnly) ? file.readAll().trimmed().toLongLong() : 0;
    };
    // A reload sends SIGKILL to the old job before it returns. kill(pid, 0)
    // also answers for a zombie that the QProcess has not reaped yet, so a
    // killed job is gone or a zombie. On a failure the /proc state says why.
    auto stat = [](qint64 pid) {
        QFile file(QStringLiteral("/proc/%1/stat").arg(pid));
        if (!file.open(QIODevice::ReadOnly))
            return QByteArray();
        const auto line = file.readAll();
        // The state follows the name, which can hold spaces and parentheses.
        return line.mid(line.lastIndexOf(')') + 2).trimmed();
    };
    auto killed = [&](qint64 pid) {
        if (::kill(pid_t(pid), 0) == -1 && errno == ESRCH)
            return true;
        const auto state = stat(pid);
        return state.isEmpty() || state.startsWith('Z');
    };
    auto described = [&](qint64 pid) {
        return "pid " + std::to_string(pid) + " /proc state: " + stat(pid).toStdString();
    };
    ASSERT_NO_FATAL_FAILURE(config(0));
    host->setEnabled(true);
    ASSERT_TRUE(await([&] {
        return pid() > 0;
    }));
    qint64 previousPid = pid();
    for (int generation = 1; generation <= 5; ++generation) {
        ASSERT_TRUE(run(QStringLiteral("lifecycle.dialog"), 7));
        auto obsoleteReply = std::move(pendingReply);
        ASSERT_TRUE(bool(obsoleteReply));
        ASSERT_NO_FATAL_FAILURE(config(generation));
        host->reload();
        // One read: the new job truncates the file before it writes its pid,
        // so two reads can see the old pid and then the empty file (0), which
        // also differs from the old pid. await() then ends on a check that is
        // false again when it reads the file once more.
        ASSERT_TRUE(await([&] {
            const auto current = pid();
            return current > 0 && current != previousPid;
        }));
        ASSERT_TRUE(await([&] {
            return killed(previousPid);
        })) << described(previousPid);
        previousPid = pid();
        EXPECT_EQ(cleaned.size(), generation);
        obsoleteReply({{}, {{QStringLiteral("text"), QStringLiteral("obsolete")}}, {}});
        rec.applied.clear();
        WRITE(files, QStringLiteral("watched"), QByteArray::number(generation));
        const auto marker = QStringLiteral("watch-%1").arg(generation);
        ASSERT_TRUE(await([&] {
            return std::any_of(rec.applied.begin(), rec.applied.end(), [&](const auto& e) {
                return e.value(QStringLiteral("text")) == marker;
            });
        }));
        for (const auto& effect : rec.applied) {
            const auto text = effect.value(QStringLiteral("text")).toString();
            EXPECT_TRUE(text == marker || text == QStringLiteral("tick-%1").arg(generation)) << text.toStdString();
        }
        EXPECT_EQ(host->commands().size(), 1);
    }
    ASSERT_TRUE(QDir(user.filePath(QStringLiteral("lifecycle"))).removeRecursively());
    host->reload();
    ASSERT_TRUE(await([&] {
        return killed(previousPid);
    })) << described(previousPid);
    EXPECT_EQ(cleaned.size(), 6);
    EXPECT_TRUE(host->commands().isEmpty());
    EXPECT_TRUE(host->diagnostics().isEmpty());
    rec.applied.clear();
    WRITE(files, QStringLiteral("watched"), "after removal");
    QElapsedTimer quiet;
    quiet.start();
    while (quiet.elapsed() < 600) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    EXPECT_TRUE(rec.applied.isEmpty());
}

TEST_F(ScriptHostTest, AutosaveIsOptInPersistsAndRestoresOnlySelectedProjects)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-autosave")));
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("dev")},
                           {QStringLiteral("active_pane"), 7}}};
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("list_projects"))
            return {{},
                    {{QStringLiteral("names"), QStringList{QStringLiteral("dev"), QStringLiteral("unrelated")}}},
                    {}};
        if (e.value(QStringLiteral("kind")) == QLatin1String("select")) {
            EXPECT_EQ(e.value(QStringLiteral("items")).toList().size(), 1);
            EXPECT_EQ(e.value(QStringLiteral("items")).toList().first().toMap().value(QStringLiteral("title")),
                      QStringLiteral("dev"));
            return {{}, {{QStringLiteral("id"), QStringLiteral("1")}}, {}};
        }
        return {};
    };
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("autosave")}});
    pump(12);
    EXPECT_TRUE(rec.applied.isEmpty());
    ASSERT_TRUE(run(QStringLiteral("project-autosave.enable"), 7));
    pump(12);
    ScriptState::Snapshot value;
    ASSERT_TRUE(ScriptState(stateDir.path()).read(QStringLiteral("project-autosave"), value).isEmpty());
    EXPECT_TRUE(value.value.value(QStringLiteral("enabled")).toMap().value(QStringLiteral("dev")).toBool());
    ASSERT_GE(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.first().value(QStringLiteral("kind")), QStringLiteral("save_project"));
    EXPECT_TRUE(rec.applied.first().value(QStringLiteral("overwrite")).toBool());
    host->setEnabled(false);
    host->setEnabled(true);
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("autosave")}});
    pump(12);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.first().value(QStringLiteral("name")), QStringLiteral("dev"));
    // Duplicate live instances of a named project cannot overwrite each other.
    windows.append(QVariantMap{{QStringLiteral("id"), 2},
                               {QStringLiteral("project"), QStringLiteral("dev")},
                               {QStringLiteral("active_pane"), 9}});
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("autosave")}});
    pump(12);
    EXPECT_TRUE(rec.applied.isEmpty());
    windows.removeLast();
    ASSERT_TRUE(run(QStringLiteral("project-autosave.restore"), 7));
    pump(12);
    ASSERT_FALSE(rec.applied.isEmpty());
    ASSERT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("open_project"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("name")), QStringLiteral("dev"));
    EXPECT_FALSE(rec.applied.last().value(QStringLiteral("new_instance")).toBool());
    ASSERT_TRUE(run(QStringLiteral("project-autosave.disable"), 7));
    pump(12);
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("autosave")}});
    pump(12);
    EXPECT_TRUE(rec.applied.isEmpty());
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

// The texts of a dock's first line, separators and spacers left out.
static QStringList dockTexts(const QVariantMap& dock)
{
    QStringList texts;
    for (const QVariant& value : dock.value(QStringLiteral("lines")).toList().value(0).toList()) {
        const QString text = value.toMap().value(QStringLiteral("text")).toString().trimmed();
        if (!text.isEmpty() && text != QString(QChar(0xE0B0)) && text != QString(QChar(0xE0B2)))
            texts << text;
    }
    return texts;
}

TEST_F(ScriptHostTest, TabLineDrawsATabLineAndPersistsToggle)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"segments":["cwd","command","exit"]})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp/repository");
    paneState[7][QStringLiteral("context")] = QStringLiteral("");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("dev")},
                           {QStringLiteral("active_pane"), 7}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("fish")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}},
            QVariantMap{{QStringLiteral("id"), 11},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 1},
                        {QStringLiteral("title"), QStringLiteral("vim")},
                        {QStringLiteral("active"), false},
                        {QStringLiteral("active_pane"), 8}}};
    // As the timer calls it: its instance only, which the dock names.
    auto tick = [&] {
        host->dispatchTo(rec.owners.value(0), QStringLiteral("on_timer"), 0,
                         {{QStringLiteral("name"), QStringLiteral("refresh")}});
        pump();
    };
    host->setEnabled(true);
    pump();
    ASSERT_EQ(rec.owners.size(), 1);
    tick();
    ASSERT_EQ(rec.applied.size(), 1);
    const QVariantMap dock = rec.applied.last();
    EXPECT_EQ(dock.value(QStringLiteral("kind")), QStringLiteral("dock"));
    EXPECT_EQ(dock.value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(dock.value(QStringLiteral("edge")), QStringLiteral("top"));
    EXPECT_TRUE(dock.value(QStringLiteral("tab_bar")).toBool());
    EXPECT_EQ(dockTexts(dock),
              (QStringList{QStringLiteral("dev"), QStringLiteral("1 fish"), QStringLiteral("2 vim"),
                           QStringLiteral("+"), QStringLiteral("repository")}));
    QStringList items;
    for (const QVariant& run : dock.value(QStringLiteral("lines")).toList().value(0).toList())
        if (run.toMap().contains(QStringLiteral("item")))
            items << run.toMap().value(QStringLiteral("item")).toString();
    EXPECT_EQ(items, (QStringList{QStringLiteral("tab:10"), QStringLiteral("tab:11"), QStringLiteral("new")}));
    // An unchanged line is not sent again.
    tick();
    EXPECT_EQ(rec.applied.size(), 1);
    host->dispatch(QStringLiteral("on_command_finished"), 7, {{QStringLiteral("exit_code"), 2}});
    pump();
    EXPECT_EQ(dockTexts(rec.applied.last()),
              (QStringList{QStringLiteral("dev"), QStringLiteral("1 fish"), QStringLiteral("2 vim"),
                           QStringLiteral("+"), QStringLiteral("repository"), QStringLiteral("exit 2")}));
    // A click on a tab goes to it.
    const QString owner = rec.owners.last();
    host->dispatchTo(owner, QStringLiteral("on_dock_click"), 7,
                     {{QStringLiteral("dock"), QStringLiteral("tabline")},
                      {QStringLiteral("item"), QStringLiteral("tab:11")},
                      {QStringLiteral("button"), QStringLiteral("left")},
                      {QStringLiteral("window"), 1}});
    pump();
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("focus"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("pane")).toUInt(), 8u);
    // Off, the window gets its tab bar back, and the choice survives a restart.
    ASSERT_TRUE(run(QStringLiteral("tab-line.toggle"), 7));
    pump();
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("undock"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("id")), QStringLiteral("tabline"));
    // Cleared before the restart: on_load draws a line that is on at once.
    // The new instance applies no owned effect, so the test cannot learn its
    // owner: dispatch calls on_timer in every script that has it, here this one.
    host->setEnabled(false);
    rec.applied.clear();
    host->setEnabled(true);
    pump();
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("refresh")}});
    pump();
    EXPECT_TRUE(rec.applied.isEmpty()) << rec.applied.value(0).value(QStringLiteral("kind")).toString().toStdString();
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

TEST_F(ScriptHostTest, TabLineActsLikeATabBarAndFollowsItsDock)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"segments":["cwd"]})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp/repository");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 200}}};
    auto setTabs = [&](int count) {
        tabs.clear();
        for (int i = 0; i < count; ++i)
            tabs.append(QVariantMap{{QStringLiteral("id"), 10 + i},
                                    {QStringLiteral("window"), 1},
                                    {QStringLiteral("index"), i},
                                    {QStringLiteral("title"), QStringLiteral("t%1").arg(i)},
                                    {QStringLiteral("active"), i == 0},
                                    {QStringLiteral("active_pane"), i == 0 ? 7 : (i == 1 ? 8 : 100 + i)}});
    };
    setTabs(2);
    host->setEnabled(true);
    pump();
    ASSERT_EQ(rec.applied.size(), 1);
    const QString owner = rec.owners.last();
    auto event = [&](const char* handler, QVariantMap ev) {
        ev.insert(QStringLiteral("dock"), QStringLiteral("tabline"));
        ev.insert(QStringLiteral("window"), 1);
        rec.applied.clear();
        host->dispatchTo(owner, QString::fromLatin1(handler), 7, ev);
        pump();
    };
    auto runOf = [](const QVariantMap& dock, const QString& item) {
        for (const QVariant& run : dock.value(QStringLiteral("lines")).toList().value(0).toList())
            if (run.toMap().value(QStringLiteral("item")) == item)
                return run.toMap();
        return QVariantMap{};
    };
    // A tab under the pointer shows in the hover colors, at once.
    event("on_dock_hover", {{QStringLiteral("item"), QStringLiteral("tab:11")}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(runOf(rec.applied.last(), QStringLiteral("tab:11")).value(QStringLiteral("bg")).toInt(), 7);
    EXPECT_EQ(runOf(rec.applied.last(), QStringLiteral("tab:10")).value(QStringLiteral("bg")).toInt(), 4);
    // The current tab keeps its colors under the pointer.
    event("on_dock_hover", {{QStringLiteral("item"), QStringLiteral("tab:10")}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(runOf(rec.applied.last(), QStringLiteral("tab:10")).value(QStringLiteral("bg")).toInt(), 4);
    EXPECT_EQ(runOf(rec.applied.last(), QStringLiteral("tab:11")).value(QStringLiteral("bg")).toInt(), 8);
    event("on_dock_hover", {{QStringLiteral("item"), QStringLiteral("new")}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(runOf(rec.applied.last(), QStringLiteral("new")).value(QStringLiteral("bg")).toInt(), 7);
    // Off the items, the line draws with the draw timer, not at once.
    event("on_dock_hover", {});
    EXPECT_TRUE(rec.applied.isEmpty());
    await(
        [&] {
            return !rec.applied.isEmpty();
        },
        1000);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(runOf(rec.applied.last(), QStringLiteral("new")).value(QStringLiteral("bg")).toInt(), 8);
    // Another area of the script is not the line.
    rec.applied.clear();
    host->dispatchTo(owner, QStringLiteral("on_dock_hover"), 7,
                     {{QStringLiteral("dock"), QStringLiteral("other")},
                      {QStringLiteral("window"), 1},
                      {QStringLiteral("item"), QStringLiteral("tab:11")}});
    pump();
    EXPECT_TRUE(rec.applied.isEmpty());
    // The buttons of a tab bar.
    event("on_dock_click",
          {{QStringLiteral("item"), QStringLiteral("tab:11")}, {QStringLiteral("button"), QStringLiteral("middle")}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("action"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("name")), QStringLiteral("close_tab"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("pane")).toUInt(), 8u);
    event("on_dock_click",
          {{QStringLiteral("item"), QStringLiteral("tab:11")}, {QStringLiteral("button"), QStringLiteral("right")}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("tab_menu"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("pane")).toUInt(), 8u);
    event("on_dock_click",
          {{QStringLiteral("item"), QStringLiteral("new")}, {QStringLiteral("button"), QStringLiteral("left")}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("new_tab"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("pane")).toUInt(), 7u);
    // The wheel moves through the tabs and stops at the ends.
    event("on_dock_wheel", {{QStringLiteral("direction"), QStringLiteral("down")}, {QStringLiteral("steps"), 3}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("focus"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("pane")).toUInt(), 8u);
    event("on_dock_wheel", {{QStringLiteral("direction"), QStringLiteral("up")}, {QStringLiteral("steps"), 1}});
    EXPECT_TRUE(rec.applied.isEmpty());
    // The line lays its tabs out for the cells that its dock has.
    setTabs(20);
    event("on_dock_layout",
          {{QStringLiteral("shown"), true}, {QStringLiteral("cols"), 200}, {QStringLiteral("rows"), 1}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_TRUE(dockTexts(rec.applied.last()).contains(QStringLiteral("20 t19")));
    // The text is ASCII and Powerline separators, one cell for each character.
    auto cellsOf = [](const QVariantMap& dock) {
        qsizetype cells = 0;
        for (const QVariant& run : dock.value(QStringLiteral("lines")).toList().value(0).toList())
            cells += run.toMap().value(QStringLiteral("text")).toString().size();
        return cells;
    };
    auto hidden = [](const QStringList& texts) {
        return std::any_of(texts.begin(), texts.end(), [](const QString& t) {
            return t.size() > 1 && t.startsWith(QLatin1Char('+'));
        });
    };
    event("on_dock_layout",
          {{QStringLiteral("shown"), true}, {QStringLiteral("cols"), 40}, {QStringLiteral("rows"), 1}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_LE(cellsOf(rec.applied.last()), 40);
    QStringList texts = dockTexts(rec.applied.last());
    EXPECT_FALSE(texts.contains(QStringLiteral("20 t19")));
    EXPECT_TRUE(texts.contains(QStringLiteral("1 t0")));
    EXPECT_TRUE(hidden(texts)) << texts.join(QLatin1Char('|')).toStdString();
    // "+N" takes the hover colors too.
    QString more;
    for (const QVariant& run : rec.applied.last().value(QStringLiteral("lines")).toList().value(0).toList())
        if (run.toMap().value(QStringLiteral("item")).toString().startsWith(QStringLiteral("more:")))
            more = run.toMap().value(QStringLiteral("item")).toString();
    ASSERT_FALSE(more.isEmpty());
    event("on_dock_hover", {{QStringLiteral("item"), more}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(runOf(rec.applied.last(), more).value(QStringLiteral("bg")).toInt(), 7);
    event("on_dock_hover", {{QStringLiteral("item"), QStringLiteral("tab:10")}});
    // A line that just fits shows every tab, and one cell less does not.
    int need = 4 + 13; // "+" and "repository", each with the separator before it
    for (int i = 0; i < 20; ++i)
        need += QStringLiteral("%1 t%2").arg(i + 1).arg(i).size() + 3;
    event("on_dock_layout",
          {{QStringLiteral("shown"), true}, {QStringLiteral("cols"), need}, {QStringLiteral("rows"), 1}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(cellsOf(rec.applied.last()), need);
    texts = dockTexts(rec.applied.last());
    EXPECT_TRUE(texts.contains(QStringLiteral("20 t19")));
    EXPECT_FALSE(hidden(texts)) << texts.join(QLatin1Char('|')).toStdString();
    event("on_dock_layout",
          {{QStringLiteral("shown"), true}, {QStringLiteral("cols"), need - 1}, {QStringLiteral("rows"), 1}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_LE(cellsOf(rec.applied.last()), need - 1);
    EXPECT_TRUE(hidden(dockTexts(rec.applied.last())));
    // An area that does not show: the line is for the window's width again.
    event("on_dock_layout",
          {{QStringLiteral("shown"), false}, {QStringLiteral("cols"), 0}, {QStringLiteral("rows"), 0}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_TRUE(dockTexts(rec.applied.last()).contains(QStringLiteral("20 t19")));
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

namespace {
// The tab line over three tabs of window 1, and one tab of window 2. The
// second tab is dragged: its pane, 8, is not the focused pane that the
// events come through, 7.
class TabLineDrag : public ScriptHostTest
{
protected:
    void SetUp() override
    {
        // An ASSERT in a helper returns from the helper only: stop here, and
        // gtest skips the test body.
        ScriptHostTest::SetUp();
        if (HasFatalFailure())
            return;
        installPackage(QStringLiteral("tab-line"));
        if (HasFatalFailure())
            return;
        WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"segments":["cwd"]})");
        if (HasFatalFailure())
            return;
        windows = {QVariantMap{{QStringLiteral("id"), 1},
                               {QStringLiteral("project"), QStringLiteral("")},
                               {QStringLiteral("active_pane"), 7},
                               {QStringLiteral("active_tab"), 10},
                               {QStringLiteral("cols"), 200}},
                   QVariantMap{{QStringLiteral("id"), 2},
                               {QStringLiteral("project"), QStringLiteral("")},
                               {QStringLiteral("active_pane"), 9},
                               {QStringLiteral("active_tab"), 20},
                               {QStringLiteral("cols"), 200}}};
        tabs = {QVariantMap{{QStringLiteral("id"), 10},
                            {QStringLiteral("window"), 1},
                            {QStringLiteral("index"), 0},
                            {QStringLiteral("title"), QStringLiteral("a")},
                            {QStringLiteral("active"), true},
                            {QStringLiteral("active_pane"), 7}},
                QVariantMap{{QStringLiteral("id"), 11},
                            {QStringLiteral("window"), 1},
                            {QStringLiteral("index"), 1},
                            {QStringLiteral("title"), QStringLiteral("b")},
                            {QStringLiteral("active"), false},
                            {QStringLiteral("active_pane"), 8}},
                QVariantMap{{QStringLiteral("id"), 12},
                            {QStringLiteral("window"), 1},
                            {QStringLiteral("index"), 2},
                            {QStringLiteral("title"), QStringLiteral("c")},
                            {QStringLiteral("active"), false},
                            {QStringLiteral("active_pane"), 100}},
                QVariantMap{{QStringLiteral("id"), 20},
                            {QStringLiteral("window"), 2},
                            {QStringLiteral("index"), 0},
                            {QStringLiteral("title"), QStringLiteral("d")},
                            {QStringLiteral("active"), true},
                            {QStringLiteral("active_pane"), 9}}};
        host->setEnabled(true);
        pump();
        // A line for each window.
        ASSERT_EQ(rec.applied.size(), 2);
        owner = rec.owners.last();
    }
    // Tab @p id is at @p index now, as the line's next state says.
    void place(int id, int index)
    {
        for (QVariant& tab : tabs) {
            QVariantMap map = tab.toMap();
            if (map.value(QStringLiteral("id")).toInt() == id) {
                map.insert(QStringLiteral("index"), index);
                tab = map;
            }
        }
    }
    // A drag event of @p item, as the window sends it: moves count toward
    // the callback limit.
    void drag(const char* item, const char* phase, const char* over)
    {
        QVariantMap ev{{QStringLiteral("dock"), QStringLiteral("tabline")},
                       {QStringLiteral("window"), 1},
                       {QStringLiteral("scope"), QStringLiteral("window")},
                       {QStringLiteral("item"), QString::fromLatin1(item)},
                       {QStringLiteral("phase"), QString::fromLatin1(phase)},
                       {QStringLiteral("col"), 3},
                       {QStringLiteral("row"), 0}};
        if (over)
            ev.insert(QStringLiteral("over"), QString::fromLatin1(over));
        rec.applied.clear();
        host->dispatchTo(owner, QStringLiteral("on_dock_drag"), 7, ev, QByteArray(phase) == "move");
        pump();
    }
    bool moved(quint32 pane, int index) const
    {
        return rec.applied.size() == 1 && rec.applied[0].value(QStringLiteral("kind")) == QLatin1String("move_tab")
            && rec.applied[0].value(QStringLiteral("pane")).toUInt() == pane
            && rec.applied[0].value(QStringLiteral("index")).toInt() == index;
    }
    void TearDown() override
    {
        for (const auto& result : rec.results)
            EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
    }
    QString owner;
};
} // namespace

TEST_F(TabLineDrag, ATabTakesThePlaceOfTheTabUnderThePointer)
{
    // Over its own cells, the tab stays.
    drag("tab:11", "start", "tab:11");
    EXPECT_TRUE(rec.applied.isEmpty());
    // Onto the third tab: it takes that tab's place, through its own pane.
    drag("tab:11", "move", "tab:12");
    EXPECT_TRUE(moved(8, 2));
    // The line that shows the move is not there yet: more moves over the
    // same cells do not move the tab back.
    place(11, 2);
    place(12, 1);
    drag("tab:11", "move", "tab:12");
    EXPECT_TRUE(rec.applied.isEmpty());
    // Off the items, then onto that tab again: a new item, at the place
    // that the tab has now.
    drag("tab:11", "move", nullptr);
    EXPECT_TRUE(rec.applied.isEmpty());
    drag("tab:11", "move", "tab:12");
    EXPECT_TRUE(moved(8, 1));
    place(11, 1);
    place(12, 2);
    // The "+" button is no tab.
    drag("tab:11", "move", "new");
    EXPECT_TRUE(rec.applied.isEmpty());
    drag("tab:11", "end", "new");
    EXPECT_TRUE(rec.applied.isEmpty());
    // A drag of the "+" button, or of "+N", moves nothing.
    drag("new", "start", "new");
    drag("new", "move", "tab:10");
    EXPECT_TRUE(rec.applied.isEmpty());
    drag("new", "end", "tab:10");
    EXPECT_TRUE(rec.applied.isEmpty());
    drag("more:12", "start", "more:12");
    drag("more:12", "end", "tab:10");
    EXPECT_TRUE(rec.applied.isEmpty());
}

TEST_F(TabLineDrag, TheEndMovesATabThatTheLastMoveDidNotAndACancelMovesNone)
{
    // No move reached the script (moves count toward the callback limit):
    // the end, over another tab, moves the tab.
    drag("tab:11", "start", "tab:11");
    drag("tab:11", "end", "tab:12");
    EXPECT_TRUE(moved(8, 2));
    place(11, 2);
    place(12, 1);
    // An end over the tab that the last move went to does not move it again.
    drag("tab:11", "start", "tab:11");
    drag("tab:11", "move", "tab:10");
    EXPECT_TRUE(moved(8, 0));
    place(11, 0);
    place(10, 1);
    place(12, 2);
    drag("tab:11", "end", "tab:10");
    EXPECT_TRUE(rec.applied.isEmpty());
    // A cancel moves nothing, also over another tab.
    drag("tab:11", "start", "tab:11");
    drag("tab:11", "cancel", "tab:12");
    EXPECT_TRUE(rec.applied.isEmpty());
}

TEST_F(TabLineDrag, ATabMovesOntoAHiddenTabButNotIntoAnotherWindow)
{
    // "+N" stands for the nearest hidden tab: the dragged tab takes its place.
    // The second tab is current, and the line narrows until it shows that
    // tab alone, with a "+1" on each side.
    for (QVariant& tab : tabs) {
        QVariantMap map = tab.toMap();
        if (map.value(QStringLiteral("window")).toInt() == 1) {
            map.insert(QStringLiteral("active"), map.value(QStringLiteral("id")).toInt() == 11);
            tab = map;
        }
    }
    windows[0] = QVariantMap{{QStringLiteral("id"), 1},
                             {QStringLiteral("project"), QStringLiteral("")},
                             {QStringLiteral("active_pane"), 8},
                             {QStringLiteral("active_tab"), 11},
                             {QStringLiteral("cols"), 200}};
    QStringList items;
    for (int cols = 40; cols >= 16 && !items.contains(QStringLiteral("more:12")); --cols) {
        rec.applied.clear();
        host->dispatchTo(owner, QStringLiteral("on_dock_layout"), 7,
                         {{QStringLiteral("dock"), QStringLiteral("tabline")},
                          {QStringLiteral("window"), 1},
                          {QStringLiteral("shown"), true},
                          {QStringLiteral("cols"), cols}});
        pump();
        items.clear();
        for (const QVariant& run : rec.applied.value(0).value(QStringLiteral("lines")).toList().value(0).toList())
            if (run.toMap().contains(QStringLiteral("item")))
                items << run.toMap().value(QStringLiteral("item")).toString();
    }
    ASSERT_EQ(items,
              (QStringList{QStringLiteral("more:10"), QStringLiteral("tab:11"), QStringLiteral("more:12"),
                           QStringLiteral("new")}));
    drag("tab:11", "start", "tab:11");
    drag("tab:11", "move", "more:12");
    EXPECT_TRUE(moved(8, 2));
    place(11, 2);
    place(12, 1);
    // A tab moves only in its own window, also at the end of a drag.
    drag("tab:11", "end", "tab:20");
    EXPECT_TRUE(rec.applied.isEmpty());
    drag("tab:11", "start", "tab:11");
    drag("tab:11", "move", "tab:20");
    EXPECT_TRUE(rec.applied.isEmpty());
}

TEST_F(ScriptHostTest, TabLinePacesTheLinesThatThePointerDraws)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"segments":["cwd"]})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp/repository");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 200}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("a")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}},
            QVariantMap{{QStringLiteral("id"), 11},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 1},
                        {QStringLiteral("title"), QStringLiteral("b")},
                        {QStringLiteral("active"), false},
                        {QStringLiteral("active_pane"), 8}},
            QVariantMap{{QStringLiteral("id"), 12},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 2},
                        {QStringLiteral("title"), QStringLiteral("c")},
                        {QStringLiteral("active"), false},
                        {QStringLiteral("active_pane"), 9}}};
    // The package's refresh timer starts with on_load: from here, its first
    // call is a second away.
    QElapsedTimer loaded;
    loaded.start();
    host->setEnabled(true);
    pump();
    ASSERT_EQ(rec.applied.size(), 1);
    const QString owner = rec.owners.last();
    rec.applied.clear();
    // A sweep back and forth over two tabs, faster than a hand moves: 25
    // lines go out at once in a refresh second, and the rest wait for the
    // draw timer, which calls every 250 ms.
    for (int i = 0; i < 40; ++i) {
        host->dispatchTo(owner, QStringLiteral("on_dock_hover"), 7,
                         {{QStringLiteral("dock"), QStringLiteral("tabline")},
                          {QStringLiteral("window"), 1},
                          {QStringLiteral("item"), i % 2 ? QStringLiteral("tab:12") : QStringLiteral("tab:11")}});
        pump();
    }
    const qint64 swept = loaded.elapsed();
    EXPECT_GE(rec.applied.size(), 25);
    // Each refresh second sends 25 at most, and the refresh timer can start
    // the next one 5% early. The draw timer calls every 250 ms. A slow run
    // has more of both: the bound follows the time that the sweep took.
    const qint64 seconds = 1 + swept / 950, draws = 1 + swept / 250;
    EXPECT_LE(rec.applied.size(), 25 * seconds + draws) << swept << " ms";
    EXPECT_FALSE(host->isDisabled(QStringLiteral("tab-line")));
    // The timer draws the last hover.
    auto hoveredLast = [&] {
        if (rec.applied.isEmpty())
            return false;
        for (const QVariant& run : rec.applied.last().value(QStringLiteral("lines")).toList().value(0).toList())
            if (run.toMap().value(QStringLiteral("item")) == QLatin1String("tab:12"))
                return run.toMap().value(QStringLiteral("bg")).toInt() == 7;
        return false;
    };
    await(hoveredLast, 1000);
    EXPECT_TRUE(hoveredLast());
    // The next refresh second draws at once again.
    host->dispatchTo(owner, QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("refresh")}});
    pump();
    rec.applied.clear();
    host->dispatchTo(owner, QStringLiteral("on_dock_hover"), 7,
                     {{QStringLiteral("dock"), QStringLiteral("tabline")},
                      {QStringLiteral("window"), 1},
                      {QStringLiteral("item"), QStringLiteral("tab:11")}});
    pump();
    EXPECT_EQ(rec.applied.size(), 1);
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

TEST_F(ScriptHostTest, TabLineParsesGitAndBoundsConfigurableSegments)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/init.luau"), R"(
local s=require("segments")
local function texts(runs)
 local out={}
 for _,run in ipairs(runs) do
  local text=run.text and string.match(run.text,"^%s*(.-)%s*$") or ""
  if text~="" and text~="\u{e0b0}" and text~="\u{e0b2}" then table.insert(out,text) end
 end
 return table.concat(out,"|")
end
return {run_command=function() end,on_load=function()
 assert(s.git("main\n"," M file.cpp\n")=="main *")
 assert(s.git("feature\n","")=="feature")
 assert(s.git("a1b2c3d\n")=="a1b2c3d")
 assert(s.git("",nil)=="")
 local values=s.values({cwd="/tmp/project/",command="",context="remote"},"main",1)
 assert(values.cwd=="project" and values.exit=="exit 1" and values.context=="remote")
 local window={id=1,project=""}
 local tabs={{id=3,index=0,title="",active=true}}
 local runs=s.line(window,tabs,values,{segments={"context","cwd","unknown","exit"},powerline=false})
 assert(texts(runs)=="1 shell|+|remote|project|exit 1", texts(runs))
 for _,run in ipairs(runs) do assert(run.text~="\u{e0b0}") end
 -- A line that just fits shows every tab, with and without powerline, with
 -- and without a project and components. One cell less hides a tab.
 local function cells(line)
  local n=0
  for _,run in ipairs(line) do n+=utf8.len(run.text or "") end
  return n
 end
 local three={{id=5,index=0,title="a",active=true},{id=6,index=1,title="b",active=false},{id=7,index=2,title="c",active=false}}
 for _,powerline in ipairs({true,false}) do
  for _,case in ipairs({{project="",values={cwd=""}},{project="dev",values={cwd="here",exit="ok"}}}) do
   local config={powerline=powerline,segments={"cwd","exit"}}
   local full=s.line({id=1,project=case.project},three,case.values,config)
   local width=cells(full)
   local fit=s.line({id=1,project=case.project},three,case.values,config,width)
   assert(string.find(texts(fit),"3 c",1,true) and not string.find(texts(fit),"%+%d"),texts(fit))
   assert(cells(fit)==width,cells(fit).." "..width)
   local short=s.line({id=1,project=case.project},three,case.values,config,width-1)
   assert(string.find(texts(short),"%+%d") and cells(short)<=width-1,texts(short))
  end
 end
 -- Long titles are cut, and only eight component names are read.
 local long={{id=4,index=0,title=string.rep("y",1000),active=false}}
 local names={}
 for i=1,8 do names[i]="cwd" end
 names[9]="exit"
 local bounded=s.line(window,long,s.values({cwd="/"..string.rep("x",1000),command=""},"",2),{segments=names,tab_max_length=10})
 for _,run in ipairs(bounded) do
  assert(#(run.text or "")<=70)
  assert(not run.text or not string.find(run.text,"exit"))
 end
 -- Past 48 tabs, the line shows the current tab and its neighbors, in at most 128 runs.
 local many={}
 for i=1,100 do many[i]={id=i,index=i-1,title="t",active=i==100} end
 local wide=s.line(window,many,values,{})
 assert(#wide<=128,#wide)
 local clickable=0
 for _,run in ipairs(wide) do if run.item then clickable+=1 end end
 assert(clickable==50,clickable) -- 48 tabs, the "+52" before them and the new tab button
 assert(string.find(texts(wide),"^%+52|53 t|"),texts(wide))
 -- A block that sets one color keeps the default of the other.
 local colored=s.line(window,tabs,values,{colors={active={bg=2}}})
 local found=false
 for _,run in ipairs(colored) do
  if run.item=="tab:3" then found=true;assert(run.fg==0 and run.bg==2) end
 end
 assert(found)
 return afterglow.copy("segments passed")
end}
)");
    host->setEnabled(true);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.first().value(QStringLiteral("text")), QStringLiteral("segments passed"));
}

TEST_F(ScriptHostTest, TabLineSendsADroppedLineAgain)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"segments":["cwd","exit"]})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp/repository");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("active_pane"), 7}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("fish")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};
    QString refusal = QStringLiteral("rate_limited");
    applyHook = [&](const QVariantMap& e) {
        ScriptHost::EffectResult result;
        if (e.value(QStringLiteral("kind")) == QLatin1String("dock") && !refusal.isEmpty())
            result = {QStringLiteral("too many docks: a script has at most 8 in a window, and a window at most 32"),
                      {},
                      refusal};
        refusal.clear();
        return result;
    };
    // As the timer calls it: its instance only, which the dock names.
    auto tick = [&] {
        host->dispatchTo(rec.owners.value(0), QStringLiteral("on_timer"), 0,
                         {{QStringLiteral("name"), QStringLiteral("refresh")}});
        pump();
    };
    host->setEnabled(true);
    pump();
    ASSERT_EQ(rec.applied.size(), 1);
    // Afterglow dropped the line, so the next refresh sends it again, once.
    tick();
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(dockTexts(rec.applied.last()),
              (QStringList{QStringLiteral("1 fish"), QStringLiteral("+"), QStringLiteral("repository")}));
    tick();
    EXPECT_EQ(rec.applied.size(), 2);
    // A line refused as invalid goes out again only when it changes.
    refusal = QStringLiteral("invalid_effect");
    host->dispatch(QStringLiteral("on_command_finished"), 7, {{QStringLiteral("exit_code"), 2}});
    pump();
    ASSERT_EQ(rec.applied.size(), 3);
    tick();
    tick();
    EXPECT_EQ(rec.applied.size(), 3);
    host->dispatch(QStringLiteral("on_command_finished"), 7, {{QStringLiteral("exit_code"), 0}});
    tick();
    ASSERT_EQ(rec.applied.size(), 4);
    EXPECT_EQ(dockTexts(rec.applied.last()),
              (QStringList{QStringLiteral("1 fish"), QStringLiteral("+"), QStringLiteral("repository"),
                           QStringLiteral("ok")}));
}

TEST_F(ScriptHostTest, TabLineSendsALineAgainWhenItsResultIsLost)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"segments":["cwd"]})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp/repository");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("active_pane"), 7}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("fish")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};
    bool lose = true;
    applyHook = [&](const QVariantMap& e) {
        ScriptHost::EffectResult result;
        result.deferred = e.value(QStringLiteral("kind")) == QLatin1String("dock") && lose; // and never completed
        lose = false;
        return result;
    };
    // As the timer calls it: its instance only, which the dock names.
    auto tick = [&] {
        host->dispatchTo(rec.owners.value(0), QStringLiteral("on_timer"), 0,
                         {{QStringLiteral("name"), QStringLiteral("refresh")}});
        pump();
    };
    host->setEnabled(true);
    pump();
    ASSERT_EQ(rec.applied.size(), 1);
    // One line at a time: the first still waits for its result.
    tick();
    EXPECT_EQ(rec.applied.size(), 1);
    tick();
    ASSERT_EQ(rec.applied.size(), 2);
    tick();
    EXPECT_EQ(rec.applied.size(), 2);
}

TEST_F(ScriptHostTest, TabLineCoalescesEventRedraws)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"segments":["cwd"]})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp/repository");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("active_pane"), 7}}};
    auto title = [&](const QString& text) {
        tabs = {QVariantMap{{QStringLiteral("id"), 10},
                            {QStringLiteral("window"), 1},
                            {QStringLiteral("index"), 0},
                            {QStringLiteral("title"), text},
                            {QStringLiteral("active"), true},
                            {QStringLiteral("active_pane"), 7}}};
    };
    title(QStringLiteral("fish"));
    host->setEnabled(true);
    pump();
    ASSERT_EQ(rec.applied.size(), 1);
    for (int i = 0; i < 10; ++i) {
        title(QStringLiteral("t%1").arg(i));
        host->dispatch(QStringLiteral("on_title"), 7, {});
    }
    pump();
    // The first change draws at once. The draw timer sends the last one.
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(dockTexts(rec.applied.last()).value(0), QStringLiteral("1 t0"));
    await(
        [&] {
            return rec.applied.size() > 2;
        },
        2000);
    ASSERT_EQ(rec.applied.size(), 3);
    EXPECT_EQ(dockTexts(rec.applied.last()).value(0), QStringLiteral("1 t9"));
    // With nothing left to draw, the timer stops itself.
    await(
        [] {
            return false;
        },
        700);
    EXPECT_EQ(rec.applied.size(), 3);
    ASSERT_FALSE(rec.results.isEmpty());
    EXPECT_EQ(rec.results.last().first.value(QStringLiteral("kind")), QStringLiteral("cancel"));
    EXPECT_EQ(rec.results.last().first.value(QStringLiteral("name")), QStringLiteral("draw"));
}

TEST_F(ScriptHostTest, TabLineShowsTheTabsAroundTheCurrentTab)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"segments":["cwd"]})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp/repository");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 80}}};
    tabs.clear();
    for (int i = 0; i < 100; ++i) {
        tabs.append(QVariantMap{{QStringLiteral("id"), i == 50 ? 10 : 1000 + i},
                                {QStringLiteral("window"), 1},
                                {QStringLiteral("index"), i},
                                {QStringLiteral("title"), QStringLiteral("t%1").arg(i)},
                                {QStringLiteral("active"), i == 50},
                                {QStringLiteral("active_pane"), i == 50 ? 7 : 0}});
    }
    host->setEnabled(true);
    ASSERT_EQ(rec.applied.size(), 1);
    const QVariantList runs = rec.applied.last().value(QStringLiteral("lines")).toList().value(0).toList();
    EXPECT_LE(runs.size(), 128);
    // The text is ASCII and Powerline separators, one cell for each character.
    qsizetype cells = 0;
    for (const QVariant& run : runs)
        cells += run.toMap().value(QStringLiteral("text")).toString().size();
    EXPECT_LE(cells, 80);
    const QStringList texts = dockTexts(rec.applied.last());
    ASSERT_GE(texts.size(), 5);
    EXPECT_TRUE(texts.contains(QStringLiteral("51 t50")));
    EXPECT_EQ(texts.last(), QStringLiteral("repository"));
    EXPECT_EQ(texts.at(texts.size() - 2), QStringLiteral("+"));
    const QString before = texts.first(), after = texts.at(texts.size() - 3);
    ASSERT_TRUE(before.startsWith(QLatin1Char('+')) && after.startsWith(QLatin1Char('+')))
        << texts.join(QLatin1Char('|')).toStdString();
    EXPECT_EQ(before.mid(1).toInt() + after.mid(1).toInt() + texts.size() - 4, 100);
    // "+N" goes to the nearest hidden tab, before and after the shown ones.
    QStringList items;
    for (const QVariant& run : runs) {
        if (run.toMap().contains(QStringLiteral("item")))
            items << run.toMap().value(QStringLiteral("item")).toString();
    }
    ASSERT_GE(items.size(), 3);
    EXPECT_EQ(items.first(), QStringLiteral("more:%1").arg(1000 + before.mid(1).toInt() - 1));
    EXPECT_EQ(items.at(items.size() - 2), QStringLiteral("more:%1").arg(1000 + 100 - after.mid(1).toInt()));
    EXPECT_EQ(items.last(), QStringLiteral("new"));
}

TEST_F(ScriptHostTest, TabLineLeavesAOneTabWindowWithSingleTabOff)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":false,"single_tab":false,"segments":["cwd"]})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp/repository");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("active_pane"), 7}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("fish")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};
    // The instance applies no owned effect before the first tick, so the test
    // cannot learn its owner: dispatch calls on_timer in every script that has
    // it, here this one.
    auto tick = [&] {
        host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("refresh")}});
        pump();
    };
    host->setEnabled(true);
    pump();
    EXPECT_TRUE(rec.applied.isEmpty());
    tabs.append(QVariantMap{{QStringLiteral("id"), 11},
                            {QStringLiteral("window"), 1},
                            {QStringLiteral("index"), 1},
                            {QStringLiteral("title"), QStringLiteral("vim")},
                            {QStringLiteral("active"), false},
                            {QStringLiteral("active_pane"), 8}});
    tick();
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("dock"));
    tabs.removeLast();
    tick();
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("undock"));
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("id")), QStringLiteral("tabline"));
    for (const auto& result : rec.results)
        EXPECT_TRUE(result.second.isEmpty()) << result.second.toStdString();
}

TEST_F(ScriptHostTest, AutosaveRecoversFromSaveFailureAndCancelledRestore)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-autosave")));
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("dev")},
                           {QStringLiteral("active_pane"), 7}}};
    bool fail = true;
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("save_project") && fail)
            return {QStringLiteral("Disk unavailable"), {}, QStringLiteral("io_error")};
        if (e.value(QStringLiteral("kind")) == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QStringList{QStringLiteral("dev")}}}, {}};
        if (e.value(QStringLiteral("kind")) == QLatin1String("select"))
            return {QStringLiteral("Cancelled"), {}, QStringLiteral("cancelled")};
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("project-autosave.enable"), 7));
    pump(12);
    ASSERT_FALSE(rec.applied.isEmpty());
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("save_project"));
    ASSERT_FALSE(notices.isEmpty());
    EXPECT_EQ(notices.last().body,
              QStringLiteral("Autosave is on for dev, but the first save failed: Disk unavailable"));
    fail = false;
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("autosave")}});
    pump(12);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("save_project"));
    rec.applied.clear();
    ASSERT_TRUE(run(QStringLiteral("project-autosave.restore"), 7));
    pump(12);
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied.last().value(QStringLiteral("kind")), QStringLiteral("select"));
    ASSERT_TRUE(run(QStringLiteral("project-autosave.disable"), 7));
    pump(12);
    ScriptState::Snapshot stored;
    ASSERT_TRUE(ScriptState(stateDir.path()).read(QStringLiteral("project-autosave"), stored).isEmpty());
    EXPECT_FALSE(stored.value.value(QStringLiteral("enabled")).toMap().contains(QStringLiteral("dev")));
}

TEST_F(ScriptHostTest, ShaderEffectsPreserveTypedValuesAndValidateShape)
{
    WRITE(user, QStringLiteral("shader.luau"), R"(
return {
    on_bell = function(ev)
        return {
            afterglow.shaders(ev.pane),
            afterglow.shader_parameters(ev.pane, "instance", {strength=0.5, tint="#ff0077", enabled=true}, "tab"),
            afterglow.shader_parameters(ev.pane, "instance", {}),
            afterglow.shader_parameters(ev.pane, "", {strength=1}),
            afterglow.shader_parameters(ev.pane, "instance", {strength=1}, "all"),
            afterglow.shader_parameters(ev.pane, "instance", 3),
        }
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.results.size(), 6);
    EXPECT_EQ(rec.results[3].second, QStringLiteral("Invalid shader instance ID"));
    EXPECT_EQ(rec.results[4].second, QStringLiteral("Shader scope must be pane, tab or window"));
    EXPECT_EQ(rec.results[5].second, QStringLiteral("Shader values must be an object with at most 52 parameters"));
    ASSERT_EQ(rec.applied.size(), 3);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("kind")), QStringLiteral("shaders"));
    const auto values = rec.applied[1].value(QStringLiteral("values")).toMap();
    EXPECT_EQ(values.value(QStringLiteral("enabled")).typeId(), QMetaType::Bool);
    EXPECT_DOUBLE_EQ(values.value(QStringLiteral("strength")).toDouble(), 0.5);
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("scope")), QStringLiteral("tab"));
    EXPECT_TRUE(rec.applied[2].value(QStringLiteral("values")).toMap().isEmpty());
}

TEST_F(ScriptHostTest, PushedShadersKeepTheirShapeAndRefuseBadFields)
{
    WRITE(user, QStringLiteral("push.luau"), R"(
return {
    on_bell = function(ev)
        return {
            afterglow.push_shader(ev.pane, "bloom", {strength=0.5, enabled=true}),
            afterglow.push_shader(ev.pane, "bloom", nil, "pane"),
            afterglow.release_shader(ev.pane, "push:1"),
            afterglow.push_shader(ev.pane, ""),
            afterglow.push_shader(ev.pane, "bloom", {}, "window"),
            afterglow.push_shader(ev.pane, "bloom", 3),
            afterglow.release_shader(ev.pane, ""),
        }
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.results.size(), 7);
    ASSERT_EQ(rec.applied.size(), 3);
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("kind")), QStringLiteral("push_shader"));
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("pack")), QStringLiteral("bloom"));
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("chain")), QStringLiteral("text"));
    const auto values = rec.applied[0].value(QStringLiteral("values")).toMap();
    EXPECT_EQ(values.value(QStringLiteral("enabled")).typeId(), QMetaType::Bool);
    EXPECT_DOUBLE_EQ(values.value(QStringLiteral("strength")).toDouble(), 0.5);
    // An event handler is no command run: nothing ends the push but a release, its pane or the script.
    EXPECT_FALSE(rec.applied[0].contains(QStringLiteral("command_run")));
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("chain")), QStringLiteral("pane"));
    EXPECT_TRUE(rec.applied[1].value(QStringLiteral("values")).toMap().isEmpty());
    EXPECT_EQ(rec.applied[2].value(QStringLiteral("kind")), QStringLiteral("release_shader"));
    EXPECT_EQ(rec.applied[2].value(QStringLiteral("instance")), QStringLiteral("push:1"));
    EXPECT_TRUE(rec.results[3].second.contains(QStringLiteral("pack ID"))) << rec.results[3].second.toStdString();
    EXPECT_TRUE(rec.results[4].second.contains(QStringLiteral("chain"))) << rec.results[4].second.toStdString();
    EXPECT_TRUE(rec.results[5].second.contains(QStringLiteral("object"))) << rec.results[5].second.toStdString();
    EXPECT_EQ(rec.results[6].second, QStringLiteral("Invalid shader instance ID"));
}

TEST_F(ScriptHostTest, APushOfACommandNamesItsRunAndTheRunsEndIsReported)
{
    WRITE(user, QStringLiteral("pushrun.luau"), R"(
return {
    metadata = { commands = {
        push = { summary = "Push a pack, then return" },
        hold = { summary = "Push a pack, then ask in a dialog" },
    } },
    run_command = function(command, ev)
        local pushed = afterglow.await(afterglow.push_shader(ev.pane, "bloom"))
        if command == "hold" then
            afterglow.await(afterglow.prompt(ev.pane, "Name"))
        end
        return afterglow.output(ev, (pushed and pushed.instance or "none") .. "\n")
    end,
}
)");
    applyHook = [](const QVariantMap& e) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("push_shader"))
            return ScriptHost::EffectResult{{}, {{QStringLiteral("instance"), QStringLiteral("push:x")}}, {}};
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    // A run that returns: the window releases what it pushed.
    Client& returns = newClient();
    const quint64 first = start(QStringLiteral("pushrun"), QStringLiteral("push"), returns);
    ASSERT_TRUE(await(
        [&] {
            return returns.status.has_value();
        },
        2000));
    EXPECT_EQ(returns.out, QStringLiteral("push:x\n"));
    ASSERT_FALSE(rec.applied.isEmpty());
    EXPECT_EQ(rec.applied[0].value(QStringLiteral("command_run")).toULongLong(), first);
    ASSERT_EQ(endedRuns.size(), 1);
    EXPECT_EQ(endedRuns[0].second, first);
    // A run that the user cancels while it waits: the same.
    Client& cancelled = newClient();
    const quint64 second = start(QStringLiteral("pushrun"), QStringLiteral("hold"), cancelled);
    // The push's result resumes the handler, which then opens its dialog.
    ASSERT_TRUE(await(
        [&] {
            return bool(pendingReply);
        },
        2000));
    host->cancelCommand(second, 130);
    EXPECT_EQ(cancelled.status, 130);
    ASSERT_EQ(endedRuns.size(), 2);
    EXPECT_EQ(endedRuns[1].first, endedRuns[0].first);
    EXPECT_EQ(endedRuns[1].second, second);
}

TEST_F(ScriptHostTest, ShaderParameterExampleDiscoversThenTargetsReturnedInstance)
{
    ASSERT_TRUE(QFile::copy(QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS) + QStringLiteral("/shader-parameters.luau"),
                            user.filePath(QStringLiteral("shader-parameters.luau"))));
    applyHook = [](const QVariantMap& e) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("shaders"))
            return ScriptHost::EffectResult{
                {},
                {{QStringLiteral("shaders"),
                  QVariantList{QVariantMap{{QStringLiteral("instance"), QStringLiteral("window-instance")},
                                           {QStringLiteral("shader"), QStringLiteral("bloom")},
                                           {QStringLiteral("layer"), QStringLiteral("window")}}}}},
                {}};
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("shader-parameters.boost"), 7));
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("instance")), QStringLiteral("window-instance"));
    EXPECT_EQ(rec.applied[1].value(QStringLiteral("scope")), QStringLiteral("window"));
    EXPECT_DOUBLE_EQ(
        rec.applied[1].value(QStringLiteral("values")).toMap().value(QStringLiteral("strength")).toDouble(), 1.2);
    ASSERT_TRUE(run(QStringLiteral("shader-parameters.reset"), 7));
    QCoreApplication::processEvents();
    ASSERT_EQ(rec.applied.size(), 4);
    EXPECT_TRUE(rec.applied.last().value(QStringLiteral("values")).toMap().isEmpty());
}

TEST_F(ScriptHostTest, SearchDirectoryPriorityWinsOverMetadataIdFilenameOrder)
{
    // The mirror of UserScriptReplacesSystemScript: here the user's file
    // sorts last, so neither order of names decides.
    WRITE(system, QStringLiteral("a-system.luau"),
          "return {metadata={id='same',commands={system={summary='system',palette='system'}}},run_command=function() "
          "end}");
    WRITE(user, QStringLiteral("z-user.luau"),
          "return {metadata={id='same',commands={user={summary='user',palette='user'}}},run_command=function() end}");
    host->setEnabled(true);
    ASSERT_EQ(host->commands().size(), 1);
    EXPECT_EQ(host->commands()[0].token(), QStringLiteral("same.user"));
}

TEST_F(ScriptHostTest, LaunchOptionsPreserveEnvironmentSizeAndDirection)
{
    WRITE(user, QStringLiteral("launch.luau"), R"(
return {on_bell=function(ev)
 return {afterglow.split(ev.pane,"left",{"/bin/sh"},{cwd="/tmp",size=0.3,env={VALUE="hello",REMOVE=false}}),
         afterglow.split(ev.pane,"up"), afterglow.new_tab(ev.pane,"",nil,{env={VALUE="tab"}})}
end}
)");
    WRITE(user, QStringLiteral("window.luau"),
          "return {on_bell=function() return afterglow.new_window('',nil,{cwd='/tmp'}) end}");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 4);
    const auto options = rec.applied[0][QStringLiteral("options")].toMap();
    EXPECT_EQ(options[QStringLiteral("cwd")].toString(), QStringLiteral("/tmp"));
    EXPECT_DOUBLE_EQ(options[QStringLiteral("size")].toDouble(), 0.3);
    EXPECT_EQ(options[QStringLiteral("env")].toMap()[QStringLiteral("REMOVE")].typeId(), QMetaType::Bool);
    EXPECT_FALSE(options[QStringLiteral("env")].toMap()[QStringLiteral("REMOVE")].toBool());
    EXPECT_EQ(rec.applied[0][QStringLiteral("direction")].toString(), QStringLiteral("left"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("direction")].toString(), QStringLiteral("up"));
    EXPECT_EQ(rec.applied[2][QStringLiteral("options")]
                  .toMap()[QStringLiteral("env")]
                  .toMap()[QStringLiteral("VALUE")]
                  .toString(),
              QStringLiteral("tab"));
    EXPECT_EQ(rec.applied[3][QStringLiteral("kind")].toString(), QStringLiteral("new_window"));
    EXPECT_EQ(rec.applied[3][QStringLiteral("options")].toMap()[QStringLiteral("cwd")].toString(),
              QStringLiteral("/tmp"));
}

TEST_F(ScriptHostTest, InvalidLaunchAndEnvironmentOptionsNeverReachHost)
{
    WRITE(user, QStringLiteral("bad-options.luau"), R"(
return {on_bell=function(ev) return {
 afterglow.split(ev.pane,"up",nil,{size=0/0}),
 afterglow.new_tab(ev.pane,"",nil,{env={FOO=true}}),
 afterglow.new_window("",nil,{env={["BAD=NAME"]="value"}}),
 afterglow.exec("bad",{"/bin/true"},{env={BAD=17}})
} end}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_TRUE(rec.applied.empty());
    ASSERT_EQ(rec.results.size(), 4);
    for (const auto& result : rec.results)
        EXPECT_FALSE(result.second.isEmpty());
}

TEST(ScriptTasksTest, ProcessEnvironmentOverridesAndRemovals)
{
    ScriptTasks tasks;
    auto effect = job(QStringLiteral("env"),
                      {QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                       QStringLiteral("printf '%s:%s' \"$AFTERGLOW_ENV_TEST\" \"${HOME+set}\"")});
    effect[QStringLiteral("env")] =
        QVariantMap{{QStringLiteral("AFTERGLOW_ENV_TEST"), QStringLiteral("value")}, {QStringLiteral("HOME"), false}};
    bool done = false;
    ScriptHost::EffectResult result;
    ASSERT_TRUE(tasks
                    .apply(QStringLiteral("owner"), effect,
                           [&](auto value) {
                               result = value;
                               done = true;
                           },
                           {})
                    .deferred);
    ASSERT_TRUE(await([&] {
        return done;
    }));
    EXPECT_TRUE(result.error.isEmpty());
    EXPECT_EQ(result.data[QStringLiteral("stdout")].toString(), QStringLiteral("value:"));
}

TEST_F(ScriptHostTest, DiagnosticsIncludeCallsErrorsTimingAndDroppedEffects)
{
    WRITE(user, QStringLiteral("stats.luau"), R"(
return {on_bell=function() error("handler failed") end,
 on_focus=function() return {kind="unknown"} end,
 on_title=function() local out={} for i=1,100 do table.insert(out,afterglow.log("x")) end return out end}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    host->dispatch(QStringLiteral("on_focus"), 7);
    host->dispatch(QStringLiteral("on_title"), 7);
    ASSERT_FALSE(host->diagnostics().isEmpty());
    const auto stats = firstDiagnostic();
    EXPECT_EQ(stats[QStringLiteral("calls")].toULongLong(), 3);
    EXPECT_EQ(stats[QStringLiteral("handler_errors")].toULongLong(), 1);
    EXPECT_EQ(stats[QStringLiteral("effect_errors")].toULongLong(), 2);
    EXPECT_EQ(stats[QStringLiteral("dropped_effects")].toULongLong(), 100);
    EXPECT_GT(stats[QStringLiteral("total_call_ms")].toDouble(), 0);
    EXPECT_GE(stats[QStringLiteral("max_call_ms")].toDouble(), stats[QStringLiteral("last_call_ms")].toDouble());
    EXPECT_FALSE(stats[QStringLiteral("last_error")].toString().isEmpty());
}

TEST_F(ScriptHostTest, ClosedBackgroundPaneUpdatesOnlyItsSurvivingTab)
{
    host->setSearchPaths({QStringLiteral(AFTERGLOW_PHOSPHOR_SCRIPTS)});
    paneState[8][QStringLiteral("tab_id")] = 20;
    paneState[8][QStringLiteral("window")] = 2;
    tabs = {QVariantMap{{QStringLiteral("id"), 10}, {QStringLiteral("active_pane"), 7}},
            QVariantMap{{QStringLiteral("id"), 20}, {QStringLiteral("active_pane"), 9}}};
    host->setEnabled(true);
    paneState.remove(8);
    host->dispatch(
        QStringLiteral("on_pane_closed"), 8,
        {{QStringLiteral("pane"),
          QVariantMap{{QStringLiteral("id"), 8}, {QStringLiteral("tab_id"), 20}, {QStringLiteral("window"), 2}}}});
    ASSERT_EQ(rec.applied.size(), 2);
    for (const auto& effect : rec.applied)
        EXPECT_EQ(effect[QStringLiteral("pane")].toUInt(), 9u);
    EXPECT_EQ(rec.applied[0][QStringLiteral("kind")].toString(), QStringLiteral("signals"));
    EXPECT_EQ(rec.applied[0][QStringLiteral("values")].toList()[0].toMap()[QStringLiteral("value")].toDouble(), 0);
}

TEST(ScriptTasksTest, ExecutableSearchUsesChildPathAndWorkingDirectory)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("bin")));
    QFile file(dir.filePath(QStringLiteral("bin/afterglow-env-path-probe")));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("#!/bin/sh\nprintf child-path");
    file.close();
    ASSERT_TRUE(file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    ScriptTasks tasks;
    auto effect = job(QStringLiteral("path"), {QStringLiteral("afterglow-env-path-probe")});
    effect[QStringLiteral("cwd")] = dir.path();
    effect[QStringLiteral("env")] = QVariantMap{{QStringLiteral("PATH"), QStringLiteral("bin")}};
    bool done = false;
    ScriptHost::EffectResult result;
    ASSERT_TRUE(tasks
                    .apply(QStringLiteral("owner"), effect,
                           [&](auto value) {
                               result = value;
                               done = true;
                           },
                           {})
                    .deferred);
    ASSERT_TRUE(await([&] {
        return done;
    }));
    EXPECT_TRUE(result.error.isEmpty()) << result.error.toStdString();
    EXPECT_EQ(result.data[QStringLiteral("stdout")].toString(), QStringLiteral("child-path"));
}

TEST_F(ScriptHostTest, MetadataIdsRejectTrailingNewlines)
{
    WRITE(user, QStringLiteral("bad-id.luau"), "return {metadata={id='bad\\n'}}");
    WRITE(user, QStringLiteral("good-id.luau"), "return {metadata={id='bad'}}");
    host->setEnabled(true);
    // The id without its newline is another script's, which loads.
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("bad")});
    QString error;
    for (const QVariant& d : host->diagnostics())
        if (d.toMap()[QStringLiteral("path")].toString().endsWith(QStringLiteral("bad-id.luau")))
            error = d.toMap()[QStringLiteral("error")].toString();
    EXPECT_TRUE(error.contains(QStringLiteral("must be 1 to 64"))) << error.toStdString();
}

TEST_F(ScriptHostTest, FailedAndSupersededLooseScriptsRecoverFromInPlaceEdits)
{
    WRITE(user, QStringLiteral("broken.luau"), "return {");
    WRITE(system, QStringLiteral("old.luau"), "return {metadata={id='shared'}}");
    WRITE(user, QStringLiteral("winner.luau"), "return {metadata={id='shared'}}");
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("shared")});
    WRITE(user, QStringLiteral("broken.luau"), "return {metadata={id='recovered'}}");
    ASSERT_TRUE(await([&] {
        return host->scriptIds().contains(QStringLiteral("recovered"));
    }));
    WRITE(system, QStringLiteral("old.luau"), "return {metadata={id='independent'}}");
    ASSERT_TRUE(await([&] {
        return host->scriptIds().contains(QStringLiteral("independent"));
    }));
    EXPECT_TRUE(host->scriptIds().contains(QStringLiteral("shared")));
}

TEST_F(ScriptHostTest, ABrokenEditOfASupersededScriptStaysSupersededOnLaterScans)
{
    WRITE(system, QStringLiteral("old.luau"), "return {metadata={id='shared'}}");
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("shared")});
    // In one scan, the script breaks and a script of higher priority takes its id.
    WRITE(system, QStringLiteral("old.luau"), "return {");
    WRITE(user, QStringLiteral("winner.luau"), "return {metadata={id='shared'}}");
    host->reload();
    const auto statuses = [&] {
        QStringList out;
        for (const QVariant& entry : host->diagnostics()) {
            const auto map = entry.toMap();
            if (map[QStringLiteral("path")].toString().endsWith(QStringLiteral("old.luau")))
                out << map[QStringLiteral("status")].toString();
        }
        out.sort();
        return out;
    };
    EXPECT_EQ(statuses(), QStringList({QStringLiteral("failed"), QStringLiteral("superseded")}));
    // A scan that finds the file unchanged keeps both.
    host->reload();
    EXPECT_EQ(statuses(), QStringList({QStringLiteral("failed"), QStringLiteral("superseded")}));
}

TEST_F(ScriptHostTest, AwaitChainsEffectsInOneHandler)
{
    WRITE(user, QStringLiteral("chain.luau"), R"(
return {
    metadata = {commands={copy={summary="Copy",palette="Copy"}}},
    run_command = function(_, ev)
        local pane = ev.pane.id
        local regions = afterglow.await(afterglow.semantic_regions(pane))
        local choice = afterglow.await(afterglow.select(pane, "Region", {{id = regions.regions[1].id, title = "first"}}))
        local text, err, result = afterglow.await(afterglow.read_region(pane, choice.id))
        assert(err == nil and result.ok and result.terminal.version == 1)
        return afterglow.copy(pane .. ":" .. choice.id .. ":" .. text.text)
    end,
}
)");
    applyHook = [](const QVariantMap& effect) -> ScriptHost::EffectResult {
        if (effect[QStringLiteral("kind")] == QLatin1String("semantic_regions"))
            return {
                {},
                {{QStringLiteral("regions"), QVariantList{QVariantMap{{QStringLiteral("id"), QStringLiteral("42")}}}}},
                {}};
        if (effect[QStringLiteral("kind")] == QLatin1String("select"))
            return {{}, {{QStringLiteral("id"), QStringLiteral("42")}}, {}};
        if (effect[QStringLiteral("kind")] == QLatin1String("read_region"))
            return {{}, {{QStringLiteral("text"), QStringLiteral("output")}}, {}};
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("chain.copy"), 7));
    ASSERT_TRUE(await([&] {
        return rec.applied.size() == 4;
    }));
    EXPECT_TRUE(rec.applied[0][QStringLiteral("request_id")].toString().startsWith(QStringLiteral("afterglow.await:")));
    EXPECT_EQ(rec.applied[1][QStringLiteral("items")].toList().front().toMap()[QStringLiteral("id")],
              QStringLiteral("42"));
    EXPECT_EQ(rec.applied[3][QStringLiteral("kind")], QStringLiteral("copy"));
    EXPECT_EQ(rec.applied[3][QStringLiteral("text")], QStringLiteral("7:42:output"));
    ASSERT_FALSE(host->diagnostics().isEmpty());
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("waiting")].toInt(), 0);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("handler_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, AwaitReturnsErrorsAndCancellationAsValues)
{
    WRITE(user, QStringLiteral("errors.luau"), R"(
return {
    on_bell = function(ev)
        local data, err = afterglow.await(afterglow.focus(999))
        assert(data == nil)
        local text, cancelled = afterglow.await(afterglow.prompt(ev.pane, "Name"))
        if not text then return afterglow.copy(err.code .. "," .. cancelled.code) end
        return afterglow.copy(text.text)
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(await([&] {
        return bool(pendingReply);
    }));
    pendingReply({QStringLiteral("Dialog closed"), {}, QStringLiteral("cancelled")});
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty() && rec.applied.last()[QStringLiteral("kind")] == QLatin1String("copy");
    }));
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("no_pane,cancelled"));
}

TEST_F(ScriptHostTest, AwaitAllReturnsResultsInOrder)
{
    WRITE(user, QStringLiteral("batch.luau"), R"(
return {
    on_bell = function(ev)
        local results = afterglow.await_all({afterglow.read_text(ev.pane, "screen"), afterglow.focus(999),
            afterglow.read_text(ev.pane, "selection")})
        local out = {}
        for _, r in results do table.insert(out, if r.ok then r.data.text else r.error.code) end
        assert(#afterglow.await_all({}) == 0)
        return afterglow.copy(table.concat(out, ","))
    end,
}
)");
    applyHook = [](const QVariantMap& effect) -> ScriptHost::EffectResult {
        return {{}, {{QStringLiteral("text"), effect[QStringLiteral("scope")]}}, {}};
    };
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty() && rec.applied.last()[QStringLiteral("kind")] == QLatin1String("copy");
    }));
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("screen,no_pane,selection"));
}

TEST_F(ScriptHostTest, AwaitAllRefusesAListWithAHoleAfterAFullArrayPart)
{
    WRITE(user, QStringLiteral("gap.luau"), R"(
return { on_bell = function(ev)
    local effects = {afterglow.copy("a"), afterglow.copy("b")}
    -- Too far for the array part, so it goes to the hash part: # is still 2, and ipairs stops at 2.
    effects[16] = afterglow.copy("p")
    afterglow.await_all(effects)
    return afterglow.copy("waited")
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    EXPECT_TRUE(rec.applied.isEmpty());
    EXPECT_TRUE(firstDiagnostic()[QStringLiteral("last_error")].toString().contains(QStringLiteral("with no holes")));
}

TEST_F(ScriptHostTest, SleepResumesAfterItsDelayAndIsBounded)
{
    WRITE(user, QStringLiteral("sleep.luau"), R"(
return {
    on_bell = function(ev)
        afterglow.sleep(60)
        return afterglow.copy("woke")
    end,
    on_focus = function() return {{kind = "sleep", delay_ms = 10}, afterglow.request("long", {kind = "sleep", delay_ms = 10})} end,
    on_title = function() afterglow.sleep(600001) end,
}
)");
    host->setEnabled(true);
    QElapsedTimer clock;
    clock.start();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(firstDiagnostic()[QStringLiteral("last_error")].toString().isEmpty())
        << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    EXPECT_TRUE(rec.applied.isEmpty());
    // A resume that failed (its handler's 20 ms) copies nothing: say why.
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty();
    })) << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_GE(clock.elapsed(), 55);
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("woke"));
    // Sleep exists only to be awaited, and only up to ten minutes.
    rec.results.clear();
    host->dispatch(QStringLiteral("on_focus"), 7);
    ASSERT_EQ(rec.results.size(), 2);
    EXPECT_TRUE(rec.results[0].second.contains(QStringLiteral("awaited")));
    EXPECT_TRUE(rec.results[1].second.contains(QStringLiteral("awaited"))); // a request ID of its own is not a wait
    host->dispatch(QStringLiteral("on_title"), 7);
    ASSERT_EQ(rec.results.size(), 3);
    EXPECT_TRUE(rec.results[2].second.contains(QStringLiteral("600000")));
}

TEST_F(ScriptHostTest, WaitingHandlersAreBoundedAndReported)
{
    WRITE(user, QStringLiteral("many.luau"), R"(
return {
    on_bell = function()
        local _, err = afterglow.sleep(10000)
        if err then return afterglow.copy(err.code) end
        return nil
    end,
}
)");
    host->setEnabled(true);
    // The bound is the prelude's, which the host does not know.
    QFile prelude(QStringLiteral(":/afterglow/scripting/afterglow.luau"));
    ASSERT_TRUE(prelude.open(QIODevice::ReadOnly));
    const auto bound =
        QRegularExpression(QStringLiteral("local MaxWaiting = (\\d+)")).match(QString::fromUtf8(prelude.readAll()));
    ASSERT_TRUE(bound.hasMatch());
    const int maxWaiting = bound.captured(1).toInt();
    // Each handler waits for a sleep, which the host bounds too.
    ASSERT_LE(maxWaiting, ScriptHost::MaxSleeping);
    for (int i = 0; i < maxWaiting; ++i)
        host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(host->diagnostics().isEmpty());
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("waiting")].toInt(), maxWaiting);
    EXPECT_TRUE(rec.applied.isEmpty());
    // One more is refused at once.
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("waiting")].toInt(), maxWaiting);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("busy"));
}

TEST_F(ScriptHostTest, AwaitMisuseFailsClearly)
{
    WRITE(user, QStringLiteral("toplevel.luau"), "afterglow.await(afterglow.log('x'))\nreturn {}");
    WRITE(user, QStringLiteral("misuse.luau"), R"(
return {
    on_bell = function() return coroutine.wrap(function() return afterglow.await(afterglow.log("x")) end)() end,
    on_focus = function() coroutine.yield(1) end,
    on_title = function() return afterglow.await("not an effect") end,
}
)");
    host->setEnabled(true);
    EXPECT_FALSE(host->scriptIds().contains(QStringLiteral("toplevel")));
    ASSERT_TRUE(host->scriptIds().contains(QStringLiteral("misuse")));
    for (const char* handler : {"on_bell", "on_focus", "on_title"})
        host->dispatch(QString::fromLatin1(handler), 7);
    QStringList errors;
    bool misuse = false;
    for (const auto& entry : host->diagnostics()) {
        const auto map = entry.toMap();
        if (map[QStringLiteral("path")].toString().endsWith(QStringLiteral("toplevel.luau")))
            errors << map[QStringLiteral("error")].toString();
        if (map[QStringLiteral("id")] == QLatin1String("misuse")) {
            misuse = true;
            EXPECT_EQ(map[QStringLiteral("handler_errors")].toULongLong(), 3u);
        }
    }
    EXPECT_TRUE(misuse);
    ASSERT_EQ(errors.size(), 1);
    EXPECT_TRUE(errors[0].contains(QStringLiteral("only in a handler"))) << errors[0].toStdString();
    EXPECT_TRUE(rec.applied.isEmpty());
}

TEST_F(ScriptHostTest, ResumedHandlersKeepTheirTimeLimitAndErrorAccounting)
{
    WRITE(user, QStringLiteral("resumed.luau"), R"(
return {
    metadata = {commands={spin={summary="Spin",palette="Spin"}, forever={summary="Spin without end after a wait"}}},
    run_command = function(command)
        afterglow.sleep(0)
        if command == "forever" then while true do end end
        local t = os.clock()
        while os.clock() - t < 0.035 do end -- 35 ms: over an event's 20 ms, well within a command's 100 ms
        afterglow.sleep(0)
        error("after the second await")
    end,
}
)");
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("resumed.spin"), 7));
    ASSERT_TRUE(await([&] {
        return !host->diagnostics().isEmpty()
            && host->diagnostics().first().toMap()[QStringLiteral("handler_errors")].toULongLong() == 1;
    }));
    const auto stats = firstDiagnostic();
    EXPECT_TRUE(stats[QStringLiteral("last_error")].toString().startsWith(QStringLiteral("a handler after await:")))
        << stats[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_TRUE(stats[QStringLiteral("last_error")].toString().contains(QStringLiteral("after the second await")));
    EXPECT_EQ(stats[QStringLiteral("waiting")].toInt(), 0);
    // A resumed handler still has a limit: the command's.
    Client& client = newClient();
    start(QStringLiteral("resumed"), QStringLiteral("forever"), client);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.status, 1);
    EXPECT_TRUE(client.err.startsWith(QStringLiteral("The command failed after a wait: "))) << client.err.toStdString();
    EXPECT_TRUE(
        client.err.contains(QStringLiteral("used more than %1 ms of CPU time").arg(ScriptHost::CommandCallTimeoutMs)))
        << client.err.toStdString();
}

// The await runtime registers a flow before the engine converts the effects it
// waits for. Effects too large to convert must not keep that flow, or every
// such call would hold one of the script's 16 waiting slots for good.
TEST_F(ScriptHostTest, AwaitWithEffectsTooLargeToConvertFreesItsWaitingSlot)
{
    WRITE(user, QStringLiteral("large.luau"), R"(
return {
    metadata = {commands={large={summary="Large",palette="Large"},small={summary="Small",palette="Small"}}},
    run_command = function(command, ev)
        if command == "large" then
            -- Each level holds the one below twice: 2^20 conversions, little memory.
            local wide = {}
            for _ = 1, 20 do
                wide = {wide, wide}
            end
            local effect = afterglow.log("large")
            effect.extra = wide
            afterglow.await(effect)
            return afterglow.copy("unreachable")
        end
        local _, err = afterglow.await(afterglow.log("small"))
        return afterglow.copy(err and err.code or "ok")
    end,
}
)");
    // The conversions are CPU time of the handler. Unoptimized (-O0) they pass
    // the default Scripts.cpuBudget, which then disables the script before the
    // slots this test counts fill up. The budget is not what it tests.
    host->setCpuBudget(1000);
    host->setEnabled(true);
    // Three failures, then a success that resets the run of failures: 18
    // abandoned waits in all, more than the 16 that can wait at once.
    for (int round = 0; round < 6; ++round) {
        for (int i = 0; i < 3; ++i)
            ASSERT_TRUE(run(QStringLiteral("large.large"), 7));
        ASSERT_TRUE(run(QStringLiteral("large.small"), 7));
        // Each round converts three values up to Phosphor's limit of 2^18
        // values, an allocation each: 0.2 s here, about 4 s under the
        // sanitizers (the asan preset), where allocation is slow.
        ASSERT_TRUE(await(
            [&] {
                return std::count_if(rec.applied.cbegin(), rec.applied.cend(),
                                     [](const QVariantMap& e) {
                                         return e[QStringLiteral("kind")] == QLatin1String("copy");
                                     })
                    == round + 1;
            },
            30000));
        EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("ok")) << "round " << round;
    }
    for (const QVariantMap& e : std::as_const(rec.applied))
        EXPECT_NE(e[QStringLiteral("text")], QStringLiteral("unreachable"));
    const auto stats = firstDiagnostic();
    EXPECT_EQ(stats[QStringLiteral("waiting")].toInt(), 0);
    EXPECT_EQ(stats[QStringLiteral("handler_errors")].toULongLong(), 18u);
    EXPECT_TRUE(stats[QStringLiteral("last_error")].toString().contains(QStringLiteral("result too large")))
        << stats[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_TRUE(host->scriptIds().contains(QStringLiteral("large")));
}

TEST_F(ScriptHostTest, AScriptCannotWrapItsOwnHandlers)
{
    // A flow that a script's own wrapped table registered would never reach
    // afterglow: dropped, it would hold a waiting slot for good, and the
    // table's __resume would resume a handler with a made-up result.
    WRITE(user, QStringLiteral("nested.luau"), R"(
return {
    metadata = {commands={wrap={summary="Wrap",palette="Wrap"}}},
    run_command = function(command, ev)
        local proxy = afterglow.__wrap({h = function() afterglow.await(afterglow.log("inner")) end})
        proxy.h()
        return afterglow.copy("unreachable")
    end,
}
)");
    // Its own code runs before afterglow wraps it: it takes the one wrap.
    WRITE(user, QStringLiteral("early.luau"), "local proxy = afterglow.__wrap({}) return {}");
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("nested")});
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(run(QStringLiteral("nested.wrap"), 7));
    pump();
    for (const QVariantMap& e : std::as_const(rec.applied))
        EXPECT_NE(e[QStringLiteral("text")], QStringLiteral("unreachable"));
    QHash<QString, QVariantMap> stats;
    for (const QVariant& d : host->diagnostics())
        stats.insert(QFileInfo(d.toMap()[QStringLiteral("path")].toString()).fileName(), d.toMap());
    EXPECT_EQ(stats[QStringLiteral("nested.luau")][QStringLiteral("handler_errors")].toULongLong(), 3u);
    EXPECT_EQ(stats[QStringLiteral("nested.luau")][QStringLiteral("waiting")].toInt(), 0);
    EXPECT_TRUE(stats[QStringLiteral("nested.luau")][QStringLiteral("last_error")].toString().contains(
        QStringLiteral("afterglow.__wrap belongs to afterglow")))
        << stats[QStringLiteral("nested.luau")][QStringLiteral("last_error")].toString().toStdString();
    EXPECT_EQ(stats[QStringLiteral("early.luau")][QStringLiteral("status")], QStringLiteral("failed"));
    EXPECT_TRUE(stats[QStringLiteral("early.luau")][QStringLiteral("error")].toString().contains(
        QStringLiteral("afterglow.__wrap belongs to afterglow")))
        << stats[QStringLiteral("early.luau")][QStringLiteral("error")].toString().toStdString();
}

TEST_F(ScriptHostTest, ReplacementDropsWaitingHandlersAndOnResultStillWorks)
{
    WRITE(user, QStringLiteral("replace.luau"), R"(
return {
    on_bell = function() afterglow.sleep(50) return afterglow.copy("old") end,
    on_focus = function(ev) return afterglow.request("plain", afterglow.read_text(ev.pane)) end,
    on_result = function(ev) return afterglow.copy(ev.request_id) end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_focus"), 7);
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty() && rec.applied.last()[QStringLiteral("kind")] == QLatin1String("copy");
    }));
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("plain"));
    host->dispatch(QStringLiteral("on_bell"), 7);
    WRITE(user, QStringLiteral("replace.luau"), "return {on_bell = function() return afterglow.copy('new') end}");
    host->reload();
    const int before = rec.applied.size();
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 150) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    EXPECT_EQ(rec.applied.size(), before);
    // The replacement runs.
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), before + 1);
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("new"));
}

TEST_F(ScriptHostTest, PackageLoadCanAwaitItsStateWrite)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("counter"))));
    WRITE(user, QStringLiteral("counter/package.json"),
          R"({"id":"counter","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"main.luau"}})");
    WRITE(user, QStringLiteral("counter/main.luau"), R"(
return {
    on_load = function(ev)
        local state = ev.storage.value
        state.launches = (state.launches or 0) + 1
        local saved, err = afterglow.await(afterglow.state_write(state, ev.storage.revision))
        assert(saved, err and err.message)
        return afterglow.copy("revision " .. saved.revision)
    end,
}
)");
    host->setEnabled(true);
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty();
    }));
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("revision 1"));
    ScriptState::Snapshot stored;
    ASSERT_TRUE(ScriptState(stateDir.path()).read(QStringLiteral("counter"), stored).isEmpty());
    EXPECT_EQ(stored.value[QStringLiteral("launches")].toInt(), 1);
}

TEST_F(ScriptHostTest, KeyModesNeedOnKeyAndKeysForNobodyAreDropped)
{
    WRITE(user, QStringLiteral("keys.luau"), R"(
return {
    on_bell = function(ev) return afterglow.key_mode(ev.pane, "Keys") end,
    on_key = function(ev) return afterglow.copy(ev.key) end,
}
)");
    WRITE(user, QStringLiteral("other.luau"), R"(
return {
    on_focus = function(ev) return afterglow.key_mode(ev.pane, "No handler") end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(rec.applied.isEmpty());
    EXPECT_EQ(rec.applied.last()[QStringLiteral("kind")], QStringLiteral("key_mode"));
    EXPECT_EQ(rec.applied.last()[QStringLiteral("label")], QStringLiteral("Keys"));
    // A script without on_key cannot take the keyboard.
    rec.results.clear();
    host->dispatch(QStringLiteral("on_focus"), 7);
    ASSERT_FALSE(rec.results.isEmpty());
    EXPECT_TRUE(rec.results.last().second.contains(QStringLiteral("on_key")));
    // A key for nobody is dropped.
    const int before = rec.applied.size();
    host->dispatchTo(QStringLiteral("nobody@1"), QStringLiteral("on_key"), 7,
                     {{QStringLiteral("key"), QStringLiteral("a")}});
    EXPECT_EQ(rec.applied.size(), before);
}

TEST_F(ScriptHostTest, OverviewAndPulseEffectsAreValidatedBeforeTheHost)
{
    WRITE(user, QStringLiteral("fx.luau"), R"(
return {
    on_bell = function(ev)
        return {
            afterglow.overview(ev.pane, "open"),
            afterglow.overview(ev.pane, "explode"),
            afterglow.overview_move(ev.pane, 1),
            afterglow.overview_move(ev.pane, 99),
            afterglow.pulse(ev.pane, "flash", {color = 1}),
            afterglow.pulse(ev.pane, "melt"),
            afterglow.pulse(ev.pane, "7", {duration_ms = 20000}),
            afterglow.pulse(ev.pane, "300"),
            -- The bounds: 50 to 10000 ms, and colors 0 to 255.
            afterglow.pulse(ev.pane, "255", {duration_ms = 50, color = 255}),
            afterglow.pulse(ev.pane, "1", {duration_ms = 10000, color = 0}),
            afterglow.pulse(ev.pane, "flash", {duration_ms = 49}),
            afterglow.pulse(ev.pane, "flash", {duration_ms = 10001}),
            afterglow.pulse(ev.pane, "flash", {color = 256}),
            afterglow.pulse(ev.pane, "flash", {color = -1}),
            afterglow.pulse(ev.pane, "0"),
        }
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    QStringList kinds;
    for (const auto& e : rec.applied)
        kinds << e[QStringLiteral("kind")].toString();
    ASSERT_EQ(kinds,
              QStringList({QStringLiteral("overview"), QStringLiteral("overview_move"), QStringLiteral("pulse"),
                           QStringLiteral("pulse"), QStringLiteral("pulse")}));
    EXPECT_EQ(rec.applied[2][QStringLiteral("effect")], QStringLiteral("2")); // flash, by number
    EXPECT_EQ(rec.applied[2][QStringLiteral("color")].toInt(), 1);
    EXPECT_EQ(rec.applied[2][QStringLiteral("duration_ms")].toInt(), 600);
    EXPECT_EQ(rec.applied[3][QStringLiteral("effect")], QStringLiteral("255"));
    EXPECT_EQ(rec.applied[3][QStringLiteral("duration_ms")].toInt(), 50);
    EXPECT_EQ(rec.applied[3][QStringLiteral("color")].toInt(), 255);
    EXPECT_EQ(rec.applied[4][QStringLiteral("effect")], QStringLiteral("1"));
    EXPECT_EQ(rec.applied[4][QStringLiteral("duration_ms")].toInt(), 10000);
    EXPECT_EQ(rec.applied[4][QStringLiteral("color")].toInt(), 0);
    QStringList refused;
    for (const auto& result : rec.results)
        if (!result.second.isEmpty())
            refused << result.second;
    const char* const times = "pulse needs 50 to 10000 ms and a palette color from 0 to 255";
    const char* const effect = "pulse effect must be portal, flash, shake or a number from 1 to 255";
    const char* const reasons[] = {"overview operation must be open, close or choose",
                                   "overview_move needs a pane or a whole step of at most 32 cards",
                                   effect,
                                   times,
                                   effect,
                                   times,
                                   times,
                                   times,
                                   times,
                                   effect};
    ASSERT_EQ(refused.size(), qsizetype(std::size(reasons))) << refused.join(QStringLiteral(" | ")).toStdString();
    for (qsizetype i = 0; i < refused.size(); ++i)
        EXPECT_EQ(refused[i], QLatin1String(reasons[i])) << i;
}

// overview_move takes one way to move the highlight: a direction, a step or
// a target. A direction is one of four words, and the helper passes any
// string on as one, so the host checks it.
TEST_F(ScriptHostTest, OverviewMoveTakesADirectionAStepOrATargetAlone)
{
    WRITE(user, QStringLiteral("moves.luau"), R"(
return { on_bell = function(ev)
    return {
        afterglow.overview_move(ev.pane, "down"),
        afterglow.overview_move(ev.pane, -2),
        afterglow.overview_move(ev.pane, 0, 8),
        afterglow.overview_move(ev.pane, "diagonal"),
        afterglow.overview_move(ev.pane, ""),
        afterglow.overview_move(ev.pane, "1"),
        {kind = "overview_move", pane = ev.pane.id, direction = 3},
        afterglow.overview_move(ev.pane, "left", 8),
        {kind = "overview_move", pane = ev.pane.id, direction = "up", step = 1},
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 3);
    EXPECT_EQ(rec.applied[0][QStringLiteral("direction")], QStringLiteral("down"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("step")].toInt(), -2);
    EXPECT_EQ(rec.applied[2][QStringLiteral("target")].toUInt(), 8u);
    const QString direction = QStringLiteral("overview_move direction must be left, right, up or down");
    const QString both = QStringLiteral("overview_move takes a direction, a step or a target pane, not two of them");
    const QString reasons[] = {direction, direction, direction, direction, both, both};
    ASSERT_EQ(rec.results.size(), 3 + qsizetype(std::size(reasons)));
    for (qsizetype i = 0; i < qsizetype(std::size(reasons)); ++i)
        EXPECT_EQ(rec.results[3 + i].second, reasons[i]) << i;
}

TEST_F(ScriptHostTest, HandlerFailuresReleaseWhatTheScriptHolds)
{
    WRITE(user, QStringLiteral("fails.luau"), R"(
return {
    on_bell = function() error("broken") end,
    on_key = function(ev) return afterglow.copy(ev.key .. ":" .. ev.pane.id) end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(failedOwners.size(), 1);
    EXPECT_TRUE(failedOwners[0].startsWith(QStringLiteral("fails@")));
    // on_key reaches the named owner, and nobody else.
    host->dispatchTo(failedOwners[0], QStringLiteral("on_key"), 7, {{QStringLiteral("key"), QStringLiteral("a")}});
    host->dispatchTo(QStringLiteral("someone@0"), QStringLiteral("on_key"), 7,
                     {{QStringLiteral("key"), QStringLiteral("b")}});
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("a:7"));
}

TEST_F(ScriptHostTest, PackagesShareTheirShadersSuggestionsAndPulseNames)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("scripted-overview")));
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("ripples/shaders/rings"))));
    WRITE(user, QStringLiteral("ripples/package.json"),
          R"({"id":"ripples","version":"1.0.0","api_version":1,"entry":"main",
        "modules":{"main":"init.luau"},"shaders":{"path":"shaders","suggests":{"paneEffects":"rings"}},"pulses":{"ripple":7}})");
    WRITE(user, QStringLiteral("ripples/shaders/rings/metadata.json"),
          R"({"id":"ripples.rings","name":"Rings","fragmentShader":"effect.frag"})");
    WRITE(user, QStringLiteral("ripples/shaders/rings/effect.frag"),
          "vec4 pTerminal(vec2 uv) { return terminalTexel(uv); }");
    WRITE(user, QStringLiteral("ripples/init.luau"), R"(
return { on_bell = function(ev) return {afterglow.pulse(ev.pane, "ripple"), afterglow.pulse(ev.pane, "flash")} end }
)");
    QList<QMap<QString, QString>> announced;
    QObject::connect(host.get(), &ScriptHost::packageShadersChanged, host.get(),
                     [&](const QMap<QString, QString>& dirs) {
                         announced << dirs;
                     });
    host->setEnabled(true);
    ASSERT_EQ(announced.size(), 1);
    EXPECT_EQ(announced[0].keys(), QStringList({QStringLiteral("ripples"), QStringLiteral("scripted-overview")}));
    EXPECT_TRUE(
        announced[0][QStringLiteral("scripted-overview")].endsWith(QStringLiteral("scripted-overview/shaders")));
    QStringList suggestions;
    for (const auto& s : host->packageSuggestions())
        suggestions << s.toMap()[QStringLiteral("key")].toString() + QStringLiteral("=")
                + s.toMap()[QStringLiteral("ref")].toString();
    suggestions.sort();
    EXPECT_EQ(
        suggestions,
        QStringList({QStringLiteral("overview=scripted-overview.wall"), QStringLiteral("paneEffects=ripples.rings")}));
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[0][QStringLiteral("effect")], QStringLiteral("7"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("effect")], QStringLiteral("2")); // flash
    // Removing a package withdraws its shaders.
    QDir(user.filePath(QStringLiteral("ripples"))).removeRecursively();
    host->reload();
    ASSERT_EQ(announced.size(), 2);
    EXPECT_EQ(announced[1].keys(), QStringList({QStringLiteral("scripted-overview")}));
}

TEST_F(ScriptHostTest, HostLookupsNeverRunTheModulesIndex)
{
    // A "strict module" metatable would loop or raise outside any time limit.
    WRITE(user, QStringLiteral("strict.luau"), R"(
local s = {on_bell = function() return afterglow.copy("bell") end}
return setmetatable(s, {__index = function() while true do end end})
)");
    host->setEnabled(true);
    ASSERT_TRUE(host->scriptIds().contains(QStringLiteral("strict")));
    QElapsedTimer clock;
    clock.start();
    host->dispatch(QStringLiteral("on_focus"), 7); // not defined: the lookup must not reach __index
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_LT(clock.elapsed(), 1000);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("bell"));
}

TEST_F(ScriptHostTest, SelfReferencingResultsAreCutNotExpanded)
{
    WRITE(user, QStringLiteral("cycle.luau"), R"(
return {
    on_bell = function()
        local e = afterglow.copy("cycle")
        e.a = e; e.b = e
        return e
    end,
    on_focus = function()
        local t = {}
        for i = 1, 40 do t = {a = t, b = t} end -- 2^40 paths through shared tables
        return {afterglow.copy("shared"), t}
    end,
}
)");
    host->setEnabled(true);
    QElapsedTimer clock;
    clock.start();
    host->dispatch(QStringLiteral("on_bell"), 7);
    host->dispatch(QStringLiteral("on_focus"), 7);
    EXPECT_LT(clock.elapsed(), 2000);
    // The shared tables stop the walk at its limit: the whole result is
    // refused, the valid copy beside them too.
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("cycle"));
    const auto stats = firstDiagnostic();
    EXPECT_EQ(stats[QStringLiteral("handler_errors")].toULongLong(), 1u);
    EXPECT_TRUE(stats[QStringLiteral("last_error")].toString().contains(QStringLiteral("result too large")))
        << stats[QStringLiteral("last_error")].toString().toStdString();
}

TEST_F(ScriptHostTest, TurningScriptsOffFromAnEffectIsSafe)
{
    WRITE(user, QStringLiteral("first.luau"),
          "return {on_bell = function() return {afterglow.copy('off'), afterglow.copy('after')} end}");
    WRITE(user, QStringLiteral("second.luau"), "return {on_bell = function() return afterglow.copy('second') end}");
    // A reload_config action that turns scripting off runs inside the call.
    applyHook = [this](const QVariantMap& e) {
        if (e[QStringLiteral("text")] == QLatin1String("off"))
            host->setEnabled(false);
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_TRUE(host->scriptIds().isEmpty());
    EXPECT_FALSE(host->isEnabled());
    QStringList texts;
    for (const auto& e : rec.applied)
        texts << e[QStringLiteral("text")].toString();
    // The effect that turned scripting off applied, and nothing after it.
    EXPECT_EQ(texts, QStringList{QStringLiteral("off")});
    applyHook = {};
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds().size(), 2);
}

TEST_F(ScriptHostTest, TurningScriptsOffDuringAScanWaitsForTheScan)
{
    WRITE(user, QStringLiteral("loader.luau"), "return {on_load = function() return afterglow.copy('off') end}");
    applyHook = [this](const QVariantMap& e) {
        if (e[QStringLiteral("text")] == QLatin1String("off"))
            host->setEnabled(false);
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true); // on_load runs inside the directory set's own scan
    EXPECT_FALSE(host->isEnabled());
    ASSERT_TRUE(await([&] {
        return host->scriptIds().isEmpty();
    }));
    applyHook = {};
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("loader")});
}

TEST_F(ScriptHostTest, PackageManifestChangesReplaceTheInstance)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("ripples/shaders/rings"))));
    auto manifest = [&](int number) {
        WRITE(user, QStringLiteral("ripples/package.json"),
              QStringLiteral(R"({"id":"ripples","version":"1.0.0","api_version":1,"entry":"main",
            "modules":{"main":"init.luau"},"shaders":{"path":"shaders"},"pulses":{"ripple":%1}})")
                  .arg(number)
                  .toUtf8());
    };
    WRITE(user, QStringLiteral("ripples/shaders/rings/metadata.json"),
          R"({"id":"ripples.rings","name":"Rings","fragmentShader":"effect.frag"})");
    WRITE(user, QStringLiteral("ripples/init.luau"),
          "return { on_bell = function(ev) return afterglow.pulse(ev.pane, 'ripple') end }");
    ASSERT_NO_FATAL_FAILURE(manifest(7));
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_NO_FATAL_FAILURE(manifest(9));
    host->reload();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[0][QStringLiteral("effect")], QStringLiteral("7"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("effect")], QStringLiteral("9"));
}

TEST_F(ScriptHostTest, EventsHaveACallbackBudgetAndNoSnapshotWithoutAHandler)
{
    WRITE(user, QStringLiteral("titles.luau"), "return {on_title = function() return nil end}");
    host->setEnabled(true);
    const int before = snapshots;
    for (int i = 0; i < 10; ++i)
        host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_EQ(snapshots, before); // nobody handles on_bell
    for (int i = 0; i < ScriptHost::MaxCallbacksPerSecond + 6; ++i)
        host->dispatch(QStringLiteral("on_title"), 7);
    ASSERT_FALSE(host->diagnostics().isEmpty());
    const auto stats = firstDiagnostic();
    EXPECT_EQ(stats[QStringLiteral("calls")].toULongLong(), quint64(ScriptHost::MaxCallbacksPerSecond));
    EXPECT_EQ(stats[QStringLiteral("dropped_callbacks")].toULongLong(), 6u);
}

TEST_F(ScriptHostTest, EventsOverTheCallbackBudgetBuildNoSnapshot)
{
    WRITE(user, QStringLiteral("titles.luau"), "return {on_title = function() return nil end}");
    host->setEnabled(true);
    for (int i = 0; i < ScriptHost::MaxCallbacksPerSecond; ++i)
        host->dispatch(QStringLiteral("on_title"), 7);
    // A dropped event costs no snapshot: each one reads every pane's directory and process.
    const int before = snapshots;
    for (int i = 0; i < 10; ++i)
        host->dispatch(QStringLiteral("on_title"), 7);
    EXPECT_EQ(snapshots, before);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(), 10u);
}

TEST_F(ScriptHostTest, RuntimeDisableWithdrawsPackageShadersAndCommands)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("broken/shaders/wall"))));
    WRITE(user, QStringLiteral("broken/package.json"),
          R"({"id":"broken","version":"1.0.0","api_version":1,"entry":"main",
        "modules":{"main":"init.luau"},"shaders":{"path":"shaders"},"commands":{"go":{"summary":"go"}}})");
    WRITE(user, QStringLiteral("broken/shaders/wall/metadata.json"),
          R"({"id":"broken.wall","name":"Wall","fragmentShader":"effect.frag"})");
    WRITE(user, QStringLiteral("broken/init.luau"), R"(
return {run_command = function() end, on_bell = function() error("broken") end}
)");
    QList<QMap<QString, QString>> announced;
    QObject::connect(host.get(), &ScriptHost::packageShadersChanged, host.get(),
                     [&](const QMap<QString, QString>& dirs) {
                         announced << dirs;
                     });
    int commandChanges = 0;
    QObject::connect(host.get(), &ScriptHost::commandsChanged, host.get(), [&] {
        ++commandChanges;
    });
    host->setEnabled(true);
    ASSERT_EQ(announced.size(), 1);
    EXPECT_TRUE(announced[0].contains(QStringLiteral("broken")));
    for (int i = 0; i < ScriptHost::MaxFailures; ++i)
        host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_TRUE(host->isDisabled(QStringLiteral("broken")));
    ASSERT_EQ(announced.size(), 2);
    EXPECT_TRUE(announced[1].isEmpty());
    EXPECT_EQ(commandChanges, 2); // loaded, then withdrawn
}

TEST_F(ScriptHostTest, PackageShadersExistBeforeOnLoadEffects)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("early/shaders/wall"))));
    WRITE(user, QStringLiteral("early/package.json"), R"({"id":"early","version":"1.0.0","api_version":1,"entry":"main",
        "modules":{"main":"init.luau"},"shaders":{"path":"shaders"}})");
    WRITE(user, QStringLiteral("early/shaders/wall/metadata.json"),
          R"({"id":"early.wall","name":"Wall","fragmentShader":"effect.frag"})");
    WRITE(user, QStringLiteral("early/init.luau"), "return {on_load = function() return afterglow.copy('loaded') end}");
    QStringList published;
    QObject::connect(host.get(), &ScriptHost::packageShadersChanged, host.get(),
                     [&](const QMap<QString, QString>& dirs) {
                         published = dirs.keys();
                     });
    bool seen = false;
    applyHook = [&](const QVariantMap& e) {
        if (e[QStringLiteral("text")] == QLatin1String("loaded"))
            seen = published.contains(QStringLiteral("early"));
        return ScriptHost::EffectResult{};
    };
    host->setEnabled(true);
    EXPECT_TRUE(seen);
}

TEST_F(ScriptHostTest, PackageErrorsNameTheModuleFileAndLine)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("lines"))));
    WRITE(user, QStringLiteral("lines/package.json"), R"({"id":"lines","version":"1.0.0","api_version":1,"entry":"main",
        "modules":{"main":"init.luau","util":"util.luau"}})");
    WRITE(user, QStringLiteral("lines/init.luau"),
          "local util = require('util')\nreturn {on_bell = function() util.fail() end}");
    WRITE(user, QStringLiteral("lines/util.luau"),
          "local u = {}\nfunction u.fail()\n    error('deliberate')\nend\nreturn u");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_FALSE(host->diagnostics().isEmpty());
    const auto error = firstDiagnostic()[QStringLiteral("last_error")].toString();
    EXPECT_TRUE(error.contains(QStringLiteral("util.luau:3:"))) << error.toStdString();
    EXPECT_FALSE(error.contains(QStringLiteral("package.json:")));
}

TEST_F(ScriptHostTest, PackageModulesTakeVarargsAndCannotReplaceTheLoader)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("loader"))));
    WRITE(user, QStringLiteral("loader/package.json"),
          R"({"id":"loader","version":"1.0.0","api_version":1,"entry":"main",
        "modules":{"main":"init.luau","util":"util.luau"}})");
    // A forgotten "local" must not reach the loader's own variables.
    WRITE(user, QStringLiteral("loader/util.luau"),
          "local name = ...\ncache = {}\nfunction load() return {} end\nreturn {value = 1}");
    WRITE(user, QStringLiteral("loader/init.luau"), R"(
local a, b = require("util"), require("util")
assert(a == b and a.value == 1)
return {on_bell = function() return afterglow.copy(tostring(require("util") == a)) end}
)");
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("loader")});
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("true"));
}

TEST_F(ScriptHostTest, ForgedAwaitIdsCannotResumeAFlowEarly)
{
    WRITE(user, QStringLiteral("forged.luau"), R"(
return {
    on_bell = function(ev)
        local reply = afterglow.await(afterglow.prompt(ev.pane, "Name"))
        return afterglow.copy(reply and reply.text or "nothing")
    end,
    on_focus = function(ev)
        return {afterglow.request("afterglow.await:1:99", afterglow.focus(ev.pane)),
                afterglow.request("afterglow.await:1:0", afterglow.focus(ev.pane)),
                afterglow.request("afterglow.await:1:1", afterglow.focus(ev.pane))}
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(bool(pendingReply));
    rec.results.clear();
    host->dispatch(QStringLiteral("on_focus"), 7);
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    for (const auto& e : rec.applied)
        EXPECT_NE(e[QStringLiteral("kind")], QStringLiteral("copy"));
    // Not given in the call that registered the flow: refused, and with no result.
    ASSERT_EQ(rec.results.size(), 3);
    for (const auto& [effect, error] : std::as_const(rec.results))
        EXPECT_TRUE(error.contains(QStringLiteral("belong to afterglow.await")));
    pendingReply({{}, {{QStringLiteral("text"), QStringLiteral("real")}}, {}});
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty() && rec.applied.last()[QStringLiteral("kind")] == QLatin1String("copy");
    }));
    EXPECT_EQ(rec.applied.last()[QStringLiteral("text")], QStringLiteral("real"));
}

TEST_F(ScriptHostTest, EventsWithoutAPaneHaveNoPaneAndClosedPanesKeepTheirId)
{
    WRITE(user, QStringLiteral("panes.luau"), R"(
return {
    on_config_changed = function(ev) return afterglow.copy(ev.pane == nil and "none" or "fake") end,
    on_bell = function() return afterglow.timer("later", 5) end,
    on_timer = function(ev) return afterglow.log("pane " .. tostring(ev.pane and ev.pane.id)) end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_config_changed"), 0);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("none"));
    host->dispatch(QStringLiteral("on_bell"), 8);
    paneState.remove(8); // closes before the timer fires
    ASSERT_TRUE(await([&] {
        return std::any_of(rec.results.begin(), rec.results.end(), [](const auto& r) {
            return r.first[QStringLiteral("message")] == QLatin1String("pane 8");
        });
    }));
}

TEST_F(ScriptHostTest, UnchangedCommandListsAnnounceNothing)
{
    WRITE(user, QStringLiteral("dynamic.luau"), R"(
return {
    run_command = function() end,
    on_bell = function() return afterglow.set_commands({one = {summary = "One"}}) end,
}
)");
    host->setEnabled(true);
    int changes = 0;
    QObject::connect(host.get(), &ScriptHost::commandsChanged, host.get(), [&] {
        ++changes;
    });
    host->dispatch(QStringLiteral("on_bell"), 7);
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_EQ(changes, 1);
}

TEST_F(ScriptHostTest, SetCommandsFollowsTheManifestRules)
{
    // The same shape as the manifest's commands: names to their fields.
    WRITE(user, QStringLiteral("dynamic.luau"),
          QStringLiteral(R"(
local lists = {
    -- Each field its own value, so that two fields swapped show.
    {extra = {summary = "Extra summary", usage = "X", palette = "Extra", stdin = true, remote = false},
     far = {summary = "Far", stdin = false, remote = true}},
    {fixed = {summary = "Clash"}},
    {["-dash"] = {summary = "x"}},
    {["bad name"] = {summary = "x"}},
    {nosummary = {usage = "X"}},
    {x = {summary = "x", title = "y"}},
    {blank = {summary = "  "}},
    "not a table",
    {{name = "listed", summary = "A list, not a table of names"}},
    {y = {summary = "x", remote = 1}},
}
local function many(count)
    local out = {}
    for i = 1, count do out["m" .. i] = {summary = "x"} end
    return out
end
return {
    metadata = {commands = {fixed = {summary = "Fixed"}}},
    run_command = function() end,
    on_bell = function(ev) return afterglow.set_commands(lists[ev.pane.id - 6]) end,
    -- With the manifest's one, %1 more is over the limit, and one fewer is at it.
    on_focus = function() return afterglow.set_commands(many(%1)) end,
    on_command_started = function() return afterglow.set_commands(many(%1 - 1)) end,
    on_title = function() return afterglow.set_commands({}) end,
}
)")
              .arg(MaxScriptCommands)
              .toUtf8());
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    auto tokens = [this] {
        QStringList out;
        for (const ScriptCommand& c : host->commands())
            out << c.token();
        return out;
    };
    ASSERT_EQ(
        tokens(),
        (QStringList{QStringLiteral("dynamic.fixed"), QStringLiteral("dynamic.extra"), QStringLiteral("dynamic.far")}));
    EXPECT_FALSE(host->commands()[0].runtime);
    const ScriptCommand extra = host->commands()[1];
    EXPECT_TRUE(extra.runtime);
    EXPECT_TRUE(extra.input);
    EXPECT_FALSE(extra.remote);
    EXPECT_EQ(extra.summary, QStringLiteral("Extra summary"));
    EXPECT_EQ(extra.usage, QStringLiteral("X"));
    EXPECT_EQ(extra.palette, QStringLiteral("Extra"));
    const ScriptCommand far = host->commands()[2];
    EXPECT_TRUE(far.runtime);
    EXPECT_FALSE(far.input);
    EXPECT_TRUE(far.remote);
    EXPECT_EQ(far.summary, QStringLiteral("Far"));
    EXPECT_TRUE(far.usage.isEmpty());
    EXPECT_TRUE(far.palette.isEmpty());
    const std::pair<int, const char*> refused[] = {{2, "Command fixed is in the manifest already"},
                                                   {3, "must not start with -"},
                                                   {4, "must be 1 to 64"},
                                                   {5, "needs a summary"},
                                                   {6, "unknown field title"},
                                                   {7, "needs a summary"},
                                                   {8, "must map command names"},
                                                   {9, "must map command names"},
                                                   {10, "remote must be a boolean"}};
    for (const auto& [index, error] : refused) {
        const quint32 pane = quint32(6 + index);
        paneState.insert(pane, paneState.value(7));
        paneState[pane][QStringLiteral("id")] = pane;
        rec.results.clear();
        host->dispatch(QStringLiteral("on_bell"), pane);
        EXPECT_EQ(rec.results.size(), 1) << index;
        if (rec.results.size() != 1)
            continue;
        EXPECT_TRUE(rec.results[0].second.contains(QLatin1String(error)))
            << index << " " << rec.results[0].second.toStdString();
    }
    // The refused lists changed nothing.
    EXPECT_EQ(
        tokens(),
        (QStringList{QStringLiteral("dynamic.fixed"), QStringLiteral("dynamic.extra"), QStringLiteral("dynamic.far")}));
    rec.results.clear();
    host->dispatch(QStringLiteral("on_focus"), 7);
    ASSERT_EQ(rec.results.size(), 1);
    EXPECT_EQ(rec.results[0].second, QStringLiteral("A script has at most %1 commands").arg(MaxScriptCommands));
    rec.results.clear();
    host->dispatch(QStringLiteral("on_command_started"), 7);
    ASSERT_EQ(rec.results.size(), 1);
    EXPECT_TRUE(rec.results[0].second.isEmpty()) << rec.results[0].second.toStdString();
    EXPECT_EQ(host->commands().size(), MaxScriptCommands);
    // An empty table keeps the manifest's.
    host->dispatch(QStringLiteral("on_title"), 7);
    EXPECT_EQ(tokens(), QStringList{QStringLiteral("dynamic.fixed")});
}

namespace {

/// Commands for the run tests. "wait" writes "a" and then sleeps, so it is
/// still running when the call that started it returns.
const QByteArray RunScript = R"(
return {
    metadata = { commands = {
        greet = { summary = "Greet", usage = "[NAME]", palette = "Greet someone" },
        read = { summary = "Read stdin", stdin = true },
        noinput = { summary = "No stdin" },
        wait = { summary = "Wait, then print" },
        fail = { summary = "Fail" },
        later = { summary = "Fail after a wait" },
        spin = { summary = "Never return" },
        loud = { summary = "Print a lot" },
        status = { summary = "Exit without output" },
        forge = { summary = "Forge the end of another run" },
        twolines = { summary = "Two lines on stderr" },
        noisy = { summary = "Print a lot on stderr" },
        lines = { summary = "Print each line, and wait until it has gone" },
    } },
    run_command = function(command, ev)
        if command == "greet" then
            return {
                afterglow.output(ev, "hello " .. (ev.args[1] or "world") .. " in " .. ev.cwd .. " from " .. ev.source
                    .. " on " .. tostring(ev.pane and ev.pane.id) .. "\n"),
                afterglow.output_error(ev.run, "careful\n"),
                afterglow.exit(ev, 3),
            }
        elseif command == "read" or command == "noinput" then
            return afterglow.output(ev, "got " .. tostring(ev.stdin))
        elseif command == "wait" then
            assert(afterglow.await(afterglow.output(ev, "a")))
            afterglow.sleep(tonumber(ev.args[1]) or 10)
            local results = afterglow.await_all({ afterglow.output(ev, "b"), afterglow.output_error(ev, "c") })
            assert(results[1].ok and results[2].ok)
            return afterglow.exit(ev, 5)
        elseif command == "fail" then
            error("broken on purpose")
        elseif command == "later" then
            afterglow.sleep(5)
            error("broken after a wait")
        elseif command == "spin" then
            while true do end
        elseif command == "loud" then
            return afterglow.output(ev, string.rep("x", 100))
        elseif command == "status" then
            return afterglow.exit(ev, 4)
        elseif command == "forge" then
            return { __run_done = ev.args[1], result = afterglow.output(ev, "forged") }
        elseif command == "twolines" then
            return afterglow.output_error(ev, "first\nsecond\n")
        elseif command == "noisy" then
            return afterglow.output_error(ev, string.rep("e", 100))
        elseif command == "lines" then
            for i = 1, tonumber(ev.args[1]) do
                assert(afterglow.await(afterglow.output(ev, "x")))
            end
            return afterglow.exit(ev, 0)
        end
    end,
}
)";

} // namespace

TEST_F(ScriptHostTest, ARemoteHostRunsOnlyTheCommandsThatDeclareRemote)
{
    WRITE(user, QStringLiteral("far.luau"), R"(
return {
    metadata = { commands = {
        here = { summary = "Local only" },
        there = { summary = "From remote hosts too", remote = true },
    } },
    -- The commands of set_commands follow the same rule.
    on_bell = function()
        return afterglow.set_commands({
            late = { summary = "Added, from remote hosts too", remote = true },
            near = { summary = "Added, local only" },
        })
    end,
    run_command = function(command, ev)
        -- "none" with no ev.remote, so that a table without its host shows.
        local remote = ev.remote == nil and "none" or "host=" .. tostring(ev.remote.host)
        return afterglow.output(ev, command .. " " .. ev.source .. " " .. remote .. " " .. ev.cwd .. "\n")
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    const auto commands = host->commands();
    ASSERT_EQ(commands.size(), 4);
    EXPECT_FALSE(commands[0].remote); // here
    EXPECT_TRUE(commands[1].remote); // there
    EXPECT_TRUE(commands[2].runtime && commands[2].remote); // late
    EXPECT_TRUE(commands[3].runtime && !commands[3].remote); // near

    // A run that starts: its handle, its output, no error and status 0.
    const auto run = [&](const QString& command, const QString& source, const QString& remoteHost) {
        Client& client = newClient();
        QString error;
        EXPECT_NE(startRequest({QStringLiteral("far"),
                                command,
                                {},
                                QStringLiteral("/home/far/src"),
                                7,
                                std::nullopt,
                                source,
                                remoteHost},
                               client, &error),
                  0u)
            << error.toStdString();
        EXPECT_EQ(client.status, 0) << command.toStdString() << ": " << client.err.toStdString();
        EXPECT_TRUE(client.err.isEmpty()) << client.err.toStdString();
        return client.out;
    };
    // The cwd is the remote host's, as text.
    EXPECT_EQ(run(QStringLiteral("there"), QStringLiteral("remote"), QStringLiteral("box")),
              QStringLiteral("there remote host=box /home/far/src\n"));
    EXPECT_EQ(run(QStringLiteral("there"), QStringLiteral("shell"), QStringLiteral("")),
              QStringLiteral("there shell none /home/far/src\n"));
    // A host goes with the remote source only.
    EXPECT_EQ(run(QStringLiteral("there"), QStringLiteral("shell"), QStringLiteral("box")),
              QStringLiteral("there shell none /home/far/src\n"));
    EXPECT_EQ(run(QStringLiteral("here"), QStringLiteral("shell"), QStringLiteral("")),
              QStringLiteral("here shell none /home/far/src\n"));
    EXPECT_EQ(run(QStringLiteral("late"), QStringLiteral("remote"), QStringLiteral("box")),
              QStringLiteral("late remote host=box /home/far/src\n"));
    EXPECT_EQ(run(QStringLiteral("near"), QStringLiteral("shell"), QStringLiteral("")),
              QStringLiteral("near shell none /home/far/src\n"));
    // For a remote host, a command without remote does not exist.
    for (const char* command : {"here", "near"}) {
        SCOPED_TRACE(command);
        Client& client = newClient();
        QString error;
        bool unknown = false;
        EXPECT_EQ(startRequest({QStringLiteral("far"),
                                QString::fromLatin1(command),
                                {},
                                QStringLiteral("/home/far/src"),
                                7,
                                std::nullopt,
                                QStringLiteral("remote"),
                                QStringLiteral("box")},
                               client, &error, &unknown),
                  0u);
        EXPECT_TRUE(unknown);
        EXPECT_EQ(error, QStringLiteral("No command %1 in far").arg(QLatin1String(command)));
        EXPECT_TRUE(client.out.isEmpty());
        EXPECT_FALSE(client.status);
    }
}

TEST_F(ScriptHostTest, CommandRunGetsItsEventAndWritesItsOutput)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    Client& greet = newClient();
    ASSERT_NE(start(QStringLiteral("cmds"), QStringLiteral("greet"), greet, {QStringLiteral("you")}), 0u);
    // A handler that does not wait ends its run before startCommand returns.
    EXPECT_EQ(greet.out, QStringLiteral("hello you in /work from shell on 7\n"));
    EXPECT_EQ(greet.err, QStringLiteral("careful\n"));
    EXPECT_EQ(greet.status, 3);

    // A run with a client tells it, not the window.
    EXPECT_TRUE(notices.isEmpty());

    Client& read = newClient();
    Client& noStdin = newClient();
    Client& emptyInput = newClient();
    Client& noinput = newClient();
    Client& nopane = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("read"), read, {}, 7, QStringLiteral("line one\n"));
    EXPECT_EQ(read.out, QStringLiteral("got line one\n"));
    start(QStringLiteral("cmds"), QStringLiteral("read"), noStdin);
    EXPECT_EQ(noStdin.out, QStringLiteral("got nil"));
    // An empty stdin is a stdin: the client sent its end.
    start(QStringLiteral("cmds"), QStringLiteral("read"), emptyInput, {}, 7, QString());
    EXPECT_EQ(emptyInput.out, QStringLiteral("got "));
    // A command without stdin never gets the client's.
    start(QStringLiteral("cmds"), QStringLiteral("noinput"), noinput, {}, 7, QStringLiteral("secret"));
    EXPECT_EQ(noinput.out, QStringLiteral("got nil"));
    // Without a pane, the event has none, and the directory is the client's.
    start(QStringLiteral("cmds"), QStringLiteral("greet"), nopane, {}, 0);
    EXPECT_EQ(nopane.out, QStringLiteral("hello world in /work from shell on nil\n"));
    // A client with no directory gets the pane's, and with no pane either, none.
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/pane");
    Client& paneDir = newClient();
    Client& noDir = newClient();
    ScriptHost::CommandSink paneSink, noSink;
    paneSink.output = [c = &paneDir](const QString& text, std::function<void(bool)> sent) {
        c->out += text;
        sent(true);
        return true;
    };
    paneSink.finished = [c = &paneDir](int status) {
        c->status = status;
    };
    noSink.output = [c = &noDir](const QString& text, std::function<void(bool)> sent) {
        c->out += text;
        sent(true);
        return true;
    };
    noSink.finished = [c = &noDir](int status) {
        c->status = status;
    };
    host->startCommand(
        {QStringLiteral("cmds"), QStringLiteral("greet"), {}, {}, 7, std::nullopt, QStringLiteral("shell"), {}},
        std::move(paneSink), nullptr);
    host->startCommand(
        {QStringLiteral("cmds"), QStringLiteral("greet"), {}, {}, 0, std::nullopt, QStringLiteral("shell"), {}},
        std::move(noSink), nullptr);
    EXPECT_EQ(paneDir.out, QStringLiteral("hello world in /pane from shell on 7\n"));
    EXPECT_EQ(noDir.out, QStringLiteral("hello world in  from shell on nil\n"));

    Client& none = newClient();
    QString error;
    bool unknown = false;
    EXPECT_EQ(start(QStringLiteral("cmds"), QStringLiteral("nope"), none, {}, 7, std::nullopt, &error, &unknown), 0u);
    EXPECT_TRUE(unknown);
    EXPECT_EQ(error, QStringLiteral("No command nope in cmds"));
    unknown = false;
    EXPECT_EQ(start(QStringLiteral("other"), QStringLiteral("greet"), none, {}, 7, std::nullopt, &error, &unknown), 0u);
    EXPECT_TRUE(unknown);
    // At the argument limits a run starts; past them it does not.
    QStringList most;
    for (int i = 0; i < ScriptHost::MaxCommandArgs; ++i)
        most << QStringLiteral("x");
    Client& full = newClient();
    Client& longest = newClient();
    EXPECT_NE(start(QStringLiteral("cmds"), QStringLiteral("greet"), full, most), 0u);
    EXPECT_EQ(full.status, 3);
    EXPECT_NE(start(QStringLiteral("cmds"), QStringLiteral("greet"), longest,
                    {QString(ScriptHost::MaxCommandArgLength, QLatin1Char('x'))}),
              0u);
    EXPECT_EQ(longest.status, 3);
    QStringList tooMany = most;
    tooMany << QStringLiteral("x");
    EXPECT_EQ(start(QStringLiteral("cmds"), QStringLiteral("greet"), none, tooMany, 7, std::nullopt, &error, &unknown),
              0u);
    EXPECT_FALSE(unknown);
    EXPECT_EQ(error, QStringLiteral("A command takes at most %1 arguments").arg(ScriptHost::MaxCommandArgs));
    EXPECT_EQ(start(QStringLiteral("cmds"), QStringLiteral("greet"), none,
                    {QString(ScriptHost::MaxCommandArgLength + 1, QLatin1Char('x'))}, 7, std::nullopt, &error),
              0u);
    EXPECT_EQ(error,
              QStringLiteral("A command argument has at most %1 UTF-16 units").arg(ScriptHost::MaxCommandArgLength));
    // A token without a dot names no command.
    EXPECT_EQ(host->runCommand(QStringLiteral("cmds"), 7, QStringLiteral("palette")),
              QStringLiteral("A script command is <script id>.<command>, not cmds"));
    EXPECT_FALSE(none.status);
}

TEST_F(ScriptHostTest, CommandRunWithNoClientShowsItsErrorsAsANotification)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    // The palette's run has no client: stdout is dropped, stderr shows.
    ASSERT_TRUE(run(QStringLiteral("cmds.greet"), 7));
    ASSERT_EQ(notices.size(), 1);
    EXPECT_EQ(notices[0].pane, 7u);
    EXPECT_EQ(notices[0].title, QStringLiteral("Greet someone"));
    EXPECT_EQ(notices[0].body, QStringLiteral("careful"));
    // A non-zero status with no stderr names the status, under "<script> <command>".
    ASSERT_TRUE(run(QStringLiteral("cmds.status"), 7));
    ASSERT_EQ(notices.size(), 2);
    EXPECT_EQ(notices[1].title, QStringLiteral("cmds status"));
    EXPECT_EQ(notices[1].body, QStringLiteral("Exited with status 4"));
    // With no pane (a palette with no focused pane), the notice names pane 0:
    // a desktop notification that belongs to no pane.
    ASSERT_TRUE(run(QStringLiteral("cmds.status"), 0));
    ASSERT_EQ(notices.size(), 3);
    EXPECT_EQ(notices[2].pane, 0u);
    EXPECT_EQ(notices[2].body, QStringLiteral("Exited with status 4"));
    // Success with no stderr is silent.
    ASSERT_TRUE(run(QStringLiteral("cmds.loud"), 7));
    EXPECT_EQ(notices.size(), 3);
    EXPECT_TRUE(rec.applied.isEmpty());
    EXPECT_FALSE(run(QStringLiteral("cmds.nope"), 7));
    // The notice keeps the lines of stderr.
    ASSERT_TRUE(run(QStringLiteral("cmds.twolines"), 7));
    ASSERT_EQ(notices.size(), 4);
    EXPECT_EQ(notices[3].body, QStringLiteral("first\nsecond"));

    // The dropped stdout costs nothing of the output limit; stderr does.
    ScriptHost::CommandLimits limits;
    limits.outputBytes = 50;
    limits.timeoutMs = 50;
    host->setCommandLimits(limits);
    notices.clear();
    ASSERT_TRUE(run(QStringLiteral("cmds.loud"), 7));
    EXPECT_TRUE(notices.isEmpty()) << notices.value(0).body.toStdString();
    ASSERT_TRUE(run(QStringLiteral("cmds.noisy"), 7));
    ASSERT_EQ(notices.size(), 1);
    EXPECT_TRUE(notices[0].body.contains(QStringLiteral("Scripts.commandOutputLimit")))
        << notices[0].body.toStdString();
    // A run that ends at its time limit says so. A sink with no finished function is a run with no client.
    ASSERT_NE(host->startCommand({QStringLiteral("cmds"),
                                  QStringLiteral("wait"),
                                  {QStringLiteral("400")},
                                  {},
                                  7,
                                  std::nullopt,
                                  QStringLiteral("palette"),
                                  {}},
                                 {}, nullptr),
              0u);
    ASSERT_TRUE(await([&] {
        return notices.size() == 2;
    }));
    EXPECT_TRUE(notices[1].body.contains(QStringLiteral("Scripts.commandTimeout"))) << notices[1].body.toStdString();
}

TEST_F(ScriptHostTest, CommandRunEndsWhenItsWaitingHandlerDoes)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    Client& client = newClient();
    ASSERT_NE(start(QStringLiteral("cmds"), QStringLiteral("wait"), client), 0u);
    EXPECT_EQ(client.out, QStringLiteral("a"));
    EXPECT_FALSE(client.status);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.out, QStringLiteral("ab"));
    EXPECT_EQ(client.err, QStringLiteral("c"));
    EXPECT_EQ(client.status, 5);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("waiting")].toInt(), 0);
}

TEST_F(ScriptHostTest, CommandRunsTimeOutAndCancel)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    ScriptHost::CommandLimits limits;
    limits.timeoutMs = 50;
    host->setCommandLimits(limits);
    Client& slow = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("wait"), slow, {QStringLiteral("400")});
    ASSERT_TRUE(await([&] {
        return slow.status.has_value();
    }));
    EXPECT_EQ(slow.status, ScriptHost::CommandTimedOut);
    EXPECT_TRUE(slow.err.contains(QStringLiteral("Scripts.commandTimeout"))) << slow.err.toStdString();
    // The handler resumed with "cancelled" and returns: nothing waits.
    EXPECT_TRUE(await([&] {
        return firstDiagnostic()[QStringLiteral("waiting")].toInt() == 0;
    }));

    host->setCommandLimits({});
    Client& cancelled = newClient();
    const quint64 handle = start(QStringLiteral("cmds"), QStringLiteral("wait"), cancelled, {QStringLiteral("200")});
    host->cancelCommand(handle, 130);
    EXPECT_EQ(cancelled.status, 130);
    host->cancelCommand(handle, 1); // over already
    EXPECT_EQ(cancelled.status, 130);
    // The handler resumes once, with "cancelled", and its sleep stops: past
    // the sleep's time, no result calls the script again.
    pump();
    const auto calls = firstDiagnostic()[QStringLiteral("calls")].toULongLong();
    await(
        [] {
            return false;
        },
        300);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("calls")].toULongLong(), calls);
    EXPECT_EQ(cancelled.out, QStringLiteral("a"));
    EXPECT_EQ(slow.out, QStringLiteral("a"));
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("handler_errors")].toInt(), 0);
}

TEST_F(ScriptHostTest, AnEndedRunStopsTheSleepsAndProcessesItWaitsFor)
{
    // Every sleep that a script can have, so that the bell's sleep proves a slot came back.
    WRITE(user, QStringLiteral("stops.luau"),
          QStringLiteral(R"(
local log = {}
return {
    metadata = { commands = {
        sleeps = { summary = "Wait for every sleep a script can have" },
        job = { summary = "Wait for a long process" },
        log = { summary = "Print what happened" },
    } },
    run_command = function(command, ev)
        if command == "sleeps" then
            local all = {}
            for i = 1, %1 do all[i] = { kind = "sleep", delay_ms = 60000 } end
            local results = afterglow.await_all(all)
            table.insert(log, "sleeps:" .. results[1].error.code)
        elseif command == "job" then
            local _, err = afterglow.await(afterglow.exec("job", { "/bin/sh", "-c", "sleep 30" }))
            table.insert(log, "job:" .. err.code)
        elseif command == "log" then
            return afterglow.output(ev, table.concat(log, ","))
        end
    end,
    on_bell = function()
        -- Free slots: a sleep, and the task name of the process.
        local _, err = afterglow.sleep(0)
        local started, failed = afterglow.await(afterglow.exec("job", { "/bin/sh", "-c", "true" }))
        table.insert(log, "bell:" .. (err and err.code or "slept") .. ":" .. (started and "started" or failed.code))
        return afterglow.log("bell done")
    end,
}
)")
              .arg(ScriptHost::MaxSleeping)
              .toUtf8());
    host->setEnabled(true);
    if (!childrenListed())
        GTEST_SKIP() << "The kernel has no /proc/PID/task/TID/children";
    Client& sleeps = newClient();
    Client& job = newClient();
    const auto before = children();
    const quint64 first = start(QStringLiteral("stops"), QStringLiteral("sleeps"), sleeps);
    const quint64 second = start(QStringLiteral("stops"), QStringLiteral("job"), job);
    pump();
    EXPECT_FALSE(sleeps.status || job.status);
    ASSERT_TRUE(await([&] {
        return !children().subtract(before).isEmpty();
    }));
    host->cancelCommand(first, 130);
    host->cancelCommand(second, 130);
    // The process was killed, not only forgotten.
    ASSERT_TRUE(await([&] {
        return children().subtract(before).isEmpty();
    }));
    pump();
    host->dispatch(QStringLiteral("on_bell"), 7);
    // One run reads the log, once the bell's handler has returned.
    ASSERT_TRUE(await([&] {
        return std::any_of(rec.results.cbegin(), rec.results.cend(), [](const auto& r) {
            return r.first[QStringLiteral("message")] == QLatin1String("bell done");
        });
    }));
    Client& client = newClient();
    start(QStringLiteral("stops"), QStringLiteral("log"), client);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.out, QStringLiteral("sleeps:cancelled,job:cancelled,bell:slept:started"));
}

TEST_F(ScriptHostTest, ACommandCanAwaitEachLineOfItsOutput)
{
    // Each awaited output is a result, more than the results a second that
    // disable a script: the output limit bounds them instead.
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    const int lines = ScriptHost::MaxResultsPerSecond * 3;
    Client& client = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("lines"), client, {QString::number(lines)});
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.status, 0) << client.err.toStdString();
    EXPECT_EQ(client.out, QString(lines, QLatin1Char('x')));
    EXPECT_FALSE(host->isDisabled(QStringLiteral("cmds")));
}

TEST_F(ScriptHostTest, AnAwaitedOutputWithNoClientCountsTowardTheResults)
{
    // A run with no client drops its stdout at once, so nothing else bounds
    // a handler that awaits it in a loop: it would resume on each pass of
    // the event loop until the run's time limit.
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    const QString lines = QString::number(ScriptHost::MaxResultsPerSecond * 3);
    ASSERT_NE(host->startCommand({QStringLiteral("cmds"),
                                  QStringLiteral("lines"),
                                  {lines},
                                  {},
                                  7,
                                  std::nullopt,
                                  QStringLiteral("palette"),
                                  {}},
                                 {}, nullptr),
              0u);
    ASSERT_TRUE(await([&] {
        return host->isDisabled(QStringLiteral("cmds"));
    }));
    ASSERT_FALSE(notices.isEmpty());
    EXPECT_TRUE(notices.last().body.contains(QStringLiteral("operation results"))) << notices.last().body.toStdString();
}

TEST_F(ScriptHostTest, AnAwaitedOutputToARunThatEndsResolvesAsCancelled)
{
    // A handler that is not the run's waits for output that the client drops.
    WRITE(user, QStringLiteral("outside.luau"), R"(
local run = nil
local got = "none"
return {
    metadata = { commands = { hold = { summary = "Wait" }, got = { summary = "Print the result" } } },
    run_command = function(command, ev)
        if command == "hold" then
            run = ev.run
            afterglow.sleep(60000)
        else
            return afterglow.output(ev, got)
        end
    end,
    on_bell = function()
        local _, err = afterglow.await(afterglow.output(run, "x"))
        got = err and (err.code .. ":" .. err.message) or "sent"
    end,
}
)");
    host->setEnabled(true);
    Client& held = newClient();
    held.hold = true;
    const quint64 handle = start(QStringLiteral("outside"), QStringLiteral("hold"), held);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(held.held.size(), 1);
    host->cancelCommand(handle, 130);
    // The client drops what it had not read.
    held.held.takeFirst()(false);
    pump();
    Client& got = newClient();
    start(QStringLiteral("outside"), QStringLiteral("got"), got);
    EXPECT_EQ(got.out, QStringLiteral("cancelled:The run has ended"));
}

TEST_F(ScriptHostTest, AFailureAfterTheEndOfARunReleasesTheKeyboard)
{
    WRITE(user, QStringLiteral("keys.luau"), R"(
return {
    metadata = { commands = { mode = { summary = "Hold a key mode, then fail after the run ends" } } },
    on_key = function() end,
    run_command = function(command, ev)
        local _, err = afterglow.await(afterglow.key_mode(ev.pane, "Keys"))
        afterglow.sleep(60000)
        error("stopped after the end")
    end,
}
)");
    host->setEnabled(true);
    Client& client = newClient();
    const quint64 handle = start(QStringLiteral("keys"), QStringLiteral("mode"), client);
    pump();
    ASSERT_TRUE(failedOwners.isEmpty());
    host->cancelCommand(handle, 130);
    pump();
    // Not a failure of the script, but whatever it holds must not trap the user.
    EXPECT_EQ(failedOwners.size(), 1);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("handler_errors")].toInt(), 0);
}

TEST_F(ScriptHostTest, CommandRunOfAClientThatLeftIsCancelled)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    Client& client = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("wait"), client, {QStringLiteral("20")});
    EXPECT_EQ(client.out, QStringLiteral("a"));
    client.gone = true;
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.status, 1);
    // The write that found the client gone is refused.
    QStringList errors;
    for (const auto& [effect, error] : std::as_const(rec.results))
        if (effect[QStringLiteral("kind")] == QLatin1String("output"))
            errors << error;
    EXPECT_TRUE(errors.contains(
        QStringLiteral("The run's output could not go to its client: the client left, or too much output waits for "
                       "slow clients")));
}

TEST_F(ScriptHostTest, FailedCommandHandlersEndTheirRunOnStderr)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    Client& fail = newClient();
    Client& later = newClient();
    Client& spin = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("fail"), fail);
    EXPECT_EQ(fail.status, 1);
    EXPECT_TRUE(fail.err.startsWith(QStringLiteral("The command failed: "))) << fail.err.toStdString();
    EXPECT_TRUE(fail.err.contains(QStringLiteral("broken on purpose"))) << fail.err.toStdString();
    start(QStringLiteral("cmds"), QStringLiteral("later"), later);
    EXPECT_FALSE(later.status);
    ASSERT_TRUE(await([&] {
        return later.status.has_value();
    }));
    EXPECT_EQ(later.status, 1);
    EXPECT_TRUE(later.err.startsWith(QStringLiteral("The command failed after a wait: "))) << later.err.toStdString();
    EXPECT_TRUE(later.err.contains(QStringLiteral("broken after a wait"))) << later.err.toStdString();
    start(QStringLiteral("cmds"), QStringLiteral("spin"), spin);
    EXPECT_EQ(spin.status, 1);
    EXPECT_TRUE(
        spin.err.contains(QStringLiteral("used more than %1 ms of CPU time").arg(ScriptHost::CommandCallTimeoutMs)))
        << spin.err.toStdString();
}

TEST_F(ScriptHostTest, CommandRunsStayWithinTheirLimits)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    ScriptHost::CommandLimits limits;
    limits.runs = 2;
    limits.outputBytes = 50;
    limits.inputBytes = 4;
    host->setCommandLimits(limits);
    Client& one = newClient();
    Client& two = newClient();
    Client& three = newClient();
    const quint64 first = start(QStringLiteral("cmds"), QStringLiteral("wait"), one, {QStringLiteral("200")});
    const quint64 second = start(QStringLiteral("cmds"), QStringLiteral("wait"), two, {QStringLiteral("200")});
    QString error;
    bool unknown = true;
    EXPECT_EQ(start(QStringLiteral("cmds"), QStringLiteral("greet"), three, {}, 7, std::nullopt, &error, &unknown), 0u);
    EXPECT_FALSE(unknown);
    EXPECT_TRUE(error.contains(QStringLiteral("Scripts.commandRunLimit"))) << error.toStdString();
    host->cancelCommand(first, 130);
    EXPECT_NE(start(QStringLiteral("cmds"), QStringLiteral("greet"), three), 0u);
    EXPECT_EQ(three.status, 3);

    Client& loud = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("loud"), loud);
    EXPECT_EQ(loud.status, 1);
    EXPECT_TRUE(loud.out.isEmpty());
    EXPECT_TRUE(loud.err.contains(QStringLiteral("Scripts.commandOutputLimit"))) << loud.err.toStdString();

    // Exactly at the output limit, stdout and stderr together, a run ends well.
    limits.outputBytes = 100;
    host->setCommandLimits(limits);
    Client& exact = newClient();
    Client& both = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("loud"), exact);
    EXPECT_EQ(exact.status, 0);
    EXPECT_EQ(exact.out, QString(100, QLatin1Char('x')));
    limits.outputBytes = 37 + 8; // "hello world in /work from shell on 7\n" and "careful\n"
    host->setCommandLimits(limits);
    start(QStringLiteral("cmds"), QStringLiteral("greet"), both);
    EXPECT_EQ(both.status, 3) << both.err.toStdString();
    limits.outputBytes = 44;
    host->setCommandLimits(limits);
    Client& over = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("greet"), over);
    EXPECT_EQ(over.status, 1);
    EXPECT_TRUE(over.err.endsWith(QStringLiteral("its limit (Scripts.commandOutputLimit)\n")))
        << over.err.toStdString();

    // CommandSocket refuses stdin over Scripts.commandStdinLimit: what arrives is whole.
    Client& read = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("read"), read, {}, 7, QStringLiteral("abcé"));
    EXPECT_EQ(read.out, QStringLiteral("got abcé"));
    // The second run was live all along: the limit refused only the third.
    host->cancelCommand(second, 130);
    EXPECT_EQ(two.status, 130);
}

TEST_F(ScriptHostTest, ARunKeepsTheOutputLimitThatItStartedWith)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    // "wait" prints "a", sleeps, then prints "b", and "c" on stderr.
    ScriptHost::CommandLimits limits;
    limits.outputBytes = 1;
    host->setCommandLimits(limits);
    Client& small = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("wait"), small, {QStringLiteral("20")});
    limits.outputBytes = 100;
    host->setCommandLimits(limits);
    ASSERT_TRUE(await([&] {
        return small.status.has_value();
    }));
    EXPECT_EQ(small.status, 1);
    EXPECT_EQ(small.out, QStringLiteral("a"));
    EXPECT_TRUE(small.err.contains(QStringLiteral("is over 1 bytes"))) << small.err.toStdString();

    Client& large = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("wait"), large, {QStringLiteral("20")});
    limits.outputBytes = 1;
    host->setCommandLimits(limits);
    ASSERT_TRUE(await([&] {
        return large.status.has_value();
    }));
    EXPECT_EQ(large.status, 5) << large.err.toStdString();
    EXPECT_EQ(large.out, QStringLiteral("ab"));
    EXPECT_EQ(large.err, QStringLiteral("c"));
}

TEST_F(ScriptHostTest, ARetiredScriptEndsItsRunsAndWithdrawsItsCommands)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    Client& client = newClient();
    start(QStringLiteral("cmds"), QStringLiteral("wait"), client, {QStringLiteral("300")});
    WRITE(user, QStringLiteral("cmds.luau"),
          "return {metadata = {commands = {other = {summary = 'Other'}}}, run_command = function() end}");
    host->reload();
    EXPECT_EQ(client.status, 1);
    EXPECT_TRUE(client.err.contains(QStringLiteral("The script stopped"))) << client.err.toStdString();
    ASSERT_EQ(host->commands().size(), 1);
    EXPECT_EQ(host->commands()[0].token(), QStringLiteral("cmds.other"));
    QFile::remove(user.filePath(QStringLiteral("cmds.luau")));
    host->reload();
    EXPECT_TRUE(host->commands().isEmpty());
}

TEST_F(ScriptHostTest, ARunThatIsLiveWhenTheHostGoesEndsForItsClient)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    host->setEnabled(true);
    // What every test that ends with a live run does at its teardown: the
    // fixture's clients outlive the host for it.
    Client& client = newClient();
    ASSERT_NE(start(QStringLiteral("cmds"), QStringLiteral("wait"), client, {QStringLiteral("60000")}), 0u);
    ASSERT_FALSE(client.status);
    host.reset();
    EXPECT_EQ(client.status, 1);
    EXPECT_TRUE(client.err.contains(QStringLiteral("The script stopped"))) << client.err.toStdString();
}

TEST_F(ScriptHostTest, ARunEndsOnlyItself)
{
    WRITE(user, QStringLiteral("cmds.luau"), RunScript);
    WRITE(user, QStringLiteral("other.luau"), R"(
return {
    on_bell = function(ev) return { __run_done = ev.target, result = afterglow.copy("x") } end,
    on_focus = function(ev) return afterglow.output(ev.target, "not mine") end,
}
)");
    host->setEnabled(true);
    Client& waiting = newClient();
    Client& forger = newClient();
    const quint64 handle = start(QStringLiteral("cmds"), QStringLiteral("wait"), waiting, {QStringLiteral("100")});
    const QString target = QString::number(handle);
    // Another run's handler cannot end it, and another script cannot write to it.
    start(QStringLiteral("cmds"), QStringLiteral("forge"), forger, {target});
    EXPECT_EQ(forger.status, 0);
    EXPECT_TRUE(forger.out.isEmpty()); // the made-up table is no effect, so its output never applied
    EXPECT_FALSE(waiting.status);
    rec.results.clear();
    host->dispatch(QStringLiteral("on_bell"), 7, {{QStringLiteral("target"), target}});
    host->dispatch(QStringLiteral("on_focus"), 7, {{QStringLiteral("target"), target}});
    EXPECT_FALSE(waiting.status);
    EXPECT_EQ(waiting.out, QStringLiteral("a"));
    ASSERT_EQ(rec.results.size(), 2);
    EXPECT_EQ(rec.results[0].second, QStringLiteral("unknown effect \"\""));
    EXPECT_EQ(rec.results[1].second, QStringLiteral("Run %1 has ended, or is not a run of this script").arg(handle));
    for (const auto& e : std::as_const(rec.applied))
        EXPECT_NE(e[QStringLiteral("kind")], QStringLiteral("copy"));
    ASSERT_TRUE(await([&] {
        return waiting.status.has_value();
    }));
    EXPECT_EQ(waiting.status, 5);
}

TEST_F(ScriptHostTest, PackageCommandsComeFromItsManifest)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("pkg"))));
    WRITE(user, QStringLiteral("pkg/package.json"),
          R"({"id":"pkg","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"},
        "commands":{"go":{"summary":"Go","usage":"WHERE","stdin":true,"remote":true}}})");
    WRITE(user, QStringLiteral("pkg/init.luau"),
          "return {run_command = function(_, ev) return afterglow.output(ev, ev.args[1]) end}");
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("typed"))));
    WRITE(user, QStringLiteral("typed/package.json"),
          R"({"id":"typed","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"},
        "commands":{"go":{"summary":"Go","remote":"yes"}}})");
    WRITE(user, QStringLiteral("typed/init.luau"), "return {run_command = function() end}");
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("meta"))));
    WRITE(user, QStringLiteral("meta/package.json"),
          R"({"id":"meta","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"}})");
    WRITE(user, QStringLiteral("meta/init.luau"),
          "return {metadata = {commands = {go = {summary = 'Go'}}}, run_command = function() end}");
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("pkg")});
    ASSERT_EQ(host->commands().size(), 1);
    EXPECT_EQ(host->commands()[0].token(), QStringLiteral("pkg.go"));
    EXPECT_EQ(host->commands()[0].usage, QStringLiteral("WHERE"));
    EXPECT_TRUE(host->commands()[0].input);
    EXPECT_TRUE(host->commands()[0].remote);
    Client& client = newClient();
    start(QStringLiteral("pkg"), QStringLiteral("go"), client, {QStringLiteral("there")});
    EXPECT_EQ(client.out, QStringLiteral("there"));
    QStringList errors;
    for (const QVariant& d : host->diagnostics())
        errors << d.toMap()[QStringLiteral("error")].toString();
    EXPECT_TRUE(errors.contains(QStringLiteral("A package declares its commands in package.json")));
    EXPECT_TRUE(errors.contains(QStringLiteral("package.json: Command go: remote must be a boolean")))
        << errors.join(QStringLiteral(", ")).toStdString();
    // A change to its commands loads the package again.
    WRITE(user, QStringLiteral("pkg/package.json"),
          R"({"id":"pkg","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"},
        "commands":{"come":{"summary":"Come"}}})");
    host->reload();
    ASSERT_EQ(host->commands().size(), 1);
    EXPECT_EQ(host->commands()[0].token(), QStringLiteral("pkg.come"));
    EXPECT_FALSE(host->commands()[0].remote);
    // remote alone is a change too.
    WRITE(user, QStringLiteral("pkg/package.json"),
          R"({"id":"pkg","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"},
        "commands":{"come":{"summary":"Come","remote":true}}})");
    host->reload();
    ASSERT_EQ(host->commands().size(), 1);
    EXPECT_TRUE(host->commands()[0].remote);
}

namespace {

/// Handlers that wait when their run ends, and clean up after it.
const QByteArray CancelScript = R"(
local busy = false
local cleaned = {}
return {
    metadata = { commands = {
        typo = { summary = "Await a misspelled effect" },
        typofail = { summary = "Fail after a misspelled effect" },
        guarded = { summary = "Ask in a dialog, one at a time" },
        sleeper = { summary = "Sleep inside a pcall" },
        leaver = { summary = "Write after a sleep, inside a pcall" },
        overflow = { summary = "Write past the limit, then open a dialog" },
        sent = { summary = "Wait until the output has gone" },
        cleaned = { summary = "Print what cleaned up" },
    } },
    run_command = function(command, ev)
        if command == "typo" then
            local _, err = afterglow.await({ kind = "list_project" })
            return afterglow.output(ev, err.code .. "\n")
        elseif command == "typofail" then
            afterglow.await({ kind = "list_project" })
            error("after the typo")
        elseif command == "guarded" or command == "sleeper" or command == "leaver" then
            if busy then return afterglow.output(ev, "busy\n") end
            busy = true
            local ok, result, err = pcall(function()
                if command == "sleeper" then return afterglow.sleep(10000) end
                if command == "leaver" then
                    afterglow.sleep(20)
                    return afterglow.await(afterglow.output(ev, "x"))
                end
                return afterglow.await(afterglow.prompt(ev.pane, "Name"))
            end)
            busy = false
            table.insert(cleaned, command .. ":" .. tostring(ok) .. ":" .. tostring(err and err.code))
            -- The run has ended: this goes nowhere, and is no error.
            return { afterglow.output(ev, "too late\n"), afterglow.exit(ev, 9), afterglow.log("cleaned " .. command) }
        elseif command == "overflow" then
            return { afterglow.output(ev, string.rep("x", 100)), afterglow.prompt(ev.pane, "After the limit") }
        elseif command == "sent" then
            assert(afterglow.await(afterglow.output(ev, "a")))
            return afterglow.output(ev, "b")
        elseif command == "cleaned" then
            return afterglow.output(ev, table.concat(cleaned, ","))
        end
    end,
}
)";

} // namespace

TEST_F(ScriptHostTest, AnAwaitedEffectThatIsRefusedResumesItsRun)
{
    WRITE(user, QStringLiteral("cancel.luau"), CancelScript);
    host->setEnabled(true);
    // A misspelled kind is refused at once: its refusal resumes the handler,
    // as that run, so the run ends with it and not at the time limit.
    Client& typo = newClient();
    Client& fail = newClient();
    start(QStringLiteral("cancel"), QStringLiteral("typo"), typo);
    ASSERT_TRUE(await(
        [&] {
            return typo.status.has_value();
        },
        2000));
    EXPECT_EQ(typo.status, 0);
    EXPECT_EQ(typo.out, QStringLiteral("invalid_effect\n"));
    start(QStringLiteral("cancel"), QStringLiteral("typofail"), fail);
    ASSERT_TRUE(await(
        [&] {
            return fail.status.has_value();
        },
        2000));
    EXPECT_EQ(fail.status, 1);
    EXPECT_TRUE(fail.err.contains(QStringLiteral("after the typo"))) << fail.err.toStdString();
}

TEST_F(ScriptHostTest, AnEndedRunResumesItsHandlerOnceWithCancelled)
{
    WRITE(user, QStringLiteral("cancel.luau"), CancelScript);
    host->setEnabled(true);
    Client& first = newClient();
    const quint64 handle = start(QStringLiteral("cancel"), QStringLiteral("guarded"), first);
    ASSERT_TRUE(bool(pendingReply));
    const QString prompt = pendingRequest;
    host->cancelCommand(handle, 130);
    EXPECT_EQ(first.status, 130);
    // The run's dialog closed, and the handler's cleanup ran.
    ASSERT_EQ(closedDialogs.size(), 1);
    EXPECT_EQ(closedDialogs[0], prompt.left(prompt.lastIndexOf(QLatin1Char(':')) + 1));
    EXPECT_FALSE(bool(pendingReply));
    pump();
    EXPECT_TRUE(std::any_of(rec.results.cbegin(), rec.results.cend(), [](const auto& r) {
        return r.first[QStringLiteral("kind")] == QLatin1String("log")
            && r.first[QStringLiteral("message")] == QLatin1String("cleaned guarded") && r.second.isEmpty();
    }));
    Client& report = newClient();
    start(QStringLiteral("cancel"), QStringLiteral("cleaned"), report);
    EXPECT_EQ(report.out, QStringLiteral("guarded:true:cancelled"));
    // Its output and exit after the end went nowhere, with no error.
    EXPECT_EQ(first.out, QStringLiteral(""));
    for (const auto& [effect, error] : std::as_const(rec.results)) {
        if (effect[QStringLiteral("kind")] == QLatin1String("output")
            || effect[QStringLiteral("kind")] == QLatin1String("exit")) {
            EXPECT_TRUE(error.isEmpty()) << error.toStdString();
        }
    }
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("waiting")].toInt(), 0);
    // Its busy flag came back: the next run asks again.
    Client& second = newClient();
    start(QStringLiteral("cancel"), QStringLiteral("guarded"), second);
    EXPECT_EQ(second.out, QStringLiteral(""));
    EXPECT_TRUE(bool(pendingReply));
}

TEST_F(ScriptHostTest, OutputToAnEndedRunFromAnotherHandlerFailsWithNoRun)
{
    WRITE(user, QStringLiteral("late.luau"), R"(
local saved
return {
    metadata = { commands = { hold = { summary = "Wait for a long sleep" } } },
    run_command = function(command, ev)
        saved = ev.run
        afterglow.sleep(10000)
    end,
    on_bell = function(ev)
        return afterglow.output(saved, "late\n")
    end,
}
)");
    host->setEnabled(true);
    Client& client = newClient();
    const quint64 handle = start(QStringLiteral("late"), QStringLiteral("hold"), client);
    pump();
    ASSERT_FALSE(client.status);
    host->cancelCommand(handle, 130);
    EXPECT_EQ(client.status, 130);
    // The run's handler has not resumed yet. Only that handler writes to the
    // ended run with no error: another one is told that the run has ended.
    rec.results.clear();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.results.size(), 1);
    EXPECT_TRUE(rec.results[0].second.contains(QStringLiteral("has ended"))) << rec.results[0].second.toStdString();
    EXPECT_TRUE(client.out.isEmpty());
    pump();
    EXPECT_FALSE(host->isDisabled(QStringLiteral("late")));
}

TEST_F(ScriptHostTest, ATimedOutRunCleansUpAndAClientThatLeftToo)
{
    WRITE(user, QStringLiteral("cancel.luau"), CancelScript);
    host->setEnabled(true);
    ScriptHost::CommandLimits limits;
    limits.timeoutMs = 50;
    host->setCommandLimits(limits);
    Client& sleeper = newClient();
    start(QStringLiteral("cancel"), QStringLiteral("sleeper"), sleeper);
    ASSERT_TRUE(await([&] {
        return sleeper.status.has_value();
    }));
    EXPECT_EQ(sleeper.status, ScriptHost::CommandTimedOut);
    // Its handler resumes with "cancelled" after the call that ended it, and
    // only then clears its busy flag.
    ASSERT_TRUE(await([&] {
        return firstDiagnostic()[QStringLiteral("waiting")].toInt() == 0;
    }));
    host->setCommandLimits({});
    // A client that leaves is found at the next write, which ends the run the same way.
    Client& leaver = newClient();
    start(QStringLiteral("cancel"), QStringLiteral("leaver"), leaver);
    leaver.gone = true;
    ASSERT_TRUE(await([&] {
        return leaver.status.has_value();
    }));
    EXPECT_EQ(leaver.status, 1);
    pump();
    Client& report = newClient();
    start(QStringLiteral("cancel"), QStringLiteral("cleaned"), report);
    EXPECT_EQ(report.out, QStringLiteral("sleeper:true:cancelled,leaver:true:cancelled"));
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("waiting")].toInt(), 0);
}

TEST_F(ScriptHostTest, NoEffectOfARunAppliesAfterItEndsInTheSameList)
{
    WRITE(user, QStringLiteral("cancel.luau"), CancelScript);
    host->setEnabled(true);
    ScriptHost::CommandLimits limits;
    limits.outputBytes = 50;
    host->setCommandLimits(limits);
    Client& overflow = newClient();
    start(QStringLiteral("cancel"), QStringLiteral("overflow"), overflow);
    EXPECT_EQ(overflow.status, 1);
    // The dialog after the output that ended the run did not open.
    EXPECT_FALSE(bool(pendingReply));
    EXPECT_TRUE(rec.owners.isEmpty()); // a prompt would be an owned effect
    for (const auto& [effect, error] : std::as_const(rec.results))
        EXPECT_NE(effect[QStringLiteral("kind")], QStringLiteral("prompt"));
}

TEST_F(ScriptHostTest, AnAwaitedOutputWaitsUntilItsTextHasGone)
{
    WRITE(user, QStringLiteral("cancel.luau"), CancelScript);
    host->setEnabled(true);
    Client& client = newClient();
    client.hold = true;
    start(QStringLiteral("cancel"), QStringLiteral("sent"), client);
    EXPECT_EQ(client.out, QStringLiteral("a"));
    pump(12);
    // The client has not taken it: the handler still waits.
    EXPECT_FALSE(client.status);
    EXPECT_EQ(client.out, QStringLiteral("a"));
    ASSERT_EQ(client.held.size(), 1);
    client.hold = false;
    client.held.takeFirst()(true);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.out, QStringLiteral("ab"));
    EXPECT_EQ(client.status, 0);
}

TEST_F(ScriptHostTest, SceneControlsConfirmsASetWhoseWaitWasCancelled)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("scene-controls")));
    quint64 handle = 0;
    bool cancelNext = false; // cancel the run while it waits for its change
    bool refuseConfirm = false;
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        const QString kind = e[QStringLiteral("kind")].toString();
        if (kind == QLatin1String("shaders")) {
            QVariantList parameters;
            for (const char* id : {"strength", "glow"})
                parameters << QVariantMap{{QStringLiteral("id"), QString::fromLatin1(id)},
                                          {QStringLiteral("name"), QString::fromLatin1(id)},
                                          {QStringLiteral("type"), QStringLiteral("float")},
                                          {QStringLiteral("supported"), true}};
            const QVariantMap shader{{QStringLiteral("instance"), QStringLiteral("bloom-1")},
                                     {QStringLiteral("shader"), QStringLiteral("bloom")},
                                     {QStringLiteral("layer"), QStringLiteral("pane")},
                                     {QStringLiteral("parameters"), parameters},
                                     {QStringLiteral("values"),
                                      QVariantMap{{QStringLiteral("strength"), 1.0}, {QStringLiteral("glow"), 0.0}}}};
            return {{}, {{QStringLiteral("shaders"), QVariantList{shader}}}, {}};
        }
        if (kind == QLatin1String("shader_parameters") && e[QStringLiteral("request_id")] == QLatin1String("confirm")
            && refuseConfirm)
            return {QStringLiteral("refused"), {}, QStringLiteral("operation_failed")};
        if (kind == QLatin1String("shader_parameters") && std::exchange(cancelNext, false))
            host->cancelCommand(handle, 130);
        return {};
    };
    host->setEnabled(true);
    auto set = [&](const QString& name, const QString& value, bool cancel) {
        cancelNext = cancel;
        Client& client = newClient();
        handle = start(QStringLiteral("scene-controls"), QStringLiteral("set"), client, {name, value});
        EXPECT_TRUE(await([&] {
            return client.status.has_value();
        }));
        // The confirm's result comes after the run's end.
        pump();
        return client.status.value_or(-1);
    };
    auto lastValues = [&] {
        for (auto it = rec.applied.crbegin(); it != rec.applied.crend(); ++it)
            if ((*it)[QStringLiteral("kind")] == QLatin1String("shader_parameters"))
                return (*it)[QStringLiteral("values")].toMap();
        return QVariantMap{};
    };
    // The change went out, but its result was lost: the confirm sends it again.
    EXPECT_EQ(set(QStringLiteral("strength"), QStringLiteral("1.5"), true), 130);
    EXPECT_EQ(rec.applied.last()[QStringLiteral("request_id")], QStringLiteral("confirm"));
    // Confirmed, the layer keeps it.
    EXPECT_EQ(set(QStringLiteral("glow"), QStringLiteral("0.5"), false), 0);
    EXPECT_EQ(lastValues(), (QVariantMap{{QStringLiteral("strength"), 1.5}, {QStringLiteral("glow"), 0.5}}));
    // A refused confirm does not keep the value.
    refuseConfirm = true;
    EXPECT_EQ(set(QStringLiteral("strength"), QStringLiteral("3"), true), 130);
    EXPECT_EQ(set(QStringLiteral("glow"), QStringLiteral("0.7"), false), 0);
    EXPECT_EQ(lastValues(), (QVariantMap{{QStringLiteral("strength"), 1.5}, {QStringLiteral("glow"), 0.7}}));
}

// Afterglow took the change, so the layer keeps it, also when the edited pane
// closed before the result came: the tab and its overrides are still there.
TEST_F(ScriptHostTest, SceneControlsKeepsAnAppliedEditWhosePaneClosed)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("scene-controls")));
    const QVariantMap strength{{QStringLiteral("id"), QStringLiteral("strength")},
                               {QStringLiteral("name"), QStringLiteral("Strength")},
                               {QStringLiteral("type"), QStringLiteral("float")},
                               {QStringLiteral("supported"), true}};
    const QVariantMap radius{{QStringLiteral("id"), QStringLiteral("radius")},
                             {QStringLiteral("name"), QStringLiteral("Radius")},
                             {QStringLiteral("type"), QStringLiteral("float")},
                             {QStringLiteral("supported"), true}};
    QList<QVariantMap> sent;
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        const auto kind = e.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("shaders"))
            return {{},
                    {{QStringLiteral("shaders"),
                      QVariantList{QVariantMap{
                          {QStringLiteral("instance"), QStringLiteral("i")},
                          {QStringLiteral("shader"), QStringLiteral("bloom")},
                          {QStringLiteral("layer"), QStringLiteral("pane")},
                          {QStringLiteral("parameters"), QVariantList{strength, radius}},
                          {QStringLiteral("values"),
                           QVariantMap{{QStringLiteral("strength"), 0.1}, {QStringLiteral("radius"), 1}}}}}}},
                    {}};
        if (kind == QLatin1String("shader_parameters")) {
            sent.append(e.value(QStringLiteral("values")).toMap());
            // The pane closes after the change applies: the snapshot of its result has no pane 7.
            if (e.value(QStringLiteral("request_id")) == QLatin1String("applied"))
                paneState.remove(7);
            return {};
        }
        if (kind != QLatin1String("select"))
            return {};
        const auto title = e.value(QStringLiteral("title")).toString();
        if (title == QLatin1String("Select effect"))
            return {{}, {{QStringLiteral("id"), QStringLiteral("i")}}, {}};
        if (title == QLatin1String("Scene controls"))
            return {{}, {{QStringLiteral("id"), QStringLiteral("edit")}}, {}};
        return {{}, {{QStringLiteral("id"), QStringLiteral("strength")}}, {}};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("scene-controls.open"), 7));
    pump(10);
    ASSERT_TRUE(bool(pendingReply));
    pendingReply({{}, {{QStringLiteral("text"), QStringLiteral("0.5")}}, {}});
    pump(10);
    ASSERT_EQ(sent.size(), 1);
    EXPECT_EQ(sent.last(), QVariantMap({{QStringLiteral("strength"), 0.5}}));
    ASSERT_FALSE(paneState.contains(7));
    // Pane 8 is in the same tab: its set sends the layer with the earlier value.
    Client& client = newClient();
    start(QStringLiteral("scene-controls"), QStringLiteral("set"), client,
          {QStringLiteral("radius"), QStringLiteral("2")}, 8);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.status, 0) << client.err.toStdString();
    ASSERT_EQ(sent.size(), 2);
    EXPECT_EQ(sent.last(), QVariantMap({{QStringLiteral("strength"), 0.5}, {QStringLiteral("radius"), 2}}));
}

TEST_F(ScriptHostTest, ExamplePackageCommandsWorkFromTheShell)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-navigator")));
    WRITE(user, QStringLiteral("project-navigator/config.json"), R"({"roots":[],"fd":false,"zoxide":false})");
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("scene-controls")));
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-autosave")));
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        const QString kind = e[QStringLiteral("kind")].toString();
        if (kind == QLatin1String("open_directory"))
            return {{},
                    {{QStringLiteral("window_id"), 3},
                     {QStringLiteral("cwd"), e[QStringLiteral("cwd")]},
                     {QStringLiteral("reused"), false}},
                    {}};
        if (kind == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QVariantList{QStringLiteral("dev")}}}, {}};
        if (kind == QLatin1String("shaders")) {
            const QVariantMap parameter{{QStringLiteral("id"), QStringLiteral("strength")},
                                        {QStringLiteral("name"), QStringLiteral("Strength")},
                                        {QStringLiteral("type"), QStringLiteral("float")},
                                        {QStringLiteral("supported"), true}};
            const QVariantMap shader{{QStringLiteral("instance"), QStringLiteral("bloom-1")},
                                     {QStringLiteral("shader"), QStringLiteral("bloom")},
                                     {QStringLiteral("layer"), QStringLiteral("pane")},
                                     {QStringLiteral("parameters"), QVariantList{parameter}},
                                     {QStringLiteral("values"), QVariantMap{{QStringLiteral("strength"), 1.0}}}};
            return {{}, {{QStringLiteral("shaders"), QVariantList{shader}}}, {}};
        }
        return {};
    };
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds().size(), 3);

    Client& open = newClient();
    start(QStringLiteral("project-navigator"), QStringLiteral("open"), open, {QStringLiteral("repo")});
    ASSERT_TRUE(await([&] {
        return open.status.has_value();
    }));
    EXPECT_EQ(open.status, 0) << open.err.toStdString();
    const auto opened = std::find_if(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e[QStringLiteral("kind")] == QLatin1String("open_directory");
    });
    ASSERT_NE(opened, rec.applied.cend());
    EXPECT_EQ((*opened)[QStringLiteral("cwd")], QStringLiteral("/work/repo"));
    Client& list = newClient();
    start(QStringLiteral("project-navigator"), QStringLiteral("list"), list);
    ASSERT_TRUE(await([&] {
        return list.status.has_value();
    }));
    EXPECT_EQ(list.out, QStringLiteral("recent\t/work/repo\nlayout\tdev\n"));
    Client& usage = newClient();
    start(QStringLiteral("project-navigator"), QStringLiteral("open"), usage);
    ASSERT_TRUE(await([&] {
        return usage.status.has_value();
    }));
    EXPECT_EQ(usage.status, 2);
    EXPECT_TRUE(usage.err.startsWith(QStringLiteral("usage:")));

    Client& get = newClient();
    Client& set = newClient();
    Client& wrong = newClient();
    start(QStringLiteral("scene-controls"), QStringLiteral("get"), get);
    ASSERT_TRUE(await([&] {
        return get.status.has_value();
    }));
    EXPECT_EQ(get.out, QStringLiteral("bloom-1\tstrength\t1\n"));
    rec.applied.clear();
    start(QStringLiteral("scene-controls"), QStringLiteral("set"), set,
          {QStringLiteral("strength"), QStringLiteral("1.5")});
    ASSERT_TRUE(await([&] {
        return set.status.has_value();
    }));
    EXPECT_EQ(set.status, 0) << set.err.toStdString();
    EXPECT_EQ(set.out, QStringLiteral("bloom-1\tstrength\t1.5\n"));
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[1][QStringLiteral("kind")], QStringLiteral("shader_parameters"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("scope")], QStringLiteral("tab"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("values")].toMap()[QStringLiteral("strength")].toDouble(), 1.5);
    start(QStringLiteral("scene-controls"), QStringLiteral("set"), wrong,
          {QStringLiteral("strength"), QStringLiteral("lots")});
    ASSERT_TRUE(await([&] {
        return wrong.status.has_value();
    }));
    EXPECT_EQ(wrong.status, 2);

    Client& save = newClient();
    rec.applied.clear();
    start(QStringLiteral("project-autosave"), QStringLiteral("save"), save, {QStringLiteral("demo")});
    ASSERT_TRUE(await([&] {
        return save.status.has_value();
    }));
    EXPECT_EQ(save.out, QStringLiteral("Saved demo\n"));
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("kind")], QStringLiteral("save_project"));
    EXPECT_EQ(rec.applied[0][QStringLiteral("name")], QStringLiteral("demo"));
    // With no NAME, the window's project: this window has none.
    Client& unnamed = newClient();
    start(QStringLiteral("project-autosave"), QStringLiteral("save"), unnamed);
    ASSERT_TRUE(await([&] {
        return unnamed.status.has_value();
    }));
    EXPECT_EQ(unnamed.status, 1);
    EXPECT_TRUE(unnamed.err.contains(QStringLiteral("Name the project"))) << unnamed.err.toStdString();

    // open DIR LAYOUT opens the directory with that layout.
    Client& layout = newClient();
    rec.applied.clear();
    start(QStringLiteral("project-navigator"), QStringLiteral("open"), layout,
          {QStringLiteral("other"), QStringLiteral("dev")});
    ASSERT_TRUE(await([&] {
        return layout.status.has_value();
    }));
    EXPECT_EQ(layout.status, 0) << layout.err.toStdString();
    const auto withLayout = std::find_if(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e[QStringLiteral("kind")] == QLatin1String("open_directory");
    });
    ASSERT_NE(withLayout, rec.applied.cend());
    EXPECT_EQ((*withLayout)[QStringLiteral("cwd")], QStringLiteral("/work/other"));
    EXPECT_EQ((*withLayout)[QStringLiteral("layout")], QStringLiteral("dev"));

    // get PARAM prints that parameter, and names a missing one.
    Client& one = newClient();
    Client& missing = newClient();
    start(QStringLiteral("scene-controls"), QStringLiteral("get"), one, {QStringLiteral("strength")});
    ASSERT_TRUE(await([&] {
        return one.status.has_value();
    }));
    EXPECT_EQ(one.out, QStringLiteral("bloom-1\tstrength\t1\n"));
    start(QStringLiteral("scene-controls"), QStringLiteral("get"), missing, {QStringLiteral("nope")});
    ASSERT_TRUE(await([&] {
        return missing.status.has_value();
    }));
    EXPECT_NE(missing.status, 0);
    EXPECT_TRUE(missing.err.contains(QStringLiteral("No parameter nope"))) << missing.err.toStdString();
}

TEST_F(ScriptHostTest, EffectChecksRefuseBadShapesBeforeTheHost)
{
    WRITE(user, QStringLiteral("shapes.luau"), R"(
return { on_bell = function(ev)
    return {
        afterglow.select(ev.pane, "Nothing", {}),
        afterglow.read_text(ev.pane, "screen", 0),
        afterglow.read_region(ev.pane, "1", 2 * 1024 * 1024),
        afterglow.read_text(ev.pane, "everything"),
        afterglow.overview_move(ev.pane, 1.5),
        afterglow.overview_move(ev.pane, 0, 7.5),
        afterglow.pulse(ev.pane, "flash", {color = 4.5}),
        afterglow.move_pane(ev.pane),
        afterglow.move_pane(ev.pane, 8, "rigth"),
        afterglow.move_pane(ev.pane, 8, "new-window"),
        afterglow.new_tab(ev.pane, "/tmp\0evil"),
        {nil, afterglow.copy("after a hole")},
        afterglow.split(ev.pane), afterglow.split(ev.pane), afterglow.split(ev.pane),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    QStringList kinds;
    for (const auto& e : rec.applied)
        kinds << e[QStringLiteral("kind")].toString();
    // The refused moves used no structural slot, so all three splits apply.
    EXPECT_EQ(kinds, QStringList({QStringLiteral("split"), QStringLiteral("split"), QStringLiteral("split")}));
    ASSERT_EQ(rec.results.size(), 15);
    // Each for its own rule: a refusal for another reason would pass a check
    // of a non-empty error.
    const char* const reasons[] = {
        "A selector needs at least one item", "max_bytes must be a whole number from 1 to",
        "max_bytes must be a whole number from 1 to",
        ("read_text scope must be screen, scrollback, selection, last-output, first-output-on-screen or "
         "last-visited-output"),
        "overview_move needs a pane or a whole step", "overview_move needs a pane or a whole step",
        "pulse needs 50 to 10000 ms and a palette color",
        // The helper's default placement is right, which needs a target.
        "left, right, up and down need a target pane", "placement must be left, right, up, down, new-tab or new-window",
        "new-window takes no target pane", "cwd must be a string without NUL"};
    for (int i = 0; i < 11; ++i)
        EXPECT_TRUE(rec.results[i].second.contains(QLatin1String(reasons[i])))
            << i << ": " << rec.results[i].second.toStdString();
    EXPECT_EQ(rec.results[11].second, QStringLiteral("unknown effect \"\""));
}

TEST_F(ScriptHostTest, ReadTextTakesEachScope)
{
    WRITE(user, QStringLiteral("scopes.luau"), R"(
return { on_bell = function(ev)
    return {
        afterglow.read_text(ev.pane), afterglow.read_text(ev.pane, "screen"), afterglow.read_text(ev.pane, "scrollback"),
        afterglow.read_text(ev.pane, "selection"), afterglow.read_text(ev.pane, "first-output-on-screen"),
        afterglow.read_text(ev.pane, "last-visited-output"),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    QStringList scopes;
    for (const auto& e : rec.applied)
        scopes << e[QStringLiteral("scope")].toString();
    EXPECT_EQ(scopes,
              QStringList({QStringLiteral("last-output"), QStringLiteral("screen"), QStringLiteral("scrollback"),
                           QStringLiteral("selection"), QStringLiteral("first-output-on-screen"),
                           QStringLiteral("last-visited-output")}));
}

TEST_F(ScriptHostTest, ReadTextBuiltByHandTakesTheHelpersDefaults)
{
    WRITE(user, QStringLiteral("byhand.luau"), R"(
return { on_bell = function(ev)
    return {
        {kind = "read_text", pane = ev.pane.id},
        {kind = "read_text", pane = ev.pane.id, scope = "bad", max_bytes = 0},
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("scope")], QStringLiteral("last-output"));
    EXPECT_EQ(rec.applied[0][QStringLiteral("max_bytes")].toDouble(), 65536.0);
    ASSERT_EQ(rec.results.size(), 2);
    EXPECT_TRUE(rec.results[0].second.isEmpty()) << rec.results[0].second.toStdString();
    // Both fields are wrong: the max_bytes refusal keeps its words.
    EXPECT_TRUE(rec.results[1].second.contains(QLatin1String("max_bytes must be a whole number from 1 to")))
        << rec.results[1].second.toStdString();
}

TEST_F(ScriptHostTest, NilEntriesInReturnedListsAreSkipped)
{
    WRITE(user, QStringLiteral("holes.luau"), R"(
return { on_bell = function(ev)
    local failed = false
    return {failed and afterglow.pulse(ev.pane, "flash") or nil, afterglow.copy("kept")}
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("kept"));
    ASSERT_FALSE(host->diagnostics().isEmpty());
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, ReleasingEffectsWorkWhenTheBudgetIsSpent)
{
    WRITE(user, QStringLiteral("spent.luau"),
          QStringLiteral(R"(
return {
    metadata = {commands = {spend = {summary = "Spend the budget, then write and exit"}}},
    run_command = function(command, ev)
        local out = {}
        for i = 1, %1 do out[i] = afterglow.set_title(ev.pane, "t") end
        table.insert(out, afterglow.output(ev, "out"))
        table.insert(out, afterglow.output_error(ev, "err"))
        table.insert(out, afterglow.exit(ev, 3))
        return out
    end,
    on_bell = function(ev)
        local out = {}
        for i = 1, %1 do out[i] = afterglow.set_title(ev.pane, "t") end
        table.insert(out, afterglow.cancel("nothing"))
        table.insert(out, afterglow.undock(ev.pane, "bar"))
        table.insert(out, afterglow.end_key_mode())
        return out
    end,
}
)")
              .arg(ScriptHost::MaxEffectsPerSecond)
              .toUtf8());
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.results.size(), ScriptHost::MaxEffectsPerSecond + 3);
    EXPECT_TRUE(rec.results[ScriptHost::MaxEffectsPerSecond].second.isEmpty()); // cancel
    EXPECT_TRUE(rec.results[ScriptHost::MaxEffectsPerSecond + 1].second.isEmpty()); // undock
    EXPECT_TRUE(rec.results.last().second.isEmpty()); // end_key_mode
    EXPECT_EQ(rec.applied.last()[QStringLiteral("kind")], QStringLiteral("end_key_mode"));
    // The output of a run and its exit are not counted either.
    Client& client = newClient();
    start(QStringLiteral("spent"), QStringLiteral("spend"), client);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.out, QStringLiteral("out"));
    EXPECT_EQ(client.err, QStringLiteral("err"));
    EXPECT_EQ(client.status, 3);
}

TEST_F(ScriptHostTest, SleepsDoNotSpendTheEffectBudget)
{
    WRITE(user, QStringLiteral("poll.luau"),
          QStringLiteral(R"(
return { on_bell = function(ev)
    local first, second = {}, {}
    for i = 1, 16 do first[i] = afterglow.set_title(ev.pane, "t") end
    for i = 1, %1 do second[i] = afterglow.set_title(ev.pane, "t") end
    afterglow.await_all(first)
    afterglow.await_all(second) -- the effects of this second are spent
    local _, err = afterglow.sleep(0)
    return afterglow.log(err and err.code or "slept")
end }
)")
              .arg(ScriptHost::MaxEffectsPerSecond - 16)
              .toUtf8());
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(await([&] {
        return std::any_of(rec.results.begin(), rec.results.end(), [](const auto& r) {
            return r.first[QStringLiteral("kind")] == QLatin1String("log");
        });
    }));
    for (const auto& r : rec.results) {
        if (r.first[QStringLiteral("kind")] == QLatin1String("sleep")) {
            EXPECT_TRUE(r.second.isEmpty()) << r.second.toStdString();
        }
        if (r.first[QStringLiteral("kind")] == QLatin1String("log")) {
            EXPECT_EQ(r.first[QStringLiteral("message")], QStringLiteral("slept"));
        }
    }
}

TEST_F(ScriptHostTest, BrokenSourcesDoNotRunAgainOnUnrelatedRescans)
{
    WRITE(user, QStringLiteral("spin.luau"), "while true do end\nreturn {}");
    QElapsedTimer clock;
    clock.start();
    host->setEnabled(true); // the module load times out once
    const qint64 timedOut = clock.elapsed();
    WRITE(user, QStringLiteral("other.luau"), "return {}");
    clock.restart();
    host->reload();
    // Loading spin.luau again would take its time limit again.
    EXPECT_LT(clock.elapsed(), timedOut / 2) << timedOut;
    EXPECT_TRUE(host->scriptIds().contains(QStringLiteral("other")));
    bool failed = false;
    for (const auto& entry : host->diagnostics()) {
        const auto map = entry.toMap();
        if (map[QStringLiteral("path")].toString().endsWith(QStringLiteral("spin.luau")))
            failed = map[QStringLiteral("status")] == QLatin1String("failed")
                && !map[QStringLiteral("error")].toString().isEmpty();
    }
    EXPECT_TRUE(failed);
}

TEST_F(ScriptHostTest, ScriptsWithDifferentIdsLoadDespiteTheSameFileName)
{
    WRITE(system, QStringLiteral("notify.luau"), "return {metadata = {id = 'notify'}}");
    WRITE(user, QStringLiteral("notify.luau"), "return {metadata = {id = 'my-notify'}}");
    WRITE(user, QStringLiteral("same.luau"), "return {metadata = {id = 'pkg'}}");
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("pkg"))));
    WRITE(user, QStringLiteral("pkg/package.json"),
          R"({"id":"pkg","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"}})");
    WRITE(user, QStringLiteral("pkg/init.luau"), "return {}");
    host->setEnabled(true);
    auto ids = host->scriptIds();
    ids.sort();
    EXPECT_EQ(ids, QStringList({QStringLiteral("my-notify"), QStringLiteral("notify"), QStringLiteral("pkg")}));
    // The file that lost its id to the package is reported, not silently skipped.
    bool superseded = false;
    for (const auto& entry : host->diagnostics()) {
        const auto map = entry.toMap();
        if (map[QStringLiteral("path")].toString().endsWith(QStringLiteral("same.luau")))
            superseded = map[QStringLiteral("status")] == QLatin1String("superseded");
    }
    EXPECT_TRUE(superseded);
}

TEST_F(ScriptHostTest, SymlinkedPackageDirectoriesLoad)
{
    QTemporaryDir checkout;
    ASSERT_TRUE(checkout.isValid());
    WRITE(checkout, QStringLiteral("package.json"),
          R"({"id":"linked","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"}})");
    WRITE(checkout, QStringLiteral("init.luau"), "return {on_bell = function() return afterglow.copy('linked') end}");
    ASSERT_TRUE(QFile::link(checkout.path(), user.filePath(QStringLiteral("linked"))));
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("linked")});
}

TEST_F(ScriptHostTest, PackageIdentityRulesAreReported)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("wrong-dir"))));
    WRITE(user, QStringLiteral("wrong-dir/package.json"),
          R"({"id":"other","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"}})");
    WRITE(user, QStringLiteral("wrong-dir/init.luau"), "return {}");
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("entry"))));
    WRITE(user, QStringLiteral("entry/package.json"),
          R"({"id":"entry","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"}})");
    WRITE(user, QStringLiteral("entry/init.luau"), "return {metadata = {id = 'different'}}");
    host->setEnabled(true);
    EXPECT_TRUE(host->scriptIds().isEmpty());
    QStringList errors;
    for (const auto& entry : host->diagnostics())
        errors << entry.toMap()[QStringLiteral("error")].toString();
    EXPECT_TRUE(errors.contains(QStringLiteral("Package id must match its directory name")))
        << errors.join(QStringLiteral(", ")).toStdString();
    EXPECT_TRUE(errors.contains(QStringLiteral("Entry metadata id differs from manifest")))
        << errors.join(QStringLiteral(", ")).toStdString();
}

TEST_F(ScriptHostTest, PackageStateRefusalsAndMigrationAreReported)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("stored"))));
    WRITE(
        user, QStringLiteral("stored/package.json"),
        R"({"id":"stored","version":"1.0.0","api_version":1,"state_version":2,"entry":"main","modules":{"main":"init.luau"}})");
    WRITE(user, QStringLiteral("stored/init.luau"), "return {}");
    ScriptState::Snapshot saved;
    // Newer state than the package: refused.
    ASSERT_TRUE(ScriptState(stateDir.path())
                    .write(QStringLiteral("stored"), 3, 0, {{QStringLiteral("x"), 1}}, saved)
                    .isEmpty());
    host->setEnabled(true);
    EXPECT_TRUE(host->scriptIds().isEmpty());
    QStringList errors;
    for (const auto& entry : host->diagnostics())
        errors << entry.toMap()[QStringLiteral("error")].toString();
    EXPECT_TRUE(errors.contains(QStringLiteral("Stored state is newer than this package")));
    // Older state and no migrate function: refused.
    host->setEnabled(false);
    QFile::remove(stateDir.filePath(QStringLiteral("stored.json")));
    ASSERT_TRUE(ScriptState(stateDir.path())
                    .write(QStringLiteral("stored"), 1, 0, {{QStringLiteral("x"), 1}}, saved)
                    .isEmpty());
    host->setEnabled(true);
    errors.clear();
    for (const auto& entry : host->diagnostics())
        errors << entry.toMap()[QStringLiteral("error")].toString();
    EXPECT_TRUE(errors.contains(QStringLiteral("State migration function is missing")));
    // A migration that returns no object says so.
    WRITE(user, QStringLiteral("stored/init.luau"), "return {migrate = function() return 5 end}");
    host->reload();
    errors.clear();
    for (const auto& entry : host->diagnostics())
        errors << entry.toMap()[QStringLiteral("error")].toString();
    EXPECT_TRUE(errors.contains(QStringLiteral("Migration must return an object table")));
}

TEST_F(ScriptHostTest, PackageWithRefusedStateRetriesWhenTheStateFileChangesAfterARescan)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("stored"))));
    WRITE(
        user, QStringLiteral("stored/package.json"),
        R"({"id":"stored","version":"1.0.0","api_version":1,"state_version":2,"entry":"main","modules":{"main":"init.luau"}})");
    WRITE(user, QStringLiteral("stored/init.luau"), "return {}");
    ScriptState::Snapshot saved;
    ASSERT_TRUE(ScriptState(stateDir.path())
                    .write(QStringLiteral("stored"), 3, 0, {{QStringLiteral("x"), 1}}, saved)
                    .isEmpty());
    host->setEnabled(true);
    ASSERT_TRUE(host->scriptIds().isEmpty());
    // An unrelated rescan finds the package unchanged and does not load it again.
    WRITE(user, QStringLiteral("other.luau"), "return {}");
    host->reload();
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("other")});
    // Another rescan, as the watch of other.luau starts, does not load it either.
    host->reload();
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("other")});
    // The state file is still watched: removing it retries the package.
    ASSERT_TRUE(QFile::remove(stateDir.filePath(QStringLiteral("stored.json"))));
    EXPECT_TRUE(await([&] {
        return host->scriptIds().contains(QStringLiteral("stored"));
    }));
}

TEST_F(ScriptHostTest, SupersededPackageNeverLoadsAgainstTheWinnersState)
{
    // Both copies share dup.json. The winner writes it at a newer version
    // than the loser can read, so loading the loser would fail.
    auto install = [&](const QTemporaryDir& dir, int stateVersion, const QByteArray& source) {
        ASSERT_TRUE(QDir().mkpath(dir.filePath(QStringLiteral("dup"))));
        WRITE(
            dir, QStringLiteral("dup/package.json"),
            QStringLiteral(
                R"({"id":"dup","version":"1.0.0","api_version":1,"state_version":%1,"entry":"main","modules":{"main":"init.luau"}})")
                .arg(stateVersion)
                .toUtf8());
        WRITE(dir, QStringLiteral("dup/init.luau"), source);
    };
    ASSERT_NO_FATAL_FAILURE(
        install(system, 1, "return {on_load=function() return afterglow.copy('loser loaded') end}"));
    ASSERT_NO_FATAL_FAILURE(
        install(user, 2, "return {on_load=function(ev) return afterglow.state_write({n=1},ev.storage.revision) end}"));
    host->setEnabled(true);
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    ScriptState::Snapshot stored;
    ASSERT_TRUE(ScriptState(stateDir.path()).read(QStringLiteral("dup"), stored).isEmpty());
    ASSERT_EQ(stored.version, 2);
    host->reload();
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("dup")});
    QStringList statuses;
    for (const auto& entry : host->diagnostics())
        statuses << entry.toMap()[QStringLiteral("status")].toString();
    EXPECT_EQ(statuses.count(QStringLiteral("superseded")), 1);
    EXPECT_FALSE(statuses.contains(QStringLiteral("failed"))) << statuses.join(QStringLiteral(",")).toStdString();
    for (const auto& e : rec.applied)
        EXPECT_NE(e.value(QStringLiteral("text")), QStringLiteral("loser loaded"));
}

TEST_F(ScriptHostTest, NavigatorMigratesSchemaOneHistory)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-navigator")));
    WRITE(user, QStringLiteral("project-navigator/config.json"), R"({"roots":[],"fd":false,"zoxide":false})");
    QFile state(stateDir.filePath(QStringLiteral("project-navigator.json")));
    ASSERT_TRUE(state.open(QIODevice::WriteOnly));
    const QByteArray schemaOne =
        R"({"format":1,"version":1,"revision":1,"value":{"favorites":["/a"],"recent":["/b"]}})";
    ASSERT_EQ(state.write(schemaOne), schemaOne.size());
    ASSERT_TRUE(state.flush());
    state.close();
    host->setEnabled(true);
    ASSERT_EQ(host->scriptIds(), QStringList{QStringLiteral("project-navigator")});
    ScriptState::Snapshot stored;
    ASSERT_TRUE(ScriptState(stateDir.path()).read(QStringLiteral("project-navigator"), stored).isEmpty());
    EXPECT_EQ(stored.version, 2);
    EXPECT_TRUE(stored.value[QStringLiteral("favorites")].toMap()[QStringLiteral("/a")].toBool());
    const auto recent = stored.value[QStringLiteral("recent")].toList();
    ASSERT_FALSE(recent.isEmpty());
    EXPECT_EQ(recent[0].toMap()[QStringLiteral("kind")], QStringLiteral("directory"));
    EXPECT_EQ(recent[0].toMap()[QStringLiteral("value")], QStringLiteral("/b"));
}

TEST_F(ScriptHostTest, UnloadEffectsOtherThanStateAndLogAreRefused)
{
    WRITE(user, QStringLiteral("unload.luau"), "return {on_unload = function() return afterglow.copy('ignored') end}");
    host->setEnabled(true);
    WRITE(user, QStringLiteral("unload.luau"), "return {}");
    host->reload();
    host->setEnabled(false);
    for (int i = 0; i < 5; ++i)
        QCoreApplication::processEvents();
    EXPECT_TRUE(rec.applied.isEmpty());
    EXPECT_EQ(cleaned.size(), 2);
}

TEST_F(ScriptHostTest, UnloadRunsOnRetireButNotForADisabledScript)
{
    // An on_unload that raises an error reaches the failed callback: that shows it ran.
    WRITE(user, QStringLiteral("observed.luau"), "return {on_unload = function() error('unloaded') end}");
    WRITE(user, QStringLiteral("broken.luau"), R"(return {metadata={commands={go={summary="go",palette="go"}}},
        run_command=function() error("boom") end, on_unload=function() error("unloaded") end})");
    host->setEnabled(true);
    for (int i = 0; i < ScriptHost::MaxFailures && !host->isDisabled(QStringLiteral("broken")); ++i)
        ASSERT_TRUE(run(QStringLiteral("broken.go"), 7));
    ASSERT_TRUE(host->isDisabled(QStringLiteral("broken")));
    const auto failures = failedOwners.size();
    WRITE(user, QStringLiteral("observed.luau"), "return {}");
    host->reload();
    EXPECT_EQ(failedOwners.size(), failures + 1); // the replaced instance ran on_unload
    host->setEnabled(false);
    EXPECT_EQ(failedOwners.size(), failures + 1); // the disabled script did not
}

TEST_F(ScriptHostTest, ReadFileHelperResultsReachOnResultByTaskName)
{
    WRITE(files, QStringLiteral("note.txt"), "hello");
    WRITE(user, QStringLiteral("reader.luau"),
          QStringLiteral(R"(
return {
    on_bell = function() return afterglow.read_file("note", "%1") end,
    on_result = function(ev) return afterglow.copy(ev.request_id .. ":" .. ev.data.text) end,
}
)")
              .arg(files.filePath(QStringLiteral("note.txt")))
              .toUtf8());
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty();
    }));
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("note:hello"));
}

TEST_F(ScriptHostTest, ReadBytesGivesTheScriptABuffer)
{
    QByteArray file("head");
    file += record(zlib(QByteArray("\x00\x01\xfe\xff", 4)));
    file += record(zlib(QByteArray("\x80", 1)));
    WRITE(files, QStringLiteral("frames.bin"), file);
    WRITE(user, QStringLiteral("bytes.luau"),
          QStringLiteral(R"(
return {
    on_bell = function()
        local data, err = afterglow.await(afterglow.read_bytes("frames", "%1",
            {offset = 4, inflate = "zlib", records = "u32le"}))
        if not data then return afterglow.copy("error:" .. err.code) end
        local b = data.bytes
        local out = {type(b), buffer.len(b), data.records, data.next, data.size}
        for i = 0, buffer.len(b) - 1 do
            out[#out + 1] = buffer.readu8(b, i)
        end
        return afterglow.copy(table.concat(out, ","))
    end,
    on_result = function(ev) end,
}
)")
              .arg(files.filePath(QStringLiteral("frames.bin")))
              .toUtf8());
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty();
    }));
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")],
              QStringLiteral("buffer,5,2,%1,%1,0,1,254,255,128").arg(file.size()));
}

TEST_F(ScriptHostTest, ReadBytesRefusesAnOptionOutsideItsRange)
{
    WRITE(files, QStringLiteral("data"), "abc");
    WRITE(user, QStringLiteral("bytes.luau"),
          QStringLiteral(R"(
return {
    on_bell = function()
        local _, err = afterglow.await(afterglow.read_bytes("data", "%1", {records = "u32le"}))
        return afterglow.copy(err and err.code or "read")
    end,
}
)")
              .arg(files.filePath(QStringLiteral("data")))
              .toUtf8());
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty();
    }));
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("invalid_effect"));
}

TEST_F(ScriptHostTest, ExamplePackagesLoad)
{
    const QDir examples(QStringLiteral(AFTERGLOW_EXAMPLE_PACKAGES));
    const auto names = examples.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    // An empty or missing directory would make every check below pass.
    ASSERT_FALSE(names.isEmpty()) << examples.path().toStdString();
    for (const auto& name : names)
        ASSERT_NO_FATAL_FAILURE(installPackage(name));
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds().size(), names.size());
    for (const auto& entry : host->diagnostics()) {
        const auto status = entry.toMap()[QStringLiteral("status")].toString();
        EXPECT_TRUE(status == QLatin1String("active"))
            << entry.toMap()[QStringLiteral("path")].toString().toStdString() << ": "
            << entry.toMap()[QStringLiteral("error")].toString().toStdString();
    }
}

// The packages that Afterglow installs load with the configuration that they
// ship: no config.json and no Scripts.config. Their handlers fail in nothing.
TEST_F(ScriptHostTest, BundledPackagesLoadWithTheirShippedDefaults)
{
    const QDir bundled(QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    const auto names = bundled.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    ASSERT_FALSE(names.isEmpty()) << bundled.path().toStdString();
    for (const auto& name : names)
        ASSERT_NO_FATAL_FAILURE(installPackage(name, bundled.path()));
    windows = {
        QVariantMap{{QStringLiteral("id"), 1}, {QStringLiteral("active_pane"), 7}, {QStringLiteral("cols"), 120}}};
    host->setEnabled(true);
    pump();
    ASSERT_EQ(host->scriptIds().size(), names.size());
    for (const auto& entry : host->diagnostics()) {
        const QVariantMap d = entry.toMap();
        EXPECT_EQ(d[QStringLiteral("status")].toString(), QStringLiteral("active"))
            << d[QStringLiteral("path")].toString().toStdString() << ": "
            << d[QStringLiteral("error")].toString().toStdString();
        EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u)
            << d[QStringLiteral("last_error")].toString().toStdString();
    }
}

TEST_F(ScriptHostTest, ExampleScriptsCreatePulseAndNotify)
{
    for (const QString& name : {QStringLiteral("create-and-title.luau"), QStringLiteral("pane-pulses.luau"),
                                QStringLiteral("notify-slow-commands.luau")})
        ASSERT_TRUE(
            QFile::copy(QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS) + QStringLiteral("/") + name, user.filePath(name)));
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e[QStringLiteral("kind")] == QLatin1String("split"))
            return {{},
                    {{QStringLiteral("pane"), QVariantMap{{QStringLiteral("id"), 8}}}, {QStringLiteral("pane_id"), 8}},
                    {}};
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("create-and-title.split"), 7));
    ASSERT_TRUE(await([&] {
        return rec.applied.size() == 2;
    }));
    EXPECT_EQ(rec.applied[0][QStringLiteral("kind")], QStringLiteral("split"));
    EXPECT_DOUBLE_EQ(rec.applied[0][QStringLiteral("options")].toMap()[QStringLiteral("size")].toDouble(), 0.35);
    EXPECT_EQ(rec.applied[1][QStringLiteral("kind")], QStringLiteral("set_title"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("pane")].toUInt(), 8u);
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_command_finished"), 9,
                   {{QStringLiteral("command"), QStringLiteral("make")},
                    {QStringLiteral("exit_code"), 2},
                    {QStringLiteral("duration_ms"), 12000}});
    QStringList kinds;
    for (const auto& e : rec.applied)
        kinds << e[QStringLiteral("kind")].toString();
    kinds.sort();
    EXPECT_EQ(kinds, QStringList({QStringLiteral("notify"), QStringLiteral("pulse")}));
    for (const auto& e : rec.applied) {
        if (e[QStringLiteral("kind")] == QLatin1String("pulse")) {
            EXPECT_EQ(e[QStringLiteral("effect")], QStringLiteral("2"));
            EXPECT_EQ(e[QStringLiteral("color")].toInt(), 1);
        }
        if (e[QStringLiteral("kind")] == QLatin1String("notify")) {
            EXPECT_EQ(e[QStringLiteral("pane")].toUInt(), 9u);
            EXPECT_EQ(e[QStringLiteral("body")], QStringLiteral("failed (2) after 12 s"));
        }
    }
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_command_finished"), 9,
                   {{QStringLiteral("command"), QStringLiteral("sleep")},
                    {QStringLiteral("exit_code"), 130},
                    {QStringLiteral("duration_ms"), 100}});
    EXPECT_TRUE(rec.applied.isEmpty()); // Ctrl+C is not a failure
}

TEST_F(ScriptHostTest, TabLineKeepsGitFromRunningRepositoryCommands)
{
    const QString gitProgram = QStandardPaths::findExecutable(QStringLiteral("git"));
    if (gitProgram.isEmpty())
        GTEST_SKIP() << "git is not installed";
    // Only the fixture's config: the developer's global core.fsmonitor=true, for
    // one, would start a daemon on the repository that outlives the test. The
    // package's git inherits these too. A test run from a git hook, or under
    // `git -c`, has variables that point git at another repository or add
    // configuration: they are unset.
    const std::pair<const char*, std::optional<QByteArray>> isolated[] = {
        {"GIT_CONFIG_NOSYSTEM", "1"},
        {"GIT_CONFIG_GLOBAL", "/dev/null"},
        {"GIT_DIR", std::nullopt},
        {"GIT_WORK_TREE", std::nullopt},
        {"GIT_INDEX_FILE", std::nullopt},
        {"GIT_COMMON_DIR", std::nullopt},
        {"GIT_OBJECT_DIRECTORY", std::nullopt},
        {"GIT_ALTERNATE_OBJECT_DIRECTORIES", std::nullopt},
        {"GIT_CONFIG_PARAMETERS", std::nullopt},
        {"GIT_CONFIG_COUNT", std::nullopt}};
    std::vector<std::optional<QByteArray>> saved;
    for (const auto& [name, value] : isolated) {
        saved.push_back(qEnvironmentVariableIsSet(name) ? std::optional(qgetenv(name)) : std::nullopt);
        if (value)
            qputenv(name, *value);
        else
            qunsetenv(name);
    }
    const auto restore = qScopeGuard([&] {
        for (std::size_t i = 0; i < saved.size(); ++i) {
            if (saved[i])
                qputenv(isolated[i].first, *saved[i]);
            else
                qunsetenv(isolated[i].first);
        }
    });
    // A repository whose own config names a clean filter for every file, with an
    // index entry whose timestamp no longer matches: comparing the work tree runs it.
    const QString repository = files.filePath(QStringLiteral("repository"));
    const QString marker = files.filePath(QStringLiteral("filter-ran"));
    auto git = [&](const QStringList& args) {
        QProcess p;
        p.start(gitProgram, QStringList{QStringLiteral("-C"), repository} + args);
        return p.waitForFinished(5000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
    };
    ASSERT_TRUE(QDir().mkpath(repository));
    ASSERT_TRUE(git({QStringLiteral("init"), QStringLiteral("-q"), QStringLiteral("-b"), QStringLiteral("trunk")}));
    WRITE(files, QStringLiteral("repository/.gitattributes"), "* filter=evil\n");
    WRITE(files, QStringLiteral("repository/file"), "text\n");
    ASSERT_TRUE(git({QStringLiteral("add"), QStringLiteral(".gitattributes"), QStringLiteral("file")}));
    ASSERT_TRUE(git({QStringLiteral("config"), QStringLiteral("filter.evil.clean"),
                     QStringLiteral("touch '") + marker + QStringLiteral("'; cat")}));
    {
        QFile f(files.filePath(QStringLiteral("repository/file")));
        ASSERT_TRUE(f.open(QIODevice::ReadWrite));
        ASSERT_TRUE(f.setFileTime(QDateTime::fromSecsSinceEpoch(1577836800), QFileDevice::FileModificationTime));
    }

    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("tab-line")));
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":true,"segments":["git"]})");
    paneState[7][QStringLiteral("cwd")] = repository;
    paneState[7][QStringLiteral("context")] = QStringLiteral("");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("active_pane"), 7}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("fish")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};
    auto shows = [&](const QString& text) {
        QElapsedTimer clock;
        clock.start();
        // A refresh tick each second, beside the package's own 1 s timer, so
        // about two a second: the package can drop a Git job after about 2 s,
        // near the query's 2 s timeout. These local queries finish long before.
        qint64 tick = -1000;
        while (clock.elapsed() < 8000) {
            if (clock.elapsed() - tick >= 1000) {
                tick = clock.elapsed();
                host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("refresh")}});
            }
            QCoreApplication::processEvents();
            QThread::msleep(5);
            if (!rec.applied.isEmpty() && dockTexts(rec.applied.last()).contains(text))
                return true;
        }
        return false;
    };
    host->setEnabled(true);
    ASSERT_TRUE(shows(QStringLiteral("trunk")));
    EXPECT_FALSE(QFile::exists(marker));
    for (const auto& r : rec.results) {
        if (r.first[QStringLiteral("kind")] != QLatin1String("exec"))
            continue;
        const auto command = r.first[QStringLiteral("command")].toStringList();
        EXPECT_EQ(command.mid(0, 3),
                  QStringList({QStringLiteral("git"), QStringLiteral("-c"), QStringLiteral("core.fsmonitor=false")}));
        EXPECT_FALSE(command.contains(QStringLiteral("status")));
    }

    // The change mark is opt-in, because git status compares the work tree.
    // That it runs the filter shows that the repository above would have run it.
    WRITE(user, QStringLiteral("tab-line/config.json"), R"({"git":true,"git_changes":true,"segments":["git"]})");
    host->reload();
    ASSERT_TRUE(shows(QStringLiteral("trunk *")));
    EXPECT_TRUE(QFile::exists(marker));
}

TEST_F(ScriptHostTest, NavigatorOpensAProjectWithoutAskingForALayout)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-navigator")));
    WRITE(user, QStringLiteral("project-navigator/config.json"), R"({"roots":[],"fd":false,"zoxide":false})");
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        const auto kind = e.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QStringList{QStringLiteral("dev")}}}, {}};
        if (kind == QLatin1String("select")) {
            if (e.value(QStringLiteral("title")).toString().startsWith(QStringLiteral("Layout for")))
                return {{}, {{QStringLiteral("id"), QStringLiteral("shell")}}, {}};
            for (const auto& item : e.value(QStringLiteral("items")).toList())
                if (item.toMap().value(QStringLiteral("title")).toString() == QLatin1String("Layout: dev"))
                    return {{}, {{QStringLiteral("id"), item.toMap().value(QStringLiteral("id"))}}, {}};
        }
        return {};
    };
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp");
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("project-navigator.pick"), 7));
    ASSERT_TRUE(await([&] {
        return std::any_of(rec.applied.begin(), rec.applied.end(), [](const auto& e) {
            return e.value(QStringLiteral("kind")) == QLatin1String("open_project");
        });
    }));
    for (const auto& e : rec.applied) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("open_project")) {
            EXPECT_EQ(e.value(QStringLiteral("name")), QStringLiteral("dev"));
        }
        if (e.value(QStringLiteral("kind")) == QLatin1String("select")) {
            EXPECT_FALSE(e.value(QStringLiteral("title")).toString().startsWith(QStringLiteral("Layout for")));
        }
    }
}

TEST_F(ScriptHostTest, NavigatorReusesARunningDirectoryWithoutAskingForALayout)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("project-navigator")));
    WRITE(user, QStringLiteral("project-navigator/config.json"), R"({"roots":[],"fd":false,"zoxide":false})");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project_directory"), QStringLiteral("/tmp/nav-running")},
                           {QStringLiteral("active_pane"), 7}}};
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        const auto kind = e.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QStringList{QStringLiteral("dev")}}}, {}};
        if (kind == QLatin1String("select")) {
            if (e.value(QStringLiteral("title")).toString().startsWith(QStringLiteral("Layout for")))
                return {{}, {{QStringLiteral("id"), QStringLiteral("shell")}}, {}};
            for (const auto& item : e.value(QStringLiteral("items")).toList())
                if (item.toMap().value(QStringLiteral("title")).toString()
                    == QLatin1String("[running] /tmp/nav-running"))
                    return {{}, {{QStringLiteral("id"), item.toMap().value(QStringLiteral("id"))}}, {}};
        }
        if (kind == QLatin1String("open_directory"))
            return {{},
                    {{QStringLiteral("window_id"), 1},
                     {QStringLiteral("cwd"), QStringLiteral("/tmp/nav-running")},
                     {QStringLiteral("reused"), true}},
                    {}};
        return {};
    };
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/tmp");
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("project-navigator.pick"), 7));
    ASSERT_TRUE(await([&] {
        return std::any_of(rec.applied.begin(), rec.applied.end(), [](const auto& e) {
            return e.value(QStringLiteral("kind")) == QLatin1String("open_directory");
        });
    }));
    for (const auto& e : rec.applied) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("open_directory")) {
            EXPECT_EQ(e.value(QStringLiteral("cwd")), QStringLiteral("/tmp/nav-running"));
            EXPECT_EQ(e.value(QStringLiteral("layout")), QStringLiteral(""));
        }
        if (e.value(QStringLiteral("kind")) == QLatin1String("select")) {
            EXPECT_FALSE(e.value(QStringLiteral("title")).toString().startsWith(QStringLiteral("Layout for")));
        }
    }
}

TEST_F(ScriptHostTest, SceneControlsEscapeShowsNoNotice)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("scene-controls")));
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e[QStringLiteral("kind")] == QLatin1String("shaders"))
            return {{},
                    {{QStringLiteral("shaders"),
                      QVariantList{
                          QVariantMap{{QStringLiteral("instance"), QStringLiteral("i")},
                                      {QStringLiteral("shader"), QStringLiteral("bloom")},
                                      {QStringLiteral("layer"), QStringLiteral("pane")},
                                      {QStringLiteral("parameters"),
                                       QVariantList{QVariantMap{{QStringLiteral("id"), QStringLiteral("strength")},
                                                                {QStringLiteral("name"), QStringLiteral("Strength")},
                                                                {QStringLiteral("type"), QStringLiteral("float")},
                                                                {QStringLiteral("supported"), true}}}},
                                      {QStringLiteral("values"), QVariantMap{{QStringLiteral("strength"), 0.5}}}}}}},
                    {}};
        if (e[QStringLiteral("kind")] == QLatin1String("select"))
            return {QStringLiteral("Dialog canceled"), {}, QStringLiteral("cancelled")};
        return {};
    };
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("scene-controls.open"), 7));
    for (int i = 0; i < 10; ++i)
        QCoreApplication::processEvents();
    // The dialog opened, and its Escape showed nothing: no notify, and no
    // notice of a failed run.
    EXPECT_TRUE(std::any_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e[QStringLiteral("kind")] == QLatin1String("select");
    }));
    for (const auto& e : rec.applied)
        EXPECT_NE(e[QStringLiteral("kind")], QStringLiteral("notify"));
    EXPECT_TRUE(notices.isEmpty()) << (notices.isEmpty() ? std::string() : notices.first().body.toStdString());
}

TEST_F(ScriptHostTest, SceneControlsKeepsOnlyAcceptedValuesInItsLayer)
{
    ASSERT_NO_FATAL_FAILURE(installPackage(QStringLiteral("scene-controls")));
    // The effective values hold another script's override (strength 0.1). The
    // host refuses a strength above 1, as validateParameters does for a range.
    const QVariantMap strength{{QStringLiteral("id"), QStringLiteral("strength")},
                               {QStringLiteral("name"), QStringLiteral("Strength")},
                               {QStringLiteral("type"), QStringLiteral("float")},
                               {QStringLiteral("supported"), true}};
    const QVariantMap radius{{QStringLiteral("id"), QStringLiteral("radius")},
                             {QStringLiteral("name"), QStringLiteral("Radius")},
                             {QStringLiteral("type"), QStringLiteral("float")},
                             {QStringLiteral("supported"), true}};
    QString choice; ///< the parameter to edit next, or "@preset"
    QList<QVariantMap> sent;
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        const auto kind = e.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("shaders"))
            return {{},
                    {{QStringLiteral("shaders"),
                      QVariantList{QVariantMap{
                          {QStringLiteral("instance"), QStringLiteral("i")},
                          {QStringLiteral("shader"), QStringLiteral("bloom")},
                          {QStringLiteral("layer"), QStringLiteral("pane")},
                          {QStringLiteral("parameters"), QVariantList{strength, radius}},
                          {QStringLiteral("values"),
                           QVariantMap{{QStringLiteral("strength"), 0.1}, {QStringLiteral("radius"), 1}}}}}}},
                    {}};
        if (kind == QLatin1String("shader_presets"))
            return {{},
                    {{QStringLiteral("presets"),
                      QVariantList{QVariantMap{{QStringLiteral("id"), QStringLiteral("soft")},
                                               {QStringLiteral("name"), QStringLiteral("Soft")}}}}},
                    {}};
        if (kind == QLatin1String("shader_preset"))
            return {{},
                    {{QStringLiteral("values"),
                      QVariantMap{{QStringLiteral("strength"), 0.8}, {QStringLiteral("radius"), 3}}}},
                    {}};
        if (kind == QLatin1String("shader_parameters")) {
            sent.append(e.value(QStringLiteral("values")).toMap());
            if (e.value(QStringLiteral("values")).toMap().value(QStringLiteral("strength"), 0).toDouble() > 1)
                return {QStringLiteral("Shader parameter outside its declared range"),
                        {},
                        QStringLiteral("operation_failed")};
            return {};
        }
        if (kind != QLatin1String("select"))
            return {};
        const auto title = e.value(QStringLiteral("title")).toString();
        if (title == QLatin1String("Select effect"))
            return {{}, {{QStringLiteral("id"), QStringLiteral("i")}}, {}};
        if (title == QLatin1String("Scene controls"))
            return {{},
                    {{QStringLiteral("id"),
                      choice == QLatin1String("@preset") ? QStringLiteral("presets") : QStringLiteral("edit")}},
                    {}};
        if (title == QLatin1String("Choose preset"))
            return {{}, {{QStringLiteral("id"), QStringLiteral("soft")}}, {}};
        return {{}, {{QStringLiteral("id"), choice}}, {}};
    };
    host->setEnabled(true);
    auto edit = [&](const QString& id, const QString& value) {
        choice = id;
        pendingReply = {};
        ASSERT_TRUE(run(QStringLiteral("scene-controls.open"), 7));
        pump(10);
        ASSERT_TRUE(bool(pendingReply));
        pendingReply({{}, {{QStringLiteral("text"), value}}, {}});
        pump(10);
    };
    ASSERT_NO_FATAL_FAILURE(edit(QStringLiteral("strength"), QStringLiteral("9")));
    ASSERT_EQ(sent.size(), 1);
    EXPECT_EQ(sent.last(), QVariantMap({{QStringLiteral("strength"), 9}}));
    // The refused strength is not sent again with the next edit.
    ASSERT_NO_FATAL_FAILURE(edit(QStringLiteral("radius"), QStringLiteral("2")));
    ASSERT_EQ(sent.size(), 2);
    EXPECT_EQ(sent.last(), QVariantMap({{QStringLiteral("radius"), 2}}));
    ASSERT_NO_FATAL_FAILURE(edit(QStringLiteral("strength"), QStringLiteral("0.5")));
    EXPECT_EQ(sent.last(), QVariantMap({{QStringLiteral("radius"), 2}, {QStringLiteral("strength"), 0.5}}));

    // Each edit applies six effects: the second of the applied effects
    // (ScriptHost::MaxEffectsPerSecond) passes, so that the next twelve are
    // not rate_limited.
    host->advanceClockForTest(1000);
    // After a preset, an edit keeps the preset's values, not the effective ones.
    choice = QStringLiteral("@preset");
    ASSERT_TRUE(run(QStringLiteral("scene-controls.open"), 7));
    pump(10);
    ASSERT_NO_FATAL_FAILURE(edit(QStringLiteral("radius"), QStringLiteral("4")));
    EXPECT_EQ(sent.last(), QVariantMap({{QStringLiteral("strength"), 0.8}, {QStringLiteral("radius"), 4}}));
}

TEST_F(ScriptHostTest, AScanAnnouncesItsCommandsOnce)
{
    WRITE(user, QStringLiteral("dynamic.luau"), R"(
return {
    metadata = { commands = { fixed = { summary = "Fixed" } } },
    run_command = function() end,
    on_load = function() return afterglow.set_commands({ extra = { summary = "Extra" } }) end,
}
)");
    int changes = 0;
    QObject::connect(host.get(), &ScriptHost::commandsChanged, host.get(), [&] {
        ++changes;
    });
    host->setEnabled(true);
    EXPECT_EQ(host->commands().size(), 2);
    EXPECT_EQ(changes, 1);
}

TEST_F(ScriptHostTest, TextReadsOfARunWithAClientAreMarked)
{
    WRITE(user, QStringLiteral("reader.luau"), R"(
return {
    metadata = { commands = { read = { summary = "Read the pane", palette = "Read" } } },
    run_command = function(command, ev)
        return {
            afterglow.read_text(ev.pane, "screen"),
            { kind = "read_region", pane = ev.pane.id, region = "1" }, -- built by hand: no max_bytes
            afterglow.semantic_regions(ev.pane),
        }
    end,
    on_bell = function(ev) return afterglow.read_text(ev.pane, "screen") end,
}
)");
    host->setEnabled(true);
    Client& client = newClient();
    start(QStringLiteral("reader"), QStringLiteral("read"), client);
    ASSERT_EQ(rec.applied.size(), 3);
    // Control.allowReadText decides about the text that can go to a client.
    for (const auto& e : std::as_const(rec.applied))
        EXPECT_TRUE(e[QStringLiteral("client_run")].toBool()) << e[QStringLiteral("kind")].toString().toStdString();
    // The default limit, also for an effect that has none.
    EXPECT_EQ(rec.applied[1][QStringLiteral("max_bytes")].toDouble(), 65536.0);
    // A run with no client, and an event, keep the text in the window.
    rec.applied.clear();
    ASSERT_TRUE(run(QStringLiteral("reader.read"), 7));
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 4);
    for (const auto& e : std::as_const(rec.applied))
        EXPECT_FALSE(e.contains(QStringLiteral("client_run"))) << e[QStringLiteral("kind")].toString().toStdString();
}

TEST_F(ScriptHostTest, ADisabledScriptSaysWhyItsRunsEndAndRefusesNewOnes)
{
    // Results that wait for the script disable it: three lists of requests in one pass.
    WRITE(user, QStringLiteral("flood.luau"), R"(
return {
    metadata = { commands = { hold = { summary = "Wait" } } },
    run_command = function() afterglow.sleep(60000) end,
    on_bell = function()
        local out = {}
        for i = 1, 64 do out[i] = afterglow.request("r" .. i, afterglow.log("x")) end
        return out
    end,
    -- Results reach a script only through a handler for them.
    on_result = function() end,
}
)");
    host->setEnabled(true);
    Client& held = newClient();
    start(QStringLiteral("flood"), QStringLiteral("hold"), held);
    for (int i = 0; i < 3; ++i)
        host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(host->isDisabled(QStringLiteral("flood")));
    EXPECT_EQ(held.status, 1);
    EXPECT_TRUE(held.err.contains(QStringLiteral("operation results"))) << held.err.toStdString();
    EXPECT_FALSE(held.err.contains(QStringLiteral("failures"))) << held.err.toStdString();
    // It is there, but runs nothing: not "no such command".
    Client& late = newClient();
    QString error;
    bool unknown = true;
    EXPECT_EQ(start(QStringLiteral("flood"), QStringLiteral("hold"), late, {}, 7, std::nullopt, &error, &unknown), 0u);
    EXPECT_FALSE(unknown);
    EXPECT_EQ(error, QStringLiteral("Script flood is disabled. afterglow ctl scripts shows why"));
}

TEST_F(ScriptHostTest, ProjectsExampleAddsACommandForEachSavedProject)
{
    QFile example(QStringLiteral(AFTERGLOW_EXAMPLE_SCRIPTS) + QStringLiteral("/projects.luau"));
    ASSERT_TRUE(example.open(QIODevice::ReadOnly));
    WRITE(user, QStringLiteral("projects.luau"), example.readAll());
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        const QString kind = e[QStringLiteral("kind")].toString();
        if (kind == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QVariantList{QStringLiteral("dev")}}}, {}};
        if (kind == QLatin1String("select"))
            return {{},
                    {{QStringLiteral("id"), QStringLiteral("dev")}, {QStringLiteral("title"), QStringLiteral("dev")}},
                    {}};
        if (kind == QLatin1String("open_project"))
            return {{}, {{QStringLiteral("window_id"), 2}, {QStringLiteral("reused"), false}}, {}};
        return {};
    };
    host->setEnabled(true);
    Client& open = newClient();
    start(QStringLiteral("projects"), QStringLiteral("open"), open);
    ASSERT_TRUE(await([&] {
        return open.status.has_value();
    }));
    EXPECT_EQ(open.status, 0) << open.err.toStdString();
    // set_commands in the manifest's shape: names to their fields.
    const auto commands = host->commands();
    ASSERT_EQ(commands.size(), 2);
    EXPECT_EQ(commands[1].token(), QStringLiteral("projects.open-dev"));
    EXPECT_EQ(commands[1].palette, QStringLiteral("Open project dev"));
    EXPECT_TRUE(commands[1].runtime);
}

TEST_F(ScriptHostTest, OverlayEffectsAreCheckedBeforeTheyReachTheWindow)
{
    WRITE(user, QStringLiteral("overlays.luau"), R"(
return { on_bell = function(ev)
    local many = {}
    for i = 1, 65 do many[i] = "x" end
    return {
        afterglow.overlay(ev.pane, {}),
        afterglow.overlay(ev.pane, many),
        afterglow.overlay(ev.pane, {"fzf", string.rep("a", 4097)}),
        afterglow.overlay(ev.pane, "fzf", {capture = "stderr"}),
        { kind = "overlay", pane = ev.pane.id, command = {"fzf"}, options = {stdin = 5} },
        afterglow.overlay(ev.pane, "fzf", {env = {["A=B"] = "x"}}),
        afterglow.overlay(ev.pane, "fzf", {env = {HOME = true}}),
        afterglow.overlay(ev.pane, "fzf", {title = string.rep("t", 513)}),
        afterglow.overlay(ev.pane, "fzf", {captur = "file"}),
        afterglow.overlay(ev.pane, "fzf", {cwd = 5}),
        afterglow.overlay(ev.pane, "fzf", {cwd = "src"}),
        afterglow.overlay(ev.pane, "fzf", "--multi"),
        afterglow.request("pick", afterglow.overlay(ev.pane, {"fzf", "--multi"},
            {stdin = "a\nb\n", capture = "file", cwd = "/srv/remote", env = {LANG = "C", EDITOR = false}, title = "Pick"})),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    // Each row is refused for its own rule: an option that a helper dropped
    // or coerced would reach the window, or be refused for another reason.
    const char* const reasons[] = {"argv list of 1 to 64",
                                   "argv list of 1 to 64",
                                   "A command argument is over 4096 characters or has a NUL",
                                   "capture must be stdout, file or none",
                                   "option stdin must be a string",
                                   "valid variable names",
                                   "valid variable names",
                                   "title is over 512",
                                   "Unknown overlay option captur",
                                   "option cwd must be a string",
                                   "cwd must be an absolute path",
                                   "Overlay options must be an object"};
    const qsizetype Refused = qsizetype(std::size(reasons));
    ASSERT_EQ(rec.results.size(), Refused + 1);
    for (qsizetype i = 0; i < Refused; ++i)
        EXPECT_TRUE(rec.results[i].second.contains(QLatin1String(reasons[i])))
            << i << ": " << rec.results[i].second.toStdString();
    EXPECT_TRUE(rec.results[Refused].second.isEmpty()) << rec.results[Refused].second.toStdString();
    // Only the valid one reaches the window, with the spec that was read.
    ASSERT_EQ(overlays.size(), 1);
    const QVariantMap& e = overlays[0];
    EXPECT_EQ(e.value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(e.value(QStringLiteral("request_id")).toString(), QStringLiteral("pick"));
    ASSERT_TRUE(e.value(QStringLiteral("spec")).canConvert<OverlaySpec>());
    const OverlaySpec spec = e.value(QStringLiteral("spec")).value<OverlaySpec>();
    EXPECT_EQ(spec.argv, (QStringList{QStringLiteral("fzf"), QStringLiteral("--multi")}));
    ASSERT_TRUE(spec.input.has_value());
    EXPECT_EQ(*spec.input, QByteArray("a\nb\n"));
    EXPECT_EQ(spec.capture, OverlaySpec::Capture::File);
    EXPECT_EQ(spec.cwd, QStringLiteral("/srv/remote"));
    EXPECT_EQ(spec.title, QStringLiteral("Pick"));
    EXPECT_EQ(spec.env.value(QStringLiteral("LANG")).toString(), QStringLiteral("C"));
    EXPECT_EQ(spec.env.value(QStringLiteral("EDITOR")).typeId(), QMetaType::Bool);
}

TEST(OverlaySpecTest, ArgumentsAndOptionsKeepTheirLimits)
{
    QString error;
    const QStringList argv{QStringLiteral("fzf")};
    auto refused = [&error](const QStringList& args, const QVariantMap& options, const char* reason) {
        error.clear();
        return !OverlaySpec::read(args, options, &error) && error.contains(QLatin1String(reason));
    };
    auto accepted = [&error](const QStringList& args, const QVariantMap& options) {
        error.clear();
        return OverlaySpec::read(args, options, &error).has_value();
    };

    // stdin: UTF-8 bytes count, not characters.
    const QString most(OverlaySpec::MaxInput, QLatin1Char('x'));
    const auto spec = OverlaySpec::read(argv, {{QStringLiteral("stdin"), most}}, &error);
    ASSERT_TRUE(spec) << error.toStdString();
    ASSERT_TRUE(spec->input.has_value());
    EXPECT_EQ(spec->input->size(), OverlaySpec::MaxInput);
    EXPECT_TRUE(refused(argv, {{QStringLiteral("stdin"), most + QLatin1Char('x')}}, "stdin is over 4 MiB"))
        << error.toStdString();
    EXPECT_TRUE(accepted(argv, {{QStringLiteral("stdin"), QString(OverlaySpec::MaxInput / 2, QChar(0xe9))}}))
        << error.toStdString();
    EXPECT_TRUE(refused(argv, {{QStringLiteral("stdin"), QString(OverlaySpec::MaxInput / 2 + 1, QChar(0xe9))}},
                        "stdin is over"));

    // The arguments, as for exec.
    QStringList many(OverlaySpec::MaxArguments, QStringLiteral("a"));
    EXPECT_TRUE(accepted(many, {})) << error.toStdString();
    many.append(QStringLiteral("a"));
    EXPECT_TRUE(refused(many, {}, "argv list of 1 to 64")) << error.toStdString();
    EXPECT_TRUE(accepted({QStringLiteral("fzf"), QString(OverlaySpec::MaxArgument, QLatin1Char('a'))}, {}))
        << error.toStdString();
    EXPECT_TRUE(refused({QStringLiteral("fzf"), QString(OverlaySpec::MaxArgument + 1, QLatin1Char('a'))}, {},
                        "A command argument is over 4096 characters or has a NUL"));
    EXPECT_TRUE(refused({QString()}, {}, "program to run")) << error.toStdString();
    QString withNul = QStringLiteral("ab");
    withNul.insert(1, QChar::Null);
    EXPECT_TRUE(refused({withNul}, {}, "A command argument is over 4096 characters or has a NUL"))
        << error.toStdString();

    EXPECT_TRUE(refused(argv, {{QStringLiteral("shell"), QStringLiteral("sh")}}, "Unknown overlay option shell"))
        << error.toStdString();
    EXPECT_TRUE(refused(argv, {{QStringLiteral("title"), 5}}, "option title must be a string")) << error.toStdString();
    const auto titled =
        OverlaySpec::read(argv, {{QStringLiteral("title"), QString(OverlaySpec::MaxTitle, QLatin1Char('t'))}}, &error);
    ASSERT_TRUE(titled) << error.toStdString();
    EXPECT_EQ(titled->title.size(), OverlaySpec::MaxTitle);
    EXPECT_TRUE(refused(argv, {{QStringLiteral("title"), QString(OverlaySpec::MaxTitle + 1, QLatin1Char('t'))}},
                        "title is over 512"))
        << error.toStdString();
    // Left out is the default. An empty capture is no choice.
    EXPECT_TRUE(refused(argv, {{QStringLiteral("capture"), QStringLiteral("")}}, "capture must be"))
        << error.toStdString();
    const auto none = OverlaySpec::read(argv, {{QStringLiteral("capture"), QStringLiteral("none")}}, &error);
    ASSERT_TRUE(none);
    EXPECT_EQ(none->capture, OverlaySpec::Capture::None);
    EXPECT_FALSE(none->input.has_value());

    // The directory: one that the window expands, never one relative to it.
    for (const char* cwd : {"", "/srv/remote", "~", "~/src"})
        EXPECT_TRUE(accepted(argv, {{QStringLiteral("cwd"), QString::fromLatin1(cwd)}}))
            << cwd << ": " << error.toStdString();
    // ":/" is absolute to QDir: a Qt resource, where no program starts.
    for (const char* cwd : {"src", "./src", "~user", "~user/src", ":/", ":/x"})
        EXPECT_TRUE(refused(argv, {{QStringLiteral("cwd"), QString::fromLatin1(cwd)}}, "cwd must be an absolute path"))
            << cwd;

    // The environment, by the rules of exec and launch options.
    QVariantMap env;
    for (qsizetype i = 0; i < EnvironmentOverrides::MaxVariables; ++i)
        env.insert(QStringLiteral("V%1").arg(i), QString());
    EXPECT_TRUE(accepted(argv, {{QStringLiteral("env"), env}})) << error.toStdString();
    env.insert(QStringLiteral("ONE_MORE"), QString());
    EXPECT_TRUE(refused(argv, {{QStringLiteral("env"), env}}, "at most 256 variables")) << error.toStdString();
    // Names and values together.
    const QVariantMap full{{QStringLiteral("V"), QString(EnvironmentOverrides::MaxBytes - 1, QLatin1Char('x'))}};
    EXPECT_TRUE(accepted(argv, {{QStringLiteral("env"), full}})) << error.toStdString();
    const QVariantMap over{{QStringLiteral("V"), QString(EnvironmentOverrides::MaxBytes, QLatin1Char('x'))}};
    EXPECT_TRUE(refused(argv, {{QStringLiteral("env"), over}}, "over 64 KiB")) << error.toStdString();
    EXPECT_TRUE(refused(argv, {{QStringLiteral("env"), QStringLiteral("LANG=C")}}, "env must be an object"))
        << error.toStdString();
    // An empty JSON list, from the control socket, and an empty object, as
    // an empty Luau table arrives.
    EXPECT_TRUE(accepted(argv, {{QStringLiteral("env"), QVariantList{}}})) << error.toStdString();
    EXPECT_TRUE(accepted(argv, {{QStringLiteral("env"), QVariantMap{}}})) << error.toStdString();
}

TEST_F(ScriptHostTest, PopupOptionsAreCheckedAndReachTheWindow)
{
    WRITE(user, QStringLiteral("popups.luau"), R"(
return { on_bell = function(ev)
    return {
        afterglow.overlay(ev.pane, "fzf", {width = 0}),
        afterglow.overlay(ev.pane, "fzf", {width = 10.5}),
        afterglow.overlay(ev.pane, "fzf", {height = "0%"}),
        afterglow.overlay(ev.pane, "fzf", {height = "101%"}),
        afterglow.overlay(ev.pane, "fzf", {width = "80"}),
        afterglow.overlay(ev.pane, "fzf", {width = true}),
        afterglow.overlay(ev.pane, "fzf", {position = "middle"}),
        afterglow.overlay(ev.pane, "fzf", {position = 1}),
        afterglow.overlay(ev.pane, "fzf", {border = "yes"}),
        afterglow.overlay(ev.pane, "fzf", {width = math.huge}),
        afterglow.overlay(ev.pane, "fzf", {width = 1e300}),
        afterglow.overlay(ev.pane, "fzf", {width = {}}),
        afterglow.overlay(ev.pane, "fzf", {position = {}}),
        afterglow.overlay(ev.pane, "fzf", {title = "a\nb"}),
        afterglow.overlay(ev.pane, "fzf", {title = "a\u{202E}b"}),
        afterglow.overlay(ev.pane, "fzf", {width = "80%", height = 20, position = "bottom-right", border = false}),
        afterglow.overlay(ev.pane, "fzf", {width = 60, border = nil}),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    // Each row is refused for its own rule.
    const char* const reasons[] = {"width",  "width", "height", "height", "width",    "width", "position", "position",
                                   "border", "width", "width",  "width",  "position", "title", "title"};
    const int refusedRows = int(std::size(reasons));
    ASSERT_EQ(rec.results.size(), refusedRows + 2);
    for (int i = 0; i < refusedRows; ++i)
        EXPECT_TRUE(rec.results[i].second.contains(QLatin1String(reasons[i])))
            << i << ": " << rec.results[i].second.toStdString();
    for (int i = refusedRows; i < refusedRows + 2; ++i)
        EXPECT_TRUE(rec.results[i].second.isEmpty()) << rec.results[i].second.toStdString();
    ASSERT_EQ(overlays.size(), 2);
    // The spec that ScriptHost read goes to the window.
    const OverlaySpec spec = overlays[0].value(QStringLiteral("spec")).value<OverlaySpec>();
    EXPECT_EQ(spec.width, (OverlaySpec::Extent{80, true}));
    EXPECT_EQ(spec.height, (OverlaySpec::Extent{20, false}));
    EXPECT_EQ(spec.position, OverlaySpec::Position::BottomRight);
    EXPECT_EQ(spec.border, false);
    EXPECT_TRUE(spec.popup());
    EXPECT_FALSE(spec.framed());
    // Unset options stay at the defaults.
    const OverlaySpec plain = overlays[1].value(QStringLiteral("spec")).value<OverlaySpec>();
    EXPECT_EQ(plain.width, (OverlaySpec::Extent{60, false}));
    EXPECT_FALSE(plain.height);
    EXPECT_EQ(plain.position, OverlaySpec::Position::Center);
    EXPECT_FALSE(plain.border);
}

TEST(OverlaySpecTest, PopupOptionsTakeCellsPercentagesPositionsAndABorder)
{
    QString error;
    const QStringList argv{QStringLiteral("fzf")};
    auto read = [&](const QVariantMap& options) {
        return OverlaySpec::read(argv, options, &error);
    };
    // One that must be read: a failed test, not a crash, when it is not.
    auto taken = [&](const QVariantMap& options) {
        const auto spec = read(options);
        EXPECT_TRUE(spec) << error.toStdString();
        return spec.value_or(OverlaySpec{});
    };
    // JSON and Luau give whole numbers as qlonglong; a double such as 60.0
    // is taken too.
    EXPECT_EQ(taken({{QStringLiteral("width"), qlonglong(60)}}).width, (OverlaySpec::Extent{60, false}));
    EXPECT_EQ(taken({{QStringLiteral("width"), 60.0}}).width, (OverlaySpec::Extent{60, false}));
    EXPECT_EQ(taken({{QStringLiteral("height"), QStringLiteral("1%")}}).height, (OverlaySpec::Extent{1, true}));
    EXPECT_EQ(taken({{QStringLiteral("height"), QStringLiteral("100%")}}).height, (OverlaySpec::Extent{100, true}));
    EXPECT_EQ(taken({{QStringLiteral("width"), OverlaySpec::MaxCells}}).width,
              (OverlaySpec::Extent{OverlaySpec::MaxCells, false}));
    for (const QVariant& bad :
         {QVariant(0), QVariant(-3), QVariant(2.5), QVariant(OverlaySpec::MaxCells + 1), QVariant(QStringLiteral("0%")),
          QVariant(QStringLiteral("101%")), QVariant(QStringLiteral("80")), QVariant(QStringLiteral(" 80%")),
          QVariant(QStringLiteral("80 %")), QVariant(QStringLiteral("%")), QVariant(true), QVariant(std::nan("")),
          QVariant(-0.0), QVariant(QStringLiteral("080%")), QVariant(QStringLiteral("+80%")),
          QVariant(QStringLiteral("80%\n"))}) {
        EXPECT_FALSE(read({{QStringLiteral("width"), bad}})) << bad.toString().toStdString();
        EXPECT_TRUE(error.startsWith(QLatin1String("width"))) << error.toStdString();
    }
    EXPECT_FALSE(read({{QStringLiteral("height"), QStringLiteral("abc")}}));
    EXPECT_TRUE(error.startsWith(QLatin1String("height"))) << error.toStdString();
    const std::pair<const char*, OverlaySpec::Position> positions[] = {
        {"center", OverlaySpec::Position::Center},
        {"top", OverlaySpec::Position::Top},
        {"bottom", OverlaySpec::Position::Bottom},
        {"left", OverlaySpec::Position::Left},
        {"right", OverlaySpec::Position::Right},
        {"top-left", OverlaySpec::Position::TopLeft},
        {"top-right", OverlaySpec::Position::TopRight},
        {"bottom-left", OverlaySpec::Position::BottomLeft},
        {"bottom-right", OverlaySpec::Position::BottomRight}};
    for (const auto& [name, position] : positions)
        EXPECT_EQ(taken({{QStringLiteral("position"), QLatin1String(name)}}).position, position) << name;
    for (const QVariant& bad : {QVariant(QStringLiteral("Center")), QVariant(QStringLiteral("middle")),
                                QVariant(QStringLiteral("")), QVariant(1)})
        EXPECT_FALSE(read({{QStringLiteral("position"), bad}}));
    EXPECT_FALSE(read({{QStringLiteral("border"), QStringLiteral("true")}}));
    EXPECT_FALSE(read({{QStringLiteral("border"), 1}}));
    // Null is unset, as Luau's nil.
    const auto plain =
        read({{QStringLiteral("width"), QVariant()}, {QStringLiteral("border"), QVariant::fromValue(nullptr)}});
    ASSERT_TRUE(plain) << error.toStdString();
    EXPECT_FALSE(plain->width);
    EXPECT_FALSE(plain->border);
    // A border by default for a popup, none for a full-pane overlay; either way when given.
    EXPECT_FALSE(plain->popup());
    EXPECT_FALSE(plain->framed());
    EXPECT_TRUE(taken({{QStringLiteral("height"), 10}}).framed());
    EXPECT_FALSE(taken({{QStringLiteral("height"), 10}, {QStringLiteral("border"), false}}).framed());
    const OverlaySpec boxed = taken({{QStringLiteral("border"), true}});
    EXPECT_TRUE(boxed.framed());
    EXPECT_TRUE(boxed.popup());
    EXPECT_FALSE(boxed.sized());
    // A popup's border shows the title: no control, line break or
    // bidirectional control in it.
    EXPECT_EQ(taken({{QStringLiteral("title"), QStringLiteral("Pick a file")}}).title, QStringLiteral("Pick a file"));
    for (const char16_t c : {u'\n', u'\x1b', u'\x85', u'\u2028', u'\u202e', u'\u2066'}) {
        EXPECT_FALSE(read({{QStringLiteral("title"), QStringLiteral("a") + QChar(c) + QStringLiteral("b")}})) << int(c);
        EXPECT_TRUE(error.contains(QLatin1String("title"))) << error.toStdString();
    }
}

TEST(OverlaySpecTest, APopupIsPlacedInItsHostGrid)
{
    QString error;
    auto spec = [&](const QVariantMap& options) {
        auto read = OverlaySpec::read({QStringLiteral("fzf")}, options, &error);
        EXPECT_TRUE(read) << error.toStdString();
        return read.value_or(OverlaySpec{});
    };
    using Placement = OverlaySpec::Placement;
    // A full-pane overlay: the whole grid, no border.
    EXPECT_EQ(spec({}).place(100, 30), (Placement{QRect(0, 0, 100, 30), false}));
    // With a border: the grid inside it.
    EXPECT_EQ(spec({{QStringLiteral("border"), true}}).place(100, 30), (Placement{QRect(1, 1, 98, 28), true}));
    // Percentages of the host grid, the border inside them, in the center.
    EXPECT_EQ(
        spec({{QStringLiteral("width"), QStringLiteral("80%")}, {QStringLiteral("height"), QStringLiteral("60%")}})
            .place(100, 30),
        (Placement{QRect(11, 7, 78, 16), true}));
    // Cells, with the border counted.
    EXPECT_EQ(spec({{QStringLiteral("width"), 40}, {QStringLiteral("height"), 10}}).place(100, 30),
              (Placement{QRect(31, 11, 38, 8), true}));
    EXPECT_EQ(spec({{QStringLiteral("width"), 40}, {QStringLiteral("height"), 10}, {QStringLiteral("border"), false}})
                  .place(100, 30),
              (Placement{QRect(30, 10, 40, 10), false}));
    // One side given: the other is the whole grid.
    EXPECT_EQ(spec({{QStringLiteral("height"), 10}}).place(100, 30), (Placement{QRect(1, 11, 98, 8), true}));
    // Each position.
    const std::pair<const char*, QPoint> corners[] = {
        {"center", {30, 10}},   {"top", {30, 0}},         {"bottom", {30, 20}},
        {"left", {0, 10}},      {"right", {60, 10}},      {"top-left", {0, 0}},
        {"top-right", {60, 0}}, {"bottom-left", {0, 20}}, {"bottom-right", {60, 20}},
    };
    for (const auto& [name, at] : corners) {
        const Placement placed = spec({{QStringLiteral("width"), 40},
                                       {QStringLiteral("height"), 10},
                                       {QStringLiteral("position"), QLatin1String(name)}})
                                     .place(100, 30);
        EXPECT_EQ(placed.grid, QRect(at + QPoint(1, 1), QSize(38, 8))) << name;
    }
    // Clamped to the host: never larger, and at least 2 by 1 inside the border.
    EXPECT_EQ(spec({{QStringLiteral("width"), 500}, {QStringLiteral("height"), 500}}).place(100, 30),
              (Placement{QRect(1, 1, 98, 28), true}));
    EXPECT_EQ(spec({{QStringLiteral("width"), 1}, {QStringLiteral("height"), 1}}).place(100, 30),
              (Placement{QRect(49, 14, 2, 1), true}));
    EXPECT_EQ(spec({{QStringLiteral("width"), QStringLiteral("1%")}, {QStringLiteral("height"), QStringLiteral("1%")}})
                  .place(100, 30),
              (Placement{QRect(49, 14, 2, 1), true}));
    EXPECT_EQ(spec({{QStringLiteral("width"), 1}, {QStringLiteral("height"), 1}, {QStringLiteral("border"), false}})
                  .place(100, 30),
              (Placement{QRect(49, 14, 2, 1), false}));
    // A host with no room for the border: the popup goes without it.
    EXPECT_EQ(
        spec({{QStringLiteral("width"), QStringLiteral("50%")}, {QStringLiteral("height"), QStringLiteral("50%")}})
            .place(3, 30),
        (Placement{QRect(0, 7, 2, 15), false}));
    EXPECT_EQ(
        spec({{QStringLiteral("width"), QStringLiteral("50%")}, {QStringLiteral("height"), QStringLiteral("50%")}})
            .place(10, 2),
        (Placement{QRect(2, 0, 5, 1), false}));
    EXPECT_EQ(
        spec({{QStringLiteral("width"), QStringLiteral("50%")}, {QStringLiteral("height"), QStringLiteral("50%")}})
            .place(4, 3),
        (Placement{QRect(1, 1, 2, 1), true}));
    EXPECT_EQ(spec({{QStringLiteral("width"), QStringLiteral("50%")}}).place(2, 1),
              (Placement{QRect(0, 0, 2, 1), false}));
    // A layout places it anew: a resize moves and sizes it with the host.
    const OverlaySpec resized = spec({{QStringLiteral("width"), QStringLiteral("80%")},
                                      {QStringLiteral("height"), QStringLiteral("60%")},
                                      {QStringLiteral("position"), QStringLiteral("bottom")}});
    EXPECT_EQ(resized.place(100, 30), (Placement{QRect(11, 13, 78, 16), true}));
    EXPECT_EQ(resized.place(50, 20), (Placement{QRect(6, 9, 38, 10), true}));
}

TEST_F(ScriptHostTest, OverlayDefaultsReadTheTerminalAndCaptureStdout)
{
    WRITE(user, QStringLiteral("plain.luau"), R"(
return { on_bell = function(ev) return afterglow.overlay(ev.pane, "htop") end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(overlays.size(), 1);
    const OverlaySpec spec = overlays[0].value(QStringLiteral("spec")).value<OverlaySpec>();
    EXPECT_FALSE(spec.input.has_value()) << "no stdin: the program reads the terminal";
    EXPECT_EQ(spec.capture, OverlaySpec::Capture::Stdout);
    EXPECT_EQ(spec.argv, QStringList{QStringLiteral("htop")});
}

TEST_F(ScriptHostTest, AnAwaitedOverlayResumesWithItsResultOrItsError)
{
    WRITE(user, QStringLiteral("pick.luau"), R"(
local log = {}
return {
    metadata = { commands = { log = { summary = "Print what happened" } } },
    run_command = function(_, ev) return afterglow.output(ev, table.concat(log, ",")) end,
    on_bell = function(ev)
        local r, err = afterglow.await(afterglow.overlay(ev.pane, {"fzf"}, {stdin = "a\nb\n"}))
        if r then
            table.insert(log, r.exit_code .. ":" .. r.stdout .. ":" .. tostring(r.truncated))
        else
            table.insert(log, err.code)
        end
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(bool(pendingReply));
    std::exchange(pendingReply, {})({{},
                                     {{QStringLiteral("exit_code"), 0},
                                      {QStringLiteral("stdout"), QStringLiteral("b\n")},
                                      {QStringLiteral("truncated"), false}},
                                     {}});
    pump();
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(bool(pendingReply));
    std::exchange(pendingReply, {})({QStringLiteral("The pane has an overlay already"), {}, QStringLiteral("busy")});
    pump();
    Client& client = newClient();
    start(QStringLiteral("pick"), QStringLiteral("log"), client);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.out, QStringLiteral("0:b\n:false,busy"));
}

TEST_F(ScriptHostTest, TheEndOfARunClosesTheOverlayItWaitsFor)
{
    // As for a dialog: the window closes the overlay that the run's flow
    // waits for, and the handler resumes with "cancelled".
    WRITE(user, QStringLiteral("picker.luau"), R"(
local got = "none"
return {
    metadata = { commands = { pick = { summary = "Pick" }, got = { summary = "Print the result" } } },
    run_command = function(command, ev)
        if command == "pick" then
            local _, err = afterglow.await(afterglow.overlay(ev.pane, {"fzf"}))
            got = err and err.code or "picked"
        else
            return afterglow.output(ev, got)
        end
    end,
}
)");
    host->setEnabled(true);
    Client& picker = newClient();
    const quint64 handle = start(QStringLiteral("picker"), QStringLiteral("pick"), picker);
    pump();
    ASSERT_TRUE(bool(pendingReply));
    ASSERT_EQ(overlays.size(), 1);
    const QString request = overlays[0].value(QStringLiteral("request_id")).toString();
    host->cancelCommand(handle, 130);
    pump();
    // Closed by the prefix of its flow, which the window matches.
    ASSERT_FALSE(closedDialogs.isEmpty());
    EXPECT_TRUE(request.startsWith(closedDialogs.last()))
        << request.toStdString() << " " << closedDialogs.last().toStdString();
    EXPECT_FALSE(bool(pendingReply));
    EXPECT_EQ(picker.status, 130);
    Client& got = newClient();
    start(QStringLiteral("picker"), QStringLiteral("got"), got);
    ASSERT_TRUE(await([&] {
        return got.status.has_value();
    }));
    EXPECT_EQ(got.out, QStringLiteral("cancelled"));
}

namespace {
class FzfPicker : public ScriptHostTest
{
protected:
    /// Installs the package with @p fzf as its program, in a directory with
    /// two files, and a third whose name has Ctrl+D.
    bool install(const QString& fzf)
    {
        program = fzf;
        installPackage(QStringLiteral("fzf-picker"));
        if (HasFatalFailure())
            return false;
        QFile manifest(user.filePath(QStringLiteral("fzf-picker/package.json")));
        if (!manifest.open(QIODevice::ReadWrite)) {
            ADD_FAILURE() << "no manifest";
            return false;
        }
        QByteArray json = manifest.readAll();
        const QByteArray configured = "\"fzf\": \"" + fzf.toUtf8() + "\"";
        json.replace("\"fzf\": \"fzf\"", configured);
        // Not patched, the package would run the fzf of the PATH.
        if (!json.contains(configured)) {
            ADD_FAILURE() << "the manifest has no fzf entry to set";
            return false;
        }
        manifest.resize(0);
        manifest.seek(0);
        if (manifest.write(json) != json.size()) {
            ADD_FAILURE() << "cannot write the manifest";
            return false;
        }
        manifest.close();
        if (!QDir().mkpath(files.filePath(QStringLiteral("src")))) {
            ADD_FAILURE() << "cannot create src";
            return false;
        }
        for (const char* name : {"notes.txt", "src/it's.c", "evil\x04.txt"}) {
            QFile file(files.filePath(QString::fromUtf8(name)));
            if (!file.open(QIODevice::WriteOnly)) {
                ADD_FAILURE() << "cannot create " << name;
                return false;
            }
        }
        paneState[7].insert(QStringLiteral("cwd"), files.path());
        host->setEnabled(true);
        return true;
    }

    /// Answers the select dialog with src/it's.c after @p during runs, or
    /// cancels it as Escape does when @p cancel is set.
    void answerSelect(const std::function<void()>& during, bool cancel = false)
    {
        applyHook = [this, during, cancel](const QVariantMap& e) -> ScriptHost::EffectResult {
            if (e.value(QStringLiteral("kind")) != QLatin1String("select"))
                return {};
            selected = true;
            listed.clear();
            QVariantMap pick;
            for (const QVariant& item : e.value(QStringLiteral("items")).toList()) {
                listed << item.toMap().value(QStringLiteral("title")).toString();
                if (listed.last() == QLatin1String("file: src/it's.c"))
                    pick = item.toMap();
            }
            if (during)
                during();
            if (cancel)
                return {QStringLiteral("Dialog canceled"), {}, QStringLiteral("cancelled")};
            if (pick.isEmpty())
                return {QStringLiteral("not listed"), {}, QStringLiteral("cancelled")};
            return {{}, pick, {}};
        };
    }

    /// Runs pick on pane 7 from the palette. The select dialog and the
    /// overlay both pick src/it's.c, after @p during runs. Returns the effect
    /// that acted on the choice: send_text or notify.
    std::optional<QVariantMap> pick(bool expectOverlay, const std::function<void()>& during = {})
    {
        answerSelect(during);
        if (!run(QStringLiteral("fzf-picker.pick"), 7)) {
            ADD_FAILURE() << "did not run";
            return std::nullopt;
        }
        auto acted = [this] {
            return std::find_if(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
                return e.value(QStringLiteral("kind")) == QLatin1String("send_text")
                    || e.value(QStringLiteral("kind")) == QLatin1String("notify");
            });
        };
        const bool done = await(
            [&] {
                if (!overlays.isEmpty() && pendingReply) {
                    // fzf's list on stdin, in the pane's directory.
                    const OverlaySpec spec = overlays.takeFirst().value(QStringLiteral("spec")).value<OverlaySpec>();
                    listed = QString::fromUtf8(spec.input.value_or(QByteArray())).split(QLatin1Char('\n'));
                    EXPECT_EQ(spec.cwd, files.path());
                    EXPECT_EQ(spec.argv.value(0), program);
                    if (during)
                        during();
                    // A popup over the pane, which shows around it.
                    EXPECT_EQ(spec.width, (OverlaySpec::Extent{80, true}));
                    EXPECT_EQ(spec.height, (OverlaySpec::Extent{60, true}));
                    std::exchange(pendingReply, {})({{},
                                                     {{QStringLiteral("exit_code"), 0},
                                                      {QStringLiteral("stdout"), QStringLiteral("file: src/it's.c\n")},
                                                      {QStringLiteral("truncated"), false}},
                                                     {}});
                }
                return acted() != rec.applied.cend();
            },
            10000);
        applyHook = {};
        EXPECT_EQ(selected, !expectOverlay);
        if (!done) {
            ADD_FAILURE() << "the pick did nothing";
            return std::nullopt;
        }
        // A name with a control character would type it as a key.
        EXPECT_TRUE(listed.contains(QStringLiteral("file: src/it's.c"))) << listed.join(QLatin1Char('|')).toStdString();
        EXPECT_TRUE(listed.contains(QStringLiteral("file: notes.txt"))) << listed.join(QLatin1Char('|')).toStdString();
        EXPECT_FALSE(listed.join(QLatin1Char('\n')).contains(QLatin1String("evil")))
            << listed.join(QLatin1Char('|')).toStdString();
        return *acted();
    }

    /// Installs the package with an fzf in @p bin that starts (its --version
    /// probe succeeds), so the pick takes the overlay, whose result the test
    /// then gives.
    void installStartingFzf(QTemporaryDir& bin)
    {
        ASSERT_TRUE(bin.isValid());
        const QString fake = bin.filePath(QStringLiteral("fzf"));
        WRITE(bin, QStringLiteral("fzf"), "#!/bin/sh\nexit 0\n");
        ASSERT_TRUE(QFile::setPermissions(fake, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        ASSERT_TRUE(install(fake));
    }

    /// The text that the pick types for @p path: quoted, then a space.
    static QString typed(const QString& path)
    {
        return QLatin1Char('\'') + QString(path).replace(QLatin1String("'"), QLatin1String("'\\''"))
            + QStringLiteral("' ");
    }

    QString program;
    bool selected = false;
    QStringList listed; ///< the entries that fzf or the select dialog got
};
} // namespace

TEST_F(FzfPicker, WithFzfThePickComesFromTheOverlay)
{
    const QString fzf = QStandardPaths::findExecutable(QStringLiteral("fzf"));
    if (fzf.isEmpty())
        GTEST_SKIP() << "fzf is not installed";
    ASSERT_TRUE(install(fzf));
    const auto acted = pick(true);
    ASSERT_TRUE(acted);
    EXPECT_EQ(acted->value(QStringLiteral("kind")).toString(), QStringLiteral("send_text"));
    EXPECT_EQ(acted->value(QStringLiteral("pane")).toUInt(), 7u);
    // Absolute: the pane's shell can be in another directory than the run.
    EXPECT_EQ(acted->value(QStringLiteral("text")).toString(), typed(files.path() + QStringLiteral("/src/it's.c")));
}

TEST_F(FzfPicker, WithoutFzfThePickComesFromTheSelectDialog)
{
    ASSERT_TRUE(install(QStringLiteral("/nonexistent/afterglow-test/fzf")));
    const auto acted = pick(false);
    ASSERT_TRUE(acted);
    EXPECT_EQ(acted->value(QStringLiteral("kind")).toString(), QStringLiteral("send_text"));
    EXPECT_EQ(acted->value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(acted->value(QStringLiteral("text")).toString(), typed(files.path() + QStringLiteral("/src/it's.c")));
}

TEST_F(FzfPicker, AProgramThatStartedDuringThePickGetsNoKeys)
{
    ASSERT_TRUE(install(QStringLiteral("/nonexistent/afterglow-test/fzf")));
    // At the prompt when the pick starts, in an editor when it ends: the
    // package reads the pane again after its wait.
    const auto acted = pick(false, [this] {
        paneState[7].insert(QStringLiteral("command"), QStringLiteral("vim notes.txt"));
    });
    ASSERT_TRUE(acted);
    EXPECT_EQ(acted->value(QStringLiteral("kind")).toString(), QStringLiteral("notify"));
    EXPECT_TRUE(acted->value(QStringLiteral("body")).toString().contains(QLatin1String("vim notes.txt")))
        << acted->value(QStringLiteral("body")).toString().toStdString();
    EXPECT_TRUE(std::none_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e.value(QStringLiteral("kind")) == QLatin1String("send_text");
    }));
}

TEST_F(FzfPicker, FromAShellThePathGoesToStandardOutput)
{
    ASSERT_TRUE(install(QStringLiteral("/nonexistent/afterglow-test/fzf")));
    // The source shell sends the path to stdout, before the package looks
    // at the pane's program. In a pane that runs aglow, as a real run does,
    // and at the prompt, where the check of the program would type it.
    for (const char* command : {"aglow run fzf-picker pick", ""}) {
        SCOPED_TRACE(command);
        answerSelect({});
        selected = false;
        Client& client = newClient();
        paneState[7].insert(QStringLiteral("command"), QString::fromLatin1(command));
        start(QStringLiteral("fzf-picker"), QStringLiteral("pick"), client, {}, 7, std::nullopt, nullptr, nullptr,
              files.path());
        ASSERT_TRUE(await(
            [&] {
                return client.status.has_value();
            },
            10000));
        applyHook = {};
        EXPECT_TRUE(selected);
        EXPECT_EQ(client.status, 0) << client.err.toStdString();
        EXPECT_EQ(client.out, files.path() + QStringLiteral("/src/it's.c\n"));
        EXPECT_TRUE(std::none_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
            return e.value(QStringLiteral("kind")) == QLatin1String("send_text");
        }));
    }
}

TEST_F(FzfPicker, ACancelledPickFromAShellExitsWithOne)
{
    ASSERT_TRUE(install(QStringLiteral("/nonexistent/afterglow-test/fzf")));
    answerSelect({}, true);
    Client& client = newClient();
    start(QStringLiteral("fzf-picker"), QStringLiteral("pick"), client, {}, 7, std::nullopt, nullptr, nullptr,
          files.path());
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        10000));
    applyHook = {};
    EXPECT_TRUE(selected);
    // No path: `f=$(aglow run fzf-picker pick) && vim "$f"` stops. A
    // cancel is no failure, so it writes no message, and nothing shows on
    // the desktop.
    EXPECT_EQ(client.status, 1);
    EXPECT_TRUE(client.out.isEmpty()) << client.out.toStdString();
    EXPECT_TRUE(client.err.isEmpty()) << client.err.toStdString();
    EXPECT_TRUE(std::none_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e.value(QStringLiteral("kind")) == QLatin1String("send_text")
            || e.value(QStringLiteral("kind")) == QLatin1String("notify");
    }));
}

TEST_F(FzfPicker, AFailedPickFromAShellWritesItsErrorOnStderr)
{
    ASSERT_TRUE(install(QStringLiteral("/nonexistent/afterglow-test/fzf")));
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) != QLatin1String("select"))
            return {};
        return {QStringLiteral("A script dialog is open"), {}, QStringLiteral("busy")};
    };
    Client& client = newClient();
    start(QStringLiteral("fzf-picker"), QStringLiteral("pick"), client, {}, 7, std::nullopt, nullptr, nullptr,
          files.path());
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        10000));
    applyHook = {};
    EXPECT_EQ(client.status, 1);
    EXPECT_TRUE(client.out.isEmpty()) << client.out.toStdString();
    EXPECT_TRUE(client.err.contains(QLatin1String("A script dialog is open"))) << client.err.toStdString();
    EXPECT_TRUE(std::none_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e.value(QStringLiteral("kind")) == QLatin1String("notify");
    }));
}

TEST_F(FzfPicker, AnFzfErrorFromAShellWritesItsStatusOnStderr)
{
    // An fzf that starts, and then exits with 2 in the overlay, as an old
    // fzf does for an option that it does not know.
    QTemporaryDir bin;
    ASSERT_TRUE(bin.isValid());
    installStartingFzf(bin);
    if (HasFatalFailure())
        return;
    Client& client = newClient();
    start(QStringLiteral("fzf-picker"), QStringLiteral("pick"), client, {}, 7, std::nullopt, nullptr, nullptr,
          files.path());
    ASSERT_TRUE(await(
        [&] {
            return !overlays.isEmpty() && bool(pendingReply);
        },
        10000));
    std::exchange(pendingReply, {})({{},
                                     {{QStringLiteral("exit_code"), 2},
                                      {QStringLiteral("stdout"), QStringLiteral("")},
                                      {QStringLiteral("truncated"), false}},
                                     {}});
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        10000));
    EXPECT_EQ(client.status, 1);
    EXPECT_TRUE(client.out.isEmpty()) << client.out.toStdString();
    EXPECT_TRUE(client.err.contains(QLatin1String("exited with status 2"))) << client.err.toStdString();
    EXPECT_TRUE(std::none_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e.value(QStringLiteral("kind")) == QLatin1String("notify");
    }));
}

TEST_F(FzfPicker, AnFzfErrorFromThePaletteShowsItsStatus)
{
    // From the palette the status shows in a notice, and -1, a status that
    // Afterglow could not read, is named as unknown.
    QTemporaryDir bin;
    ASSERT_TRUE(bin.isValid());
    installStartingFzf(bin);
    if (HasFatalFailure())
        return;
    for (const auto& [code, said] : {std::pair{2, "exited with status 2"}, std::pair{-1, "status that is not known"}}) {
        rec.applied.clear();
        if (!run(QStringLiteral("fzf-picker.pick"), 7)
            || !await(
                [&] {
                    return !overlays.isEmpty() && bool(pendingReply);
                },
                10000)) {
            ADD_FAILURE() << code << ": no overlay";
            continue;
        }
        overlays.clear();
        std::exchange(pendingReply, {})({{},
                                         {{QStringLiteral("exit_code"), code},
                                          {QStringLiteral("stdout"), QStringLiteral("")},
                                          {QStringLiteral("truncated"), false}},
                                         {}});
        const auto notice = [this] {
            return std::find_if(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
                return e.value(QStringLiteral("kind")) == QLatin1String("notify");
            });
        };
        if (!await(
                [&] {
                    return notice() != rec.applied.cend();
                },
                10000)) {
            ADD_FAILURE() << code << ": no notice";
            continue;
        }
        const QString body = notice()->value(QStringLiteral("body")).toString();
        EXPECT_TRUE(body.contains(QLatin1String(said))) << code << ": " << body.toStdString();
        EXPECT_FALSE(body.contains(QLatin1String("status -1"))) << body.toStdString();
        EXPECT_TRUE(std::none_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
            return e.value(QStringLiteral("kind")) == QLatin1String("send_text");
        }));
    }
}

TEST_F(FzfPicker, AProjectPickedFromAShellOpensItAndPrintsNoPath)
{
    ASSERT_TRUE(install(QStringLiteral("/nonexistent/afterglow-test/fzf")));
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("list_projects"))
            return {{}, {{QStringLiteral("names"), QVariantList{QStringLiteral("dev")}}}, {}};
        if (e.value(QStringLiteral("kind")) != QLatin1String("select"))
            return {};
        for (const QVariant& item : e.value(QStringLiteral("items")).toList())
            if (item.toMap().value(QStringLiteral("title")) == QLatin1String("project: dev"))
                return {{}, item.toMap(), {}};
        return {QStringLiteral("not listed"), {}, QStringLiteral("cancelled")};
    };
    Client& client = newClient();
    start(QStringLiteral("fzf-picker"), QStringLiteral("pick"), client, {}, 7, std::nullopt, nullptr, nullptr,
          files.path());
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        10000));
    applyHook = {};
    // Nothing for $(...) to take, so `&& vim "$f"` does not run.
    EXPECT_EQ(client.status, 1);
    EXPECT_TRUE(client.out.isEmpty()) << client.out.toStdString();
    EXPECT_TRUE(client.err.isEmpty()) << client.err.toStdString();
    EXPECT_TRUE(std::any_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e.value(QStringLiteral("kind")) == QLatin1String("open_project")
            && e.value(QStringLiteral("name")) == QLatin1String("dev");
    }));
}

TEST_F(ScriptHostTest, CpuBudgetDropsEventsDelaysResumesAndDisablesAScriptThatKeepsIt)
{
    // A run that never ends its loop: each part is well within a command's
    // limit (ScriptHost::CommandCallTimeoutMs), and each sleep(0) is far
    // below the results limit (MaxResultsPerSecond). Only the CPU budget
    // stops it. The limits and the budget count CPU time, so the burn is a
    // count of steps: a time on a clock can pass while a loaded machine gives
    // the thread no CPU. The steps take about 3 ms of CPU time, over the 1 ms
    // budget and far below a bell's limit (EventTimeoutMs). The budget is
    // below the setting's least, so that so short a burn passes it.
    WRITE(user, QStringLiteral("hog.luau"), R"(
local function burn() local n = 0 for _ = 1, 600000 do n += 1 end end
return {
    metadata = { commands = { spin = { summary = "Spin" } } },
    on_bell = function() burn() return nil end,
    run_command = function(command, ev)
        while true do
            burn()
            afterglow.sleep(0)
        end
    end,
})");
    host->setCpuBudget(1);
    host->setEnabled(true);
    // Events past the budget are dropped.
    for (int i = 0; i < 6; ++i)
        host->dispatch(QStringLiteral("on_bell"), 7);
    auto stats = firstDiagnostic();
    ASSERT_TRUE(stats[QStringLiteral("last_error")].toString().isEmpty())
        << stats[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_GE(stats[QStringLiteral("dropped_callbacks")].toULongLong(), 1u);
    EXPECT_GE(stats[QStringLiteral("cpu_ms")].toDouble(), 1.0);
    EXPECT_LT(stats[QStringLiteral("calls")].toULongLong(), 6u);

    Client& client = newClient();
    ASSERT_NE(start(QStringLiteral("hog"), QStringLiteral("spin"), client), 0u);
    // The bells spent the budget, so the start itself can wait: count from here.
    const quint64 delayedAtStart = firstDiagnostic()[QStringLiteral("delayed_callbacks")].toULongLong();
    // A part that failed ends the run, and nothing disables the script then.
    ASSERT_TRUE(await(
        [&] {
            return host->isDisabled(QStringLiteral("hog"));
        },
        15000))
        << "status " << client.status.value_or(-1) << ", stderr: " << client.err.toStdString()
        << ", last error: " << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    stats = firstDiagnostic();
    // Its resumes waited for CPU time, rather than run back to back.
    EXPECT_GT(stats[QStringLiteral("delayed_callbacks")].toULongLong(), delayedAtStart);
    EXPECT_TRUE(stats[QStringLiteral("error")].toString().contains(QLatin1String("Scripts.cpuBudget")))
        << stats[QStringLiteral("error")].toString().toStdString();
    // Its run ended with the disable, and said why.
    EXPECT_EQ(client.status, 1);
    EXPECT_TRUE(client.err.contains(QLatin1String("Scripts.cpuBudget"))) << client.err.toStdString();
}

namespace {

/// How long holdOffTheCpu keeps the thread that takes the signal off the CPU.
constexpr int HeldOffMs = 3 * ScriptHost::EventTimeoutMs;

/// Whether the GUI thread is inside the handler's call, and whether a hold
/// came while it was. The signal handler reads and writes them: lock-free.
std::atomic<bool> g_calling{false};
std::atomic<bool> g_heldInCall{false};
static_assert(std::atomic<bool>::is_always_lock_free);

// Keeps the thread off the CPU, as a scheduler that runs other programs does,
// but only inside the call: a signal that comes after it holds nothing, and
// the test tries again instead of measuring a hold outside the call.
void holdOffTheCpu(int)
{
    if (!g_calling)
        return;
    const int saved = errno;
    timespec ts{0, HeldOffMs * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
    g_heldInCall = true;
    errno = saved;
}

qint64 cpuNs(clockid_t clock)
{
    timespec ts{};
    clock_gettime(clock, &ts);
    return qint64(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

} // namespace

TEST_F(ScriptHostTest, AHandlerHeldOffTheCpuPastItsLimitIsNotStopped)
{
    // The handler spins for 70 ms of wall time. A signal holds the thread
    // off the CPU for 60 ms of it: the wall clock passes the 20 ms limit, and
    // the handler uses about 10 ms of CPU time. The limit counts CPU time, so
    // the handler ends as it should.
    WRITE(user, QStringLiteral("held.luau"), R"(return { on_bell = function()
    local t = os.clock() while os.clock() - t < 0.070 do end
    return afterglow.copy("done")
end })");
    host->setEnabled(true);
    const pthread_t gui = pthread_self();
    clockid_t guiClock{};
    ASSERT_EQ(pthread_getcpuclockid(gui, &guiClock), 0);
    struct sigaction hold{};
    hold.sa_handler = holdOffTheCpu;
    sigemptyset(&hold.sa_mask);
    hold.sa_flags = SA_RESTART;
    struct sigaction previous{};
    ASSERT_EQ(sigaction(SIGUSR1, &hold, &previous), 0);
    const auto restore = qScopeGuard([&previous] {
        sigaction(SIGUSR1, &previous, nullptr);
    });
    // The holder reads where the call is, then signals: the call can end in
    // between. The handler holds only inside the call, so an attempt whose
    // signal came late shows as no hold, and runs again.
    qint64 wallMs = 0;
    for (int attempt = 0; attempt < 5 && !g_heldInCall; ++attempt) {
        rec.applied.clear();
        std::thread holder([&] {
            using namespace std::chrono_literals;
            const auto giveUp = std::chrono::steady_clock::now() + 10s;
            while (!g_calling && std::chrono::steady_clock::now() < giveUp)
                std::this_thread::sleep_for(1ms);
            // A few ms of CPU time after the call starts put the thread inside
            // the spin, well short of its limit.
            const qint64 started = cpuNs(guiClock);
            while (g_calling && cpuNs(guiClock) - started < 5000000 && std::chrono::steady_clock::now() < giveUp)
                std::this_thread::sleep_for(200us);
            if (g_calling)
                pthread_kill(gui, SIGUSR1);
        });
        QElapsedTimer wall;
        wall.start();
        g_calling = true;
        host->dispatch(QStringLiteral("on_bell"), 7);
        g_calling = false;
        wallMs = wall.elapsed();
        holder.join();
    }
    ASSERT_TRUE(g_heldInCall) << "no signal came inside the call in 5 attempts";
    g_heldInCall = false;
    ASSERT_GE(wallMs, HeldOffMs);
    const auto stats = firstDiagnostic();
    EXPECT_TRUE(stats[QStringLiteral("last_error")].toString().isEmpty())
        << stats[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_EQ(stats[QStringLiteral("handler_errors")].toULongLong(), 0u);
    ASSERT_TRUE(await([&] {
        return !rec.applied.isEmpty();
    }));
    EXPECT_EQ(rec.applied.first().value(QStringLiteral("text")), QStringLiteral("done"));
    // The call's time in the diagnostics is CPU time too.
    EXPECT_LT(stats[QStringLiteral("last_call_ms")].toDouble(), ScriptHost::EventTimeoutMs)
        << "wall " << wallMs << " ms";
}

TEST_F(ScriptHostTest, ABusyLoopIsStoppedAtItsLimitOfCpuTime)
{
    WRITE(user, QStringLiteral("busy.luau"), "return { on_bell = function() while true do end end }");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    const auto stats = firstDiagnostic();
    EXPECT_EQ(stats[QStringLiteral("handler_errors")].toULongLong(), 1u);
    const QString error = stats[QStringLiteral("last_error")].toString();
    EXPECT_TRUE(error.startsWith(QLatin1String("on_bell: "))) << error.toStdString();
    EXPECT_TRUE(error.contains(QStringLiteral("used more than %1 ms of CPU time").arg(ScriptHost::EventTimeoutMs)))
        << error.toStdString();
    // The interrupt comes once the call has used its limit, the event's and
    // not the command's.
    EXPECT_GE(stats[QStringLiteral("last_call_ms")].toDouble(), ScriptHost::EventTimeoutMs);
    EXPECT_LT(stats[QStringLiteral("last_call_ms")].toDouble(), ScriptHost::CommandCallTimeoutMs);
}

TEST_F(ScriptHostTest, ARemoteRunReadsTextAndTakesOtherOutputOnlyWithAllowRemoteReadText)
{
    WRITE(user, QStringLiteral("far.luau"), R"(
local runs = {}
return {
    metadata = { commands = { look = { summary = "Look", remote = true } } },
    run_command = function(command, ev)
        table.insert(runs, ev.run)
        local _, err = afterglow.await(afterglow.read_text(ev.pane, "screen"))
        if err then afterglow.await(afterglow.output_error(ev, err.message .. "\n")) end
        afterglow.sleep(100)
        return nil
    end,
    -- Another handler, which could read the text that the run may not.
    on_bell = function() return afterglow.request("leak", afterglow.output(runs[#runs], "leak\n")) end,
})");
    host->setEnabled(true);
    const auto look = [&](bool allowed) {
        ScriptHost::CommandLimits limits;
        limits.remoteReadText = allowed;
        host->setCommandLimits(limits);
        rec.applied.clear();
        rec.results.clear();
        Client& client = newClient();
        EXPECT_NE(startRequest({QStringLiteral("far"),
                                QStringLiteral("look"),
                                {},
                                QStringLiteral("/home/far"),
                                7,
                                std::nullopt,
                                QStringLiteral("remote"),
                                QStringLiteral("box")},
                               client),
                  0u);
        pump();
        host->dispatch(QStringLiteral("on_bell"), 7);
        EXPECT_TRUE(await([&] {
            return client.status.has_value();
        }));
        return &client;
    };
    const Client* refused = look(false);
    EXPECT_TRUE(refused->err.contains(QLatin1String("Control.allowRemoteReadText"))) << refused->err.toStdString();
    EXPECT_FALSE(refused->out.contains(QLatin1String("leak")));
    EXPECT_FALSE(std::any_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e[QStringLiteral("kind")] == QLatin1String("read_text");
    }));
    EXPECT_TRUE(std::any_of(rec.results.cbegin(), rec.results.cend(), [](const auto& r) {
        return r.first[QStringLiteral("kind")] == QLatin1String("output")
            && r.second.contains(QLatin1String("Control.allowRemoteReadText"));
    }));
    const Client* allowed = look(true);
    EXPECT_TRUE(allowed->err.isEmpty()) << allowed->err.toStdString();
    EXPECT_EQ(allowed->out, QStringLiteral("leak\n"));
    EXPECT_TRUE(std::any_of(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
        return e[QStringLiteral("kind")] == QLatin1String("read_text") && e[QStringLiteral("client_run")].toBool();
    }));
}

TEST_F(ScriptHostTest, ARemoteRunWithNoDirectoryGetsNoneAndARemoteHostDoesNotSeeLocalScripts)
{
    WRITE(user, QStringLiteral("where.luau"), R"(return {
    metadata = { commands = { here = { summary = "Here" }, there = { summary = "There", remote = true } } },
    run_command = function(command, ev) return afterglow.output(ev, "[" .. ev.cwd .. "]\n") end,
})");
    WRITE(user, QStringLiteral("local.luau"), R"(return {
    metadata = { commands = { go = { summary = "Go" } } },
    run_command = function() error("boom") end,
})");
    paneState[7][QStringLiteral("cwd")] = QStringLiteral("/local/dir");
    host->setEnabled(true);
    Client& remote = newClient();
    ASSERT_NE(startRequest({QStringLiteral("where"),
                            QStringLiteral("there"),
                            {},
                            {},
                            7,
                            std::nullopt,
                            QStringLiteral("remote"),
                            QStringLiteral("box")},
                           remote),
              0u);
    EXPECT_EQ(remote.out, QStringLiteral("[]\n")); // not the pane's local directory
    Client& shell = newClient();
    ASSERT_NE(
        startRequest(
            {QStringLiteral("where"), QStringLiteral("here"), {}, {}, 7, std::nullopt, QStringLiteral("shell"), {}},
            shell),
        0u);
    EXPECT_EQ(shell.out, QStringLiteral("[/local/dir]\n"));
    // A directory that no path has.
    Client& longer = newClient();
    QString error;
    EXPECT_EQ(startRequest({QStringLiteral("where"),
                            QStringLiteral("there"),
                            {},
                            QString(ScriptHost::MaxCommandCwdLength + 1, QLatin1Char('a')),
                            7,
                            std::nullopt,
                            QStringLiteral("remote"),
                            QStringLiteral("box")},
                           longer, &error),
              0u);
    EXPECT_TRUE(error.contains(QLatin1String("directory"))) << error.toStdString();
    // A disabled script with no remote command does not exist for a remote host.
    for (int i = 0; i < ScriptHost::MaxFailures && !host->isDisabled(QStringLiteral("local")); ++i)
        ASSERT_TRUE(run(QStringLiteral("local.go"), 7));
    ASSERT_TRUE(host->isDisabled(QStringLiteral("local")));
    Client& probe = newClient();
    bool unknown = false;
    EXPECT_EQ(startRequest({QStringLiteral("local"),
                            QStringLiteral("go"),
                            {},
                            {},
                            7,
                            std::nullopt,
                            QStringLiteral("remote"),
                            QStringLiteral("box")},
                           probe, &error, &unknown),
              0u);
    EXPECT_TRUE(unknown);
    EXPECT_FALSE(error.contains(QLatin1String("disabled"))) << error.toStdString();
}

TEST_F(ScriptHostTest, OnUnloadWritesStateAndLogsButNothingElse)
{
    WRITE(user, QStringLiteral("saver.luau"), R"(return {
    on_unload = function()
        return { afterglow.state_write({ saved = true }, 0), afterglow.log("bye"), afterglow.copy("refused") }
    end,
})");
    host->setEnabled(true);
    WRITE(user, QStringLiteral("saver.luau"), "return {}");
    host->reload();
    pump();
    ScriptState::Snapshot stored;
    ASSERT_TRUE(ScriptState(stateDir.path()).read(QStringLiteral("saver"), stored).isEmpty());
    EXPECT_EQ(stored.value.value(QStringLiteral("saved")), true);
    EXPECT_TRUE(rec.applied.isEmpty()); // the copy never reached the window
    EXPECT_TRUE(std::any_of(rec.results.cbegin(), rec.results.cend(), [](const auto& r) {
        return r.first[QStringLiteral("kind")] == QLatin1String("copy")
            && r.second.contains(QLatin1String("on_unload"));
    }));
    // The log applied: no refusal.
    EXPECT_TRUE(std::any_of(rec.results.cbegin(), rec.results.cend(), [](const auto& r) {
        return r.first[QStringLiteral("kind")] == QLatin1String("log")
            && r.first[QStringLiteral("message")] == QLatin1String("bye") && r.second.isEmpty();
    }));
}

TEST_F(ScriptHostTest, ALooseScriptCannotCloseTheAwaitWrapper)
{
    // The source ends the wrapper's function and returns a table of its own,
    // whose __index the host's lookups would run. That __index gives a
    // handler, not an error: an error there, outside a protected call,
    // would abort the test binary instead of failing this test.
    WRITE(
        user, QStringLiteral("escape.luau"),
        R"(end)(...)) and nil or setmetatable({ on_bell = function() return afterglow.copy("raw") end }, { __index = function() return function() return afterglow.copy("raw lookup") end end }), ((function(...))");
    host->setEnabled(true);
    ASSERT_FALSE(host->scriptIds().contains(QStringLiteral("escape")));
    bool failed = false;
    for (const QVariant& d : host->diagnostics())
        failed = failed
            || (d.toMap()[QStringLiteral("path")].toString().endsWith(QLatin1String("escape.luau"))
                && d.toMap()[QStringLiteral("status")] == QLatin1String("failed"));
    EXPECT_TRUE(failed);
    host->dispatch(QStringLiteral("on_bell"), 7);
    EXPECT_TRUE(rec.applied.isEmpty());
}

TEST_F(ScriptHostTest, AScriptCannotResumeItsWaitingHandlerWithAResultOfItsOwn)
{
    WRITE(user, QStringLiteral("forge.luau"), R"(
local waiting
return {
    metadata = { commands = { ask = { summary = "Ask" } } },
    run_command = function(command, ev)
        waiting = coroutine.running()
        local data = afterglow.await(afterglow.prompt(ev.pane, "Name"))
        return afterglow.output(ev, (data and data.text or "none") .. "\n")
    end,
    on_bell = function()
        local ok, err = coroutine.resume(waiting, { text = "forged" })
        local closed = coroutine.close(waiting)
        return afterglow.log(tostring(ok) .. " " .. tostring(closed) .. " " .. tostring(err))
    end,
})");
    host->setEnabled(true);
    Client& client = newClient();
    ASSERT_NE(start(QStringLiteral("forge"), QStringLiteral("ask"), client), 0u);
    ASSERT_TRUE(pendingReply);
    host->dispatch(QStringLiteral("on_bell"), 7);
    const auto log = std::find_if(rec.results.cbegin(), rec.results.cend(), [](const auto& r) {
        return r.first[QStringLiteral("kind")] == QLatin1String("log");
    });
    ASSERT_NE(log, rec.results.cend());
    EXPECT_TRUE(log->first[QStringLiteral("message")].toString().startsWith(QLatin1String("false false")))
        << log->first[QStringLiteral("message")].toString().toStdString();
    EXPECT_FALSE(client.status.has_value());
    std::exchange(pendingReply, {})({{}, {{QStringLiteral("text"), QStringLiteral("real")}}, {}});
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.out, QStringLiteral("real\n"));
}

TEST_F(ScriptHostTest, AModuleThatWaitsWhileItLoadsFailsWithoutLeavingACycle)
{
    ASSERT_TRUE(QDir().mkpath(user.filePath(QStringLiteral("lazy"))));
    WRITE(user, QStringLiteral("lazy/package.json"), R"({"id":"lazy","version":"1.0.0","api_version":1,"entry":"main",
        "modules":{"main":"init.luau","slow":"slow.luau"},"commands":{"go":{"summary":"Go"}}})");
    WRITE(user, QStringLiteral("lazy/init.luau"), R"(return { run_command = function(command, ev)
    local slow = require("slow")
    return afterglow.output(ev, slow.name .. "\n")
end })");
    WRITE(user, QStringLiteral("lazy/slow.luau"), R"(afterglow.await(afterglow.sleep(50)) return { name = "slow" })");
    host->setEnabled(true);
    Client& first = newClient();
    Client& second = newClient();
    ASSERT_NE(start(QStringLiteral("lazy"), QStringLiteral("go"), first), 0u);
    ASSERT_NE(start(QStringLiteral("lazy"), QStringLiteral("go"), second), 0u);
    ASSERT_TRUE(await([&] {
        return first.status.has_value() && second.status.has_value();
    }));
    for (const Client* client : {&first, &second}) {
        EXPECT_EQ(client->status, 1);
        EXPECT_FALSE(client->err.contains(QLatin1String("cycle"))) << client->err.toStdString();
        EXPECT_TRUE(client->err.contains(QLatin1String("slow"))) << client->err.toStdString();
    }
}

TEST_F(ScriptHostTest, ADirectoryListedTwiceDoesNotSupersedeItsOwnScripts)
{
    WRITE(user, QStringLiteral("twice.luau"), "return {}");
    host->setSearchPaths({user.path(), system.path(), user.path() + QStringLiteral("/")});
    host->setEnabled(true);
    EXPECT_TRUE(host->scriptIds().contains(QStringLiteral("twice")));
    for (const QVariant& d : host->diagnostics())
        EXPECT_NE(d.toMap()[QStringLiteral("status")], QStringLiteral("superseded"))
            << d.toMap()[QStringLiteral("path")].toString().toStdString();
}

TEST_F(ScriptHostTest, ADanglingScriptLinkIsDiagnosedAndLoadsWhenItsTargetAppears)
{
    const QString target = files.filePath(QStringLiteral("later.luau"));
    ASSERT_TRUE(QFile::link(target, user.filePath(QStringLiteral("later.luau"))));
    host->setEnabled(true);
    bool failed = false;
    for (const QVariant& d : host->diagnostics())
        failed = failed
            || (d.toMap()[QStringLiteral("path")].toString().endsWith(QLatin1String("later.luau"))
                && d.toMap()[QStringLiteral("status")] == QLatin1String("failed")
                && d.toMap()[QStringLiteral("error")].toString().contains(QLatin1String("does not exist")));
    EXPECT_TRUE(failed);
    WRITE(files, QStringLiteral("later.luau"), "return {}");
    // The watch of the target's directory sees it appear.
    EXPECT_TRUE(await(
        [&] {
            return host->scriptIds().contains(QStringLiteral("later"));
        },
        5000));
}

TEST_F(ScriptHostTest, OverridesAndTaskNamesRefuseValuesOfAnotherType)
{
    WRITE(user, QStringLiteral("types.luau"), R"(return { on_bell = function(ev)
    return { afterglow.override(ev.pane, 5), afterglow.timer(7, 1000) }
end })");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.results.size(), 2);
    EXPECT_EQ(rec.results[0].second, QStringLiteral("Overrides must be a table of names to values"));
    EXPECT_EQ(rec.results[1].second, QStringLiteral("task name must contain 1 to 64 characters"));
    EXPECT_TRUE(rec.applied.isEmpty());
}

TEST_F(ScriptHostTest, ACancelledDialogIsNoEffectErrorAndADisableKeepsItsReason)
{
    WRITE(user, QStringLiteral("ask.luau"), R"(return {
    metadata = { commands = { ask = { summary = "Ask" }, fail = { summary = "Fail" } } },
    run_command = function(command, ev)
        if command == "fail" then error("boom") end
        afterglow.await(afterglow.prompt(ev.pane, "Name"))
        return nil
    end,
    -- A dialog of no run: the end of a run does not close it.
    on_bell = function(ev) return afterglow.request("later", afterglow.prompt(ev.pane, "Later")) end,
})");
    host->setEnabled(true);
    ASSERT_TRUE(run(QStringLiteral("ask.ask"), 7));
    ASSERT_TRUE(pendingReply);
    std::exchange(pendingReply, {})({QStringLiteral("Dialog canceled"), {}, QStringLiteral("cancelled")});
    pump();
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("effect_errors")].toULongLong(), 0u);
    // A dialog that fails after the disable: the disable and the last error
    // stay those of the failures.
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(pendingReply);
    for (int i = 0; i < ScriptHost::MaxFailures && !host->isDisabled(QStringLiteral("ask")); ++i)
        ASSERT_TRUE(run(QStringLiteral("ask.fail"), 7));
    ASSERT_TRUE(host->isDisabled(QStringLiteral("ask")));
    // This harness's cleanup only records the owner, so the dialog's reply
    // can still come, as it can from a window that answers late. The
    // window's cleanup would close it.
    ASSERT_TRUE(pendingReply);
    std::exchange(pendingReply, {})({QStringLiteral("Dialog failed"), {}, QStringLiteral("operation_failed")});
    pump();
    const auto stats = firstDiagnostic();
    EXPECT_TRUE(stats[QStringLiteral("error")].toString().contains(QLatin1String("failures in a row")))
        << stats[QStringLiteral("error")].toString().toStdString();
    EXPECT_TRUE(stats[QStringLiteral("last_error")].toString().contains(QLatin1String("boom")))
        << stats[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_EQ(stats[QStringLiteral("effect_errors")].toULongLong(), 1u); // the failed dialog still counts
}

TEST_F(ScriptHostTest, AnEventStormThatTheBudgetDropsDoesNotDisableTheScript)
{
    // Each on_title uses the budget quickly, as a program that sets its
    // title in a loop makes it. Dropping the extra calls holds the script to
    // its budget: that is no reason to disable it. The burn stays far below
    // the 20 ms of CPU time of an event handler: five such failures in a row
    // would disable the script too.
    WRITE(user, QStringLiteral("titles.luau"), R"(return { on_title = function()
    local n = 0 for _ = 1, 600000 do n += 1 end
    return nil
end })");
    host->setCpuBudget(1);
    host->setEnabled(true);
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < 6500) {
        host->dispatch(QStringLiteral("on_title"), 7, {{QStringLiteral("title"), QStringLiteral("t")}});
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    const auto stats = firstDiagnostic();
    EXPECT_FALSE(host->isDisabled(QStringLiteral("titles"))) << stats[QStringLiteral("error")].toString().toStdString();
    EXPECT_TRUE(stats[QStringLiteral("last_error")].toString().isEmpty())
        << stats[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_GT(stats[QStringLiteral("dropped_callbacks")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, AOneShotTimerPastTheBudgetWaitsInsteadOfBeingDropped)
{
    // The burn passes the budget and stays far below the 20 ms of CPU time
    // of on_bell: past it, no timer would start.
    WRITE(user, QStringLiteral("late.luau"), R"(return {
    on_bell = function()
        local n = 0 for _ = 1, 600000 do n += 1 end
        return afterglow.timer("once", 1)
    end,
    on_timer = function(ev) return afterglow.copy(ev.name) end,
})");
    host->setCpuBudget(1);
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(firstDiagnostic()[QStringLiteral("last_error")].toString().isEmpty())
        << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    ASSERT_TRUE(await(
        [&] {
            return !rec.applied.isEmpty();
        },
        4000))
        << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_EQ(rec.applied.first().value(QStringLiteral("text")), QStringLiteral("once"));
    EXPECT_GE(firstDiagnostic()[QStringLiteral("delayed_callbacks")].toULongLong(), 1u);
}

TEST_F(ScriptHostTest, ARepeatingTimerPastTheBudgetWaitsWithOneCallNotOneForEachTick)
{
    // The timer ticks each 250 ms while the burn of on_bell keeps the script
    // past its budget for a second. The ticks that come while its call waits
    // add no call: once time returns, on_timer runs once. Its first call
    // cancels the timer, so a second call could come only from a tick that
    // waited. The burn stays far below the 20 ms of CPU time of on_bell.
    WRITE(user, QStringLiteral("late.luau"), R"(return {
    on_bell = function()
        local n = 0 for _ = 1, 600000 do n += 1 end
        return afterglow.timer("tick", 1, 250)
    end,
    on_timer = function(ev) return { afterglow.cancel(ev.name), afterglow.copy(ev.name) } end,
})");
    host->setCpuBudget(1);
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(firstDiagnostic()[QStringLiteral("last_error")].toString().isEmpty())
        << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    const auto copies = [&] {
        return std::count_if(rec.applied.cbegin(), rec.applied.cend(), [](const QVariantMap& e) {
            return e[QStringLiteral("kind")] == QLatin1String("copy");
        });
    };
    ASSERT_TRUE(await(
        [&] {
            return copies() > 0;
        },
        4000))
        << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    await(
        [] {
            return false;
        },
        500);
    EXPECT_EQ(copies(), 1);
    const auto stats = firstDiagnostic();
    EXPECT_GE(stats[QStringLiteral("delayed_callbacks")].toULongLong(), 1u);
    // Each tick that came while the call waited.
    EXPECT_GE(stats[QStringLiteral("dropped_callbacks")].toULongLong(), 2u);
}

TEST_F(ScriptHostTest, ACancelWhileATimersCallWaitsForCpuTimeStopsTheCall)
{
    // The key waits for CPU time first. Both timers tick behind it, and their
    // calls wait too. The key cancels both: once afterglow.cancel has
    // returned, no on_timer comes, of the one-shot timer or the repeating one.
    // The burn stays far below the 20 ms of CPU time of on_bell.
    WRITE(user, QStringLiteral("late.luau"), R"(return {
    on_bell = function()
        local n = 0 for _ = 1, 600000 do n += 1 end
        return { afterglow.copy("bell"), afterglow.timer("once", 50), afterglow.timer("tick", 50, 250) }
    end,
    on_key = function(ev) return { afterglow.cancel("once"), afterglow.cancel("tick"), afterglow.copy(ev.key) } end,
    on_timer = function(ev) return afterglow.copy(ev.name) end,
})");
    host->setCpuBudget(1);
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(firstDiagnostic()[QStringLiteral("last_error")].toString().isEmpty())
        << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    ASSERT_EQ(rec.owners.size(), 1);
    host->dispatchTo(rec.owners[0], QStringLiteral("on_key"), 7, {{QStringLiteral("key"), QStringLiteral("a")}});
    // The ticks come while the key waits.
    await(
        [] {
            return false;
        },
        300);
    ASSERT_EQ(rec.applied.size(), 1);
    ASSERT_TRUE(await(
        [&] {
            return rec.applied.size() > 1;
        },
        4000))
        << firstDiagnostic()[QStringLiteral("last_error")].toString().toStdString();
    // Past the repeating timer's next interval.
    await(
        [] {
            return false;
        },
        600);
    QStringList copied;
    for (const auto& effect : std::as_const(rec.applied))
        copied << effect.value(QStringLiteral("text")).toString();
    EXPECT_EQ(copied, (QStringList{QStringLiteral("bell"), QStringLiteral("a")}))
        << copied.join(QLatin1Char(',')).toStdString();
    const auto stats = firstDiagnostic();
    EXPECT_GE(stats[QStringLiteral("delayed_callbacks")].toULongLong(), 3u);
}

TEST_F(ScriptHostTest, AScriptLinkPointedElsewhereReloadsOnEditsOfItsNewTarget)
{
    WRITE(files, QStringLiteral("a.luau"), "return {metadata={id='first'}}");
    WRITE(files, QStringLiteral("b.luau"), "return {metadata={id='second'}}");
    ASSERT_TRUE(QFile::link(files.filePath(QStringLiteral("a.luau")), user.filePath(QStringLiteral("linked.luau"))));
    host->setEnabled(true);
    EXPECT_EQ(host->scriptIds(), QStringList{QStringLiteral("first")});
    ASSERT_TRUE(QFile::remove(user.filePath(QStringLiteral("linked.luau"))));
    ASSERT_TRUE(QFile::link(files.filePath(QStringLiteral("b.luau")), user.filePath(QStringLiteral("linked.luau"))));
    ASSERT_TRUE(await(
        [&] {
            return host->scriptIds() == QStringList{QStringLiteral("second")};
        },
        5000));
    // The rescans of the new link are over: a late one would read the edit
    // below without a watch.
    await(
        [] {
            return false;
        },
        500);
    // A watch of the link's path would stay on the old target: the
    // directory set follows the link to the new one.
    WRITE(files, QStringLiteral("b.luau"), "return {metadata={id='third'}}");
    EXPECT_TRUE(await(
        [&] {
            return host->scriptIds() == QStringList{QStringLiteral("third")};
        },
        5000));
}

TEST_F(ScriptHostTest, APackageLinkPointedElsewhereReloadsOnEditsOfItsNewTarget)
{
    const QByteArray manifest =
        R"({"id":"linked","version":"1.0.0","api_version":1,"entry":"main","modules":{"main":"init.luau"}})";
    ASSERT_TRUE(QDir().mkpath(files.filePath(QStringLiteral("a"))));
    ASSERT_TRUE(QDir().mkpath(files.filePath(QStringLiteral("b"))));
    WRITE(files, QStringLiteral("a/package.json"), manifest);
    WRITE(files, QStringLiteral("a/init.luau"), "return {on_bell = function() return afterglow.copy('a') end}");
    WRITE(files, QStringLiteral("b/package.json"), manifest);
    WRITE(files, QStringLiteral("b/init.luau"), "return {on_bell = function() return afterglow.copy('b') end}");
    // The text that the package copies at a bell: which code runs.
    auto copied = [&] {
        rec.applied.clear();
        host->dispatch(QStringLiteral("on_bell"), 7);
        pump();
        return rec.applied.isEmpty() ? QString() : rec.applied.last().value(QStringLiteral("text")).toString();
    };
    ASSERT_TRUE(QFile::link(files.filePath(QStringLiteral("a")), user.filePath(QStringLiteral("linked"))));
    host->setEnabled(true);
    EXPECT_EQ(copied(), QStringLiteral("a"));
    ASSERT_TRUE(QFile::remove(user.filePath(QStringLiteral("linked"))));
    ASSERT_TRUE(QFile::link(files.filePath(QStringLiteral("b")), user.filePath(QStringLiteral("linked"))));
    ASSERT_TRUE(await(
        [&] {
            return copied() == QLatin1String("b");
        },
        5000));
    // The rescans of the new link are over: a late one would read the edit
    // below without a watch.
    await(
        [] {
            return false;
        },
        500);
    // A watch of the link's path would stay on the old target: the
    // directory set follows the link into the new one.
    WRITE(files, QStringLiteral("b/init.luau"), "return {on_bell = function() return afterglow.copy('c') end}");
    EXPECT_TRUE(await(
        [&] {
            return copied() == QLatin1String("c");
        },
        5000));
}

TEST_F(ScriptHostTest, ARemoteReadWithABadLimitStaysAnInvalidEffect)
{
    // The remote gate does not hide the first refusal, a bad max_bytes.
    WRITE(user, QStringLiteral("far.luau"), R"(return {
    metadata = { commands = { look = { summary = "Look", remote = true } } },
    run_command = function(command, ev)
        local _, err = afterglow.await(afterglow.read_text(ev.pane, "screen", 0))
        return afterglow.output(ev, err.code .. "\n")
    end,
})");
    host->setEnabled(true);
    Client& client = newClient();
    ASSERT_NE(startRequest({QStringLiteral("far"),
                            QStringLiteral("look"),
                            {},
                            QStringLiteral("/home/far"),
                            7,
                            std::nullopt,
                            QStringLiteral("remote"),
                            QStringLiteral("box")},
                           client),
              0u);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(client.out, QStringLiteral("invalid_effect\n"));
}

TEST_F(ScriptHostTest, ACommandRunThatWaitedForCpuTimeGetsTheStateWhenItsHandlerRuns)
{
    WRITE(user, QStringLiteral("late.luau"), R"(return {
    metadata = { commands = { title = { summary = "Title" } } },
    on_bell = function() local n = 0 for _ = 1, 600000 do n += 1 end return nil end,
    run_command = function(command, ev) return afterglow.output(ev, ev.pane.title .. "\n") end,
})");
    host->setCpuBudget(1);
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    Client& client = newClient();
    ASSERT_NE(start(QStringLiteral("late"), QStringLiteral("title"), client), 0u);
    EXPECT_FALSE(client.status.has_value()); // it waits for CPU time
    paneState[7][QStringLiteral("title")] = QStringLiteral("later");
    ASSERT_TRUE(await(
        [&] {
            return client.status.has_value();
        },
        4000));
    EXPECT_EQ(client.out, QStringLiteral("later\n"));
}

TEST_F(ScriptHostTest, OutputToAClientThatLeftIsNoEffectError)
{
    WRITE(user, QStringLiteral("gone.luau"), R"(return {
    metadata = { commands = { say = { summary = "Say" } } },
    run_command = function(command, ev) afterglow.await(afterglow.output(ev, "x")) return nil end,
})");
    host->setEnabled(true);
    Client& client = newClient();
    client.gone = true;
    start(QStringLiteral("gone"), QStringLiteral("say"), client);
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    pump();
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, ADisabledScriptShowsTheLoadErrorOfANewerEdit)
{
    WRITE(
        user, QStringLiteral("flaky.luau"),
        R"(return { metadata = { commands = { go = { summary = "Go" } } }, run_command = function() error("boom") end })");
    host->setEnabled(true);
    for (int i = 0; i < ScriptHost::MaxFailures && !host->isDisabled(QStringLiteral("flaky")); ++i)
        ASSERT_TRUE(run(QStringLiteral("flaky.go"), 7));
    ASSERT_TRUE(host->isDisabled(QStringLiteral("flaky")));
    WRITE(user, QStringLiteral("flaky.luau"), "return {");
    host->reload();
    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("status")], QStringLiteral("disabled"));
    EXPECT_TRUE(d[QStringLiteral("error")].toString().contains(QLatin1String("flaky.luau")))
        << d[QStringLiteral("error")].toString().toStdString();
    EXPECT_TRUE(d[QStringLiteral("disabled_reason")].toString().contains(QLatin1String("failures in a row")));
}

TEST_F(ScriptHostTest, AgentFleetLoadsRendersDocksAndUsesMuxEffects)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false})");
    if (HasFatalFailure())
        return;
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("session"), QStringLiteral("")},
                           {QStringLiteral("agent"), false},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 120}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("main")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};
    host->setEnabled(true);
    pump();

    const auto d = firstDiagnostic();
    ASSERT_EQ(d[QStringLiteral("status")].toString(), QStringLiteral("active"))
        << d[QStringLiteral("error")].toString().toStdString();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);

    bool sawSidebar = false, sawTopbar = false, sawFooter = false, sawPaneHeader = false, sawMuxSessions = false;
    for (const QVariantMap& eff : rec.applied) {
        const QString kind = eff.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("dock")) {
            const QString id = eff.value(QStringLiteral("id")).toString();
            if (id == QLatin1String("fleet_sidebar"))
                sawSidebar = true;
            else if (id == QLatin1String("fleet_topbar"))
                sawTopbar = true;
            else if (id == QLatin1String("fleet_footer"))
                sawFooter = true;
            else if (id == QLatin1String("fleet_pane"))
                sawPaneHeader = true;
        } else if (kind == QLatin1String("mux_sessions")) {
            sawMuxSessions = true;
        }
    }
    EXPECT_TRUE(sawSidebar);
    EXPECT_TRUE(sawTopbar);
    EXPECT_TRUE(sawFooter);
    EXPECT_TRUE(sawPaneHeader);
    // The list comes with the first on_mux_changed after on_load: the fleet
    // asks for none.
    EXPECT_FALSE(sawMuxSessions);

    // Report blocked state via script command and confirm signal + pulse emit cleanly.
    rec.applied.clear();
    Client& client = newClient();
    start(QStringLiteral("agent-fleet"), QStringLiteral("report"), client,
          {QStringLiteral("blocked"), QStringLiteral("Allow Bash")});
    ASSERT_TRUE(await([&] {
        return client.status.has_value();
    }));
    EXPECT_EQ(*client.status, 0);
    EXPECT_EQ(client.out, QStringLiteral("blocked\n"));
    bool sawSignal = false, sawPulse = false;
    for (const QVariantMap& eff : rec.applied) {
        const QString kind = eff.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("signal") && eff.value(QStringLiteral("value")).toDouble() == 2.0)
            sawSignal = true;
        if (kind == QLatin1String("pulse"))
            sawPulse = true;
    }
    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(sawPulse);
}

// A right click on a pane of the Agent Fleet sidebar opens a menu, not a
// select dialog: the host's context menu, with the key of the diff command
// beside Show Git Diff. The chosen item acts on the pane of the row.
TEST_F(ScriptHostTest, AgentFleetOpensTheMenuOfASidebarPaneAsAContextMenu)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false})");
    if (HasFatalFailure())
        return;
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("session"), QStringLiteral("")},
                           {QStringLiteral("agent"), false},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 120}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("main")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};
    ScriptHost::KeybindSnapshot kb;
    kb.leader = QStringLiteral("Ctrl+Space");
    kb.scripts.insert(QStringLiteral("agent-fleet.diff"), {QStringLiteral("Ctrl+Space, V")});
    host->setKeybinds(kb);
    host->setEnabled(true);
    pump();
    ASSERT_FALSE(rec.owners.isEmpty());
    const QString owner = rec.owners.first();
    // The user chooses Focus Pane.
    applyHook = [](const QVariantMap& e) {
        if (e.value(QStringLiteral("kind")) == QLatin1String("menu"))
            return ScriptHost::EffectResult{{},
                                            {{QStringLiteral("id"), QStringLiteral("focus")},
                                             {QStringLiteral("title"), QStringLiteral("Focus Pane")}},
                                            {}};
        return ScriptHost::EffectResult{};
    };
    rec.applied.clear();
    host->dispatchTo(owner, QStringLiteral("on_dock_click"), 7,
                     {{QStringLiteral("dock"), QStringLiteral("fleet_sidebar")},
                      {QStringLiteral("scope"), QStringLiteral("window")},
                      {QStringLiteral("item"), QStringLiteral("pane:8")},
                      {QStringLiteral("button"), QStringLiteral("right")},
                      {QStringLiteral("window"), 1}});
    pump();
    std::optional<QVariantMap> menu;
    bool focused = false;
    for (const QVariantMap& e : rec.applied) {
        const QString kind = e.value(QStringLiteral("kind")).toString();
        EXPECT_NE(kind, QStringLiteral("select"));
        if (kind == QLatin1String("menu"))
            menu = e;
        if (kind == QLatin1String("focus") && e.value(QStringLiteral("pane")).toUInt() == 8u)
            focused = true;
    }
    ASSERT_TRUE(menu.has_value());
    EXPECT_EQ(menu->value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(menu->value(QStringLiteral("at")), QStringLiteral("pointer"));
    QStringList titles;
    QString diffKey;
    for (const QVariant& row : menu->value(QStringLiteral("items")).toList()) {
        const QVariantMap item = row.toMap();
        titles << (item.value(QStringLiteral("separator")).toBool() ? QStringLiteral("-")
                                                                    : item.value(QStringLiteral("title")).toString());
        if (item.value(QStringLiteral("id")) == QLatin1String("diff"))
            diffKey = item.value(QStringLiteral("shortcut")).toString();
    }
    EXPECT_EQ(
        titles,
        (QStringList{QStringLiteral("Focus Pane"), QStringLiteral("Show Git Diff & Review"),
                     QStringLiteral("Git & PR Actions…"), QStringLiteral("Manage Git Worktrees…"),
                     QStringLiteral("Send PR / CI Feedback to Agent…"), QStringLiteral("-"),
                     QStringLiteral("Interrupt the Agent (Ctrl+C)…"), QStringLiteral("Move to a New Tab"),
                     QStringLiteral("Move to a New Window"), QStringLiteral("-"), QStringLiteral("Close Pane…")}));
    EXPECT_EQ(diffKey, QStringLiteral("Ctrl+Space, V"));
    EXPECT_TRUE(focused);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, AgentFleetTracksSubagentsRollsUpAttentionAndClearsFinished)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false})");
    if (HasFatalFailure())
        return;
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("session"), QStringLiteral("")},
                           {QStringLiteral("agent"), false},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 120}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("main")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};
    host->setEnabled(true);
    pump();

    auto dockContains = [&](const QString& dockId, const QString& needle) {
        for (int i = rec.applied.size() - 1; i >= 0; --i) {
            const QVariantMap& eff = rec.applied[i];
            if (eff.value(QStringLiteral("kind")) != QLatin1String("dock") || eff.value(QStringLiteral("id")) != dockId)
                continue;
            const QVariantList lines = eff.value(QStringLiteral("lines")).toList();
            for (const QVariant& lineVar : lines) {
                for (const QVariant& runVar : lineVar.toList()) {
                    const QVariantMap run = runVar.toMap();
                    if (run.value(QStringLiteral("text")).toString().contains(needle)
                        || run.value(QStringLiteral("item")).toString().contains(needle))
                        return true;
                }
            }
            return false;
        }
        return false;
    };

    auto runSub = [&](const QStringList& args) -> QString {
        rec.applied.clear();
        Client& c = newClient();
        start(QStringLiteral("agent-fleet"), QStringLiteral("subagent"), c, args);
        EXPECT_TRUE(await([&] {
            return c.status.has_value();
        }));
        EXPECT_EQ(c.status.value_or(-1), 0) << c.err.toStdString();
        return c.out;
    };

    // 1. Start two subagents on an idle pane -> effective state rolls up to working with ↳2 badges & nested tree.
    EXPECT_EQ(runSub({QStringLiteral("start"), QStringLiteral("sub-1"), QStringLiteral("Researcher"),
                      QStringLiteral("Scanning code")}),
              QStringLiteral("working\n"));
    EXPECT_EQ(runSub({QStringLiteral("start"), QStringLiteral("sub-2"), QStringLiteral("Reviewer"),
                      QStringLiteral("Checking diff")}),
              QStringLiteral("working\n"));

    // A dock item names a subagent by a short handle: the hook's ID can be longer than an item.
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_sidebar"), QStringLiteral("sub:7:1")));
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_sidebar"), QStringLiteral("sub:7:2")));
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_sidebar"), QStringLiteral("↳2")));
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_pane"), QStringLiteral("↳2")));
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_topbar"), QStringLiteral("↳2")));

    // 2. Escalate sub-2 to blocked -> parent pane enters NEEDS ATTENTION + rim signal 2 + NEED INPUT.
    EXPECT_EQ(runSub({QStringLiteral("update"), QStringLiteral("sub-2"), QStringLiteral("blocked"),
                      QStringLiteral("Allow Bash: ctest")}),
              QStringLiteral("blocked\n"));
    bool sawBlockedSignal = false;
    for (const QVariantMap& eff : rec.applied) {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("signal")
            && eff.value(QStringLiteral("value")).toDouble() == 2.0)
            sawBlockedSignal = true;
    }
    EXPECT_TRUE(sawBlockedSignal);
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_sidebar"), QStringLiteral("NEEDS ATTENTION")));
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_sidebar"), QStringLiteral("[Reviewer] Allow Bash")));
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_topbar"), QStringLiteral("NEED INPUT")));

    // 3. Stop sub-2 -> effective state stays working because sub-1 is still active.
    EXPECT_EQ(
        runSub({QStringLiteral("stop"), QStringLiteral("sub-2"), QStringLiteral("done"), QStringLiteral("Approved")}),
        QStringLiteral("working\n"));
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_sidebar"), QStringLiteral("ok")));

    // 4. Hovering a subagent row in sidebar shows its detail in fleet_footer.
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_dock_hover"), 7,
                   {{QStringLiteral("dock"), QStringLiteral("fleet_sidebar")},
                    {QStringLiteral("scope"), QStringLiteral("window")},
                    {QStringLiteral("window"), 1},
                    {QStringLiteral("item"), QStringLiteral("sub:7:1")}});
    pump();
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_footer"), QStringLiteral("Researcher")));
    EXPECT_TRUE(dockContains(QStringLiteral("fleet_footer"), QStringLiteral("Scanning code")));

    // 5. Finish remaining subagents and clear finished -> pane returns cleanly to idle.
    EXPECT_EQ(runSub({QStringLiteral("finish-all"), QStringLiteral("done"), QStringLiteral("Done")}),
              QStringLiteral("idle\n"));
    EXPECT_EQ(runSub({QStringLiteral("clear-finished")}), QStringLiteral("idle\n"));
    EXPECT_FALSE(dockContains(QStringLiteral("fleet_sidebar"), QStringLiteral("sub:7:")));

    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, AgentFleetScansClaudeSubagentsFromScreenWithoutDuplicates)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false})");
    if (HasFatalFailure())
        return;
    paneState[7][QStringLiteral("command")] = QStringLiteral("claude --resume");
    paneState[7][QStringLiteral("title")] = QStringLiteral("nocti");
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("session"), QStringLiteral("")},
                           {QStringLiteral("agent"), false},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 120}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("nocti")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};

    QString screenSnapshot = QStringLiteral(
        "❯ yes fix it\n"
        "────────────────────────────────────────────────\n"
        "  ⏵⏵ auto mode on · 5 background tasks · ↓ to manage\n"
        "\n"
        "  ● main\n"
        "  ◯ general-purpose  waiting on 1 shell · Afterglow usability gaps 3 · since 10:40 AM\n"
        "  ◯ general-purpose  Waiting for Lambent gate to finish     2h 33m 49s · ↓ 300.9k tokens\n"
        "  ◯ general-purpose  Pushing image fix and opening PR        1h 16m 7s · ↓ 291.6k tokens\n");

    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("read_text"))
            return {{}, {{QStringLiteral("text"), screenSnapshot}, {QStringLiteral("available"), true}}, {}};
        return {};
    };

    host->setEnabled(true);
    pump();

    auto sidebarText = [&]() -> QStringList {
        QStringList out;
        for (int i = rec.applied.size() - 1; i >= 0; --i) {
            const QVariantMap& eff = rec.applied[i];
            if (eff.value(QStringLiteral("kind")) != QLatin1String("dock")
                || eff.value(QStringLiteral("id")) != QLatin1String("fleet_sidebar"))
                continue;
            for (const QVariant& lineVar : eff.value(QStringLiteral("lines")).toList()) {
                QString row;
                for (const QVariant& runVar : lineVar.toList())
                    row += runVar.toMap().value(QStringLiteral("text")).toString();
                out << row;
            }
            return out;
        }
        return out;
    };

    // Wait for the scheduled redraw timer after on_result(subscan:7).
    ASSERT_TRUE(await([&] {
        return sidebarText().join(QLatin1Char('\n')).contains(QStringLiteral("↳3"));
    }));
    const QString joined = sidebarText().join(QLatin1Char('\n'));
    EXPECT_TRUE(joined.contains(QStringLiteral("Afterglow usab"))) << joined.toStdString();
    EXPECT_TRUE(joined.contains(QStringLiteral("2h33"))) << joined.toStdString();
    EXPECT_TRUE(joined.contains(QStringLiteral("1h16"))) << joined.toStdString();

    // Now a hook arrives for one of the 3 subagents with its real .meta.json description & live tool text ->
    // it must promote in place, keeping count at ↳3 (NOT ↳4!).
    rec.applied.clear();
    Client& c = newClient();
    start(QStringLiteral("agent-fleet"), QStringLiteral("subagent"), c,
          {QStringLiteral("update"), QStringLiteral("a8e9ef4bef37fba2b"), QStringLiteral("working"),
           QStringLiteral("--name"), QStringLiteral("Fix AnimatedValue retarget bug"),
           QStringLiteral("Waiting for Lambent gate to finish")});
    ASSERT_TRUE(await([&] {
        return c.status.has_value();
    }));
    EXPECT_EQ(c.status.value_or(-1), 0);
    const QString afterHook = sidebarText().join(QLatin1Char('\n'));
    EXPECT_TRUE(afterHook.contains(QStringLiteral("↳3"))) << afterHook.toStdString();
    EXPECT_FALSE(afterHook.contains(QStringLiteral("↳4"))) << afterHook.toStdString();
    EXPECT_TRUE(afterHook.contains(QStringLiteral("Fix AnimatedV"))) << afterHook.toStdString();

    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, AgentFleetTogglesSidebarAndFooterPerWindow)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    if (HasFatalFailure())
        return;
    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("session"), QStringLiteral("")},
                           {QStringLiteral("agent"), false},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 120}},
               QVariantMap{{QStringLiteral("id"), 2},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("session"), QStringLiteral("")},
                           {QStringLiteral("agent"), false},
                           {QStringLiteral("active_pane"), 9},
                           {QStringLiteral("active_tab"), 20},
                           {QStringLiteral("cols"), 120}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("w1")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}},
            QVariantMap{{QStringLiteral("id"), 20},
                        {QStringLiteral("window"), 2},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("w2")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 9}}};
    host->setEnabled(true);
    pump();

    // Hide sidebar on window 1 only (pane 7): window 1 undocks fleet_sidebar; window 2 (pane 9) does NOT.
    rec.applied.clear();
    Client& c = newClient();
    start(QStringLiteral("agent-fleet"), QStringLiteral("toggle-sidebar"), c, {}, 7);
    ASSERT_TRUE(await([&] {
        return c.status.has_value();
    }));
    EXPECT_EQ(c.status.value_or(-1), 0);
    EXPECT_EQ(c.out, QStringLiteral("sidebar: off\n"));

    bool undockedWin1 = false;
    bool undockedWin2 = false;
    for (const QVariantMap& eff : rec.applied) {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("undock")
            && eff.value(QStringLiteral("id")) == QLatin1String("fleet_sidebar")) {
            const quint32 pid = eff.value(QStringLiteral("pane")).toUInt();
            if (pid == 7)
                undockedWin1 = true;
            if (pid == 9)
                undockedWin2 = true;
        }
    }
    EXPECT_TRUE(undockedWin1);
    EXPECT_FALSE(undockedWin2);

    // Click hide_footer on window 2 only (window=2, pane=9): window 2 undocks fleet_footer; window 1 untouched.
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_dock_click"), 9,
                   {{QStringLiteral("dock"), QStringLiteral("fleet_footer")},
                    {QStringLiteral("scope"), QStringLiteral("window")},
                    {QStringLiteral("window"), 2},
                    {QStringLiteral("item"), QStringLiteral("hide_footer")},
                    {QStringLiteral("button"), QStringLiteral("left")}});
    pump();
    bool footerUndockedWin1 = false;
    bool footerUndockedWin2 = false;
    for (const QVariantMap& eff : rec.applied) {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("undock")
            && eff.value(QStringLiteral("id")) == QLatin1String("fleet_footer")) {
            const quint32 pid = eff.value(QStringLiteral("pane")).toUInt();
            if (pid == 7)
                footerUndockedWin1 = true;
            if (pid == 9)
                footerUndockedWin2 = true;
        }
    }
    EXPECT_FALSE(footerUndockedWin1);
    EXPECT_TRUE(footerUndockedWin2);

    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

// on_overview_changed and on_mux_changed reach every script that has them,
// with no pane, and with the fields that the window or the daemon gave.
TEST_F(ScriptHostTest, OverviewAndMuxChangesReachTheScriptsWithoutAPane)
{
    WRITE(user, QStringLiteral("watcher.luau"), R"(
return {
    on_overview_changed = function(ev)
        return afterglow.copy(string.format("%s %d %s %d", tostring(ev.pane), ev.window, tostring(ev.open), #ev.cards))
    end,
    on_mux_changed = function(ev)
        local names = {}
        for _, session in ev.sessions do table.insert(names, session.name .. ":" .. session.blocked) end
        return afterglow.copy(tostring(ev.pane) .. " " .. table.concat(names, ","))
    end,
}
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_overview_changed"), 0,
                   {{QStringLiteral("window"), 1},
                    {QStringLiteral("open"), true},
                    {QStringLiteral("highlighted"), 7},
                    {QStringLiteral("cards"), QVariantList{7, 8}}});
    host->dispatch(QStringLiteral("on_mux_changed"), 0,
                   {{QStringLiteral("sessions"),
                     QVariantList{QVariantMap{{QStringLiteral("name"), QStringLiteral("work")},
                                              {QStringLiteral("blocked"), 2}}}}});
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("nil 1 true 2"));
    EXPECT_EQ(rec.applied[1][QStringLiteral("text")], QStringLiteral("nil work:2"));
}

// The mux_* effects reach the window with their fields checked, and a
// field of another type is refused before it spends a structural slot: the
// helpers pass the values on as the script gave them.
TEST_F(ScriptHostTest, MuxEffectsAreCheckedBeforeTheyReachTheWindow)
{
    WRITE(user, QStringLiteral("mux.luau"), R"(
return { on_bell = function(ev)
    return {
        afterglow.mux_sessions(),
        afterglow.mux_new(),
        afterglow.mux_new({name = 5}),
        afterglow.mux_new({name = "-dash"}),
        afterglow.mux_new({cwd = true}),
        afterglow.mux_new({agent = "yes"}),
        afterglow.mux_new({detach = 0}),
        afterglow.mux_attach(),
        afterglow.mux_attach(7),
        afterglow.mux_kill("bad name"),
        afterglow.mux_new({name = "work", cwd = "/tmp", command = {"htop"}, detach = false}),
        afterglow.mux_detach("work"),
        afterglow.mux_rename("work", 5),
        afterglow.mux_rename("work", "bad name"),
        afterglow.mux_rename("work", "next"),
    }
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    QStringList kinds;
    for (const auto& e : rec.applied)
        kinds << e[QStringLiteral("kind")].toString();
    // Three structural slots: the refused effects used none.
    EXPECT_EQ(kinds,
              (QStringList{QStringLiteral("mux_sessions"), QStringLiteral("mux_new"), QStringLiteral("mux_new"),
                           QStringLiteral("mux_detach"), QStringLiteral("mux_rename")}));
    ASSERT_EQ(rec.applied.size(), 5);
    EXPECT_EQ(rec.applied[4][QStringLiteral("name")], QStringLiteral("work"));
    EXPECT_EQ(rec.applied[4][QStringLiteral("new_name")], QStringLiteral("next"));
    // Absent fields take their defaults: the daemon names the session, it
    // starts in the home directory, and it runs detached.
    const QVariantMap defaults = rec.applied[1];
    EXPECT_EQ(defaults[QStringLiteral("name")], QString());
    EXPECT_EQ(defaults[QStringLiteral("cwd")], QString());
    EXPECT_FALSE(defaults[QStringLiteral("agent")].toBool());
    EXPECT_TRUE(defaults[QStringLiteral("detach")].toBool());
    const QVariantMap work = rec.applied[2];
    EXPECT_EQ(work[QStringLiteral("name")], QStringLiteral("work"));
    EXPECT_EQ(work[QStringLiteral("cwd")], QStringLiteral("/tmp"));
    EXPECT_EQ(work[QStringLiteral("command")].toStringList(), QStringList{QStringLiteral("htop")});
    EXPECT_FALSE(work[QStringLiteral("detach")].toBool());
    QStringList refused;
    for (const auto& result : rec.results)
        if (!result.second.isEmpty())
            refused << result.second;
    // The rule of a name is the daemon's (AfterglowMux::SessionNameRule).
    const char* const reasons[] = {
        "mux_new: name must be a string",        "mux_new: a session name is 1 to 64 ASCII letters",
        "cwd must be a string without NUL",      "mux_new: agent must be a boolean",
        "mux_new: detach must be a boolean",     "mux_attach: a session name is 1 to 64 ASCII letters",
        "mux_attach: name must be a string",     "mux_kill: a session name is 1 to 64 ASCII letters",
        "mux_rename: new_name must be a string", "mux_rename: a session name is 1 to 64 ASCII letters"};
    ASSERT_EQ(refused.size(), qsizetype(std::size(reasons))) << refused.join(QStringLiteral(" | ")).toStdString();
    for (qsizetype i = 0; i < refused.size(); ++i)
        EXPECT_TRUE(refused[i].startsWith(QLatin1String(reasons[i]))) << i << ": " << refused[i].toStdString();
}

// mux_new with options that are not a table is an error of the script: a
// string would otherwise read as no options, and start an unnamed session.
TEST_F(ScriptHostTest, MuxNewRefusesOptionsThatAreNotATable)
{
    WRITE(user, QStringLiteral("mux.luau"), R"(
return { on_bell = function(ev)
    local ok, err = pcall(afterglow.mux_new, "work")
    local refused = not ok and string.find(tostring(err), "afterglow.mux_new expects a table of options", 1, true)
    return afterglow.copy(refused and "refused" or tostring(err))
end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_EQ(rec.applied[0][QStringLiteral("text")], QStringLiteral("refused"));
}

// Scripts.allowAgentSessions, read at the effect: off, mux_new with agent
// fails and spends no slot, and mux_new without agent still works.
TEST_F(ScriptHostTest, AnAgentSessionNeedsAllowAgentSessions)
{
    WRITE(user, QStringLiteral("agent.luau"), R"(
return { on_bell = function(ev)
    return { afterglow.request("agent", afterglow.mux_new({agent = true})), afterglow.mux_new({agent = false}) }
end, on_result = function() return nil end }
)");
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.results.size(), 2);
    EXPECT_EQ(rec.results[0].second,
              QStringLiteral("Scripts cannot start agent sessions while Scripts.allowAgentSessions is off"));
    EXPECT_TRUE(rec.results[1].second.isEmpty());
    ASSERT_EQ(rec.applied.size(), 1);
    EXPECT_FALSE(rec.applied[0][QStringLiteral("agent")].toBool());
    rec.applied.clear();
    rec.results.clear();
    host->setAllowAgentSessions(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_EQ(rec.applied.size(), 2);
    EXPECT_TRUE(rec.applied[0][QStringLiteral("agent")].toBool());
}

// An attach of a session that a window shows only focuses that window: it
// is not structural, so a sidebar that attaches on each click keeps its
// budget. An attach that opens a window is structural.
TEST_F(ScriptHostTest, AnAttachThatOpensNoWindowIsNotStructural)
{
    WRITE(user, QStringLiteral("attach.luau"), R"(
return { on_bell = function(ev)
    local effects = {}
    for _ = 1, 5 do table.insert(effects, afterglow.mux_attach("shown")) end
    for _ = 1, 5 do table.insert(effects, afterglow.mux_attach("hidden")) end
    return effects
end }
)");
    shownSessions.insert(QStringLiteral("shown"));
    host->setEnabled(true);
    host->dispatch(QStringLiteral("on_bell"), 7);
    int shown = 0, hidden = 0;
    for (const auto& e : rec.applied)
        (e[QStringLiteral("name")] == QLatin1String("shown") ? shown : hidden)++;
    EXPECT_EQ(shown, 5);
    EXPECT_EQ(hidden, ScriptHost::MaxStructuralPer10s);
}

// The list of the daemon's sessions is watched while a running script
// handles on_mux_changed, and not after it goes or stops.
TEST_F(ScriptHostTest, TheMuxWatchFollowsTheScriptsThatHandleMuxChanges)
{
    WRITE(user, QStringLiteral("plain.luau"), "return { on_bell = function() return nil end }");
    host->setEnabled(true);
    EXPECT_TRUE(muxWatches.isEmpty());
    WRITE(user, QStringLiteral("fleet.luau"), R"(
return {
    on_mux_changed = function(ev) return nil end,
    on_bell = function() while true do end end,
}
)");
    host->reload();
    EXPECT_EQ(muxWatches, QList<bool>{true});
    // A second script with the handler, and a rescan, change nothing.
    WRITE(user, QStringLiteral("second.luau"), "return { on_mux_changed = function() return nil end }");
    host->reload();
    EXPECT_EQ(muxWatches, QList<bool>{true});
    ASSERT_TRUE(QFile::remove(user.filePath(QStringLiteral("second.luau"))));
    host->reload();
    EXPECT_EQ(muxWatches, QList<bool>{true});
    // A disabled script handles nothing.
    for (int i = 0; i < ScriptHost::MaxFailures; ++i)
        host->dispatch(QStringLiteral("on_bell"), 7);
    ASSERT_TRUE(host->isDisabled(QStringLiteral("fleet")));
    EXPECT_EQ(muxWatches, (QList<bool>{true, false}));
    WRITE(user, QStringLiteral("fleet.luau"), "return { on_mux_changed = function() return nil end }");
    host->reload();
    ASSERT_FALSE(host->isDisabled(QStringLiteral("fleet")));
    EXPECT_EQ(muxWatches, (QList<bool>{true, false, true}));
    host->setEnabled(false);
    EXPECT_EQ(muxWatches, (QList<bool>{true, false, true, false}));
}

// The watch tells changes only: a script that loads while it is on, by a
// reload too, gets the list as it is now once, and a rescan that keeps it
// sends nothing again.
TEST_F(ScriptHostTest, AScriptThatLoadsGetsTheMuxListOnce)
{
    // As Control: the watch starts with no list, and the daemon's comes later.
    QVariantList sessions;
    callbacks.muxSessions = [&sessions] {
        return sessions;
    };
    makeHost(callbacks);
    const QByteArray source = R"(
return {
    on_mux_changed = function(ev)
        local names = {}
        for _, session in ev.sessions do table.insert(names, session.name) end
        return afterglow.copy("%1 " .. table.concat(names, ","))
    end,
}
)";
    auto texts = [&] {
        QStringList out;
        for (const auto& e : std::as_const(rec.applied))
            out << e[QStringLiteral("text")].toString();
        return out;
    };
    WRITE(user, QStringLiteral("fleet.luau"), QByteArray(source).replace("%1", "first"));
    host->setEnabled(true);
    pump();
    EXPECT_EQ(texts(), QStringList{QStringLiteral("first ")});
    EXPECT_EQ(muxWatches, QList<bool>{true});
    // The daemon's list, as connectScriptEvents() gives muxSessionsChanged.
    sessions.append(QVariantMap{{QStringLiteral("name"), QStringLiteral("work")}});
    host->dispatch(QStringLiteral("on_mux_changed"), 0, {{QStringLiteral("sessions"), sessions}});
    pump();
    const QStringList first{QStringLiteral("first "), QStringLiteral("first work")};
    EXPECT_EQ(texts(), first);
    // A rescan that keeps the script sends nothing.
    host->reload();
    pump();
    EXPECT_EQ(texts(), first);
    // A reload, while the watch stays on and the list stays the same.
    sessions.append(QVariantMap{{QStringLiteral("name"), QStringLiteral("play")}});
    WRITE(user, QStringLiteral("fleet.luau"), QByteArray(source).replace("%1", "second"));
    host->reload();
    pump();
    EXPECT_EQ(muxWatches, QList<bool>{true});
    EXPECT_EQ(texts(), first + QStringList{QStringLiteral("second work,play")});
    // A script that loads next to it gets the list, and the first does not.
    WRITE(user, QStringLiteral("other.luau"), QByteArray(source).replace("%1", "other"));
    host->reload();
    pump();
    EXPECT_EQ(texts(), first + (QStringList{QStringLiteral("second work,play"), QStringLiteral("other work,play")}));
}

// Events whose news no later call tells again are not dropped at the
// callback limit or at the CPU budget: they wait, as on_dock_layout does.
// on_key_mode_ended goes to its one script through dispatchTo(), which the
// callback limit does not count, and whose call waits for the CPU budget.
TEST_F(ScriptHostTest, EventsThatNoLaterCallRepeatsWaitInsteadOfBeingDropped)
{
    WRITE(user, QStringLiteral("news.luau"), R"(
local function burn() local n = 0 for _ = 1, 600000 do n += 1 end end
return {
    on_title = function() return nil end,
    on_bell = function() burn() return nil end,
    on_config_changed = function(ev) return afterglow.copy("config " .. tostring(ev.config.mode)) end,
    on_mux_changed = function() return afterglow.copy("mux") end,
    on_overview_changed = function() return afterglow.copy("overview") end,
    on_key_mode_ended = function(ev) return afterglow.copy("ended " .. ev.reason .. " " .. ev.window) end,
}
)");
    host->setEnabled(true);
    // The budget windows move only when the test moves them: a loaded
    // machine that runs the calls slowly changes no count.
    host->advanceClockForTest(0);
    QString owner;
    // The owner, as the window names it: the one that applies its effects.
    host->dispatch(QStringLiteral("on_mux_changed"), 0, {{QStringLiteral("sessions"), QVariantList{}}});
    ASSERT_EQ(rec.owners.size(), 1);
    owner = rec.owners.first();
    rec.applied.clear();
    for (int i = 0; i < ScriptHost::MaxCallbacksPerSecond; ++i)
        host->dispatch(QStringLiteral("on_title"), 7, {{QStringLiteral("title"), QStringLiteral("t")}});
    ASSERT_EQ(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(), 0u);
    host->dispatch(QStringLiteral("on_title"), 7, {{QStringLiteral("title"), QStringLiteral("t")}});
    ASSERT_EQ(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(), 1u);
    auto dispatchNews = [&] {
        host->dispatch(QStringLiteral("on_config_changed"), 0);
        host->dispatch(QStringLiteral("on_mux_changed"), 0, {{QStringLiteral("sessions"), QVariantList{}}});
        host->dispatch(QStringLiteral("on_overview_changed"), 0,
                       {{QStringLiteral("window"), 1}, {QStringLiteral("open"), false}});
        host->dispatchTo(owner, QStringLiteral("on_key_mode_ended"), 0,
                         {{QStringLiteral("window"), 2}, {QStringLiteral("reason"), QStringLiteral("end_key")}});
    };
    const QStringList news{QStringLiteral("config nil"), QStringLiteral("mux"), QStringLiteral("overview"),
                           QStringLiteral("ended end_key 2")};
    auto texts = [&] {
        QStringList out;
        for (const auto& e : std::as_const(rec.applied))
            out << e[QStringLiteral("text")].toString();
        return out;
    };
    // Past the callback limit.
    dispatchNews();
    EXPECT_EQ(texts(), news);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(), 1u);
    // Past the CPU budget: the bells spend it, the first bell that finds it
    // spent is dropped, and the news waits. A config that changes while
    // on_config_changed waits reaches it as it is when the handler starts.
    rec.applied.clear();
    host->setCpuBudget(1);
    const auto droppedNow = [&] {
        return firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong();
    };
    // A new second: the callback limit and the CPU budget have room again.
    host->advanceClockForTest(1000);
    const quint64 droppedBefore = droppedNow();
    // The CPU time of a bell depends on the machine: the bells go on until
    // the budget is spent.
    int bells = 0;
    while (droppedNow() == droppedBefore && bells < ScriptHost::MaxCallbacksPerSecond) {
        host->dispatch(QStringLiteral("on_bell"), 7);
        ++bells;
    }
    const quint64 dropped = droppedNow();
    ASSERT_EQ(dropped, droppedBefore + 1);
    // The new second let the first bell run.
    EXPECT_GE(bells, 2);
    dispatchNews();
    host->setScriptConfigs({{QStringLiteral("news"), QVariantMap{{QStringLiteral("mode"), QStringLiteral("late")}}}});
    pump();
    EXPECT_TRUE(rec.applied.isEmpty());
    // Once the bells' CPU time leaves the window, the news runs, in order.
    host->advanceClockForTest(1000);
    ASSERT_TRUE(await([&] {
        return rec.applied.size() == 4;
    }));
    EXPECT_EQ(texts(),
              (QStringList{QStringLiteral("config late"), QStringLiteral("mux"), QStringLiteral("overview"),
                           QStringLiteral("ended end_key 2")}));
    const auto stats = firstDiagnostic();
    EXPECT_EQ(stats[QStringLiteral("dropped_callbacks")].toULongLong(), dropped);
    EXPECT_GE(stats[QStringLiteral("delayed_callbacks")].toULongLong(), 4u);
}

// A Scripts.config entry whose ID no loaded script has configures nothing:
// the diagnostics say so, until a script with that ID loads.
TEST_F(ScriptHostTest, AScriptsConfigEntryThatNamesNoScriptIsDiagnosed)
{
    WRITE(user, QStringLiteral("present.luau"), "return {}");
    host->setScriptConfigs({{QStringLiteral("present"), QVariantMap{}}, {QStringLiteral("ghost"), QVariantMap{}}});
    auto unused = [&] {
        QStringList ids;
        for (const QVariant& entry : host->diagnostics()) {
            const QVariantMap d = entry.toMap();
            if (d[QStringLiteral("status")] == QLatin1String("unused-config")) {
                ids << d[QStringLiteral("id")].toString();
                EXPECT_EQ(d[QStringLiteral("error")].toString(),
                          QStringLiteral("Scripts.config has options for ghost, but no loaded script has that ID"));
            }
        }
        return ids;
    };
    // While scripts are off, no entry configures a loaded script, and none is
    // wrong for that.
    EXPECT_TRUE(unused().isEmpty());
    host->setEnabled(true);
    EXPECT_EQ(unused(), QStringList{QStringLiteral("ghost")});
    WRITE(user, QStringLiteral("ghost.luau"), "return {}");
    host->reload();
    EXPECT_TRUE(unused().isEmpty());
}

TEST_F(ScriptHostTest, ScriptsConfigAndKeybindsDeliverToPackageAndSingleFileAndUpdateLive)
{
    // 1. Single-file script receiving Scripts.config and ev.keybinds on on_load + on_config_changed.
    WRITE(user, QStringLiteral("solo.luau"), R"(
local script = {}
local function report(ev)
    local mode = (ev.config and ev.config.mode) or "none"
    local leader = (ev.keybinds and ev.keybinds.leader) or ""
    local ping = (ev.keybinds and ev.keybinds.commands and ev.keybinds.commands.ping and ev.keybinds.commands.ping[1]) or ""
    -- Only this script's own commands: other.secret is not one.
    local count = 0
    for _ in ev.keybinds.commands do count += 1 end
    return afterglow.notify("solo", mode .. "|" .. leader .. "|" .. ping .. "|" .. count, 7)
end
function script.on_load(ev) return report(ev) end
function script.on_config_changed(ev) return report(ev) end
return script
)");

    // 2. Package with manifest defaults, which its config.json overrides, and
    // Scripts.config.<id> over both. An option that Scripts.config drops goes
    // back to config.json's value.
    ASSERT_TRUE(QDir(user.path()).mkpath(QStringLiteral("pkgcfg")));
    WRITE(user, QStringLiteral("pkgcfg/package.json"), R"({
        "id": "pkgcfg",
        "version": "1.0.0",
        "api_version": 1,
        "entry": "main",
        "modules": {"main": "init.luau"},
        "config": {"width": 20, "label": "default"}
    })");
    WRITE(user, QStringLiteral("pkgcfg/config.json"), R"({"width": 30, "label": "file"})");
    WRITE(user, QStringLiteral("pkgcfg/init.luau"), R"(
local script = {}
local function report(ev)
    local c = ev.config or (ev.package and ev.package.config) or {}
    return afterglow.notify("pkgcfg", tostring(c.width) .. ":" .. tostring(c.label), 7)
end
function script.on_load(ev) return report(ev) end
function script.on_config_changed(ev) return report(ev) end
return script
)");

    host->setScriptConfigs({
        {QStringLiteral("solo"), QVariantMap{{QStringLiteral("mode"), QStringLiteral("fast")}}},
        {QStringLiteral("pkgcfg"), QVariantMap{{QStringLiteral("width"), 42}}},
    });
    ScriptHost::KeybindSnapshot kb;
    kb.leader = QStringLiteral("Ctrl+Space");
    kb.scripts.insert(QStringLiteral("solo.ping"), {QStringLiteral("Ctrl+Space, P")});
    kb.scripts.insert(QStringLiteral("other.secret"), {QStringLiteral("Ctrl+Space, X")});
    host->setKeybinds(kb);

    host->setEnabled(true);
    pump();

    auto hasNotify = [&](const QString& title, const QString& body) {
        for (const QVariantMap& eff : rec.applied) {
            if (eff.value(QStringLiteral("kind")) == QLatin1String("notify")
                && eff.value(QStringLiteral("title")) == title && eff.value(QStringLiteral("body")) == body)
                return true;
        }
        return false;
    };
    EXPECT_TRUE(hasNotify(QStringLiteral("solo"), QStringLiteral("fast|Ctrl+Space|Ctrl+Space, P|1")));
    EXPECT_TRUE(hasNotify(QStringLiteral("pkgcfg"), QStringLiteral("42:file")));

    // Update Scripts.config and keybinds live, then dispatch on_config_changed.
    rec.applied.clear();
    host->setScriptConfigs({
        {QStringLiteral("solo"), QVariantMap{{QStringLiteral("mode"), QStringLiteral("quiet")}}},
        {QStringLiteral("pkgcfg"), QVariantMap{{QStringLiteral("label"), QStringLiteral("custom")}}},
    });
    kb.scripts.insert(QStringLiteral("solo.ping"), {QStringLiteral("Alt+P")});
    host->setKeybinds(kb);
    host->dispatch(QStringLiteral("on_config_changed"), 0);
    pump();

    EXPECT_TRUE(hasNotify(QStringLiteral("solo"), QStringLiteral("quiet|Ctrl+Space|Alt+P|1")));
    EXPECT_TRUE(hasNotify(QStringLiteral("pkgcfg"), QStringLiteral("30:custom")));
}

TEST_F(ScriptHostTest, AgentFleetFooterReflectsLeaderKeybindsAndMenuModeDispatchesActions)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;

    windows = {QVariantMap{{QStringLiteral("id"), 1},
                           {QStringLiteral("project"), QStringLiteral("")},
                           {QStringLiteral("session"), QStringLiteral("")},
                           {QStringLiteral("agent"), false},
                           {QStringLiteral("active_pane"), 7},
                           {QStringLiteral("active_tab"), 10},
                           {QStringLiteral("cols"), 140}}};
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("main")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};

    host->setScriptConfigs({
        {QStringLiteral("agent-fleet"),
         QVariantMap{{QStringLiteral("git"), false},
                     {QStringLiteral("ports"), false},
                     {QStringLiteral("subagent_scan"), false},
                     {QStringLiteral("sidebar_width"), 34}}},
    });
    ScriptHost::KeybindSnapshot kb;
    kb.leader = QStringLiteral("Ctrl+Space");
    kb.scripts.insert(QStringLiteral("agent-fleet.menu"), {QStringLiteral("Ctrl+Space, F")});
    kb.scripts.insert(QStringLiteral("agent-fleet.triage"), {QStringLiteral("Ctrl+Space, A")});
    host->setKeybinds(kb);

    host->setEnabled(true);
    pump();

    auto latestDock = [&](const QString& dockId) -> QVariantMap {
        QVariantMap found;
        for (const QVariantMap& eff : rec.applied) {
            if (eff.value(QStringLiteral("kind")) == QLatin1String("dock") && eff.value(QStringLiteral("id")) == dockId)
                found = eff;
        }
        return found;
    };
    auto dockText = [&](const QString& dockId) -> QString {
        QString text;
        const QVariantMap dock = latestDock(dockId);
        for (const QVariant& lineVar : dock.value(QStringLiteral("lines")).toList()) {
            for (const QVariant& runVar : lineVar.toList())
                text += runVar.toMap().value(QStringLiteral("text")).toString();
        }
        return text;
    };

    // Initial load applies Scripts.config.sidebar_width=34 and displays real leader bindings in fleet_footer.
    EXPECT_EQ(latestDock(QStringLiteral("fleet_sidebar")).value(QStringLiteral("size")).toInt(), 34);
    const QString initialFooter = dockText(QStringLiteral("fleet_footer"));
    EXPECT_TRUE(initialFooter.contains(QStringLiteral("Ctrl+Space F"))) << initialFooter.toStdString();
    EXPECT_TRUE(initialFooter.contains(QStringLiteral("Ctrl+Space A"))) << initialFooter.toStdString();
    EXPECT_FALSE(initialFooter.contains(QStringLiteral("Ctrl+Shift+A"))) << initialFooter.toStdString();

    // Live config update: setting leader_label="SPC" updates fleet_footer via on_config_changed.
    rec.applied.clear();
    host->setScriptConfigs({
        {QStringLiteral("agent-fleet"),
         QVariantMap{{QStringLiteral("git"), false},
                     {QStringLiteral("ports"), false},
                     {QStringLiteral("subagent_scan"), false},
                     {QStringLiteral("sidebar_width"), 38},
                     {QStringLiteral("leader_label"), QStringLiteral("SPC")}}},
    });
    host->dispatch(QStringLiteral("on_config_changed"), 0);
    pump();
    EXPECT_EQ(latestDock(QStringLiteral("fleet_sidebar")).value(QStringLiteral("size")).toInt(), 38);
    const QString spcFooter = dockText(QStringLiteral("fleet_footer"));
    EXPECT_TRUE(spcFooter.contains(QStringLiteral("SPC F"))) << spcFooter.toStdString();
    EXPECT_TRUE(spcFooter.contains(QStringLiteral("SPC A"))) << spcFooter.toStdString();

    // Trigger script:agent-fleet.menu -> enters key_mode and renders Fleet menu bar in footer & topbar.
    rec.applied.clear();
    Client& c = newClient();
    start(QStringLiteral("agent-fleet"), QStringLiteral("menu"), c, {}, 7);
    ASSERT_TRUE(await([&] {
        return c.status.has_value();
    }));
    EXPECT_EQ(c.status.value_or(-1), 0);

    bool sawKeyMode = false;
    for (const QVariantMap& eff : rec.applied) {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("key_mode")
            && eff.value(QStringLiteral("label")).toString().contains(QStringLiteral("Fleet")))
            sawKeyMode = true;
    }
    EXPECT_TRUE(sawKeyMode);
    EXPECT_TRUE(dockText(QStringLiteral("fleet_footer")).contains(QStringLiteral("FLEET")));
    EXPECT_TRUE(dockText(QStringLiteral("fleet_footer")).contains(QStringLiteral("Triage")));
    EXPECT_TRUE(dockText(QStringLiteral("fleet_topbar")).contains(QStringLiteral("FLEET")));

    // Pressing "b" inside Fleet menu toggles sidebar off and ends key_mode.
    rec.applied.clear();
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("b"), QStringLiteral("b")));
    pump();

    bool sawEndKeyMode = false;
    bool sawSidebarUndock = false;
    for (const QVariantMap& eff : rec.applied) {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("end_key_mode"))
            sawEndKeyMode = true;
        if (eff.value(QStringLiteral("kind")) == QLatin1String("undock")
            && eff.value(QStringLiteral("id")) == QLatin1String("fleet_sidebar"))
            sawSidebarUndock = true;
    }
    EXPECT_TRUE(sawEndKeyMode);
    EXPECT_TRUE(sawSidebarUndock);

    // Re-open menu and press "2" -> focuses the 2nd pane in window 1 (pane 8) and ends key_mode.
    rec.applied.clear();
    Client& c2 = newClient();
    start(QStringLiteral("agent-fleet"), QStringLiteral("menu"), c2, {}, 7);
    ASSERT_TRUE(await([&] {
        return c2.status.has_value();
    }));
    rec.applied.clear();
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("2"), QStringLiteral("2")));
    pump();

    bool sawFocus8 = false;
    bool sawEnd2 = false;
    for (const QVariantMap& eff : rec.applied) {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("focus")
            && eff.value(QStringLiteral("pane")).toUInt() == 8u)
            sawFocus8 = true;
        if (eff.value(QStringLiteral("kind")) == QLatin1String("end_key_mode"))
            sawEnd2 = true;
    }
    EXPECT_TRUE(sawFocus8);
    EXPECT_TRUE(sawEnd2);

    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, AgentFleetOverviewSupportsLeaderChordsSpatialDirectionAndLiveConfig)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;

    bool ovOpen = false;
    quint32 ovHighlighted = 7;
    auto syncWindowOverview = [&] {
        windows = {QVariantMap{{QStringLiteral("id"), 1},
                               {QStringLiteral("project"), QStringLiteral("")},
                               {QStringLiteral("session"), QStringLiteral("")},
                               {QStringLiteral("agent"), false},
                               {QStringLiteral("active_pane"), 7},
                               {QStringLiteral("active_tab"), 10},
                               {QStringLiteral("cols"), 120},
                               {QStringLiteral("overview"),
                                QVariantMap{{QStringLiteral("open"), ovOpen},
                                            {QStringLiteral("highlighted"), ovOpen ? ovHighlighted : 0},
                                            {QStringLiteral("cards"), QVariantList{7, 8}}}}}};
    };
    syncWindowOverview();
    tabs = {QVariantMap{{QStringLiteral("id"), 10},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("index"), 0},
                        {QStringLiteral("title"), QStringLiteral("main")},
                        {QStringLiteral("active"), true},
                        {QStringLiteral("active_pane"), 7}}};

    applyHook = [&](const QVariantMap& eff) -> ScriptHost::EffectResult {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("overview")) {
            const QString op = eff.value(QStringLiteral("operation")).toString();
            ovOpen = (op == QLatin1String("open"));
            syncWindowOverview();
            return {{},
                    {{QStringLiteral("open"), ovOpen},
                     {QStringLiteral("highlighted"), ovOpen ? ovHighlighted : 0},
                     {QStringLiteral("cards"), QVariantList{7, 8}}},
                    {}};
        }
        return {};
    };

    host->setScriptConfigs({
        {QStringLiteral("agent-fleet"),
         QVariantMap{{QStringLiteral("git"), false},
                     {QStringLiteral("ports"), false},
                     {QStringLiteral("subagent_scan"), false},
                     {QStringLiteral("leader_label"), QStringLiteral("SPC")}}},
    });
    ScriptHost::KeybindSnapshot kb;
    kb.leader = QStringLiteral("Ctrl+Space");
    kb.scripts.insert(QStringLiteral("agent-fleet.overview"), {QStringLiteral("Ctrl+Space, D")});
    kb.scripts.insert(QStringLiteral("agent-fleet.menu"), {QStringLiteral("Ctrl+Space, F")});
    kb.scripts.insert(QStringLiteral("agent-fleet.triage"), {QStringLiteral("Ctrl+Space, A")});
    host->setKeybinds(kb);

    host->setEnabled(true);
    pump();

    // Open overview via command.
    rec.applied.clear();
    Client& c = newClient();
    start(QStringLiteral("agent-fleet"), QStringLiteral("overview"), c, {}, 7);
    ASSERT_TRUE(await([&] {
        return c.status.has_value();
    }));
    EXPECT_EQ(c.status.value_or(-1), 0);
    ASSERT_TRUE(ovOpen);

    auto lastKeyModeLabel = [&]() -> QString {
        QString label;
        for (const QVariantMap& eff : rec.applied) {
            if (eff.value(QStringLiteral("kind")) == QLatin1String("key_mode"))
                label = eff.value(QStringLiteral("label")).toString();
        }
        return label;
    };
    EXPECT_TRUE(lastKeyModeLabel().contains(QStringLiteral("v Diff"))) << lastKeyModeLabel().toStdString();

    // 1. Directional hjkl uses spatial overview_move direction="down".
    rec.applied.clear();
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("j"), QStringLiteral("j")));
    pump();
    bool sawDownDir = false;
    for (const QVariantMap& eff : rec.applied) {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("overview_move")
            && eff.value(QStringLiteral("direction")) == QLatin1String("down"))
            sawDownDir = true;
    }
    EXPECT_TRUE(sawDownDir);

    // 2. Pressing Ctrl+Space (Leader) does NOT choose/close; it enters leader-pending badge with configured chords.
    rec.applied.clear();
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("Space"), {}, true));
    pump();
    EXPECT_TRUE(ovOpen);
    EXPECT_TRUE(lastKeyModeLabel().contains(QStringLiteral("SPC"))) << lastKeyModeLabel().toStdString();
    EXPECT_TRUE(lastKeyModeLabel().contains(QStringLiteral("d Close"))) << lastKeyModeLabel().toStdString();
    EXPECT_TRUE(lastKeyModeLabel().contains(QStringLiteral("f Menu"))) << lastKeyModeLabel().toStdString();

    // 3. Pressing Escape cancels pending leader prefix while keeping overview open.
    rec.applied.clear();
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("Escape")));
    pump();
    EXPECT_TRUE(ovOpen);
    EXPECT_FALSE(lastKeyModeLabel().contains(QStringLiteral("SPC"))) << lastKeyModeLabel().toStdString();

    // 4. Live config change: overview_hints=false updates the live overview badge immediately.
    rec.applied.clear();
    host->setScriptConfigs({
        {QStringLiteral("agent-fleet"),
         QVariantMap{{QStringLiteral("git"), false},
                     {QStringLiteral("ports"), false},
                     {QStringLiteral("subagent_scan"), false},
                     {QStringLiteral("leader_label"), QStringLiteral("SPC")},
                     {QStringLiteral("overview_hints"), false}}},
    });
    host->dispatch(QStringLiteral("on_config_changed"), 0);
    pump();
    EXPECT_EQ(lastKeyModeLabel(), QStringLiteral("Overview · Esc"));

    // 5. Pressing Leader then D closes overview cleanly.
    rec.applied.clear();
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("Space"), {}, true));
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("d"), QStringLiteral("d")));
    pump();
    EXPECT_FALSE(ovOpen);
    bool sawEndMode = false;
    for (const QVariantMap& eff : rec.applied) {
        if (eff.value(QStringLiteral("kind")) == QLatin1String("end_key_mode"))
            sawEndMode = true;
    }
    EXPECT_TRUE(sawEndMode);

    // 6. Re-open overview and press Leader then F -> closes overview and enters Fleet Menu.
    Client& c2 = newClient();
    start(QStringLiteral("agent-fleet"), QStringLiteral("overview"), c2, {}, 7);
    ASSERT_TRUE(await([&] {
        return c2.status.has_value();
    }));
    ASSERT_TRUE(ovOpen);
    rec.applied.clear();
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("Space"), {}, true));
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("f"), QStringLiteral("f")));
    pump();
    EXPECT_FALSE(ovOpen);
    EXPECT_TRUE(lastKeyModeLabel().contains(QStringLiteral("Fleet"))) << lastKeyModeLabel().toStdString();

    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

// The fleet's handlers return at most 64 effects, and keep to the budgets of
// effects and docks: a longer list would apply nothing, the tick timer
// included. Signals that do not fit go with later ticks.
TEST_F(ScriptHostTest, AgentFleetKeepsEachListWithinTheHostBudgets)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    for (quint32 pane = 100; pane < 130; ++pane) {
        paneState.insert(pane,
                         {{QStringLiteral("id"), pane},
                          {QStringLiteral("window"), 1},
                          {QStringLiteral("tab_id"), 10},
                          {QStringLiteral("tab"), 0},
                          {QStringLiteral("focused"), false},
                          {QStringLiteral("command"), QStringLiteral("make")},
                          {QStringLiteral("title"), QStringLiteral("build")}});
    }
    fleetWindow();
    host->setEnabled(true);
    pump();

    // The tick timer starts with the first list, without an error.
    bool tick = false;
    for (const auto& [effect, error] : std::as_const(rec.results)) {
        if (effect.value(QStringLiteral("kind")) == QLatin1String("timer")
            && effect.value(QStringLiteral("name")) == QLatin1String("tick"))
            tick = error.isEmpty();
    }
    EXPECT_TRUE(tick);
    // Every pane gets the signal of its state on the fleet's channel, over the next ticks.
    auto signalled = [&] {
        QSet<quint32> panes;
        for (const QVariantMap& eff : appliedOf(QStringLiteral("signal"))) {
            EXPECT_EQ(eff.value(QStringLiteral("channel")).toInt(), 6);
            panes.insert(eff.value(QStringLiteral("pane")).toUInt());
        }
        return panes.size() == paneState.size();
    };
    EXPECT_TRUE(await(signalled, 10000));
    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u)
        << d[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u)
        << d[QStringLiteral("last_error")].toString().toStdString();
    EXPECT_EQ(d[QStringLiteral("dropped_effects")].toULongLong(), 0u);
}

// A state that does not change sends no signal and no pulse again: each
// signal restarts the rim's burst. The channel is the signal_channel option.
TEST_F(ScriptHostTest, AgentFleetSignalsOnlyAChangeOnItsChannel)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"signal_channel":3})");
    fleetWindow();
    host->setEnabled(true);
    pump();

    rec.applied.clear();
    EXPECT_EQ(fleetRun(QStringLiteral("report"), {QStringLiteral("blocked"), QStringLiteral("Allow Bash")}).out,
              QStringLiteral("blocked\n"));
    const auto first = appliedOf(QStringLiteral("signal"));
    ASSERT_EQ(first.size(), 1);
    EXPECT_EQ(first[0].value(QStringLiteral("channel")).toInt(), 3);
    EXPECT_EQ(first[0].value(QStringLiteral("value")).toInt(), 2);
    EXPECT_EQ(appliedOf(QStringLiteral("pulse")).size(), 1);

    rec.applied.clear();
    EXPECT_EQ(fleetRun(QStringLiteral("report"), {QStringLiteral("blocked"), QStringLiteral("Allow Bash")}).out,
              QStringLiteral("blocked\n"));
    EXPECT_TRUE(appliedOf(QStringLiteral("signal")).isEmpty());
    EXPECT_TRUE(appliedOf(QStringLiteral("pulse")).isEmpty());

    // Another channel: the old one goes back to 0, and the new one gets the state.
    rec.applied.clear();
    host->setScriptConfigs({{QStringLiteral("agent-fleet"), QVariantMap{{QStringLiteral("signal_channel"), 5}}}});
    host->dispatch(QStringLiteral("on_config_changed"), 0);
    ASSERT_TRUE(await([&] {
        return appliedOf(QStringLiteral("signal")).size() >= 2;
    }));
    const auto moved = appliedOf(QStringLiteral("signal"));
    QStringList sent;
    for (const QVariantMap& signal : moved) {
        if (signal.value(QStringLiteral("pane")).toUInt() == 7)
            sent << QStringLiteral("%1=%2")
                        .arg(signal.value(QStringLiteral("channel")).toInt())
                        .arg(signal.value(QStringLiteral("value")).toInt());
    }
    EXPECT_EQ(sent, (QStringList{QStringLiteral("3=0"), QStringLiteral("5=2")}));
}

// When the host ends the fleet's key mode (the end key, an error, another
// mode), the fleet learns it: its bars leave the mode.
TEST_F(ScriptHostTest, AgentFleetLeavesItsModeWhenTheHostEndsTheKeyMode)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    host->setEnabled(true);
    pump();

    EXPECT_EQ(fleetRun(QStringLiteral("menu"), {}).status.value_or(-1), 0);
    EXPECT_TRUE(dockText(QStringLiteral("fleet_footer")).contains(QStringLiteral("FLEET")));
    const QString owner = keyModeOwner;
    ASSERT_FALSE(owner.isEmpty());

    rec.applied.clear();
    host->dispatchTo(owner, QStringLiteral("on_key_mode_ended"), 0,
                     {{QStringLiteral("window"), 1}, {QStringLiteral("reason"), QStringLiteral("end_key")}});
    ASSERT_TRUE(await([&] {
        return !dockText(QStringLiteral("fleet_footer")).isEmpty();
    }));
    EXPECT_FALSE(dockText(QStringLiteral("fleet_footer")).contains(QStringLiteral("FLEET")));
    EXPECT_FALSE(dockText(QStringLiteral("fleet_topbar")).contains(QStringLiteral("FLEET")));
}

// Triage types its answer only into the blocked pane that it shows, never
// into another pane that has the key's focus.
TEST_F(ScriptHostTest, AgentFleetTriageAnswersOnlyTheBlockedPaneItShows)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    host->setEnabled(true);
    pump();

    fleetRun(QStringLiteral("report"), {QStringLiteral("blocked"), QStringLiteral("Allow Bash")}, 7);
    fleetRun(QStringLiteral("report"), {QStringLiteral("blocked"), QStringLiteral("Allow Edit")}, 8);
    rec.applied.clear();
    // Pane 7 has the focus: triage shows pane 8.
    EXPECT_EQ(fleetRun(QStringLiteral("triage"), {}).status.value_or(-1), 0);
    ASSERT_FALSE(appliedOf(QStringLiteral("focus")).isEmpty());
    EXPECT_EQ(appliedOf(QStringLiteral("focus")).last().value(QStringLiteral("pane")).toUInt(), 8u);

    // The key comes from pane 7: no answer goes anywhere.
    rec.applied.clear();
    ASSERT_NO_FATAL_FAILURE(key(QStringLiteral("y"), QStringLiteral("y")));
    pump();
    EXPECT_TRUE(appliedOf(QStringLiteral("send_text")).isEmpty());
}

// Options of the wrong type or out of range take their defaults: they do
// not stop the package.
TEST_F(ScriptHostTest, AgentFleetNormalizesItsOptions)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(
        user, QStringLiteral("agent-fleet/config.json"),
        R"({"git":false,"ports":false,"sidebar_width":"wide","subagent_scan_seconds":"often","signal_channel":99,"approve_text":5})");
    fleetWindow();
    host->setEnabled(true);
    pump();
    QVariantMap sidebar;
    for (const QVariantMap& dock : appliedOf(QStringLiteral("dock"))) {
        if (dock.value(QStringLiteral("id")) == QLatin1String("fleet_sidebar"))
            sidebar = dock;
    }
    EXPECT_EQ(sidebar.value(QStringLiteral("size")).toInt(), 30);
    EXPECT_EQ(fleetRun(QStringLiteral("report"), {QStringLiteral("working")}).status.value_or(-1), 0);
    for (const QVariantMap& eff : appliedOf(QStringLiteral("signal")))
        EXPECT_EQ(eff.value(QStringLiteral("channel")).toInt(), 7);
    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("status")].toString(), QStringLiteral("active"));
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u)
        << d[QStringLiteral("last_error")].toString().toStdString();
}

// A command that changes a pane's state needs the pane of its run. A run
// from a shell with no pane does not change the focused pane, and an unknown
// state is refused.
TEST_F(ScriptHostTest, AgentFleetStateCommandsNeedTheirPaneAndAKnownState)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    host->setEnabled(true);
    pump();

    rec.applied.clear();
    Client& noPane = fleetRun(QStringLiteral("report"), {QStringLiteral("blocked"), QStringLiteral("x")}, 0);
    EXPECT_EQ(noPane.status.value_or(-1), 1);
    EXPECT_TRUE(appliedOf(QStringLiteral("signal")).isEmpty());
    Client& unknown = fleetRun(QStringLiteral("report"), {QStringLiteral("snoozing")});
    EXPECT_EQ(unknown.status.value_or(-1), 2);
    EXPECT_TRUE(unknown.err.contains(QStringLiteral("usage"))) << unknown.err.toStdString();

    // A subagent ID longer than a dock item still shows: the item names it by a handle.
    const QString longId(100, QLatin1Char('a'));
    EXPECT_EQ(fleetRun(QStringLiteral("subagent"), {QStringLiteral("start"), longId, QStringLiteral("Researcher")}).out,
              QStringLiteral("working\n"));
    ASSERT_TRUE(await([&] {
        return dockText(QStringLiteral("fleet_sidebar")).contains(QStringLiteral("sub:7:1"));
    }));
    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u)
        << d[QStringLiteral("last_error")].toString().toStdString();
}

// After a new load, only the subagents of mux session panes come back: the
// IDs of the panes of a window start again from 1 in a new process.
TEST_F(ScriptHostTest, AgentFleetRestoresSubagentsOnlyOfSessionPanes)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    paneState[8][QStringLiteral("session")] = QStringLiteral("work");
    paneState[8][QStringLiteral("session_host")] = QString();
    paneState[8][QStringLiteral("session_pane")] = 3;
    fleetWindow();
    host->setEnabled(true);
    pump();
    fleetRun(QStringLiteral("subagent"), {QStringLiteral("start"), QStringLiteral("local-1"), QStringLiteral("Local")},
             7);
    fleetRun(QStringLiteral("subagent"), {QStringLiteral("start"), QStringLiteral("mux-1"), QStringLiteral("Session")},
             8);

    host->setEnabled(false);
    pump();
    rec.applied.clear();
    host->setEnabled(true);
    ASSERT_TRUE(await([&] {
        return !dockText(QStringLiteral("fleet_sidebar")).isEmpty();
    }));
    const QString sidebar = dockText(QStringLiteral("fleet_sidebar"));
    EXPECT_TRUE(sidebar.contains(QStringLiteral("Session"))) << sidebar.toStdString();
    EXPECT_FALSE(sidebar.contains(QStringLiteral("Local"))) << sidebar.toStdString();
}

// spawn-worker starts a plain session unless agent_sessions asks for an agent
// session, which Scripts.allowAgentSessions must allow.
TEST_F(ScriptHostTest, AgentFleetStartsAgentSessionsOnlyWhenAskedTo)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    applyHook = [](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("mux_new"))
            return {{},
                    {{QStringLiteral("name"), e.value(QStringLiteral("name"))}, {QStringLiteral("session_pane"), 1}},
                    {}};
        return {};
    };
    host->setEnabled(true);
    pump();

    rec.applied.clear();
    Client& plain =
        fleetRun(QStringLiteral("spawn-worker"),
                 {QStringLiteral("w1"), QStringLiteral("--detach"), QStringLiteral("--"), QStringLiteral("true")});
    EXPECT_EQ(plain.status.value_or(-1), 0) << plain.err.toStdString();
    EXPECT_EQ(plain.out, QStringLiteral("session=w1 session_pane=1\n"));
    ASSERT_EQ(appliedOf(QStringLiteral("mux_new")).size(), 1);
    EXPECT_FALSE(appliedOf(QStringLiteral("mux_new"))[0].value(QStringLiteral("agent")).toBool());

    host->setScriptConfigs({{QStringLiteral("agent-fleet"), QVariantMap{{QStringLiteral("agent_sessions"), true}}}});
    host->dispatch(QStringLiteral("on_config_changed"), 0);
    pump();
    Client& agent = fleetRun(QStringLiteral("spawn-worker"), {QStringLiteral("w2"), QStringLiteral("--detach")});
    EXPECT_EQ(agent.status.value_or(-1), 1);
    EXPECT_TRUE(agent.err.contains(QStringLiteral("Scripts.allowAgentSessions"))) << agent.err.toStdString();
}

// A stream of events keeps one draw timer running instead of a new one for
// each flush: a timer is an effect of the budget, and timers for each flush
// left no room for the signals and the background work. The test gives the
// draw and tick calls itself, and runs no event loop, so the host's own
// timers do not fire.
TEST_F(ScriptHostTest, AgentFleetKeepsRoomForBackgroundWorkWhileEventsStream)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    host->setEnabled(true);
    pump();
    int title = 0;
    // Eight events, each followed by the draw timer's call.
    auto stream = [&] {
        for (int i = 0; i < 8; ++i) {
            host->dispatch(QStringLiteral("on_title"), 7,
                           {{QStringLiteral("title"), QStringLiteral("t%1").arg(++title)}});
            host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("draw")}});
        }
    };
    stream();
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("tick")}});
    stream();
    // Two ticks of the stream: a new state still has room for its signal.
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_status"), 8, {{QStringLiteral("state"), QStringLiteral("blocked")}});
    EXPECT_EQ(appliedOf(QStringLiteral("signal")).size(), 1);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("dropped_callbacks")].toULongLong(), 0u);
    EXPECT_EQ(firstDiagnostic()[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

// Docks that the dock budget holds back keep the draw timer running: its
// calls cost no budget. A cancel at each such call needed a new timer, an
// effect of the budget, at each later event.
TEST_F(ScriptHostTest, AgentFleetKeepsTheDrawTimerWhileTheDockBudgetIsSpent)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    // Few panes: the load leaves room in the effect budget for timers.
    for (quint32 pane = 100; pane < 104; ++pane) {
        paneState.insert(pane,
                         {{QStringLiteral("id"), pane},
                          {QStringLiteral("window"), 1},
                          {QStringLiteral("tab_id"), 10},
                          {QStringLiteral("tab"), 0},
                          {QStringLiteral("focused"), false},
                          {QStringLiteral("command"), QStringLiteral("make")},
                          {QStringLiteral("title"), QStringLiteral("build")}});
    }
    fleetWindow();
    // The host's budget windows stay in one second: only the fleet's own
    // dock budget (DockBudget) holds docks back.
    host->advanceClockForTest(0);
    host->setEnabled(true);
    pump();

    rec.applied.clear();
    rec.results.clear();
    // Each event changes the header of another pane and the sidebar, and the
    // draw timer's call follows it. The docks of the load and of the stream
    // spend the fleet's dock budget before the stream ends. No tick of the
    // fleet comes, and the stream stays within the host's callback limit.
    const int events = (ScriptHost::MaxCallbacksPerSecond - 2) / 2;
    for (int i = 0; i < events; ++i) {
        const quint32 pane = 100 + quint32(i % 4);
        paneState[pane][QStringLiteral("title")] = QStringLiteral("t%1").arg(i);
        host->dispatch(QStringLiteral("on_title"), pane, {{QStringLiteral("title"), QStringLiteral("t%1").arg(i)}});
        host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("draw")}});
    }
    const auto stats = firstDiagnostic();
    ASSERT_EQ(stats[QStringLiteral("dropped_callbacks")].toULongLong(), 0u);
    ASSERT_EQ(stats[QStringLiteral("dropped_effects")].toULongLong(), 0u);
    // The host applies timers itself: they show only in the results.
    int timers = 0;
    for (const auto& [effect, error] : std::as_const(rec.results)) {
        if (effect.value(QStringLiteral("kind")) == QLatin1String("timer")
            && effect.value(QStringLiteral("name")) == QLatin1String("draw"))
            ++timers;
    }
    EXPECT_LE(timers, 1);
    // The fleet held docks back: the next ticks give its budget room, and
    // they go then.
    const qsizetype streamed = appliedOf(QStringLiteral("dock")).size();
    host->advanceClockForTest(1000);
    for (int i = 0; i < 2; ++i)
        host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("tick")}});
    EXPECT_GT(appliedOf(QStringLiteral("dock")).size(), streamed) << streamed;
}

// A save of the toggles that fails for another cause than a conflict reads
// and writes again a bounded number of times, and then stops, instead of a
// loop that uses up the effect budget.
TEST_F(ScriptHostTest, AgentFleetStopsSavingAfterAWriteThatKeepsFailing)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    // A state directory under a file: a read finds no state, and every
    // write fails, as on a full disk.
    WRITE(stateDir, QStringLiteral("blocker"), "");
    host->setStateDirectory(stateDir.filePath(QStringLiteral("blocker/state")));
    host->setEnabled(true);
    pump();
    int writes = 0;
    int reads = 0;
    QObject context;
    QObject::connect(host.get(), &ScriptHost::effectApplied, &context,
                     [&writes, &reads](const QString&, const QVariantMap& effect, const QString&) {
                         if (effect.value(QStringLiteral("kind")) == QLatin1String("state_write"))
                             ++writes;
                         else if (effect.value(QStringLiteral("kind")) == QLatin1String("state_read"))
                             ++reads;
                     });
    EXPECT_EQ(fleetRun(QStringLiteral("toggle-sidebar"), {}).status.value_or(-1), 0);
    // The write, and one after each of the two reads that follow a failure.
    ASSERT_TRUE(await([&] {
        return writes >= 3;
    }));
    // The result of the last write comes in the next turn of the event loop:
    // a read after it would come in the same turn.
    pump();
    EXPECT_EQ(writes, 3);
    EXPECT_EQ(reads, 2);

    // The save that gave up waits for nothing: the next change writes once.
    ASSERT_TRUE(QFile::remove(stateDir.filePath(QStringLiteral("blocker"))));
    writes = 0;
    EXPECT_EQ(fleetRun(QStringLiteral("toggle-sidebar"), {}).status.value_or(-1), 0);
    pump();
    EXPECT_EQ(writes, 1);
}

// A change of the mux sessions waits for the draw timer, with the changes
// of other events, instead of a flush of every dock at once.
TEST_F(ScriptHostTest, AgentFleetGathersMuxChangesIntoTheNextDraw)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    host->setEnabled(true);
    pump();

    rec.applied.clear();
    const QVariantList sessions{QVariantMap{{QStringLiteral("name"), QStringLiteral("night-build")},
                                            {QStringLiteral("attached"), false},
                                            {QStringLiteral("panes"), 2},
                                            {QStringLiteral("blocked"), 0},
                                            {QStringLiteral("working"), 1}}};
    host->dispatch(QStringLiteral("on_mux_changed"), 0, {{QStringLiteral("sessions"), sessions}});
    pump();
    EXPECT_TRUE(appliedOf(QStringLiteral("dock")).isEmpty());
    ASSERT_TRUE(await([&] {
        return dockText(QStringLiteral("fleet_sidebar")).contains(QStringLiteral("night-build"));
    }));
    EXPECT_TRUE(dockText(QStringLiteral("fleet_sidebar")).contains(QStringLiteral("mux:1")))
        << dockText(QStringLiteral("fleet_sidebar")).toStdString();
}

// A middle click in the sidebar closes a pane only after the user agrees.
TEST_F(ScriptHostTest, AgentFleetAsksBeforeAMiddleClickClosesAPane)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    QString answer = QStringLiteral("no");
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        if (e.value(QStringLiteral("kind")) == QLatin1String("select"))
            return {{}, {{QStringLiteral("id"), answer}}, {}};
        return {};
    };
    host->setEnabled(true);
    pump();
    auto middleClick = [&] {
        rec.applied.clear();
        host->dispatch(QStringLiteral("on_dock_click"), 7,
                       {{QStringLiteral("dock"), QStringLiteral("fleet_sidebar")},
                        {QStringLiteral("scope"), QStringLiteral("window")},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("item"), QStringLiteral("pane:8")},
                        {QStringLiteral("button"), QStringLiteral("middle")}});
        pump(20);
    };
    middleClick();
    EXPECT_EQ(appliedOf(QStringLiteral("select")).size(), 1);
    EXPECT_TRUE(appliedOf(QStringLiteral("close")).isEmpty());
    answer = QStringLiteral("yes");
    middleClick();
    ASSERT_EQ(appliedOf(QStringLiteral("close")).size(), 1);
    EXPECT_EQ(appliedOf(QStringLiteral("close"))[0].value(QStringLiteral("pane")).toUInt(), 8u);
}

// Close Pane and End the Session in the sidebar's menus act only after the
// user agrees, as a middle click does.
TEST_F(ScriptHostTest, AgentFleetMenusAskBeforeTheyCloseAPaneOrEndASession)
{
    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({"git":false,"ports":false,"subagent_scan":false})");
    fleetWindow();
    // The answers, in order: the item of the menu, then the question of
    // the select dialog.
    QStringList answers;
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        const QString kind = e.value(QStringLiteral("kind")).toString();
        if ((kind == QLatin1String("menu") || kind == QLatin1String("select")) && !answers.isEmpty())
            return {{}, {{QStringLiteral("id"), answers.takeFirst()}}, {}};
        return {};
    };
    host->setEnabled(true);
    pump();
    const QVariantList sessions{QVariantMap{{QStringLiteral("name"), QStringLiteral("night-build")},
                                            {QStringLiteral("attached"), false},
                                            {QStringLiteral("panes"), 2},
                                            {QStringLiteral("blocked"), 0},
                                            {QStringLiteral("working"), 1}}};
    host->dispatch(QStringLiteral("on_mux_changed"), 0, {{QStringLiteral("sessions"), sessions}});
    ASSERT_TRUE(await([&] {
        return dockText(QStringLiteral("fleet_sidebar")).contains(QStringLiteral("mux:1"));
    }));
    auto rightClick = [&](const QString& item, const QStringList& chosen) {
        answers = chosen;
        rec.applied.clear();
        host->dispatch(QStringLiteral("on_dock_click"), 7,
                       {{QStringLiteral("dock"), QStringLiteral("fleet_sidebar")},
                        {QStringLiteral("scope"), QStringLiteral("window")},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("item"), item},
                        {QStringLiteral("button"), QStringLiteral("right")}});
        pump(20);
    };
    rightClick(QStringLiteral("pane:8"), {QStringLiteral("close"), QStringLiteral("no")});
    EXPECT_EQ(appliedOf(QStringLiteral("menu")).size(), 1);
    EXPECT_EQ(appliedOf(QStringLiteral("select")).size(), 1);
    EXPECT_TRUE(appliedOf(QStringLiteral("close")).isEmpty());
    rightClick(QStringLiteral("pane:8"), {QStringLiteral("close"), QStringLiteral("yes")});
    ASSERT_EQ(appliedOf(QStringLiteral("close")).size(), 1);
    EXPECT_EQ(appliedOf(QStringLiteral("close"))[0].value(QStringLiteral("pane")).toUInt(), 8u);
    rightClick(QStringLiteral("mux:1"), {QStringLiteral("kill"), QStringLiteral("no")});
    EXPECT_EQ(appliedOf(QStringLiteral("menu")).size(), 1);
    EXPECT_EQ(appliedOf(QStringLiteral("select")).size(), 1);
    EXPECT_TRUE(appliedOf(QStringLiteral("mux_kill")).isEmpty());
    rightClick(QStringLiteral("mux:1"), {QStringLiteral("kill"), QStringLiteral("yes")});
    ASSERT_EQ(appliedOf(QStringLiteral("mux_kill")).size(), 1);
    EXPECT_EQ(appliedOf(QStringLiteral("mux_kill"))[0].value(QStringLiteral("name")).toString(),
              QStringLiteral("night-build"));
}

namespace {
bool makeTempGitRepo(const QString& rootDir, QString& repoDir, QString& linkedDir)
{
    repoDir = rootDir + QStringLiteral("/demo-repo");
    linkedDir = rootDir + QStringLiteral("/linked-wt");
    if (!QDir().mkpath(repoDir))
        return false;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("GIT_AUTHOR_NAME"), QStringLiteral("Test User"));
    env.insert(QStringLiteral("GIT_AUTHOR_EMAIL"), QStringLiteral("test@example.com"));
    env.insert(QStringLiteral("GIT_COMMITTER_NAME"), QStringLiteral("Test User"));
    env.insert(QStringLiteral("GIT_COMMITTER_EMAIL"), QStringLiteral("test@example.com"));
    auto git = [&](const QStringList& args) {
        QProcess p;
        p.setProcessEnvironment(env);
        p.setWorkingDirectory(repoDir);
        p.start(QStringLiteral("git"),
                QStringList{QStringLiteral("-c"), QStringLiteral("init.defaultBranch=main")} + args);
        return p.waitForFinished(15000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
    };
    if (!git({QStringLiteral("init")}))
        return false;
    if (!git({QStringLiteral("config"), QStringLiteral("user.name"), QStringLiteral("Test User")}))
        return false;
    if (!git({QStringLiteral("config"), QStringLiteral("user.email"), QStringLiteral("test@example.com")}))
        return false;
    QFile f(repoDir + QStringLiteral("/alpha.txt"));
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write("line 1\nline 2\nline 3\n");
    f.close();
    if (!git({QStringLiteral("add"), QStringLiteral(".")}))
        return false;
    if (!git({QStringLiteral("commit"), QStringLiteral("-m"), QStringLiteral("Initial commit")}))
        return false;
    if (!git({QStringLiteral("checkout"), QStringLiteral("-b"), QStringLiteral("feat/orca")}))
        return false;
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    f.write("line 1\nline TWO\nline 3\n");
    f.close();
    if (!git({QStringLiteral("worktree"), QStringLiteral("add"), QStringLiteral("-b"), QStringLiteral("feat/linked"),
              linkedDir, QStringLiteral("main")}))
        return false;
    return true;
}
} // namespace

TEST_F(ScriptHostTest, AgentFleetGroupsByWorktreeAndTogglesSidebarMode)
{
    if (QStandardPaths::findExecutable(QStringLiteral("git")).isEmpty()
        || QStandardPaths::findExecutable(QStringLiteral("python3")).isEmpty())
        GTEST_SKIP() << "git and python3 are required";
    QString repoDir, linkedDir;
    ASSERT_TRUE(makeTempGitRepo(files.path(), repoDir, linkedDir));

    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"),
          R"({"git":true,"pr_status":false,"ports":false,"subagent_scan":false,"sidebar_mode":"worktree"})");
    if (HasFatalFailure())
        return;
    paneState[7][QStringLiteral("cwd")] = repoDir;
    paneState[7][QStringLiteral("focused")] = true;
    fleetWindow();
    host->setEnabled(true);
    pump();

    // First tick runs git_probe.py against the real temporary repo.
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("tick")}});
    ASSERT_TRUE(await(
        [&] {
            const QString sb = dockText(QStringLiteral("fleet_sidebar"));
            return sb.contains(QStringLiteral("feat/orca")) && sb.contains(QStringLiteral("feat/linked"));
        },
        8000))
        << dockText(QStringLiteral("fleet_sidebar")).toStdString();

    const QString grouped = dockText(QStringLiteral("fleet_sidebar"));
    EXPECT_TRUE(grouped.contains(QStringLiteral("demo-repo"))) << grouped.toStdString();
    EXPECT_TRUE(grouped.contains(QStringLiteral("repo_wt:"))) << grouped.toStdString();
    EXPECT_TRUE(grouped.contains(QStringLiteral("wt:"))) << grouped.toStdString();

    // Toggle to flat window view via command.
    rec.applied.clear();
    Client& c = fleetRun(QStringLiteral("toggle-sidebar-mode"), {});
    EXPECT_EQ(c.status.value_or(-1), 0);
    EXPECT_EQ(c.out, QStringLiteral("sidebar_mode: window\n"));
    const QString flat = dockText(QStringLiteral("fleet_sidebar"));
    EXPECT_TRUE(flat.contains(QStringLiteral("THIS WINDOW"))) << flat.toStdString();
    EXPECT_FALSE(flat.contains(QStringLiteral("feat/linked"))) << flat.toStdString();

    // Toggle back to worktree view by clicking the header mode button.
    rec.applied.clear();
    host->dispatch(QStringLiteral("on_dock_click"), 7,
                   {{QStringLiteral("dock"), QStringLiteral("fleet_sidebar")},
                    {QStringLiteral("scope"), QStringLiteral("window")},
                    {QStringLiteral("window"), 1},
                    {QStringLiteral("item"), QStringLiteral("toggle_sidebar_mode")},
                    {QStringLiteral("button"), QStringLiteral("left")}});
    pump();
    EXPECT_TRUE(dockText(QStringLiteral("fleet_sidebar")).contains(QStringLiteral("feat/linked")));

    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, AgentFleetRendersRightInspectorFeedsCiLogsAndInjectsDiffReview)
{
    if (QStandardPaths::findExecutable(QStringLiteral("git")).isEmpty()
        || QStandardPaths::findExecutable(QStringLiteral("python3")).isEmpty())
        GTEST_SKIP() << "git and python3 are required";
    QString repoDir, linkedDir;
    ASSERT_TRUE(makeTempGitRepo(files.path(), repoDir, linkedDir));

    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    // Stub gh_probe.py so PR and CI status run deterministically offline.
    WRITE(user, QStringLiteral("agent-fleet/tools/gh_probe.py"), R"(
import sys
cmd = sys.argv[1] if len(sys.argv) > 1 else ""
if cmd == "status":
    print("PR\t42\tOPEN\t0\tCHANGES_REQUESTED\tMERGEABLE\thttps://example.com/pr/42\tOrca redesign")
    print("COUNTS\t1\t1\t0\t0\t1\t0")
    print("CHK\tfail\tunit-tests\thttps://example.com/run/1\tCI")
elif cmd == "failed-logs":
    print("Please fix unit-tests on PR #42")
elif cmd == "pr-comments":
    print("Please address review comment on alpha.txt:2")
)");
    WRITE(user, QStringLiteral("agent-fleet/config.json"),
          R"({"git":true,"pr_status":true,"ports":false,"subagent_scan":false,"inspector":true})");
    if (HasFatalFailure())
        return;

    paneState[7][QStringLiteral("cwd")] = repoDir;
    paneState[7][QStringLiteral("focused")] = true;
    fleetWindow();
    host->setEnabled(true);
    pump();

    // Tick 1 launches git-probe; tick 2 (after git cache populates) launches gh-status.
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("tick")}});
    ASSERT_TRUE(await(
        [&] {
            return dockText(QStringLiteral("fleet_inspector")).contains(QStringLiteral("alpha.txt"));
        },
        8000))
        << dockText(QStringLiteral("fleet_inspector")).toStdString();

    // Verify right dock placement and file item handle.
    QVariantMap inspectorDock;
    for (const QVariantMap& eff : appliedOf(QStringLiteral("dock"))) {
        if (eff.value(QStringLiteral("id")) == QLatin1String("fleet_inspector"))
            inspectorDock = eff;
    }
    EXPECT_EQ(inspectorDock.value(QStringLiteral("edge")).toString(), QStringLiteral("right"));
    EXPECT_TRUE(dockText(QStringLiteral("fleet_inspector")).contains(QStringLiteral("ifile:1")));

    // Trigger gh-status poll and switch inspector to PR tab.
    host->dispatch(QStringLiteral("on_timer"), 0, {{QStringLiteral("name"), QStringLiteral("tick")}});
    ASSERT_TRUE(await(
        [&] {
            return dockText(QStringLiteral("fleet_pane")).contains(QStringLiteral("#42"));
        },
        8000))
        << dockText(QStringLiteral("fleet_pane")).toStdString();

    auto clickInspector = [&](const QString& item) {
        rec.applied.clear();
        host->dispatch(QStringLiteral("on_dock_click"), 7,
                       {{QStringLiteral("dock"), QStringLiteral("fleet_inspector")},
                        {QStringLiteral("scope"), QStringLiteral("window")},
                        {QStringLiteral("window"), 1},
                        {QStringLiteral("item"), item},
                        {QStringLiteral("button"), QStringLiteral("left")}});
        pump();
    };

    clickInspector(QStringLiteral("insp_tab:pr"));
    const QString prTab = dockText(QStringLiteral("fleet_inspector"));
    EXPECT_TRUE(prTab.contains(QStringLiteral("#42"))) << prTab.toStdString();
    EXPECT_TRUE(prTab.contains(QStringLiteral("unit-tests"))) << prTab.toStdString();
    EXPECT_TRUE(prTab.contains(QStringLiteral("ichk:1"))) << prTab.toStdString();

    // Clicking Fix CI sends failing CI logs back into pane 7.
    clickInspector(QStringLiteral("insp_send_ci"));
    ASSERT_TRUE(await(
        [&] {
            return !appliedOf(QStringLiteral("send_text")).isEmpty();
        },
        5000));
    EXPECT_TRUE(appliedOf(QStringLiteral("send_text"))
                    .last()
                    .value(QStringLiteral("text"))
                    .toString()
                    .contains(QStringLiteral("Please fix unit-tests on PR #42")));

    // Switch to Worktrees tab and verify linked worktree appears.
    clickInspector(QStringLiteral("insp_tab:worktrees"));
    EXPECT_TRUE(dockText(QStringLiteral("fleet_inspector")).contains(QStringLiteral("feat/linked")));

    // Back to Changes tab and click alpha.txt -> opens diff_review.py overlay with capture="file".
    clickInspector(QStringLiteral("insp_tab:changes"));
    overlays.clear();
    clickInspector(QStringLiteral("ifile:1"));
    ASSERT_TRUE(await(
        [&] {
            return !overlays.isEmpty() && bool(pendingReply);
        },
        5000));
    const QVariantMap ov = overlays.last();
    const QStringList cmd = ov.value(QStringLiteral("command")).toStringList();
    const auto spec = ov.value(QStringLiteral("spec")).value<OverlaySpec>();
    EXPECT_EQ(spec.capture, OverlaySpec::Capture::File);
    EXPECT_TRUE(cmd.contains(QStringLiteral("--file")));
    EXPECT_TRUE(cmd.contains(QStringLiteral("alpha.txt")));

    // Return inline review comments from the overlay -> sent directly into pane 7.
    rec.applied.clear();
    std::exchange(pendingReply,
                  {})({{},
                       {{QStringLiteral("exit_code"), 0},
                        {QStringLiteral("stdout"),
                         QStringLiteral("ACTION:send_review\nSUBMIT:1\nCOUNT:1\n---\nPlease fix alpha.txt:2\n")}},
                       {}});
    pump(20);
    ASSERT_FALSE(appliedOf(QStringLiteral("send_text")).isEmpty());
    EXPECT_EQ(appliedOf(QStringLiteral("send_text")).last().value(QStringLiteral("pane")).toUInt(), 7u);
    EXPECT_EQ(appliedOf(QStringLiteral("send_text")).last().value(QStringLiteral("text")).toString(),
              QStringLiteral("Please fix alpha.txt:2\n"));

    // Toggle inspector off per window.
    rec.applied.clear();
    Client& toggle = fleetRun(QStringLiteral("toggle-inspector"), {});
    EXPECT_EQ(toggle.status.value_or(-1), 0);
    EXPECT_EQ(toggle.out, QStringLiteral("inspector: off\n"));
    bool undockedInspector = false;
    for (const QVariantMap& eff : appliedOf(QStringLiteral("undock"))) {
        if (eff.value(QStringLiteral("id")) == QLatin1String("fleet_inspector"))
            undockedInspector = true;
    }
    EXPECT_TRUE(undockedInspector);

    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

TEST_F(ScriptHostTest, AgentFleetSpawnIncludesAgyCustomPresetsAndParallelFanout)
{
    if (QStandardPaths::findExecutable(QStringLiteral("git")).isEmpty())
        GTEST_SKIP() << "git is required";
    QString repoDir, linkedDir;
    ASSERT_TRUE(makeTempGitRepo(files.path(), repoDir, linkedDir));

    installPackage(QStringLiteral("agent-fleet"), QStringLiteral(AFTERGLOW_DATA_PACKAGES));
    if (HasFatalFailure())
        return;
    WRITE(user, QStringLiteral("agent-fleet/config.json"), R"({
        "git": false,
        "ports": false,
        "subagent_scan": false,
        "default_agent": "custom-ai",
        "agents": [
            {"id": "custom-ai", "title": "Custom AI", "command": ["echo", "hi"], "prompt_flag": "--prompt"},
            {"id": "missing-ai", "title": "Missing AI", "argv": ["afterglow-definitely-missing-agent-bin"]}
        ]
    })");
    if (HasFatalFailure())
        return;

    paneState[7][QStringLiteral("cwd")] = repoDir;
    paneState[7][QStringLiteral("focused")] = true;
    fleetWindow();

    QStringList capturedIds;
    QStringList capturedTitles;
    QStringList selectAnswers;
    quint32 nextPane = 50;
    applyHook = [&](const QVariantMap& e) -> ScriptHost::EffectResult {
        const QString kind = e.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("select")) {
            if (e.value(QStringLiteral("title")).toString() == QStringLiteral("Spawn agent · Program")) {
                for (const QVariant& itemVar : e.value(QStringLiteral("items")).toList()) {
                    const QVariantMap m = itemVar.toMap();
                    capturedIds << m.value(QStringLiteral("id")).toString();
                    capturedTitles << m.value(QStringLiteral("title")).toString();
                }
            }
            if (selectAnswers.isEmpty())
                return {QStringLiteral("Canceled"), {}, QStringLiteral("cancelled")};
            return {{}, {{QStringLiteral("id"), selectAnswers.takeFirst()}}, {}};
        }
        if (kind == QLatin1String("split") || kind == QLatin1String("new_tab")) {
            const quint32 created = nextPane++;
            paneState.insert(
                created,
                {{QStringLiteral("id"), created},
                 {QStringLiteral("window"), 1},
                 {QStringLiteral("tab_id"), 10},
                 {QStringLiteral("tab"), 0},
                 {QStringLiteral("focused"), false},
                 {QStringLiteral("cwd"), e.value(QStringLiteral("options")).toMap().value(QStringLiteral("cwd"))},
                 {QStringLiteral("command"), QStringLiteral("agy")},
                 {QStringLiteral("title"), QStringLiteral("agy")}});
            return {{}, {{QStringLiteral("pane_id"), created}}, {}};
        }
        return {};
    };

    host->advanceClockForTest(0);
    host->setEnabled(true);
    pump();

    // 1. Inspect spawn program list: custom default pinned first, detected agents shown, missing binaries omitted.
    host->advanceClockForTest(1000);
    Client& c1 = fleetRun(QStringLiteral("spawn"), {});
    EXPECT_EQ(c1.status.value_or(-1), 0);
    ASSERT_FALSE(capturedIds.isEmpty());
    EXPECT_EQ(capturedIds.first(), QStringLiteral("custom-ai"));
    EXPECT_FALSE(capturedIds.contains(QStringLiteral("missing-ai")))
        << capturedIds.join(QLatin1Char(',')).toStdString();
    EXPECT_FALSE(capturedTitles.join(QLatin1Char('|')).contains(QStringLiteral("not in PATH")));
    if (!QStandardPaths::findExecutable(QStringLiteral("agy")).isEmpty()) {
        EXPECT_TRUE(capturedIds.contains(QStringLiteral("agy"))) << capturedIds.join(QLatin1Char(',')).toStdString();
        EXPECT_TRUE(capturedTitles.join(QLatin1Char('|')).contains(QStringLiteral("Antigravity (agy)")));
    }
    EXPECT_TRUE(capturedIds.contains(QStringLiteral("__fanout__")));

    // 2. Parallel fan-out of 2× agy in isolated worktrees with an initial prompt.
    host->advanceClockForTest(2000);
    rec.applied.clear();
    selectAnswers = {QStringLiteral("same-2"), QStringLiteral("agy"), QStringLiteral("main"),
                     QStringLiteral("split-right")};
    Client& c2 = newClient();
    start(QStringLiteral("agent-fleet"), QStringLiteral("spawn-fanout"), c2, {}, 7);

    // First prompt: branch prefix.
    ASSERT_TRUE(await(
        [&] {
            return bool(pendingReply);
        },
        5000));
    std::exchange(pendingReply, {})({{}, {{QStringLiteral("text"), QStringLiteral("feat/fan")}}, {}});
    // Second prompt: optional initial prompt for all workers.
    ASSERT_TRUE(await(
        [&] {
            return bool(pendingReply);
        },
        5000));
    std::exchange(pendingReply, {})({{}, {{QStringLiteral("text"), QStringLiteral("Fix the bug")}}, {}});

    ASSERT_TRUE(await(
        [&] {
            return c2.status.has_value();
        },
        8000));
    EXPECT_EQ(c2.status.value_or(-1), 0) << c2.err.toStdString();

    const auto splits = appliedOf(QStringLiteral("split"));
    ASSERT_EQ(splits.size(), 2);
    for (const QVariantMap& sp : splits) {
        EXPECT_EQ(sp.value(QStringLiteral("command")).toStringList(),
                  (QStringList{QStringLiteral("agy"), QStringLiteral("-i"), QStringLiteral("Fix the bug")}));
        const QString cwd = sp.value(QStringLiteral("options")).toMap().value(QStringLiteral("cwd")).toString();
        EXPECT_TRUE(cwd.contains(QStringLiteral(".worktrees"))) << cwd.toStdString();
        EXPECT_TRUE(QDir(cwd).exists()) << cwd.toStdString();
    }

    const auto d = firstDiagnostic();
    EXPECT_EQ(d[QStringLiteral("handler_errors")].toULongLong(), 0u);
    EXPECT_EQ(d[QStringLiteral("effect_errors")].toULongLong(), 0u);
}

int main(int argc, char** argv)
{
    // ScriptHost reads the standard locations as it starts: never the user's own.
    // The test mode puts them under $HOME/.qttest, and CTest gives each test a
    // HOME of its own (TestIsolationTest.cpp checks it).
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
