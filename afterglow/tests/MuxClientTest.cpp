// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// A window's link to a session (MuxClient) against a daemon of the test's
// own (TestDaemon.h), with panes and no window: the channels of the panes
// that come and go, a detach, the jobs of panes, the screens that the
// daemon holds and their refresh, a search while the history still comes,
// the answers to control calls that wait, the answer to an upload, the
// events that a pane holds while its download or its transfer commands wait
// for the disk,
// panes that start and move out without a wait of the GUI thread, and a
// daemon that refuses the attach.

#include "Pane.h"
#include "SavedEnvironment.h"
#include "config/Settings.h"
#include "desktop/FileTransfer.h"
#include "mux/MuxClient.h"
#include "mux/MuxSessions.h"

#include "TestDaemon.h"

#include <AfterglowProto/Ipc.h>
#include <AfterglowProto/IpcServer.h>

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>

#include <poll.h>
#include <unistd.h>

namespace Afterglow {
struct FileTransferTestPeer
{
    static bool deliveryWindowFull(const FileTransfer& transfer)
    {
        return transfer.deliveryWindowFull();
    }
    static void runOnWorker(FileTransfer& transfer, std::function<void()> work)
    {
        transfer.runOnWorker(std::move(work));
    }
};
} // namespace Afterglow

using Afterglow::MuxClient;
using Afterglow::Pane;

namespace {

/// Runs the event loop, which reads the stream, until @p done.
bool waitFor(const std::function<bool()>& done, int ms = 10000)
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

AfterglowMux::Launch launchOf(std::vector<std::string> argv, std::string launchedProgram = {})
{
    AfterglowMux::Launch launch;
    launch.argv = std::move(argv);
    launch.launchedProgram = std::move(launchedProgram);
    return launch;
}

const AfterglowMux::PaneSize Size{80, 24, 8, 16};

/// kill(@p pid, @p sig) for a daemon that started: TestDaemon::pid() is -1
/// before a start and after a wait, and kill(-1, SIGSTOP) would stop every
/// process of the user.
bool signalDaemon(pid_t pid, int sig)
{
    return pid > 0 && ::kill(pid, sig) == 0;
}

struct Shown
{
    std::shared_ptr<MuxClient> client;
    std::unique_ptr<Pane> first; ///< keeps the session while the others come and go
};

/// Shows session @p name, whose one pane runs `cat`.
Shown show(MuxTest::TestDaemon& daemon, const std::string& name, AfterglowMux::SessionOptions* made = nullptr)
{
    Shown shown;
    const AfterglowMux::SessionOptions options = daemon.options({MuxTest::programInPath("cat")}, name);
    if (made)
        *made = options;
    EXPECT_TRUE(daemon.newSession(options)) << daemon.lastError();
    QString error;
    shown.client = MuxClient::attach(QString::fromStdString(name), false, &error,
                                     AfterglowMux::Route{daemon.sockets(), {}, {}}, std::size_t(1) << 20, 1000);
    EXPECT_TRUE(shown.client) << error.toStdString();
    if (!shown.client)
        return shown;
    const std::vector<std::uint32_t> panes = shown.client->layout().panes();
    EXPECT_EQ(panes.size(), 1u);
    if (panes.size() != 1)
        return shown;
    shown.first = std::make_unique<Pane>(AfterglowVt::TerminalOptions{});
    shown.first->showSession(shown.client, panes.front());
    EXPECT_TRUE(waitFor([&] {
        return shown.first->sessionSynced();
    }));
    return shown;
}

/// A new pane of the session, bound, that showed its first frame.
std::unique_ptr<Pane> newPane(MuxClient& client, const std::shared_ptr<MuxClient>& shared,
                              std::vector<std::string> argv, std::string launchedProgram = {})
{
    QString error;
    const auto id = client.newPane(launchOf(std::move(argv), std::move(launchedProgram)), Size, &error);
    EXPECT_TRUE(id) << error.toStdString();
    if (!id)
        return nullptr;
    auto pane = std::make_unique<Pane>(AfterglowVt::TerminalOptions{});
    pane->showSession(shared, *id);
    return pane;
}

// A window shows a session with more panes than the 64 channels that a
// stream takes by default: each pane has a channel of its own.
TEST(MuxClient, AWindowShowsMorePanesThanTheDefaultChannels)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    AfterglowMux::SessionOptions made;
    Shown shown = show(daemon, "many", &made);
    ASSERT_TRUE(shown.client && shown.first);
    // The session's environment, as `afterglow mux new` gave it: a new pane
    // starts from it, not from this process's.
    EXPECT_TRUE(shown.client->environment() == made.environment);
    std::vector<std::unique_ptr<Pane>> panes;
    for (int i = 0; i < 99; ++i) {
        panes.push_back(newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")}));
        ASSERT_TRUE(panes.back()) << i;
    }
    for (std::size_t i = 0; i < panes.size(); ++i) {
        ASSERT_TRUE(waitFor([&] {
            return panes[i]->sessionSynced();
        })) << "pane "
            << i << " " << daemon.errors();
    }
    EXPECT_TRUE(shown.client->showing());
}

// A window that loses its session hears it of each pane as a pane that left
// the session, not as the exit of its program: the window closes them
// together (TerminalWindow::closeLostSessionPanes).
TEST(MuxClient, ADetachLeavesThePanesWithoutAnExit)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "left");
    ASSERT_TRUE(shown.client && shown.first);
    std::unique_ptr<Pane> second = newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")});
    ASSERT_TRUE(second);
    ASSERT_TRUE(waitFor([&] {
        return second->sessionSynced();
    })) << daemon.errors();
    int closed = 0;
    int left = 0;
    QObject context; // ends before the counters
    for (Pane* pane : {shown.first.get(), second.get()}) {
        QObject::connect(pane, &Pane::closed, &context, [&closed] {
            ++closed;
        });
        QObject::connect(pane, &Pane::sessionLeft, &context, [&left] {
            ++left;
        });
    }
    ASSERT_TRUE(daemon.call(AfterglowMux::Fn::Detach, MuxTest::Json::Array{"left"})) << daemon.lastError();
    EXPECT_TRUE(waitFor([&] {
        return left == 2;
    }));
    EXPECT_FALSE(shown.client->showing());
    EXPECT_TRUE(shown.first->leftSession());
    EXPECT_TRUE(second->leftSession());
    // A round trip: the daemon lists the session as detached once it let the
    // window go, and sends it nothing more. The window reads what came, and
    // a close that it queued runs before a call queued after it.
    ASSERT_TRUE(waitFor([&] {
        for (const AfterglowMux::SessionInfo& s : daemon.sessions()) {
            if (s.name == "left")
                return !s.attached;
        }
        return false;
    }));
    QCoreApplication::processEvents();
    bool drained = false;
    QMetaObject::invokeMethod(
        &context,
        [&drained] {
            drained = true;
        },
        Qt::QueuedConnection);
    ASSERT_TRUE(waitFor([&] {
        return drained;
    }));
    EXPECT_EQ(closed, 0);
}

// Panes that exit, and panes that the window closes, free their channels:
// more of each kind than the window takes at once leave room for the next.
// Where a window lets a pane go between its PaneClosed and the end of its
// channel depends on where the stream splits what it reads, which the test
// cannot choose: the two kinds here let go after both and before both.
TEST(MuxClient, PanesThatGoFreeTheirChannels)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "cycle");
    ASSERT_TRUE(shown.client && shown.first);
    for (std::size_t i = 0; i < AfterglowMux::MaxSessionPanes + 8; ++i) {
        {
            // The window closes it at once, maybe before its PaneOpened came:
            // its program ends, and its frames are read and dropped.
            std::unique_ptr<Pane> pane = newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")});
            ASSERT_TRUE(pane) << i;
        }
        // Its exit comes whole (its last frame and PaneClosed) before the
        // window lets it go. The wait runs the stream, which reads what came
        // of the panes before it too.
        std::unique_ptr<Pane> pane = newPane(*shown.client, shown.client, {"/bin/sh", "-c", "exit 3"});
        ASSERT_TRUE(pane) << i;
        ASSERT_TRUE(waitFor([&] {
            return !pane->showsSession(QStringLiteral("cycle"));
        })) << "pane "
            << i << " " << daemon.errors();
        ASSERT_TRUE(shown.client->showing()) << i;
    }
    std::unique_ptr<Pane> last = newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")});
    ASSERT_TRUE(last);
    EXPECT_TRUE(waitFor([&] {
        return last->sessionSynced();
    })) << daemon.errors();
    EXPECT_TRUE(shown.client->showing());
    // Only the two panes that the window shows run on.
    EXPECT_TRUE(waitFor([&] {
        for (const AfterglowMux::SessionInfo& s : daemon.sessions()) {
            if (s.name == "cycle")
                return s.panes == 2;
        }
        return false;
    }));
}

// The jobs of several panes, for the question before a close, come on one
// connection: a pane that the daemon does not know asks nothing of the
// others.
TEST(MuxClient, TheJobsOfPanesComeTogether)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "jobs");
    ASSERT_TRUE(shown.client && shown.first);
    std::unique_ptr<Pane> first = newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")}, "reader");
    std::unique_ptr<Pane> second = newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")}, "writer");
    ASSERT_TRUE(first && second);
    ASSERT_TRUE(waitFor([&] {
        return first->sessionSynced() && second->sessionSynced();
    })) << daemon.errors();
    const std::vector<std::uint32_t> ids{first->sessionPaneId(), 0xfffffff0u, second->sessionPaneId()};
    const std::vector<std::optional<QString>> jobs = shown.client->paneJobs(ids);
    ASSERT_EQ(jobs.size(), 3u);
    EXPECT_EQ(jobs[0], std::optional<QString>(QStringLiteral("reader")));
    // The daemon refused the pane that it does not know: an answer, which
    // runs nothing.
    EXPECT_EQ(jobs[1], std::optional<QString>(QString()));
    EXPECT_EQ(jobs[2], std::optional<QString>(QStringLiteral("writer")));
    EXPECT_EQ(shown.client->paneJob(second->sessionPaneId()), QStringLiteral("writer"));

    // A daemon that does not answer gives no job for any pane, not an idle
    // one: the first call waits once, and the others are not asked.
    ASSERT_TRUE(signalDaemon(daemon.pid(), SIGSTOP));
    const auto start = std::chrono::steady_clock::now();
    const std::vector<std::optional<QString>> unanswered = shown.client->paneJobs(ids);
    const auto waited = std::chrono::steady_clock::now() - start;
    ASSERT_TRUE(signalDaemon(daemon.pid(), SIGCONT));
    ASSERT_EQ(unanswered.size(), 3u);
    for (const std::optional<QString>& job : unanswered)
        EXPECT_FALSE(job.has_value()) << job->toStdString();
    EXPECT_LT(waited, std::chrono::milliseconds(2 * AfterglowMux::CallTimeoutMs + 1000));
}

