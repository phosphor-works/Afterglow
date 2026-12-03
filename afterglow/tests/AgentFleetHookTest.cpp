// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The hook of the Agent Fleet package writes its reports to the terminal of
// the agent. Each test runs the hook on a terminal of its own and gives what
// the hook wrote to the terminal core, which must read a program status.

#include "TestUtil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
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
    std::string out; ///< what it wrote to stdout
    int status = -1;
};

/// Runs the hook with @p args on a new pseudo terminal, which is its
/// controlling terminal, with @p input on stdin and the environment @p env.
/// @p program is the script that sh runs: the hook of the package, or a
/// program of the bindir.
HookRun runHook(const std::vector<std::string>& args, const std::vector<std::string>& env,
                const std::string& input = {}, const std::string& program = Hook)
{
    HookRun run;
    QTemporaryDir files;
    if (!files.isValid()) {
        ADD_FAILURE() << "no temporary directory";
        return run;
    }
    const std::string inPath = files.filePath(QStringLiteral("in")).toStdString();
    const std::string outPath = files.filePath(QStringLiteral("out")).toStdString();
    {
        QFile in(QString::fromStdString(inPath));
        if (!in.open(QIODevice::WriteOnly) || in.write(input.data(), qint64(input.size())) != qint64(input.size())) {
            ADD_FAILURE() << "cannot write the input of the hook";
            return run;
        }
    }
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
    std::vector<std::string> argv{"/bin/sh", program};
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
        const int in = open(inPath.c_str(), O_RDONLY);
        const int out = open(outPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (tty < 0 || null < 0 || in < 0 || out < 0)
            _exit(127);
        dup2(in, 0);
        dup2(out, 1);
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
    QFile out(QString::fromStdString(outPath));
    if (out.open(QIODevice::ReadOnly))
        run.out = out.readAll().toStdString();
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

// The programs of the bindir run the hooks of the package that is installed
// with them, also through a link, as in a Nix profile.
TEST(AgentFleetHook, TheInstalledProgramsRunTheHooksOfThePackage)
{
    if (QStandardPaths::findExecutable(QStringLiteral("python3")).isEmpty())
        GTEST_SKIP() << "python3 is not installed";
    QTemporaryDir prefix;
    ASSERT_TRUE(prefix.isValid());
    const QString bin = prefix.filePath(QStringLiteral("bin"));
    const QString hooks = QDir::cleanPath(bin + QLatin1Char('/') + QStringLiteral(AFTERGLOW_BIN_TO_HOOKS));
    ASSERT_TRUE(QDir().mkpath(QFileInfo(hooks).absolutePath()));
    ASSERT_TRUE(QDir().mkpath(bin));
    ASSERT_TRUE(QFile::link(QStringLiteral(AFTERGLOW_DATA_PACKAGES "/agent-fleet/hooks"), hooks));
    const QString profile = prefix.filePath(QStringLiteral("profile/bin"));
    ASSERT_TRUE(QDir().mkpath(profile));
    for (const QString& name : {QStringLiteral("aglow-agent-hook"), QStringLiteral("aglow-session-start")}) {
        ASSERT_TRUE(QFile::copy(QStringLiteral(AFTERGLOW_HOOK_PROGRAMS "/") + name, bin + QLatin1Char('/') + name));
        ASSERT_TRUE(QFile::link(bin + QLatin1Char('/') + name, profile + QLatin1Char('/') + name));
    }
    QTemporaryDir tools;
    ASSERT_TRUE(tools.isValid());
    const std::string path = "PATH="
        + pathWith(tools, {QStringLiteral("python3"), QStringLiteral("readlink"), QStringLiteral("dirname")})
              .toStdString();
    const HookRun run = runHook({"working", "Builds"}, {path, "AFTERGLOW_FORCE_OSC=1"}, {},
                                (profile + QStringLiteral("/aglow-agent-hook")).toStdString());
    EXPECT_EQ(run.status, 0);
    Term t;
    t.t.feed(run.terminal);
    const auto& records = t.t.programStatus().records();
    ASSERT_EQ(records.size(), 1u) << run.terminal;
    EXPECT_EQ(records[0].state, StatusState::Working);
    EXPECT_EQ(records[0].msg, "Builds");
    // The card of a session start, in a pane of Afterglow.
    const HookRun card = runHook({"--claude"}, {path, "AFTERGLOW_PANE_ID=7"}, {},
                                 (profile + QStringLiteral("/aglow-session-start")).toStdString());
    EXPECT_EQ(card.status, 0);
    EXPECT_NE(card.out.find("Afterglow terminal integration is active (pane=7"), std::string::npos) << card.out;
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

namespace {

/// A bin directory with python3 and the programs of the hook, and an aglow
/// that logs each of its runs to aglow.log: its arguments, then "locked"
/// when the hook holds the lock of a pane state, else "free".
struct HookBin
{
    QTemporaryDir dir;
    QString path;
    QString log() const
    {
        return dir.filePath(QStringLiteral("aglow.log"));
    }
    QString runtime() const
    {
        return dir.filePath(QStringLiteral("run"));
    }
    bool make()
    {
        if (!dir.isValid() || !QDir().mkpath(dir.filePath(QStringLiteral("bin"))) || !QDir().mkpath(runtime())
            || !QFile::setPermissions(runtime(),
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
            return false;
        path = dir.filePath(QStringLiteral("bin"));
        for (const char* name : {"python3", "readlink", "dirname", "flock"}) {
            const QString found = QStandardPaths::findExecutable(QString::fromLatin1(name));
            if (found.isEmpty() || !QFile::link(found, path + QLatin1Char('/') + QString::fromLatin1(name)))
                return false;
        }
        QFile aglow(path + QStringLiteral("/aglow"));
        if (!aglow.open(QIODevice::WriteOnly))
            return false;
        aglow.write(
            "#!/bin/sh\n"
            "held=free\n"
            "for lock in \"$XDG_RUNTIME_DIR\"/afterglow-agent-fleet/agy-*.lock; do\n"
            "    [ -e \"$lock\" ] || continue\n"
            "    (flock -n 9) 9<\"$lock\" || held=locked\n"
            "done\n"
            "printf '%s %s\\n' \"$*\" \"$held\" >> \"$AGLOW_LOG\"\n");
        aglow.close();
        return aglow.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    }
    std::vector<std::string> env() const
    {
        return {"PATH=" + path.toStdString(), "AFTERGLOW_PANE_ID=7",
                "AFTERGLOW_SOCKET=" + dir.filePath(QStringLiteral("afterglow.sock")).toStdString(),
                "XDG_RUNTIME_DIR=" + runtime().toStdString(), "AGLOW_LOG=" + log().toStdString()};
    }
    QStringList runs() const
    {
        QFile file(log());
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    }
};

} // namespace

// A Claude Code hook event on stdin: a permission request blocks the pane,
// with the tool in its message, and a prompt makes it work.
TEST(AgentFleetHook, AClaudeCodeEventIsAReport)
{
    HookBin bin;
    if (!bin.make())
        GTEST_SKIP() << "python3, readlink, dirname or flock is not installed";
    const HookRun blocked =
        runHook({"--hook"}, bin.env(),
                R"({"hook_event_name":"PermissionRequest","tool_name":"Bash","tool_input":{"command":"ctest -j4"}})");
    EXPECT_EQ(blocked.status, 0);
    Term t;
    t.t.feed(blocked.terminal);
    const auto& records = t.t.programStatus().records();
    ASSERT_EQ(records.size(), 1u) << blocked.terminal;
    EXPECT_EQ(records[0].state, StatusState::Blocked);
    EXPECT_EQ(records[0].msg, "Allow Bash: ctest -j4");
    // Input that is not JSON does nothing, and the hook still exits 0.
    const HookRun broken = runHook({"--hook"}, bin.env(), "{not json");
    EXPECT_EQ(broken.status, 0);
    EXPECT_EQ(broken.terminal.find("\x1b]7501"), std::string::npos) << broken.terminal;
}

// An Antigravity event answers on stdout with JSON. A subagent's event takes
// the role that the root gave it with invoke_subagent, from the state of the
// pane, and the hook runs aglow only after it let the lock of that state go.
TEST(AgentFleetHook, AnAntigravitySubagentTakesItsRoleFromThePaneState)
{
    HookBin bin;
    if (!bin.make())
        GTEST_SKIP() << "python3, readlink, dirname or flock is not installed";
    const HookRun root = runHook({"--agy"}, bin.env(), R"({"hookEventName":"PreInvocation","conversationId":"r1"})");
    EXPECT_EQ(root.status, 0);
    EXPECT_EQ(root.out, "{\"injectSteps\": [], \"terminationBehavior\": \"\"}\n");
    const HookRun invoked = runHook(
        {"--agy"}, bin.env(),
        R"({"hookEventName":"PostToolUse","conversationId":"r1",)"
        R"("toolCall":{"id":"call-1","name":"invoke_subagent","args":{"Role":"Reviewer","TypeName":"general"}}})");
    EXPECT_EQ(invoked.status, 0);
    const HookRun sub = runHook({"--agy"}, bin.env(), R"({"hookEventName":"PreInvocation","conversationId":"c2"})");
    EXPECT_EQ(sub.status, 0);
    // The state of the pane, private to the user.
    const QString states = bin.runtime() + QStringLiteral("/afterglow-agent-fleet");
    EXPECT_EQ((QFileInfo(states).permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther)).toInt(), 0);
    EXPECT_EQ(QDir(states).entryList({QStringLiteral("agy-*.json")}, QDir::Files).size(), 1);
    const QStringList runs = bin.runs();
    EXPECT_TRUE(runs.contains(QStringLiteral("run agent-fleet subagent start call-1 Reviewer Running (general) free")))
        << runs.join(QLatin1Char('|')).toStdString();
    // The call's ID was only the placeholder of the subagent: it stops, and
    // the subagent shows with the role.
    EXPECT_TRUE(runs.contains(QStringLiteral("run agent-fleet subagent stop call-1 idle free")))
        << runs.join(QLatin1Char('|')).toStdString();
    EXPECT_TRUE(
        runs.contains(QStringLiteral("run agent-fleet subagent update c2 working --name Reviewer Thinking… free")))
        << runs.join(QLatin1Char('|')).toStdString();
}

// The shell fallback sends only printable ASCII: the terminal refuses a
// whole report with a C1 control or bytes that are not UTF-8.
TEST(AgentFleetHook, TheShellFallbackSendsOnlyPrintableAscii)
{
    QTemporaryDir bin;
    ASSERT_TRUE(bin.isValid());
    const QString path = pathWith(
        bin, {QStringLiteral("base64"), QStringLiteral("tr"), QStringLiteral("readlink"), QStringLiteral("dirname")});
    const HookRun run = runHook({"error",
                                 "bad\xc2\x9b"
                                 "2J \xff end"},
                                {"PATH=" + path.toStdString(), "AFTERGLOW_FORCE_OSC=1"});
    EXPECT_EQ(run.status, 0);
    Term t;
    t.t.feed(run.terminal);
    const auto& records = t.t.programStatus().records();
    ASSERT_EQ(records.size(), 1u) << run.terminal;
    EXPECT_EQ(records[0].state, StatusState::Error);
    EXPECT_EQ(records[0].msg, "bad  2J   end");
}
