// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The hook of the Agent Fleet package writes its reports to the terminal of
// the agent. Each test runs the hook on a terminal of its own and gives what
// the hook wrote to the terminal core, which must read a program status.

#include "TestUtil.h"

#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace AfterglowVt;
using namespace AfterglowVt::Test;

namespace {

const std::string Hook = AFTERGLOW_DATA_PACKAGES "/agent-fleet/hooks/aglow-agent-hook.sh";

struct HookRun
{
    std::string terminal; ///< what the hook wrote to its terminal
    int status = -1;
};

/// Runs the hook with @p args on a new pseudo terminal, which is its
/// controlling terminal, with no stdin and the environment @p env.
HookRun runHook(const std::vector<std::string>& args, const std::vector<std::string>& env)
{
    HookRun run;
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0) {
        ADD_FAILURE() << "no pseudo terminal";
        return run;
    }
    const std::string slave = ptsname(master);
    // Held open until the hook has exited: without an open slave, a read of
    // the master ends before the hook has written.
    const int held = open(slave.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (held < 0) {
        ADD_FAILURE() << "cannot open " << slave;
        close(master);
        return run;
    }
    std::vector<std::string> argv{"/bin/sh", Hook};
    argv.insert(argv.end(), args.begin(), args.end());
    std::vector<char*> cargv;
    for (std::string& a : argv)
        cargv.push_back(a.data());
    cargv.push_back(nullptr);
    std::vector<std::string> envCopy = env;
    std::vector<char*> cenv;
    for (std::string& e : envCopy)
        cenv.push_back(e.data());
    cenv.push_back(nullptr);

    const pid_t pid = fork();
    if (pid == 0) {
        setsid();
        // Opened after setsid, the terminal becomes the controlling terminal: /dev/tty of the hook.
        const int tty = open(slave.c_str(), O_RDWR);
        const int null = open("/dev/null", O_RDWR);
        if (tty < 0 || null < 0)
            _exit(127);
        dup2(null, 0);
        dup2(null, 1);
        dup2(null, 2);
        close(tty);
        execve(cargv[0], cargv.data(), cenv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) == pid && WIFEXITED(status))
        run.status = WEXITSTATUS(status);
    // The reports are short: the terminal's buffer holds them until now.
    fcntl(master, F_SETFL, fcntl(master, F_GETFL) | O_NONBLOCK);
    char buffer[4096];
    for (;;) {
        const ssize_t n = read(master, buffer, sizeof buffer);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        run.terminal.append(buffer, std::size_t(n));
    }
    close(held);
    close(master);
    return run;
}

struct Term
{
    RecordingHost host;
    Terminal t{80, 24, host};
};

/// A PATH of a directory that holds only the named programs.
QString pathWith(const QTemporaryDir& dir, const QStringList& programs)
{
    for (const QString& name : programs) {
        const QString found = QStandardPaths::findExecutable(name);
        if (!found.isEmpty())
            QFile::link(found, dir.filePath(name));
    }
    return dir.path();
}

} // namespace

TEST(AgentFleetHook, AReportIsAProgramStatusThatTheTerminalReads)
{
    if (QStandardPaths::findExecutable(QStringLiteral("python3")).isEmpty())
        GTEST_SKIP() << "python3 is not installed";
    QTemporaryDir bin;
    ASSERT_TRUE(bin.isValid());
    const QString path =
        pathWith(bin, {QStringLiteral("python3"), QStringLiteral("readlink"), QStringLiteral("dirname")});
    const HookRun run = runHook({"blocked", "Allow Bash: ctest"},
                                {"PATH=" + path.toStdString(), "AFTERGLOW_FORCE_OSC=1", "AFTERGLOW_AGENT_NAME=nocti"});
    EXPECT_EQ(run.status, 0);
    Term t;
    t.t.feed(run.terminal);
    const auto& records = t.t.programStatus().records();
    ASSERT_EQ(records.size(), 1u) << run.terminal;
    EXPECT_EQ(records[0].state, StatusState::Blocked);
    EXPECT_EQ(records[0].msg, "Allow Bash: ctest");
}

TEST(AgentFleetHook, TheShellFallbackWritesTheSameReport)
{
    // No python3 on the PATH: the shell part of the hook writes the report.
    QTemporaryDir bin;
    ASSERT_TRUE(bin.isValid());
    const QString path = pathWith(
        bin, {QStringLiteral("base64"), QStringLiteral("tr"), QStringLiteral("readlink"), QStringLiteral("dirname")});
    const HookRun run =
        runHook({"done", "Ready", "for", "review"}, {"PATH=" + path.toStdString(), "AFTERGLOW_FORCE_OSC=1"});
    EXPECT_EQ(run.status, 0);
    Term t;
    t.t.feed(run.terminal);
    const auto& records = t.t.programStatus().records();
    ASSERT_EQ(records.size(), 1u) << run.terminal;
    EXPECT_EQ(records[0].state, StatusState::Done);
    EXPECT_EQ(records[0].msg, "Ready for review");
}

TEST(AgentFleetHook, AnUnknownStateIsRefusedAndWritesNothing)
{
    QTemporaryDir bin;
    ASSERT_TRUE(bin.isValid());
    const QString path = pathWith(bin,
                                  {QStringLiteral("python3"), QStringLiteral("base64"), QStringLiteral("tr"),
                                   QStringLiteral("readlink"), QStringLiteral("dirname")});
    const HookRun run = runHook({"waiting", "x"}, {"PATH=" + path.toStdString(), "AFTERGLOW_FORCE_OSC=1"});
    EXPECT_EQ(run.status, 1);
    EXPECT_EQ(run.terminal.find("\x1b]7501"), std::string::npos) << run.terminal;
}

TEST(AgentFleetHook, OutsideAfterglowItWritesNothing)
{
    QTemporaryDir bin;
    ASSERT_TRUE(bin.isValid());
    const QString path = pathWith(bin,
                                  {QStringLiteral("python3"), QStringLiteral("base64"), QStringLiteral("tr"),
                                   QStringLiteral("readlink"), QStringLiteral("dirname")});
    const HookRun run = runHook({"working", "x"}, {"PATH=" + path.toStdString(), "TERM=xterm-256color"});
    EXPECT_EQ(run.status, 0);
    EXPECT_TRUE(run.terminal.empty()) << run.terminal;
}