// The daemon holds the screens of a pane that the user cannot see. A read of
// its text asks for them (Pane::refreshSession): the read gives the text as
// it is now, and the output after it is held again.
TEST(MuxClient, AReadOfAHiddenPaneGivesItsCurrentText)
{
    using AfterglowVt::Terminal;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "hidden");
    ASSERT_TRUE(shown.client && shown.first);
    Pane& pane = *shown.first;
    const auto replica = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            return t.text(Terminal::TextScope::Screen);
        });
    };
    pane.setSessionVisible(false);
    EXPECT_TRUE(pane.sessionScreensHeld());
    // cat prints the title sequence that it reads: the title comes, and the
    // text before it is held.
    ASSERT_TRUE(pane.sendInput("hidden text\n\x1b]2;one\x07\n"));
    ASSERT_TRUE(waitFor([&] {
        return pane.title() == QStringLiteral("one");
    })) << daemon.errors();
    EXPECT_EQ(replica().find("hidden text"), std::string::npos) << replica();
    EXPECT_TRUE(pane.text(Terminal::TextScope::Screen).contains(QStringLiteral("hidden text")));
    EXPECT_TRUE(pane.readText(Terminal::TextScope::All, 4096)
                    .value(QStringLiteral("text"))
                    .toString()
                    .contains(QStringLiteral("hidden text")));
    // Still hidden: the next read asks again.
    EXPECT_TRUE(pane.sessionScreensHeld());
    ASSERT_TRUE(pane.sendInput("more text\n\x1b]2;two\x07\n"));
    ASSERT_TRUE(waitFor([&] {
        return pane.title() == QStringLiteral("two");
    })) << daemon.errors();
    EXPECT_EQ(replica().find("more text"), std::string::npos) << replica();
    EXPECT_TRUE(pane.text(Terminal::TextScope::Screen).contains(QStringLiteral("more text")));
    // Seen again, the screens come, and a read after one refresh needs none.
    pane.setSessionVisible(true);
    pane.refreshSession();
    EXPECT_FALSE(pane.sessionScreensHeld());
    ASSERT_TRUE(pane.sendInput("seen text\n"));
    EXPECT_TRUE(waitFor([&] {
        return replica().find("seen text") != std::string::npos;
    })) << replica();
}

// A pane that a window draws gives the credit of its session frames back
// once the window drew them (Pane::sessionFramesDrawn): the daemon sends at
// most Attach::FrameCredit frames ahead of the window's frames. A read of
// the pane's text, which waits for frames while the GUI thread draws
// nothing, gives the credit back itself.
TEST(MuxClient, APaneThatAWindowDrawsTakesFramesAsTheWindowDrawsThem)
{
    using AfterglowVt::Terminal;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "drawn");
    ASSERT_TRUE(shown.client && shown.first);
    Pane& pane = *shown.first;
    const auto replica = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            return t.text(Terminal::TextScope::Screen);
        });
    };
    pane.setDrawnByWindow(true);
    MuxClient::FrameStats stats;
    shown.client->setStats(&stats);
    // Lines a few milliseconds apart, each its own output of cat: far more
    // reads of the PTY than the credit, and than the frames that the input
    // lets go past it (AfterglowMux::Attach::InputFrameCredit).
    constexpr std::uint64_t credit = AfterglowMux::Attach::FrameCredit + AfterglowMux::Attach::InputFrameCredit;
    for (int i = 0; i < 2 * int(credit); ++i) {
        ASSERT_TRUE(pane.sendInput("l" + std::to_string(i) + "\n"));
        (void)waitFor(
            [] {
                return false;
            },
            5);
    }
    ASSERT_TRUE(pane.sendInput(std::string("EN") + "D\n"));
    ASSERT_TRUE(waitFor([&] {
        return stats.frames >= credit;
    })) << stats.frames;
    // No window drew them: no frame past the credit comes.
    (void)waitFor(
        [] {
            return false;
        },
        300);
    EXPECT_EQ(stats.frames, credit);
    EXPECT_EQ(replica().find("END"), std::string::npos) << replica();
    // A read of the text of a pane whose screens the daemon holds waits for
    // its Refresh, and gets the text as it is now.
    pane.setSessionVisible(false);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(pane.text(Terminal::TextScope::Screen).contains(QStringLiteral("END")));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(MuxClient::RefreshWaitMs));
    // Shown and drawn again, the frames follow the draws.
    pane.setSessionVisible(true);
    ASSERT_TRUE(pane.sendInput(std::string("af") + "ter\n"));
    EXPECT_TRUE(waitFor([&] {
        pane.sessionFramesDrawn();
        return replica().find("after") != std::string::npos;
    })) << replica();
    shown.client->setStats(nullptr);
}

// A window binds its panes before it shows: the daemon hears that the user
// cannot see them, maybe before their first frame went, then that the user
// can. The size that the window measured meanwhile reaches the replica with
// the screens that the Visible brings, without a read of the text. A pane
// that the user saw from the start holds nothing, so its reads ask the daemon
// for nothing.
TEST(MuxClient, APaneThatShowsAfterItsFirstFramesHasTheWindowsSize)
{
    using AfterglowVt::Terminal;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    ASSERT_TRUE(daemon.newSession(daemon.options({MuxTest::programInPath("cat")}, "late"))) << daemon.lastError();
    QString error;
    const auto client = MuxClient::attach(QStringLiteral("late"), false, &error,
                                          AfterglowMux::Route{daemon.sockets(), {}, {}}, std::size_t(1) << 20, 1000);
    ASSERT_TRUE(client) << error.toStdString();
    ASSERT_EQ(client->layout().panes().size(), 1u);
    Pane pane(AfterglowVt::TerminalOptions{});
    pane.showSession(client, client->layout().panes().front());
    pane.setSessionVisible(false);
    pane.resize(40, 10, 8, 16);
    ASSERT_TRUE(waitFor([&] {
        return pane.sessionSynced();
    })) << daemon.errors();
    pane.setSessionVisible(true);
    EXPECT_TRUE(waitFor(
        [&] {
            return pane.cols() == 40 && pane.rows() == 10;
        },
        5000))
        << pane.cols() << "x" << pane.rows();
    const auto replica = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            return t.text(Terminal::TextScope::Screen);
        });
    };
    ASSERT_TRUE(pane.sendInput("first\n"));
    EXPECT_TRUE(waitFor(
        [&] {
            return replica().find("first") != std::string::npos;
        },
        5000))
        << replica();

    // A split: a new pane that the user sees from the start.
    auto split = newPane(*client, client, {MuxTest::programInPath("cat")});
    ASSERT_TRUE(split);
    split->setSessionVisible(true);
    ASSERT_TRUE(waitFor([&] {
        return split->sessionSynced();
    })) << daemon.errors();
    EXPECT_FALSE(split->sessionScreensHeld());
    ASSERT_TRUE(split->sendInput("second\n"));
    EXPECT_TRUE(waitFor(
        [&] {
            return split->text(Terminal::TextScope::Screen).contains(QStringLiteral("second"));
        },
        5000));
}

// A pane that shows again asks for the screens that the daemon held, as the
// window does on a tab switch, and waits for nothing: the answer comes with
// the stream, and the pane holds nothing from then on. An answer to a
// Refresh asked before the pane hid again leaves it held.
TEST(MuxClient, APaneThatShowsAgainAsksForItsScreensWithoutAWait)
{
    using AfterglowVt::Terminal;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "again");
    ASSERT_TRUE(shown.client && shown.first);
    Pane& pane = *shown.first;
    const auto replica = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            return t.text(Terminal::TextScope::Screen);
        });
    };
    pane.setSessionVisible(false);
    ASSERT_TRUE(pane.sendInput("hidden text\n\x1b]2;one\x07\n"));
    ASSERT_TRUE(waitFor([&] {
        return pane.title() == QStringLiteral("one");
    })) << daemon.errors();
    EXPECT_EQ(replica().find("hidden text"), std::string::npos) << replica();

    pane.setSessionVisible(true);
    const std::uint64_t ticket = pane.askSessionRefresh();
    EXPECT_NE(ticket, 0u);
    // Nothing read the stream yet: the pane still holds the older screens.
    EXPECT_TRUE(pane.sessionScreensHeld());
    // A read meanwhile waits for the same Refresh.
    EXPECT_EQ(pane.askSessionRefresh(), ticket);
    ASSERT_TRUE(waitFor([&] {
        return !pane.sessionScreensHeld();
    })) << daemon.errors();
    EXPECT_NE(replica().find("hidden text"), std::string::npos) << replica();
    EXPECT_EQ(pane.askSessionRefresh(), 0u);

    // Asked while hidden, then shown before the answer came: that answer
    // lacks the screens that the daemon holds until it heard of the sight,
    // so the pane stays held for the answer to a Refresh asked since.
    pane.setSessionVisible(false);
    const std::uint64_t before = pane.askSessionRefresh();
    ASSERT_NE(before, 0u);
    pane.setSessionVisible(true);
    ASSERT_TRUE(shown.client->waitRefreshed({{pane.sessionPaneId(), before}}));
    EXPECT_TRUE(pane.sessionScreensHeld());
}

