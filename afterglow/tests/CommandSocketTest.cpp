// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The "commands" socket target, the plain C++ run client of afterglow-proto
// against the real phosphor-ipc router, and `aglow run` itself, also as
// `afterglow run` runs it, the command lines of `afterglow ctl` and
// `afterglow --help`, the calls of `afterglow ctl` (overlay, screenshot,
// get-text, split, new-tab, new-window, set-colors, colors, focus, resize,
// send-key, scroll and the others) against a target of the test's own, and
// the lines of a command client in a session pane as the window of the
// session passes them on (MuxCommands::forWindow). Every test listens on a socket of its own, in a
// runtime directory of its own, or points AFTERGLOW_SOCKET where nothing
// listens: the session that runs the tests may run inside an afterglow pane,
// whose AFTERGLOW_SOCKET these tests must never reach.

#include "SavedEnvironment.h"
#include "app/InstanceSocket.h"
#include "app/ScriptSettings.h"
#include "config/Settings.h"
#include "control/CommandSocket.h"
#include "control/Control.h"
#include "control/Ctl.h"
#include "mux/MuxCommands.h"
#include "MuxProtocol.h"
#include "scripting/ScriptControl.h"
#include "scripting/ScriptHost.h"
#include "shell/Aglow.h"

#include <AfterglowProto/Fd.h>
#include <AfterglowProto/Ipc.h>
#include <AfterglowProto/IpcServer.h>
#include <AfterglowProto/Json.h>
#include <AfterglowProto/Remote.h>
#include <AfterglowProto/Run.h>
#include <AfterglowVt/KeyNames.h>

#include <PhosphorIpc/IpcProtocol.h>

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QThread>

#include <atomic>
#include <cerrno>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <thread>
#include <sys/stat.h>

#include <csignal>
#include <cstdlib>
#include <tuple>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace Afterglow;
using AfterglowProto::IpcConnection;
namespace Json = AfterglowProto::Json;

namespace {

using Test::Saved;

/// The parts of 1 MiB that the flood and spew commands write.
constexpr qint64 Part = 1048576;
/// The parts that fill the window of a connection: each line is a little
/// over a part, and a line goes while less than the window waits.
constexpr qint64 WindowParts = CommandSocket::AckWindow / Part;
static_assert(CommandSocket::AckWindow % Part == 0);

const QByteArray Script = R"(
local flooded = 0
local results = {}
return {
    metadata = { commands = {
        greet = { summary = "Greet", usage = "[NAME] [STATUS]", palette = "Greet" },
        read = { summary = "Echo stdin", stdin = true },
        plain = { summary = "Ignore stdin" },
        wait = { summary = "Wait MS", usage = "MS" },
        where = { summary = "Print the pane, directory and source" },
        flood = { summary = "Write MIB parts of 1 MiB, each awaited", usage = "MIB" },
        escaped = { summary = "Write N parts that JSON escapes, each awaited", usage = "N" },
        count = { summary = "Print how many flood or escaped parts have gone" },
        spew = { summary = "Write MIB parts of 1 MiB at once, then exit 3", usage = "MIB" },
        twin = { summary = "Write 5 MiB, then nothing, each with a result" },
        results = { summary = "Print the results of twin" },
    } },
    on_result = function(ev)
        table.insert(results, ev.request_id .. "=" .. tostring(ev.ok))
    end,
    run_command = function(command, ev)
        if command == "greet" then
            return {
                afterglow.output(ev, "hello " .. (ev.args[1] or "world") .. "\n"),
                afterglow.output_error(ev, "note\n"),
                afterglow.exit(ev, tonumber(ev.args[2]) or 0),
            }
        elseif command == "read" then
            return afterglow.output(ev, tostring(ev.stdin))
        elseif command == "plain" then
            return afterglow.output(ev, "plain " .. tostring(ev.stdin) .. "\n")
        elseif command == "wait" then
            afterglow.await(afterglow.output(ev, "start\n"))
            afterglow.sleep(tonumber(ev.args[1]) or 100)
            return afterglow.output(ev, "done\n")
        elseif command == "flood" then
            local part = string.rep("x", 1048576)
            for _ = 1, tonumber(ev.args[1]) do
                assert(afterglow.await(afterglow.output(ev, part)))
                flooded += 1
            end
            return afterglow.output(ev, "done\n")
        elseif command == "escaped" then
            -- On the wire a quote takes 2 bytes, a control character 6 and an e with acute 2.
            local part = string.rep("\"\1\u{e9}a", 131072)
            for _ = 1, tonumber(ev.args[1]) do
                assert(afterglow.await(afterglow.output(ev, part)))
                flooded += 1
            end
            return afterglow.output(ev, "done\n")
        elseif command == "count" then
            return afterglow.output(ev, tostring(flooded))
        elseif command == "spew" then
            local part = string.rep("z", 1048576)
            local effects = {}
            for _ = 1, tonumber(ev.args[1]) do
                table.insert(effects, afterglow.output(ev, part))
            end
            table.insert(effects, afterglow.exit(ev, 3))
            return effects
        elseif command == "twin" then
            return {
                afterglow.request("big", afterglow.output(ev, string.rep("y", 5 * 1048576))),
                afterglow.request("empty", afterglow.output(ev, "")),
            }
        elseif command == "results" then
            return afterglow.output(ev, table.concat(results, " "))
        elseif command == "where" then
            return afterglow.output(ev, tostring(ev.pane and ev.pane.id) .. " " .. ev.cwd .. " " .. ev.source .. "\n")
        end
    end,
}
)";

/// The server runs on this thread: wait with its event loop running.
bool pumpUntil(const std::function<bool()>& done, int timeoutMs = 5000)
{
    QElapsedTimer clock;
    clock.start();
    while (!done()) {
        if (clock.elapsed() > timeoutMs)
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(1);
    }
    return true;
}

/// Sends @p signal to @p process while it runs. Once QProcess saw it end,
/// processId() is 0, and kill(0, ...) would signal the whole process group:
/// ctest and every test of a -j run. Until then the pid is the process or
/// its zombie, which QProcess has not reaped.
bool signalIfRunning(QProcess& process, int signal)
{
    const qint64 pid = process.processId();
    return process.state() != QProcess::NotRunning && pid > 0 && ::kill(pid_t(pid), signal) == 0;
}

/// The environment of this process for a program of this build that must
/// reach no Afterglow and no mux daemon of the user's: @p runtime as
/// XDG_RUNTIME_DIR, with XDG_STATE_HOME and HOME under it (the state socket
/// of a mux daemon), and no pane, session, tmux or display. The session that
/// runs the tests may run inside an afterglow pane of a mux session.
QProcessEnvironment isolatedEnvironment(const QString& runtime)
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtime);
    env.insert(QStringLiteral("XDG_STATE_HOME"), runtime + QStringLiteral("/state"));
    env.insert(QStringLiteral("HOME"), runtime + QStringLiteral("/home"));
    // The user's config, data and cache stay out: a session's split reads
    // the default config file.
    env.insert(QStringLiteral("XDG_CONFIG_HOME"), runtime + QStringLiteral("/config"));
    env.insert(QStringLiteral("XDG_DATA_HOME"), runtime + QStringLiteral("/data"));
    env.insert(QStringLiteral("XDG_CACHE_HOME"), runtime + QStringLiteral("/cache"));
    for (const QString& name : {QStringLiteral("AFTERGLOW_PANE_ID"), QStringLiteral("AFTERGLOW_SESSION"),
                                QStringLiteral("AFTERGLOW_SOCKET"), QStringLiteral("TMUX"), QStringLiteral("TMUX_PANE"),
                                QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("DISPLAY")})
        env.remove(name);
    return env;
}

/// The client of afterglow-proto blocks, so it runs on a thread of its own
/// while this thread runs the router.
void onClientThread(const std::function<void()>& work)
{
    std::atomic<bool> done = false;
    std::thread thread([&] {
        work();
        done = true;
    });
    const bool finished = pumpUntil(
        [&] {
            return done.load();
        },
        15000);
    // Before the join: for a client that hangs, the join never returns, and
    // the failure must show before the test's timeout ends the binary.
    EXPECT_TRUE(finished) << "the client did not end in 15 s";
    thread.join();
}

class CommandSocketTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_dir.isValid());
        qputenv("XDG_CONFIG_HOME", m_dir.filePath(QStringLiteral("config")).toUtf8());
        qputenv("XDG_DATA_HOME", m_dir.filePath(QStringLiteral("data")).toUtf8());
        m_runtime = m_dir.filePath(QStringLiteral("runtime"));
        ASSERT_TRUE(QDir().mkpath(m_runtime));
        // Qt takes a runtime directory only with mode 0700. Else it makes
        // runtime-USER in TMPDIR, which no test removes.
        ASSERT_TRUE(
            QFile::setPermissions(m_runtime, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("XDG_RUNTIME_DIR", m_runtime.toUtf8());
        qunsetenv("AFTERGLOW_SOCKET");
        qunsetenv("AFTERGLOW_PANE_ID");
        ASSERT_TRUE(QDir().mkpath(scripts()));
        QFile file(scripts() + QStringLiteral("/cmds.luau"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write(Script);
    }

    void TearDown() override
    {
        m_commands.reset();
        m_scripts.reset();
        m_instance.reset();
    }

    QString scripts() const
    {
        return m_dir.filePath(QStringLiteral("scripts"));
    }
    /// Where start() listens: m_socketName in the test's runtime directory.
    QString socketPath() const
    {
        return m_runtime + QLatin1Char('/') + m_socketName;
    }

    bool start(const QByteArray& config = "{}")
    {
        const QString path = m_dir.filePath(QStringLiteral("config.json"));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly))
            return false;
        file.write(config);
        file.close();
        m_settings = std::make_unique<SettingsStore>(path);
        m_control = std::make_unique<Control>(*m_settings, [](const QString&, const QStringList&, bool) {
            return nullptr;
        });
        m_instance = std::make_unique<InstanceSocket>();
        if (m_instance->listen(socketPath()) != InstanceSocket::Listen::Listening)
            return false;
        m_scripts = std::make_unique<ScriptHost>(scriptCallbacks(*m_control));
        m_scripts->setStateDirectory(m_dir.filePath(QStringLiteral("state")));
        m_scripts->setSearchPaths({scripts()});
        // In Application's order: the socket's slot for the settings runs first.
        m_commands = std::make_unique<CommandSocket>(*m_control, *m_scripts, *m_settings, m_instance->router());
        followScriptSettings(*m_scripts, *m_settings);
        return true;
    }

    static bool waitFor(const std::function<bool()>& done, int timeoutMs = 5000)
    {
        return pumpUntil(done, timeoutMs);
    }

    bool connect(QLocalSocket& client)
    {
        client.connectToServer(socketPath());
        return waitFor([&client] {
            return client.state() == QLocalSocket::ConnectedState;
        });
    }

    qint64 send(QLocalSocket& client, const QString& fn, const QJsonArray& args,
                const QString& type = QStringLiteral("call"))
    {
        const qint64 id = ++m_id;
        QJsonObject frame{{QStringLiteral("type"), type},
                          {QStringLiteral("id"), id},
                          {QStringLiteral("target"), QLatin1String(CommandSocket::Target)}};
        if (type == QLatin1String("call")) {
            frame.insert(QStringLiteral("fn"), fn);
            frame.insert(QStringLiteral("args"), args);
        }
        client.write(QJsonDocument(frame).toJson(QJsonDocument::Compact) + '\n');
        return id;
    }

    static std::optional<QJsonObject> next(QLocalSocket& client, int timeoutMs = 5000)
    {
        if (!waitFor(
                [&client] {
                    return client.canReadLine();
                },
                timeoutMs))
            return std::nullopt;
        return QJsonDocument::fromJson(client.readLine()).object();
    }

    /// Frames until the answer to @p id, which comes last.
    static QList<QJsonObject> until(QLocalSocket& client, qint64 id, int timeoutMs = 5000)
    {
        QList<QJsonObject> frames;
        while (const auto frame = next(client, timeoutMs)) {
            frames.append(*frame);
            if (frame->value(QStringLiteral("id")).toInteger() == id
                && frame->value(QStringLiteral("type")) != QLatin1String("event"))
                break;
        }
        return frames;
    }

    /// The last of @p frames, the answer that until() waited for.
    static QJsonObject last(const QList<QJsonObject>& frames)
    {
        if (frames.isEmpty())
            ADD_FAILURE() << "no answer";
        return frames.isEmpty() ? QJsonObject{} : frames.last();
    }

    QJsonObject call(QLocalSocket& client, const QString& fn, const QJsonArray& args = {})
    {
        return last(until(client, send(client, fn, args)));
    }

    QStringList schemaNames(QLocalSocket& client, const char* kind)
    {
        QStringList names;
        const QJsonObject schema = last(until(client, send(client, {}, {}, QStringLiteral("schema"))));
        for (const QJsonValue& f :
             schema.value(QStringLiteral("result")).toObject().value(QLatin1String(kind)).toArray())
            names << f.toObject().value(QStringLiteral("name")).toString();
        return names;
    }

    /// What a client read until the answers to @p ids came.
    struct Drained
    {
        QString out;
        QString err;
        QHash<qint64, QJsonObject> answers;
    };

    /// Reads, from now without a limit, until the answers to @p ids came.
    /// With @p acknowledge it acknowledges the event lines as CONTROL.md
    /// says: once the runs of the connection have AckBytes together, each
    /// run's count. An ack of each run on its own, at AckBytes, would stall
    /// many small runs that fill the window together.
    Drained drain(QLocalSocket& client, const QList<qint64>& ids, bool acknowledge, int timeoutMs = 20000)
    {
        client.setReadBufferSize(0);
        Drained got;
        QHash<QString, qint64> unacknowledged;
        qint64 total = 0;
        const bool done = pumpUntil(
            [&] {
                while (client.canReadLine()) {
                    const QByteArray line = client.readLine();
                    const QJsonObject frame = QJsonDocument::fromJson(line).object();
                    if (frame.value(QStringLiteral("type")) == QLatin1String("event")) {
                        const QJsonArray args = frame.value(QStringLiteral("args")).toArray();
                        (frame.value(QStringLiteral("signal")) == QLatin1String("stdout") ? got.out : got.err) +=
                            args.at(1).toString();
                        const QString run = args.at(0).toString();
                        unacknowledged[run] += line.size();
                        total += line.size();
                        if (acknowledge && total >= qint64(AfterglowProto::Run::AckBytes)) {
                            for (auto count = unacknowledged.cbegin(); count != unacknowledged.cend(); ++count)
                                send(client, QStringLiteral("ack"), {count.key(), double(count.value())});
                            unacknowledged.clear();
                            total = 0;
                        }
                    } else if (const qint64 id = frame.value(QStringLiteral("id")).toInteger(); ids.contains(id)) {
                        got.answers.insert(id, frame);
                    }
                }
                return got.answers.size() == ids.size();
            },
            timeoutMs);
        EXPECT_TRUE(done) << "answers for " << got.answers.size() << " of " << ids.size() << " calls";
        return got;
    }

    static int exitOf(const QJsonObject& answer)
    {
        return answer.value(QStringLiteral("result")).toObject().value(QStringLiteral("exit")).toInt(-1);
    }

    static QString output(const QList<QJsonObject>& frames, const char* signal)
    {
        QString out;
        for (const QJsonObject& f : frames) {
            if (f.value(QStringLiteral("type")) == QLatin1String("event")
                && f.value(QStringLiteral("signal")) == QLatin1String(signal))
                out += f.value(QStringLiteral("args")).toArray().at(1).toString();
        }
        return out;
    }

    Saved m_configHome{"XDG_CONFIG_HOME"};
    Saved m_dataHome{"XDG_DATA_HOME"};
    Saved m_runtimeDir{"XDG_RUNTIME_DIR"};
    Saved m_socketVar{"AFTERGLOW_SOCKET"};
    Saved m_paneVar{"AFTERGLOW_PANE_ID"};
    /// Under /tmp: TMPDIR can be too long for the path of a socket in it.
    QTemporaryDir m_dir{QStringLiteral("/tmp/afterglow-commands-XXXXXX")};
    QString m_runtime;
    QString m_socketName = QStringLiteral("afterglow-commands-test.sock");
    std::unique_ptr<SettingsStore> m_settings;
    std::unique_ptr<Control> m_control;
    std::unique_ptr<InstanceSocket> m_instance;
    std::unique_ptr<ScriptHost> m_scripts;
    std::unique_ptr<CommandSocket> m_commands;
    qint64 m_id = 0;
};

// Scripts and afterglow ctl name an action by its token.
TEST(ControlActions, AStructuralActionIsFoundByItsName)
{
    EXPECT_TRUE(Control::isStructuralAction(QStringLiteral("split_right")));
    EXPECT_TRUE(Control::isStructuralAction(QStringLiteral("switch_project")));
    EXPECT_TRUE(Control::isStructuralAction(QStringLiteral("detach_session")));
    EXPECT_TRUE(Control::isStructuralAction(QStringLiteral("switch_session")));
    EXPECT_FALSE(Control::isStructuralAction(QStringLiteral("copy")));
    EXPECT_FALSE(Control::isStructuralAction(QStringLiteral("no_such_action")));
    EXPECT_FALSE(Control::isStructuralAction(QString()));
}

TEST_F(CommandSocketTest, ListsTheCommandsAndEachInTheSchema)
{
    ASSERT_TRUE(start());
    ASSERT_TRUE(m_commands->enabled());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    const QJsonArray list = call(client, QStringLiteral("list")).value(QStringLiteral("result")).toArray();
    ASSERT_EQ(list.size(), 11);
    auto entry = [&list](const char* name) {
        for (const QJsonValue& v : list)
            if (v.toObject().value(QStringLiteral("command")) == QLatin1String(name))
                return v.toObject();
        return QJsonObject{};
    };
    const QJsonObject greet = entry("greet");
    EXPECT_EQ(greet.value(QStringLiteral("script")), QStringLiteral("cmds"));
    EXPECT_EQ(greet.value(QStringLiteral("command")), QStringLiteral("greet"));
    EXPECT_EQ(greet.value(QStringLiteral("usage")), QStringLiteral("[NAME] [STATUS]"));
    EXPECT_EQ(greet.value(QStringLiteral("palette")), QStringLiteral("Greet"));
    // No command here declares remote: each says so.
    EXPECT_EQ(greet.value(QStringLiteral("remote")), QJsonValue(false));
    EXPECT_FALSE(greet.value(QStringLiteral("stdin")).toBool());
    EXPECT_TRUE(entry("read").value(QStringLiteral("stdin")).toBool());

    const QStringList functions = schemaNames(client, "functions");
    for (const char* name :
         {"list", "input", "run", "ack", "cancel", "cmds.greet", "cmds.read", "cmds.plain", "cmds.wait", "cmds.where"})
        EXPECT_TRUE(functions.contains(QLatin1String(name))) << name;
    EXPECT_EQ(schemaNames(client, "signals"), (QStringList{QStringLiteral("stdout"), QStringLiteral("stderr")}));

    // A command's entry runs it, with a run ID of the terminal's.
    const auto frames = until(client,
                              send(client, QStringLiteral("cmds.greet"),
                                   QJsonArray{QJsonValue(QJsonArray{QStringLiteral("schema"), QStringLiteral("4")})}));
    EXPECT_EQ(output(frames, "stdout"), QStringLiteral("hello schema\n"));
    EXPECT_EQ(exitOf(last(frames)), 4);

    // A command that a script adds or drops changes the schema. The events stay.
    QFile file(scripts() + QStringLiteral("/cmds.luau"));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("return {metadata = {commands = {only = {summary = 'Only'}}}, run_command = function() end}");
    file.close();
    m_scripts->reload();
    ASSERT_TRUE(waitFor([&] {
        QCoreApplication::processEvents();
        const QStringList names = schemaNames(client, "functions");
        return names.contains(QStringLiteral("cmds.only")) && !names.contains(QStringLiteral("cmds.greet"));
    }));
    EXPECT_EQ(schemaNames(client, "signals"), (QStringList{QStringLiteral("stdout"), QStringLiteral("stderr")}));
    // With no command at all, the events are still there.
    ASSERT_TRUE(QFile::remove(scripts() + QStringLiteral("/cmds.luau")));
    m_scripts->reload();
    ASSERT_TRUE(waitFor([&] {
        QCoreApplication::processEvents();
        return !schemaNames(client, "functions").contains(QStringLiteral("cmds.only"));
    }));
    EXPECT_EQ(schemaNames(client, "signals"), (QStringList{QStringLiteral("stdout"), QStringLiteral("stderr")}));
}

