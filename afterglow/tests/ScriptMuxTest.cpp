// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The mux_* effects of scripts, as ScriptControl hands them to Control, and
// the watch of the list of sessions that on_mux_changed hears: a real
// Control, with no window, against a daemon of the test's own (TestDaemon.h)
// or none. Control finds the daemon through XDG_RUNTIME_DIR and
// XDG_STATE_HOME, which each test sets to its own directories, so no test
// reaches the user's daemon.

#include "SavedEnvironment.h"
#include "config/Settings.h"
#include "control/Control.h"
#include "scripting/ScriptControl.h"
#include "scripting/ScriptHost.h"

#include "TestDaemon.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using namespace Afterglow;
using Afterglow::Test::Saved;

namespace {

/// Runs the event loop until @p done, for @p ms at most.
bool pumpUntil(const std::function<bool()>& done, int ms = 10000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        QEventLoop loop;
        QTimer::singleShot(5, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return true;
}

/// The directories of @p daemon for Control, and a HOME and configuration
/// of the test, while this lives.
struct Lookup
{
    Lookup(const MuxTest::TestDaemon& daemon, const QString& home)
        : runtime("XDG_RUNTIME_DIR", QByteArray::fromStdString(daemon.runtime()))
        , state("XDG_STATE_HOME", QByteArray::fromStdString(daemon.stateHome()))
        , homeDir("HOME", home.toUtf8())
        , config("XDG_CONFIG_HOME", (home + QStringLiteral("/config")).toUtf8())
        , data("XDG_DATA_HOME", (home + QStringLiteral("/data")).toUtf8())
    {
    }
    const Saved runtime;
    const Saved state;
    const Saved homeDir;
    const Saved config;
    const Saved data;
};

class ScriptMuxTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_home.isValid());
        m_lookup = std::make_unique<Lookup>(m_daemon, m_home.path());
        const QString path = m_home.filePath(QStringLiteral("config.json"));
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("{}");
        file.close();
        m_settings = std::make_unique<SettingsStore>(path);
        // No window factory: an attach that needs a window fails.
        m_control = std::make_unique<Control>(*m_settings, [](const QString&, const QStringList&, bool) {
            return nullptr;
        });
        m_callbacks = scriptCallbacks(*m_control);
    }

    void TearDown() override
    {
        m_control.reset();
        m_settings.reset();
        m_lookup.reset();
    }

    /// The result of @p effect, through ScriptControl's applyOwned, once it came.
    std::optional<ScriptHost::EffectResult> apply(const QVariantMap& effect)
    {
        std::optional<ScriptHost::EffectResult> later;
        const ScriptHost::EffectResult now =
            m_callbacks.applyOwned(QStringLiteral("test@1"), effect, [&later](ScriptHost::EffectResult result) {
                later = std::move(result);
            });
        if (!now.deferred)
            return now;
        if (!pumpUntil([&later] {
                return later.has_value();
            }))
            return std::nullopt;
        return later;
    }

    bool listed(const std::string& name)
    {
        for (const AfterglowMux::SessionInfo& session : m_daemon.sessions()) {
            if (session.name == name)
                return true;
        }
        return false;
    }

    static QStringList names(const QVariantList& sessions)
    {
        QStringList out;
        for (const QVariant& session : sessions)
            out << session.toMap().value(QStringLiteral("name")).toString();
        out.sort();
        return out;
    }

    MuxTest::TestDaemon m_daemon;
    QTemporaryDir m_home;
    std::unique_ptr<Lookup> m_lookup;
    std::unique_ptr<SettingsStore> m_settings;
    std::unique_ptr<Control> m_control;
    ScriptHost::Callbacks m_callbacks;
};

QVariantMap effect(const char* kind, QVariantMap fields = {})
{
    fields.insert(QStringLiteral("kind"), QString::fromLatin1(kind));
    return fields;
}

// With no daemon, mux_sessions lists no sessions and is no error: it starts
// no daemon either.
TEST_F(ScriptMuxTest, MuxSessionsWithNoDaemonListsNone)
{
    const auto result = apply(effect("mux_sessions"));
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->error.isEmpty()) << result->error.toStdString();
    EXPECT_TRUE(result->data.value(QStringLiteral("sessions")).toList().isEmpty());
    EXPECT_FALSE(MuxTest::exists(m_daemon.socket()));
}