// Each pane hears of the answer to its own Refresh: one whose answer does
// not come in time leaves the others refreshed.
TEST(MuxClient, EachPaneHearsOfItsOwnRefresh)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "each");
    ASSERT_TRUE(shown.client && shown.first);
    std::unique_ptr<Pane> other = newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")});
    ASSERT_TRUE(other);
    ASSERT_TRUE(waitFor([&] {
        return other->sessionSynced();
    })) << daemon.errors();
    for (Pane* p : {shown.first.get(), other.get()}) {
        p->setSessionVisible(false);
        p->setSessionVisible(true);
        EXPECT_TRUE(p->sessionScreensHeld());
    }
    const std::uint64_t ticket = shown.first->askSessionRefresh();
    ASSERT_NE(ticket, 0u);
    // A ticket of the other pane that the daemon never answers: nobody asked.
    EXPECT_FALSE(
        shown.client->waitRefreshed({{shown.first->sessionPaneId(), ticket}, {other->sessionPaneId(), 1000}}, 500));
    // The first pane hears of its answer when the window reads it, whether
    // or not it came inside that wait.
    EXPECT_TRUE(waitFor([&] {
        return !shown.first->sessionScreensHeld();
    })) << daemon.errors();
    EXPECT_TRUE(other->sessionScreensHeld());
}

// The answer to a call of `afterglow ctl` that waits behind the input of a
// pane reaches the client, also when a newer layout comes after it: only an
// older layout makes room for a newer one. The handler stops the daemon, so
// that the answer and the layout wait in the window's queue.
TEST(MuxClient, AnAnswerThatWaitsIsNoOldLayout)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    ASSERT_GT(daemon.pid(), 0);
    Shown shown = show(daemon, "busy");
    ASSERT_TRUE(shown.client && shown.first);
    const std::uint32_t paneId = shown.first->sessionPaneId();
    bool asked = false;
    shown.client->setControlHandler([&](const QString& fn, const QJsonArray&, qint64, MuxClient::ControlReply reply) {
        asked = fn == QLatin1String("setTitle");
        signalDaemon(daemon.pid(), SIGSTOP);
        // More input than the stream lets go to a daemon that reads nothing:
        // the answer waits behind it.
        const std::string chunk(std::size_t(64) << 10, 'a');
        for (int i = 0; i < 96; ++i)
            shown.first->sendInput(chunk);
        // After the answer queued: a newer layout.
        QTimer::singleShot(0, shown.client.get(), [&] {
            AfterglowMux::Layout layout = shown.client->layout();
            layout.tabs.front().title = "newer";
            shown.client->sendLayout(layout);
            signalDaemon(daemon.pid(), SIGCONT);
        });
        reply(MuxClient::ControlAnswer{});
    });
    std::atomic<int> answered{-1}; ///< -1 until the call ends, then 0 or 1
    std::thread ctl([&] {
        AfterglowProto::IpcConnection connection;
        AfterglowProto::IpcConnection::Error error;
        bool ok = connection.connect(daemon.socket(), &error, 2000)
            && connection.call(AfterglowMux::Target, AfterglowMux::Fn::SelectSession,
                               MuxTest::Json::Array{AfterglowMux::ProtocolVersion, "busy"}, 5000, &error)
            && connection.call("control", "setTitle", MuxTest::Json::Array{std::int64_t(paneId), "t"}, 30000, &error);
        if (!ok)
            ADD_FAILURE() << error.code << " " << error.message;
        answered = ok ? 1 : 0;
    });
    const bool done = waitFor(
        [&] {
            return answered >= 0;
        },
        40000);
    signalDaemon(daemon.pid(), SIGCONT);
    ctl.join();
    EXPECT_TRUE(done);
    EXPECT_TRUE(asked);
    EXPECT_EQ(answered, 1);
}

// A window that detaches while an answer to a control call and a newer
// layout wait behind a pane's input sends the layout first (release()): the
// next window shows the tabs of this one. The program reads nothing, in raw
// mode, so that its PTY takes no more than its bound, and the daemon holds
// no more than MaxHeldInput: the input before the layout in the queue is
// more than both, and the layout would wait behind it until the window lets
// the session go. The answer, which is no layout, is not what goes first.
TEST(MuxClient, ADetachSendsTheLayoutThatWaitsBeforeTheInputAndTheAnswers)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    ASSERT_GT(daemon.pid(), 0);
    const AfterglowMux::SessionOptions options =
        daemon.options({"/bin/sh", "-c", "stty raw -echo; printf ready; exec sleep 600"}, "detaching");
    ASSERT_TRUE(daemon.newSession(options)) << daemon.lastError();
    QString error;
    std::shared_ptr<MuxClient> client =
        MuxClient::attach(QStringLiteral("detaching"), false, &error, AfterglowMux::Route{daemon.sockets(), {}, {}},
                          std::size_t(1) << 20, 1000);
    ASSERT_TRUE(client) << error.toStdString();
    ASSERT_EQ(client->layout().panes().size(), 1u);
    auto pane = std::make_unique<Pane>(AfterglowVt::TerminalOptions{});
    pane->showSession(client, client->layout().panes().front());
    ASSERT_TRUE(waitFor([&] {
        return pane->text(AfterglowVt::Terminal::TextScope::Screen).contains(QStringLiteral("ready"));
    })) << daemon.errors();
    const std::uint32_t paneId = pane->sessionPaneId();
    bool asked = false;
    bool released = false;
    client->setControlHandler([&](const QString& fn, const QJsonArray&, qint64, MuxClient::ControlReply reply) {
        asked = fn == QLatin1String("setTitle");
        signalDaemon(daemon.pid(), SIGSTOP);
        // As much input as the window keeps for a pane, to a daemon that
        // reads nothing: the answer waits behind it.
        const std::string chunk(std::size_t(64) << 10, 'a');
        std::size_t sent = 0;
        while (sent < 2 * MuxClient::MaxWaitingInput && pane->sendInput(chunk, false))
            sent += chunk.size();
        // The premise: the window's queue filled, so the layout waits behind
        // input, and only the rotate of release() sends it first.
        EXPECT_GE(sent + chunk.size(), MuxClient::MaxWaitingInput) << sent;
        reply(MuxClient::ControlAnswer{});
        // After the answer queued: a newer layout, then the detach, which
        // the daemon reads once it runs again.
        QTimer::singleShot(0, client.get(), [&] {
            AfterglowMux::Layout layout = client->layout();
            layout.tabs.front().title = "newer";
            client->sendLayout(layout);
            signalDaemon(daemon.pid(), SIGCONT);
            pane->setSessionRelease(Afterglow::MuxRelease::Nothing);
            pane.reset();
            released = true;
        });
    });
    std::thread ctl([&] {
        AfterglowProto::IpcConnection connection;
        AfterglowProto::IpcConnection::Error error;
        // The window that went answers with an error, or the answer came:
        // either is the end of the call.
        if (connection.connect(daemon.socket(), &error, 2000)
            && connection.call(AfterglowMux::Target, AfterglowMux::Fn::SelectSession,
                               MuxTest::Json::Array{AfterglowMux::ProtocolVersion, "detaching"}, 5000, &error)) {
            connection.call("control", "setTitle", MuxTest::Json::Array{std::int64_t(paneId), "t"}, 30000, &error);
        }
    });
    const bool done = waitFor(
        [&] {
            return released;
        },
        40000);
    signalDaemon(daemon.pid(), SIGCONT);
    ctl.join();
    ASSERT_TRUE(done);
    EXPECT_TRUE(asked);
    // The next window gets the layout of the window that went.
    std::shared_ptr<MuxClient> next =
        MuxClient::attach(QStringLiteral("detaching"), true, &error, AfterglowMux::Route{daemon.sockets(), {}, {}},
                          std::size_t(1) << 20, 1000);
    ASSERT_TRUE(next) << error.toStdString();
    ASSERT_FALSE(next->layout().tabs.empty());
    EXPECT_EQ(next->layout().tabs.front().title, "newer") << daemon.errors();
}

// attachSession() sends Terminal.scrollback as AttachOption::History, at
// most MaxHistory, past which the daemon refuses the attach: the daemon
// sends a window no history row older than that. A window with more
// scrollback than MaxHistory still attaches, and gets the whole history.
TEST(MuxClient, AnAttachAsksForTheWindowsScrollbackUpToMaxHistory)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    const AfterglowMux::SessionOptions options = daemon.options({"/bin/sh", "-c", "seq 1 200; exec cat"}, "history");
    ASSERT_TRUE(daemon.newSession(options)) << daemon.lastError();
    struct Attached
    {
        std::shared_ptr<MuxClient> client;
        std::unique_ptr<Pane> pane;
    };
    // Takes the session from the window before.
    const auto attach = [&daemon](std::size_t history) {
        Attached attached;
        QString error;
        attached.client =
            MuxClient::attach(QStringLiteral("history"), true, &error, AfterglowMux::Route{daemon.sockets(), {}, {}},
                              std::size_t(1) << 20, history);
        EXPECT_TRUE(attached.client) << error.toStdString() << " " << daemon.errors();
        if (!attached.client || attached.client->layout().panes().size() != 1)
            return attached;
        attached.pane = std::make_unique<Pane>(AfterglowVt::TerminalOptions{});
        attached.pane->showSession(attached.client, attached.client->layout().panes().front());
        Pane& pane = *attached.pane;
        EXPECT_TRUE(waitFor([&pane] {
            return pane.sessionSynced()
                && pane.text(AfterglowVt::Terminal::TextScope::Screen).contains(QStringLiteral("200"));
        })) << daemon.errors();
        return attached;
    };
    const auto historyRows = [](Pane& pane) {
        return pane.withTerminal([](AfterglowVt::Terminal& t) {
            return t.primaryScreen().historySize();
        });
    };
    const auto replicaText = [](Pane& pane) {
        return pane.withTerminal([](AfterglowVt::Terminal& t) {
            return t.text(AfterglowVt::Terminal::TextScope::All);
        });
    };
    // Past MaxHistory: the daemon gets MaxHistory, and sends every row.
    Attached large = attach(std::size_t(AfterglowMux::MaxHistory) + 1000);
    ASSERT_TRUE(large.client && large.pane);
    EXPECT_TRUE(waitFor([&] {
        return replicaText(*large.pane).starts_with("1\n2\n3\n");
    })) << replicaText(*large.pane);
    const std::size_t history = historyRows(*large.pane);
    // All 200 rows are in the daemon's terminal now: a window that keeps 3
    // gets the newest 3, and counts the older ones as rows that it does not
    // keep (Mux.windowHistory).
    Attached small = attach(3);
    ASSERT_TRUE(small.client && small.pane);
    EXPECT_EQ(historyRows(*small.pane), history) << replicaText(*small.pane);
    EXPECT_EQ(small.pane->withTerminal([](AfterglowVt::Terminal& t) {
        return t.primaryScreen().absentRows();
    }),
              history - 3);
    EXPECT_FALSE(replicaText(*small.pane).starts_with("1\n2\n3\n"));
}