TEST_F(CommandSocketTest, ARunRepliesWhenItEndsAndItsEventsGoToTheCallerOnly)
{
    ASSERT_TRUE(start());
    QLocalSocket client, other;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(connect(other));
    const qint64 run = send(client, QStringLiteral("run"),
                            {QStringLiteral("r1"), QStringLiteral("cmds"), QStringLiteral("wait"),
                             QJsonArray{QStringLiteral("100")}, QStringLiteral("/work"), 0});
    // A list call on the same connection answers while the run waits.
    const qint64 list = send(client, QStringLiteral("list"), {});
    QList<QJsonObject> frames = until(client, list);
    EXPECT_EQ(last(frames).value(QStringLiteral("type")), QStringLiteral("reply"));
    frames += until(client, run);
    EXPECT_EQ(output(frames, "stdout"), QStringLiteral("start\ndone\n"));
    for (const QJsonObject& f : std::as_const(frames)) {
        if (f.value(QStringLiteral("type")) != QLatin1String("event"))
            continue;
        EXPECT_FALSE(f.contains(QStringLiteral("subscriptionId")));
        EXPECT_EQ(f.value(QStringLiteral("target")), QStringLiteral("commands"));
        EXPECT_EQ(f.value(QStringLiteral("args")).toArray().at(0), QStringLiteral("r1"));
    }
    EXPECT_EQ(exitOf(last(frames)), 0);
    // The other client got nothing.
    EXPECT_FALSE(next(other, 200));

    const auto unknown =
        call(client, QStringLiteral("run"),
             {QStringLiteral("r2"), QStringLiteral("cmds"), QStringLiteral("nope"), QJsonArray{}, QString(), 0});
    EXPECT_EQ(unknown.value(QStringLiteral("code")), QLatin1String(CommandSocket::NoSuchCommand));
    const auto badPane =
        call(client, QStringLiteral("run"),
             {QStringLiteral("r3"), QStringLiteral("cmds"), QStringLiteral("greet"), QJsonArray{}, QString(), 99});
    EXPECT_EQ(badPane.value(QStringLiteral("message")), QStringLiteral("no pane 99"));
    // The directory is the client's: empty or absolute.
    const auto relative = call(client, QStringLiteral("run"),
                               {QStringLiteral("r4"), QStringLiteral("cmds"), QStringLiteral("where"), QJsonArray{},
                                QStringLiteral("work"), 0});
    EXPECT_EQ(relative.value(QStringLiteral("type")), QStringLiteral("error"));
    EXPECT_TRUE(relative.value(QStringLiteral("message")).toString().contains(QStringLiteral("absolute")))
        << qPrintable(relative.value(QStringLiteral("message")).toString());
}

TEST_F(CommandSocketTest, StdinOverTheLimitIsRefusedNotCut)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandStdinLimit": 1}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    auto input = [&](const QString& run, const QString& text, bool eof) {
        return call(client, QStringLiteral("input"), {run, text, eof});
    };
    // Exactly at the limit of 1 KiB, in UTF-8 bytes, is taken whole.
    EXPECT_TRUE(
        input(QStringLiteral("in"), QString(1000, QLatin1Char('a')), false).value(QStringLiteral("result")).toBool());
    EXPECT_TRUE(
        input(QStringLiteral("in"), QString(24, QLatin1Char('b')), false).value(QStringLiteral("result")).toBool());
    EXPECT_TRUE(input(QStringLiteral("in"), QString(), true).value(QStringLiteral("result")).toBool());
    EXPECT_EQ(input(QStringLiteral("in"), QStringLiteral("k"), true).value(QStringLiteral("type")),
              QStringLiteral("error"));
    const auto frames =
        until(client,
              send(client, QStringLiteral("run"),
                   {QStringLiteral("in"), QStringLiteral("cmds"), QStringLiteral("read"), QJsonArray{}, QString(), 0}));
    EXPECT_EQ(output(frames, "stdout"), QString(1000, QLatin1Char('a')) + QString(24, QLatin1Char('b')));
    EXPECT_EQ(m_commands->waitingInputBytes(), 0);

    // One byte more is refused with its own code, and the run's input goes.
    EXPECT_TRUE(
        input(QStringLiteral("over"), QString(512, QChar(0xe9)), false).value(QStringLiteral("result")).toBool());
    EXPECT_EQ(m_commands->waitingInputBytes(), 1024);
    const QJsonObject over = input(QStringLiteral("over"), QStringLiteral("x"), false);
    EXPECT_EQ(over.value(QStringLiteral("type")), QStringLiteral("error"));
    EXPECT_EQ(over.value(QStringLiteral("code")), QLatin1String(CommandSocket::InputTooLarge));
    EXPECT_EQ(over.value(QStringLiteral("message")),
              QStringLiteral("Standard input is over 1 KiB (Scripts.commandStdinLimit)"));
    EXPECT_EQ(m_commands->waitingInputs(), 0);
    EXPECT_EQ(m_commands->waitingInputBytes(), 0);

    // Input to a run that has started is refused.
    const qint64 waiting = send(client, QStringLiteral("run"),
                                {QStringLiteral("w"), QStringLiteral("cmds"), QStringLiteral("wait"),
                                 QJsonArray{QStringLiteral("60000")}, QString(), 0});
    ASSERT_TRUE(waitFor([&] {
        return client.canReadLine();
    })); // its first output
    const QJsonObject started = input(QStringLiteral("w"), QStringLiteral("x"), false);
    EXPECT_EQ(started.value(QStringLiteral("type")), QStringLiteral("error"));
    EXPECT_TRUE(started.value(QStringLiteral("message")).toString().contains(QStringLiteral("has started")))
        << qPrintable(started.value(QStringLiteral("message")).toString());
    send(client, QStringLiteral("cancel"), {QStringLiteral("w")});
    EXPECT_EQ(exitOf(last(until(client, waiting))), 130);

    // A command without stdin gets none, also when the client sent some.
    EXPECT_TRUE(input(QStringLiteral("p"), QStringLiteral("x"), true).value(QStringLiteral("result")).toBool());
    const auto plain =
        until(client,
              send(client, QStringLiteral("run"),
                   {QStringLiteral("p"), QStringLiteral("cmds"), QStringLiteral("plain"), QJsonArray{}, QString(), 0}));
    EXPECT_EQ(output(plain, "stdout"), QStringLiteral("plain nil\n"));

    // A limit of 0 refuses any input, and takes none.
    ASSERT_TRUE(m_settings->write(QStringLiteral("Scripts"), QStringLiteral("commandStdinLimit"), 0));
    EXPECT_EQ(input(QStringLiteral("z"), QStringLiteral("x"), true).value(QStringLiteral("code")),
              QLatin1String(CommandSocket::InputTooLarge));
    EXPECT_TRUE(input(QStringLiteral("e"), QString(), true).value(QStringLiteral("result")).toBool());
}

TEST_F(CommandSocketTest, ARunWhoseInputHasNotEndedIsRefusedAndKeepsIt)
{
    ASSERT_TRUE(start());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    EXPECT_TRUE(call(client, QStringLiteral("input"), {QStringLiteral("p"), QStringLiteral("abc"), false})
                    .value(QStringLiteral("result"))
                    .toBool());
    // A part would look whole to the command.
    const QJsonObject early =
        call(client, QStringLiteral("run"),
             {QStringLiteral("p"), QStringLiteral("cmds"), QStringLiteral("read"), QJsonArray{}, QString(), 0});
    EXPECT_EQ(early.value(QStringLiteral("type")), QStringLiteral("error"));
    EXPECT_TRUE(early.value(QStringLiteral("message")).toString().contains(QLatin1String("has not ended")))
        << qPrintable(early.value(QStringLiteral("message")).toString());
    EXPECT_EQ(m_commands->waitingInputBytes(), 3);
    // The rest, then the run.
    EXPECT_TRUE(call(client, QStringLiteral("input"), {QStringLiteral("p"), QStringLiteral("de"), true})
                    .value(QStringLiteral("result"))
                    .toBool());
    const auto frames =
        until(client,
              send(client, QStringLiteral("run"),
                   {QStringLiteral("p"), QStringLiteral("cmds"), QStringLiteral("read"), QJsonArray{}, QString(), 0}));
    EXPECT_EQ(output(frames, "stdout"), QStringLiteral("abcde"));
    EXPECT_EQ(m_commands->waitingInputBytes(), 0);
}

TEST_F(CommandSocketTest, ARunIdBelongsToItsConnection)
{
    ASSERT_TRUE(start());
    QLocalSocket client, other;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(connect(other));
    // Long enough that only the cancel ends it.
    const qint64 first = send(client, QStringLiteral("run"),
                              {QStringLiteral("same"), QStringLiteral("cmds"), QStringLiteral("wait"),
                               QJsonArray{QStringLiteral("60000")}, QString(), 0});
    ASSERT_TRUE(waitFor([&] {
        return client.canReadLine();
    })); // its first output
    const auto again =
        call(client, QStringLiteral("run"),
             {QStringLiteral("same"), QStringLiteral("cmds"), QStringLiteral("greet"), QJsonArray{}, QString(), 0});
    EXPECT_EQ(again.value(QStringLiteral("type")), QStringLiteral("error"));
    EXPECT_TRUE(again.value(QStringLiteral("message")).toString().contains(QStringLiteral("in use")));
    // Another connection has run IDs of its own.
    const auto elsewhere = until(
        other,
        send(other, QStringLiteral("run"),
             {QStringLiteral("same"), QStringLiteral("cmds"), QStringLiteral("greet"), QJsonArray{}, QString(), 0}));
    EXPECT_EQ(output(elsewhere, "stdout"), QStringLiteral("hello world\n"));
    // The first run is cancelled: its reply has status 130.
    send(client, QStringLiteral("cancel"), {QStringLiteral("same")});
    const auto frames = until(client, first);
    EXPECT_EQ(exitOf(last(frames)), 130);
    EXPECT_FALSE(output(frames, "stdout").contains(QStringLiteral("done")));
    // An ack names a run of this connection, and a count of bytes.
    EXPECT_EQ(call(client, QStringLiteral("ack"), {QStringLiteral("same"), 10}).value(QStringLiteral("type")),
              QStringLiteral("error"));
    EXPECT_EQ(call(client, QStringLiteral("cancel"), {QStringLiteral("same")}).value(QStringLiteral("type")),
              QStringLiteral("error"));
    const qint64 held = send(client, QStringLiteral("run"),
                             {QStringLiteral("held"), QStringLiteral("cmds"), QStringLiteral("wait"),
                              QJsonArray{QStringLiteral("60000")}, QString(), 0});
    ASSERT_TRUE(waitFor([&] {
        return client.canReadLine();
    }));
    const QJsonObject negative = call(client, QStringLiteral("ack"), {QStringLiteral("held"), -1});
    EXPECT_EQ(negative.value(QStringLiteral("message")), QStringLiteral("ack takes a number of bytes"));
    EXPECT_EQ(call(other, QStringLiteral("ack"), {QStringLiteral("held"), 10}).value(QStringLiteral("type")),
              QStringLiteral("error"));
    send(client, QStringLiteral("cancel"), {QStringLiteral("held")});
    EXPECT_EQ(exitOf(last(until(client, held))), 130);
}

TEST_F(CommandSocketTest, AClosedConnectionDropsItsStdinAndCancelsItsRuns)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandRunLimit": 1}})"));
    {
        QLocalSocket client;
        ASSERT_TRUE(connect(client));
        call(client, QStringLiteral("input"), {QStringLiteral("x"), QStringLiteral("abc"), false});
        EXPECT_EQ(m_commands->waitingInputs(), 1);
        send(client, QStringLiteral("run"),
             {QStringLiteral("long"), QStringLiteral("cmds"), QStringLiteral("wait"),
              QJsonArray{QStringLiteral("60000")}, QString(), 0});
        ASSERT_TRUE(waitFor([&] {
            return client.canReadLine();
        }));
        client.disconnectFromServer();
    }
    ASSERT_TRUE(waitFor([&] {
        return m_commands->waitingInputs() == 0;
    }));
    // With a limit of one run, a new run starts only once the old one ended.
    QLocalSocket next;
    ASSERT_TRUE(connect(next));
    ASSERT_TRUE(waitFor([&] {
        const auto reply = call(next, QStringLiteral("run"),
                                {QStringLiteral("n") + QString::number(m_id), QStringLiteral("cmds"),
                                 QStringLiteral("greet"), QJsonArray{}, QString(), 0});
        return reply.value(QStringLiteral("type")) == QLatin1String("reply");
    }));
}

TEST_F(CommandSocketTest, FollowsControlAndScriptsEnabled)
{
    ASSERT_TRUE(start(R"({"Control": {"enabled": false}})"));
    EXPECT_FALSE(m_commands->enabled());
    EXPECT_FALSE(m_instance->router().listTargets().contains(QStringLiteral("commands")));
    ASSERT_TRUE(m_settings->write(QStringLiteral("Control"), QStringLiteral("enabled"), true));
    EXPECT_TRUE(m_commands->enabled());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    for (const char* group : {"Control", "Scripts"}) {
        SCOPED_TRACE(group);
        const qint64 run = send(client, QStringLiteral("run"),
                                {QLatin1String(group), QStringLiteral("cmds"), QStringLiteral("wait"),
                                 QJsonArray{QStringLiteral("60000")}, QString(), 0});
        EXPECT_TRUE(waitFor([&] {
            return client.canReadLine();
        }));
        // Turning either off ends the target and fails the run that waits,
        // with the reason, before the scripts stop.
        EXPECT_TRUE(m_settings->write(QLatin1String(group), QStringLiteral("enabled"), false));
        EXPECT_FALSE(m_commands->enabled());
        const QJsonObject failed = last(until(client, run));
        EXPECT_EQ(failed.value(QStringLiteral("type")), QStringLiteral("error"));
        EXPECT_TRUE(failed.value(QStringLiteral("message")).toString().contains(QStringLiteral("commands are off")))
            << qPrintable(failed.value(QStringLiteral("message")).toString());
        EXPECT_EQ(call(client, QStringLiteral("list")).value(QStringLiteral("code")), QStringLiteral("NO_SUCH_TARGET"));
        EXPECT_EQ(m_scripts->isEnabled(), QLatin1String(group) == QLatin1String("Control"));
        EXPECT_TRUE(m_settings->write(QLatin1String(group), QStringLiteral("enabled"), true));
        EXPECT_TRUE(m_commands->enabled());
        EXPECT_TRUE(m_scripts->isEnabled());
    }
}

TEST_F(CommandSocketTest, ASlowReaderHoldsTheRunBackAndKeepsItsConnection)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandOutputLimit": 65536}})"));
    QLocalSocket client, other;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(connect(other));
    // The client reads nothing more: what the terminal sends piles up in the
    // router, which would close the connection past 16 MiB.
    client.setReadBufferSize(64 * 1024);
    const qint64 run = send(client, QStringLiteral("run"),
                            {QStringLiteral("flood"), QStringLiteral("cmds"), QStringLiteral("flood"),
                             QJsonArray{QStringLiteral("20")}, QString(), 0});
    // WindowParts lines of a part and a little fill the window. The next part waits.
    ASSERT_TRUE(waitFor([this] {
        return m_commands->waitingOutputBytes() > 0;
    }));
    EXPECT_EQ(client.state(), QLocalSocket::ConnectedState);
    const int parts = output(until(other,
                                   send(other, QStringLiteral("run"),
                                        {QStringLiteral("c"), QStringLiteral("cmds"), QStringLiteral("count"),
                                         QJsonArray{}, QString(), 0})),
                             "stdout")
                          .toInt();
    EXPECT_EQ(parts, WindowParts);
    // Reading and acknowledging, as aglow run does, lets it go on.
    const Drained got = drain(client, {run}, true);
    EXPECT_EQ(got.out.size(), 20 * 1048576 + 5);
    EXPECT_EQ(exitOf(got.answers.value(run)), 0);
    EXPECT_EQ(client.state(), QLocalSocket::ConnectedState);
    EXPECT_EQ(m_commands->waitingOutputBytes(), 0);
}

TEST_F(CommandSocketTest, TheRunsOfAConnectionShareItsWindow)
{
    ASSERT_TRUE(start());
    QLocalSocket client, other;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(connect(other));
    client.setReadBufferSize(64 * 1024);
    const qint64 a = send(client, QStringLiteral("run"),
                          {QStringLiteral("a"), QStringLiteral("cmds"), QStringLiteral("flood"),
                           QJsonArray{QStringLiteral("6")}, QString(), 0});
    const qint64 b = send(client, QStringLiteral("run"),
                          {QStringLiteral("b"), QStringLiteral("cmds"), QStringLiteral("flood"),
                           QJsonArray{QStringLiteral("6")}, QString(), 0});
    // Both runs have a part that waits: the window of the connection is full.
    ASSERT_TRUE(waitFor([this] {
        return m_commands->waitingOutputBytes() >= 2 * 2 * 1048576;
    }));
    const int parts = output(until(other,
                                   send(other, QStringLiteral("run"),
                                        {QStringLiteral("c"), QStringLiteral("cmds"), QStringLiteral("count"),
                                         QJsonArray{}, QString(), 0})),
                             "stdout")
                          .toInt();
    EXPECT_EQ(parts, WindowParts); // not WindowParts for each run
    const Drained got = drain(client, {a, b}, true);
    EXPECT_EQ(got.out.size(), 12 * 1048576 + 10);
    EXPECT_EQ(exitOf(got.answers.value(a)), 0);
    EXPECT_EQ(exitOf(got.answers.value(b)), 0);
}

TEST_F(CommandSocketTest, TheWindowCountsTheBytesOfTheLinesAsTheClientReadsThem)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandOutputLimit": 65536}})"));
    QLocalSocket client, other;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(connect(other));
    client.setReadBufferSize(64 * 1024);
    // Its text is 512 Ki UTF-16 units and 640 KiB of UTF-8, and its line
    // on the wire 1.375 MiB: three lines fill the window. A count of the
    // text in either form would let more parts go.
    const QString part = QStringLiteral("\"\x01\u00e9a").repeated(131072);
    const qint64 line =
        PhosphorIpc::writeLine(PhosphorIpc::buildEvent(QStringLiteral("commands"), QStringLiteral("stdout"),
                                                       QJsonArray{QStringLiteral("e"), part}))
            .size();
    const qint64 window = (CommandSocket::AckWindow + line - 1) / line;
    ASSERT_EQ(window, 3);
    const qint64 run = send(client, QStringLiteral("run"),
                            {QStringLiteral("e"), QStringLiteral("cmds"), QStringLiteral("escaped"),
                             QJsonArray{QStringLiteral("4")}, QString(), 0});
    ASSERT_TRUE(waitFor([this] {
        return m_commands->waitingOutputBytes() > 0;
    }));
    const int parts = output(until(other,
                                   send(other, QStringLiteral("run"),
                                        {QStringLiteral("c"), QStringLiteral("cmds"), QStringLiteral("count"),
                                         QJsonArray{}, QString(), 0})),
                             "stdout")
                          .toInt();
    EXPECT_EQ(parts, window);
    // Acknowledging what it read lets the rest go, and leaves nothing waiting.
    const Drained got = drain(client, {run}, true);
    EXPECT_TRUE(got.out == part.repeated(4) + QStringLiteral("done\n"));
    EXPECT_EQ(exitOf(got.answers.value(run)), 0);
    EXPECT_EQ(m_commands->waitingOutputBytes(), 0);
}

TEST_F(CommandSocketTest, ManySmallRunsFillTheWindowAndTheClientAcknowledgesTheirTotal)
{
    // Two scripts, as one runs at most 16 commands at once.
    const QByteArray quarter = R"(
return {
    metadata = { commands = { quarter = { summary = "Write 250 KiB, wait MS, then write done", usage = "MS" } } },
    run_command = function(command, ev)
        assert(afterglow.await(afterglow.output(ev, string.rep("q", 250 * 1024))))
        afterglow.sleep(tonumber(ev.args[1]))
        return afterglow.output(ev, "done\n")
    end,
}
)";
    for (const char* id : {"wide1", "wide2"}) {
        QFile file(scripts() + QStringLiteral("/%1.luau").arg(QLatin1String(id)));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write(quarter);
    }
    ASSERT_TRUE(start());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    // Twenty runs of a line each just under 256 KiB: seventeen lines pass
    // 4 MiB, and no run alone has 256 KiB to acknowledge. Each run stays,
    // with its share of the window, until its "done" goes.
    QList<qint64> runs;
    for (int i = 0; i < 20; ++i) {
        runs << send(client, QStringLiteral("run"),
                     {QStringLiteral("q%1").arg(i), i % 2 ? QStringLiteral("wide2") : QStringLiteral("wide1"),
                      QStringLiteral("quarter"), QJsonArray{QStringLiteral("500")}, QString(), 0});
    }
    ASSERT_TRUE(waitFor([this] {
        return m_commands->waitingOutputBytes() > 0;
    }));
    const Drained got = drain(client, runs, true, 10000);
    EXPECT_EQ(got.out.size(), 20 * (250 * 1024 + 5));
    for (const qint64 run : std::as_const(runs))
        EXPECT_EQ(exitOf(got.answers.value(run)), 0);
    EXPECT_EQ(m_commands->waitingOutputBytes(), 0);
}

TEST_F(CommandSocketTest, ACancelDropsTheOutputThatWaits)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandOutputLimit": 65536}})"));
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    client.setReadBufferSize(64 * 1024);
    // A run that waits for its output to go. Without the drop, its reply
    // would wait for acknowledgments that never come.
    const qint64 flood = send(client, QStringLiteral("run"),
                              {QStringLiteral("f"), QStringLiteral("cmds"), QStringLiteral("flood"),
                               QJsonArray{QStringLiteral("20")}, QString(), 0});
    ASSERT_TRUE(waitFor([this] {
        return m_commands->waitingOutputBytes() > 0;
    }));
    send(client, QStringLiteral("cancel"), {QStringLiteral("f")});
    Drained got = drain(client, {flood}, false);
    EXPECT_EQ(exitOf(got.answers.value(flood)), 130);
    EXPECT_EQ(got.out.size(), WindowParts * Part);
    EXPECT_EQ(m_commands->waitingOutputBytes(), 0);

    // A run that ended, with its output waiting, keeps its own status.
    client.setReadBufferSize(64 * 1024);
    const qint64 spew = send(client, QStringLiteral("run"),
                             {QStringLiteral("s"), QStringLiteral("cmds"), QStringLiteral("spew"),
                              QJsonArray{QStringLiteral("8")}, QString(), 0});
    ASSERT_TRUE(waitFor([this] {
        return m_commands->waitingOutputBytes() >= 4 * 2 * 1048576;
    }));
    send(client, QStringLiteral("cancel"), {QStringLiteral("s")});
    got = drain(client, {spew}, false);
    EXPECT_EQ(exitOf(got.answers.value(spew)), 3);
    EXPECT_EQ(got.out.size(), WindowParts * Part);
    EXPECT_EQ(m_commands->waitingOutputBytes(), 0);
}