// mux_new with detach starts the session and opens no window: the result
// names it and its first pane, and the daemon lists it. mux_kill ends it,
// and a second mux_kill fails with the daemon's error.
TEST_F(ScriptMuxTest, MuxNewDetachedThenMuxKill)
{
    ASSERT_TRUE(m_daemon.start()) << m_daemon.errors();
    const auto made =
        apply(effect("mux_new",
                     {{QStringLiteral("name"), QStringLiteral("work")},
                      {QStringLiteral("command"), QStringList{QString::fromStdString(MuxTest::programInPath("cat"))}},
                      {QStringLiteral("detach"), true}}));
    ASSERT_TRUE(made);
    ASSERT_TRUE(made->error.isEmpty()) << made->error.toStdString() << m_daemon.errors();
    EXPECT_EQ(made->data.value(QStringLiteral("name")).toString(), QStringLiteral("work"));
    EXPECT_GT(made->data.value(QStringLiteral("session_pane")).toUInt(), 0u);
    EXPECT_FALSE(made->data.contains(QStringLiteral("window_id")));
    EXPECT_TRUE(listed("work"));

    const auto all = apply(effect("mux_sessions"));
    ASSERT_TRUE(all);
    EXPECT_TRUE(all->error.isEmpty()) << all->error.toStdString();
    EXPECT_TRUE(names(all->data.value(QStringLiteral("sessions")).toList()).contains(QStringLiteral("work")));

    const auto killed = apply(effect("mux_kill", {{QStringLiteral("name"), QStringLiteral("work")}}));
    ASSERT_TRUE(killed);
    EXPECT_TRUE(killed->error.isEmpty()) << killed->error.toStdString();
    EXPECT_TRUE(MuxTest::waitFor([&] {
        return !listed("work");
    }));
    const auto again = apply(effect("mux_kill", {{QStringLiteral("name"), QStringLiteral("work")}}));
    ASSERT_TRUE(again);
    EXPECT_FALSE(again->error.isEmpty());
    EXPECT_EQ(again->code, QStringLiteral("operation_failed"));
    EXPECT_TRUE(again->data.isEmpty());
}

// mux_rename gives a session a free name: the daemon lists it by the new
// name. A name that another session has is refused with the daemon's error.
TEST_F(ScriptMuxTest, MuxRenameGivesASessionANewName)
{
    ASSERT_TRUE(m_daemon.start()) << m_daemon.errors();
    const QStringList cat{QString::fromStdString(MuxTest::programInPath("cat"))};
    for (const char* name : {"work", "other"}) {
        const auto made = apply(effect("mux_new",
                                       {{QStringLiteral("name"), QString::fromLatin1(name)},
                                        {QStringLiteral("command"), cat},
                                        {QStringLiteral("detach"), true}}));
        ASSERT_TRUE(made);
        ASSERT_TRUE(made->error.isEmpty()) << made->error.toStdString() << m_daemon.errors();
    }
    const auto renamed = apply(effect(
        "mux_rename",
        {{QStringLiteral("name"), QStringLiteral("work")}, {QStringLiteral("new_name"), QStringLiteral("play")}}));
    ASSERT_TRUE(renamed);
    EXPECT_TRUE(renamed->error.isEmpty()) << renamed->error.toStdString();
    EXPECT_EQ(renamed->data.value(QStringLiteral("name")).toString(), QStringLiteral("play"));
    EXPECT_TRUE(MuxTest::waitFor([&] {
        return listed("play") && !listed("work");
    }));
    const auto taken = apply(effect(
        "mux_rename",
        {{QStringLiteral("name"), QStringLiteral("play")}, {QStringLiteral("new_name"), QStringLiteral("other")}}));
    ASSERT_TRUE(taken);
    EXPECT_FALSE(taken->error.isEmpty());
    EXPECT_EQ(taken->code, QStringLiteral("operation_failed"));
    EXPECT_TRUE(listed("play"));
    for (const char* name : {"play", "other"})
        apply(effect("mux_kill", {{QStringLiteral("name"), QString::fromLatin1(name)}}));
}

// An attach that no window can show fails. A mux_new that must show its
// session and cannot ends the session again, so that no session that the
// script did not get runs on.
TEST_F(ScriptMuxTest, AnAttachThatNoWindowShowsFailsAndEndsANewSession)
{
    ASSERT_TRUE(m_daemon.start()) << m_daemon.errors();
    const auto attached = apply(effect("mux_attach", {{QStringLiteral("name"), QStringLiteral("keep")}}));
    ASSERT_TRUE(attached);
    EXPECT_EQ(attached->error, QStringLiteral("this process cannot open session windows"));
    EXPECT_EQ(attached->code, QStringLiteral("operation_failed"));
    EXPECT_TRUE(listed("keep"));

    const auto made =
        apply(effect("mux_new",
                     {{QStringLiteral("name"), QStringLiteral("shown")},
                      {QStringLiteral("command"), QStringList{QString::fromStdString(MuxTest::programInPath("cat"))}},
                      {QStringLiteral("detach"), false}}));
    ASSERT_TRUE(made);
    EXPECT_EQ(made->error, QStringLiteral("this process cannot open session windows"));
    EXPECT_TRUE(MuxTest::waitFor([&] {
        return !listed("shown");
    }));
}