// A read of a pane whose Refresh got no answer in time does not wait again:
// a daemon that stopped would hold the GUI thread for each read. The answer
// that comes later ends the wait, and the next Refresh waits as before.
TEST(MuxClient, AReadAfterALateRefreshDoesNotWaitAgain)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    ASSERT_GT(daemon.pid(), 0);
    Shown shown = show(daemon, "late");
    ASSERT_TRUE(shown.client && shown.first);
    Pane& pane = *shown.first;
    pane.setSessionVisible(false);
    ASSERT_TRUE(signalDaemon(daemon.pid(), SIGSTOP));
    const auto resume = qScopeGuard([&daemon] {
        signalDaemon(daemon.pid(), SIGCONT);
    });
    const std::uint64_t ticket = pane.askSessionRefresh();
    ASSERT_NE(ticket, 0u);
    EXPECT_FALSE(shown.client->waitRefreshed({{pane.sessionPaneId(), ticket}}, 300));
    // Late: the next read asks for no other Refresh, and waits for none.
    EXPECT_EQ(pane.askSessionRefresh(), ticket);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(shown.client->waitRefreshed({{pane.sessionPaneId(), ticket}}, 3000));
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(1000));
    ASSERT_TRUE(signalDaemon(daemon.pid(), SIGCONT));
    // The late answer comes: the next Refresh is a new one, and its wait
    // ends with its answer.
    std::uint64_t next = 0;
    ASSERT_TRUE(waitFor([&] {
        next = pane.askSessionRefresh();
        return next > ticket;
    })) << daemon.errors();
    EXPECT_TRUE(shown.client->waitRefreshed({{pane.sessionPaneId(), next}}, 5000));
}

// A search in a session pane while its history still comes from the daemon
// says that older lines are still arriving, and the same search once they
// came finds what they hold. A window that attaches gets the screens in the
// first frame, then the history from the newest row back. The daemon sends
// no more of a pane than the channel's window (4 MiB,
// PhosphorChannel::Stream::Options) until the window returns what it read,
// which it does as it reads. The test reads the stream only until the
// screens came, at most one window, and stops the daemon before it reads
// more: no more than two windows can come, whatever the timing, and the
// history holds more. The marker is the oldest row.
TEST(MuxClient, ASearchWaitsForTheHistoryOfASession)
{
    using AfterglowVt::Terminal;
    // About 12.8 MB of rows, in wide rows: fewer rows for the same bytes.
    // Both terminals keep all of them.
    constexpr std::size_t Scrollback = 100000;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    ASSERT_GT(daemon.pid(), 0);
    AfterglowMux::SessionOptions options = daemon.options({"/bin/sh", "-c",
                                                           "echo late-marker; base64 -w 319 /dev/urandom | head -n "
                                                           "40000; printf 'newest-line\\n\\033]2;done\\007'; exec cat"},
                                                          "history");
    options.size.cols = 320;
    options.terminal.maxScrollback = Scrollback;
    ASSERT_TRUE(daemon.newSession(options)) << daemon.lastError();
    const AfterglowMux::Route route{daemon.sockets(), {}, {}};
    QString error;
    // A window that keeps no history waits for the title, which the program
    // prints last: then the daemon's terminal holds all of the output.
    const auto first = MuxClient::attach(QStringLiteral("history"), false, &error, route, std::size_t(1) << 20, 0);
    ASSERT_TRUE(first) << error.toStdString();
    ASSERT_EQ(first->layout().panes().size(), 1u);
    Pane early(AfterglowVt::TerminalOptions{});
    early.showSession(first, first->layout().panes().front());
    ASSERT_TRUE(waitFor(
        [&] {
            return early.title() == QStringLiteral("done");
        },
        30000))
        << daemon.errors();

    // From here on, the event loop does not run until the daemon stopped:
    // only waitForHostCalls() reads the stream.
    const auto shown =
        MuxClient::attach(QStringLiteral("history"), true, &error, route, std::size_t(1) << 20, Scrollback);
    ASSERT_TRUE(shown) << error.toStdString();
    ASSERT_EQ(shown->layout().panes().size(), 1u);
    AfterglowVt::TerminalOptions keepAll;
    keepAll.maxScrollback = Scrollback;
    Pane pane(keepAll);
    pane.showSession(shown, shown->layout().panes().front());
    const auto replica = [&pane](Terminal::TextScope scope) {
        return pane.withTerminal([scope](Terminal& t) {
            return t.text(scope, std::size_t(64) << 20);
        });
    };
    ASSERT_TRUE(shown->waitForHostCalls(10000, [&] {
        return replica(Terminal::TextScope::Screen).find("newest-line") != std::string::npos;
    })) << daemon.errors();
    bool stopped = signalDaemon(daemon.pid(), SIGSTOP);
    const auto resume = qScopeGuard([&] {
        if (stopped)
            signalDaemon(daemon.pid(), SIGCONT);
    });
    ASSERT_TRUE(stopped);
    // Stopped for certain before the window returns what it read: the state
    // in /proc is T then.
    ASSERT_TRUE(MuxTest::waitFor([&] {
        const std::string stat = MuxTest::readFile("/proc/" + std::to_string(daemon.pid()) + "/stat");
        const auto state = stat.rfind(") ");
        return state != std::string::npos && state + 2 < stat.size() && stat[state + 2] == 'T';
    }));
    ASSERT_EQ(replica(Terminal::TextScope::All).find("late-marker"), std::string::npos);
    // Control::readText refuses the scrollback while it says so: the text
    // has blank lines for the rows on their way.
    bool arriving = false;
    (void)pane.text(Terminal::TextScope::All, {}, &arriving);
    EXPECT_TRUE(arriving);

    QObject listener;
    QStringList statuses;
    QObject::connect(&pane, &Pane::searchStatusChanged, &listener, [&](const QString& status) {
        statuses << status;
    });
    const QString searching = QStringLiteral("Searching…");
    const QString arrivingNotice = QStringLiteral("Older lines are still arriving");
    // The window reads what the socket holds meanwhile, which is less than
    // the history. The search covers the rows that the pane had when it
    // started. Its text has a limit (searchText), which the history passes:
    // the notice can follow "Limited results".
    pane.search(QStringLiteral("late-marker"), 0, false);
    ASSERT_TRUE(waitFor(
        [&] {
            return !statuses.isEmpty() && statuses.last() != searching;
        },
        15000));
    EXPECT_TRUE(statuses.last().startsWith(QStringLiteral("No matches")))
        << statuses.join(QLatin1Char('|')).toStdString();
    EXPECT_TRUE(statuses.last().contains(arrivingNotice, Qt::CaseInsensitive))
        << statuses.join(QLatin1Char('|')).toStdString();
    // Once all of it came, the same search starts again, and finds it.
    ASSERT_TRUE(signalDaemon(daemon.pid(), SIGCONT));
    stopped = false;
    EXPECT_TRUE(waitFor(
        [&] {
            if (statuses.last() != searching)
                pane.search(QStringLiteral("late-marker"), 1, false);
            return statuses.last().startsWith(QStringLiteral("1 of 1"));
        },
        30000))
        << statuses.join(QLatin1Char('|')).toStdString();
    EXPECT_FALSE(statuses.last().contains(arrivingNotice, Qt::CaseInsensitive)) << statuses.last().toStdString();
    // The history came from the newest row back: the oldest came last.
    (void)pane.text(Terminal::TextScope::All, {}, &arriving);
    EXPECT_FALSE(arriving);
}

namespace {

/// A session pane of a window that keeps some history rows of a session
/// (showKept).
struct KeptPane
{
    std::shared_ptr<MuxClient> client;
    std::unique_ptr<Pane> pane;
};

/// Shows session @p name in a window that keeps @p kept history rows, and
/// waits for the title "done", which its program prints last.
KeptPane showKept(MuxTest::TestDaemon& daemon, const char* name, std::size_t kept, bool takeover = false)
{
    KeptPane shown;
    QString error;
    shown.client = MuxClient::attach(QString::fromLatin1(name), takeover, &error,
                                     AfterglowMux::Route{daemon.sockets(), {}, {}}, std::size_t(1) << 20, kept);
    EXPECT_TRUE(shown.client) << error.toStdString() << " " << daemon.errors();
    if (!shown.client || shown.client->layout().panes().size() != 1)
        return shown;
    AfterglowVt::TerminalOptions options;
    options.maxScrollback = 100000;
    shown.pane = std::make_unique<Pane>(options);
    shown.pane->showSession(shown.client, shown.client->layout().panes().front());
    Pane& pane = *shown.pane;
    EXPECT_TRUE(waitFor(
        [&pane] {
            return pane.title() == QStringLiteral("done");
        },
        30000))
        << daemon.errors();
    return shown;
}

/// The search statuses of @p pane, and a wait for the end of a search.
struct SearchStatuses
{
    explicit SearchStatuses(Pane& pane)
    {
        QObject::connect(&pane, &Pane::searchStatusChanged, &listener, [this](const QString& status) {
            statuses << status;
        });
    }
    bool ended(int ms = 30000)
    {
        return waitFor(
            [this] {
                return !statuses.isEmpty() && statuses.last() != QStringLiteral("Searching…");
            },
            ms);
    }
    QObject listener;
    QStringList statuses;
};

} // namespace