TEST_F(CommandSocketTest, AnEmptyWriteKeepsTheResultOfTheWriteBefore)
{
    ASSERT_TRUE(start());
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    const Drained got =
        drain(client,
              {send(client, QStringLiteral("run"),
                    {QStringLiteral("t"), QStringLiteral("cmds"), QStringLiteral("twin"), QJsonArray{}, QString(), 0})},
              true);
    EXPECT_EQ(got.out.size(), 5 * 1048576);
    // Both results come, in the order of the writes.
    QString results;
    ASSERT_TRUE(waitFor([&] {
        results = output(until(client,
                               send(client, QStringLiteral("run"),
                                    {QStringLiteral("r") + QString::number(m_id), QStringLiteral("cmds"),
                                     QStringLiteral("results"), QJsonArray{}, QString(), 0})),
                         "stdout");
        return results.contains(QStringLiteral("empty"));
    })) << qPrintable(results);
    EXPECT_EQ(results, QStringLiteral("big=true empty=true"));
}

TEST_F(CommandSocketTest, WaitingOutputHasACapForTheWholeProcess)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandOutputLimit": 65536}})"));
    m_commands->setMaxWaitingOutputBytes(3 * 1048576);
    QLocalSocket client;
    ASSERT_TRUE(connect(client));
    client.setReadBufferSize(64 * 1024);
    // Four parts go, the fifth waits, and the sixth would pass the cap: the
    // run ends with status 1 and says why, before its reply.
    const qint64 spew = send(client, QStringLiteral("run"),
                             {QStringLiteral("s"), QStringLiteral("cmds"), QStringLiteral("spew"),
                              QJsonArray{QStringLiteral("8")}, QString(), 0});
    const Drained got = drain(client, {spew}, true);
    EXPECT_EQ(exitOf(got.answers.value(spew)), 1);
    EXPECT_EQ(got.out.size(), 5 * 1048576);
    EXPECT_TRUE(got.err.contains(QStringLiteral("over 3 MiB"))) << qPrintable(got.err);
    EXPECT_EQ(m_commands->waitingOutputBytes(), 0);
}

TEST_F(CommandSocketTest, AClientWithoutAcknowledgmentsThatReadsNothingIsClosed)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandRunLimit": 1, "commandOutputLimit": 65536}})"));
    QLocalSocket client, other;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(connect(other));
    // A call of the schema entry sends without a window: the router closes
    // the connection once 16 MiB wait for it, and the run ends.
    client.setReadBufferSize(64 * 1024);
    send(client, QStringLiteral("cmds.flood"), QJsonArray{QJsonValue(QJsonArray{QStringLiteral("20")})});
    ASSERT_TRUE(waitFor(
        [&] {
            const auto reply = call(other, QStringLiteral("run"),
                                    {QStringLiteral("g") + QString::number(m_id), QStringLiteral("cmds"),
                                     QStringLiteral("greet"), QJsonArray{}, QString(), 0});
            return reply.value(QStringLiteral("type")) == QLatin1String("reply");
        },
        20000));
    const int parts = output(until(other,
                                   send(other, QStringLiteral("run"),
                                        {QStringLiteral("c"), QStringLiteral("cmds"), QStringLiteral("count"),
                                         QJsonArray{}, QString(), 0})),
                             "stdout")
                          .toInt();
    EXPECT_GE(parts, 15);
    EXPECT_LT(parts, 20);
    EXPECT_EQ(m_commands->waitingOutputBytes(), 0);
}

TEST_F(CommandSocketTest, WaitingStdinHasACapForTheWholeProcess)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandStdinLimit": 4096}})"));
    constexpr qint64 Limit = 4096 * 1024;
    QLocalSocket client, other;
    ASSERT_TRUE(connect(client));
    ASSERT_TRUE(connect(other));
    // Each run takes its limit, in parts that fit in a request line. False
    // after a part was refused, for the test to stop there.
    auto fill = [&](QLocalSocket& socket, const QString& run) {
        for (qint64 sent = 0; sent < Limit;) {
            const qint64 size = std::min<qint64>(1000000, Limit - sent);
            const QJsonObject reply =
                call(socket, QStringLiteral("input"), {run, QString(size, QLatin1Char('x')), false});
            if (reply.value(QStringLiteral("type")) != QLatin1String("reply")) {
                ADD_FAILURE() << qPrintable(run) << ": "
                              << qPrintable(reply.value(QStringLiteral("message")).toString());
                return false;
            }
            sent += size;
        }
        return true;
    };
    // Fifteen runs on one connection and one on another: exactly the cap.
    for (int run = 0; run < 15; ++run)
        ASSERT_TRUE(fill(client, QStringLiteral("a%1").arg(run)));
    ASSERT_TRUE(fill(other, QStringLiteral("b0")));
    EXPECT_EQ(m_commands->waitingInputBytes(), CommandSocket::MaxWaitingInputBytes);
    const QJsonObject over = call(other, QStringLiteral("input"), {QStringLiteral("b1"), QStringLiteral("x"), false});
    EXPECT_EQ(over.value(QStringLiteral("type")), QStringLiteral("error"));
    EXPECT_TRUE(over.value(QStringLiteral("message")).toString().contains(QStringLiteral("at most 64 MiB")));
    // The refused run left nothing that waits.
    EXPECT_EQ(m_commands->waitingInputs(), 16);
    // Sixteen runs of one connection can wait, not seventeen.
    EXPECT_EQ(
        call(client, QStringLiteral("input"), {QStringLiteral("a15"), QString(), false}).value(QStringLiteral("type")),
        QStringLiteral("reply"));
    const QJsonObject many = call(client, QStringLiteral("input"), {QStringLiteral("a16"), QString(), false});
    EXPECT_TRUE(many.value(QStringLiteral("message")).toString().contains(QStringLiteral("16 runs wait")))
        << qPrintable(many.value(QStringLiteral("message")).toString());
    // A cancel and a closed connection give the room back.
    call(client, QStringLiteral("cancel"), {QStringLiteral("a0")});
    EXPECT_EQ(m_commands->waitingInputBytes(), 15 * Limit);
    client.disconnectFromServer();
    ASSERT_TRUE(waitFor([&] {
        return m_commands->waitingInputBytes() == Limit;
    }));
    other.disconnectFromServer();
    ASSERT_TRUE(waitFor([&] {
        return m_commands->waitingInputBytes() == 0;
    }));
}

TEST_F(CommandSocketTest, AScriptCommandActionRunsWithoutAPane)
{
    ASSERT_TRUE(start());
    QStringList started;
    m_control->setScriptCommandRunner([&started](const QString& command, quint32 pane, const QString& source) {
        started << QStringLiteral("%1 %2 %3").arg(command).arg(pane).arg(source);
        return QString();
    });
    // No pane has the focus: as for aglow run, the command runs with none.
    EXPECT_EQ(m_control->runAction(0, QStringLiteral("script:cmds.where")), QString());
    // A script cannot start one: its run would look like one from afterglow ctl.
    EXPECT_EQ(m_control->runScriptAction(0, QStringLiteral("script:cmds.where")),
              QStringLiteral("scripts cannot run script commands"));
    EXPECT_EQ(started, (QStringList{QStringLiteral("cmds.where 0 control")}));
    // A pane that is not there, and a target without a command, are errors.
    EXPECT_EQ(m_control->runAction(5, QStringLiteral("script:cmds.where")), QStringLiteral("no pane 5"));
    EXPECT_FALSE(m_control->runAction(0, QStringLiteral("script:cmds")).isEmpty());
    EXPECT_FALSE(m_control->runAction(0, QStringLiteral("script:cmds.")).isEmpty());
    EXPECT_EQ(started.size(), 1);
    // A keybind action needs its pane.
    EXPECT_EQ(m_control->runAction(0, QStringLiteral("new_tab")), QStringLiteral("no pane 0"));
    m_control->setScriptCommandRunner({}); // it holds this test's list
}

TEST_F(CommandSocketTest, TheProtoClientSpeaksTheRoutersWireFormat)
{
    ASSERT_TRUE(start());
    const std::string path = socketPath().toStdString();
    onClientThread([&] {
        IpcConnection ipc;
        IpcConnection::Error error;
        ASSERT_TRUE(ipc.connect(path, &error)) << error.message;
        const auto list = ipc.call("commands", "list", {}, 5000, &error);
        ASSERT_TRUE(list) << error.message;
        ASSERT_EQ(list->toArray().size(), 11u);
        EXPECT_EQ(list->toArray()[0]["command"].toString(), "count");

        // Stdin before the run, then a deferred reply after the run's events.
        const auto taken = ipc.call("commands", "input", {"id1", "from stdin \x01 é", true}, 5000, &error);
        ASSERT_TRUE(taken) << error.message;
        EXPECT_TRUE(taken->toBool());
        const auto run = ipc.send("commands", "run", {"id1", "cmds", "read", Json::Array{}, "/", 0}, &error);
        ASSERT_TRUE(run);
        std::string out;
        Json::Value frame;
        while (ipc.next(frame, 5000) == IpcConnection::Read::Frame) {
            if (IpcConnection::answers(frame, *run))
                break;
            ASSERT_EQ(frame["type"].toString(), "event");
            EXPECT_EQ(frame["signal"].toString(), "stdout");
            EXPECT_EQ(frame["args"].toArray()[0].toString(), "id1");
            out += frame["args"].toArray()[1].toString();
        }
        EXPECT_EQ(out, "from stdin \x01 é");
        const auto result = IpcConnection::answer(frame, &error);
        ASSERT_TRUE(result);
        EXPECT_EQ((*result)["exit"].toInteger(), 0);

        // A call answers while a deferred one waits; its events wait for next().
        const auto waiting = ipc.send("commands", "run", {"id2", "cmds", "wait", Json::Array{"50"}, "/", 0}, &error);
        ASSERT_TRUE(waiting);
        const auto listed = ipc.call("commands", "list", {}, 5000, &error);
        EXPECT_TRUE(listed) << error.message;
        int events = 0;
        while (ipc.next(frame, 5000) == IpcConnection::Read::Frame && !IpcConnection::answers(frame, *waiting))
            ++events;
        EXPECT_EQ(events, 2); // start and done
        const auto waited = IpcConnection::answer(frame, &error);
        ASSERT_TRUE(waited) << error.message;
        EXPECT_EQ((*waited)["exit"].toInteger(), 0);

        // Errors carry the router's or the target's code.
        EXPECT_FALSE(ipc.call("commands", "run", {"id3", "cmds", "nope", Json::Array{}, "/", 0}, 5000, &error));
        EXPECT_EQ(error.code, "NO_SUCH_COMMAND");
        EXPECT_FALSE(ipc.call("commands", "nothing", {}, 5000, &error));
        EXPECT_EQ(error.code, "NO_SUCH_FN");
        EXPECT_FALSE(ipc.call("nowhere", "list", {}, 5000, &error));
        EXPECT_EQ(error.code, "NO_SUCH_TARGET");
        // A request over the router's line limit is not sent.
        EXPECT_FALSE(
            ipc.send("commands", "input", {"id4", std::string(IpcConnection::MaxRequestBytes, 'x'), true}, &error));
    });
}

/// `aglow run`, the binary, against this test's socket. m_throughAfterglow
/// makes it `afterglow run`, which runs the aglow next to it.
class RunBinaryTest : public CommandSocketTest
{
protected:
    void SetUp() override
    {
#ifndef AFTERGLOW_AGLOW
        GTEST_SKIP() << "this build has no aglow (AFTERGLOW_BUILD_AGLOW=OFF)";
#else
        CommandSocketTest::SetUp();
#endif
    }

    /// The aglow of this build.
    static QString aglow()
    {
#ifdef AFTERGLOW_AGLOW
        return QStringLiteral(AFTERGLOW_AGLOW);
#else
        return {};
#endif
    }

    /// The program and its first arguments.
    QStringList command() const
    {
        if (m_throughAfterglow)
            return {m_afterglow, QStringLiteral("run")};
        return {aglow(), QStringLiteral("run")};
    }

    /// Starts @p process with @p args after the command.
    void start(QProcess& process, const QStringList& args) const
    {
        const QStringList words = command();
        process.start(words.first(), words.mid(1) + args);
    }
    using CommandSocketTest::start;

    struct Result
    {
        int status = -1; ///< as a shell reports it: 128 + the signal that ended the process
        int signal = 0; ///< the signal that ended the process, else 0
        QString out;
        QString err;
    };

    QProcessEnvironment environment() const
    {
        QProcessEnvironment env = isolatedEnvironment(m_runtime);
        env.insert(QStringLiteral("AFTERGLOW_SOCKET"), socketPath());
        return env;
    }

    /// Runs the binary with @p input on stdin, closed after it unless @p keepOpen.
    Result run(const QStringList& args, const QByteArray& input = {}, bool keepOpen = false,
               const QProcessEnvironment& env = {}, const std::function<void(QProcess&)>& during = {})
    {
        QProcess process;
        process.setProcessEnvironment(env.isEmpty() ? environment() : env);
        process.setWorkingDirectory(m_dir.path());
        start(process, args);
        EXPECT_TRUE(process.waitForStarted());
        process.write(input);
        if (!keepOpen)
            process.closeWriteChannel();
        if (during)
            during(process);
        const bool ended = pumpUntil(
            [&] {
                return process.state() == QProcess::NotRunning;
            },
            15000);
        EXPECT_TRUE(ended) << qPrintable(args.join(QLatin1Char(' ')));
        if (!ended) {
            process.kill();
            process.waitForFinished();
        }
        // QProcess gives the signal that ended a process as its exit code.
        const int signal = process.exitStatus() == QProcess::CrashExit ? process.exitCode() : 0;
        return {signal ? 128 + signal : process.exitCode(), signal, QString::fromUtf8(process.readAllStandardOutput()),
                QString::fromUtf8(process.readAllStandardError())};
    }

    bool m_throughAfterglow = false;
    /// The afterglow that m_throughAfterglow runs.
    QString m_afterglow = QStringLiteral(AFTERGLOW_BINARY);
};

TEST_F(RunBinaryTest, PassesOutputAndExitStatusThrough)
{
    ASSERT_TRUE(start());
    Result r = run({QStringLiteral("cmds"), QStringLiteral("greet"), QStringLiteral("you"), QStringLiteral("7")});
    EXPECT_EQ(r.status, 7);
    EXPECT_EQ(r.out, QStringLiteral("hello you\n"));
    EXPECT_EQ(r.err, QStringLiteral("note\n"));
    // Arguments after the command are the command's, options too.
    r = run({QStringLiteral("cmds"), QStringLiteral("greet"), QStringLiteral("--help")});
    EXPECT_EQ(r.out, QStringLiteral("hello --help\n"));
    // The client's directory, and no pane when none has the focus.
    r = run({QStringLiteral("cmds"), QStringLiteral("where")});
    EXPECT_EQ(r.out, QStringLiteral("nil %1 shell\n").arg(m_dir.path()));
}

TEST_F(RunBinaryTest, ListsHelpsAndCompletes)
{
    ASSERT_TRUE(start());
    Result r = run({});
    EXPECT_EQ(r.status, 0);
    EXPECT_TRUE(r.out.startsWith(QStringLiteral("cmds\n"))) << qPrintable(r.out);
    EXPECT_TRUE(r.out.contains(QStringLiteral("greet [NAME] [STATUS]"))) << qPrintable(r.out);
    r = run({QStringLiteral("cmds"), QStringLiteral("--help")});
    EXPECT_EQ(r.status, 0);
    EXPECT_TRUE(r.out.contains(QStringLiteral("wait MS"))) << qPrintable(r.out);
    r = run({QStringLiteral("--complete")});
    EXPECT_EQ(r.out, QStringLiteral("cmds\n"));
    r = run({QStringLiteral("--complete"), QStringLiteral("cmds")});
    EXPECT_TRUE(r.out.contains(QStringLiteral("\ngreet\tGreet\nplain\tIgnore stdin\nread\tEcho stdin\n")))
        << qPrintable(r.out);
    r = run({QStringLiteral("--help")});
    EXPECT_EQ(r.status, 0);
    EXPECT_TRUE(r.out.startsWith(QStringLiteral("Usage: aglow run"))) << qPrintable(r.out);
}

TEST_F(RunBinaryTest, UsageErrorsAndUnknownCommandsExitWithTwo)
{
    ASSERT_TRUE(start());
    for (const QStringList& args :
         {QStringList{QStringLiteral("cmds"), QStringLiteral("nope")},
          QStringList{QStringLiteral("nope"), QStringLiteral("greet")}, QStringList{QStringLiteral("--bogus")},
          QStringList{QStringLiteral("cmds")},
          QStringList{QStringLiteral("--pane"), QStringLiteral("x"), QStringLiteral("cmds"), QStringLiteral("greet")},
          QStringList{QStringLiteral("-n")}}) {
        const Result r = run(args);
        EXPECT_EQ(r.status, 2) << qPrintable(args.join(QLatin1Char(' '))) << qPrintable(r.err);
        EXPECT_FALSE(r.err.isEmpty());
    }
}

TEST_F(RunBinaryTest, ReadsStdinOnlyForACommandThatTakesIt)
{
    ASSERT_TRUE(start());
    Result r = run({QStringLiteral("cmds"), QStringLiteral("read")}, "abc");
    EXPECT_EQ(r.out, QStringLiteral("abc"));
    // Several parts: control characters take six bytes each once written.
    QByteArray big;
    for (int i = 0; i < 100000; ++i)
        big += "line\x01\xc3\xa9\n";
    r = run({QStringLiteral("cmds"), QStringLiteral("read")}, big);
    EXPECT_EQ(r.status, 0);
    // Not EXPECT_EQ: gtest's diff of 800 KB would fill the memory.
    EXPECT_TRUE(r.out.toUtf8() == big) << r.out.size() << " of " << big.size() << " bytes";
    // -n passes none.
    r = run({QStringLiteral("-n"), QStringLiteral("cmds"), QStringLiteral("read")}, "abc");
    EXPECT_EQ(r.out, QStringLiteral("nil"));
    // A command without stdin does not wait for a pipe that stays open.
    r = run({QStringLiteral("cmds"), QStringLiteral("plain")}, "never read", true);
    EXPECT_EQ(r.status, 0);
    EXPECT_EQ(r.out, QStringLiteral("plain nil\n"));
}

TEST_F(RunBinaryTest, ChoosesThePaneAsCtlDoes)
{
    ASSERT_TRUE(start());
    // The pane goes to the terminal, which has none here: it names the one asked for.
    Result r = run({QStringLiteral("--pane"), QStringLiteral("5"), QStringLiteral("cmds"), QStringLiteral("where")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QStringLiteral("no pane 5"))) << qPrintable(r.err);
    QProcessEnvironment inPane = environment();
    inPane.insert(QStringLiteral("AFTERGLOW_PANE_ID"), QStringLiteral("6"));
    r = run({QStringLiteral("cmds"), QStringLiteral("where")}, {}, false, inPane);
    EXPECT_TRUE(r.err.contains(QStringLiteral("no pane 6"))) << qPrintable(r.err);
    r = run({QStringLiteral("--pane"), QStringLiteral("5"), QStringLiteral("cmds"), QStringLiteral("where")}, {}, false,
            inPane);
    EXPECT_TRUE(r.err.contains(QStringLiteral("no pane 5"))) << qPrintable(r.err);
    // A pane of an afterglow without a socket is an error, as in ctl.
    QProcessEnvironment orphan = inPane;
    orphan.remove(QStringLiteral("AFTERGLOW_SOCKET"));
    r = run({QStringLiteral("cmds"), QStringLiteral("where")}, {}, false, orphan);
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QStringLiteral("has no socket"))) << qPrintable(r.err);
}

TEST_F(RunBinaryTest, ASignalCancelsTheRunAndEndsTheClient)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandRunLimit": 1}})"));
    // The client ends by the signal, after the cancel: a shell loop of runs
    // stops at Ctrl+C, and the shell reports 130 or 143.
    for (const auto& [signal, status] : {std::pair{SIGINT, 130}, std::pair{SIGTERM, 143}}) {
        const Result r = run({QStringLiteral("cmds"), QStringLiteral("wait"), QStringLiteral("60000")}, {}, false, {},
                             [&, signal = signal](QProcess& process) {
                                 ASSERT_TRUE(pumpUntil([&] {
                                     return process.canReadLine();
                                 }));
                                 EXPECT_TRUE(signalIfRunning(process, signal));
                             });
        EXPECT_EQ(r.signal, signal);
        EXPECT_EQ(r.status, status);
        EXPECT_EQ(r.out, QStringLiteral("start\n"));
        // The run ended in the terminal too: with a limit of one, another
        // starts. The client sends its cancel without waiting for the
        // terminal, so the next pass waits until the run has ended there.
        ASSERT_TRUE(pumpUntil([&] {
            return run({QStringLiteral("cmds"), QStringLiteral("greet")}).status == 0;
        }));
    }
}