// The watch of the list of sessions: on with no daemon, it connects when the
// daemon starts and makes its socket, and it tells each change of the list.
TEST_F(ScriptMuxTest, TheWatchFollowsADaemonThatStartsLater)
{
    QList<QStringList> heard;
    QObject::connect(m_control.get(), &Control::muxSessionsChanged, m_control.get(),
                     [&heard](const QVariantList& sessions) {
                         heard << names(sessions);
                     });
    m_control->watchMuxSessions(true);
    ASSERT_TRUE(m_daemon.start()) << m_daemon.errors();
    ASSERT_TRUE(pumpUntil([&] {
        return names(m_control->muxSessions()) == QStringList{QStringLiteral("keep")};
    })) << m_daemon.errors();
    ASSERT_TRUE(m_daemon.newSession(m_daemon.options({MuxTest::programInPath("cat")}, "later")))
        << m_daemon.lastError();
    ASSERT_TRUE(pumpUntil([&] {
        return names(m_control->muxSessions()) == (QStringList{QStringLiteral("keep"), QStringLiteral("later")});
    }));
    EXPECT_EQ(heard.last(), (QStringList{QStringLiteral("keep"), QStringLiteral("later")}));
    m_control->watchMuxSessions(false);
    EXPECT_TRUE(m_control->muxSessions().isEmpty());
}

// A daemon that ends and starts again before the watch read the end of the
// old one makes its socket while the old connection still looks open. The
// end of that connection connects the watch again, as no change of the
// directory comes after it.
TEST_F(ScriptMuxTest, TheWatchFollowsADaemonThatStartsAgainAtOnce)
{
    ASSERT_TRUE(m_daemon.start()) << m_daemon.errors();
    m_control->watchMuxSessions(true);
    ASSERT_TRUE(pumpUntil([&] {
        return names(m_control->muxSessions()) == QStringList{QStringLiteral("keep")};
    })) << m_daemon.errors();
    for (int restart = 0; restart < 3; ++restart) {
        // No event runs between the end and the start.
        ASSERT_EQ(::kill(m_daemon.pid(), SIGKILL), 0);
        ASSERT_TRUE(m_daemon.waitExit());
        ASSERT_TRUE(m_daemon.start()) << m_daemon.errors();
        // A name of its own: the list of the daemon before has another.
        const std::string name = "again" + std::to_string(restart);
        ASSERT_TRUE(m_daemon.newSession(m_daemon.options({MuxTest::programInPath("cat")}, name)))
            << m_daemon.lastError();
        ASSERT_TRUE(pumpUntil([&] {
            return names(m_control->muxSessions())
                == (QStringList{QString::fromStdString(name), QStringLiteral("keep")});
        })) << restart
            << " " << m_daemon.errors();
    }
}

// A socket that is there but refuses the connect (a daemon between its bind
// and its listen) gets a connect again: its listen changes no directory.
TEST_F(ScriptMuxTest, TheWatchConnectsAgainToASocketThatRefusedIt)
{
    const std::string path = m_daemon.socket();
    ASSERT_EQ(::mkdir(path.substr(0, path.rfind('/')).c_str(), 0700), 0) << std::strerror(errno);
    const int server = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    ASSERT_GE(server, 0) << std::strerror(errno);
    const auto closeServer = qScopeGuard([server] {
        ::close(server);
    });
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    ASSERT_LT(path.size(), sizeof(address.sun_path));
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    ASSERT_EQ(::bind(server, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0) << std::strerror(errno);

    m_control->watchMuxSessions(true);
    // The first connect is refused, as nothing listens yet: the watch counts
    // the failure and waits to connect again.
    ASSERT_TRUE(pumpUntil(
        [&] {
            return m_control->muxWatchFailuresForTest() >= 1;
        },
        3000));
    ASSERT_EQ(::listen(server, 4), 0) << std::strerror(errno);
    int accepted = -1;
    EXPECT_TRUE(pumpUntil(
        [&] {
            accepted = ::accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
            return accepted >= 0;
        },
        3000));
    if (accepted >= 0)
        ::close(accepted);
    m_control->watchMuxSessions(false);
}

} // namespace