// A window that keeps 50 history rows of a session pane reads the older ones
// from the daemon: whole-history text, a selection, a search, which fetches
// their pages, and a prompt jump, whose view fetches the pages that it shows.
TEST(MuxClient, AWindowReadsTheHistoryRowsThatItDoesNotKeep)
{
    using AfterglowVt::Terminal;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    AfterglowMux::SessionOptions options = daemon.options(
        {"/bin/sh", "-c",
         "printf '\\033]133;A\\007first-prompt\\n'; seq 1 600; printf 'newest\\n\\033]2;done\\007'; exec cat"},
        "kept");
    ASSERT_TRUE(daemon.newSession(options)) << daemon.lastError();
    KeptPane shown = showKept(daemon, "kept", 50);
    ASSERT_TRUE(shown.pane);
    Pane& pane = *shown.pane;
    const auto facts = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            const AfterglowVt::Screen& s = t.primaryScreen();
            return std::pair{s.historySize(), s.absentRows()};
        });
    };
    ASSERT_TRUE(waitFor([&] {
        return facts().first > 550;
    })) << facts().first;
    const auto [history, absent] = facts();
    EXPECT_EQ(absent, history - 50);
    // The replica reads them as blank rows.
    EXPECT_EQ(pane.withTerminal([](Terminal& t) {
                      return t.text(Terminal::TextScope::All);
                  })
                  .find("first-prompt"),
              std::string::npos);
    // Reads of the whole history come from the daemon.
    bool arriving = true;
    const QString all = pane.text(Terminal::TextScope::All, {}, &arriving);
    EXPECT_TRUE(all.startsWith(QStringLiteral("first-prompt\n1\n2\n"))) << all.left(40).toStdString();
    EXPECT_FALSE(arriving);
    const QVariantMap read = pane.readText(Terminal::TextScope::All, 1 << 20);
    EXPECT_TRUE(read.value(QStringLiteral("available")).toBool());
    EXPECT_TRUE(read.value(QStringLiteral("text")).toString().startsWith(QStringLiteral("first-prompt\n")));
    pane.selectAll();
    EXPECT_TRUE(pane.selectedText().startsWith(QStringLiteral("first-prompt\n1\n")));
    pane.clearSelection();

    // The prompt in a row that the window does not keep: the shell's regions
    // name it. The view then shows rows that the window does not have: a
    // frame shows them blank, and asks for their pages.
    ASSERT_TRUE(pane.jumpToPrompt(-1));
    EXPECT_EQ(pane.withTerminal([](Terminal& t) {
        return t.screen().viewportTop();
    }),
              0u);
    const std::uint64_t blank = pane.framesWithAbsentRows();
    ASSERT_TRUE(pane.refreshSnapshot());
    EXPECT_EQ(pane.framesWithAbsentRows(), blank + 1);
    const auto viewPresent = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            const AfterglowVt::Screen& s = t.screen();
            return s.rowsPresent(s.viewportTop(), s.viewportTop() + std::size_t(s.rows()) - 1);
        });
    };
    ASSERT_TRUE(waitFor(viewPresent)) << daemon.errors();
    ASSERT_TRUE(pane.refreshSnapshot());
    EXPECT_EQ(pane.framesWithAbsentRows(), blank + 1);
    EXPECT_TRUE(pane.text(Terminal::TextScope::Screen).startsWith(QStringLiteral("first-prompt\n1\n")));

    // A search fetches the pages of the rows that it reads.
    SearchStatuses search(pane);
    pane.search(QStringLiteral("^(first-prompt|599)$"), 0, true);
    ASSERT_TRUE(search.ended()) << search.statuses.join(QLatin1Char('|')).toStdString();
    EXPECT_EQ(search.statuses.last(), QStringLiteral("2 of 2")) << search.statuses.join(QLatin1Char('|')).toStdString();
    pane.clearSearch();

    // A new width reflows the history in the daemon: the window counts the
    // rows of the new layout, and reads them as before.
    const int cols = pane.withTerminal([](Terminal& t) {
        return t.cols();
    });
    pane.resize(cols / 2, 20, 8, 16);
    ASSERT_TRUE(waitFor([&] {
        return pane.withTerminal([](Terminal& t) {
            return t.cols();
        }) == cols / 2
            && facts().second == facts().first - 50;
    })) << facts().first
        << " " << facts().second;
    EXPECT_TRUE(pane.text(Terminal::TextScope::All).startsWith(QStringLiteral("first-prompt\n1\n2\n")));
    ASSERT_TRUE(pane.jumpToPrompt(-1) || pane.withTerminal([](Terminal& t) {
        return t.screen().viewportTop() == 0;
    }));
    ASSERT_TRUE(pane.refreshSnapshot());
    ASSERT_TRUE(waitFor(viewPresent)) << daemon.errors();
    EXPECT_TRUE(pane.text(Terminal::TextScope::Screen).startsWith(QStringLiteral("first-prompt\n1\n")));

    // Another window takes the session over: it counts and reads the rows
    // that it does not keep, as this one did.
    KeptPane again = showKept(daemon, "kept", 20, true);
    ASSERT_TRUE(again.pane);
    ASSERT_TRUE(waitFor([&] {
        return again.pane->withTerminal([](Terminal& t) {
            return t.primaryScreen().absentRows() + 20 == t.primaryScreen().historySize()
                && t.primaryScreen().historySize() > 0;
        });
    }));
    EXPECT_TRUE(again.pane->text(Terminal::TextScope::All).startsWith(QStringLiteral("first-prompt\n1\n2\n")));
    // The window that lost the session forgot the rows that it did not keep.
    EXPECT_TRUE(waitFor([&] {
        return pane.leftSession() && facts().second == 0;
    }));
}

// A view that moves to rows that the window does not keep shows the last
// frame while their pages come (Mux.historyWait), not blank rows. A page
// that does not come in that time shows blank, and the wait starts again
// only after a frame that had all of its rows.
TEST(MuxClient, AViewWaitsForThePagesOfTheRowsThatItShows)
{
    using AfterglowVt::Terminal;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    AfterglowMux::SessionOptions options =
        daemon.options({"/bin/sh", "-c", "seq 1 2000; printf 'newest\\n\\033]2;done\\007'; exec cat"}, "held");
    ASSERT_TRUE(daemon.newSession(options)) << daemon.lastError();
    KeptPane shown = showKept(daemon, "held", 50);
    ASSERT_TRUE(shown.pane);
    Pane& pane = *shown.pane;
    ASSERT_TRUE(waitFor([&pane] {
        return pane.withTerminal([](Terminal& t) {
            return t.primaryScreen().absentRows() > 1500;
        });
    }));
    const auto viewPresent = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            const AfterglowVt::Screen& s = t.screen();
            return s.rowsPresent(s.viewportTop(), s.viewportTop() + std::size_t(s.rows()) - 1);
        });
    };
    const auto top = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            return t.screen().viewportTop();
        });
    };
    pane.setHistoryWait(10000);
    ASSERT_TRUE(pane.refreshSnapshot()); // the frame that the pane shows while it waits
    const std::uint64_t blank = pane.framesWithAbsentRows();

    // The oldest rows: the pane holds its frame until their pages came.
    pane.scrollHistory(0.0);
    ASSERT_EQ(top(), 0u);
    ASSERT_FALSE(viewPresent());
    EXPECT_FALSE(pane.refreshSnapshot());
    EXPECT_GT(pane.holdRemaining(), 0);
    ASSERT_TRUE(waitFor(viewPresent)) << daemon.errors();
    EXPECT_TRUE(pane.refreshSnapshot());
    EXPECT_EQ(pane.framesWithAbsentRows(), blank);
    EXPECT_TRUE(pane.text(Terminal::TextScope::Screen).startsWith(QStringLiteral("1\n2\n")));

    // Pages that do not come in the wait: the frame shows the rows blank,
    // and the next frames do not wait again.
    pane.setHistoryWait(20);
    pane.scrollHistory(0.4);
    ASSERT_FALSE(viewPresent());
    EXPECT_FALSE(pane.refreshSnapshot());
    // No event loop: the pages wait in the socket.
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    EXPECT_TRUE(pane.refreshSnapshot());
    EXPECT_EQ(pane.framesWithAbsentRows(), blank + 1);
    pane.scrollViewport(1);
    if (!viewPresent()) {
        EXPECT_TRUE(pane.refreshSnapshot());
        EXPECT_EQ(pane.framesWithAbsentRows(), blank + 2);
    }
    ASSERT_TRUE(waitFor(viewPresent)) << daemon.errors();
    EXPECT_TRUE(pane.refreshSnapshot());

    // With no wait, the frame shows them blank at once.
    pane.setHistoryWait(0);
    const std::uint64_t before = pane.framesWithAbsentRows();
    pane.scrollHistory(0.2);
    ASSERT_FALSE(viewPresent());
    EXPECT_TRUE(pane.refreshSnapshot());
    EXPECT_EQ(pane.framesWithAbsentRows(), before + 1);
}

// A search streams more pages through the replica than it keeps at once,
// and a session that ends while a search waits for a page ends the wait: the
// rows that the window did not keep leave its history.
TEST(MuxClient, ASearchStreamsPagesAndEndsWithTheSession)
{
    using AfterglowVt::Terminal;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    ASSERT_GT(daemon.pid(), 0);
    AfterglowMux::SessionOptions options = daemon.options(
        {"/bin/sh", "-c", "echo oldest-marker; seq 1 12000; printf 'newest\\n\\033]2;done\\007'; exec cat"}, "stream");
    options.terminal.maxScrollback = 100000;
    ASSERT_TRUE(daemon.newSession(options)) << daemon.lastError();
    KeptPane shown = showKept(daemon, "stream", 50);
    ASSERT_TRUE(shown.pane);
    Pane& pane = *shown.pane;
    const auto rows = [&pane] {
        return pane.withTerminal([](Terminal& t) {
            const AfterglowVt::Screen& s = t.primaryScreen();
            return std::pair{s.historySize(), s.absentRows()};
        });
    };
    ASSERT_TRUE(waitFor([&] {
        return rows().first > 11900;
    })) << rows().first
        << " " << rows().second << " " << pane.text(Terminal::TextScope::Screen).toStdString();
    const std::size_t absent = pane.withTerminal([](Terminal& t) {
        return t.primaryScreen().absentRows();
    });
    ASSERT_GT(absent, AfterglowVt::Screen::MaxPages * AfterglowVt::Screen::PageRows);
    SearchStatuses search(pane);
    pane.search(QStringLiteral("oldest-marker"), 0, false);
    ASSERT_TRUE(search.ended()) << search.statuses.join(QLatin1Char('|')).toStdString();
    EXPECT_EQ(search.statuses.last(), QStringLiteral("1 of 1")) << search.statuses.join(QLatin1Char('|')).toStdString();
    // The replica held no more than its pages.
    pane.withTerminal([](Terminal& t) {
        const AfterglowVt::Screen& s = t.primaryScreen();
        std::size_t present = 0;
        for (std::size_t i = 0; i < s.absentRows(); ++i)
            present += s.rowPresent(i) ? 1 : 0;
        EXPECT_LE(present, AfterglowVt::Screen::MaxPages * AfterglowVt::Screen::PageRows);
        return 0;
    });

    // The daemon stops: a new search reads the pages that the replica still
    // has, and waits for the next one, which does not come.
    pane.clearSearch();
    ASSERT_TRUE(signalDaemon(daemon.pid(), SIGSTOP));
    pane.search(QStringLiteral("no-such-line"), 0, false);
    EXPECT_FALSE(search.ended(1000)) << search.statuses.join(QLatin1Char('|')).toStdString();
    // The session ends meanwhile: the search goes on over the rows that the
    // window keeps.
    ASSERT_TRUE(signalDaemon(daemon.pid(), SIGKILL));
    ASSERT_TRUE(search.ended()) << search.statuses.join(QLatin1Char('|')).toStdString();
    EXPECT_EQ(search.statuses.last(), QStringLiteral("No matches"))
        << search.statuses.join(QLatin1Char('|')).toStdString();
    EXPECT_EQ(pane.withTerminal([](Terminal& t) {
        return t.primaryScreen().absentRows();
    }),
              0u);
}