TEST_F(RunBinaryTest, AcknowledgesOutputPastTheWindow)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandOutputLimit": 65536}})"));
    const Result r = run({QStringLiteral("cmds"), QStringLiteral("flood"), QStringLiteral("20")});
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_EQ(r.out.size(), 20 * 1048576 + 5);
    EXPECT_TRUE(r.out.endsWith(QStringLiteral("done\n")));
}

TEST_F(RunBinaryTest, ASignalEndsAWaitForStdin)
{
    ASSERT_TRUE(start());
    // Stdin stays open with no end. Once a part of it has reached the
    // terminal, the client waits for more, and a signal must end that wait.
    // Less than the limit of 1 MiB: past it, the run would fail first.
    const Result r = run({QStringLiteral("cmds"), QStringLiteral("read")}, QByteArray(600 * 1024, 'x'), true, {},
                         [this](QProcess& process) {
                             ASSERT_TRUE(pumpUntil([this] {
                                 return m_commands->waitingInputBytes() > 0;
                             }));
                             EXPECT_TRUE(signalIfRunning(process, SIGTERM));
                         });
    EXPECT_EQ(r.signal, SIGTERM);
    EXPECT_EQ(r.status, 143);
    ASSERT_TRUE(pumpUntil([this] {
        return m_commands->waitingInputBytes() == 0;
    }));
}

TEST_F(RunBinaryTest, AClosedStdoutEndsTheRunAndTheClientBySigpipe)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandRunLimit": 1, "commandOutputLimit": 65536}})"));
    // head reads one byte, then closes the pipe that the client writes to.
    QProcess reader, process;
    reader.setStandardOutputFile(QProcess::nullDevice());
    process.setProcessEnvironment(environment());
    process.setStandardOutputProcess(&reader);
    // As a shell starts it: the test process may ignore SIGPIPE.
    process.setChildProcessModifier([] {
        ::signal(SIGPIPE, SIG_DFL);
    });
    start(process, {QStringLiteral("cmds"), QStringLiteral("flood"), QStringLiteral("20")});
    reader.start(QStringLiteral("head"), {QStringLiteral("-c"), QStringLiteral("1")});
    ASSERT_TRUE(process.waitForStarted());
    process.closeWriteChannel();
    ASSERT_TRUE(pumpUntil(
        [&] {
            return process.state() == QProcess::NotRunning;
        },
        15000));
    EXPECT_EQ(process.exitStatus(), QProcess::CrashExit);
    EXPECT_EQ(process.exitCode(), SIGPIPE);
    reader.waitForFinished();
    // The run ended in the terminal too: with a limit of one, another starts.
    ASSERT_TRUE(pumpUntil([&] {
        return run({QStringLiteral("cmds"), QStringLiteral("greet")}).status == 0;
    }));
}

TEST_F(RunBinaryTest, StdinOverTheLimitIsAUsageError)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandStdinLimit": 1}})"));
    Result r = run({QStringLiteral("cmds"), QStringLiteral("read")}, QByteArray(1025, 'x'));
    EXPECT_EQ(r.status, 2);
    EXPECT_TRUE(r.err.contains(QStringLiteral("Standard input is over 1 KiB (Scripts.commandStdinLimit)")))
        << qPrintable(r.err);
    EXPECT_TRUE(r.out.isEmpty()) << qPrintable(r.out);
    // Exactly the limit is taken whole.
    r = run({QStringLiteral("cmds"), QStringLiteral("read")}, QByteArray(1024, 'x'));
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_EQ(r.out, QString(1024, QLatin1Char('x')));
    EXPECT_EQ(m_commands->waitingInputs(), 0);
}

TEST_F(RunBinaryTest, AnInheritedIgnoredSigintStaysIgnored)
{
    ASSERT_TRUE(start());
    QProcess process;
    process.setProcessEnvironment(environment());
    process.setChildProcessModifier([] {
        ::signal(SIGINT, SIG_IGN);
    });
    start(process, {QStringLiteral("cmds"), QStringLiteral("wait"), QStringLiteral("60000")});
    ASSERT_TRUE(process.waitForStarted());
    ASSERT_GT(process.processId(), 0);
    process.closeWriteChannel();
    ASSERT_TRUE(pumpUntil([&] {
        return process.canReadLine();
    }));
    ASSERT_TRUE(signalIfRunning(process, SIGINT));
    EXPECT_FALSE(pumpUntil(
        [&] {
            return process.state() == QProcess::NotRunning;
        },
        500));
    // The SIGINT ended it when the test fails: then nothing gets the SIGTERM.
    signalIfRunning(process, SIGTERM);
    ASSERT_TRUE(pumpUntil([&] {
        return process.state() == QProcess::NotRunning;
    }));
    EXPECT_EQ(process.exitStatus(), QProcess::CrashExit);
    EXPECT_EQ(process.exitCode(), SIGTERM);
}

TEST_F(RunBinaryTest, ArgumentsOverOneRequestAreAUsageError)
{
    ASSERT_TRUE(start());
    // 100 arguments within their length, about 1.1 MiB of UTF-8 together:
    // over one request, and far below the kernel's limit on argv for exec.
    QStringList args{QStringLiteral("cmds"), QStringLiteral("greet")};
    for (int i = 0; i < 100; ++i)
        args << QString(4000, QChar(0x4e00));
    Result r = run(args);
    EXPECT_EQ(r.status, 2);
    EXPECT_TRUE(r.err.contains(QStringLiteral("make a request over 1 MiB"))) << qPrintable(r.err);
    // One argument more than the terminal takes.
    QStringList many{QStringLiteral("cmds"), QStringLiteral("greet")};
    for (int i = 0; i < 257; ++i)
        many << QStringLiteral("x");
    r = run(many);
    EXPECT_EQ(r.status, 2);
    EXPECT_TRUE(r.err.contains(QStringLiteral("256 arguments"))) << qPrintable(r.err);
}

TEST_F(RunBinaryTest, SaysWhenCommandsAreOff)
{
    ASSERT_TRUE(start(R"({"Scripts": {"enabled": false}})"));
    const Result r = run({QStringLiteral("cmds"), QStringLiteral("greet")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QStringLiteral("Scripts.enabled is off"))) << qPrintable(r.err);
}

TEST_F(RunBinaryTest, AfterglowRunRunsAglowRun)
{
    ASSERT_TRUE(start(R"({"Scripts": {"commandRunLimit": 1}})"));
    m_throughAfterglow = true;
    // The status, the output and the arguments pass through the exec.
    Result r = run({QStringLiteral("cmds"), QStringLiteral("greet"), QStringLiteral("you"), QStringLiteral("7")});
    EXPECT_EQ(r.status, 7);
    EXPECT_EQ(r.out, QStringLiteral("hello you\n"));
    EXPECT_EQ(r.err, QStringLiteral("note\n"));
    r = run({QStringLiteral("cmds"), QStringLiteral("read")}, "abc");
    EXPECT_EQ(r.out, QStringLiteral("abc"));
    // Usage and messages name afterglow run, the command that ran aglow.
    r = run({QStringLiteral("--help")});
    EXPECT_EQ(r.status, 0);
    EXPECT_TRUE(r.out.startsWith(QStringLiteral("Usage: afterglow run "))) << qPrintable(r.out);
    r = run({QStringLiteral("nope"), QStringLiteral("greet")});
    EXPECT_EQ(r.status, 2);
    EXPECT_TRUE(
        r.err.startsWith(QStringLiteral("afterglow run: no script nope with commands (afterglow run lists them)")))
        << qPrintable(r.err);
    r = run({QStringLiteral("--complete")});
    EXPECT_EQ(r.out, QStringLiteral("cmds\n"));
    // The exec keeps the process: a signal reaches aglow, which cancels the run and ends by it.
    r = run({QStringLiteral("cmds"), QStringLiteral("wait"), QStringLiteral("60000")}, {}, false, {},
            [&](QProcess& process) {
                ASSERT_TRUE(pumpUntil([&] {
                    return process.canReadLine();
                }));
                // The process runs aglow itself, not a client inside afterglow.
                EXPECT_EQ(QFileInfo(QStringLiteral("/proc/%1/exe").arg(process.processId())).canonicalFilePath(),
                          QFileInfo(aglow()).canonicalFilePath());
                EXPECT_TRUE(signalIfRunning(process, SIGINT));
            });
    EXPECT_EQ(r.signal, SIGINT);
    EXPECT_EQ(r.status, 130);
    ASSERT_TRUE(pumpUntil([&] {
        return run({QStringLiteral("cmds"), QStringLiteral("greet")}).status == 0;
    }));
}

TEST_F(RunBinaryTest, AfterglowRunSaysWhenItCannotRunAglow)
{
    // An afterglow alone in a directory: a hard link beside the build's, or
    // a copy on another file system. It runs the aglow beside it, never one
    // on PATH, and ends before it looks for a socket.
    const QFileInfo binary(QStringLiteral(AFTERGLOW_BINARY));
    // In the build directory, not under /tmp: a hard link needs the same
    // file system. A ctest timeout kills a test before its directory goes:
    // the name holds the pid of the test, and a later run removes the
    // directories of tests that are gone.
    const QString prefix = QStringLiteral("afterglow-exec-test-");
    QDir build(binary.absolutePath());
    for (const QString& name : build.entryList({prefix + QLatin1Char('*')}, QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool number = false;
        const qint64 pid = name.mid(prefix.size()).section(QLatin1Char('-'), 0, 0).toLongLong(&number);
        const bool owned = number && pid > 0 && pid <= std::numeric_limits<pid_t>::max()
            && (::kill(pid_t(pid), 0) == 0 || errno == EPERM);
        if (!owned)
            QDir(build.filePath(name)).removeRecursively();
    }
    QTemporaryDir lone(
        build.filePath(prefix + QString::number(QCoreApplication::applicationPid()) + QStringLiteral("-XXXXXX")));
    ASSERT_TRUE(lone.isValid());
    m_afterglow = lone.filePath(QStringLiteral("afterglow"));
    if (::link(QFile::encodeName(binary.filePath()).constData(), QFile::encodeName(m_afterglow).constData()) != 0) {
        ASSERT_TRUE(QFile::copy(binary.filePath(), m_afterglow));
    }
    m_throughAfterglow = true;
    // The path in the message: beside afterglow's own executable, links resolved.
    const QString missing = QFileInfo(lone.path()).canonicalFilePath() + QStringLiteral("/aglow");
    Result r = run({QStringLiteral("cmds"), QStringLiteral("greet")});
    EXPECT_EQ(r.status, 127);
    EXPECT_TRUE(r.err.startsWith(QStringLiteral("afterglow run: cannot run %1: ").arg(missing))) << qPrintable(r.err);
    EXPECT_TRUE(r.out.isEmpty()) << qPrintable(r.out);
    // An aglow that is there and cannot run, as it has no execute permission.
    QFile file(lone.filePath(QStringLiteral("aglow")));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("#!/bin/sh\nexit 0\n");
    file.close();
    ASSERT_TRUE(file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    r = run({QStringLiteral("cmds"), QStringLiteral("greet")});
    EXPECT_EQ(r.status, 126);
    EXPECT_TRUE(r.err.startsWith(QStringLiteral("afterglow run: cannot run %1: ").arg(missing))) << qPrintable(r.err);
}

TEST_F(RunBinaryTest, FindsTheSocketOfTheDisplayWithoutAfterglowSocket)
{
    // The main socket of a display, where the terminal listens, in the
    // test's runtime directory: never the user's.
    Saved waylandDisplay("WAYLAND_DISPLAY");
    qputenv("WAYLAND_DISPLAY", "agtest-1");
    const QFileInfo shared(InstanceSocket::sharedPath());
    ASSERT_EQ(shared.path(), m_runtime);
    m_socketName = shared.fileName();
    ASSERT_TRUE(start());
    QProcessEnvironment display = environment();
    display.remove(QStringLiteral("AFTERGLOW_SOCKET"));
    display.insert(QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("agtest-1"));
    Result r = run({QStringLiteral("cmds"), QStringLiteral("greet"), QStringLiteral("you")}, {}, false, display);
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_EQ(r.out, QStringLiteral("hello you\n"));
    // Wayland reads a relative display in XDG_RUNTIME_DIR: both spellings name one socket.
    display.insert(QStringLiteral("WAYLAND_DISPLAY"), m_runtime + QStringLiteral("/agtest-1"));
    r = run({QStringLiteral("cmds"), QStringLiteral("greet"), QStringLiteral("you")}, {}, false, display);
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    // Another display has no afterglow.
    display.insert(QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("agtest-2"));
    r = run({QStringLiteral("cmds"), QStringLiteral("greet")}, {}, false, display);
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QStringLiteral("no running Afterglow on this display"))) << qPrintable(r.err);
    // $AFTERGLOW_SOCKET comes first, whatever the display.
    QProcessEnvironment own = display;
    own.insert(QStringLiteral("AFTERGLOW_SOCKET"), socketPath());
    r = run({QStringLiteral("cmds"), QStringLiteral("greet"), QStringLiteral("you")}, {}, false, own);
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_EQ(r.out, QStringLiteral("hello you\n"));
    // Without a runtime directory there is no display socket. Qt then makes
    // runtime-USER in TMPDIR: the test's own folder, which goes with it.
    display.remove(QStringLiteral("XDG_RUNTIME_DIR"));
    display.insert(QStringLiteral("TMPDIR"), m_runtime);
    r = run({QStringLiteral("cmds"), QStringLiteral("greet")}, {}, false, display);
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QStringLiteral("XDG_RUNTIME_DIR is not set"))) << qPrintable(r.err);
}

// A build without aglow: afterglow run says so, with the status of a
// command that is not there.
TEST(AfterglowRunWithoutAglowTest, SaysThatTheBuildHasNoAglow)
{
#ifdef AFTERGLOW_AGLOW
    GTEST_SKIP() << "this build has aglow";
#else
    // A socket that no afterglow listens on, should it look for one.
    QTemporaryDir runtime;
    ASSERT_TRUE(runtime.isValid());
    QProcessEnvironment env = isolatedEnvironment(runtime.path());
    env.insert(QStringLiteral("AFTERGLOW_SOCKET"), runtime.filePath(QStringLiteral("none.sock")));
    QProcess process;
    process.setProcessEnvironment(env);
    process.start(QStringLiteral(AFTERGLOW_BINARY),
                  {QStringLiteral("run"), QStringLiteral("cmds"), QStringLiteral("greet")});
    ASSERT_TRUE(process.waitForFinished(15000));
    EXPECT_EQ(process.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(process.exitCode(), 127);
    const QString err = QString::fromUtf8(process.readAllStandardError());
    EXPECT_TRUE(err.startsWith(QStringLiteral("afterglow run: this build of Afterglow has no aglow")))
        << qPrintable(err);
#endif
}

/// What a program of this build did in isolate().
struct Isolated
{
    int status = -1; ///< -1 when it did not exit by itself
    QString out;
    QString err;
};

/// Runs @p program with @p args and @p input on stdin, in an environment
/// that reaches no Afterglow: a runtime directory of its own, a socket there
/// where nothing listens, no pane and no display.
Isolated isolate(const QString& program, const QStringList& args, const QByteArray& input = {})
{
    // Under /tmp: TMPDIR can be too long for a socket path.
    QTemporaryDir runtime(QStringLiteral("/tmp/afterglow-ctl-XXXXXX"));
    if (!runtime.isValid()) {
        ADD_FAILURE() << "no runtime directory";
        return {};
    }
    QProcessEnvironment env = isolatedEnvironment(runtime.path());
    env.insert(QStringLiteral("AFTERGLOW_SOCKET"), runtime.filePath(QStringLiteral("none.sock")));
    QProcess process;
    process.setProcessEnvironment(env);
    process.start(program, args);
    if (!process.waitForStarted()) {
        ADD_FAILURE() << "cannot start " << qPrintable(program);
        return {};
    }
    process.write(input);
    process.closeWriteChannel();
    if (!process.waitForFinished(15000)) {
        process.kill();
        process.waitForFinished();
        ADD_FAILURE() << qPrintable(args.join(QLatin1Char(' '))) << " did not end";
        return {};
    }
    return {process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1,
            QString::fromUtf8(process.readAllStandardOutput()), QString::fromUtf8(process.readAllStandardError())};
}

// Usage errors and refused input end with status 2 before a connection: no
// message says that no Afterglow listens.
TEST(CtlBinaryTest, UsageErrorsExitWithTwoBeforeAnyConnection)
{
    const QString ctl = QStringLiteral("ctl");
    for (const auto& [args, message] :
         {std::pair{QStringList{ctl, QStringLiteral("focus"), QStringLiteral("--pane"), QStringLiteral("0")},
                    QStringLiteral("--pane takes a pane ID from 1")},
          std::pair{QStringList{ctl, QStringLiteral("focus"), QStringLiteral("--pane")},
                    QStringLiteral("--pane needs a pane ID")},
          std::pair{QStringList{ctl, QStringLiteral("split"), QStringLiteral("--left"), QStringLiteral("--right")},
                    QStringLiteral("split takes one direction")},
          std::pair{QStringList{ctl, QStringLiteral("new-tab"), QStringLiteral("--cwd")},
                    QStringLiteral("--cwd needs a value")},
          std::pair{QStringList{ctl, QStringLiteral("move-pane"), QStringLiteral("+3"), QStringLiteral("right")},
                    QStringLiteral("move-pane needs TARGET and PLACEMENT")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-n")},
                    QStringLiteral("overlay needs a command after --")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("--capture"), QStringLiteral("stderr"),
                                QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral("capture must be stdout, file or none")},
          // A popup's options, by the rules of afterglow.overlay.
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-w"), QStringLiteral("0"),
                                QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral(
                        "width must be a number of cells from 1 to 10000, or a percentage from \"1%\" to \"100%\"")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-w"), QStringLiteral("+40"),
                                QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral(
                        "width must be a number of cells from 1 to 10000, or a percentage from \"1%\" to \"100%\"")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-h"), QStringLiteral("150%"),
                                QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral(
                        "height must be a number of cells from 1 to 10000, or a percentage from \"1%\" to \"100%\"")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("--position"), QStringLiteral("middle"),
                                QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral("position must be center, top, bottom, left, right, top-left, top-right, "
                                   "bottom-left or bottom-right")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-w"), QStringLiteral("--"),
                                QStringLiteral("fzf")},
                    QStringLiteral("-w needs a value")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-w"), QStringLiteral("10"),
                                QStringLiteral("--width"), QStringLiteral("20"), QStringLiteral("--"),
                                QStringLiteral("fzf")},
                    QStringLiteral("-w and --width exclude each other")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-w"), QStringLiteral("10"),
                                QStringLiteral("-w"), QStringLiteral("20"), QStringLiteral("--"),
                                QStringLiteral("fzf")},
                    QStringLiteral("-w is given more than once")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("--border"),
                                QStringLiteral("--no-border"), QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral("--border and --no-border exclude each other")},
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-W"), QStringLiteral("5"),
                                QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral("unknown option -W")},
          // The word after -w is its value, a flag or not.
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-w"), QStringLiteral("--no-border"),
                                QStringLiteral("60"), QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral("unexpected argument 60")},
          // A leading zero, as a percentage refuses one.
          std::pair{QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-w"), QStringLiteral("060"),
                                QStringLiteral("--"), QStringLiteral("fzf")},
                    QStringLiteral(
                        "width must be a number of cells from 1 to 10000, or a percentage from \"1%\" to \"100%\"")},
          std::pair{QStringList{ctl, QStringLiteral("screenshot"), QStringLiteral("--tab"), QStringLiteral("--window"),
                                QStringLiteral("shot.png")},
                    QStringLiteral("screenshot takes --tab or --window, not both")},
          std::pair{QStringList{ctl, QStringLiteral("screenshot")},
                    QStringLiteral("screenshot takes FILE (- for standard output)")},
          std::pair{QStringList{ctl, QStringLiteral("screenshot"), QStringLiteral("a.png"), QStringLiteral("b.png")},
                    QStringLiteral("unexpected argument b.png")},
          std::pair{QStringList{ctl, QStringLiteral("screenshot"), QStringLiteral("--"), QStringLiteral("--a.png")},
                    QStringLiteral("unexpected argument --a.png")},
          std::pair{QStringList{ctl, QStringLiteral("screenshot"), QStringLiteral("--full"), QStringLiteral("a.png")},
                    QStringLiteral("unknown option --full")},
          // The rules of afterglow.overlay, in the words of a usage error.
          std::pair{
              QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("--title"), QStringLiteral("a\tb"),
                          QStringLiteral("--"), QStringLiteral("fzf")},
              QStringLiteral("the overlay title has a control character, a line break or a bidirectional control")},
          // The session comes before the command, with a name.
          std::pair{QStringList{ctl, QStringLiteral("--session")},
                    QStringLiteral("--session needs the name of a session")},
          std::pair{QStringList{ctl, QStringLiteral("--session"), QStringLiteral("--pane"), QStringLiteral("3"),
                                QStringLiteral("ls")},
                    QStringLiteral("--session needs the name of a session")},
          std::pair{QStringList{ctl, QStringLiteral("--session"), QStringLiteral("work")},
                    QStringLiteral("no command after --session work")},
          std::pair{
              QStringList{ctl, QStringLiteral("--session"), QStringLiteral("bad name"), QStringLiteral("ls")},
              QStringLiteral(
                  "--session takes the name of a session: 1 to 64 ASCII letters, digits, '_' or '-', with a letter, a "
                  "digit or '_' first")},
          std::pair{QStringList{ctl, QStringLiteral("--session"), QStringLiteral("a"), QStringLiteral("--session"),
                                QStringLiteral("b"), QStringLiteral("ls")},
                    QStringLiteral("--session is given more than once")},
          std::pair{QStringList{ctl, QStringLiteral("open-project"), QStringLiteral("x"),
                                QStringLiteral("--into-session"), QStringLiteral("--no-session")},
                    QStringLiteral("open-project takes --into-session or --no-session, not both")},
          // The session of open-project is --into-session: --session goes
          // before the command.
          std::pair{QStringList{ctl, QStringLiteral("open-project"), QStringLiteral("x"), QStringLiteral("--session")},
                    QStringLiteral("unknown option --session")}}) {
        const Isolated r = isolate(QStringLiteral(AFTERGLOW_BINARY), args);
        EXPECT_EQ(r.status, 2) << qPrintable(args.join(QLatin1Char(' '))) << qPrintable(r.err);
        EXPECT_TRUE(r.err.startsWith(QStringLiteral("afterglow ctl: %1\n\nUsage: afterglow ctl ").arg(message)))
            << qPrintable(r.err);
        EXPECT_TRUE(r.out.isEmpty()) << qPrintable(r.out);
    }
    // Standard input is read before the pane is looked up.
    const Isolated r = isolate(QStringLiteral(AFTERGLOW_BINARY),
                               {ctl, QStringLiteral("send-text"), QStringLiteral("--stdin")}, "abc\xff");
    EXPECT_EQ(r.status, 2) << qPrintable(r.err);
    EXPECT_EQ(r.err, QStringLiteral("afterglow ctl: standard input is not UTF-8 text\n"));
    // So is the list of overlay, with the limit of an overlay.
    const QStringList overlay{ctl, QStringLiteral("overlay"), QStringLiteral("--"), QStringLiteral("fzf")};
    const Isolated bad = isolate(QStringLiteral(AFTERGLOW_BINARY), overlay, "abc\xff");
    EXPECT_EQ(bad.status, 2) << qPrintable(bad.err);
    EXPECT_EQ(bad.err, QStringLiteral("afterglow ctl: standard input is not UTF-8 text\n"));
    const Isolated big = isolate(QStringLiteral(AFTERGLOW_BINARY), overlay, QByteArray(4 * 1024 * 1024 + 1, 'x'));
    EXPECT_EQ(big.status, 2) << qPrintable(big.err);
    EXPECT_EQ(big.err, QStringLiteral("afterglow ctl: standard input over 4 MiB, the most that an overlay takes\n"));
}