// The PaneOpened of a pane that newPaneLater() asked for can come before
// the answer of the call: the pane waits for the answer, and is the window's
// then, not a pane that the window did not ask for.
TEST(MuxClient, NewPaneLaterKeepsAPaneWhosePaneOpenedCameFirst)
{
    using AfterglowVt::Terminal;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "later");
    ASSERT_TRUE(shown.client && shown.first);
    struct Outcome
    {
        bool called = false;
        std::optional<std::uint32_t> pane;
        QString error;
    };
    const auto outcome = std::make_shared<Outcome>();
    const QString refused =
        shown.client->newPaneLater(launchOf({MuxTest::programInPath("cat")}), Size,
                                   [outcome](std::optional<std::uint32_t> pane, const QString& error) {
                                       outcome->called = true;
                                       outcome->pane = pane;
                                       outcome->error = error;
                                   });
    EXPECT_TRUE(refused.isEmpty()) << refused.toStdString();
    EXPECT_FALSE(outcome->called);
    // The daemon starts the pane, answers and sends PaneOpened meanwhile.
    // Neither wait runs the posted answer: the read of the stream takes the
    // PaneOpened first.
    std::uint32_t started = 0;
    ASSERT_TRUE(MuxTest::waitFor([&] {
        for (std::uint32_t id = 1; id <= 64 && !started; ++id) {
            AfterglowProto::IpcConnection::Error error;
            const auto session =
                daemon.call(AfterglowMux::Fn::PaneSession, MuxTest::Json::Array{std::int64_t(id)}, &error);
            if (session && session->toString() == "later" && id != shown.first->sessionPaneId())
                started = id;
        }
        return started != 0;
    })) << daemon.errors();
    ASSERT_TRUE(shown.client->waitForHostCalls(5000, [&] {
        return shown.client->heard(started).opened;
    })) << daemon.errors();
    EXPECT_FALSE(outcome->called);
    ASSERT_TRUE(waitFor([&] {
        return outcome->called;
    })) << daemon.errors();
    ASSERT_TRUE(outcome->pane) << outcome->error.toStdString();
    EXPECT_EQ(*outcome->pane, started);
    EXPECT_TRUE(outcome->error.isEmpty()) << outcome->error.toStdString();
    // The daemon kept its program: it echoes.
    Pane pane(AfterglowVt::TerminalOptions{});
    pane.showSession(shown.client, *outcome->pane);
    ASSERT_TRUE(waitFor([&] {
        return pane.sessionSynced();
    })) << daemon.errors();
    ASSERT_TRUE(pane.sendInput("echoed\n"));
    EXPECT_TRUE(waitFor(
        [&] {
            return pane.text(Terminal::TextScope::Screen).contains(QStringLiteral("echoed"));
        },
        5000));
}

// renameLater() gives the session a new name off the GUI thread. The client
// follows the daemon's sessionRenamed call, also for a rename that another
// client made, and its later calls name the session by its new name. A name
// that another session has is refused, and the client keeps its name.
TEST(MuxClient, RenameLaterGivesTheSessionANewName)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "old");
    ASSERT_TRUE(shown.client && shown.first);
    ASSERT_TRUE(daemon.newSession(daemon.options({MuxTest::programInPath("cat")}, "taken"))) << daemon.lastError();
    QStringList renames;
    QObject::connect(shown.client.get(), &MuxClient::sessionRenamed, [&](const QString& previous) {
        renames << previous + QStringLiteral(">") + shown.client->session();
    });
    struct Outcome
    {
        bool called = false;
        QString error;
    };
    const auto rename = [&](const QString& name) {
        auto outcome = std::make_shared<Outcome>();
        const QString refused = shown.client->renameLater(name, [outcome](const QString& error) {
            outcome->called = true;
            outcome->error = error;
        });
        EXPECT_TRUE(refused.isEmpty()) << refused.toStdString();
        EXPECT_TRUE(waitFor([&] {
            return outcome->called;
        })) << daemon.errors();
        return outcome->error;
    };
    EXPECT_EQ(rename(QStringLiteral("taken")), QStringLiteral("a session named 'taken' exists"));
    EXPECT_EQ(shown.client->session(), QStringLiteral("old"));

    EXPECT_EQ(rename(QStringLiteral("new")), QString());
    ASSERT_TRUE(waitFor([&] {
        return shown.client->session() == QLatin1String("new");
    })) << daemon.errors();
    EXPECT_EQ(renames, QStringList{QStringLiteral("old>new")});
    // Its calls name the session by the new name: a new pane starts.
    const auto pane = newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")});
    EXPECT_TRUE(pane);

    // A rename by another client of the daemon.
    AfterglowProto::IpcConnection::Error error;
    ASSERT_TRUE(daemon.call(AfterglowMux::Fn::RenameSession, MuxTest::Json::Array{"new", "other"}, &error))
        << error.message;
    ASSERT_TRUE(waitFor([&] {
        return shown.client->session() == QLatin1String("other");
    })) << daemon.errors();
    EXPECT_EQ(renames, (QStringList{QStringLiteral("old>new"), QStringLiteral("new>other")}));
}

// detachLater() detaches the session from the client that shows it: the
// daemon lets the window go, its panes leave the session, and the session
// runs on with them. The caller hears no failure, also when the answer comes
// after the client is gone.
TEST(MuxClient, DetachLaterLetsTheSessionRunOn)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "kept");
    ASSERT_TRUE(shown.client && shown.first);
    struct Outcome
    {
        bool called = false;
        QString error;
    };
    auto outcome = std::make_shared<Outcome>();
    const QString refused = shown.client->detachLater([outcome](const QString& error) {
        outcome->called = true;
        outcome->error = error;
    });
    ASSERT_TRUE(refused.isEmpty()) << refused.toStdString();
    EXPECT_TRUE(waitFor([&] {
        return shown.first->leftSession();
    })) << daemon.errors();
    EXPECT_FALSE(shown.client->showing());
    ASSERT_TRUE(waitFor([&] {
        for (const AfterglowMux::SessionInfo& s : daemon.sessions()) {
            if (s.name == "kept")
                return !s.attached && s.panes == 1;
        }
        return false;
    })) << daemon.errors();
    // The window closes with the detach: its client goes, maybe before the
    // answer.
    shown.first.reset();
    shown.client.reset();
    EXPECT_TRUE(waitFor([&] {
        return outcome->called;
    })) << daemon.errors();
    EXPECT_EQ(outcome->error, QString());
}

// A pane that newPaneLater() gave and that the window does not place (it
// closed while the daemon started the program): its program ends, and the
// session keeps only the panes that the window shows.
TEST(MuxClient, APaneThatTheWindowDoesNotPlaceEnds)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "unplaced");
    ASSERT_TRUE(shown.client && shown.first);
    struct Outcome
    {
        bool called = false;
        std::optional<std::uint32_t> pane;
    };
    const auto outcome = std::make_shared<Outcome>();
    const QString refused = shown.client->newPaneLater(
        launchOf({MuxTest::programInPath("cat")}), Size,
        [outcome, client = std::weak_ptr<MuxClient>(shown.client)](std::optional<std::uint32_t> pane, const QString&) {
            outcome->called = true;
            outcome->pane = pane;
            if (const auto shared = client.lock(); shared && pane)
                shared->endUnbound(*pane);
        });
    EXPECT_TRUE(refused.isEmpty()) << refused.toStdString();
    ASSERT_TRUE(waitFor([&] {
        return outcome->called;
    })) << daemon.errors();
    ASSERT_TRUE(outcome->pane) << daemon.errors();
    EXPECT_TRUE(waitFor([&] {
        const auto session = MuxTest::sessionNamed(daemon, "unplaced");
        return session && session->panes == 1;
    })) << daemon.errors();
    EXPECT_TRUE(shown.client->showing());
    // A second end of it, or of the bound first pane, does nothing.
    shown.client->endUnbound(*outcome->pane);
    shown.client->endUnbound(shown.first->sessionPaneId());
    QCoreApplication::processEvents();
    EXPECT_TRUE(shown.client->showing());
    EXPECT_TRUE(shown.first->sendInput("still\n"));
    EXPECT_TRUE(waitFor(
        [&] {
            return shown.first->text(AfterglowVt::Terminal::TextScope::Screen).contains(QStringLiteral("still"));
        },
        5000));
}

// A pane that breakOutLater() moves to a new session: the PaneClosed of -1
// that the daemon sends as it moves is no exit of its program, also when
// the window reads it before the answer of the call.
TEST(MuxClient, BreakOutLaterHoldsTheExitOfAPaneThatMoved)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "whole");
    ASSERT_TRUE(shown.client && shown.first);
    std::unique_ptr<Pane> second = newPane(*shown.client, shown.client, {MuxTest::programInPath("cat")});
    ASSERT_TRUE(second);
    ASSERT_TRUE(waitFor([&] {
        return second->sessionSynced();
    })) << daemon.errors();
    int closed = 0;
    int left = 0;
    QObject context; // ends before the counters
    QObject::connect(second.get(), &Pane::closed, &context, [&closed] {
        ++closed;
    });
    QObject::connect(second.get(), &Pane::sessionLeft, &context, [&left] {
        ++left;
    });
    struct Outcome
    {
        bool called = false;
        std::optional<QString> session;
        QString error;
    };
    const auto outcome = std::make_shared<Outcome>();
    AfterglowMux::Layout layout;
    layout.addTab(second->sessionPaneId());
    const QString refused =
        shown.client->breakOutLater(layout, [outcome](std::optional<QString> session, const QString& error) {
            outcome->called = true;
            outcome->session = session;
            outcome->error = error;
        });
    EXPECT_TRUE(refused.isEmpty()) << refused.toStdString();
    // The PaneClosed and the end of the pane's channel come before the
    // window runs the posted answer: a read of the stream runs no posted
    // call.
    const std::uint32_t moving = second->sessionPaneId();
    ASSERT_TRUE(shown.client->waitForHostCalls(5000, [&] {
        const MuxClient::Heard heard = shown.client->heard(moving);
        return heard.exited && heard.channelEnded;
    })) << daemon.errors();
    EXPECT_FALSE(outcome->called);
    ASSERT_TRUE(waitFor([&] {
        return outcome->called;
    })) << daemon.errors();
    ASSERT_TRUE(outcome->session) << outcome->error.toStdString();
    QCoreApplication::processEvents();
    // The program runs on in the new session: the pane heard of no exit,
    // and of no loss of its session.
    EXPECT_EQ(closed, 0);
    EXPECT_EQ(left, 0);
    const std::string name = outcome->session->toStdString();
    EXPECT_TRUE(waitFor([&] {
        for (const AfterglowMux::SessionInfo& s : daemon.sessions()) {
            if (s.name == name)
                return s.panes == 1;
        }
        return false;
    })) << name;
}

// A daemon that refuses the attach with no words of its own: the error
// names the call and the code, not nothing.
TEST(MuxClient, ARefusalWithoutWordsNamesTheCall)
{
    std::string dir = "/tmp/afterglow-muxclient-" + std::to_string(::getpid()) + "-XXXXXX";
    ASSERT_TRUE(::mkdtemp(dir.data()));
    const auto removeDir = qScopeGuard([&dir] {
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    });
    const std::string path = dir + "/socket";
    AfterglowProto::IpcListener listener;
    std::string error;
    ASSERT_EQ(listener.listen(path, &error), AfterglowProto::IpcListener::Listen::Listening) << error;
    // Its end asks the thread to stop, and joins it, before the listener goes.
    std::jthread server([&listener](std::stop_token stop) {
        std::vector<std::unique_ptr<AfterglowProto::IpcServerConnection>> connections;
        while (!stop.stop_requested()) {
            pollfd p{listener.fd(), POLLIN, 0};
            ::poll(&p, 1, 20);
            for (int fd = listener.accept(); fd >= 0; fd = listener.accept()) {
                connections.push_back(std::make_unique<AfterglowProto::IpcServerConnection>(fd));
            }
            for (auto& connection : connections) {
                AfterglowProto::IpcRequest request;
                for (AfterglowProto::IpcServerConnection::Read read;
                     (read = connection->nextRequest(request)) != AfterglowProto::IpcServerConnection::Read::None;) {
                    if (read != AfterglowProto::IpcServerConnection::Read::Request)
                        continue;
                    if (request.fn == AfterglowMux::Fn::Version) {
                        connection->send(AfterglowProto::ipcReply(
                            request.id.value_or(0),
                            MuxTest::Json::Object{{"version", "0"}, {"protocol", AfterglowMux::ProtocolVersion}}));
                    } else {
                        connection->send(
                            AfterglowProto::ipcError(request.id, AfterglowProto::IpcErrorCode::CallFailed, ""));
                    }
                }
                connection->flush();
            }
        }
    });
    AfterglowProto::MuxSockets sockets;
    sockets.candidates.push_back({path, dir});
    QString why;
    EXPECT_FALSE(MuxClient::attach(QStringLiteral("s"), false, &why, AfterglowMux::Route{sockets, {}, {}},
                                   std::size_t(1) << 20, 1000));
    EXPECT_EQ(why, QStringLiteral("the mux daemon refused attach (CALL_FAILED)"));
}

// The window's answer to a program of a session pane that asks for an
// upload (OSC 1337 RequestUpload), larger than one frame, reaches the
// program whole: the daemon writes it once its last part came.
TEST(MuxClient, AnUploadsAnswerReachesTheProgramWhole)
{
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "upload");
    ASSERT_TRUE(shown.client && shown.first);
    // Base64 lines over two parts of an answer.
    std::string answer = "ok\n";
    while (answer.size() < 2 * AfterglowMux::Attach::ControlReplyPartBytes + 1000)
        answer += "YWJjZGVmZ2hpamtsbW5vcHFyc3R1dnd4eXo=\n";
    const std::string out = daemon.dir() + "/upload";
    const std::string script = "stty raw -echo; printf '\\033]1337;RequestUpload=format=tgz\\a'; head -c "
        + std::to_string(answer.size()) + " > " + out;
    auto pane = newPane(*shown.client, shown.client, {"/bin/sh", "-c", script});
    ASSERT_TRUE(pane);
    bool asked = false;
    QObject::connect(pane.get(), &Pane::uploadAsked, [&asked] {
        asked = true;
    });
    ASSERT_TRUE(waitFor([&] {
        return asked;
    })) << daemon.errors();
    ASSERT_TRUE(pane->answerUpload(answer));
    std::string got;
    ASSERT_TRUE(waitFor(
        [&] {
            got = MuxTest::readFile(out);
            return got.size() >= answer.size();
        },
        20000))
        << got.size() << daemon.errors();
    EXPECT_TRUE(got == answer);
}

// MuxClient::holdEvents, as a session pane's download and its transfer
// commands that wait for the disk call it: a bell of the program waits, and
// its pane's frames still come. The bell waits until each reason lets the
// events go: a download that ends does not let the transfer commands of the
// pane through, and the other way around.
TEST(MuxClient, HeldEventsWaitWhileTheFramesCome)
{
    using AfterglowVt::Terminal;
    using Hold = MuxClient::EventHold;
    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "held");
    ASSERT_TRUE(shown.client && shown.first);
    // No echo: the bell comes only from what cat writes.
    auto pane = newPane(*shown.client, shown.client, {"/bin/sh", "-c", "stty -echo; exec cat"});
    ASSERT_TRUE(pane);
    ASSERT_TRUE(waitFor([&] {
        return pane->sessionSynced();
    })) << daemon.errors();
    const auto replica = [&pane] {
        return pane->readTerminal([](const Terminal& t) {
            return t.text(Terminal::TextScope::Screen);
        });
    };
    int bells = 0;
    QObject::connect(pane.get(), &Pane::bellRang, [&bells] {
        ++bells;
    });
    // The shell may not have turned the echo off yet: wait for cat. Its
    // bell, which no hold stops, says how long one takes on this machine.
    QElapsedTimer free;
    free.start();
    ASSERT_TRUE(pane->sendInput("ready\a\n"));
    ASSERT_TRUE(waitFor([&] {
        return replica().find("ready") != std::string::npos && bells == 1;
    })) << bells
        << daemon.errors();
    const qint64 oneBell = free.elapsed();

    const std::uint32_t id = pane->sessionPaneId();
    int expected = 1;
    const std::pair<Hold, Hold> orders[] = {{Hold::Download, Hold::Protocol}, {Hold::Protocol, Hold::Download}};
    for (const auto& [first, second] : orders) {
        SCOPED_TRACE(first == Hold::Download ? "the download ends first" : "the commands go first");
        shown.client->holdEvents(id, first, true);
        shown.client->holdEvents(id, second, true);
        const std::string line = "before" + std::to_string(expected) + "\aafter";
        ASSERT_TRUE(pane->sendInput(line + "\n"));
        ASSERT_TRUE(waitFor([&] {
            return replica().find("before" + std::to_string(expected) + "after") != std::string::npos;
        })) << replica()
            << daemon.errors();
        // Three times what the free bell took, were the events read. A check
        // that nothing came can only miss a fault, never fail on a slow run.
        const auto noBell = [&] {
            waitFor(
                [] {
                    return false;
                },
                int(std::max<qint64>(300, 3 * oneBell)));
            return bells == expected;
        };
        EXPECT_TRUE(noBell()) << bells;
        // One reason ends: the other still holds the events.
        shown.client->holdEvents(id, first, false);
        EXPECT_TRUE(noBell()) << bells;

        shown.client->holdEvents(id, second, false);
        ++expected;
        EXPECT_TRUE(waitFor([&] {
            return bells == expected;
        })) << bells
            << daemon.errors();
    }
}