TEST(CtlBinaryTest, ARepeatedFlagOrAChannelPastTheLastIsAUsageError)
{
    const QString ctl = QStringLiteral("ctl");
    for (const auto& [args, message] :
         {std::pair{QStringList{ctl, QStringLiteral("ls"), QStringLiteral("--json"), QStringLiteral("--json")},
                    QStringLiteral("--json is given more than once")},
          std::pair{QStringList{ctl, QStringLiteral("signal"), QStringLiteral("8"), QStringLiteral("1")},
                    QStringLiteral("signal channels are 0 to 7")},
          std::pair{QStringList{ctl, QStringLiteral("signal"), QStringLiteral("+1"), QStringLiteral("1")},
                    QStringLiteral("signal needs a channel and a number")},
          std::pair{QStringList{ctl, QStringLiteral("signal"), QStringLiteral("4294967296"), QStringLiteral("1")},
                    QStringLiteral("signal needs a channel and a number")}}) {
        const Isolated r = isolate(QStringLiteral(AFTERGLOW_BINARY), args);
        EXPECT_EQ(r.status, 2) << qPrintable(args.join(QLatin1Char(' '))) << qPrintable(r.err);
        EXPECT_TRUE(r.err.startsWith(QStringLiteral("afterglow ctl: %1\n").arg(message))) << qPrintable(r.err);
    }
}

/// The words of `afterglow ctl LINE`, split at each space.
QStringList ctlWords(const char* line)
{
    return QStringList{QStringLiteral("ctl")} + QString::fromUtf8(line).split(QLatin1Char(' '));
}

/// Each command line of @p cases is a usage error before any connection:
/// status 2, its message then the usage on standard error, and nothing on
/// standard output.
void expectUsageErrors(std::initializer_list<std::pair<const char*, QString>> cases)
{
    for (const auto& [line, message] : cases) {
        const Isolated r = isolate(QStringLiteral(AFTERGLOW_BINARY), ctlWords(line));
        EXPECT_EQ(r.status, 2) << line << ": " << qPrintable(r.err);
        EXPECT_TRUE(r.err.startsWith(QStringLiteral("afterglow ctl: %1\n\nUsage: afterglow ctl").arg(message)))
            << line << ": " << qPrintable(r.err);
        EXPECT_TRUE(r.out.isEmpty()) << line << ": " << qPrintable(r.out);
    }
}

// The commands of kitten @ that ctl has: their usage errors come before any
// connection.
TEST(CtlBinaryTest, NavigationCommandsCheckTheirArguments)
{
    expectUsageErrors({
        {"focus --direction", QStringLiteral("--direction needs a value")},
        {"focus --direction sideways", QStringLiteral("--direction is left, right, up or down")},
        {"resize", QStringLiteral("resize needs --direction left, right, up or down")},
        {"resize --direction up --cells 0", QStringLiteral("--cells takes a number from 1 to 10000")},
        {"resize --direction up --cells 10001", QStringLiteral("--cells takes a number from 1 to 10000")},
        {"send-key", QStringLiteral("send-key needs a key")},
        {"send-key ctrl+c hyper+x", QStringLiteral("no key is named 'hyper+x'")},
        {"scroll", QStringLiteral("scroll takes one of LINES, --pages N, --prompt N, --top and --bottom")},
        {"scroll 3 --top", QStringLiteral("scroll takes one of LINES, --pages N, --prompt N, --top and --bottom")},
        {"scroll --pages x", QStringLiteral("a count is a whole number from -1000000000 to 1000000000, not x")},
        {"scroll 1000000001",
         QStringLiteral("a count is a whole number from -1000000000 to 1000000000, not 1000000001")},
        {"scroll 1 2", QStringLiteral("unexpected argument 2")},
        {"move-tab", QStringLiteral("move-tab needs a tab INDEX of 0 or more")},
        {"move-tab -1", QStringLiteral("move-tab needs a tab INDEX of 0 or more")},
        {"move-tab 1 2", QStringLiteral("unexpected argument 2")},
    });
    // One key past the most that a call takes.
    std::string keys = "send-key";
    for (std::size_t i = 0; i <= AfterglowVt::MaxKeysAtOnce; ++i)
        keys += " a";
    expectUsageErrors(
        {{keys.c_str(), QStringLiteral("send-key sends at most %1 keys at once").arg(AfterglowVt::MaxKeysAtOnce)}});
}

// The options of get-text and of a launch, as kitten @ get-text and launch
// have them: their usage errors come before any connection.
TEST(CtlBinaryTest, TextAndLaunchOptionsCheckTheirArguments)
{
    const QString scopes = Afterglow::Control::TextScopeNames;
    expectUsageErrors({
        {"get-text --screen --first-output-on-screen", QStringLiteral("get-text takes one scope")},
        {"split --left --up", QStringLiteral("split takes one direction")},
        {"split --env =x", QStringLiteral("--env takes NAME=VALUE, or NAME to remove it")},
        {"split --var x", QStringLiteral("--var takes NAME=VALUE, with a name of 1 to 128 bytes")},
        {"new-tab --stdin-ansi", QStringLiteral("--stdin-ansi needs --stdin-text")},
        {"new-tab --stdin-text all -- cat", QStringLiteral("--stdin-text takes %1, not all").arg(scopes)},
        {"overlay --stdin-text all -- cat", QStringLiteral("--stdin-text takes %1, not all").arg(scopes)},
        // The shell would run the pane's text as its commands.
        {"split --stdin-text screen",
         QStringLiteral("--stdin-text needs a command after --: the shell would run the text")},
        {"new-tab --stdin-text screen",
         QStringLiteral("--stdin-text needs a command after --: the shell would run the text")},
        {"new-window --stdin-text screen", QStringLiteral("unknown option --stdin-text")},
        {"new-window --no-focus", QStringLiteral("unknown option --no-focus")},
        {"overlay -n --stdin-text screen -- cat", QStringLiteral("--stdin-text and -n exclude each other")},
    });
}

// The commands of kitten @ for colors, fonts, the window and the program:
// their usage errors come before any connection.
TEST(CtlBinaryTest, WindowAndProgramCommandsCheckTheirArguments)
{
    expectUsageErrors({
        {"set-colors", QStringLiteral("set-colors needs NAME=COLOR, a theme or --reset")},
        {"set-colors color1=nope", QStringLiteral("nope is no color")},
        {"set-colors colour1=#fff", QStringLiteral("no color is named colour1")},
        {"set-colors a b", QStringLiteral("set-colors takes one theme")},
        {"set-colors --all --pane 3 --reset", QStringLiteral("set-colors --all takes no --pane")},
        {"set-font-size big", QStringLiteral("set-font-size takes a size in points, or +N or -N")},
        {"set-opacity 1.5", QStringLiteral("set-opacity takes a number from 0 to 1")},
        {"set-opacity -0.1", QStringLiteral("set-opacity takes a number from 0 to 1")},
        {"set-user-var", QStringLiteral("set-user-var needs NAME=VALUE")},
        {"set-user-var x", QStringLiteral("set-user-var takes NAME=VALUE, with a name of 1 to 128 bytes")},
        {"set-user-var =v", QStringLiteral("set-user-var takes NAME=VALUE, with a name of 1 to 128 bytes")},
        {"signal-program SIGNOPE",
         QStringLiteral("signal-program takes a signal: a name such as INT or TERM, or a number")},
        {"signal-program 0", QStringLiteral("signal-program takes a signal: a name such as INT or TERM, or a number")},
        {"window", QStringLiteral("window needs --fullscreen, --maximized, --normal or --size")},
        {"window --normal --maximized", QStringLiteral("window takes one of --fullscreen, --maximized and --normal")},
        {"window --size 80", QStringLiteral("--size takes COLSxROWS, each from 1 to 10000")},
        {"window --size 0x24", QStringLiteral("--size takes COLSxROWS, each from 1 to 10000")},
        {"window --size 10001x24", QStringLiteral("--size takes COLSxROWS, each from 1 to 10000")},
    });
    // A name of one byte past the most.
    const std::string longName = "set-user-var " + std::string(Afterglow::Control::MaxUserVarName + 1, 'n') + "=v";
    expectUsageErrors(
        {{longName.c_str(), QStringLiteral("set-user-var takes NAME=VALUE, with a name of 1 to 128 bytes")}});
}

// With standard input closed, Qt's first descriptor would be number 0, and a
// read of standard input would wait on it for ever.
TEST(CtlBinaryTest, AClosedStandardInputReadsAsEmpty)
{
    QTemporaryDir runtime(QStringLiteral("/tmp/afterglow-ctl-XXXXXX"));
    ASSERT_TRUE(runtime.isValid());
    QProcessEnvironment env = isolatedEnvironment(runtime.path());
    env.insert(QStringLiteral("AFTERGLOW_SOCKET"), runtime.filePath(QStringLiteral("none.sock")));
    QProcess process;
    process.setProcessEnvironment(env);
    process.setChildProcessModifier([] {
        ::close(STDIN_FILENO);
    });
    process.start(QStringLiteral(AFTERGLOW_BINARY),
                  {QStringLiteral("ctl"), QStringLiteral("send-text"), QStringLiteral("--stdin")});
    ASSERT_TRUE(process.waitForStarted());
    const bool ended = process.waitForFinished(10000);
    if (!ended) {
        process.kill();
        process.waitForFinished();
    }
    ASSERT_TRUE(ended) << "afterglow ctl waited on a closed standard input";
    // Empty text, then no afterglow at the test's socket.
    EXPECT_EQ(process.exitCode(), 1) << qPrintable(QString::fromUtf8(process.readAllStandardError()));
}

// A current directory that was removed has no path: a relative directory
// cannot be made absolute, and ctl says so before it connects.
TEST(CtlBinaryTest, ARelativeDirectoryNeedsACurrentDirectory)
{
    QTemporaryDir parent;
    ASSERT_TRUE(parent.isValid());
    const QString script =
        QStringLiteral("cd \"$1\" && mkdir gone && cd gone && rmdir ../gone && shift && exec \"$@\"");
    const QString ctl = QStringLiteral("ctl");
    for (const QStringList& command :
         {QStringList{ctl, QStringLiteral("new-tab"), QStringLiteral("--cwd"), QStringLiteral("sub")},
          QStringList{ctl, QStringLiteral("new-window"), QStringLiteral("--cwd"), QStringLiteral(".")},
          QStringList{ctl, QStringLiteral("open-directory"), QStringLiteral("sub")},
          // The overlay's default directory is the current one.
          QStringList{ctl, QStringLiteral("overlay"), QStringLiteral("-n"), QStringLiteral("--"),
                      QStringLiteral("true")}}) {
        const Isolated r = isolate(QStringLiteral("/bin/sh"),
                                   QStringList{QStringLiteral("-c"), script, QStringLiteral("sh"), parent.path(),
                                               QStringLiteral(AFTERGLOW_BINARY)}
                                       + command);
        EXPECT_EQ(r.status, 1) << qPrintable(command.join(QLatin1Char(' '))) << qPrintable(r.err);
        EXPECT_EQ(r.err,
                  QStringLiteral("afterglow ctl: the current directory was removed, so give an absolute directory\n"))
            << qPrintable(command.join(QLatin1Char(' ')));
    }
    // An absolute directory needs none: ctl goes on to the socket, where nothing listens.
    const Isolated absolute =
        isolate(QStringLiteral("/bin/sh"),
                {QStringLiteral("-c"), script, QStringLiteral("sh"), parent.path(), QStringLiteral(AFTERGLOW_BINARY),
                 ctl, QStringLiteral("new-window"), QStringLiteral("--cwd"), QStringLiteral("/")});
    EXPECT_FALSE(absolute.err.contains(QLatin1String("current directory"))) << qPrintable(absolute.err);
    EXPECT_EQ(absolute.status, 1) << qPrintable(absolute.err);
    EXPECT_TRUE(absolute.err.startsWith(QStringLiteral("afterglow ctl: no Afterglow at $AFTERGLOW_SOCKET (")))
        << qPrintable(absolute.err);
}

TEST(CtlBinaryTest, SaysThatNoAfterglowListens)
{
    // A valid command line connects, also with a pane given, and finds nobody.
    const QString ctl = QStringLiteral("ctl");
    for (const QStringList& args :
         {QStringList{ctl, QStringLiteral("focus"), QStringLiteral("--pane"), QStringLiteral("3")},
          QStringList{ctl, QStringLiteral("ls")}}) {
        const Isolated r = isolate(QStringLiteral(AFTERGLOW_BINARY), args);
        EXPECT_EQ(r.status, 1) << qPrintable(args.join(QLatin1Char(' ')));
        EXPECT_TRUE(r.err.startsWith(QStringLiteral("afterglow ctl: no Afterglow at $AFTERGLOW_SOCKET (")))
            << qPrintable(r.err);
    }
}

/// What `afterglow ctl` did against a control target of the test's own,
/// which answers each call with @p reply and the call's id, and the calls
/// it got. Afterglow's overlay needs a window: the client needs only the
/// reply. @p input goes to standard input, else @p inputFd is it.
/// @p started gets ctl's process ID once it runs. @p command is the ctl
/// command that @p args follow. @p outputFd, if given, is standard output.
/// @p environment: NAME=VALUE pairs over the isolated environment.
struct AgainstTarget
{
    Isolated outcome;
    QList<QJsonObject> calls;
    /// The longest request line, '\n' included, as ctl wrote it.
    qsizetype longestLine = 0;
};

/// The answer of the target to each call.
using Responder = std::function<QJsonObject(const QJsonObject& call)>;

AgainstTarget ctlAgainst(const Responder& respond, const QStringList& args, const QByteArray& input = {},
                         int inputFd = -1, const std::function<void(qint64)>& started = {},
                         const QString& command = QStringLiteral("overlay"), int outputFd = -1,
                         const QStringList& environment = {})
{
    AgainstTarget done;
    // Under /tmp: TMPDIR can be too long for a socket path.
    QTemporaryDir runtime(QStringLiteral("/tmp/afterglow-ctl-XXXXXX"));
    if (!runtime.isValid()) {
        ADD_FAILURE() << "no runtime directory";
        return done;
    }
    QLocalServer server;
    const QString path = runtime.filePath(QStringLiteral("control.sock"));
    if (!server.listen(path)) {
        ADD_FAILURE() << "cannot listen on " << qPrintable(path);
        return done;
    }
    QObject::connect(&server, &QLocalServer::newConnection, &server, [&server, &done, respond] {
        QLocalSocket* peer = server.nextPendingConnection();
        QObject::connect(peer, &QLocalSocket::readyRead, peer, [peer, &done, respond] {
            while (peer->canReadLine()) {
                const QByteArray line = peer->readLine();
                done.longestLine = std::max(done.longestLine, line.size());
                const QJsonObject call = QJsonDocument::fromJson(line).object();
                done.calls.append(call);
                QJsonObject answer = respond(call);
                answer.insert(QStringLiteral("id"), call.value(QStringLiteral("id")));
                peer->write(QJsonDocument(answer).toJson(QJsonDocument::Compact) + '\n');
            }
        });
    });
    QProcessEnvironment env = isolatedEnvironment(runtime.path());
    env.insert(QStringLiteral("AFTERGLOW_SOCKET"), path);
    for (const QString& pair : environment)
        env.insert(pair.section(QLatin1Char('='), 0, 0), pair.section(QLatin1Char('='), 1));
    QProcess process;
    process.setProcessEnvironment(env);
    process.setWorkingDirectory(runtime.path());
    // In the child, over the pipe that QProcess made: only dup2 runs there.
    process.setChildProcessModifier([inputFd, outputFd] {
        if (inputFd >= 0)
            ::dup2(inputFd, STDIN_FILENO);
        if (outputFd >= 0)
            ::dup2(outputFd, STDOUT_FILENO);
    });
    process.start(QStringLiteral(AFTERGLOW_BINARY), QStringList{QStringLiteral("ctl"), command} + args);
    if (!process.waitForStarted()) {
        ADD_FAILURE() << "cannot start afterglow ctl";
        return done;
    }
    if (started)
        started(process.processId());
    process.write(input);
    process.closeWriteChannel();
    // The target answers on this thread.
    if (!pumpUntil(
            [&process] {
                return process.state() == QProcess::NotRunning;
            },
            15000)) {
        process.kill();
        process.waitForFinished();
        ADD_FAILURE() << qPrintable(args.join(QLatin1Char(' '))) << " did not end";
        return done;
    }
    done.outcome = {process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1,
                    QString::fromUtf8(process.readAllStandardOutput()),
                    QString::fromUtf8(process.readAllStandardError())};
    return done;
}

/// The same answer to every call.
AgainstTarget ctlAgainst(const QJsonObject& reply, const QStringList& args, const QByteArray& input = {},
                         int inputFd = -1, const std::function<void(qint64)>& started = {},
                         const QString& command = QStringLiteral("overlay"), int outputFd = -1,
                         const QStringList& environment = {})
{
    return ctlAgainst(Responder([reply](const QJsonObject&) {
                          return reply;
                      }),
                      args, input, inputFd, started, command, outputFd, environment);
}

/// The last call that the target got, empty when it got none.
QJsonObject lastCall(const AgainstTarget& r)
{
    return r.calls.isEmpty() ? QJsonObject() : r.calls.last();
}

QJsonArray lastArgs(const AgainstTarget& r)
{
    return lastCall(r).value(QStringLiteral("args")).toArray();
}

/// The names of the calls that the target got, in order.
QStringList callNames(const AgainstTarget& r)
{
    QStringList names;
    for (const QJsonObject& call : r.calls)
        names << call.value(QStringLiteral("fn")).toString();
    return names;
}

QJsonObject overlayResult(const QJsonObject& result)
{
    return {{QStringLiteral("type"), QStringLiteral("reply")}, {QStringLiteral("result"), result}};
}

/// The options object of the overlay call that @p calls hold, the last
/// call, after the parts of its standard input.
QJsonObject overlayOptions(const QList<QJsonObject>& calls)
{
    if (calls.isEmpty() || calls.last().value(QStringLiteral("fn")).toString() != QLatin1String("overlay")) {
        ADD_FAILURE() << calls.size() << " calls, the last not overlay";
        return {};
    }
    return calls.last().value(QStringLiteral("args")).toArray().at(2).toObject();
}

/// The parts of standard input that came before the overlay call, joined:
/// nothing when the call names none.
std::optional<QString> overlayInput(const QList<QJsonObject>& calls)
{
    const QJsonObject options = overlayOptions(calls);
    if (!options.contains(QStringLiteral("input")))
        return std::nullopt;
    const QString name = options.value(QStringLiteral("input")).toString();
    QString input;
    bool ended = false;
    for (const QJsonObject& call : calls) {
        if (call.value(QStringLiteral("fn")).toString() != QLatin1String("overlayInput"))
            continue;
        const QJsonArray args = call.value(QStringLiteral("args")).toArray();
        EXPECT_EQ(args.at(0).toString(), name);
        EXPECT_FALSE(ended) << "a part after the end";
        input += args.at(1).toString();
        ended = args.at(2).toBool();
    }
    EXPECT_TRUE(ended);
    return input;
}