// A session pane's file transfer whose worker waits for a slow disk: the
// commands that the window reads would pass the worker's input queue of
// 16 MiB, and FileTransfer would end the transfer with ENOMEM. The pane
// holds the session's events past 8 MiB instead, so the daemon holds the
// program, and the transfer ends whole once the worker goes on.
TEST(MuxClient, TransferCommandsThatTheWorkerDoesNotTakeHoldTheSession)
{
    using AfterglowVt::Terminal;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto b64 = [](const QByteArray& bytes) {
        return bytes.toBase64(QByteArray::OmitTrailingEquals);
    };
    const auto command = [](const QByteArray& body) {
        return "\x1b]5113;id=t1;" + body + "\x1b\\";
    };
    const QString target = dir.filePath(QStringLiteral("received"));
    const QString startFile = dir.filePath(QStringLiteral("start"));
    const QString dataFile = dir.filePath(QStringLiteral("data"));
    const QString go = dir.filePath(QStringLiteral("go"));
    {
        QFile f(startFile);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(command("ac=send"));
        f.write(command("ac=file;fid=a;n=" + b64(target.toUtf8())));
    }
    // More than the worker's input queue of 16 MiB: 4,500 commands of about
    // 5.5 KiB, each with 4,096 bytes of the file.
    constexpr int Chunks = 4500;
    constexpr int ChunkBytes = 4096;
    QByteArray expected;
    expected.reserve(qsizetype(Chunks) * ChunkBytes);
    {
        QFile f(dataFile);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        for (int i = 0; i < Chunks; ++i) {
            QByteArray chunk(ChunkBytes, char('a' + i % 26));
            chunk.replace(0, 8, QByteArray::number(i).rightJustified(8, '0'));
            expected += chunk;
            f.write(command((i + 1 == Chunks ? "ac=end_data;fid=a;d=" : "ac=data;fid=a;d=") + b64(chunk)));
        }
    }

    MuxTest::TestDaemon daemon;
    ASSERT_TRUE(daemon.start()) << daemon.errors();
    Shown shown = show(daemon, "transfer");
    ASSERT_TRUE(shown.client && shown.first);
    // The program sends the start, and the data once the test holds the
    // worker. END says that it wrote all of it. The program drains the
    // replies in the foreground and does not end. A drain in the background
    // does not work in every /bin/sh: ash and dash (the Nix build's /bin/sh
    // is busybox ash) give an asynchronous list the stdin /dev/null before
    // its redirections, so "cat <&0 &" ends at once. The program then ends
    // before the worker sends the last status, and that status has no
    // reader.
    const std::string script =
        "stty raw -echo; { cat \"$1\"; while [ ! -e \"$2\" ]; do sleep 0.02; done; cat \"$3\"; printf E''ND; } & "
        "exec cat >/dev/null";
    auto pane = newPane(*shown.client, shown.client,
                        {"/bin/sh", "-c", script, "sh", QFile::encodeName(startFile).toStdString(),
                         QFile::encodeName(go).toStdString(), QFile::encodeName(dataFile).toStdString()});
    ASSERT_TRUE(pane);
    // As the window does (TerminalWindow::addPane).
    Afterglow::FileTransfer* transfer = pane->fileTransfers();
    QObject::connect(pane.get(), &Pane::terminalProtocolRequested, [&](int code, const QByteArray& payload) {
        if (code == 5113)
            transfer->handle(payload);
    });
    QObject::connect(transfer, &Afterglow::FileTransfer::permissionRequested,
                     [transfer](const QString& token, bool, const QStringList&, int, bool) {
                         transfer->approve(token, true);
                     });
    // As the window does: commands that the pane lost end the transfers.
    int lost = 0;
    QObject::connect(pane.get(), &Pane::terminalProtocolLost, [&lost, transfer](Afterglow::DragDrop::Lost, bool reset) {
        ++lost;
        if (reset)
            transfer->reset();
        else
            transfer->abort();
    });
    bool closed = false;
    QObject::connect(pane.get(), &Pane::closed, [&closed] {
        closed = true;
    });
    int rejected = 0;
    QObject::connect(pane.get(), &Pane::inputRejected, [&rejected] {
        ++rejected;
    });
    QList<QByteArray> replies;
    QObject::connect(transfer, &Afterglow::FileTransfer::reply, [&replies](const QByteArray& bytes) {
        replies.append(bytes);
    });
    // The status of the session (an empty @p fid) or of a file.
    const auto status = [&](const QByteArray& value, const QByteArray& fid = {}) {
        return std::any_of(replies.begin(), replies.end(), [&](const QByteArray& reply) {
            return reply.contains("st=" + b64(value)) && (fid.isEmpty() || reply.contains(";fid=" + fid + ";"));
        });
    };
    ASSERT_TRUE(waitFor([&] {
        return status("STARTED", "a");
    })) << daemon.errors();

    // A worker that waits, as for a slow disk. The guard lets it go on every
    // path, and the worker keeps the flag while the pane ends it.
    const auto held = std::make_shared<std::atomic<bool>>(true);
    const auto release = qScopeGuard([held] {
        held->store(false);
    });
    Afterglow::FileTransferTestPeer::runOnWorker(*transfer, [held] {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (held->load() && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    {
        QFile f(go);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
    }
    const auto ended = [&] {
        return pane->readTerminal([](const Terminal& t) {
                       return t.text(Terminal::TextScope::Screen);
                   })
                   .find("END")
            != std::string::npos;
    };
    // The program waits in its write. A slow run can only pass here
    // wrongly, never fail.
    EXPECT_FALSE(waitFor(ended, 1500));
    EXPECT_LE(transfer->queuedInput(), qsizetype(16) << 20);
    held->store(false);
    // Each part says what did not come: the end of the program, or the
    // status of the transfer.
    const bool done = waitFor(
        [&] {
            return ended() && (status("OK", "a") || status("ENOMEM"));
        },
        60000);
    // The statuses that came, in their order.
    const auto statuses = [&] {
        std::string all;
        for (const QByteArray& reply : replies) {
            const qsizetype at = reply.indexOf(";st=");
            if (at < 0)
                continue;
            const qsizetype end = reply.indexOf(';', at + 4);
            const QByteArray value = reply.mid(at + 4, end < 0 ? -1 : end - at - 4);
            all += (all.empty() ? "" : " ") + QByteArray::fromBase64(value.split('\x1b').front()).toStdString();
        }
        return all;
    };
    // Whether the window still reads the session's events: the bell of the
    // first pane's cat is one.
    const auto eventsCome = [&] {
        int bells = 0;
        const auto bell = QObject::connect(shown.first.get(), &Pane::bellRang, [&bells] {
            ++bells;
        });
        shown.first->sendInput("\a\n");
        const bool came = waitFor(
            [&] {
                return bells > 0;
            },
            2000);
        QObject::disconnect(bell);
        return came;
    };
    ASSERT_TRUE(done) << "the program ended: " << ended() << ", OK: " << status("OK", "a")
                      << ", ENOMEM: " << status("ENOMEM") << ", statuses: " << statuses() << ", lost: " << lost
                      << ", input rejected: " << rejected
                      << ", delivery window full: " << Afterglow::FileTransferTestPeer::deliveryWindowFull(*transfer)
                      << ", the worker's queue: " << transfer->queuedInput()
                      << ", bytes written: " << QFileInfo(target).size()
                      << ", input that waits: " << shown.client->pendingInput(pane->sessionPaneId())
                      << ", events come: " << eventsCome() << ", the pane closed: " << closed << "\n"
                      << daemon.errors();
    EXPECT_FALSE(status("ENOMEM"));
    QFile received(target);
    ASSERT_TRUE(received.open(QIODevice::ReadOnly));
    const QByteArray got = received.readAll();
    EXPECT_EQ(got.size(), expected.size());
    EXPECT_TRUE(got == expected);
}

// The settings that a window sends its session: the variables of
// Mux.updateEnvironment as this process has them, set or unset, only for a
// session of this computer, the Control values and Mux.keptNotifications.
TEST(MuxSessionSettings, TakesTheUpdatedVariablesOfThisProcess)
{
    const Afterglow::Test::Saved set("AG_TEST_SET", "value");
    const Afterglow::Test::Saved unset("AG_TEST_UNSET");
    qunsetenv("AG_TEST_UNSET");
    Afterglow::Settings settings;
    settings.mux.updateEnvironment = {QStringLiteral("AG_TEST_SET"), QStringLiteral("AG_TEST_UNSET")};
    settings.control.eventInterval = 250;
    settings.control.allowReadText = true;
    settings.mux.keptNotifications = 5;
    const AfterglowMux::SessionSettings local = Afterglow::sessionSettings(settings, true);
    EXPECT_EQ(local.keptNotifications, 5);
    EXPECT_TRUE(local.environment
                == (std::vector<std::pair<std::string, std::optional<std::string>>>{{"AG_TEST_SET", "value"},
                                                                                    {"AG_TEST_UNSET", std::nullopt}}));
    EXPECT_EQ(local.control.eventInterval, 250);
    EXPECT_EQ(local.control.enabled, settings.control.enabled);
    EXPECT_TRUE(local.control.allowReadText);
    // Another host has variables of its own.
    EXPECT_TRUE(Afterglow::sessionSettings(settings, false).environment.empty());
}

// A pane that a session of this computer starts reads the variables that
// it inherits from the session's environment, not from this process, and
// gets the launch's own variables.
TEST(MuxSessions, LocalLaunchReadsTheInheritedEnvironment)
{
    const Afterglow::Test::Saved shell("SHELL", "/no/such/shell-of-this-process");
    Afterglow::Settings settings;
    settings.shell.clear();
    const QString dir = QDir::tempPath();
    // bash, which the shell integration names in argv: a shell that it
    // leaves alone stays out of argv, and the daemon starts the SHELL of the
    // launch's environment.
    if (::access("/bin/bash", X_OK) != 0)
        GTEST_SKIP() << "no /bin/bash";
    const Afterglow::InheritedEnvironment inherited{{"SHELL", "/bin/bash"}, {"HOME", dir.toStdString()}};
    const AfterglowMux::Launch launch = Afterglow::localLaunch(settings, dir, {}, &inherited);
    for (const std::string& word : launch.argv)
        EXPECT_NE(word, "/no/such/shell-of-this-process");
    ASSERT_FALSE(launch.argv.empty());
    EXPECT_EQ(launch.argv.front(), "/bin/bash");
    for (const auto& [name, value] : launch.environment) {
        if (name == "SHELL") {
            EXPECT_NE(value, "/no/such/shell-of-this-process");
        }
    }
    const AfterglowMux::Launch withOwn =
        Afterglow::localLaunch(settings, dir, {}, &inherited, {{QStringLiteral("FOO"), QStringLiteral("bar")}});
    const auto foo = std::find_if(withOwn.environment.begin(), withOwn.environment.end(), [](const auto& kv) {
        return kv.first == "FOO";
    });
    ASSERT_NE(foo, withOwn.environment.end());
    EXPECT_EQ(foo->second, "bar");
}

} // namespace

int main(int argc, char** argv)
{
    // Test discovery runs this binary too: it must never reach the user's
    // display or the platform theme of the session.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QT_QPA_PLATFORMTHEME", "generic");
    QGuiApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