/// Whether process @p pid waits in poll(2), as /proc says: the call that
/// follows a read that found no data. Empty when /proc does not say.
std::optional<bool> waitsInPoll(qint64 pid)
{
    QFile file(QStringLiteral("/proc/%1/syscall").arg(pid));
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    // The open succeeds without the right to trace: the read is refused.
    const QByteArray text = file.readAll();
    if (text.isEmpty())
        return std::nullopt;
    bool ok = false;
    const long number = text.split(' ').value(0).toLong(&ok);
#ifdef SYS_poll
    if (ok && number == SYS_poll)
        return true;
#endif
    return ok && number == SYS_ppoll;
}

// paste reads its text as send-text does and sends it in one call: a paste
// in parts would get the paste marks for each part. A text whose request
// does not fit in a request line is refused before ctl connects.
TEST(CtlBinaryTest, PasteSendsItsTextInOneCall)
{
    const QJsonObject done{{QStringLiteral("type"), QStringLiteral("reply")}, {QStringLiteral("result"), QJsonValue()}};
    const QStringList three{QStringLiteral("--pane"), QStringLiteral("3")};
    AgainstTarget r =
        ctlAgainst(done, three + QStringList{QStringLiteral("a\\nb")}, {}, -1, {}, QStringLiteral("paste"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(callNames(r), QStringList{QStringLiteral("paste")});
    EXPECT_EQ(lastArgs(r), (QJsonArray{3, QStringLiteral("a\nb")}));
    r = ctlAgainst(done, three + QStringList{QStringLiteral("--raw"), QStringLiteral("a\\nb")}, {}, -1, {},
                   QStringLiteral("paste"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(callNames(r), QStringList{QStringLiteral("paste")});
    EXPECT_EQ(lastArgs(r), (QJsonArray{3, QStringLiteral("a\\nb")}));
    // Standard input over the limit of a send-text part, in one call.
    const QByteArray long_(300 * 1024, 'x');
    r = ctlAgainst(done, three + QStringList{QStringLiteral("--stdin")}, long_, -1, {}, QStringLiteral("paste"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    ASSERT_EQ(r.calls.size(), 1) << r.calls.size();
    EXPECT_EQ(lastArgs(r), (QJsonArray{3, QString::fromLatin1(long_)}));
    // Each control character takes six bytes in JSON (\u001f): the request
    // would not fit, and nothing goes.
    const Isolated big = isolate(QStringLiteral(AFTERGLOW_BINARY),
                                 {QStringLiteral("ctl"), QStringLiteral("paste"), QStringLiteral("--stdin")},
                                 QByteArray(200 * 1024, '\x1f'));
    EXPECT_EQ(big.status, 2) << qPrintable(big.err);
    EXPECT_TRUE(big.err.contains(QStringLiteral("a paste goes in one request of 1 MiB"))) << qPrintable(big.err);
    // The edge: the text with its quotes and brackets (["..."]) fills the
    // room of a paste in its request, and one byte more does not go.
    const qsizetype room = qsizetype(AfterglowProto::IpcConnection::MaxRequestBytes) - CtlRequestRoom - 4;
    r = ctlAgainst(done, three + QStringList{QStringLiteral("--stdin")}, QByteArray(room, 'x'), -1, {},
                   QStringLiteral("paste"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(lastArgs(r).at(1).toString().size(), room);
    const Isolated over =
        isolate(QStringLiteral(AFTERGLOW_BINARY),
                {QStringLiteral("ctl"), QStringLiteral("paste"), QStringLiteral("--stdin")}, QByteArray(room + 1, 'x'));
    EXPECT_EQ(over.status, 2) << qPrintable(over.err);
    EXPECT_TRUE(over.err.contains(QStringLiteral("a paste goes in one request of 1 MiB"))) << qPrintable(over.err);
}

// The options go in an object after the call's arguments, and only when one
// is given: (pane, scope) stays the call of plain text.

TEST(CtlBinaryTest, TextAndLaunchOptionsGoInTheirCalls)
{
    const auto answer = [](bool truncated) {
        return QJsonObject{
            {QStringLiteral("type"), QStringLiteral("reply")},
            {QStringLiteral("result"),
             QJsonObject{{QStringLiteral("text"), QStringLiteral("t")}, {QStringLiteral("truncated"), truncated}}}};
    };
    const QJsonObject text = answer(false);
    const QJsonObject pane{{QStringLiteral("type"), QStringLiteral("reply")}, {QStringLiteral("result"), 9}};
    const auto args = lastArgs;
    const QStringList three{QStringLiteral("--pane"), QStringLiteral("3")};
    AgainstTarget r = ctlAgainst(text, three, {}, -1, {}, QStringLiteral("get-text"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(r.outcome.out, QStringLiteral("t\n"));
    EXPECT_TRUE(r.outcome.err.isEmpty()) << qPrintable(r.outcome.err);
    EXPECT_EQ(args(r), (QJsonArray{3, QStringLiteral("screen")}));
    // A cut text still goes out whole, and the note goes to stderr.
    r = ctlAgainst(answer(true), three, {}, -1, {}, QStringLiteral("get-text"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(r.outcome.out, QStringLiteral("t\n"));
    EXPECT_TRUE(r.outcome.err.contains(QStringLiteral("cut at its limit"))) << qPrintable(r.outcome.err);
    r = ctlAgainst(text,
                   three
                       + QStringList{QStringLiteral("--last-visited-output"), QStringLiteral("--ansi"),
                                     QStringLiteral("--cursor"), QStringLiteral("--wrap-markers")},
                   {}, -1, {}, QStringLiteral("get-text"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(args(r),
              (QJsonArray{3, QStringLiteral("last-visited-output"),
                          QJsonObject{{QStringLiteral("ansi"), true},
                                      {QStringLiteral("cursor"), true},
                                      {QStringLiteral("wrap_markers"), true}}}));
    // No line feed after the cursor's sequences: it would move the cursor
    // that they put back.
    EXPECT_EQ(r.outcome.out, QStringLiteral("t"));
    r = ctlAgainst(pane,
                   three
                       + QStringList{QStringLiteral("--env"), QStringLiteral("A=1"), QStringLiteral("--env"),
                                     QStringLiteral("B"), QStringLiteral("--var"), QStringLiteral("k=v=w"),
                                     QStringLiteral("--hold"), QStringLiteral("--no-focus"),
                                     QStringLiteral("--stdin-text"), QStringLiteral("last-output"),
                                     QStringLiteral("--stdin-ansi"), QStringLiteral("--"), QStringLiteral("less")},
                   {}, -1, {}, QStringLiteral("split"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(r.outcome.out, QStringLiteral("9\n"));
    EXPECT_EQ(
        args(r),
        (QJsonArray{3, QStringLiteral("right"), QJsonArray{QStringLiteral("less")},
                    QJsonObject{{QStringLiteral("env"),
                                 QJsonObject{{QStringLiteral("A"), QStringLiteral("1")}, {QStringLiteral("B"), false}}},
                                {QStringLiteral("vars"), QJsonObject{{QStringLiteral("k"), QStringLiteral("v=w")}}},
                                {QStringLiteral("hold"), true},
                                {QStringLiteral("focus"), false},
                                {QStringLiteral("stdin_text"), QStringLiteral("last-output")},
                                {QStringLiteral("stdin_ansi"), true}}}));
    r = ctlAgainst(pane, {QStringLiteral("--hold"), QStringLiteral("--var"), QStringLiteral("x=1")}, {}, -1, {},
                   QStringLiteral("new-window"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(args(r).at(2).toObject(),
              (QJsonObject{{QStringLiteral("vars"), QJsonObject{{QStringLiteral("x"), QStringLiteral("1")}}},
                           {QStringLiteral("hold"), true}}));
    // overlay reads the text first, and sends it as the program's input.
    r = ctlAgainst(text,
                   three
                       + QStringList{QStringLiteral("--stdin-text"), QStringLiteral("scrollback"), QStringLiteral("--"),
                                     QStringLiteral("fzf")});
    ASSERT_GE(r.calls.size(), 1);
    EXPECT_EQ(r.calls.first().value(QStringLiteral("fn")).toString(), QStringLiteral("getText"));
    EXPECT_EQ(r.calls.first().value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("scrollback")}));
    EXPECT_EQ(overlayInput(r.calls), std::optional<QString>(QStringLiteral("t")));
}

// Colors go as #rrggbb, those of NAME=COLOR over a theme's. colors prints
// the named colors first, and none that follows another.
TEST(CtlBinaryTest, WindowAndProgramCommandsSendTheirCalls)
{
    const QJsonObject done{{QStringLiteral("type"), QStringLiteral("reply")},
                           {QStringLiteral("result"), QJsonValue::Null}};
    const auto args = lastArgs;
    const QStringList three{QStringLiteral("--pane"), QStringLiteral("3")};
    // A kitty theme file, then a color by name over it. A path with a / is
    // a theme, also with an = in its name.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QFile theme(dir.filePath(QStringLiteral("t=1.conf")));
    ASSERT_TRUE(theme.open(QIODevice::WriteOnly));
    theme.write("foreground #101010\nbackground #202020\ncolor1 #300000\n");
    theme.close();
    AgainstTarget r =
        ctlAgainst(done, three + QStringList{QStringLiteral("--reset"), theme.fileName(), QStringLiteral("color1=red")},
                   {}, -1, {}, QStringLiteral("set-colors"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(lastCall(r).value(QStringLiteral("fn")).toString(), QStringLiteral("setColors"));
    EXPECT_EQ(args(r),
              (QJsonArray{3,
                          QJsonObject{{QStringLiteral("foreground"), QStringLiteral("#101010")},
                                      {QStringLiteral("background"), QStringLiteral("#202020")},
                                      {QStringLiteral("color1"), QStringLiteral("#ff0000")}},
                          true}));
    const QJsonObject colors{{QStringLiteral("type"), QStringLiteral("reply")},
                             {QStringLiteral("result"),
                              QJsonObject{{QStringLiteral("color0"), QStringLiteral("#000000")},
                                          {QStringLiteral("cursor"), QJsonValue::Null},
                                          {QStringLiteral("foreground"), QStringLiteral("#d8d8d8")}}}};
    r = ctlAgainst(colors, three, {}, -1, {}, QStringLiteral("colors"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(callNames(r), QStringList{QStringLiteral("getColors")});
    EXPECT_EQ(args(r), (QJsonArray{3}));
    EXPECT_EQ(r.outcome.out, QStringLiteral("foreground            #d8d8d8\ncolor0                #000000\n"));
    for (const auto& [command, words, fn, expected] :
         {std::tuple{QStringLiteral("set-font-size"), QStringList{QStringLiteral("-2")}, QStringLiteral("setFontSize"),
                     QJsonArray{3, QStringLiteral("-2")}},
          std::tuple{QStringLiteral("set-opacity"), QStringList{QStringLiteral("0.75")}, QStringLiteral("setOpacity"),
                     QJsonArray{3, 0.75}},
          std::tuple{QStringLiteral("set-opacity"), QStringList{QStringLiteral("0")}, QStringLiteral("setOpacity"),
                     QJsonArray{3, 0}},
          std::tuple{QStringLiteral("set-opacity"), QStringList{QStringLiteral("1")}, QStringLiteral("setOpacity"),
                     QJsonArray{3, 1}},
          std::tuple{QStringLiteral("signal-program"), QStringList{QStringLiteral("TERM")},
                     QStringLiteral("signalProgram"), QJsonArray{3, QStringLiteral("TERM")}},
          std::tuple{QStringLiteral("set-user-var"), QStringList{QStringLiteral("k=a=b")}, QStringLiteral("setUserVar"),
                     QJsonArray{3, QStringLiteral("k"), QStringLiteral("a=b")}},
          std::tuple{QStringLiteral("window"),
                     QStringList{QStringLiteral("--normal"), QStringLiteral("--size"), QStringLiteral("80x24")},
                     QStringLiteral("setWindowState"), QJsonArray{3, QStringLiteral("normal"), 80, 24}}}) {
        r = ctlAgainst(done, three + words, {}, -1, {}, command);
        EXPECT_EQ(r.outcome.status, 0) << qPrintable(command) << qPrintable(r.outcome.err);
        EXPECT_EQ(lastCall(r).value(QStringLiteral("fn")).toString(), fn);
        EXPECT_EQ(args(r), expected) << qPrintable(command);
    }
    // --all sets each pane that listPanes gives, and looks up no focused
    // pane: no window needs to be active.
    const QJsonObject listed{
        {QStringLiteral("type"), QStringLiteral("reply")},
        {QStringLiteral("result"),
         QJsonArray{QJsonObject{{QStringLiteral("id"), 4}}, QJsonObject{{QStringLiteral("id"), 6}}}}};
    r = ctlAgainst(listed, {QStringLiteral("--all"), QStringLiteral("color2=blue")}, {}, -1, {},
                   QStringLiteral("set-colors"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(callNames(r),
              (QStringList{QStringLiteral("listPanes"), QStringLiteral("setColors"), QStringLiteral("setColors")}));
    const QJsonObject blue{{QStringLiteral("color2"), QStringLiteral("#0000ff")}};
    ASSERT_EQ(r.calls.size(), 3);
    EXPECT_EQ(r.calls.at(1).value(QStringLiteral("args")).toArray(), (QJsonArray{4, blue, false}));
    EXPECT_EQ(r.calls.at(2).value(QStringLiteral("args")).toArray(), (QJsonArray{6, blue, false}));
    // A pane of a mux session, which the window refuses by its error code,
    // is counted and passed over. Another error fails the command.
    const auto refusing = [&listed](const QString& code, const QString& message) {
        return Responder([&listed, code, message](const QJsonObject& call) {
            if (call.value(QStringLiteral("fn")).toString() == QLatin1String("listPanes"))
                return listed;
            if (call.value(QStringLiteral("args")).toArray().at(0).toInt() != 4) {
                return QJsonObject{{QStringLiteral("type"), QStringLiteral("reply")},
                                   {QStringLiteral("result"), QJsonValue::Null}};
            }
            return QJsonObject{{QStringLiteral("type"), QStringLiteral("error")},
                               {QStringLiteral("code"), code},
                               {QStringLiteral("message"), message}};
        });
    };
    r = ctlAgainst(refusing(QLatin1String(Control::SessionPaneCode), QStringLiteral("other words")),
                   {QStringLiteral("--all"), QStringLiteral("color2=blue")}, {}, -1, {}, QStringLiteral("set-colors"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(callNames(r),
              (QStringList{QStringLiteral("listPanes"), QStringLiteral("setColors"), QStringLiteral("setColors")}));
    EXPECT_TRUE(r.outcome.err.contains(QStringLiteral("1 pane of mux sessions kept their colors")))
        << qPrintable(r.outcome.err);
    r = ctlAgainst(refusing(QStringLiteral("CALL_FAILED"), Control::SessionPaneColors),
                   {QStringLiteral("--all"), QStringLiteral("color2=blue")}, {}, -1, {}, QStringLiteral("set-colors"));
    EXPECT_EQ(r.outcome.status, 1) << qPrintable(r.outcome.err);
    EXPECT_EQ(callNames(r),
              (QStringList{QStringLiteral("listPanes"), QStringLiteral("setColors"), QStringLiteral("setColors")}));
    EXPECT_FALSE(r.outcome.err.contains(QStringLiteral("kept their colors"))) << qPrintable(r.outcome.err);
}

// Each command is one call, with its arguments in their JSON types.
TEST(CtlBinaryTest, NavigationCommandsSendTheirCalls)
{
    const QJsonObject done{{QStringLiteral("type"), QStringLiteral("reply")},
                           {QStringLiteral("result"), QJsonValue::Null}};
    const auto call = lastCall;
    const QStringList pane{QStringLiteral("--pane"), QStringLiteral("3")};
    // focus --direction prints the pane that has the focus now.
    AgainstTarget r = ctlAgainst({{QStringLiteral("type"), QStringLiteral("reply")}, {QStringLiteral("result"), 5}},
                                 pane + QStringList{QStringLiteral("--direction"), QStringLiteral("left")}, {}, -1, {},
                                 QStringLiteral("focus"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(r.outcome.out, QStringLiteral("5\n"));
    EXPECT_EQ(call(r).value(QStringLiteral("fn")).toString(), QStringLiteral("focusNeighbor"));
    EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("left")}));
    // At the edge: the error of the call, and status 1.
    r = ctlAgainst({{QStringLiteral("type"), QStringLiteral("error")},
                    {QStringLiteral("code"), QStringLiteral("CALL_FAILED")},
                    {QStringLiteral("message"), QStringLiteral("no pane to the left of the pane")}},
                   pane + QStringList{QStringLiteral("--direction"), QStringLiteral("left")}, {}, -1, {},
                   QStringLiteral("focus"));
    EXPECT_EQ(r.outcome.status, 1);
    EXPECT_EQ(r.outcome.err, QStringLiteral("afterglow ctl: no pane to the left of the pane\n"));
    // resize takes 2 cells by default, as the resize actions.
    r = ctlAgainst(done, pane + QStringList{QStringLiteral("--direction"), QStringLiteral("up")}, {}, -1, {},
                   QStringLiteral("resize"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(call(r).value(QStringLiteral("fn")).toString(), QStringLiteral("resizePane"));
    EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("up"), 2}));
    r = ctlAgainst(done,
                   pane
                       + QStringList{QStringLiteral("--cells"), QStringLiteral("7"), QStringLiteral("--direction"),
                                     QStringLiteral("right")},
                   {}, -1, {}, QStringLiteral("resize"));
    EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("right"), 7}));
    // The names as given: afterglow encodes them for the program.
    r = ctlAgainst(done, pane + QStringList{QStringLiteral("ctrl+c"), QStringLiteral("Return")}, {}, -1, {},
                   QStringLiteral("send-key"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(call(r).value(QStringLiteral("fn")).toString(), QStringLiteral("sendKeys"));
    EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(),
              (QJsonArray{3, QJsonArray{QStringLiteral("ctrl+c"), QStringLiteral("Return")}}));
    // A count up is negative.
    for (const auto& [args, unit, amount] :
         {std::tuple{QStringList{QStringLiteral("-5")}, QStringLiteral("lines"), -5},
          std::tuple{QStringList{QStringLiteral("+5")}, QStringLiteral("lines"), 5},
          std::tuple{QStringList{QStringLiteral("--pages"), QStringLiteral("2")}, QStringLiteral("pages"), 2},
          std::tuple{QStringList{QStringLiteral("--prompt"), QStringLiteral("-1")}, QStringLiteral("prompt"), -1},
          std::tuple{QStringList{QStringLiteral("--top")}, QStringLiteral("top"), 0},
          std::tuple{QStringList{QStringLiteral("--bottom")}, QStringLiteral("bottom"), 0}}) {
        r = ctlAgainst(done, pane + args, {}, -1, {}, QStringLiteral("scroll"));
        EXPECT_EQ(r.outcome.status, 0) << qPrintable(args.join(QLatin1Char(' '))) << qPrintable(r.outcome.err);
        EXPECT_EQ(call(r).value(QStringLiteral("fn")).toString(), QStringLiteral("scroll"));
        EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(), (QJsonArray{3, unit, amount}))
            << qPrintable(args.join(QLatin1Char(' ')));
    }
    r = ctlAgainst(done, pane + QStringList{QStringLiteral("--"), QStringLiteral("--build"), QStringLiteral("logs")},
                   {}, -1, {}, QStringLiteral("set-tab-title"));
    EXPECT_EQ(call(r).value(QStringLiteral("fn")).toString(), QStringLiteral("setTabTitle"));
    EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("--build logs")}));
    r = ctlAgainst(done, pane + QStringList{QStringLiteral("build"), QStringLiteral("logs")}, {}, -1, {},
                   QStringLiteral("set-window-title"));
    EXPECT_EQ(call(r).value(QStringLiteral("fn")).toString(), QStringLiteral("setWindowTitle"));
    EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("build logs")}));
    r = ctlAgainst(done, pane + QStringList{QStringLiteral("2")}, {}, -1, {}, QStringLiteral("move-tab"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(call(r).value(QStringLiteral("fn")).toString(), QStringLiteral("moveTab"));
    EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(), (QJsonArray{3, 2}));
    r = ctlAgainst(done, pane + QStringList{QStringLiteral("work")}, {}, -1, {}, QStringLiteral("rename-session"));
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(call(r).value(QStringLiteral("fn")).toString(), QStringLiteral("renameSession"));
    EXPECT_EQ(call(r).value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("work")}));
}

// In a pane of a mux session, the socket is the daemon's: split and new-tab
// refuse the flags that only a window's pane takes, before any call of
// theirs, and send the launch that the daemon starts. The test's target
// stands in for the daemon.
TEST(CtlBinaryTest, ASessionPaneTakesOnlyTheEnvironmentOfALaunch)
{
    const QJsonObject pane{{QStringLiteral("type"), QStringLiteral("reply")}, {QStringLiteral("result"), 9}};
    const QStringList session{QStringLiteral("AFTERGLOW_SESSION=work"), QStringLiteral("AFTERGLOW_PANE_ID=3")};
    for (const auto& [command, words, flag] :
         {std::tuple{QStringLiteral("split"), QStringList{QStringLiteral("--hold")}, QStringLiteral("--hold")},
          std::tuple{QStringLiteral("split"), QStringList{QStringLiteral("--no-focus")}, QStringLiteral("--no-focus")},
          std::tuple{QStringLiteral("new-tab"), QStringList{QStringLiteral("--var"), QStringLiteral("k=v")},
                     QStringLiteral("--var")},
          std::tuple{QStringLiteral("new-tab"), QStringList{QStringLiteral("--stdin-text"), QStringLiteral("screen")},
                     QStringLiteral("--stdin-text")}}) {
        const AgainstTarget r = ctlAgainst(pane, words + QStringList{QStringLiteral("--"), QStringLiteral("cat")}, {},
                                           -1, {}, command, -1, session);
        EXPECT_EQ(r.outcome.status, 2) << qPrintable(command) << qPrintable(r.outcome.err);
        EXPECT_TRUE(r.outcome.err.startsWith(
            QStringLiteral("afterglow ctl: %1 is not for a pane of a mux session\n").arg(flag)))
            << qPrintable(r.outcome.err);
        EXPECT_TRUE(r.outcome.out.isEmpty()) << qPrintable(r.outcome.out);
        // Only the selection of the pane.
        EXPECT_EQ(callNames(r), QStringList{QLatin1String(AfterglowMux::Fn::SelectPane)}) << qPrintable(command);
    }
    const AgainstTarget r =
        ctlAgainst(pane, {QStringLiteral("--env"), QStringLiteral("A=1"), QStringLiteral("--"), QStringLiteral("cat")},
                   {}, -1, {}, QStringLiteral("split"), -1, session);
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(r.outcome.out, QStringLiteral("9\n"));
    ASSERT_EQ(callNames(r), (QStringList{QLatin1String(AfterglowMux::Fn::SelectPane), QStringLiteral("split")}));
    // The launch of the daemon, not the options of a window.
    const QJsonArray args = lastArgs(r);
    ASSERT_EQ(args.size(), 4);
    EXPECT_EQ(args.at(1).toString(), QStringLiteral("right"));
    const QJsonObject launch = args.at(3).toObject();
    EXPECT_TRUE(launch.contains(QStringLiteral("argv")) && launch.contains(QStringLiteral("environment")));
    EXPECT_FALSE(launch.contains(QStringLiteral("env")));
}

TEST(CtlOverlayTest, PrintsTheResultAndExitsWithTheProgramsStatus)
{
    const QStringList args{QStringLiteral("--pane"), QStringLiteral("3"),  QStringLiteral("--title"),
                           QStringLiteral("Pick"),   QStringLiteral("--"), QStringLiteral("fzf"),
                           QStringLiteral("--multi")};
    AgainstTarget r = ctlAgainst(overlayResult({{QStringLiteral("exit_code"), 7},
                                                {QStringLiteral("stdout"), QStringLiteral("picked\n")},
                                                {QStringLiteral("truncated"), false}}),
                                 args, "a\nb\n");
    EXPECT_EQ(r.outcome.status, 7) << qPrintable(r.outcome.err);
    EXPECT_EQ(r.outcome.out, QStringLiteral("picked\n"));
    EXPECT_EQ(r.outcome.err, QString());
    // One part of input, then the call.
    ASSERT_EQ(r.calls.size(), 2);
    const QJsonObject call = r.calls.last();
    EXPECT_EQ(call.value(QStringLiteral("target")).toString(), QStringLiteral("control"));
    EXPECT_EQ(call.value(QStringLiteral("fn")).toString(), QStringLiteral("overlay"));
    const QJsonArray callArgs = call.value(QStringLiteral("args")).toArray();
    EXPECT_EQ(callArgs.at(0).toInteger(), 3);
    EXPECT_EQ(callArgs.at(1).toArray(), (QJsonArray{QStringLiteral("fzf"), QStringLiteral("--multi")}));
    const QJsonObject options = callArgs.at(2).toObject();
    EXPECT_EQ(options.value(QStringLiteral("capture")).toString(), QStringLiteral("stdout"));
    EXPECT_EQ(options.value(QStringLiteral("title")).toString(), QStringLiteral("Pick"));
    EXPECT_EQ(overlayInput(r.calls), QStringLiteral("a\nb\n"));
    // The directory of ctl, which a relative --cwd starts from too.
    const QString cwd = options.value(QStringLiteral("cwd")).toString();
    EXPECT_TRUE(QDir::isAbsolutePath(cwd)) << qPrintable(cwd);
    r = ctlAgainst(overlayResult({}),
                   {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("--cwd"), QStringLiteral("sub"),
                    QStringLiteral("--"), QStringLiteral("fzf")});
    EXPECT_TRUE(overlayOptions(r.calls).value(QStringLiteral("cwd")).toString().endsWith(QStringLiteral("/sub")));
    // A name that starts with ':' is relative too, not a Qt resource.
    r = ctlAgainst(overlayResult({}),
                   {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("--cwd"), QStringLiteral(":sub"),
                    QStringLiteral("--"), QStringLiteral("fzf")});
    const QString colon = overlayOptions(r.calls).value(QStringLiteral("cwd")).toString();
    EXPECT_TRUE(colon.startsWith(QLatin1Char('/')) && colon.endsWith(QStringLiteral("/:sub"))) << qPrintable(colon);

    // A cut result says so. One without stdout (Control.allowReadText off)
    // prints nothing, not even that, and a status that no shell gives is 1.
    r = ctlAgainst(overlayResult({{QStringLiteral("exit_code"), 0},
                                  {QStringLiteral("stdout"), QStringLiteral("x")},
                                  {QStringLiteral("truncated"), true}}),
                   args);
    EXPECT_EQ(r.outcome.status, 0);
    EXPECT_EQ(r.outcome.out, QStringLiteral("x"));
    EXPECT_EQ(r.outcome.err, QStringLiteral("afterglow ctl: the result was cut at 1 MiB\n"));
    r = ctlAgainst(overlayResult({{QStringLiteral("exit_code"), 3}, {QStringLiteral("truncated"), true}}), args);
    EXPECT_EQ(r.outcome.status, 3);
    EXPECT_TRUE(r.outcome.out.isEmpty()) << qPrintable(r.outcome.out);
    EXPECT_TRUE(r.outcome.err.isEmpty()) << qPrintable(r.outcome.err);
    for (const int status : {-1, 256}) {
        r = ctlAgainst(overlayResult({{QStringLiteral("exit_code"), status}, {QStringLiteral("stdout"), QString()}}),
                       args);
        EXPECT_EQ(r.outcome.status, 1) << status;
    }
    // A cancel is an error of the call. Without input (-n) the overlay call
    // is the only one, and it gets the error.
    QStringList withoutInput = args;
    withoutInput.insert(withoutInput.indexOf(QStringLiteral("--")), QStringLiteral("-n"));
    r = ctlAgainst({{QStringLiteral("type"), QStringLiteral("error")},
                    {QStringLiteral("code"), QStringLiteral("cancelled")},
                    {QStringLiteral("message"), QStringLiteral("Control.enabled is off")}},
                   withoutInput);
    ASSERT_EQ(r.calls.size(), 1);
    EXPECT_EQ(r.calls.first().value(QStringLiteral("fn")).toString(), QStringLiteral("overlay"));
    EXPECT_EQ(r.outcome.status, 1);
    EXPECT_EQ(r.outcome.err, QStringLiteral("afterglow ctl: Control.enabled is off\n"));
    EXPECT_TRUE(r.outcome.out.isEmpty()) << qPrintable(r.outcome.out);
}

// The PNG of a screenshot goes to FILE, to a pipe or device that FILE names,
// or to standard output, as it came; an error of the call is ctl's.
TEST(CtlScreenshotTest, WritesTheImageWhereFileSaysAndTheErrorsOfTheCall)
{
    const QByteArray png = "PNG bytes of the test";
    const QJsonObject image = overlayResult({{QStringLiteral("png"), QString::fromLatin1(png.toBase64())},
                                             {QStringLiteral("width"), 4},
                                             {QStringLiteral("height"), 2}});
    const QString screenshot = QStringLiteral("screenshot");
    QTemporaryDir out;
    ASSERT_TRUE(out.isValid());
    const QString file = out.filePath(QStringLiteral("shot.png"));
    AgainstTarget r = ctlAgainst(image, {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("--tab"), file},
                                 {}, -1, {}, screenshot);
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    ASSERT_EQ(r.calls.size(), 1);
    EXPECT_EQ(r.calls.first().value(QStringLiteral("fn")).toString(), screenshot);
    EXPECT_EQ(r.calls.first().value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("tab")}));
    QFile saved(file);
    ASSERT_TRUE(saved.open(QIODevice::ReadOnly));
    EXPECT_EQ(saved.readAll(), png);

    // Standard output: with -, and through /dev/stdout, a pipe here.
    for (const QString& target : {QStringLiteral("-"), QStringLiteral("/dev/stdout")}) {
        r = ctlAgainst(image, {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("--window"), target}, {},
                       -1, {}, screenshot);
        EXPECT_EQ(r.outcome.status, 0) << qPrintable(target) << qPrintable(r.outcome.err);
        EXPECT_EQ(r.outcome.out, QString::fromLatin1(png)) << qPrintable(target);
        EXPECT_EQ(r.calls.size(), 1) << qPrintable(target);
        EXPECT_EQ(r.calls.value(0).value(QStringLiteral("args")).toArray(), (QJsonArray{3, QStringLiteral("window")}));
    }

    // A failed write names the file and leaves no file.
    const QString missing = out.filePath(QStringLiteral("no/such/dir/shot.png"));
    r = ctlAgainst(image, {QStringLiteral("--pane"), QStringLiteral("3"), missing}, {}, -1, {}, screenshot);
    EXPECT_EQ(r.outcome.status, 1);
    EXPECT_TRUE(r.outcome.err.startsWith(QStringLiteral("afterglow ctl: cannot write %1: ").arg(missing)))
        << qPrintable(r.outcome.err);
    EXPECT_FALSE(QFile::exists(missing));

    // The error of the call, and a reply without an image.
    r = ctlAgainst({{QStringLiteral("type"), QStringLiteral("error")},
                    {QStringLiteral("code"), QStringLiteral("not_shown")},
                    {QStringLiteral("message"), QStringLiteral("the pane is not on screen")}},
                   {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("-")}, {}, -1, {}, screenshot);
    EXPECT_EQ(r.outcome.status, 1);
    EXPECT_EQ(r.outcome.err, QStringLiteral("afterglow ctl: the pane is not on screen\n"));
    EXPECT_TRUE(r.outcome.out.isEmpty()) << qPrintable(r.outcome.out);
    r = ctlAgainst(overlayResult({{QStringLiteral("width"), 4}}),
                   {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("-")}, {}, -1, {}, screenshot);
    EXPECT_EQ(r.outcome.status, 1);
    EXPECT_EQ(r.outcome.err, QStringLiteral("afterglow ctl: the reply holds no image\n"));

    // A terminal, as standard output or as FILE, would get the bytes of the
    // PNG: a usage error, before anything is written.
    const AfterglowProto::UniqueFd master(posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC));
    ASSERT_TRUE(master.valid());
    ASSERT_EQ(grantpt(master.get()), 0);
    ASSERT_EQ(unlockpt(master.get()), 0);
    const char* name = ptsname(master.get());
    ASSERT_NE(name, nullptr);
    const QString pts = QString::fromLocal8Bit(name);
    const AfterglowProto::UniqueFd terminal(::open(name, O_WRONLY | O_NOCTTY | O_CLOEXEC));
    ASSERT_TRUE(terminal.valid());
    r = ctlAgainst(image, {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("-")}, {}, -1, {}, screenshot,
                   terminal.get());
    EXPECT_EQ(r.outcome.status, 2) << qPrintable(r.outcome.err);
    EXPECT_TRUE(r.calls.isEmpty());
    r = ctlAgainst(image, {QStringLiteral("--pane"), QStringLiteral("3"), pts}, {}, -1, {}, screenshot);
    EXPECT_EQ(r.outcome.status, 2) << qPrintable(r.outcome.err);
    EXPECT_EQ(r.outcome.err, QStringLiteral("afterglow ctl: %1 is a terminal: screenshot writes a PNG\n").arg(pts));
    EXPECT_TRUE(r.calls.isEmpty()) << "checked before the call";

    // A socket cannot be opened by its name: a usage error, before the call.
    // Under /tmp: TMPDIR can be too long for a socket path.
    QTemporaryDir sockets(QStringLiteral("/tmp/afterglow-ctl-XXXXXX"));
    ASSERT_TRUE(sockets.isValid());
    const QString socketFile = sockets.filePath(QStringLiteral("shot.sock"));
    QLocalServer listener;
    ASSERT_TRUE(listener.listen(socketFile));
    r = ctlAgainst(image, {QStringLiteral("--pane"), QStringLiteral("3"), socketFile}, {}, -1, {}, screenshot);
    EXPECT_EQ(r.outcome.status, 2) << qPrintable(r.outcome.err);
    EXPECT_EQ(r.outcome.err,
              QStringLiteral("afterglow ctl: %1 is a socket: give - to write to standard output\n").arg(socketFile));
    EXPECT_TRUE(r.calls.isEmpty());

    // A FIFO that a program reads gets the whole image: nothing opens it
    // before the write, which would end the reader.
    const QString fifo = out.filePath(QStringLiteral("shot.fifo"));
    ASSERT_EQ(::mkfifo(QFile::encodeName(fifo).constData(), 0600), 0);
    QByteArray readBack;
    std::atomic<bool> opened = false;
    std::thread reader([&fifo, &readBack, &opened] {
        QFile in(fifo);
        const bool open = in.open(QIODevice::ReadOnly);
        opened = true;
        if (open)
            readBack = in.readAll();
    });
    r = ctlAgainst(image, {QStringLiteral("--pane"), QStringLiteral("3"), fifo}, {}, -1, {}, screenshot);
    // A ctl that never opened it leaves the reader waiting for a writer:
    // a writer of the test's own ends that wait, once the reader is in it.
    QElapsedTimer unblocking;
    unblocking.start();
    while (!opened && unblocking.elapsed() < 5000) {
        if (const int unblock = ::open(QFile::encodeName(fifo).constData(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
            unblock >= 0) {
            ::close(unblock);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (!opened)
        ADD_FAILURE() << "the reader of the FIFO did not start: the join can wait";
    reader.join();
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(readBack, png);

    // A directory that takes no new file: the FILE that is there is written in place.
    if (::geteuid() == 0)
        GTEST_SKIP() << "root writes in any directory";
    const QString locked = out.filePath(QStringLiteral("locked"));
    ASSERT_TRUE(QDir().mkdir(locked));
    const QString kept = locked + QStringLiteral("/shot.png");
    {
        QFile old(kept);
        ASSERT_TRUE(old.open(QIODevice::WriteOnly));
        old.write("old image, longer than the new one");
    }
    ASSERT_TRUE(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    r = ctlAgainst(image, {QStringLiteral("--pane"), QStringLiteral("3"), kept}, {}, -1, {}, screenshot);
    QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    QFile written(kept);
    ASSERT_TRUE(written.open(QIODevice::ReadOnly));
    EXPECT_EQ(written.readAll(), png);
}

TEST(CtlOverlayTest, SendsAPopupsOptionsInTheirJsonTypes)
{
    // A count of cells as a number, which afterglow takes and a string of
    // digits is not; a percentage as a string.
    AgainstTarget r = ctlAgainst(overlayResult({{QStringLiteral("exit_code"), 0}}),
                                 {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("-w"),
                                  QStringLiteral("60"), QStringLiteral("--no-border"), QStringLiteral("--height"),
                                  QStringLiteral("60%"), QStringLiteral("--position"), QStringLiteral("top-right"),
                                  QStringLiteral("--"), QStringLiteral("fzf")});
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    const QJsonObject options = overlayOptions(r.calls);
    EXPECT_TRUE(options.value(QStringLiteral("width")).isDouble());
    EXPECT_EQ(options.value(QStringLiteral("width")).toInteger(), 60);
    EXPECT_EQ(options.value(QStringLiteral("height")).toString(), QStringLiteral("60%"));
    EXPECT_EQ(options.value(QStringLiteral("position")).toString(), QStringLiteral("top-right"));
    EXPECT_EQ(options.value(QStringLiteral("border")), QJsonValue(false));
    // Without them, none goes.
    r = ctlAgainst(overlayResult({}),
                   {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("--"), QStringLiteral("fzf")});
    for (const char* key : {"width", "height", "position", "border"})
        EXPECT_FALSE(overlayOptions(r.calls).contains(QLatin1String(key))) << key;
    // The word after an option that takes a value is its value, spelled as
    // an option or not, before or after that option.
    for (const QStringList& words : {QStringList{QStringLiteral("--capture"), QStringLiteral("none"),
                                                 QStringLiteral("--title"), QStringLiteral("--capture")},
                                     QStringList{QStringLiteral("--title"), QStringLiteral("--capture"),
                                                 QStringLiteral("--capture"), QStringLiteral("none")}}) {
        SCOPED_TRACE(qPrintable(words.join(QLatin1Char(' '))));
        r = ctlAgainst(overlayResult({{QStringLiteral("exit_code"), 0}}),
                       QStringList{QStringLiteral("--pane"), QStringLiteral("3")} + words
                           + QStringList{QStringLiteral("--"), QStringLiteral("fzf")});
        EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
        EXPECT_EQ(overlayOptions(r.calls).value(QStringLiteral("title")).toString(), QStringLiteral("--capture"));
        EXPECT_EQ(overlayOptions(r.calls).value(QStringLiteral("capture")).toString(), QStringLiteral("none"));
    }
    // -n as a title is no flag: the standard input still goes.
    r = ctlAgainst(overlayResult({{QStringLiteral("exit_code"), 0}}),
                   {QStringLiteral("--pane"), QStringLiteral("3"), QStringLiteral("--title"), QStringLiteral("-n"),
                    QStringLiteral("--"), QStringLiteral("fzf")});
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(overlayOptions(r.calls).value(QStringLiteral("title")).toString(), QStringLiteral("-n"));
    EXPECT_NE(overlayInput(r.calls), std::nullopt);
    // --pane as a title, before the --pane that names the pane.
    r = ctlAgainst(overlayResult({{QStringLiteral("exit_code"), 0}}),
                   {QStringLiteral("--title"), QStringLiteral("--pane"), QStringLiteral("--pane"), QStringLiteral("3"),
                    QStringLiteral("--"), QStringLiteral("fzf")});
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    // The standard input, then the overlay.
    ASSERT_EQ(r.calls.size(), 2);
    EXPECT_EQ(r.calls.last().value(QStringLiteral("args")).toArray().at(0).toInteger(), 3);
    EXPECT_EQ(overlayOptions(r.calls).value(QStringLiteral("title")).toString(), QStringLiteral("--pane"));
}

TEST(CtlOverlayTest, SendsStandardInputUnlessItIsATerminalOrNIsGiven)
{
    const QJsonObject done = overlayResult({{QStringLiteral("exit_code"), 0}});
    const QStringList command{QStringLiteral("--"), QStringLiteral("fzf")};
    for (const QString& flag : {QStringLiteral("-n"), QStringLiteral("--no-stdin")}) {
        const AgainstTarget r =
            ctlAgainst(done, QStringList{QStringLiteral("--pane"), QStringLiteral("3"), flag} + command, "a\n");
        EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
        EXPECT_EQ(overlayInput(r.calls), std::nullopt) << qPrintable(flag);
        EXPECT_EQ(r.calls.size(), 1);
    }
    // A terminal is no list: the call goes at once, without stdin. Both
    // ends are opened with O_NOCTTY: neither becomes the controlling
    // terminal of the test or of afterglow.
    const AfterglowProto::UniqueFd master(posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC));
    ASSERT_TRUE(master.valid());
    ASSERT_EQ(grantpt(master.get()), 0);
    ASSERT_EQ(unlockpt(master.get()), 0);
    const char* name = ptsname(master.get());
    ASSERT_NE(name, nullptr);
    const AfterglowProto::UniqueFd terminal(::open(name, O_RDONLY | O_NOCTTY | O_CLOEXEC));
    ASSERT_TRUE(terminal.valid());
    AgainstTarget r =
        ctlAgainst(done, QStringList{QStringLiteral("--pane"), QStringLiteral("3")} + command, {}, terminal.get());
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(overlayInput(r.calls), std::nullopt);
    // The overlay's limit itself goes, in parts that each fit in a request.
    // So does a list of control characters, which JSON writes as 6 bytes each.
    for (const char byte : {'x', '\x01'}) {
        const QByteArray list(4 * 1024 * 1024, byte);
        r = ctlAgainst(done, QStringList{QStringLiteral("--pane"), QStringLiteral("3")} + command, list);
        EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
        EXPECT_TRUE(overlayInput(r.calls) == QString::fromLatin1(list)) << int(byte);
        EXPECT_GT(r.calls.size(), 2);
        EXPECT_LE(r.longestLine, 1024 * 1024);
    }
    // A non-blocking pipe that is still empty when ctl reads it: ctl waits
    // for the list instead of failing on EAGAIN. The list goes once ctl
    // waits in poll(), which it reaches only after a read that found none.
    int ends[2] = {-1, -1};
    ASSERT_EQ(::pipe2(ends, O_CLOEXEC), 0);
    const AfterglowProto::UniqueFd readEnd(ends[0]);
    AfterglowProto::UniqueFd writeEnd(ends[1]);
    ASSERT_EQ(::fcntl(readEnd.get(), F_SETFL, ::fcntl(readEnd.get(), F_GETFL) | O_NONBLOCK), 0);
    std::thread writer;
    std::atomic<bool> polled = false;
    std::atomic<bool> unreadable = false;
    r = ctlAgainst(done, QStringList{QStringLiteral("--pane"), QStringLiteral("3")} + command, {}, readEnd.get(),
                   [&](qint64 pid) {
                       // The thread takes the write end: it closes it, the end of the list.
                       writer = std::thread([&polled, &unreadable, fd = writeEnd.release(), pid] {
                           const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                           while (std::chrono::steady_clock::now() < deadline) {
                               const std::optional<bool> waits = waitsInPoll(pid);
                               if (!waits) {
                                   unreadable = true;
                                   break;
                               }
                               if (*waits) {
                                   polled = true;
                                   break;
                               }
                               std::this_thread::sleep_for(std::chrono::milliseconds(1));
                           }
                           const char list[] = "late\n";
                           [[maybe_unused]] const auto written = ::write(fd, list, sizeof(list) - 1);
                           ::close(fd);
                       });
                   });
    if (writer.joinable())
        writer.join();
    EXPECT_EQ(r.outcome.status, 0) << qPrintable(r.outcome.err);
    EXPECT_EQ(overlayInput(r.calls), QStringLiteral("late\n"));
    // Last, as it can skip: reading another process's system call takes the
    // right to trace it, which kernel.yama.ptrace_scope 2 and 3 refuse.
    if (unreadable)
        GTEST_SKIP() << "/proc/PID/syscall of ctl cannot be read here, so the wait in poll() is not shown";
    EXPECT_TRUE(polled) << "ctl never waited for the pipe";
}

// The help and the version need no desktop: afterglow prints them before it
// starts Qt's GUI, without which it would abort.
TEST(AfterglowHelpTest, HelpAndVersionNeedNoDesktop)
{
    Isolated r = isolate(QStringLiteral(AFTERGLOW_BINARY), {QStringLiteral("--help")});
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_TRUE(r.out.contains(QStringLiteral("afterglow ctl ..."))) << qPrintable(r.out);
    // With the summaries of aglow's own usage, when the build has aglow.
#ifdef AFTERGLOW_AGLOW
    constexpr bool hasAglow = true;
#else
    constexpr bool hasAglow = false;
#endif
    for (const Aglow::Command& command : Aglow::Commands) {
        const QRegularExpression line(
            QStringLiteral("\n  afterglow %1 \\.\\.\\. +%2\\.\n")
                .arg(QLatin1String(command.name), QRegularExpression::escape(QLatin1String(command.summary))));
        EXPECT_EQ(r.out.contains(line), hasAglow) << command.name << "\n" << qPrintable(r.out);
    }
    r = isolate(QStringLiteral(AFTERGLOW_BINARY), {QStringLiteral("--version")});
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_FALSE(r.out.trimmed().isEmpty());
#ifdef AFTERGLOW_AGLOW
    r = isolate(QStringLiteral(AFTERGLOW_AGLOW), {QStringLiteral("--help")});
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    for (const Aglow::Command& command : Aglow::Commands) {
        const QRegularExpression line(
            QStringLiteral("\n  %1 +%2\n")
                .arg(QLatin1String(command.name), QRegularExpression::escape(QLatin1String(command.summary))));
        EXPECT_TRUE(r.out.contains(line)) << command.name << "\n" << qPrintable(r.out);
    }
#endif
}

// The lines of a client in a session pane, as the window that shows the
// session passes them to its Afterglow (MuxCommands::forWindow): the window
// shows the daemon's pane 3 as its pane 41.
std::optional<quint32> windowPane(std::uint32_t id)
{
    if (id == 3)
        return 41;
    return std::nullopt;
}

std::string runLine(Json::Value pane, std::string padding = {})
{
    return Json::write(Json::Object{
        {"type", "call"},
        {"id", 5},
        {"target", "commands"},
        {"fn", "run"},
        {"args", Json::Array{"r", "tools", "greet", Json::Array{std::move(padding)}, "/", std::move(pane)}}});
}

TEST(MuxCommandsLine, ARunNamesTheWindowsIdOfItsPane)
{
    std::string error;
    const auto line =
        MuxCommands::forWindow(runLine(3), AfterglowProto::Run::Target, windowPane, QStringLiteral("s"), &error);
    ASSERT_TRUE(line) << error;
    // Only the pane changes.
    EXPECT_EQ(*line, runLine(41));
}

TEST(MuxCommandsLine, OtherLinesOfTheCommandsTargetStayAsTheyCame)
{
    const std::string list = R"({"type":"call","id":1,"target":"commands","fn":"list","args":[]})";
    const std::string ack = R"({"type":"call","id":2,"target":"commands","fn":"ack","args":["r",9]})";
    const std::string input = R"({"type":"call","id":4,"target":"commands","fn":"input","args":["r","abc",true]})";
    const std::string subscribe = R"({"type":"subscribe","id":3,"target":"commands","signal":"stdout"})";
    // Six arguments whose last is a pane of the session: only a run names a
    // pane.
    const std::string notRun =
        R"({"type":"call","id":8,"target":"commands","fn":"list","args":["r","tools","greet",[],"/",3]})";
    const std::string notCall =
        R"({"type":"subscribe","id":9,"target":"commands","fn":"run","args":["r","tools","greet",[],"/",3]})";
    // Without a focus to give, pane 0 is the client's own (an endpoint of
    // RemoteSockets).
    for (const std::string& line : {list, ack, input, subscribe, notRun, notCall, runLine(0)}) {
        std::string error;
        EXPECT_EQ(MuxCommands::forWindow(line, AfterglowProto::Run::Target, windowPane, QStringLiteral("s"), &error),
                  line);
        EXPECT_TRUE(error.empty()) << error;
    }
}

// A number that is no pane ID never reaches the Afterglow: one below 0, one
// that is not whole, one past 2^53 that a JSON reader cannot hold exactly,
// and one past 32 bits, which a cast would make pane 3.
TEST(MuxCommandsLine, ARunOfANumberThatIsNoPaneIdIsRefused)
{
    for (const double pane : {-1.0, 1.5, 18014398509481984.0, 4294967299.0}) {
        std::string error;
        EXPECT_FALSE(
            MuxCommands::forWindow(runLine(pane), AfterglowProto::Run::Target, windowPane, QStringLiteral("s"), &error))
            << pane;
        const Json::Value reply = Json::parse(error).value_or(Json::Value());
        EXPECT_EQ(reply["type"].toString(), "error") << pane;
        EXPECT_EQ(reply["id"].toInteger(), 5) << pane;
        EXPECT_EQ(reply["code"].toString(), AfterglowProto::IpcErrorCode::InvalidArg) << pane;
        EXPECT_EQ(reply["message"].toString(), "the pane of a run from a client of session 's' is not a pane ID")
            << pane;
    }
}

// A client of a session of this computer reaches the Afterglow, whose pane 0
// is its own focused pane, maybe of another window: the window gives the
// focused pane of the session's window instead.
TEST(MuxCommandsLine, PaneZeroIsTheFocusedPaneOfTheSessionWindow)
{
    std::string error;
    // The focused pane is not the window's pane of daemon pane 3 (41), so
    // that a pane ID that took the focus shows.
    const std::function<std::optional<quint32>()> focused = [] {
        return std::optional<quint32>(42);
    };
    const auto line = MuxCommands::forWindow(runLine(0), AfterglowProto::Run::Target, windowPane, QStringLiteral("s"),
                                             &error, &focused);
    ASSERT_TRUE(line) << error;
    EXPECT_EQ(*line, runLine(42));
    // Another pane keeps its own ID.
    const auto other = MuxCommands::forWindow(runLine(3), AfterglowProto::Run::Target, windowPane, QStringLiteral("s"),
                                              &error, &focused);
    ASSERT_TRUE(other) << error;
    EXPECT_EQ(*other, runLine(41));

    const std::function<std::optional<quint32>()> none = [] {
        return std::optional<quint32>();
    };
    error.clear();
    EXPECT_FALSE(MuxCommands::forWindow(runLine(0), AfterglowProto::Run::Target, windowPane, QStringLiteral("s"),
                                        &error, &none));
    const Json::Value reply = Json::parse(error).value_or(Json::Value());
    EXPECT_EQ(reply["id"].toInteger(), 5);
    EXPECT_EQ(reply["code"].toString(), AfterglowProto::IpcErrorCode::CallFailed);
    EXPECT_EQ(reply["message"].toString(), "no pane of session 's' has the focus in its window");

    // A run of pane 0 on the remote target, for an endpoint, stays.
    const std::string remoteRun =
        R"({"type":"call","id":7,"target":"remote","fn":"run","args":["r","tools","greet",[],"/",0]})";
    error.clear();
    EXPECT_EQ(
        MuxCommands::forWindow(remoteRun, AfterglowProto::Remote::Target, windowPane, QStringLiteral("s"), &error),
        remoteRun);
    EXPECT_TRUE(error.empty()) << error;
}

// A relay to an endpoint of RemoteSockets (a session of another host) for a
// client in no pane of the session, such as one that selected an agent
// session: the endpoint serves the focused pane of the session's window,
// as a session of this computer does.
TEST(MuxCommandsLine, ARelayOfPaneZeroToAnEndpointIsTheFocusedPane)
{
    MuxCommands::Host host;
    host.pane = [](std::uint32_t id) {
        return id == 3 ? std::optional<quint32>(41) : std::nullopt;
    };
    host.focused = [] {
        return std::optional<quint32>(42);
    };
    QString error;
    EXPECT_EQ(MuxCommands::relayPane(host, 0, QStringLiteral("s"), &error), std::optional<quint32>(42));
    EXPECT_EQ(MuxCommands::relayPane(host, 3, QStringLiteral("s"), &error), std::optional<quint32>(41));
    EXPECT_TRUE(error.isEmpty()) << qPrintable(error);
    EXPECT_FALSE(MuxCommands::relayPane(host, 4, QStringLiteral("s"), &error));
    EXPECT_EQ(error, QStringLiteral("no pane 4 of session 's' shows in its window"));
    host.focused = [] {
        return std::optional<quint32>();
    };
    EXPECT_FALSE(MuxCommands::relayPane(host, 0, QStringLiteral("s"), &error));
    EXPECT_EQ(error, QStringLiteral("no pane of session 's' has the focus in its window"));
}

TEST(MuxCommandsLine, AClientOfAnSshSessionReachesOnlyTheRemoteTarget)
{
    const std::string remoteRun =
        R"({"type":"call","id":7,"target":"remote","fn":"run","args":["r","tools","greet",[],"/",3]})";
    std::string error;
    const auto line =
        MuxCommands::forWindow(remoteRun, AfterglowProto::Remote::Target, windowPane, QStringLiteral("s"), &error);
    ASSERT_TRUE(line) << error;
    const auto request = Json::parse(*line);
    ASSERT_TRUE(request);
    EXPECT_EQ((*request)["args"].toArray().at(5).toInteger(), 41);
    // The other lines of the remote target go as they came.
    for (const std::string& other :
         {std::string(R"({"type":"call","id":1,"target":"remote","fn":"list","args":[]})"),
          std::string(R"({"type":"call","id":2,"target":"remote","fn":"ack","args":["r",9]})"),
          std::string(R"({"type":"call","id":4,"target":"remote","fn":"input","args":["r","abc",true]})"),
          std::string(R"({"type":"subscribe","id":3,"target":"remote","signal":"stdout"})")}) {
        error.clear();
        EXPECT_EQ(
            MuxCommands::forWindow(other, AfterglowProto::Remote::Target, windowPane, QStringLiteral("s"), &error),
            other);
        EXPECT_TRUE(error.empty()) << error;
    }
    // The commands target, which a client of an ssh session does not have.
    error.clear();
    ASSERT_FALSE(
        MuxCommands::forWindow(runLine(3), AfterglowProto::Remote::Target, windowPane, QStringLiteral("s"), &error));
    EXPECT_EQ(Json::parse(error).value_or(Json::Value())["code"].toString(),
              AfterglowProto::IpcErrorCode::NoSuchTarget);
}

TEST(MuxCommandsLine, TheWindowRefusesWhatItCannotPassOn)
{
    const auto refused = [](const std::string& line) {
        std::string error;
        // A line can be about 1 MiB: its size, and its start.
        EXPECT_FALSE(MuxCommands::forWindow(line, AfterglowProto::Run::Target, windowPane, QStringLiteral("s"), &error))
            << line.size() << " bytes: " << line.substr(0, 200);
        return Json::parse(error).value_or(Json::Value());
    };
    // A pane of the session that the window does not show.
    Json::Value reply = refused(runLine(4));
    EXPECT_EQ(reply["type"].toString(), "error");
    EXPECT_EQ(reply["id"].toInteger(), 5);
    EXPECT_EQ(reply["code"].toString(), AfterglowProto::IpcErrorCode::CallFailed);
    EXPECT_EQ(reply["message"].toString(), "no pane 4 of session 's' shows in its window");
    // Another target, whose calls would act on every window.
    reply = refused(R"({"type":"call","id":6,"target":"control","fn":"listPanes","args":[]})");
    EXPECT_EQ(reply["id"].toInteger(), 6);
    EXPECT_EQ(reply["code"].toString(), AfterglowProto::IpcErrorCode::NoSuchTarget);
    // A pane that is not a number: phosphor-ipc would make "7" pane 7 and
    // true pane 1 of the Afterglow.
    for (const Json::Value& pane : {Json::Value("7"), Json::Value(true)}) {
        reply = refused(runLine(pane));
        EXPECT_EQ(reply["id"].toInteger(), 5);
        EXPECT_EQ(reply["code"].toString(), AfterglowProto::IpcErrorCode::InvalidArg);
    }
    // Lines that the window cannot read as the Afterglow does: not JSON,
    // several lines in one, and nested deeper than the reader takes. The
    // second holds a call of another target.
    reply = refused("garbage");
    EXPECT_EQ(reply["code"].toString(), AfterglowProto::IpcErrorCode::MalformedRequest);
    EXPECT_EQ(reply.find("id"), nullptr);
    reply = refused("{\"x\":\n" + std::string(R"({"type":"call","id":6,"target":"control","fn":"listPanes","args":[]})")
                    + "\n}");
    EXPECT_EQ(reply["code"].toString(), AfterglowProto::IpcErrorCode::MalformedRequest);
    const std::string deep = R"({"type":"call","id":5,"target":"commands","x":)" + std::string(Json::MaxDepth + 1, '[')
        + std::string(Json::MaxDepth + 1, ']') + "}";
    reply = refused(deep);
    EXPECT_EQ(reply["code"].toString(), AfterglowProto::IpcErrorCode::MalformedRequest);
    // A run that the client measured with its pane ID, and that the
    // window's longer ID makes too long.
    const std::size_t base = runLine(3).size();
    const std::string longest = runLine(3, std::string(AfterglowProto::IpcConnection::MaxRequestBytes - 1 - base, 'x'));
    ASSERT_EQ(longest.size() + 1, AfterglowProto::IpcConnection::MaxRequestBytes);
    reply = refused(longest);
    EXPECT_EQ(reply["id"].toInteger(), 5);
    EXPECT_NE(reply["message"].toString().find("over 1 MiB"), std::string::npos) << reply["message"].toString();
    // One byte shorter: with the longer ID, the line and its '\n' are the
    // most that the Afterglow takes.
    const std::string fits = runLine(3, std::string(AfterglowProto::IpcConnection::MaxRequestBytes - 2 - base, 'x'));
    std::string error;
    const auto passed =
        MuxCommands::forWindow(fits, AfterglowProto::Run::Target, windowPane, QStringLiteral("s"), &error);
    ASSERT_TRUE(passed) << error;
    EXPECT_EQ(passed->size() + 1, AfterglowProto::IpcConnection::MaxRequestBytes);
    EXPECT_TRUE(*passed == runLine(41, std::string(AfterglowProto::IpcConnection::MaxRequestBytes - 2 - base, 'x')));
}

} // namespace

/// The generic commands of afterglow ctl (call, list, schema, subscribe) and
/// its --socket, against the socket of the test. Only $AFTERGLOW_SOCKET or
/// --socket reaches it: the environment has no display and no pane.
class CtlGenericTest : public CommandSocketTest
{
protected:
    struct Result
    {
        int status = -1;
        QString out;
        QString err;
    };

    /// afterglow ctl @p args, with $AFTERGLOW_SOCKET at the test's socket
    /// unless @p viaEnvironment is false.
    Result ctl(const QStringList& args, bool viaEnvironment = true, const QStringList& extraEnvironment = {})
    {
        QProcessEnvironment env = isolatedEnvironment(m_runtime);
        if (viaEnvironment)
            env.insert(QStringLiteral("AFTERGLOW_SOCKET"), socketPath());
        for (const QString& entry : extraEnvironment)
            env.insert(entry.section(QLatin1Char('='), 0, 0), entry.section(QLatin1Char('='), 1));
        QProcess process;
        process.setProcessEnvironment(env);
        process.setWorkingDirectory(m_dir.path());
        process.start(QStringLiteral(AFTERGLOW_BINARY), QStringList{QStringLiteral("ctl")} + args);
        EXPECT_TRUE(process.waitForStarted());
        process.closeWriteChannel();
        // The router of this process answers while the client waits.
        const bool ended = waitFor(
            [&process] {
                return process.state() == QProcess::NotRunning;
            },
            15000);
        EXPECT_TRUE(ended) << qPrintable(args.join(QLatin1Char(' ')));
        if (!ended) {
            process.kill();
            process.waitForFinished();
        }
        return {process.exitCode(), QString::fromUtf8(process.readAllStandardOutput()),
                QString::fromUtf8(process.readAllStandardError())};
    }

    QString expectedTargets()
    {
        QStringList targets = m_instance->router().listTargets();
        targets.sort();
        return targets.join(QLatin1Char('\n'));
    }

    static QString sorted(const QString& lines)
    {
        QStringList list = lines.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        list.sort();
        return list.join(QLatin1Char('\n'));
    }
};

TEST_F(CtlGenericTest, ListsAndDescribesTheTargetsOfTheSocket)
{
    ASSERT_TRUE(start(R"({"Control": {"enabled": true}, "Scripts": {"enabled": true}})"));
    ASSERT_FALSE(expectedTargets().isEmpty());
    Result r = ctl({QStringLiteral("list")});
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_EQ(sorted(r.out), expectedTargets());
    const QString target = expectedTargets().section(QLatin1Char('\n'), 0, 0);
    r = ctl({QStringLiteral("schema"), target});
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_TRUE(r.out.trimmed().startsWith(QLatin1Char('{'))) << qPrintable(r.out);
    // A target that the socket does not have is an error of the server.
    r = ctl({QStringLiteral("call"), QStringLiteral("no-such-target.fn")});
    EXPECT_EQ(r.status, 1) << qPrintable(r.err);
    EXPECT_TRUE(r.err.startsWith(QStringLiteral("afterglow ctl call: "))) << qPrintable(r.err);
}

TEST_F(CtlGenericTest, SocketOptionNamesTheProcess)
{
    ASSERT_TRUE(start(R"({"Control": {"enabled": true}, "Scripts": {"enabled": true}})"));
    // Before the command, and after it as the suite's clients take it.
    Result r = ctl({QStringLiteral("--socket"), socketPath(), QStringLiteral("list")}, false);
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    EXPECT_EQ(sorted(r.out), expectedTargets());
    r = ctl({QStringLiteral("list"), QStringLiteral("--socket"), socketPath()}, false);
    EXPECT_EQ(r.status, 0) << qPrintable(r.err);
    // A relative path would follow the working directory.
    r = ctl({QStringLiteral("--socket"), QStringLiteral("relative.sock"), QStringLiteral("ls")}, false);
    EXPECT_EQ(r.status, 2);
    r = ctl({QStringLiteral("--socket"), socketPath(), QStringLiteral("--session"), QStringLiteral("work"),
             QStringLiteral("ls")},
            false);
    EXPECT_EQ(r.status, 2);
}

TEST_F(CtlGenericTest, RefusesWhatTheGenericCommandsDoNotTake)
{
    ASSERT_TRUE(start());
    // No socket: no $AFTERGLOW_SOCKET, and no Afterglow on the display.
    Result r = ctl({QStringLiteral("list")}, false);
    EXPECT_EQ(r.status, 1) << qPrintable(r.err);
    // Usage errors, with the status of the other commands.
    r = ctl({QStringLiteral("--session"), QStringLiteral("work"), QStringLiteral("list")});
    EXPECT_EQ(r.status, 2) << qPrintable(r.err);
    r = ctl({QStringLiteral("list"), QStringLiteral("--pane"), QStringLiteral("3")});
    EXPECT_EQ(r.status, 2) << qPrintable(r.err);
    r = ctl({QStringLiteral("frobnicate")});
    EXPECT_EQ(r.status, 2) << qPrintable(r.err);
    // In a pane of a mux session, $AFTERGLOW_SOCKET is the daemon's.
    r = ctl({QStringLiteral("list")}, true, {QStringLiteral("AFTERGLOW_SESSION=work")});
    EXPECT_EQ(r.status, 1);
    EXPECT_TRUE(r.err.contains(QStringLiteral("give --socket PATH"))) << qPrintable(r.err);
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
